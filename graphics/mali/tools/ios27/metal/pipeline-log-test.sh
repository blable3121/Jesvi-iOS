#!/bin/sh
# tools/ios27/metal/pipeline-log-test.sh: in the frontend (tools/ios27/metal2/NativeBridgeMetalFrontend.mm, as mk-bundle27.sh
# builds it), every way a pipeline creation fails is logged with its reason under NBLOG_PIPELINE's own budget (N11: N10.2's
# abort, "Metal failed to build render pipeline", had its reason only in a scan of backboardd's memory, NBLOG's 64 lines spent).
#   1. no pipeline refusal goes through NBLOG (whose 64 lines run out), and NBLOG_PIPELINE has its own counter;
#   2. in sweetRenderPipeline and the two synchronous compute creations, every failed return is on a line, or after a line of
#      the same block, that calls NBLOG_PIPELINE.
# The twin: the same checks on a copy whose NBLOG_PIPELINE calls are plain NBLOG and which has no counter of its own must fail
# (else they check nothing). Until 11 December the twin was the frontend without patches/frontend-pipeline-log.diff; that
# change is in the source now.
# Linux or macOS; needs awk and sed.   sh tools/ios27/metal/pipeline-log-test.sh
set -u
M=$(cd "$(dirname "$0")" && pwd); SB=$(cd "$M/../../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/sb-pipeline-log.XXXXXX"); trap 'rm -rf "$T"' EXIT

# check <frontend.mm>: prints each problem, exit status 0 when none
check() {
	f=$1; bad=0
	if grep -n 'NBLOG(@"native-metal: [a-z]* pipeline' "$f"; then echo "  ^ a pipeline refusal through NBLOG (64 lines a process)"; bad=1; fi
	grep -q 'gPipelineLogged.fetch_add' "$f" || { echo "  no NBLOG_PIPELINE budget of its own"; bad=1; }
	awk '
	/^static NBRenderPipeline \*sweetRenderPipeline\(/ || /^- \(id<MTLComputePipelineState>\)newComputePipelineStateWith(Function|Descriptor):.*options:\(MTLPipelineOption\)options$/ { inf=1; logged=0; name=$0; next }
	inf && /^}/ { inf=0; next }
	inf && /NBLOG_PIPELINE/ { logged=1 }
	inf && /return nil;|return \(NBRenderPipeline \*\)nbFailed|return nbFailed/ {
		if (!logged) { printf "  unlogged failure: %s\n    in %s\n", $0, substr(name, 1, 100); bad=1 }
	}
	inf && /^ [^ ]/ && !/NBLOG_PIPELINE/ && !/return nil;/ { logged=0 }
	inf && /^ if\(/ && /NBLOG_PIPELINE/ { logged=1 }
	END { exit bad }' "$f" || bad=1
	return $bad
}

F=$SB/tools/ios27/metal2/NativeBridgeMetalFrontend.mm
# the twin: the pipeline log taken back to NBLOG, its counter gone
sed -e 's/NBLOG_PIPELINE(/NBLOG(/g' -e 's/NBLOG_PIPELINE/NBLOG/g' -e 's/gPipelineLogged\.fetch_add/gLogged.fetch_add/g' "$F" > "$T/without.mm"
fail=0
echo "-- the frontend as mk-bundle27.sh builds it"
if check "$F"; then echo "   every pipeline failure is logged under NBLOG_PIPELINE"; else fail=1; fi
echo "-- twin: with the pipeline log taken back to NBLOG the check must fail"
if check "$T/without.mm" > "$T/twin.out"; then echo "   it passed: the check sees nothing"; fail=1; else echo "   it fails ($(grep -c . "$T/twin.out") lines), as it should"; fi
[ $fail -eq 0 ] && echo "pipeline-log-test: ok" || echo "pipeline-log-test: FAILED"
exit $fail
