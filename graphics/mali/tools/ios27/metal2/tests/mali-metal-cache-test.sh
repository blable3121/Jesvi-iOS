#!/bin/bash
# mali-metal-cache-test.sh: mk-mali-metal-cache.sh's plumbing with a stand-in mm-pipelines (no Mesa, no root image; CI).
#   Checks: one journal as before (QuartzCore's library alone, no kernels, MANIFEST quartzcore/entries/mali_metal); several
#   journals made as one union; MM_CACHE_ROOT offers every .metallib of the root after QuartzCore's (once), passes the
#   root's mtl2-env MM_* switches and MM_PIPELINES_KERNELS, and the MANIFEST says how many libraries and kernels;
#   MM_CACHE_KERNELS=none and a list file; a missing journal or a root that is not one stops it; mm-pipelines' usage
#   error (exit 2) stops it, a pipeline it could not build (exit 1) does not; a compiler that dies on one library's
#   kernels (exit >= 128) costs only that library, named in MANIFEST.
#   mm-pipelines itself (several libraries, the kernels) is checked by make -C mali-metal pipelines.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
MK=$H/mk-mali-metal-cache.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "mali-metal-cache-test: FAIL: $*"; exit 1; }
. "$H/../../lib/sh/sha256.sh"     # sha

# The stand-in: records its arguments, the journal and its environment, writes one entry a distinct R line and one a
# kernel library, prints what mm-pipelines prints. MM_FAKE_EXIT: its exit status.
cat > "$T/mm-pipelines" <<'EOF'
#!/bin/bash
echo "$1" > "$MM_FAKE_LOG.args"; cp "$2" "$MM_FAKE_LOG.journal"; env | grep -E '^MM_' | sort > "$MM_FAKE_LOG.env"
if [[ $1 == @* ]]; then cp "${1#@}" "$MM_FAKE_LOG.libraries"; n=$(wc -l < "${1#@}" | tr -d ' '); else n=1; fi
mkdir -p "$MM_PIPELINES_CACHE/mali-metal"
i=0; while IFS= read -r l; do i=$((i+1)); : > "$MM_PIPELINES_CACHE/mali-metal/r$i.bin"; done < <(grep '^R ' "$2" | sed 's/.*label=//' | sort -u)
echo "mm-pipelines: $n libraries (9 functions), 0 not readable"
echo "mm-pipelines: $(grep -c '^R ' "$2") R lines, $i distinct pipelines: $i built, 0 refused, 0 failed, 0 unreadable lines"
if [[ -n ${MM_PIPELINES_KERNELS:-} ]]; then
	kl=${1#@}; [[ $MM_PIPELINES_KERNELS == 1 ]] || kl=$MM_PIPELINES_KERNELS
	if [[ -n ${MM_FAKE_ABORT:-} && ${MM_PIPELINES_ISOLATE:-} == 1 ]] && grep -q "$MM_FAKE_ABORT" "$kl"; then
		k=$n; [[ $MM_PIPELINES_KERNELS == 1 ]] || k=$(wc -l < "$MM_PIPELINES_KERNELS" | tr -d ' ')
		for j in $(seq 2 "$k"); do : > "$MM_PIPELINES_CACHE/mali-metal/k$j.bin"; done
		echo "mm-pipelines: kernels: $k in $k libraries: $((k - 1)) made, 0 refused, 0 failed, 1 ms"
		echo "mm-pipelines: kernels: 1 the compiler died on, each in its own process"
		echo "mm-pipelines:      1 x the compiler died: Assertion failed: bit_size == 32 (nir_builder.h)  [e.g. path_fill]"
		exit 1; fi
	if [[ -n ${MM_FAKE_ABORT:-} && $1 == @* ]] && grep -q "$MM_FAKE_ABORT" "$kl"; then
		echo "Assertion failed: bit_size == 32 (nir_builder.h)" >&2; exit 134; fi
	k=$n; [[ $MM_PIPELINES_KERNELS == 1 ]] || k=$(wc -l < "$MM_PIPELINES_KERNELS" | tr -d ' ')
	for j in $(seq 1 "$k"); do : > "$MM_PIPELINES_CACHE/mali-metal/k$j.bin"; done
	echo "mm-pipelines: kernels: $k in $k libraries: $k made, 0 refused, 0 failed, 1 ms"
fi
exit "${MM_FAKE_EXIT:-0}"
EOF
chmod +x "$T/mm-pipelines"
export MM_FAKE_LOG=$T/fake
mkdir -p "$T/root/System/Library/Frameworks/QuartzCore.framework" "$T/root/System/Library/PrivateFrameworks/RenderBox.framework" \
	"$T/root/System/Library/VideoProcessors/NRFV1.bundle" "$T/root/private/var/local"
QC=$T/root/System/Library/Frameworks/QuartzCore.framework/default.metallib
echo qc > "$QC"; echo rb > "$T/root/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"
echo nrf > "$T/root/System/Library/VideoProcessors/NRFV1.bundle/default.metallib"
printf 'SWEET_MTL2_DEXR=1\nMM_LAZY_HEAP=1\nMM_VISIBLE=1\nMM_DEPTH=1\n# MM_NOT=1\n' > "$T/root/private/var/local/mtl2-env"
echo dylib > "$T/libmali_metal.dylib"
printf 'S t=1 us=1 ok=1 name=uber_fragment->fa16 k=#0:36:00 | qc\nR t=2 ok=1 label=a | v uber_vertex  | f fa16  | qc\nR t=3 ok=1 label=b | v VfxXh  | f A2Xghfc  | qc\n' > "$T/j1.log"
printf 'R t=9 ok=1 label=b | v VfxXh  | f A2Xghfc  | qc\nR t=4 ok=1 label=c | v FusionVert  | f FuseChromaBand_Frag  | qc\n' > "$T/j2.log"

# 1. one journal, no root: as before
out=$(bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w1" "$T/libmali_metal.dylib")
[[ $(cat "$T/fake.args") == "$QC" ]] || fail "no root: QuartzCore's library alone: $(cat "$T/fake.args")"
! grep -q MM_PIPELINES_KERNELS "$T/fake.env" || fail "no root: no kernels"
! grep -q MM_VISIBLE "$T/fake.env" || fail "no root: no switches"
grep -qx "quartzcore $(sha "$QC" | cut -d' ' -f1)" "$T/w1/MANIFEST" || fail "manifest quartzcore: $(cat "$T/w1/MANIFEST")"
grep -qx "entries 2" "$T/w1/MANIFEST" || fail "manifest entries: $out"
grep -qx "mali_metal $(sha "$T/libmali_metal.dylib" | cut -d' ' -f1)" "$T/w1/MANIFEST" || fail "manifest mali_metal"
! grep -q '^libraries' "$T/w1/MANIFEST" || fail "no root: no libraries line"
[[ $(ls "$T/w1"/*.bin | wc -l | tr -d ' ') == 2 ]] || fail "two entries"

# 2. two journals and the root
out=$(MM_CACHE_ROOT=$T/root bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log:$T/j2.log" "$T/w2" "$T/libmali_metal.dylib")
grep -q "2 journals, 4 R lines" <<<"$out" || fail "union: $out"
[[ $(grep -c '^R ' "$T/fake.journal") == 4 && $(grep -c '^S ' "$T/fake.journal") == 1 ]] || fail "the union's lines"
[[ $(cat "$T/fake.args") == "@"* ]] || fail "root: a library list: $(cat "$T/fake.args")"
[[ $(head -1 "$T/fake.libraries") == "$QC" ]] || fail "QuartzCore first: $(cat "$T/fake.libraries")"
[[ $(wc -l < "$T/fake.libraries" | tr -d ' ') == 3 && $(grep -c QuartzCore "$T/fake.libraries") == 1 ]] || fail "every library once: $(cat "$T/fake.libraries")"
grep -q 'NRFV1.bundle/default.metallib' "$T/fake.libraries" && grep -q 'RenderBox' "$T/fake.libraries" || fail "the root's libraries"
grep -qx MM_PIPELINES_KERNELS=1 "$T/fake.env" || fail "kernels by default: $(cat "$T/fake.env")"
grep -qx MM_VISIBLE=1 "$T/fake.env" && grep -qx MM_DEPTH=1 "$T/fake.env" && grep -qx MM_LAZY_HEAP=1 "$T/fake.env" || fail "the root's switches: $(cat "$T/fake.env")"
! grep -q 'MM_NOT\|SWEET' "$T/fake.env" || fail "only the MM_ switches: $(cat "$T/fake.env")"
grep -qx "entries 6" "$T/w2/MANIFEST" && grep -qx "libraries 3" "$T/w2/MANIFEST" && grep -qx "kernels 3" "$T/w2/MANIFEST" ||
	fail "manifest with a root: $(cat "$T/w2/MANIFEST")"
grep -qx "quartzcore $(sha "$QC" | cut -d' ' -f1)" "$T/w2/MANIFEST" || fail "manifest quartzcore with a root"
grep -q "^journal [0-9a-f]\{64\}$" "$T/w2/MANIFEST" || fail "manifest journal"
grep -qx "switches MM_DEPTH=1 MM_LAZY_HEAP=1 MM_VISIBLE=1" "$T/w2/MANIFEST" || fail "manifest switches with a root: $(grep switches "$T/w2/MANIFEST")"
grep -qx "switches none" "$T/w1/MANIFEST" || fail "manifest switches without a root: $(grep switches "$T/w1/MANIFEST")"

# 3. kernels: none, and a list
MM_CACHE_ROOT=$T/root MM_CACHE_KERNELS=none bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w3" >/dev/null
! grep -q MM_PIPELINES_KERNELS "$T/fake.env" || fail "kernels none"
! grep -q '^kernels' "$T/w3/MANIFEST" || fail "kernels none: manifest"
echo "$T/root/System/Library/VideoProcessors/NRFV1.bundle/default.metallib" > "$T/klist"
MM_CACHE_ROOT=$T/root MM_CACHE_KERNELS=$T/klist bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w4" >/dev/null
grep -qx "MM_PIPELINES_KERNELS=$T/klist" "$T/fake.env" && grep -qx "kernels 1" "$T/w4/MANIFEST" || fail "kernels list: $(cat "$T/w4/MANIFEST")"

# 4. what stops it, and what does not
if bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log:$T/nothing.log" "$T/w5" >/dev/null 2>&1; then fail "a missing journal must stop"; fi
if MM_CACHE_ROOT=$T/j1.log bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w5" >/dev/null 2>&1; then fail "a root that is not one must stop"; fi
if MM_FAKE_EXIT=2 bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w5" >/dev/null 2>&1; then fail "mm-pipelines exit 2 must stop"; fi
[[ ! -e $T/w5 ]] || fail "nothing written when it stops"
MM_FAKE_EXIT=1 bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w6" >/dev/null 2>&1 || fail "exit 1 (some pipelines refused) still makes the cache"
grep -qx "entries 2" "$T/w6/MANIFEST" || fail "exit 1: entries"

# 5. the compiler dies on one library's kernels: the others are made, that one is skipped and named
out=$(MM_FAKE_ABORT=RenderBox MM_CACHE_ROOT=$T/root bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w7" 2>&1) ||
	fail "a compiler crash in one library must not stop it: $out"
# the stand-in names a process's kernel entries k1.bin..: the journal's two pipelines and one k1.bin
grep -qx "entries 3" "$T/w7/MANIFEST" || fail "crash: the journal's pipelines: $(cat "$T/w7/MANIFEST")"
grep -qx "kernels 2" "$T/w7/MANIFEST" && grep -qx "aborted 1" "$T/w7/MANIFEST" || fail "crash: kernels/aborted: $(cat "$T/w7/MANIFEST")"
grep -q "^aborted-library /System/Library/PrivateFrameworks/RenderBox.framework/default.metallib Assertion failed: bit_size" \
	"$T/w7/MANIFEST" || fail "crash: the library and why: $(cat "$T/w7/MANIFEST")"
grep -q "1 libraries skipped" <<<"$out" || fail "crash: reported: $out"
MM_FAKE_ABORT=RenderBox MM_CACHE_ROOT=$T/root MM_CACHE_KERNELS=none bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w8" >/dev/null 2>&1 ||
	fail "kernels none: no crash"
! grep -q '^aborted' "$T/w8/MANIFEST" || fail "kernels none: nothing aborted"

# 6. MM_CACHE_ISOLATE=1: each kernel a process (MM_PIPELINES_ISOLATE=1), so the crash costs one kernel, not its library
out=$(MM_CACHE_ISOLATE=1 MM_FAKE_ABORT=RenderBox MM_CACHE_ROOT=$T/root bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w9" 2>&1) ||
	fail "isolate: $out"
grep -qx "MM_PIPELINES_ISOLATE=1" "$MM_FAKE_LOG.env" || fail "isolate: not passed: $(cat "$MM_FAKE_LOG.env")"
! grep -q '^aborted' "$T/w9/MANIFEST" || fail "isolate: a library skipped: $(cat "$T/w9/MANIFEST")"
grep -qx "died 1" "$T/w9/MANIFEST" || fail "isolate: died: $(cat "$T/w9/MANIFEST")"
grep -qx "died-why 1 Assertion failed: bit_size == 32 (nir_builder.h) (e.g. path_fill)" "$T/w9/MANIFEST" ||
	fail "isolate: died-why: $(cat "$T/w9/MANIFEST")"
! grep -q "MM_PIPELINES" <(grep '^switches' "$T/w9/MANIFEST") || fail "isolate: a switch of the cache's making listed as the driver's"
MM_CACHE_ISOLATE=0 MM_CACHE_ROOT=$T/root bash "$MK" "$T/mm-pipelines" "$QC" "$T/j1.log" "$T/w10" >/dev/null 2>&1 || fail "isolate=0"
! grep -q "MM_PIPELINES_ISOLATE" "$MM_FAKE_LOG.env" || fail "isolate off by default: $(cat "$MM_FAKE_LOG.env")"
echo "mali-metal-cache-test: all passed"
