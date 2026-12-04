#!/usr/bin/env python3
# usage: mkfwsens.py bbd_patch_file_X.h OUT.bin -- Samsung's Broadcom sensor-hub patch header -> the raw blob
# (records [0xF1][u16 len][u32 addr][len-4 bytes]) that redwood_ssp.c's shub_patch_next() reads.
import re, sys, struct
t = open(sys.argv[1]).read()
s = ''.join(re.findall(r'"([^"]*)"', t))
s = s.replace(chr(92) + 'n', '')          # the C strings' literal backslash-n
n = int(re.search(r'<BlobLength=(\d+)>', s).group(1))
b = bytes.fromhex(re.search(r'<Blob=([0-9A-Fa-f]+)>', s).group(1))
assert len(b) == n, (len(b), n)
print('version', re.search(r'<CustomerVersion=([^>]*)>', s).group(1), 'entry', re.search(r'<PatchAddress=([^>]*)>', s).group(1))
at = recs = byts = 0
while at < len(b):
    ty, rl = b[at], struct.unpack_from('<H', b, at + 1)[0]
    assert ty == 0xF1 and 5 <= rl <= 1000, (hex(at), ty, rl)
    recs += 1; byts += rl - 4; at += 3 + rl
assert at == len(b)
print(recs, 'writes,', byts, 'bytes')
open(sys.argv[2], 'wb').write(b)
