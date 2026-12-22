#!/bin/bash
# build.sh MU [OUT]: the Note20 Ultra's UEFI, in a clone of Mu-Silicium (MU, at the commit below, submodules there):
#   git clone https://github.com/Project-Silicium/Mu-Silicium MU; git -C MU checkout cc64daf0; git -C MU submodule update --init --depth 1
# c2sPkg and what HakiOS adds go in, and OUT (firmware/c2s/uefi) gets SILICIUM_UEFI.fd and BootShim.bin. The third file
# of that directory, device-tree.dtb, is not needed to build: mkboot.py takes the phone's own (its README says where from).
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
# build_uefi.py packs an image of its own at the end, which nothing here uses: it wants a device tree for that
[ -f Resources/DTBs/c2s.dtb ] || cp Resources/DTBs/c1s.dtb Resources/DTBs/c2s.dtb
# (its own BootShim is built without PAYLOAD_BASE unless make finds it in the environment)
export PAYLOAD_BASE CLANGPDB_AARCH64_PREFIX=${CLANGPDB_AARCH64_PREFIX:-aarch64-linux-gnu-}
python3 build_uefi.py -d c2s -r "${RELEASE:-RELEASE}"
cp "Build/c2sPkg/${RELEASE:-RELEASE}_CLANGPDB/FV/SILICIUM_UEFI.fd" BootShim/BootShim.bin "$OUT/"
ls -l "$OUT"
