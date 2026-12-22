#!/usr/bin/env python3
"""mk-fw-sensorhub.py bbd_patch_file_NAME.h OUT.bin

The firmware of an Exynos Galaxy's sensor hub as board/bcm4775.c loads it, out of the header Samsung has it in (its
kernel's drivers/sensorhub/brcm/bbdpl/r_os; the Note20 Ultra's is bbd_patch_file_canvas.h): the records of its <Blob=>,
each [0xF1][u16 length][u32 address][length - 4 bytes]. The result goes into the image as fw/bcm_sensorhub_a1.bin; it is
Samsung's and Broadcom's, and is in no repository.
"""
import re
import struct
import sys


def main(header, out):
    text = "".join(re.findall(r'"([^"]*)"', open(header).read())).replace("\\n", "")

    def field(name):
        found = re.search("<%s=([^>]*)>" % name, text)
        if found is None:
            sys.exit("%s: no <%s=>" % (header, name))
        return found.group(1)

    blob = bytes.fromhex(field("Blob"))
    if len(blob) != int(field("BlobLength")):
        sys.exit("%s: %d bytes, not the %s it says" % (header, len(blob), field("BlobLength")))
    if int(field("PatchAddress"), 0) != 0x00800161:
        sys.exit("%s: starts at %s: the driver starts 0x00800161" % (header, field("PatchAddress")))
    at = records = written = 0
    while at < len(blob):
        kind, length = struct.unpack_from("<BH", blob, at)
        if kind != 0xF1 or not 5 <= length <= 1000 or at + 3 + length > len(blob):
            sys.exit("%s: at %#x: not a write (%#x, %d bytes)" % (header, at, kind, length))
        records += 1
        written += length - 4
        at += 3 + length
    with open(out, "wb") as f:
        f.write(blob)
    print("%s: %d writes, %d bytes" % (field("CustomerVersion"), records, written))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
