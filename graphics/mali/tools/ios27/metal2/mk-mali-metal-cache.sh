#!/bin/bash
# mk-mali-metal-cache.sh MM_PIPELINES QUARTZCORE_METALLIB JOURNAL[:JOURNAL...] OUT [LIBMALI_METAL_DYLIB]
#   The native Metal driver's warm shader cache for the root build (steps.d/82-mtl2-native.sh, WARM_MALI_METAL; default
#   tools/ios27/fullroot/warm-mali-metal, git-ignored). It is compiled from Apple's shader libraries, so it is never in git.
#   MM_PIPELINES        mali-metal's mm-pipelines (make -C mali-metal pipelines; build it on the Mac mini: the phone's dylib is
#                       built with that clang, and its entries are the ones the phone would write -- NATIVE-METAL.md §8)
#   QUARTZCORE_METALLIB the root's System/Library/Frameworks/QuartzCore.framework/default.metallib (read where it lies)
#   JOURNAL             a phone's pipeline journal (SWEET_MTL2_LOG_PIPELINES=1 in mtl2-env; the "R" and "S" lines of
#                       /var/local/m2v-cache/u<uid>/pipelines.log, or the pipelines.log the phone agents pull). Several,
#                       joined by ':', are made as one union (a line made twice is made once): the last cache's journals
#                       and a phone's own lines pulled before a reinstall, so the union grows.
#   OUT                 written: OUT/*.bin and OUT/MANIFEST ("quartzcore <sha256>", "entries <n>", "mali_metal <sha256>" when
#                       LIBMALI_METAL_DYLIB is given, "libraries <n>" and "kernels <made>" with MM_CACHE_ROOT; after a
#                       compiler crash also "aborted <n>" and one "aborted-library <path> <why>" a library skipped;
#                       "switches <MM_* sorted>" or "switches none": the driver switches it was made with). Step 82 and
#                       gate/channel/mkroot.sh install it only on a root whose default.metallib (and bundle) match, and
#                       mkroot only where the root's own mtl2-env has the same MM_* switches (ch-27_3-b, 19 Dec 2026: a
#                       cache made under the base root's mtl2-env went onto a root given another one).
#   MM_CACHE_ROOT=DIR   the root (mounted read-only): every .metallib under it is offered too, after QuartzCore's, and a
#                       journal line's function is made from the first library that has it. The journal does not say which
#                       library a function came from, and the key is the function's bitcode, not its library. Without it
#                       only QuartzCore's functions are made: SpringBoard's RenderBox (uber_vertex, path_*) and SiriUICore
#                       pipelines and cameracaptured's (NRFV1, MPSImage, CoreImage, the Cinematic frameworks) were refused
#                       here ("no function ... in the library") and compiled on the phone at every fresh root's first boot.
#                       The root's /private/var/local/mtl2-env MM_* switches (MM_VISIBLE, MM_DEPTH, MM_MSAA ...) are used
#                       as the phone uses them: without MM_VISIBLE=1 a kernel writing a texture is refused here.
#   MM_CACHE_KERNELS    with MM_CACHE_ROOT: "all" (the default) makes every kernel of every library as a compute
#                       pipeline (keyed by the function alone, no layout: the entry newComputePipelineStateWithFunction:
#                       looks up; the journal has no compute pipelines); "none"; or a file of library paths (one a line,
#                       as found under MM_CACHE_ROOT) whose kernels are made. A kernel its process specializes with
#                       constant values has another key and is still compiled on the phone.
#   MM_CACHE_ISOLATE=1  with MM_CACHE_ROOT (off by default): each kernel compiled in a process of its own
#                       (MM_PIPELINES_ISOLATE=1), so a compiler that dies costs that kernel, not its library; MANIFEST
#                       says "died <n>" and one "died-why <count> <why> (e.g. <function>)" a reason.
set -euo pipefail
[[ $# -ge 4 ]] || { sed -n 2,38p "$0" >&2; exit 2; }
MP=$1 QC=$2 J=$3 OUT=$4 LIB=${5:-}
ROOT=${MM_CACHE_ROOT:-} KERNELS=${MM_CACHE_KERNELS:-all}
. "$(cd "$(dirname "$0")/../.." && pwd)/lib/sh/sha256.sh"     # sha
T=$(mktemp -d "${TMPDIR:-/tmp}/mk-mali-metal-cache.XXXXXX"); trap 'rm -rf "$T"' EXIT

# the journals' union, in the order given (mm-pipelines makes each distinct line once)
IFS=: read -r -a JS <<<"$J"
for j in "${JS[@]}"; do [[ -f $j ]] || { echo "mk-mali-metal-cache: no journal $j" >&2; exit 2; }; cat "$j"; echo; done > "$T/journal.log"
[[ ${#JS[@]} -le 1 ]] || echo "mk-mali-metal-cache: ${#JS[@]} journals, $(grep -c '^R ' "$T/journal.log") R lines"

LIBS=$QC nlibs=1 envs=()
if [[ -n $ROOT ]]; then
	[[ -d $ROOT/System/Library ]] || { echo "mk-mali-metal-cache: MM_CACHE_ROOT $ROOT is not a root" >&2; exit 2; }
	{ echo "$QC"; find "$ROOT" -name '*.metallib' -type f 2>/dev/null | LC_ALL=C sort | grep -vxF "$QC" || true; } > "$T/libraries"
	nlibs=$(wc -l < "$T/libraries" | tr -d ' ')
	LIBS=@$T/libraries
	case $KERNELS in
	all) envs+=(MM_PIPELINES_KERNELS=1) ;;
	none) ;;
	*) [[ -f $KERNELS ]] || { echo "mk-mali-metal-cache: MM_CACHE_KERNELS $KERNELS: no such file" >&2; exit 2; }
	   envs+=("MM_PIPELINES_KERNELS=$KERNELS") ;;
	esac
	[[ ${MM_CACHE_ISOLATE:-0} != 1 || $KERNELS == none ]] || envs+=(MM_PIPELINES_ISOLATE=1)
	E=$ROOT/private/var/local/mtl2-env
	if [[ -f $E ]]; then
		while IFS= read -r l; do envs+=("$l"); done < <(grep -E '^MM_[A-Z0-9_]+=[^ ]*$' "$E" || true)
	else
		echo "mk-mali-metal-cache: $E missing: the driver's default switches (a kernel writing a texture is refused)" >&2
	fi
	echo "mk-mali-metal-cache: $nlibs libraries from $ROOT; kernels: $KERNELS; switches: ${envs[*]:-none}"
fi

rc=0; env ${envs[@]+"${envs[@]}"} MM_PIPELINES_CACHE="$T" "$MP" "$LIBS" "$T/journal.log" > "$T/out" || rc=$?
grep -E 'libraries|R lines|after the first|kernels:|shader cache' "$T/out" || true
# A compiler that dies on one library's kernel (an assertion of the host Mesa: 13 of 24C69's libraries, 19 Dec 2026) must not
# cost every kernel after it: the journal again without kernels, then each library's kernels in a process of its own; the
# libraries that die are skipped and named in MANIFEST ("aborted <n>", "aborted-library <path> <why>").
KMADE=""
if [[ $rc -ge 128 && -n $ROOT && $KERNELS != none ]]; then
	echo "mk-mali-metal-cache: mm-pipelines died (exit $rc): the journal without kernels, then one library's kernels a process" >&2
	nok=(); for e in ${envs[@]+"${envs[@]}"}; do [[ $e == MM_PIPELINES_KERNELS=* ]] || nok+=("$e"); done
	rc=0; env ${nok[@]+"${nok[@]}"} MM_PIPELINES_CACHE="$T" "$MP" "$LIBS" "$T/journal.log" > "$T/out" || rc=$?
	if [[ $KERNELS == all ]]; then cp "$T/libraries" "$T/klibs"; else cp "$KERNELS" "$T/klibs"; fi
	printf '\n' > "$T/nojournal.log"; KMADE=0; : > "$T/aborted"
	while IFS= read -r l; do [[ -n $l ]] || continue; printf '%s\n' "$l" > "$T/one"; r=0
		env ${nok[@]+"${nok[@]}"} MM_PIPELINES_KERNELS="$T/one" MM_PIPELINES_CACHE="$T" "$MP" "@$T/one" "$T/nojournal.log" > "$T/out.k" 2>&1 || r=$?
		k=$(sed -n 's/^mm-pipelines: kernels: [0-9]* in [0-9]* libraries: \([0-9]*\) made.*/\1/p' "$T/out.k" | head -1); KMADE=$((KMADE + ${k:-0}))
		[[ $r -lt 128 ]] || printf 'aborted-library %s %s\n' "${l#"$ROOT"}" "$(grep -m1 -E 'Assertion|abort|fault' "$T/out.k" | cut -c1-160 || echo "exit $r")" >> "$T/aborted"
	done < "$T/klibs"
	echo "mk-mali-metal-cache: kernels one library a process: $KMADE made; $(wc -l < "$T/aborted" | tr -d ' ') libraries skipped (the compiler died):" >&2
	sed 's/^aborted-library /  /' "$T/aborted" >&2
fi
[[ $rc == 0 ]] || echo "mk-mali-metal-cache: mm-pipelines exit $rc: some pipelines were not built (their entries are missing; the phone compiles them)" >&2
[[ $rc != 2 ]] || { tail -5 "$T/out" >&2; exit 1; }
n=$(find "$T/mali-metal" -name '*.bin' 2>/dev/null | wc -l | tr -d ' ')
[[ $n -gt 0 ]] || { echo "mk-mali-metal-cache: no entries written" >&2; exit 1; }
rm -rf "$OUT"; mkdir -p "$OUT"; find "$T/mali-metal" -name '*.bin' -exec sh -c 'cp "$@" "$0"' "$OUT" {} +
{ echo "quartzcore $(sha "$QC" | cut -d' ' -f1)"; echo "entries $n"; [[ -z $LIB ]] || echo "mali_metal $(sha "$LIB" | cut -d' ' -f1)"
  [[ -z $ROOT ]] || { echo "libraries $nlibs"
	if [[ -n $KMADE ]]; then echo "kernels $KMADE"; echo "aborted $(wc -l < "$T/aborted" | tr -d ' ')"; cat "$T/aborted"
	else sed -n 's/^mm-pipelines: kernels: [0-9]* in [0-9]* libraries: \([0-9]*\) made.*/kernels \1/p' "$T/out"; fi
	sed -n 's/^mm-pipelines: kernels: \([0-9]*\) the compiler died on.*/died \1/p' "$T/out"
	sed -n 's/^mm-pipelines: *\([0-9]*\) x the compiler died: \(.*\)  \[e\.g\. \(.*\)\]$/died-why \1 \2 (e.g. \3)/p' "$T/out" | cut -c1-240; }
  echo "journal $(sha "$T/journal.log" | cut -d' ' -f1)"
  sw=$(for e in ${envs[@]+"${envs[@]}"}; do [[ $e == MM_PIPELINES_* ]] || echo "$e"; done | sort | paste -sd' ' -)
  echo "switches ${sw:-none}"; } > "$OUT/MANIFEST"
echo "mk-mali-metal-cache: $n entries in $OUT"; cat "$OUT/MANIFEST"
