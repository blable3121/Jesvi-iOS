#!/bin/bash
# SPDX-License-Identifier: MIT
# Host tests for the AIR -> NIR -> Mali-G72 (Bifrost v6) shader pipeline.
# Builds libair + Mesa 26.2.6 NIR/Bifrost (matching tools/ios27/metal/mk-panvk27.sh),
# verifies existing reader/interface checks over repo .ll shaders, validates NIR,
# and records Bifrost v6 (Mali-G72) instruction counts.
#
# Skips cleanly with exit 0 when the Mesa 26.2.6 pin is unavailable offline.
# Optional: --metallib PATH   also sweep a runtime .metallib (e.g. QuartzCore)
set -e

ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../../.." && pwd)
AIR_DIR="$ROOT/tools/mesa/air"
PIN="$ROOT/tools/ios27/metal/mk-panvk27.sh"

METALLIB=""
while [ $# -gt 0 ]; do
   case "$1" in
   --metallib)
      METALLIB="${2:-}"
      [ -n "$METALLIB" ] || { echo "bifrost-check: --metallib requires a path" >&2; exit 2; }
      shift 2
      ;;
   *)
      echo "usage: $0 [--metallib PATH]" >&2
      exit 2
      ;;
   esac
done

LLVM_AS=${LLVM_AS:-$(command -v llvm-as-18 || command -v llvm-as || true)}
LLVM_DIS=${LLVM_DIS:-$(command -v llvm-dis-18 || command -v llvm-dis || true)}
if [ -n "$LLVM_AS" ]; then
   export PATH="$(dirname "$(readlink -f "$LLVM_AS")"):$PATH"
fi

find_mesa() {
   if [ -n "${AIR_MESA_BUILD:-}" ] && [ -n "${AIR_MESA_SRC:-}" ] &&
      [ -f "$AIR_MESA_BUILD/compile_commands.json" ]; then
      MESA_SRC="$AIR_MESA_SRC"
      MESA_BUILD="$AIR_MESA_BUILD"
      return 0
   fi

   OUT=${AIR_BIFROST_OUT:-$ROOT/build/air-bifrost}
   MESA_SHA256=$(sed -n 's/^MESA_SHA256=\([0-9a-f]*\)$/\1/p' "$PIN")
   PATCHES=$(sed -n '/^PATCHES="/,/"$/p' "$PIN" | sed -e 's/^PATCHES="//' -e 's/"$//' | tr '\n\t' '  ')
   [ -n "$MESA_SHA256" ] && [ -n "$PATCHES" ] || {
      echo "bifrost-check: SKIP (cannot read MESA_SHA256/PATCHES from $PIN)"
      return 1
   }

   MESA_SRC="$OUT/mesa-26.2.6"
   MESA_BUILD="$OUT/build"
   stamp="$OUT/.pin"
   want="$MESA_SHA256 $PATCHES air-frontend"

   if [ ! -f "$stamp" ] || [ "$(cat "$stamp")" != "$want" ]; then
      mkdir -p "$OUT"
      OUT=$(cd "$OUT" && pwd)
      MESA_SRC="$OUT/mesa-26.2.6"
      MESA_BUILD="$OUT/build"
      T=${MESA_TARBALL:-$OUT/mesa-26.2.6.tar.xz}
      if [ ! -f "$T" ]; then
         if [ -n "${MESA_OFFLINE:-}" ]; then
            echo "bifrost-check: SKIP (Mesa 26.2.6 tarball not present at $T with MESA_OFFLINE=1)"
            return 1
         fi
         if ! curl -sL --fail -o "$T.part" https://archive.mesa3d.org/mesa-26.2.6.tar.xz; then
            rm -f "$T.part"
            echo "bifrost-check: SKIP (could not fetch Mesa 26.2.6 tarball)"
            return 1
         fi
         mv "$T.part" "$T"
      fi
      sum=$(sha256sum "$T" | cut -d' ' -f1)
      [ "$sum" = "$MESA_SHA256" ] || { echo "bifrost-check: sha256 mismatch ($sum)" >&2; exit 1; }
      rm -rf "$MESA_SRC" "$MESA_BUILD" "$stamp"
      tar xJf "$T" -C "$OUT" \
         --exclude='mesa-26.2.6/src/gallium/drivers/[a-o]*' --exclude='mesa-26.2.6/src/gallium/drivers/[q-r]*' --exclude='mesa-26.2.6/src/gallium/drivers/[t-z]*' \
         --exclude='mesa-26.2.6/src/amd' --exclude='mesa-26.2.6/src/intel' --exclude='mesa-26.2.6/src/nouveau' \
         --exclude='mesa-26.2.6/src/freedreno' --exclude='mesa-26.2.6/src/imagination' \
         --exclude='mesa-26.2.6/src/broadcom' --exclude='mesa-26.2.6/src/asahi' \
         --exclude='mesa-26.2.6/src/microsoft' --exclude='mesa-26.2.6/src/virtio' \
         --exclude='mesa-26.2.6/src/etnaviv' --exclude='mesa-26.2.6/src/kosmickrisp'
      tar tJf "$T" | grep '/$' | (cd "$OUT" && xargs mkdir -p)
      for p in $PATCHES; do
         patch -s -p1 -d "$MESA_SRC" < "$ROOT/tools/ios27/mesa-ios/$p.patch"
      done
      patch -s -p1 -d "$MESA_SRC" < "$ROOT/tools/mesa/air-frontend.patch"
      ln -sfn "$AIR_DIR" "$MESA_SRC/src/compiler/air"
      [ -n "${MESA_TARBALL:-}" ] || rm -f "$T"
      echo "$want" > "$stamp"
   fi

   if [ ! -f "$MESA_BUILD/build.ninja" ]; then
      meson setup "$MESA_BUILD" "$MESA_SRC" --buildtype=debugoptimized -Dplatforms= \
         -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dglx=disabled -Degl=disabled \
         -Dgbm=disabled -Dopengl=true -Dgles1=disabled -Dgles2=disabled -Dzstd=disabled \
         -Dxmlconfig=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
         -Dglvnd=disabled -Dvideo-codecs= -Dtools=panfrost -Dbuild-tests=false \
         -Dllvm=disabled -Dshader-cache=disabled -Dlmsensors=disabled >"$OUT/meson.log" 2>&1 || {
         tail -30 "$OUT/meson.log" >&2
         exit 1
      }
   fi
}

if ! find_mesa; then
   exit 0
fi

LIBS="src/compiler/air/libair.a \
src/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
src/panfrost/compiler/midgard/libpanfrost_midgard.a \
src/panfrost/compiler/libpanfrost_compiler.a \
src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a \
src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a \
src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a \
src/panfrost/lib/libpan-arch-v6.a \
src/panfrost/lib/libpan-format-v6.a \
src/panfrost/lib/libpanfrost_lib.a \
src/panfrost/genxml/libpanfrost_decode.a \
src/panfrost/genxml/libpandecode-arch-v6.a \
src/panfrost/model/libpanfrost_model_lib.a \
src/panfrost/shared/libpanfrost_shared.a \
src/compiler/nir/libnir.a \
src/compiler/libcompiler.a \
src/util/libmesa_util.a \
src/util/blake3/libblake3.a \
src/c11/impl/libmesa_util_c11.a"

ninja -C "$MESA_BUILD" src/compiler/air/air2nir $LIBS

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

CFLAGS=$(python3 - "$MESA_BUILD" "$AIR_DIR" <<'EOF'
import json, os, shlex, sys
build, air_dir = sys.argv[1], sys.argv[2]
for e in json.load(open(os.path.join(build, "compile_commands.json"))):
    if e["file"].endswith("src/panfrost/lib/pan_desc.c") and "libpan-arch-v6" in e["command"]:
        args = shlex.split(e["command"])
        break
else:
    sys.exit("bifrost-check: no v6 compile command in compile_commands.json")
keep = []
for a in args:
    if a.startswith("-I"):
        keep.append("-I" + os.path.normpath(os.path.join(e["directory"], a[2:])))
    elif a.startswith("-D") and not a.startswith("-DPAN_ARCH"):
        keep.append(a)
keep.append("-I" + os.path.join(build, "src/panfrost/lib"))
keep.append("-I" + air_dir)
print(" ".join(shlex.quote(k) for k in keep))
EOF
)

LFLAGS=""
for l in $LIBS; do LFLAGS="$LFLAGS $MESA_BUILD/$l"; done
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_bifrost_sweep.c" \
   -o "$WORK/air_bifrost_sweep" $LFLAGS $LFLAGS -lz -lm -lpthread

if [ -n "$METALLIB" ]; then
   "$WORK/air_bifrost_sweep" "$METALLIB"
   exit 0
fi

[ -n "$LLVM_AS" ] || { echo "bifrost-check: llvm-as not found" >&2; exit 1; }

BC_DIR="$WORK/bc"
mkdir -p "$BC_DIR"
for f in $(find "$ROOT/tools/metal/air" "$ROOT/tools/air" "$ROOT/hakios-metal/tools/kernels" -name '*.ll' | sort); do
   b=$(basename "$f" .ll)
   "$LLVM_AS" -o "$BC_DIR/$b.bc" "$f"
done

export AIR2NIR="$MESA_BUILD/src/compiler/air/air2nir"
export LLVM_DIS
echo "== AIR frontend reader check =="
bash "$ROOT/tools/air/reader-check.sh" "$BC_DIR" | tail -4
echo "== AIR argument buffer layout check =="
python3 "$ROOT/tools/air/argbuflen.py" "$BC_DIR"/*.bc
echo "== AIR -> NIR (validated) -> Mali-G72 Bifrost v6 sweep =="
"$WORK/air_bifrost_sweep" "$BC_DIR"/*.bc | tee "$WORK/sweep.log"

summary=$(grep '^SWEEP_SUMMARY ' "$WORK/sweep.log")
ok=$(printf '%s\n' "$summary" | sed -n 's/.*ok=\([0-9]*\).*/\1/p')
asserted=$(printf '%s\n' "$summary" | sed -n 's/.*asserted=\([0-9]*\).*/\1/p')
[ "${ok:-0}" -ge 83 ] || { echo "bifrost-check: expected >= 83 compiled shaders, got ${ok:-0}" >&2; exit 1; }
[ "${asserted:-1}" -eq 0 ] || { echo "bifrost-check: expected 0 asserted shaders, got ${asserted:-?}" >&2; exit 1; }

echo "== AIR shapes refused before the compiler asserts (#869) =="
# an insertelement into a <6 x float> (iOS 27.3's MLX kernels, #869) asserted in nir_op_vec: refused by name now
grep -q "^REFUSED $BC_DIR/vec6_insert_cs.bc .*a vector of 6 components" "$WORK/sweep.log" ||
   { echo "bifrost-check: vec6_insert_cs was not refused for its <6 x float>" >&2; grep "vec6_insert_cs" "$WORK/sweep.log" >&2; exit 1; }
grep -q "^REFUSED $BC_DIR/stage_in_cs.bc .*a kernel's \[\[stage_in\]\]" "$WORK/sweep.log" ||
   { echo "bifrost-check: stage_in_cs was not refused for its [[stage_in]]" >&2; grep "stage_in_cs" "$WORK/sweep.log" >&2; exit 1; }
grep -q "^OK $BC_DIR/stage_in_unused_cs.bc " "$WORK/sweep.log" ||
   { echo "bifrost-check: stage_in_unused_cs (a [[stage_in]] never read) did not compile" >&2; grep "stage_in_unused_cs" "$WORK/sweep.log" >&2; exit 1; }
echo "bifrost-check: a <6 x float> insertelement and a kernel's [[stage_in]] read refused, not asserted; one never read compiles"

echo "== AIR shapes the device's shaders need (mali-metal native gaps) =="
# Each of these was a refusal that sent a process to metal2vulkan; each must compile.
for n in fc_iface_fs ptrsel_fs aggphi_fs sincos_fs; do
   grep -q "^OK $BC_DIR/$n.bc " "$WORK/sweep.log" ||
      { echo "bifrost-check: $n did not compile" >&2; exit 1; }
done
nir=$("$AIR2NIR" "$BC_DIR/sincos_fs.bc" sincos_fs 2>&1)
printf '%s\n' "$nir" | grep -q "fsin" && printf '%s\n' "$nir" | grep -q "fcos" ||
   { echo "bifrost-check: sincos_fs lost its sine or its cosine" >&2; exit 1; }
echo "bifrost-check: 4 native-gap shaders compile; sincos keeps both halves"

echo "== AIR abs_diff without modulo overflow =="
# Metal's abs_diff is |x - y| read as unsigned: char 100,-100 -> 200, INT_MAX,INT_MIN -> 0xffffffff,
# uint 1,0xffffffff -> 0xfffffffe, short 30000,-30000 -> 60000. iabs(x - y) gave 56, 1, -, 5536.
got=$("$AIR2NIR" --eval "$BC_DIR/absdiff_fs.bc" 2>&1 | sed -n 's/^  out  *//p')
[ "$got" = "4294967295 200 4294967294 60000" ] ||
   { echo "bifrost-check: abs_diff folded to '$got', want '4294967295 200 4294967294 60000'" >&2; exit 1; }
echo "bifrost-check: abs_diff exact on 4 overflow cases"

echo "== AIR median3 on float and integer operands =="
got=$("$AIR2NIR" --eval "$BC_DIR/fmed3_fs.bc" 2>&1 | sed -n 's/^  out  *//p')
[ "$got" = "1 10 4294967286 500000" ] ||
   { echo "bifrost-check: fmed3 folded to '$got', want '1 10 4294967286 500000'" >&2; exit 1; }
echo "bifrost-check: median3 exact on float16, float32, signed and unsigned int32"

echo "== AIR ctz, clz and popcount on a 16-bit operand =="
# Metal's result is the operand's type; ctz.i16 asserted in nir_builder (MPSMatrix, iOS 27.3, #869)
got=$("$AIR2NIR" --eval "$BC_DIR/bitcount16_fs.bc" 2>&1 | sed -n 's/^  out  *//p')
[ "$got" = "8 16 15 16" ] ||
   { echo "bifrost-check: bitcount16 folded to '$got', want '8 16 15 16'" >&2; exit 1; }
grep -q "^OK $BC_DIR/bitcount16_fs.bc " "$WORK/sweep.log" ||
   { echo "bifrost-check: bitcount16_fs did not compile" >&2; exit 1; }
echo "bifrost-check: ctz(256)=8, ctz(0)=16, clz(1)=15, popcount(0xffff)=16 at 16 bits"
grep -q "^OK $BC_DIR/ret_u8_cs.bc " "$WORK/sweep.log" ||
   { echo "bifrost-check: ret_u8_cs (a called function returning a uchar) did not compile" >&2; grep ret_u8_cs "$WORK/sweep.log" >&2; exit 1; }
echo "bifrost-check: a called function's uchar return compiles"

echo "== AIR bitcode & metallib fuzz robustness check =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_fuzz_test.c" \
   -o "$WORK/air_fuzz_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_fuzz_test" "$BC_DIR" 2000

echo "== AIR metallib function list: missing and zero MDSZ =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_metallib_test.c" \
   -o "$WORK/air_metallib_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_metallib_test"

echo "== AIR function constant specialisation check =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_fc_test.c" \
   -o "$WORK/air_fc_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_fc_test" "$BC_DIR/fc_specialize_fs.bc"

echo "== AIR function-constant interface check =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_fcif_test.c" \
   -o "$WORK/air_fcif_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_fcif_test" "$BC_DIR/fc_iface_fs.bc"

echo "== AIR linked visible function check =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_linked_test.c" \
   -o "$WORK/air_linked_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_linked_test" "$BC_DIR/linked_fs.bc" "$BC_DIR/linked_tint.bc" "$BC_DIR/linked_fc_fs.bc"

echo "== AIR quad-group inputs =="
# [[thread_index_in_quadgroup]], [[quadgroup_index_in_threadgroup]], [[threads_per_quadgroup]],
# [[quadgroups_per_threadgroup]]: translated (main refused the kernel at the interface) and compiled.
grep -q "^OK $BC_DIR/quad_ids.bc " "$WORK/sweep.log" ||
   { echo "bifrost-check: quad_ids did not compile" >&2; exit 1; }
nir=$("$AIR2NIR" "$BC_DIR/quad_ids.bc" quad_ids 2>&1)
for want in "@load_subgroup_invocation" "(0x3)" "@load_subgroup_id" "@load_workgroup_size"; do
   printf '%s\n' "$nir" | grep -qF "$want" ||
      { echo "bifrost-check: quad_ids NIR has no $want" >&2; exit 1; }
done
echo "bifrost-check: quad-group inputs translate and compile"

echo "== AIR compare-exchange =="
# translated, compiled for Bifrost, and run word by word (a swapped operand or a lost write-back compiles too)
for n in cas_device_cs cas_threadgroup_cs; do
   grep -q "^OK $BC_DIR/$n.bc " "$WORK/sweep.log" ||
      { echo "bifrost-check: $n did not compile" >&2; grep "$n" "$WORK/sweep.log" >&2; exit 1; }
done
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_cas_test.c" \
   -o "$WORK/air_cas_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_cas_test" "$BC_DIR/cas_device_cs.bc" "$BC_DIR/cas_threadgroup_cs.bc" "$BC_DIR/cas_ordered_cs.bc"

echo "== AIR vertex amplification inputs =="
got=$("$AIR2NIR" --eval "$BC_DIR/amplification_fs.bc" 2>&1 | sed -n 's/^  out  *//p')
[ "$got" = "0 1 11 12" ] ||
   { echo "bifrost-check: amplification id and count are '$got', want '0 1 11 12'" >&2; exit 1; }
grep -q "^REFUSED $BC_DIR/amplification_cs.bc .*air.amplification_id" "$WORK/sweep.log" ||
   { echo "bifrost-check: an amplification_id in a kernel was not refused" >&2; exit 1; }
echo "bifrost-check: [[amplification_id]] is 0 and [[amplification_count]] 1; a kernel's is refused"

echo "== AIR clip_distance vertex outputs =="
nir6=$("$AIR2NIR" "$BC_DIR/clip_dist_vs.bc" clip6_vs 2>&1)
printf '%s\n' "$nir6" | grep -q "VARYING_SLOT_CLIP_DIST0" && printf '%s\n' "$nir6" | grep -q "VARYING_SLOT_CLIP_DIST1" ||
   { echo "bifrost-check: clip6_vs missing CLIP_DIST0 or CLIP_DIST1" >&2; exit 1; }
nir1=$("$AIR2NIR" "$BC_DIR/clip_dist_vs.bc" clip1_vs 2>&1)
printf '%s\n' "$nir1" | grep -q "VARYING_SLOT_CLIP_DIST0" ||
   { echo "bifrost-check: clip1_vs missing CLIP_DIST0" >&2; exit 1; }
echo "bifrost-check: clip_distance scalar and array outputs translate and compile"

echo "== AIR shader constant data check =="
eval cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits \
   -Wno-missing-field-initializers $CFLAGS "$AIR_DIR/air_const_test.c" \
   -o "$WORK/air_const_test" $LFLAGS $LFLAGS -lz -lm -lpthread
"$WORK/air_const_test" "$BC_DIR/const_table_dyn_fs.bc" "$BC_DIR/tri_hcolor_fs.bc"
