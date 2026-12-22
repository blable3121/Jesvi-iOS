#!/usr/bin/env python3
# pack-shaders.py OUT DIR|FILE...: mali-metal's cache entries (<key>.bin, of DIRs or named) as one shaders.pack, which goes
# into MaliMetal.bundle beside the driver (mali-metal/src/air.c, mm_pack_header). Made of Apple's shaders: never in git.
import os, re, struct, sys

if len(sys.argv) < 3:
    sys.exit(open(__file__).read().split('\nimport')[0])
entries = {}
for arg in sys.argv[2:]:
    for path in [os.path.join(arg, n) for n in os.listdir(arg)] if os.path.isdir(arg) else [arg]:
        m = re.fullmatch(r'([0-9a-f]{64})\.bin', os.path.basename(path))
        if m:
            entries[bytes.fromhex(m[1])] = open(path, 'rb').read()
at = 16 + 48 * len(entries)
table, blobs = [], []
for key in sorted(entries):
    data = entries[key]
    table.append(key + struct.pack('<QQ', at, len(data)))
    pad = -len(data) % 16
    blobs.append(data + bytes(pad))
    at += len(data) + pad
with open(sys.argv[1], 'wb') as f:
    f.write(b'mmpack01' + struct.pack('<Q', len(entries)) + b''.join(table) + b''.join(blobs))
print(f'pack-shaders: {len(entries)} entries, {at} bytes')
