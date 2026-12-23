#!/bin/sh
# tools/ios27/metal/native-dispatch-test.sh: the frontend's per-process driver switch (gen-native-dispatch.py, NATIVE-METAL.md §7)
# on the host, against a stand-in bridge (every nmb_* fails, but for a device named "bridge") and a stand-in mali-metal (the
# generated mmd_abi[] of mali-metal/tools/gen-stubs.py over an eight-call objects file: its device is named "mali-metal", its
# command buffers report the status FAKE_CB_STATUS says; the other 131 calls are the real generated refusals). No Mesa, no
# Metal: cc, python3 and a POSIX shell.
#   sh tools/ios27/metal/native-dispatch-test.sh   (exit 1 on any failed check)
set -e
# macOS's /bin/sh is bash in POSIX mode, where "VAR=x run ..." (run is a function) leaves VAR set and exported for every
# later case (FAKE_NO_GPU=1 then refused every device after it): out of POSIX mode it lasts for that call only, as in dash
[ -z "${BASH_VERSION:-}" ] || set +o posix
M=$(cd "$(dirname "$0")" && pwd); SB=$(cd "$M/../../.." && pwd)
CC=${CC:-cc}
# on Darwin the switch hears UIKit's background notifications through CoreFoundation
LDX=-ldl; [ "$(uname)" != Darwin ] || LDX="-ldl -framework CoreFoundation"
command -v "$CC" >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1 || { echo "native-dispatch-test: no cc or python3: skipped"; exit 0; }
T=$(mktemp -d "${TMPDIR:-/tmp}/sb-native-dispatch.XXXXXX")
trap '[ -n "$KEEP" ] || rm -rf "$T"' EXIT
H=$SB/tools/ios27/metal2/bridge/NativeMetalObjects.h
mkdir -p "$T/gen/bridge" "$T/lib" "$T/var" "$T/native"
cp "$H" "$T/gen/bridge/"
python3 "$M/gen-native-dispatch.py" "$H" "$T/gen" 2>/dev/null

# the stand-in bridge: every nmb_* fails the way the ABI says, but device_open, device_name and last_error
python3 - "$SB" "$H" "$T/bridge.c" <<'EOF'
import importlib.util, os, sys
sb, header, out = sys.argv[1:4]
spec = importlib.util.spec_from_file_location("g", os.path.join(sb, "mali-metal/tools/gen-stubs.py"))
g = importlib.util.module_from_spec(spec); spec.loader.exec_module(g)
special = {
    "nmb_device_open": "static int dev; return (NmbDevice *)&dev;",
    "nmb_device_name": 'return (size_t)snprintf(out, size, "bridge");',
    "nmb_last_error": 'return "bridge: no error";',
}
with open(out, "w") as c:
    c.write('#include <stdio.h>\n#include <stdlib.h>\n#include "bridge/NativeMetalObjects.h"\n#pragma GCC diagnostic ignored "-Wunused-parameter"\n')
    # FAKE_PASS_BYTES: a bridge built from another header revision
    c.write('uint64_t nmbx_pass_descriptor_bytes(void)\n{\n   const char *f = getenv("FAKE_PASS_BYTES");\n'
            '   return f ? strtoull(f, NULL, 10) : sizeof(struct NmbRenderPassDescriptor);\n}\n')
    for ret, name, args in g.prototypes(header):
        sep = "" if ret.endswith("*") else " "
        c.write(f"{ret}{sep}{name}({g.named(args)})\n{{\n   {special.get(name, g.failure(ret, name))}\n}}\n")
EOF

# the stand-in mali-metal: three calls of its own, the generated refusals for the rest, and the error/refusal plumbing of
# mali-metal/src/encoder.c (copied in shape: mm_set_error hands "not supported" errors to the hook)
cat > "$T/native/objects.c" <<'EOF'
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mali_metal.h"
#include "mmd_abi.h"
static char err[256];
static const char *call_;
static void (*hook_)(const char *, const char *);
void mm_set_refusal_hook(void (*h)(const char *, const char *)) { hook_ = h; }
/* mm_log's hook: the stand-in says one line through it at a failed command buffer's error */
static void (*log_)(const char *);
#ifndef NO_LOG_HOOK
void mm_set_log_hook(void (*h)(const char *)) { log_ = h; }
#endif
void mm_set_call(const char *c) { call_ = c; }
const char *mm_last_error(void) { return err; }
void mm_set_error(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(err, sizeof(err), fmt, ap);
   va_end(ap);
   if (hook_ && !strncmp(err, "mali-metal: not supported", 25))
      hook_(call_, err);
   call_ = NULL;
}
NmbDevice *
mmd_device_open(const char *loader, const char *cache)
{
   static int dev;
   if (strcmp(loader, "starbite") || getenv("FAKE_NO_GPU")) {
      mm_set_call("device_open");
      mm_set_error("mali-metal: no Panfrost device (starbite-drm): stand-in");
      return NULL;
   }
   return (NmbDevice *)&dev;
}
size_t
mmd_device_name(const NmbDevice *d, char *out, size_t size)
{
   return (size_t)snprintf(out, size, "mali-metal");
}
const char *
mmd_last_error(void)
{
   return err;
}
/* command buffers: FAKE_CB_STATUS is the status each reports (4 completed by default, 5 an error; 2 running until
 * waited for) */
static int cb_, waited_, cbn_;
NmbCommandBuffer *
mmd_command_buffer_new(NmbQueue *q)
{
   cbn_++;
   /* FAKE_WATCHDOG=N: the Nth command buffer hangs, as objects.c's mo_watchdog_fire ends it: the hook, then exit 70 */
   if (getenv("FAKE_WATCHDOG") && cbn_ == atoi(getenv("FAKE_WATCHDOG"))) {
      if (hook_)
         hook_("command_buffer_wait_scheduled",
               "mali-metal: watchdog: command buffer 7 not scheduled, its queue still for 5.0 s (a hang)");
      fflush(stdout);
      _exit(70);
   }
   return (NmbCommandBuffer *)&cb_;
}
void
mmd_command_buffer_release(NmbCommandBuffer *cb)
{
   printf("RELEASED\n");
}
void
mmd_command_buffer_release_later(NmbCommandBuffer *cb)
{
   printf("RELEASED\n");
}
uint64_t
mmd_command_buffer_status(const NmbCommandBuffer *cb)
{
   /* FAKE_CB_PATTERN: the status of each command buffer in turn, one digit each, the last repeated ("5545") */
   const char *pat = getenv("FAKE_CB_PATTERN");
   if (pat && *pat) {
      const size_t len = strlen(pat), i = cbn_ > 0 ? (size_t)cbn_ - 1 : 0;
      return (uint64_t)(pat[i < len ? i : len - 1] - '0');
   }
   return getenv("FAKE_CB_STATUS") && !waited_ ? strtoull(getenv("FAKE_CB_STATUS"), NULL, 0) : 4;
}
int
mmd_command_buffer_wait(NmbCommandBuffer *cb, uint64_t timeout_ms)
{
   printf("WAITED\n");
   waited_ = 1;
   return 0;
}
size_t
mmd_command_buffer_error(const NmbCommandBuffer *cb, char *out, size_t size)
{
   if (log_)
      log_("mali-metal: hang: pass 0 (stand-in report)");
   return (size_t)snprintf(out, size, "GPU fault 0x58 (stand-in)");
}
EOF
python3 "$SB/mali-metal/tools/gen-stubs.py" "$H" "$T/native/objects.c" "$T/native" 2>/dev/null
NF="-std=c11 -Wall -Werror -Wno-unused-parameter -fPIC -I$SB/mali-metal/include -I$T/gen/bridge -I$T/gen -I$T/native"
$CC $NF -shared -o "$T/lib/libmali_metal.so" "$T/native/objects.c" "$T/native/stubs.c"
# N10's library as the phone had it: no mm_set_log_hook to find (mk-mmtest.sh's export list lacked it)
$CC $NF -DNO_LOG_HOOK -shared -o "$T/libmali_metal-nohook.so" "$T/native/objects.c" "$T/native/stubs.c"

cat > "$T/main.c" <<'EOF'
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "NativeMetalDispatch.h"
/* unbuffered, as the plug-in's write(2)s: an _exit after a line keeps it */
void sm2_logs(const char *s) { printf("LOG %s\n", s); fflush(stdout); }
int main(int argc, char **argv)
{
   NmbDevice *d = nmd_device_open(argv[1], NULL);
   char name[64] = "";
   if (d)
      nmb_device_name(d, name, sizeof(name));
   printf("DEVICE %s native=%d\n", d ? name : "(none)", nmd_native());
   for (int i = 2; i < argc; i++) {
      /* calls mali-metal refuses: nmb_compute_pipeline_new (a generated stub), then nmb_buffer_new */
      if (!strcmp(argv[i], "compute"))
         printf("CALL compute %s\n", nmb_compute_pipeline_new(d, NULL) ? "ok" : "refused");
      if (!strcmp(argv[i], "buffer"))
         printf("CALL buffer %s\n", nmb_buffer_new(d, 64, 0, NULL) ? "ok" : "refused");
      /* cbN: N command buffers made and released; crash, kill: the process ends without a clean exit */
      if (!strncmp(argv[i], "cb", 2))
         for (int k = atoi(argv[i] + 2); k > 0; k--)
            nmb_command_buffer_release(nmb_command_buffer_new(NULL));
      /* sleepN: N seconds pass (the proof's time) */
      if (!strncmp(argv[i], "sleep", 5))
         sleep((unsigned)atoi(argv[i] + 5));
      /* bg, fg: the app goes to the background, comes back (UIKit's notifications on the phone) */
      if (!strcmp(argv[i], "bg") || !strcmp(argv[i], "fg"))
         nmd_app_state(argv[i][0] == 'b');
      fflush(stdout);
      if (!strcmp(argv[i], "crash"))
         abort();
      if (!strcmp(argv[i], "kill"))
         raise(SIGKILL);
   }
   return 0;
}
EOF
$CC -std=c11 -Wall -Werror -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/dispatchtest" "$T/main.c" "$T/gen/NativeMetalDispatch.c" "$T/bridge.c" $LDX

n=0; bad=0
# check NAME OUTPUT-FILE: each following argument a line pattern (grep -E) that must be in it; "!PATTERN" must not
check() {
	what=$1; file=$2; shift 2; n=$((n+1)); ok=1
	for p in "$@"; do
		case $p in
		!*) if grep -qE -- "${p#!}" "$file"; then ok=0; echo "FAIL $what: has /${p#!}/"; fi ;;
		*) grep -qE -- "$p" "$file" || { ok=0; echo "FAIL $what: no /$p/"; } ;;
		esac
	done
	[ $ok -eq 1 ] || { bad=1; sed 's/^/    /' "$file"; }
}
run() { out=$T/out.$n; rc=0; "$T/dispatchtest" "$@" > "$out" 2>&1 || rc=$?; }
LOADER=$T/lib/libvulkan_panfrost.so
MARK=$T/var/mtl2-native-refused/dispatchtest
# a launch's armed file is NAME@PID until the next launch of NAME finds it unheld and makes it the marker NAME: rmm removes
# both, marks prints both (what a crash or a kill left, before or after that)
rmm() { for f in "$@"; do rm -f "$f" "$f"@* "$f".strikes; done; }
# one boot, and one unclean end marks, unless a case below says otherwise (the cases written before the boot and strike
# rules; those rules have their cases at the end)
export MTL2_NATIVE_BOOT_ID=boot-A MTL2_NATIVE_STRIKES=1
marks() { cat "$1" "$1"@* 2>/dev/null; }

run "$LOADER" compute
check "no mtl2-native: the bridge, silently" "$out" '^DEVICE bridge native=0' '!native-metal'
FAKE_PASS_BYTES=8 run "$LOADER"
check "a bridge built from another header: no device, said why" "$out" '^DEVICE \(none\) native=0' \
	'built from another NativeMetalObjects.h \(a 8-byte render pass descriptor, this frontend.s is [0-9]+\)'
echo "SpringBoard, -dispatchtest" > "$T/var/mtl2-native"; run "$LOADER"
check "not listed: the bridge, silently" "$out" '^DEVICE bridge native=0' '!native-metal'
echo "* -dispatchtest" > "$T/var/mtl2-native"; run "$LOADER"
check "-name wins over *" "$out" '^DEVICE bridge native=0' '!native-metal'
echo "backboardd dispatchtest" > "$T/var/mtl2-native"; run "$LOADER"
check "listed: mali-metal" "$out" '^DEVICE mali-metal native=1' 'native-metal: mali-metal for this process \([^;]* at 0x[0-9a-f]+; 8 of [0-9]+ calls'
[ -z "$(marks "$MARK")" ] || { echo "FAIL: a marker without a refusal"; bad=1; }
run "$LOADER" compute compute buffer
check "a refusal: logged once, the process stays on mali-metal" "$out" '^DEVICE mali-metal native=1' \
	'refused: nmb_compute_pipeline_new: mali-metal: not supported: nmb_compute_pipeline_new' '^CALL buffer refused'
[ "$(grep -c 'refused:' "$out")" = 1 ] || { echo "FAIL: the refusal was logged $(grep -c 'refused:' "$out") times"; bad=1; }
grep -q '^nmb_compute_pipeline_new: mali-metal: not supported' "$MARK" 2>/dev/null || { echo "FAIL: no marker $MARK"; bad=1; }
run "$LOADER" compute
check "the next launch: the bridge, with the marker's reason" "$out" '^DEVICE bridge native=0' \
	'refused on an earlier launch.*nmb_compute_pipeline_new' '!refused: nmb_'
rmm "$MARK"; FAKE_NO_GPU=1 run "$LOADER"
check "the device refused: the bridge now, marked" "$out" '^DEVICE bridge native=0' 'mali-metal refused the device \(mali-metal: no Panfrost'
grep -q '^nmb_device_open: ' "$MARK" 2>/dev/null || { echo "FAIL: no marker after the device's refusal"; bad=1; }
rmm "$MARK"; run "$T/elsewhere/libvulkan_panfrost.so"
check "no library beside the loader: the bridge, not marked" "$out" '^DEVICE bridge native=0' 'does not load'
[ -z "$(marks "$MARK")" ] || { echo "FAIL: marked for a missing library"; bad=1; }

# a crash, a kill, a failed command buffer: the armed marker stays, the next launch is the bridge's
marker() { what=$1; shift; n=$((n+1)); for p in "$@"; do marks "$MARK" | grep -qE -- "$p" ||
	{ echo "FAIL $what: the marker has no /$p/"; marks "$MARK" | sed 's/^/    /'; bad=1; }; done; }
rmm "$MARK"; run "$LOADER" cb1 crash
check "a crash on mali-metal" "$out" '^DEVICE mali-metal native=1' 'stays until a clean exit' '^RELEASED'
marker "a crash leaves the armed marker" 'did not end cleanly .* 1 command buffers had completed'
run "$LOADER"
check "after a crash: the bridge, with the marker's line" "$out" '^DEVICE bridge native=0' \
	'or that launch did not end cleanly .*did not end cleanly .*1 command buffers' 'delete the file'
rmm "$MARK"; run "$LOADER" cb12 kill
marker "a kill (SIGKILL: no handler runs) leaves the armed marker, counted at 10" '10 command buffers had completed'
run "$LOADER"; check "after a kill: the bridge" "$out" '^DEVICE bridge native=0'
rmm "$MARK"; run "$LOADER" crash
marker "a crash before any command buffer" ' 0 command buffers had completed'
rmm "$MARK"; FAKE_CB_STATUS=2 run "$LOADER" cb1 crash
check "a command buffer released while it runs is waited for, then counted" "$out" '^WAITED' '^RELEASED'
marker "... and counted" ' 1 command buffers had completed'
rmm "$MARK"; run "$LOADER" cb100
check "a clean exit after 100 command buffers" "$out" '^DEVICE mali-metal native=1'
[ -z "$(marks "$MARK")" ] || { echo "FAIL: a clean exit kept the marker"; marks "$MARK" | sed 's/^/    /'; bad=1; }
# the proof: a launch with enough completed command buffers and time is not armed again, so a kill (a reboot, a
# kickstart: what ends a daemon such as backboardd) does not send its next launch to the bridge
rmm "$MARK"; MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=0 run "$LOADER" cb12 kill
check "proven at 5 command buffers" "$out" 'this launch is proven \(5 command buffers completed in 0 s\)' \
	'until this launch is proven \(5 command buffers and 0 s\)'
[ -z "$(marks "$MARK")" ] || { echo "FAIL: a proven launch that was killed kept the marker"; marks "$MARK" | sed 's/^/    /'; bad=1; }
run "$LOADER"; check "after a proven launch was killed: mali-metal again" "$out" '^DEVICE mali-metal native=1' '!did not end cleanly'
rmm "$MARK"; MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=3600 run "$LOADER" cb12 kill
check "not proven before its time" "$out" '!this launch is proven \([0-9]+ command buffers completed'
marker "... so a kill leaves the armed marker" '10 command buffers had completed'
rmm "$MARK"; run "$LOADER" cb12 kill
check "the default proof (600 command buffers, 15 s) is not reached by 12" "$out" '!this launch is proven \([0-9]+ command buffers completed' \
	'until this launch is proven \(600 command buffers and 15 s\)'
marker "... and the kill leaves the marker" '10 command buffers had completed'
# mtl2-native-proven: thresholds of one process's own. The same program under the names the phone has (the process's name
# is its file's): backboardd keeps the default proof whatever the file says of others; WebKit's GPU process, which draws a
# few command buffers a minute and is killed when Safari closes, is proven by "1 15"; a launch that completes nothing is
# never proven, however low its line.
cp "$T/dispatchtest" "$T/backboardd"; cp "$T/dispatchtest" "$T/com.apple.WebKit.GPU"
P=$T/var/mtl2-native-proven; BBM=$T/var/mtl2-native-refused/backboardd; WKM=$T/var/mtl2-native-refused/com.apple.WebKit.GPU
runas() { who=$1; shift; out=$T/out.$n; rc=0; "$T/$who" "$LOADER" "$@" > "$out" 2>&1 || rc=$?; }
nomark() { n=$((n+1)); [ -z "$(marks "$1")" ] || { echo "FAIL $2: the marker stayed"; marks "$1" | sed 's/^/    /'; bad=1; }; }
hasmark() { n=$((n+1)); marks "$1" | grep -qE -- "$2" || { echo "FAIL $3: the marker has no /$2/"; marks "$1" | sed 's/^/    /'; bad=1; }; }
echo "backboardd com.apple.WebKit.GPU dispatchtest" > "$T/var/mtl2-native"
printf '# the GPU process of WebKit: proven by one command buffer completed 15 s after its device opened\ncom.apple.WebKit.GPU 1 15\n' > "$P"
rmm "$BBM"; runas backboardd cb12 kill
check "mtl2-native-proven naming another process: backboardd keeps 600 and 15" "$out" '^DEVICE mali-metal native=1' \
	'until this launch is proven \(600 command buffers and 15 s\); before then' '!this launch is proven \([0-9]+ command buffers completed'
hasmark "$BBM" '10 command buffers had completed' "backboardd killed after 12 command buffers"
runas backboardd; check "... so its next launch is the bridge's, as without the file" "$out" '^DEVICE bridge native=0' 'did not end cleanly'
rmm "$BBM"; MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=0 runas backboardd cb12 kill
check "backboardd: mtl2-env's thresholds still apply to a process no line names" "$out" 'this launch is proven \(5 command buffers completed in 0 s\)'
nomark "$BBM" "backboardd proven by mtl2-env"
rmm "$WKM"; runas com.apple.WebKit.GPU cb1 kill
check "WebKit.GPU: its line is used and said" "$out" '^DEVICE mali-metal native=1' \
	"until this launch is proven \\(1 command buffers and 15 s, $T/var/mtl2-native-proven line 2\\)" '!this launch is proven \([0-9]+ command buffers completed'
hasmark "$WKM" ' 1 command buffers had completed' "WebKit.GPU killed 0 s after its first command buffer (before its 15 s)"
runas com.apple.WebKit.GPU; check "... so its next launch is the bridge's" "$out" '^DEVICE bridge native=0' 'did not end cleanly'
rmm "$WKM"; runas com.apple.WebKit.GPU sleep3 kill
hasmark "$WKM" ' 0 command buffers had completed' "WebKit.GPU hung (no command buffer) and killed"
echo 'com.apple.WebKit.GPU 0 0' > "$P"; rmm "$WKM"; runas com.apple.WebKit.GPU sleep1 kill
check "a line of 0 0: the proof still needs one completed command buffer" "$out" 'proven \(1 command buffers and 0 s, '
hasmark "$WKM" ' 0 command buffers had completed' "WebKit.GPU (0 0) that completes nothing, killed"
runas com.apple.WebKit.GPU; check "... its next launch: the bridge" "$out" '^DEVICE bridge native=0'
# the real line, the real time: a command buffer at 0 s does not prove, one 16 s later does; then the kill Safari's close
# gives it (runningboardd's SIGKILL) leaves no marker, and the next launch is mali-metal's again
printf 'com.apple.WebKit.GPU 1 15\n' > "$P"; rmm "$WKM"; runas com.apple.WebKit.GPU cb1 sleep16 cb1 kill
check "WebKit.GPU: proven by one command buffer at 16 s" "$out" 'this launch is proven \(2 command buffers completed in 1[0-9] s\)'
nomark "$WKM" "WebKit.GPU proven, then killed (Safari closed)"
runas com.apple.WebKit.GPU; check "... its next launch: mali-metal" "$out" '^DEVICE mali-metal native=1' '!did not end cleanly'
# the first line that matches wins; a line that is not PATTERN CBS SECONDS is said and skipped; -words are not patterns here
printf 'com.apple.WebKit.* 3 0\ncom.apple.WebKit.GPU 1 0\n' > "$P"; rmm "$WKM"; runas com.apple.WebKit.GPU cb2 kill
check "the first matching line wins" "$out" 'proven \(3 command buffers and 0 s, .* line 1\)' '!this launch is proven \([0-9]+ command buffers completed'
printf 'com.apple.WebKit.GPU one 15\ncom.apple.WebKit.GPU 1 0 extra\n-com.apple.WebKit.GPU 1 0\n' > "$P"; rmm "$WKM"; runas com.apple.WebKit.GPU
check "malformed lines: said, skipped, the defaults" "$out" 'mtl2-native-proven line 1 is not "PATTERN CBS SECONDS": skipped' \
	'line 2 is not "PATTERN CBS SECONDS"' 'line 3 is not' 'proven \(600 command buffers and 15 s\); before then'
printf 'com.apple.WebKit.GPU 2 0\n' > "$P"; rmm "$WKM"; MTL2_NATIVE_PROVEN_CBS=500 MTL2_NATIVE_PROVEN_S=99 runas com.apple.WebKit.GPU cb2 kill
check "the line wins over mtl2-env's thresholds" "$out" 'this launch is proven \(2 command buffers completed in 0 s\)'
nomark "$WKM" "WebKit.GPU proven by its line despite mtl2-env"
# twin: the generated file without the lookup (as before mtl2-native-proven) leaves WebKit.GPU armed by Safari's close
sed 's|int proven_line = nmd_proven_for(nmd_process(), &nmd_proven_cbs, &nmd_proven_s);|int proven_line = 0;|' \
	"$T/gen/NativeMetalDispatch.c" > "$T/twin2.c"
n=$((n+1)); cmp -s "$T/twin2.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the lookup's line is not in the generated file"; bad=1; }
mkdir -p "$T/twin2"; $CC -std=c11 -Wall -Werror -Wno-unused-variable -Wno-unused-function -I"$T/gen" -DNMD_VAR="\"$T/var\"" \
	-DNMD_LIBRARY_NAME='"libmali_metal.so"' -o "$T/twin2/com.apple.WebKit.GPU" "$T/main.c" "$T/twin2.c" "$T/bridge.c" $LDX
cp "$T/lib/libmali_metal.so" "$T/twin2/"
printf 'com.apple.WebKit.GPU 2 0\n' > "$P"; rmm "$WKM"; "$T/twin2/com.apple.WebKit.GPU" "$T/twin2/libvulkan_panfrost.so" cb2 kill > "$T/out.twin2" 2>&1 || true
n=$((n+1)); [ -n "$(marks "$WKM")" ] || { echo "FAIL: twin: without the lookup WebKit.GPU should have stayed armed"; sed 's/^/    /' "$T/out.twin2"; bad=1; }
rm -f "$P"; rmm "$WKM" "$BBM"; echo "backboardd dispatchtest" > "$T/var/mtl2-native"

rmm "$MARK"; MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=0 FAKE_CB_STATUS=5 run "$LOADER" cb2
marker "a failed command buffer marks (nothing completed, so nothing proven)" '^nmb_command_buffer_commit: .*GPU fault 0x58'
rmm "$MARK"
FAKE_CB_STATUS=5 MTL2_NATIVE_FAILED_EXIT=0 run "$LOADER" cb2
check "a command buffer that failed on the GPU, MTL2_NATIVE_FAILED_EXIT=0: logged once, the process stays" "$out" \
	'refused: nmb_command_buffer_commit: mali-metal: a command buffer failed on the GPU: GPU fault 0x58' \
	'^LOG mali-metal: hang: pass 0 \(stand-in report\)' 'MTL2_NATIVE_FAILED_EXIT=0: this process stays' '!exits \(status'
[ "$(grep -c 'refused:' "$out")" = 1 ] || { echo "FAIL: the failure was logged $(grep -c 'refused:' "$out") times"; bad=1; }
[ "$(grep -c '^RELEASED' "$out")" = 2 ] && [ $rc -eq 0 ] || { echo "FAIL: stayed: $(grep -c '^RELEASED' "$out") released, rc $rc"; bad=1; }
marker "a failed command buffer is marked, and a clean exit keeps it" '^nmb_command_buffer_commit: .*GPU fault 0x58'
run "$LOADER"; check "after a failed command buffer: the bridge" "$out" '^DEVICE bridge native=0' 'GPU fault 0x58'
# N10: by default the process ends at its first failed command buffer, marked, the hang report said first
rmm "$MARK"; FAKE_CB_STATUS=5 run "$LOADER" cb2
check "a command buffer that failed on the GPU: reported, marked, the process exits" "$out" \
	'^LOG mali-metal: hang: pass 0 \(stand-in report\)' \
	'refused: nmb_command_buffer_commit: mali-metal: a command buffer failed on the GPU: GPU fault 0x58' \
	'dispatchtest exits \(status 70\) so that it is started again, on metal2vulkan'
[ "$(grep -c '^RELEASED' "$out")" = 0 ] && [ $rc -eq 70 ] || { echo "FAIL: did not exit at once: $(grep -c '^RELEASED' "$out") released, rc $rc"; bad=1; }
marker "an exit after a failed command buffer keeps the marker" '^nmb_command_buffer_commit: .*GPU fault 0x58'
run "$LOADER"; check "the relaunch after it: the bridge" "$out" '^DEVICE bridge native=0' 'GPU fault 0x58'
# twin: a completed command buffer neither exits nor reports
rmm "$MARK"; run "$LOADER" cb2
[ $rc -eq 0 ] && [ "$(grep -c '^RELEASED' "$out")" = 2 ] && ! grep -q 'hang:\|exits' "$out" || { echo "FAIL: completed command buffers ended the process (rc $rc)"; bad=1; }
# N10.1: a library without mm_set_log_hook is said, once, at device open (N10's hang report went nowhere, silently)
cp "$T/lib/libmali_metal.so" "$T/libmali_metal-hook.so"; cp "$T/libmali_metal-nohook.so" "$T/lib/libmali_metal.so"
rmm "$MARK"; FAKE_CB_STATUS=5 run "$LOADER" cb2
check "a library that exports no mm_set_log_hook: said at device open" "$out" '^DEVICE mali-metal native=1' \
	'exports no mm_set_log_hook: its report of a hung job goes to its standard error' '!^LOG mali-metal: hang:'
cp "$T/libmali_metal-hook.so" "$T/lib/libmali_metal.so"
rmm "$MARK"; run "$LOADER" cb2
check "twin: a library with mm_set_log_hook: nothing said" "$out" '^DEVICE mali-metal native=1' '!exports no mm_set_log_hook'
# N10.1: every symbol the frontend dlsyms is in the export list the phone's libmali_metal.dylib is linked with
# (tools/ios27/metal2/mk-mmtest.sh): N10's list lacked mm_set_log_hook, and the hang report was lost. Twin: a list without it.
exports_lack() { # the export list line in $1; prints the first symbol it lacks, fails when it lacks none
	for s in $(grep -o 'dlsym(h, "[a-z_]*")' "$M/gen-native-dispatch.py" | sed 's/.*"\(.*\)")/\1/' | sort -u); do
		printf '%s' "$1" | grep -q "'_$s\\\\n\\|\\\\n_$s\\\\n" || { echo "$s"; return 0; }
	done
	return 1
}
line=$(grep "printf '_mmd_abi" "$SB/tools/ios27/metal2/mk-mmtest.sh")
n=$((n+1)); [ -n "$line" ] || { echo "FAIL: no export list in mk-mmtest.sh"; bad=1; }
if lacks=$(exports_lack "$line"); then echo "FAIL: mk-mmtest.sh's export list lacks _$lacks"; bad=1; fi
n=$((n+1)); twin=$(printf '%s' "$line" | sed 's/_mm_set_log_hook\\n//')
exports_lack "$twin" > /dev/null || { echo "FAIL: twin: an export list without _mm_set_log_hook passed"; bad=1; }
# launches of one name at once (MercuryPosterExtension: a process for each poster of the wallpaper gallery): the armed file
# of one still running (its pid running with the start time the file has) does not send the other to the bridge (N6, 13
# December: pids 545 and 546 took 544's armed line for an unclean end). A dead launch's file is still an unclean end.
rmm "$MARK"; "$T/dispatchtest" "$LOADER" cb1 sleep3 > "$T/out.a" 2>&1 & A=$!; sleep 1
run "$LOADER" cb1
check "a launch beside a running one of its name: mali-metal" "$out" '^DEVICE mali-metal native=1' '!did not end cleanly'
n=$((n+1)); [ -e "$MARK@$A" ] || { echo "FAIL: the running launch's armed file went"; ls "$T/var/mtl2-native-refused"; bad=1; }
# no lock on it: runningboardd ends a suspended app that holds one (0xdead10cc, N7a's Preferences and Notes, 13 December)
n=$((n+1)); if command -v python3 > /dev/null; then
	python3 -c 'import fcntl,sys
f=open(sys.argv[1]); fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)' "$MARK@$A" 2> /dev/null ||
		{ echo "FAIL: the running launch holds a lock on its armed file"; bad=1; }
	python3 -c 'import fcntl,sys
f=open(sys.argv[1]); fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)' "$T/gen/NativeMetalDispatch.c" ||
		{ echo "FAIL: python3 cannot take a lock here"; bad=1; }
fi
run "$LOADER" cb1 crash; B=$(ls "$T/var/mtl2-native-refused" | sed -n "s/^dispatchtest@\([0-9]*\)\$/\1/p" | grep -v "^$A\$")
run "$LOADER"
check "... one that crashed beside it: the next launch is the bridge's" "$out" '^DEVICE bridge native=0' "did not end cleanly.*pid $B"
n=$((n+1)); [ -e "$MARK@$A" ] || { echo "FAIL: the crashed launch's reaping took the running one's armed file"; bad=1; }
wait $A || true
check "... and the running one ends cleanly" "$T/out.a" '^DEVICE mali-metal native=1'
n=$((n+1)); [ ! -e "$MARK@$A" ] && grep -q "pid $B" "$MARK" || { echo "FAIL: after both: $(ls "$T/var/mtl2-native-refused")"; bad=1; }
# a pid the next boot gives again (backboardd's): an armed file under a live pid with another start time is an earlier
# launch's
rmm "$MARK"; mkdir -p "$T/var/mtl2-native-refused"
printf 'nmb_device_open: the launch of (before a reboot) (pid %s) on mali-metal did not end cleanly (stand-in)\nstart 1\n' $$ > "$MARK@$$"
run "$LOADER"; check "an armed file under a live pid, another start time: the bridge" "$out" '^DEVICE bridge native=0' 'before a reboot'
# a refusal writes the marker and removes the armed file
rmm "$MARK"; run "$LOADER" compute
n=$((n+1)); [ -z "$(ls "$T/var/mtl2-native-refused" | grep '@')" ] && [ -e "$MARK" ] || { echo "FAIL: a refusal left: $(ls "$T/var/mtl2-native-refused")"; bad=1; }
# an app killed in the background (runningboardd: memory, the app switcher) is no failure: not armed there (N7: Settings
# and Notes killed with 0 command buffers completed sent their next launch to the bridge)
rmm "$MARK"; run "$LOADER" bg kill
nomark "$MARK" "an app killed in the background"
run "$LOADER"; check "... its next launch: mali-metal" "$out" '^DEVICE mali-metal native=1' '!did not end cleanly'
rmm "$MARK"; run "$LOADER" bg fg kill
hasmark "$MARK" '0 command buffers had completed' "back in the foreground it is armed again, and a kill there marks"
rmm "$MARK"; run "$LOADER" cb1 bg cb1 kill
nomark "$MARK" "a command buffer completed in the background does not arm it again"
rmm "$MARK"; FAKE_CB_STATUS=5 run "$LOADER" bg cb1
hasmark "$MARK" 'failed on the GPU' "a failed command buffer in the background still marks"
rmm "$MARK"; MTL2_NATIVE_PROVEN_CBS=1 MTL2_NATIVE_PROVEN_S=0 run "$LOADER" cb1 bg fg kill
nomark "$MARK" "a proven launch is not armed again by the foreground"
# twin: the background not disarming (as before 14 December) leaves the killed app's armed file
sed 's/^      if (background)$/      if (0)/' "$T/gen/NativeMetalDispatch.c" > "$T/twin4.c"
n=$((n+1)); cmp -s "$T/twin4.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the background's disarm is not in the generated file"; bad=1; }
$CC -std=c11 -Wall -Werror -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/dispatchtest4" "$T/main.c" "$T/twin4.c" "$T/bridge.c" $LDX
mkdir -p "$T/twin4"; mv "$T/dispatchtest4" "$T/twin4/dispatchtest"; cp "$T/lib/libmali_metal.so" "$T/twin4/"
rmm "$MARK"; "$T/twin4/dispatchtest" "$T/twin4/libvulkan_panfrost.so" bg kill > "$T/out.twin4" 2>&1 || true
n=$((n+1)); [ -n "$(marks "$MARK")" ] || { echo "FAIL: twin: without the disarm the app killed in the background should have stayed armed"; bad=1; }
rmm "$MARK"
# twin: every armed file taken for an ended launch (the marker as it was before 13 December) sends the launch beside to the
# bridge
sed 's/running = start\[0\] \&\& /running = 0 \&\& /' "$T/gen/NativeMetalDispatch.c" > "$T/twin3.c"
n=$((n+1)); cmp -s "$T/twin3.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the running check is not in the generated file"; bad=1; }
$CC -std=c11 -Wall -Werror -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/dispatchtest3" "$T/main.c" "$T/twin3.c" "$T/bridge.c" $LDX
mkdir -p "$T/twin3"; mv "$T/dispatchtest3" "$T/twin3/dispatchtest"; cp "$T/lib/libmali_metal.so" "$T/twin3/"
rmm "$MARK"; "$T/twin3/dispatchtest" "$T/twin3/libvulkan_panfrost.so" cb1 sleep3 > "$T/out.a" 2>&1 & A=$!; sleep 1
n=$((n+1)); "$T/twin3/dispatchtest" "$T/twin3/libvulkan_panfrost.so" > "$T/out.twin3" 2>&1 || true
grep -q '^DEVICE bridge native=0' "$T/out.twin3" || { echo "FAIL: twin: without the running check the launch beside should have had the bridge"; sed 's/^/    /' "$T/out.twin3"; bad=1; }
wait $A || true; rmm "$MARK"
rmm "$MARK"; rm -rf "$T/var/mtl2-native-refused"; : > "$T/var/mtl2-native-refused"; run "$LOADER"
check "no marker can be written: the bridge, said" "$out" '^DEVICE bridge native=0' 'cannot be written'
rm -f "$T/var/mtl2-native-refused"

# mtl2-native-stay: a process that stays on mali-metal whatever happens (cameracaptured, N8 14 December: marked for its
# graph's refusals, its next launch on metal2vulkan spent 90 s of CPU a shader and passed its memory limit, 8-9 times an hour)
ST=$T/var/mtl2-native-stay
stay_cases() { # $1: the program, $2 its loader; the cases a stay process must pass (the twin runs them and must fail one)
	prog=$1; lib=$2; sbad=0
	rmm "$MARK"; mkdir -p "$T/var/mtl2-native-refused"
	printf 'nmb_compute_pipeline_new: mali-metal: not supported: an earlier launch (stand-in)\n' > "$MARK"
	"$prog" "$lib" > "$T/out.st1" 2>&1 || true
	grep -q '^DEVICE mali-metal native=1' "$T/out.st1" && grep -q 'mtl2-native-stay: .*removed (nmb_compute_pipeline_new: mali-metal: not supported: an earlier' "$T/out.st1" &&
		[ -z "$(marks "$MARK")" ] || { echo "STAYFAIL an old marker: not removed, or not mali-metal"; sed 's/^/    /' "$T/out.st1"; sbad=1; }
	"$prog" "$lib" compute compute cb1 > "$T/out.st2" 2>&1 || true
	grep -q 'refused: nmb_compute_pipeline_new: .*not marked (mtl2-native-stay)' "$T/out.st2" && [ -z "$(marks "$MARK")" ] &&
		[ "$(grep -c 'refused:' "$T/out.st2")" = 1 ] || { echo "STAYFAIL a refusal: marked, or not logged once"; sed 's/^/    /' "$T/out.st2"; marks "$MARK"; sbad=1; }
	"$prog" "$lib" > "$T/out.st3" 2>&1 || true
	grep -q '^DEVICE mali-metal native=1' "$T/out.st3" || { echo "STAYFAIL after a refusal: not mali-metal"; sed 's/^/    /' "$T/out.st3"; sbad=1; }
	"$prog" "$lib" cb3 kill > "$T/out.st4" 2>&1 || true
	"$prog" "$lib" crash > "$T/out.st5" 2>&1 || true
	[ -z "$(marks "$MARK")" ] || { echo "STAYFAIL a kill or a crash left a marker"; marks "$MARK" | sed 's/^/    /'; sbad=1; }
	rc=0; FAKE_CB_STATUS=5 "$prog" "$lib" cb2 > "$T/out.st6" 2>&1 || rc=$?
	[ $rc -eq 0 ] && [ "$(grep -c '^RELEASED' "$T/out.st6")" = 2 ] && [ -z "$(marks "$MARK")" ] &&
		grep -q 'failed on the GPU: GPU fault 0x58.*; not marked' "$T/out.st6" ||
		{ echo "STAYFAIL a failed command buffer: exit (rc $rc), or marked"; sed 's/^/    /' "$T/out.st6"; sbad=1; }
	"$prog" "$lib" > "$T/out.st7" 2>&1 || true
	grep -q '^DEVICE mali-metal native=1' "$T/out.st7" && grep -q 'listed in .*mtl2-native-stay: it stays on mali-metal' "$T/out.st7" ||
		{ echo "STAYFAIL the last launch: not mali-metal, or not said"; sed 's/^/    /' "$T/out.st7"; sbad=1; }
	return $sbad
}
echo "backboardd dispatchtest" > "$T/var/mtl2-native"; echo "cameracaptured dispatch*" > "$ST"
n=$((n+7)); stay_cases "$T/dispatchtest" "$LOADER" > "$T/out.stay" 2>&1 || { bad=1; cat "$T/out.stay"; }
# a process mtl2-native-stay does not list is marked as before (the file names another, or excludes this one)
echo "cameracaptured -dispatchtest *" > "$ST"; rmm "$MARK"; run "$LOADER" compute
check "mtl2-native-stay excluding this process: the refusal marks as before" "$out" 'metal2vulkan from its next launch' '!mtl2-native-stay'
marker "... marked" 'nmb_compute_pipeline_new: mali-metal: not supported'
run "$LOADER"; check "... and the next launch is the bridge's" "$out" '^DEVICE bridge native=0'
# twin: the generated file without the lookup marks a listed process (as before 14 December)
sed 's|nmd_stay = nmd_listed(NMD_VAR "/mtl2-native-stay");|nmd_stay = 0;|' "$T/gen/NativeMetalDispatch.c" > "$T/twin5.c"
n=$((n+1)); cmp -s "$T/twin5.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the stay lookup is not in the generated file"; bad=1; }
mkdir -p "$T/twin5"; $CC -std=c11 -Wall -Werror -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/twin5/dispatchtest" "$T/main.c" "$T/twin5.c" "$T/bridge.c" $LDX
cp "$T/lib/libmali_metal.so" "$T/twin5/"; echo "cameracaptured dispatch*" > "$ST"
n=$((n+1)); if stay_cases "$T/twin5/dispatchtest" "$T/twin5/libvulkan_panfrost.so" > "$T/out.twin5" 2>&1; then echo "FAIL: twin: without the lookup the stay cases passed"; bad=1;
	else grep -q STAYFAIL "$T/out.twin5" || { echo "FAIL: twin: failed for another reason"; cat "$T/out.twin5"; bad=1; }; fi
rm -f "$ST"; rmm "$MARK"

# mtl2-native-recover (GPU fault 1215): a failed command buffer is dropped in place, never marked, no exit, while command
# buffers complete between failures; MTL2_NATIVE_RECOVER_RUN in a row restart the process unmarked; refusals mark as before
RV=$T/var/mtl2-native-recover
recover_cases() { # $1: the program, $2 its loader (the twin runs them and must fail one)
	prog=$1; lib=$2; rbad=0
	rmm "$MARK"; echo "backboardd dispatch*" > "$RV"
	rc=0; FAKE_CB_PATTERN=4544544 "$prog" "$lib" cb7 > "$T/out.rv1" 2>&1 || rc=$?
	[ $rc -eq 0 ] && [ "$(grep -c '^RELEASED' "$T/out.rv1")" = 7 ] && [ -z "$(marks "$MARK")" ] &&
		grep -q 'listed in .*mtl2-native-recover' "$T/out.rv1" &&
		grep -q 'failed on the GPU: GPU fault 0x58 (stand-in); dropped, not marked (mtl2-native-recover): 1 failed' "$T/out.rv1" ||
		{ echo "RECOVERFAIL two failures between completions: exit (rc $rc), marked, or not said"; sed 's/^/    /' "$T/out.rv1"; marks "$MARK"; rbad=1; }
	"$prog" "$lib" > "$T/out.rv2" 2>&1 || true
	grep -q '^DEVICE mali-metal native=1' "$T/out.rv2" || { echo "RECOVERFAIL the next launch: not mali-metal"; sed 's/^/    /' "$T/out.rv2"; rbad=1; }
	rc=0; FAKE_CB_PATTERN=45 MTL2_NATIVE_RECOVER_RUN=3 "$prog" "$lib" cb6 > "$T/out.rv3" 2>&1 || rc=$?
	[ $rc -eq 70 ] && [ "$(grep -c '^RELEASED' "$T/out.rv3")" = 3 ] && [ -z "$(cat "$MARK" 2>/dev/null)" ] &&
		grep -q '3 command buffers in a row failed on the GPU (MTL2_NATIVE_RECOVER_RUN 3).*not marked' "$T/out.rv3" ||
		{ echo "RECOVERFAIL a run of 3: no exit 70 after the third (rc $rc), or marked"; sed 's/^/    /' "$T/out.rv3"; rbad=1; }
	"$prog" "$lib" > "$T/out.rv4" 2>&1 || true
	grep -q '^DEVICE mali-metal native=1' "$T/out.rv4" || { echo "RECOVERFAIL after the restart: not mali-metal"; sed 's/^/    /' "$T/out.rv4"; rbad=1; }
	rmm "$MARK"; "$prog" "$lib" compute > "$T/out.rv5" 2>&1 || true
	grep -q 'metal2vulkan from its next launch' "$T/out.rv5" && [ -n "$(marks "$MARK")" ] ||
		{ echo "RECOVERFAIL a refusal did not mark as before"; sed 's/^/    /' "$T/out.rv5"; rbad=1; }
	rmm "$MARK"; return $rbad
}
n=$((n+5)); recover_cases "$T/dispatchtest" "$LOADER" > "$T/out.recover" 2>&1 || { bad=1; cat "$T/out.recover"; }
# not listed: a failed command buffer marks and exits as before
echo "backboardd" > "$RV"; rmm "$MARK"; FAKE_CB_PATTERN=45 run "$LOADER" cb2
n=$((n+1)); [ $rc -eq 70 ] && [ -n "$(marks "$MARK")" ] || { echo "FAIL: mtl2-native-recover not listing this process: no exit 70 or no marker (rc $rc)"; sed 's/^/    /' "$out"; bad=1; }
# twin: the generated file without the lookup marks and exits a listed process (as before 15 December)
sed 's|nmd_recover = !nmd_stay \&\& nmd_listed(NMD_VAR "/mtl2-native-recover");|nmd_recover = 0;|' "$T/gen/NativeMetalDispatch.c" > "$T/twin6.c"
n=$((n+1)); cmp -s "$T/twin6.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the recover lookup is not in the generated file"; bad=1; }
mkdir -p "$T/twin6"; $CC -std=c11 -Wall -Werror -Wno-unused-variable -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/twin6/dispatchtest" "$T/main.c" "$T/twin6.c" "$T/bridge.c" $LDX
cp "$T/lib/libmali_metal.so" "$T/twin6/"
n=$((n+1)); if recover_cases "$T/twin6/dispatchtest" "$T/twin6/libvulkan_panfrost.so" > "$T/out.twin6" 2>&1; then echo "FAIL: twin: without the lookup the recover cases passed"; bad=1;
	else grep -q RECOVERFAIL "$T/out.twin6" || { echo "FAIL: twin: failed for another reason"; cat "$T/out.twin6"; bad=1; }; fi
rm -f "$RV"; rmm "$MARK"

# mtl2-bridge: the processes that may have metal2vulkan's device (57 MiB of wired memory each, METAL-MEMORY.md). Absent
# (every case above): any process. Present: a process off it draws on mali-metal or has no Metal device.
rm -f "$T/var/mtl2-native"; rmm "$MARK"; echo "backboardd" > "$T/var/mtl2-bridge"; run "$LOADER"
check "mtl2-bridge without this process, not native: no device, said" "$out" '^DEVICE \(none\) native=0' \
	'not listed in mtl2-bridge: no Metal device'
echo "*" > "$T/var/mtl2-native"; run "$LOADER"
check "mtl2-bridge without this process, native: mali-metal as before" "$out" '^DEVICE mali-metal native=1' '!mtl2-bridge'
[ -z "$(marks "$MARK")" ] || { echo "FAIL: a marker without a refusal (mtl2-bridge)"; bad=1; }
run "$LOADER" compute compute
check "a refusal there: the process stays on mali-metal" "$out" '^DEVICE mali-metal native=1' 'refused: nmb_compute_pipeline_new'
run "$LOADER"
check "its next launch: no device (not the bridge), with the marker's reason" "$out" '^DEVICE \(none\) native=0' \
	'refused on an earlier launch.*nmb_compute_pipeline_new' 'not listed in mtl2-bridge: no Metal device'
rmm "$MARK"; FAKE_NO_GPU=1 run "$LOADER"
check "mali-metal refuses the device, not on mtl2-bridge: no device" "$out" '^DEVICE \(none\) native=0' \
	'mali-metal refused the device' 'not listed in mtl2-bridge'
rmm "$MARK"; echo "backboardd dispatch*  # a pattern" > "$T/var/mtl2-bridge"; FAKE_NO_GPU=1 run "$LOADER"
check "listed in mtl2-bridge: the bridge when mali-metal refuses the device" "$out" '^DEVICE bridge native=0' '!no Metal device'
rm -f "$T/var/mtl2-native"; rmm "$MARK"; echo "* -dispatchtest" > "$T/var/mtl2-bridge"; run "$LOADER"
check "-name in mtl2-bridge wins over *: no device" "$out" '^DEVICE \(none\) native=0' 'not listed in mtl2-bridge'
: > "$T/var/mtl2-bridge"; run "$LOADER"
check "an empty mtl2-bridge: no process has the bridge" "$out" '^DEVICE \(none\) native=0'
# twin: the generated file with the gate taken out gives that process the bridge
sed 's|access(NMD_VAR "/mtl2-bridge", F_OK) == 0|0|' "$T/gen/NativeMetalDispatch.c" > "$T/twin.c"
cmp -s "$T/twin.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the gate's line is not in the generated file"; bad=1; }
$CC -std=c11 -Wall -Werror -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/dispatchtwin" "$T/main.c" "$T/twin.c" "$T/bridge.c" $LDX
n=$((n+1)); "$T/dispatchtwin" "$LOADER" > "$T/out.twin" 2>&1 || true
grep -q '^DEVICE bridge native=0' "$T/out.twin" || { echo "FAIL: twin: without the gate the process should have had the bridge"; sed 's/^/    /' "$T/out.twin"; bad=1; }
rm -f "$T/var/mtl2-bridge"; rmm "$MARK"
# A reboot never marks, and neither does a lack of frames: an armed file of an earlier boot goes unmarked, whatever the
# strike count (phone 2, 14 Dec: backboardd at the lock screen draws nothing, so it was not proven, and each reboot sent it to
# the bridge). In one boot a crash or a kill is a strike; three in a row mark (a crash loop); a proof or a clean exit
# starts the count again. A refusal and a failed command buffer still mark at once.
echo "dispatchtest" > "$T/var/mtl2-native"; rmm "$MARK"
for i in 1 2 3 4 5; do
	MTL2_NATIVE_BOOT_ID=boot-$((2*i)) run "$LOADER" cb1 kill
	MTL2_NATIVE_BOOT_ID=boot-$((2*i+1)) run "$LOADER" cb1 kill
	check "reboot $i: the next boot's launch is mali-metal's (strikes 1)" "$out" '^DEVICE mali-metal native=1' \
		'ended with a reboot before its proof: not marked' '!or that launch did not end cleanly'
done
rmm "$MARK"; MTL2_NATIVE_BOOT_ID=boot-A run "$LOADER" kill
MTL2_NATIVE_BOOT_ID=boot-B run "$LOADER"
check "no frame at all, then a reboot: mali-metal" "$out" '^DEVICE mali-metal native=1' 'ended with a reboot' '!did not end cleanly'
nomark "$MARK" "a reboot after no frames"
unset MTL2_NATIVE_STRIKES
rmm "$MARK"; run "$LOADER" cb1 crash; run "$LOADER" cb1 crash
check "one crash in this boot: mali-metal again, said as strike 1 of 3" "$out" '^DEVICE mali-metal native=1' \
	'ended uncleanly in this boot before its proof \(1 of 3 in a row mark\): not marked'
run "$LOADER" cb1 kill
check "a second unclean end: strike 2 of 3, still mali-metal" "$out" '^DEVICE mali-metal native=1' '\(2 of 3 in a row mark\)'
run "$LOADER"
check "the third in a row: marked, the bridge" "$out" '^DEVICE bridge native=0' 'or that launch did not end cleanly'
n=$((n+1)); [ ! -e "$MARK.strikes" ] || { echo "FAIL: the strikes file stayed after the mark"; bad=1; }
rmm "$MARK"; run "$LOADER" crash; run "$LOADER" crash; run "$LOADER" cb100
check "two strikes, then a clean exit" "$out" '^DEVICE mali-metal native=1' '\(2 of 3 in a row mark\)'
run "$LOADER" crash; run "$LOADER" crash; run "$LOADER"
check "... starts the count again: two more crashes are strikes 1 and 2" "$out" '^DEVICE mali-metal native=1' '\(2 of 3 in a row mark\)'
rmm "$MARK"; run "$LOADER" crash; run "$LOADER" crash
MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=0 run "$LOADER" cb6 kill
check "two strikes, then a proven launch that is killed" "$out" 'this launch is proven' '\(2 of 3 in a row mark\)'
run "$LOADER" crash; run "$LOADER"
check "... the proof started the count again: strike 1" "$out" '^DEVICE mali-metal native=1' '\(1 of 3 in a row mark\)'
rmm "$MARK"; run "$LOADER" compute; run "$LOADER"
check "a refusal still marks at once (strikes 3)" "$out" '^DEVICE bridge native=0'
rmm "$MARK"; FAKE_CB_STATUS=5 run "$LOADER" cb2; run "$LOADER"
check "a failed command buffer still marks at once (strikes 3)" "$out" '^DEVICE bridge native=0' 'GPU fault 0x58'
rmm "$MARK"; MTL2_NATIVE_BOOT_ID=boot-A FAKE_CB_STATUS=5 run "$LOADER" cb2; MTL2_NATIVE_BOOT_ID=boot-B run "$LOADER"
check "a failed command buffer marks across a reboot too" "$out" '^DEVICE bridge native=0' 'GPU fault 0x58'
# twin: without the boot comparison a reboot is an unclean end like any other, and with one strike it marks
sed 's|if (boot\[0\] \&\& strcmp(boot, "?") \&\& strcmp(cur, "?") \&\& strcmp(boot, cur)) {|if (0) {|' \
	"$T/gen/NativeMetalDispatch.c" > "$T/twin3.c"
n=$((n+1)); cmp -s "$T/twin3.c" "$T/gen/NativeMetalDispatch.c" && { echo "FAIL: twin: the boot comparison is not in the generated file"; bad=1; }
$CC -std=c11 -Wall -Werror -Wno-unused-variable -I"$T/gen" -DNMD_VAR="\"$T/var\"" -DNMD_LIBRARY_NAME='"libmali_metal.so"' \
	-o "$T/dispatchtwin3" "$T/main.c" "$T/twin3.c" "$T/bridge.c" $LDX
# The watchdog's hang (phone 1, 20 Dec: a proven backboardd, 23 minutes up, marked for one hang and metal2vulkan's ever after)
rmm "$MARK"; export MTL2_NATIVE_STRIKES=3 MTL2_NATIVE_BOOT_ID=boot-A
MTL2_NATIVE_PROVEN_CBS=5 MTL2_NATIVE_PROVEN_S=0 FAKE_WATCHDOG=9 run "$LOADER" cb12
check "a hang after the proof: said, a strike, not marked, the process ends (70)" "$out" 'this launch is proven' \
	'watchdog: command buffer 7 not scheduled.*a hang is a strike, not a refusal: not marked' '!metal2vulkan from its next launch'
n=$((n+1)); [ "$rc" = 70 ] || { echo "FAIL: the hung launch ended with $rc, not 70"; bad=1; }
n=$((n+1)); [ ! -e "$MARK" ] || { echo "FAIL: a hang wrote the marker"; cat "$MARK"; bad=1; }
run "$LOADER" cb1
check "... the next launch is mali-metal's, the hang counted (1 of 3)" "$out" '^DEVICE mali-metal native=1' '\(1 of 3 in a row mark\)'
rmm "$MARK"; FAKE_WATCHDOG=1 run "$LOADER" cb2
check "a hang before the proof: a strike too" "$out" 'a hang is a strike, not a refusal: not marked'
FAKE_WATCHDOG=1 run "$LOADER" cb2; FAKE_WATCHDOG=1 run "$LOADER" cb2; run "$LOADER"
check "three hangs in a row in one boot: the bridge" "$out" '^DEVICE bridge native=0' 'did not end cleanly'
rmm "$MARK"; MTL2_NATIVE_BOOT_ID=boot-A FAKE_WATCHDOG=1 run "$LOADER" cb2; MTL2_NATIVE_BOOT_ID=boot-B run "$LOADER"
check "a hang, then a reboot: mali-metal, nothing carried over" "$out" '^DEVICE mali-metal native=1' '!did not end cleanly'
cp "$T/dispatchtwin3" "$T/dispatchtest.real"; cp "$T/dispatchtest" "$T/dispatchtest.keep"
rmm "$MARK"; cp "$T/dispatchtwin3" "$T/dispatchtest"
MTL2_NATIVE_STRIKES=1 MTL2_NATIVE_BOOT_ID=boot-A run "$LOADER" cb1 kill; MTL2_NATIVE_STRIKES=1 MTL2_NATIVE_BOOT_ID=boot-B run "$LOADER"
n=$((n+1)); grep -q '^DEVICE bridge native=0' "$out" || { echo "FAIL: twin: without the boot comparison a reboot should have marked"; sed 's/^/    /' "$out"; bad=1; }
cp "$T/dispatchtest.keep" "$T/dispatchtest"; rmm "$MARK"
MTL2_NATIVE_STRIKES=1 MTL2_NATIVE_BOOT_ID=boot-A run "$LOADER" cb1 kill; MTL2_NATIVE_STRIKES=1 MTL2_NATIVE_BOOT_ID=boot-B run "$LOADER"
check "and the real one, with one strike, does not mark a reboot" "$out" '^DEVICE mali-metal native=1'
rmm "$MARK"
[ $bad -eq 0 ] || { echo "native-dispatch-test: FAILED"; exit 1; }
echo "native-dispatch-test: $n cases: the switch picks per process at device open, a refusal or a failed command buffer is marked at once, three crashes or kills in a row in one boot are, a reboot never is; a marked process's next launch is metal2vulkan's"
