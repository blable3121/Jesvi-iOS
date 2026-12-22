#!/bin/sh
# mali-metal's Mesa: the PanVK pin (Mesa 26.2.6, its sha256 and its patch list, read from tools/ios27/metal/mk-panvk27.sh so
# the two never drift apart), built for this machine with only what mali-metal links: the Bifrost compiler, NIR, the
# panfrost v6 descriptor library and pandecode. Mesa stays outside the repository: fetched here, built under OUT,
# deleted with `rm -rf OUT`.
#
# usage: mali-metal/tools/mesa-host.sh [OUT]          (OUT: default mali-metal/out/mesa)
#   MESA_TARBALL=<path>   use this tarball instead of downloading (its sha256 is still checked)
#   MESA_OFFLINE=1        never download; exit 2 when the tarball is not there (the check.yml step skips on 2)
# Needs: cc, meson >= 1.4, ninja, python3 with mako, pyyaml and packaging, zlib. About 300 MB of disk (the build without debug info, asserts kept; the source; a venv when meson is missing).
#
# Writes OUT/mali-metal.cflags and OUT/mali-metal.libs, which mali-metal/Makefile reads.
set -e
here=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$here/mali-metal/out/mesa}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
pin=$here/tools/ios27/metal/mk-panvk27.sh

# The pin, as the bundle build has it.
MESA_SHA256=$(sed -n 's/^MESA_SHA256=\([0-9a-f]*\)$/\1/p' "$pin")
PATCHES=$(sed -n '/^PATCHES="/,/"$/p' "$pin" | sed -e 's/^PATCHES="//' -e 's/"$//' | tr '\n\t' '  ')
[ -n "$MESA_SHA256" ] && [ -n "$PATCHES" ] || { echo "mesa-host: no MESA_SHA256/PATCHES in $pin"; exit 1; }

M=$OUT/mesa-26.2.6
B=$OUT/build
stamp=$OUT/.pin
# Scion's AIR front end (tools/mesa/air, MIT) is built as Mesa builds it for the phone: linked in as src/compiler/air
# and reached by the one meson line of tools/mesa/air-frontend.patch. Part of the stamp, so an older tree is rebuilt.
want="$MESA_SHA256 $PATCHES air-frontend"

if [ ! -f "$stamp" ] || [ "$(cat "$stamp")" != "$want" ]; then
	rm -rf "$M" "$B" "$stamp"
	T=${MESA_TARBALL:-$OUT/mesa-26.2.6.tar.xz}
	if [ ! -f "$T" ]; then
		[ -z "$MESA_OFFLINE" ] || { echo "mesa-host: no Mesa 26.2.6 tarball at $T (MESA_OFFLINE)"; exit 2; }
		curl -sL --fail -o "$T.part" https://archive.mesa3d.org/mesa-26.2.6.tar.xz || { rm -f "$T.part"; echo "mesa-host: download failed"; exit 2; }
		mv "$T.part" "$T"
	fi
	if command -v sha256sum >/dev/null; then sum=$(sha256sum "$T" | cut -d' ' -f1); else sum=$(shasum -a 256 "$T" | cut -d' ' -f1); fi
	[ "$sum" = "$MESA_SHA256" ] || { echo "mesa-host: $T is not Mesa 26.2.6's tarball (sha256 $sum)"; exit 1; }

	# A limited extraction (the other vendors' drivers are not needed and not unpacked), and every directory the
	# tarball has made anyway, empty, because meson's include_directories() checks that they exist.
	tar xJf "$T" -C "$OUT" \
		--exclude='mesa-26.2.6/src/gallium/drivers/[a-o]*' --exclude='mesa-26.2.6/src/gallium/drivers/[q-r]*' --exclude='mesa-26.2.6/src/gallium/drivers/[t-z]*' \
		--exclude='mesa-26.2.6/src/amd' --exclude='mesa-26.2.6/src/intel' --exclude='mesa-26.2.6/src/nouveau' \
		--exclude='mesa-26.2.6/src/freedreno' --exclude='mesa-26.2.6/src/imagination' \
		--exclude='mesa-26.2.6/src/broadcom' --exclude='mesa-26.2.6/src/asahi' \
		--exclude='mesa-26.2.6/src/microsoft' --exclude='mesa-26.2.6/src/virtio' \
		--exclude='mesa-26.2.6/src/etnaviv' --exclude='mesa-26.2.6/src/kosmickrisp'
	tar tJf "$T" | grep '/$' | (cd "$OUT" && xargs mkdir -p)
	for p in $PATCHES; do
		patch -s -p1 -d "$M" < "$here/tools/ios27/mesa-ios/$p.patch" || { echo "mesa-host: patch $p failed"; exit 1; }
	done
	patch -s -p1 -d "$M" < "$here/tools/mesa/air-frontend.patch" || { echo "mesa-host: air-frontend.patch failed"; exit 1; }
	ln -sfn "$here/tools/mesa/air" "$M/src/compiler/air"
	[ -n "$MESA_TARBALL" ] || rm -f "$T"
	echo "$want" > "$stamp"
fi
# The pin's kmod meson.build compiles starbite-drm on darwin (mk-panvk27.sh copies it in): on a Mac host the configure
# step failed without it ("starbite-drm/starbite_drm.c does not exist"). Linux's build never reads it. Copied when
# missing, so a tree made before this line gets it too and a present one is not touched (no rebuild).
if [ ! -f "$M/src/starbite-drm/starbite_drm.c" ]; then
	rm -rf "$M/src/starbite-drm" && cp -R "$here/tools/ios27/mesa-ios/starbite-drm" "$M/src/starbite-drm" && rm -rf "$M/src/starbite-drm/test"
fi

# A Mac has no libdrm, and the pin's stand-in for it (mesa26-panvk-ios.patch) is declared only when a Panfrost driver is
# configured, which this build does not do: the panfrost library's pan_kmod.h then found no <xf86drm.h> (12 Dec 2026, a
# fresh clone on the mini). The stand-in's header is starbite-drm's own: on darwin it goes on the include path.
DARWIN_ARGS=
[ "$(uname -s)" != Darwin ] || DARWIN_ARGS="-Dc_args=-I$M/src/starbite-drm -Dcpp_args=-I$M/src/starbite-drm"
if [ ! -f "$B/build.ninja" ]; then
	# softpipe and opengl are configured, never built: without a graphics driver Mesa makes NIR a stub library
	# (meson.build's with_gfx_compute), and softpipe is the one driver that needs neither LLVM nor CLC.
	meson setup "$B" "$M" --buildtype=release -Db_ndebug=false -Dplatforms= -Dgallium-drivers=softpipe -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=true -Dgles1=disabled -Dgles2=disabled \
		-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
		-Dglvnd=disabled -Dvideo-codecs= -Dtools=panfrost -Dbuild-tests=false -Dllvm=disabled \
		-Dshader-cache=disabled -Dlmsensors=disabled $DARWIN_ARGS >"$OUT/meson.log" 2>&1 || { tail -20 "$OUT/meson.log"; exit 1; }
fi

LIBS="src/compiler/air/libair.a src/panfrost/lib/libpan-arch-v6.a src/panfrost/lib/libpan-format-v6.a src/panfrost/lib/libpan-arch-v9.a src/panfrost/lib/libpan-format-v9.a src/panfrost/lib/libpanfrost_lib.a
src/panfrost/compiler/bifrost/libpanfrost_bifrost.a src/panfrost/compiler/midgard/libpanfrost_midgard.a src/panfrost/compiler/libpanfrost_compiler.a
src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
src/panfrost/genxml/libpanfrost_decode.a src/panfrost/genxml/libpandecode-arch-v4.a src/panfrost/genxml/libpandecode-arch-v5.a
src/panfrost/genxml/libpandecode-arch-v6.a src/panfrost/genxml/libpandecode-arch-v7.a src/panfrost/genxml/libpandecode-arch-v9.a
src/panfrost/genxml/libpandecode-arch-v10.a src/panfrost/genxml/libpandecode-arch-v12.a src/panfrost/genxml/libpandecode-arch-v13.a
src/panfrost/genxml/libpandecode-arch-v14.a src/panfrost/model/libpanfrost_model_lib.a src/panfrost/shared/libpanfrost_shared.a
src/compiler/nir/libnir.a src/compiler/libcompiler.a src/util/libmesa_util.a src/util/blake3/libblake3.a
src/c11/impl/libmesa_util_c11.a"
(cd "$B" && ninja $LIBS src/compiler/air/air2nir >"$OUT/ninja.log" 2>&1) || { tail -30 "$OUT/ninja.log"; exit 1; }

# The flags Mesa compiles its own v6 descriptor library with (include paths made absolute), and the archives in link
# order (the static archives repeated once: pandecode and the descriptor library call into each other).
python3 - "$B" "$OUT/mali-metal.cflags" "$here/tools/mesa/air" <<'EOF'
import json, os, shlex, sys
build, out = sys.argv[1], sys.argv[2]
for e in json.load(open(os.path.join(build, "compile_commands.json"))):
    if e["file"].endswith("src/panfrost/lib/pan_desc.c") and "libpan-arch-v6" in e["command"]:
        args = shlex.split(e["command"])
        break
else:
    sys.exit("mesa-host: no compile command for the v6 descriptor library")
keep = []
for a in args:
    if a.startswith("-I"):
        p = a[2:]
        keep.append("-I" + os.path.normpath(os.path.join(e["directory"], p)))
    elif a.startswith("-D") and not a.startswith("-DPAN_ARCH"):
        keep.append(a)
keep.append("-I" + os.path.join(build, "src/panfrost/lib"))
keep.append("-I" + sys.argv[3])
open(out, "w").write(" ".join(shlex.quote(k) for k in keep) + "\n")
EOF
libs=""
for l in $LIBS; do libs="$libs $B/$l"; done
echo "$libs $libs -lz -lm -lpthread" > "$OUT/mali-metal.libs"
echo "mesa-host: Mesa 26.2.6 (+ $(echo $PATCHES | wc -w) patches of the PanVK pin) at $B"
