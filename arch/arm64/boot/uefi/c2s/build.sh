#!/bin/bash
# build.sh MU [OUT]: the Note20 Ultra's UEFI, in a clone of Mu-Silicium (MU, at the commit below, submodules there):
#   git clone https://github.com/Project-Silicium/Mu-Silicium MU; git -C MU checkout cc64daf0; git -C MU submodule update --init --depth 1
# c2sPkg and what HakiOS adds go in, and OUT (firmware/c2s/uefi) gets SILICIUM_UEFI.fd and BootShim.bin. The third file
# of that directory, device-tree.dtb, is not needed to build: `mkboot.py --samsung-table BOOT.img OUT` takes it out of a
# boot image of the phone's own.
#
# Needs clang, lld, llvm, nasm, mono, gcc-aarch64-linux-gnu and Mu-Silicium's Python packages (pip-requirements.txt).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
MU=$(cd "$1" && pwd)
OUT=${2:-$HERE/../../../../../firmware/c2s/uefi}
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
LIBRARY=Silicon/Silicium/SiliciumPkg/Library/BootManagerLib
PAYLOAD_BASE=$(sed -n 's/^#define PAYLOAD_BASE *\(0x[0-9A-Fa-f]*\).*/\1/p' "$HERE/StartLoader.h")

cd "$MU"
if ! grep -q StartLoader "$LIBRARY/BootManagerLib.inf"; then
	git apply --ignore-whitespace "$HERE/mu-silicium.patch"
fi
cp "$HERE/StartLoader.c" "$HERE/StartLoader.h" "$LIBRARY/"
rm -rf Platforms/Samsung/c2sPkg
cp -r "$HERE/c2sPkg" Platforms/Samsung/c2sPkg
cp "$HERE/c2s.toml" Resources/Configs/c2s.toml
# BOOT_LOGO=FILE.bmp: the picture UEFI shows (24 or 8 bits, not wider or higher than two fifths of the screen); without
# it Mu-Silicium's own
LOGO=Silicon/Silicium/SiliciumPkg/Include/Resources/BootLogo.bmp
if [ -n "${BOOT_LOGO:-}" ]; then cp "$BOOT_LOGO" "$LOGO"; else git checkout -q -- "$LOGO"; fi
# build_uefi.py packs an image of its own at the end, which nothing here uses: it wants a device tree for that
[ -f Resources/DTBs/c2s.dtb ] || cp Resources/DTBs/c1s.dtb Resources/DTBs/c2s.dtb
# what the shim does beyond Mu-Silicium's own: the payload put in its place, and the phone back in recovery if this hangs
export SHIM_DEFINES="-DPAYLOAD_BASE=$PAYLOAD_BASE -DEXYNOS_PMU=0x15860000 -DEXYNOS_WATCHDOG=0x10050000 -DEXYNOS_CMU_PERIS=0x10020000"
export CLANGPDB_AARCH64_PREFIX=${CLANGPDB_AARCH64_PREFIX:-aarch64-linux-gnu-}
python3 build_uefi.py -d c2s -r "${RELEASE:-RELEASE}"
cp "Build/c2sPkg/${RELEASE:-RELEASE}_CLANGPDB/FV/SILICIUM_UEFI.fd" BootShim/BootShim.bin "$OUT/"
ls -l "$OUT"
