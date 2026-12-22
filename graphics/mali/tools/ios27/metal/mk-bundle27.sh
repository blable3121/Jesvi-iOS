#!/bin/sh
# Starbite's build-starbite-metal.sh (removed 11 Dec 2026) for iOS 27: StarbiteMetal.bundle (HotMetal2.mm + NativeBridgeMetalFrontend.mm + the bridge +
# PanVK, arm64, ad hoc signed) and m2vtest -> $W/stage (unstripped copies in $W/sym).
#   DEVELOPER_DIR=<Xcode 16.4> tools/ios27/metal/mk-bundle27.sh   (after bridge.sh and mk-panvk27.sh)
#   mali-metal, the native Metal driver (docs/ios27/NATIVE-METAL.md), is built into the bundle as libmali_metal.dylib by default
#   (tools/ios27/metal2/mk-mmtest.sh; since 10 Dec the root turns it on for backboardd, steps.d/82-mtl2-native.sh); NATIVE_METAL=0
#   leaves it out. It is used only by the processes /var/local/mtl2-native lists: the frontend's switch
#   (NativeBridgeMetalFrontend.mm's NativeMetalDispatch.h include, tools/ios27/metal/gen-native-dispatch.py) gives every other
#   process metal2vulkan.
set -e
W=${W:-$PWD/build/metal27}; SB=${SB:-$(cd "$(dirname "$0")/../../.." && pwd)}; cd "$SB"
: "${DEVELOPER_DIR:?set DEVELOPER_DIR to an Xcode}"; export DEVELOPER_DIR
CC="xcrun --sdk iphoneos clang -arch arm64 -mios-version-min=16.0"
# BRIDGE=<path> names another bridge library (the re-pinned one: build/m2v-bridge-repin/ios/libnative_metal_bridge.a)
BRIDGE=${BRIDGE:-$SB/build/m2v-bridge/ios/libnative_metal_bridge.a}
PANVK=$W/build/mesa/build-vk26/src/panfrost/vulkan/libvulkan_panfrost.dylib
B=$W/stage/StarbiteMetal.bundle
rm -rf "$B" && mkdir -p "$B" $W/sym $W/stage
# the frontend and HotMetal2 are built from a copy of tools/ios27/metal2 (the generated .inc files and NativeMetalDispatch.c are
# written into the copy). The 18 changes that were applied here from tools/ios27/metal/patches/*.diff until 11 December are in
# the sources themselves since then (git log -- tools/ios27/metal/patches has them one by one); NOPATCH=1, which built the
# frontend without them, is refused: check out a commit before that day for it.
[ -z "${NOPATCH:-}" ] || { echo "mk-bundle27.sh: NOPATCH is gone (the patches are in tools/ios27/metal2 since 11 Dec)"; exit 1; }
rm -rf $W/src27 && mkdir -p $W/src27/tools/ios27 && cp -R tools/ios27/metal2 $W/src27/tools/ios27/
M2=$W/src27/tools/ios27/metal2
# the frontend's turned textures include TurnShaders.inc: tools/ios27/metal2/TurnShaders.metal (the pass that writes a turned texture
# into its surface) compiled by the same Xcode's Metal compiler and held as bytes
xcrun -sdk iphoneos metal -mios-version-min=16.0 -c $M2/TurnShaders.metal -o $W/src27/turn.air || exit 1
xcrun -sdk iphoneos metallib $W/src27/turn.air -o $W/src27/turn.metallib || exit 1
{ echo "static const unsigned char sweet_turn_metallib[] = {"; xxd -i < $W/src27/turn.metallib; echo "};"; } > $M2/TurnShaders.inc
# YCbCrProbe.h includes YCbCrProbe.inc: tools/ios27/metal2/YCbCrProbe.metal (the GPU's read of a two-plane YCbCr texture, the camera
# preview's display side; used only with SWEET_MTL2_YCCPROBE=1) compiled the same way
xcrun -sdk iphoneos metal -mios-version-min=16.0 -c $M2/YCbCrProbe.metal -o $W/src27/ycc-probe.air || exit 1
xcrun -sdk iphoneos metallib $W/src27/ycc-probe.air -o $W/src27/ycc-probe.metallib || exit 1
{ echo "static const unsigned char sweet_ycc_probe_metallib[] = {"; xxd -i < $W/src27/ycc-probe.metallib; echo "};"; } > $M2/YCbCrProbe.inc
# FetchProbe.h includes FetchProbe.inc: tools/ios27/metal2/FetchProbe.metal (framebuffer fetch through a memoryless color attachment,
# the shape of the camera layer's draw; used only with SWEET_MTL2_FBPROBE=1) compiled the same way
xcrun -sdk iphoneos metal -mios-version-min=16.0 -c $M2/FetchProbe.metal -o $W/src27/fetch-probe.air || exit 1
xcrun -sdk iphoneos metallib $W/src27/fetch-probe.air -o $W/src27/fetch-probe.metallib || exit 1
{ echo "static const unsigned char sweet_fetch_probe_metallib[] = {"; xxd -i < $W/src27/fetch-probe.metallib; echo "};"; } > $M2/FetchProbe.inc
# the frontend includes NativeMetalDispatch.h: the per-process switch's table, generated from the bridge's header
python3 tools/ios27/metal/gen-native-dispatch.py $M2/bridge/NativeMetalObjects.h $M2 || exit 1
$CC -std=c11 -O2 -g -Wall -Werror -I$M2 -c $M2/NativeMetalDispatch.c -o $W/src27/nmd.o || exit 1
NMD_OBJ=$W/src27/nmd.o
$CC -x objective-c++ -std=c++17 -fobjc-arc -O2 -g -Wall -Wno-deprecated-declarations -Wno-unused-function -bundle \
	-o "$B/StarbiteMetal" $M2/HotMetal2.mm $M2/NativeBridgeMetalFrontend.mm -x none $NMD_OBJ "$BRIDGE" \
	-Wl,-dead_strip -lc++ -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
	-framework CoreFoundation 2>&1 | grep -v "was built for newer 'iOS' version" | grep -E "error|warning: unused" | head -20 || true
[ -f "$B/StarbiteMetal" ] || exit 1
# PanVK is linked with -undefined dynamic_lookup: a symbol it uses and nothing defines (not weak) links here and fails at dlopen() on
# the phone, which the plug-in reports as "device refused: LoaderNotFound" (17 Nov: a PanVK whose objects named the DRM shim's
# sbdrm_vk_batches/_fragless/_jobs/_why, which that shim no longer defined). Refuse such a PanVK here.
nodef=$(nm -m "$PANVK" | grep "dynamically looked up" | grep -v "weak external" || true)
[ -z "$nodef" ] || { echo "PanVK uses symbols nothing defines (it would not load on the phone: LoaderNotFound):"; echo "$nodef" | head -20; exit 1; }
cp "$B/StarbiteMetal" $W/sym/StarbiteMetal && cp "$PANVK" $W/sym/libvulkan_panfrost.dylib
# clang leaves the debug symbols (about 200 MB) beside the binary, inside the bundle: they go to $W/sym, not to the phone
rm -rf $W/sym/StarbiteMetal.dSYM && mv "$B/StarbiteMetal.dSYM" $W/sym/ 2>/dev/null || true
xcrun strip -x "$B/StarbiteMetal"
cp tools/ios27/metal2/Info.plist "$B/Info.plist"
cp "$PANVK" "$B/libvulkan_panfrost.dylib"
install_name_tool -id @loader_path/libvulkan_panfrost.dylib "$B/libvulkan_panfrost.dylib" 2>/dev/null
xcrun strip -x "$B/libvulkan_panfrost.dylib"
codesign -f -s - "$B/libvulkan_panfrost.dylib" 2>/dev/null
if [ "${NATIVE_METAL:-1}" != 0 ]; then
	TARGETS=dylib W=$W tools/ios27/metal2/mk-mmtest.sh || exit 1
	cp $W/stage/libmali_metal.dylib "$B/libmali_metal.dylib"
fi
codesign -f -s - "$B" 2>/dev/null
$CC -O2 -Wall -o $W/stage/m2vtest tools/ios27/metal2/m2vtest.c "$BRIDGE" -Wl,-dead_strip -lc++ 2>&1 | grep -E "error" || true
xcrun strip -x $W/stage/m2vtest && codesign -f -s - $W/stage/m2vtest
ls -la "$B" $W/stage
