#!/usr/bin/env python3
"""Make the register tables of a Samsung camera sensor, as the kernel's camera driver reads them (drivers/board/
camera_tab.h: "RWCTAB02"), out of the sensor's header in a Galaxy's kernel source (drivers/media/platform/exynos/camera/
sensor/module_framework/cis/is-cis-*-set*.h: Samsung's, GPL; neither it nor what this makes of it is in the repository).

usage: samsungsensor.py [OPTIONS] HEADER.h OUT.tab ID[/MASK] WIDTHxHEIGHT:TABLE:MIPI[:SETTLE] ...

  ID       what the sensor's first register reads as (0/0: whatever it does)
  a mode   its size, the name of its table (sensor_3j1_setfile_A_ left out, as in 1824x1368_30fps), the table of its link's
           speed (mipi_BINNING_903_mhz), and the receiver's settle time (9)
  --init=NAME,NAME ...   the tables a sensor gets first (Global), one after the other
  --put=REGISTER=VALUE   a register written after those
  --last=HEADER.h:NAME   a table written after each mode's
  --cphy                 it sends on three trios, not on four lanes

A table there is triplets: register, value, bytes. I2C_MODE_BURST_ADDR in a register's place starts a burst at the register in
the value, I2C_MODE_BURST_DATA is a word of it, I2C_MODE_DELAY waits the value's microseconds.
"""
import re
import struct
import sys

KINDS = ('I2C_MODE_BURST_ADDR', 'I2C_MODE_BURST_DATA', 'I2C_MODE_DELAY')
BURST_AT, BURST_WORD, DELAY = 0xf0000001, 0xf0000002, 0xf0000003


def text_of(header):
    source = open(header, encoding='latin1').read()
    return re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', '', source, flags=re.S))


def number(text):
    return int(re.sub(r'[uUlL]+$', '', text), 0)


def table(source, name):
    found = re.search(r'\b\w*?_%s\[\]\s*=\s*\{(.*?)\n\};' % re.escape(name), source, re.S)
    if not found:
        sys.exit('samsungsensor.py: no table %s' % name)
    words = [w.strip() for w in found.group(1).split(',') if w.strip()]
    values = [BURST_AT + KINDS.index(w) if w in KINDS else number(w) for w in words]
    if len(values) % 3:
        sys.exit('samsungsensor.py: %s is not triplets' % name)
    entries, burst = [], None
    for at in range(0, len(values), 3):
        register, value, size = values[at:at + 3]
        if register == BURST_AT:
            burst = value
        elif register == BURST_WORD:
            entries.append([burst, value, 2, 1, 0])
        elif register == DELAY:
            entries[-1][4] += value
        elif register > 0xffff or value > 0xffff or size not in (1, 2) or (size == 1 and value > 0xff):
            sys.exit('samsungsensor.py: %s: what is %x %x %x?' % (name, register, value, size))
        else:
            entries.append([register, value, size, 0, 0])
            burst = None
    return entries


def timing(source, name):
    """the pixel clock, a line's length and a frame's: sensor_pll_info_compact"""
    found = re.search(r'_pllinfo_\w*?%s\s*=\s*\{(.*?)\};' % re.escape(name), source, re.S)
    if not found:
        sys.exit('samsungsensor.py: no timing for %s' % name)
    words = [w.strip() for w in re.sub(r'/\*.*?\*/', '', found.group(1), flags=re.S).split(',') if w.strip()]
    clock = 1
    for factor in words[2].split('*'):
        clock *= number(factor.strip())
    return clock, number(words[4]), number(words[3])


def main():
    options = dict((a[2:].split('=', 1) + [''])[:2] for a in sys.argv[1:] if a.startswith('--'))
    arguments = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(arguments) < 4 or set(options) - {'init', 'put', 'last', 'cphy'}:
        sys.exit(__doc__)
    source = text_of(arguments[0])
    first, last, cphy = [], [], 'cphy' in options
    for name in options.get('init', 'Global').split(','):
        first += table(source, name)
    if 'put' in options:
        first.append([int(v, 0) for v in options['put'].split('=')] + [2, 0, 0])
    if 'last' in options:
        header, name = options['last'].rsplit(':', 1)
        last = table(text_of(header), name)
    tables, modes = [('init', first)], []
    for n, given in enumerate(arguments[3:]):
        size, name, link, settle = (given.split(':') + ['9'])[:4]
        width, height = (int(v) for v in size.split('x'))
        clock, line, frame = timing(source, name)
        modes.append((width, height, 0, 0, 3 if cphy else 4, int(cphy), int(settle), clock, line, frame, clock * 1000 // (line * frame), 0x2b))
        tables += [('res%d' % n, table(source, name)), ('link%d' % n, table(source, link) + last)]
    known = [int(v, 0) for v in (arguments[2] + '/0xffff').split('/')[:2]]
    out = bytearray(b'RWCTAB02') + struct.pack('<8I', 0x20, 2, 2, 0, known[0], known[1], 0, len(modes))
    for mode in modes:
        out += struct.pack('<12I', *mode)
    for name in ('pwrup', 'pwrdn'):
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', 0)
    out += struct.pack('<I', len(tables))
    for name, entries in tables:
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(entries))
        for register, value, size, burst, delay in entries:
            out += struct.pack('<HHBBBBI', register, value, 2, size, burst, 0, delay)
        print('%-6s %4d entries' % (name, len(entries)))
    for mode in modes:
        print('%dx%d: %d lines of %d ns, %.2f frames a second' % (mode[0], mode[1], mode[9], mode[8] * 10**9 // mode[7], mode[10] / 1000))
    open(arguments[1], 'wb').write(out)


main()
