#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The frontend's per-process driver switch (docs/ios27/NATIVE-METAL.md, §7), generated from the bridge's header.

  gen-native-dispatch.py NativeMetalObjects.h OUTDIR

writes OUTDIR/NativeMetalDispatch.h and OUTDIR/NativeMetalDispatch.c. The header holds one function pointer per nmb_* of
the ABI (struct nmd_table, the live table `nmd`) and, unless NMD_NO_MACROS is defined, `#define nmb_x (nmd.x)` for each, so
the frontend's 160-odd call sites go through the table without changing. The table starts as metal2vulkan's bridge (the
nmb_* functions themselves). nmd_device_open() decides once per process, before the first object exists:

  - /var/local/mtl2-native absent, or this process not listed in it (mtl2-clients' syntax, metal2/mtl2_clients.h: names
    or shell patterns, "*", "-pattern", '#' comments): the bridge, and nothing is logged (the default);
  - listed, but /var/local/mtl2-native-refused/<process> exists (mali-metal refused something on an earlier launch): the
    bridge, logged with the marker's reason (delete the marker to try mali-metal again);
  - listed, and an armed file <process>@<pid> of an earlier launch is there whose launch is not running (below): that
    launch did not end cleanly, so the file becomes the marker, and the bridge as above;
  - listed: this launch's armed file is written first ("armed": this launch on mali-metal has not ended cleanly yet; when
    it cannot be written, the bridge), then libmali_metal.dylib beside the loader (the bundle's PanVK) is opened, its mmd_abi[] table
    fills ours by name (a library that lacks any call of this frontend's ABI is not used, and the marker is removed), and
    its device is opened. When that device is refused, this launch uses the bridge and the marker says why.

"The bridge" above is metal2vulkan's device only for a process that may have one: when /var/local/mtl2-bridge exists
(mtl2-clients' syntax) a process it does not list gets no Metal device instead (nmd_device_open returns NULL, said in
the log), because a PanVK device wires 57 MiB before its first texture (docs/ios27/METAL-MEMORY.md). Absent: every
process may, as before. A root built with METAL_EVERYWHERE=1 writes it with the compositor alone.

From then on, the first refusal of any call (mali-metal's "not supported", through mm_set_refusal_hook) or the first
command buffer that failed on the GPU is logged once, with the call and the reason, and rewrites the marker: the process
carries on with mali-metal for the rest of its life (no switch in the middle of a frame or with live objects) and gets
the bridge from its next launch. A failed command buffer (N10) also ends the process once it is marked (_exit(70)): a
GPU that does not finish a frame's jobs left N9's backboardd alive on a black screen; launchd starts it again, on the
bridge. MTL2_NATIVE_FAILED_EXIT=0 keeps it running instead. mali-metal's lines that are not refusals but must be seen (its
report of a hung job) come to the same log through mm_set_log_hook, where the library has it.

The armed file is <process>@<pid>, one for each launch; its second line is the launch's start time as the kernel has
it ("start ..."). Several launches of one name run at once (MercuryPosterExtension draws each poster of the wallpaper
gallery in a process of its own; WidgetRenderer too): a launch that finds the armed file of another whose pid runs with
that start time leaves it alone and is not sent to the bridge by it. Any other armed file of its name (the pid gone, or
the pid given again after a reboot, backboardd's, with another start time) is a launch that did not end cleanly. Before
13 December the armed marker was <process> itself, so the second of two such launches took the first's armed line for
an unclean end and used the bridge. No lock is held on the file: runningboardd ends a suspended app that holds one
(0xdead10cc; N7a's Preferences and Notes, 13 December, under a first version with flock(2)). Each write of the armed
file is a whole new file renamed over it, so a launch beside it never reads half of one.

The armed file is removed by a clean exit (exit() or a return from main) with no refusal and no failed command
buffer, or once the launch is proven: MTL2_NATIVE_PROVEN_CBS command buffers (600 by default, about 10 s of frames) have
completed on mali-metal and MTL2_NATIVE_PROVEN_S seconds (15) have passed since the device opened, with no refusal and no
failed command buffer. A proven launch is not armed again. A refusal writes <process> and removes the armed file. /var/local/mtl2-native-proven ("PATTERN CBS SECONDS" lines, the
first that matches the process's name wins; absent, as by default: none) gives a process thresholds of its own, e.g.
"com.apple.WebKit.GPU 1 15" for WebKit's GPU process, which draws on demand (a few command buffers a minute) and is killed
when Safari closes, so 600 would never be reached; backboardd, which no line names, keeps 600 and 15. The proof is still
checked only when a command buffer completes, so whatever the thresholds, a launch that hangs or dies before one completes
SECONDS after the device opened is never proven. A daemon such as backboardd never exits cleanly: it is
killed at a shutdown, a reboot or a launchctl kickstart, so without the proof every ordinary reboot would send its next
launch to the bridge. Before the proof a reboot (a kernel panic, a shutdown) never marks: the armed file's "boot" line is
the boot it was written in (kern.bootsessionuuid; MTL2_NATIVE_BOOT_ID overrides it, for the host test), and an armed file
of another boot is removed, unmarked, by the next launch. A lack of frames is no fault either: backboardd at a lock screen
draws nothing for hours, is not proven, and before 14 December each reboot of a locked phone sent it to the bridge (phone
2). In one boot a crash, a kill or a hang the watchdog ends is a strike (<process>.strikes); MTL2_NATIVE_STRIKES (3) in a
row write the marker, so a crash loop ends on the bridge, and says so; a proof or a clean exit starts the count again. A
refusal or a failed command buffer marks at once, before the proof or after it. After the proof, a refusal or a failed
command buffer still marks (and a failed one still ends the process); only a crash or kill without either no longer
does. The watchdog's hang is never a refusal: before the proof or after it, it arms the launch (again, if the proof had
disarmed it) and ends it unmarked, a strike for the next launch to count. While the process runs and is not proven, the marker counts the command buffers that completed on mali-metal (at
1, 10, 100, ...), so the next launch's line says how far the last one got. Deleting the marker is how mali-metal is
tried again.

/var/local/mtl2-native-stay (mtl2-clients' syntax; absent: none) names processes that stay on mali-metal whatever happens:
a refusal or a failed command buffer is logged (the first once) but never marked and never ends the process, no armed file
is written (so a crash, a kill or a reboot does not mark it either), and a marker or armed file an earlier launch left is
removed at device open. It is for a process that metal2vulkan serves worse than mali-metal's refusals do: cameracaptured
(14 December, phone 2's N8): with the Camera never opened, mali-metal refuses some of its graph's pipelines at launch (tile
shaders, compare samplers, SIMD-group kernels) and it carries on; marked for that, its next launch was metal2vulkan's, which
refuses the same imageblocks, spends 90 s of CPU on each of its large fragment shaders before PanVK's compile budget
abandons it, and passes cameracaptured's 256 MB memory limit within 12 minutes: launchd started it again, and again,
8 to 9 times an hour, each launch powering both camera sensors up. Step 83 writes it ("cameracaptured" by default).

/var/local/mtl2-native-recover (mtl2-clients' syntax; step 83: "backboardd") names processes whose failed command buffers
are dropped in place (GPU fault 1215): logged at 1, 10, 100, ..., never marked, no exit, while others complete between them;
MTL2_NATIVE_RECOVER_RUN (30) in a row exit 70 unmarked and disarmed, so launchd starts it again on mali-metal. Refusals mark.

An app in the background is not armed (nmd_app_state, from UIKit's did-enter-background and will-enter-foreground
notifications): runningboardd kills suspended apps for memory or from the app switcher, which says nothing about
mali-metal, and before 14 December such a kill sent the next launch of Settings or Notes to the bridge. It is armed again
in the foreground until a clean exit or the proof; a refusal or a failed command buffer in the background still marks.

No code of metal2vulkan's is copied here: the bridge is called through its own C ABI, as the frontend always has.
"""
import importlib.util
import os
import sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "gen_stubs", os.path.join(here, "..", "..", "..", "mali-metal", "tools", "gen-stubs.py"))
gen_stubs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen_stubs)

RUNTIME = r'''
#ifndef NMD_VAR
#define NMD_VAR "/var/local"
#endif
#ifndef NMD_LIBRARY_NAME
#define NMD_LIBRARY_NAME "libmali_metal.dylib"
#endif

/* The plug-in's log (HotMetal2.mm: the system log, and /var/local/mtl2.log when that exists). */
extern void sm2_logs(const char *s);

static void
nmd_log(const char *fmt, ...)
{
   char text[768];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(text, sizeof(text), fmt, ap);
   va_end(ap);
   sm2_logs(text);
}

static const char *
nmd_process(void)
{
#ifdef __APPLE__
   return getprogname();
#else
   return program_invocation_short_name;
#endif
}

/* mtl2-clients' syntax (shell patterns, "-PATTERN" excludes, '#' comments): mtl2_clients_listed() above. */
static bool
nmd_listed(const char *path)
{
   return mtl2_clients_listed(path, nmd_process()) != 0;
}

static void
nmd_marker_path(char *out, size_t size)
{
   snprintf(out, size, "%s/mtl2-native-refused/%s", NMD_VAR, nmd_process());
}

/* This launch's armed file, <process>@<pid> (see the header). 1 while it is there. */
static int nmd_armed;

static void
nmd_armed_path(char *out, size_t size)
{
   snprintf(out, size, "%s/mtl2-native-refused/%s@%d", NMD_VAR, nmd_process(), (int)getpid());
}

/*@NMD_BOOT@*/

/* The armed file goes: a clean exit, the proof, a refusal (which writes the marker), a library that is not used. */
static void
nmd_disarm(void)
{
   char path[512];
   if (!nmd_armed)
      return;
   nmd_armed_path(path, sizeof(path));
   unlink(path);
   nmd_armed = 0;
}

/* The armed files of earlier launches of this name: one whose launch is not running (its pid gone, or another process
 * with its pid) did not end cleanly and becomes the marker (its line kept); one whose launch runs beside this one is
 * left alone. 1 when one became the marker. */
static int
nmd_reap(void)
{
   char dir[256], from[512], to[512], line[160], now[64];
   snprintf(dir, sizeof(dir), "%s/mtl2-native-refused", NMD_VAR);
   DIR *d = opendir(dir);
   if (!d)
      return 0;
   const char *me = nmd_process();
   size_t len = strlen(me);
   int reaped = 0;
   struct dirent *e;
   while ((e = readdir(d))) {
      const char *p = e->d_name;
      if (strncmp(p, me, len) || p[len] != '@' || !p[len + 1] || strspn(p + len + 1, "0123456789") != strlen(p + len + 1))
         continue;
      snprintf(from, sizeof(from), "%s/%s", dir, p);
      bool running = false;
      char boot[64] = "";
      FILE *f = fopen(from, "r");
      if (f) {
         char start[64] = "";
         while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "start ", 6))
               snprintf(start, sizeof(start), "%.*s", (int)strcspn(line + 6, "\n"), line + 6);
            if (!strncmp(line, "boot ", 5))
               snprintf(boot, sizeof(boot), "%.*s", (int)strcspn(line + 5, "\n"), line + 5);
         }
         fclose(f);
         pid_t pid = (pid_t)atoi(p + len + 1);
         running = start[0] && pid != getpid() && nmd_start_time(pid, now, sizeof(now)) && !strcmp(now, start);
      }
      if (running)
         continue;
      char cur[64];
      nmd_boot_id(cur, sizeof(cur));
      if (boot[0] && strcmp(boot, "?") && strcmp(cur, "?") && strcmp(boot, cur)) {
         /* a reboot (or a panic, or a shutdown) ended it: that says nothing about mali-metal */
         unlink(from);
         nmd_log("native-metal: the launch of pid %s ended with a reboot before its proof: not marked", p + len + 1);
         continue;
      }
      char spath[512];
      nmd_strikes_path(spath, sizeof(spath));
      int strikes = 0;
      FILE *sf = fopen(spath, "r");
      if (sf) {
         if (fscanf(sf, "%d", &strikes) != 1)
            strikes = 0;
         fclose(sf);
      }
      strikes++;
      if (strikes >= nmd_strikes_max()) {
         nmd_marker_path(to, sizeof(to));
         if (rename(from, to) == 0)
            reaped = 1;
         unlink(spath);
      } else {
         sf = fopen(spath, "w");
         if (sf) {
            fprintf(sf, "%d\n", strikes);
            fclose(sf);
            chmod(spath, 0666);
         }
         unlink(from);
         nmd_log("native-metal: the launch of pid %s ended uncleanly in this boot before its proof (%d of %d in a row "
                 "mark): not marked", p + len + 1, strikes, nmd_strikes_max());
      }
   }
   closedir(d);
   return reaped;
}

/* listed in mtl2-native-stay: nothing marks this process (see the header) */
static int nmd_stay;
/* mtl2-native-recover (see the header): failures in a row, in all, and the run that ends the process */
static int nmd_recover;
static unsigned long nmd_fail_run, nmd_fail_total, nmd_recover_run;

/* mtl2-native-stay: the marker and the armed files an earlier launch of this name left go (said, with the marker's line) */
static void
nmd_unmark(void)
{
   char dir[256], path[512], why[256] = "";
   snprintf(dir, sizeof(dir), "%s/mtl2-native-refused", NMD_VAR);
   nmd_marker_path(path, sizeof(path));
   FILE *m = fopen(path, "r");
   if (m) {
      if (!fgets(why, sizeof(why), m))
         why[0] = 0;
      fclose(m);
      why[strcspn(why, "\n")] = 0;
      if (unlink(path) == 0)
         nmd_log("native-metal: listed in mtl2-native-stay: %s removed (%s)", path, why);
   }
   DIR *d = opendir(dir);
   if (!d)
      return;
   const char *me = nmd_process();
   size_t len = strlen(me);
   struct dirent *e;
   while ((e = readdir(d))) {
      const char *p = e->d_name;
      if (strncmp(p, me, len) || p[len] != '@' || !p[len + 1] || strspn(p + len + 1, "0123456789") != strlen(p + len + 1))
         continue;
      snprintf(path, sizeof(path), "%s/%s", dir, p);
      unlink(path);
   }
   closedir(d);
}

static int nmd_refused;
static int nmd_is_native;
/* in the background (nmd_app_state): not armed */
static int nmd_in_background;
/* Writes to the marker: the refusal, the armed line and its count, and the clean exit's removal. */
static pthread_mutex_t nmd_marker_lock = PTHREAD_MUTEX_INITIALIZER;
static char nmd_launch[64];
static unsigned long nmd_completed;
/* The proof (see the header): from here a crash or a kill of this launch no longer sends the next one to the bridge. */
static int nmd_proven;
static unsigned long nmd_proven_cbs = 600, nmd_proven_s = 15;
static struct timespec nmd_t0;

static unsigned long
nmd_env_ul(const char *name, unsigned long dflt)
{
   const char *v = getenv(name);
   char *end = NULL;
   if (!v || !*v)
      return dflt;
   unsigned long x = strtoul(v, &end, 10);
   return end && !*end ? x : dflt;
}

/* /var/local/mtl2-native-proven: the proof's thresholds for some processes, where the defaults (MTL2_NATIVE_PROVEN_*, 600 and
 * 15) do not fit. Lines "PATTERN CBS SECONDS"; '#' to the end of a line is a comment; PATTERN is a shell pattern (fnmatch,
 * mtl2-clients' words) on the process's name. The first line that matches gives this process its thresholds and wins over
 * the MTL2_NATIVE_PROVEN_* lines of mtl2-env (which every process reads); a process no line matches keeps those. CBS 0 is 1:
 * the proof is checked only when a command buffer completes on mali-metal, so a process that hangs or dies before one
 * completes after SECONDS is never proven, whatever the line says. A line that is not three words (a name, two numbers) is
 * said in the log and skipped, and so is a "-PATTERN" (no exclusions here). Returns the number of the line used, 0 for none. */
#define NMD_PROVEN_FILE NMD_VAR "/mtl2-native-proven"
static int
nmd_proven_for(const char *name, unsigned long *cbs, unsigned long *secs)
{
   FILE *f = fopen(NMD_PROVEN_FILE, "r");
   if (!f)
      return 0;
   char line[256];
   int no = 0, used = 0;
   while (!used && fgets(line, sizeof(line), f)) {
      no++;
      line[strcspn(line, "#\n")] = 0;
      char pat[128], c[24], s[24], extra[2], *e1 = NULL, *e2 = NULL;
      int k = sscanf(line, "%127s %23s %23s %1s", pat, c, s, extra);
      if (k <= 0)
         continue; /* blank or a comment */
      unsigned long vc = strtoul(c, &e1, 10), vs = strtoul(s, &e2, 10);
      if (k != 3 || pat[0] == '-' || c[0] == '-' || s[0] == '-' || *e1 || *e2) {
         nmd_log("native-metal: %s line %d is not \"PATTERN CBS SECONDS\": skipped", NMD_PROVEN_FILE, no);
         continue;
      }
      if (fnmatch(pat, name, 0) == 0) {
         *cbs = vc ? vc : 1;
         *secs = vs;
         used = no;
      }
   }
   fclose(f);
   return used;
}

static unsigned long
nmd_seconds(void)
{
   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   return (unsigned long)(now.tv_sec - nmd_t0.tv_sec);
}

static void
nmd_mark(const char *call, const char *reason)
{
   char dir[256], path[512];
   if (nmd_stay)
      return; /* mtl2-native-stay: never marked */
   snprintf(dir, sizeof(dir), "%s/mtl2-native-refused", NMD_VAR);
   mkdir(dir, 0777);
   chmod(dir, 0777);
   nmd_marker_path(path, sizeof(path));
   pthread_mutex_lock(&nmd_marker_lock);
   int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
   if (fd < 0) {
      pthread_mutex_unlock(&nmd_marker_lock);
      nmd_log("native-metal: cannot write %s (%s): this process will try mali-metal again on its next launch", path,
              strerror(errno));
      return;
   }
   dprintf(fd, "nmb_%s: %s\n", call ? call : "?", reason ? reason : "");
   close(fd);
   nmd_disarm();
   pthread_mutex_unlock(&nmd_marker_lock);
}

/* The armed file: this launch is on mali-metal and has not ended cleanly yet, and its start time. Each write is a new
 * file renamed over the last, so a launch beside this one never reads half of it. Called with nmd_marker_lock held, or
 * before the process is native. False when it cannot be written. */
static bool
nmd_arm(unsigned long completed)
{
   char dir[256], path[512], tmp[512], start[64];
   if (nmd_stay)
      return true; /* mtl2-native-stay: no armed file, so no end of this launch marks it */
   snprintf(dir, sizeof(dir), "%s/mtl2-native-refused", NMD_VAR);
   mkdir(dir, 0777);
   chmod(dir, 0777);
   nmd_armed_path(path, sizeof(path));
   snprintf(tmp, sizeof(tmp), "%s/.arming-%s@%d", dir, nmd_process(), (int)getpid());
   if (!nmd_start_time(getpid(), start, sizeof(start)))
      snprintf(start, sizeof(start), "?");
   int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
   if (fd < 0)
      return false;
   fchmod(fd, 0666);
   char boot[64];
   nmd_boot_id(boot, sizeof(boot));
   int n = dprintf(fd, "nmb_device_open: the launch of %s (pid %d) on mali-metal did not end cleanly (a crash, a kill "
                   "or a hang, %d in a row in one boot); %lu command buffers had completed\nstart %s\nboot %s\n",
                   nmd_launch, (int)getpid(), nmd_strikes_max(), completed, start, boot);
   if (close(fd) != 0 || n <= 0 || rename(tmp, path) != 0) {
      unlink(tmp);
      return false;
   }
   nmd_armed = 1;
   return true;
}

/* mali-metal's refusal hook: the first refusal of the process is logged and marked; the rest only counted. */
static void
nmd_on_refusal(const char *call, const char *reason)
{
   if (__atomic_exchange_n(&nmd_refused, 1, __ATOMIC_SEQ_CST))
      return;
   char path[512];
   if (nmd_stay) {
      nmd_log("native-metal: refused: nmb_%s: %s; not marked (mtl2-native-stay): this process stays on mali-metal, at "
              "this launch and the next", call ? call : "?", reason ? reason : "");
      return;
   }
   /* The watchdog's hang (mali-metal ends the process after this hook returns) is a strike, as the header says, and
    * not a refusal: it says the queue stood still, not that the driver lacks something. On phone 1 (iOS 27.3, 20 Dec)
    * it fired in a backboardd proven 23 minutes before, with eight cores busy and 25 MiB free; marked for it, the next
    * backboardd was metal2vulkan's, at that launch and after every reboot until the marker was deleted by hand. So
    * the launch is armed (again, if its proof had disarmed it) and ends unmarked: the next launch counts it with the
    * crashes and kills (MTL2_NATIVE_STRIKES in a row in one boot mark; a proof between them starts the count again). */
   static const char hang[] = "mali-metal: watchdog:";
   if (reason && !strncmp(reason, hang, sizeof(hang) - 1)) {
      pthread_mutex_lock(&nmd_marker_lock);
      const bool armed = nmd_arm(nmd_completed);
      pthread_mutex_unlock(&nmd_marker_lock);
      nmd_log("native-metal: nmb_%s: %s; a hang is a strike, not a refusal: not marked (%d in a row in one boot "
              "mark)%s", call ? call : "?", reason, nmd_strikes_max(),
              armed ? "" : "; the armed file could not be written, so this one is not counted");
      return;
   }
   nmd_marker_path(path, sizeof(path));
   nmd_log("native-metal: refused: nmb_%s: %s; this process stays on mali-metal, metal2vulkan from its next launch (%s)",
           call ? call : "?", reason ? reason : "", path);
   nmd_mark(call, reason);
}

/* mali-metal's command buffers, as the frontend releases them: a failed one is a refusal of the process, a completed one
 * is counted in the armed marker (at 1, 10, 100, ...). */
static void (*nmd_mm_release)(NmbCommandBuffer *), (*nmd_mm_release_later)(NmbCommandBuffer *);
static uint64_t (*nmd_mm_status)(const NmbCommandBuffer *);
static size_t (*nmd_mm_error)(const NmbCommandBuffer *, char *, size_t);
static int (*nmd_mm_wait)(NmbCommandBuffer *, uint64_t);

/* mali-metal's lines that must reach the log whatever MM_VERBOSE says (mm_set_log_hook): the report of a hung job */
static void
nmd_log_line(const char *line)
{
   nmd_log("%s", line);
}

/* N10: a command buffer that failed on the GPU (N9: a job that never finished, every frame, a black screen for good)
 * ends the process once it is marked, so that launchd starts it again on metal2vulkan; MTL2_NATIVE_FAILED_EXIT=0 (an
 * mtl2-env line) keeps it running on mali-metal, as before N10, for experiments that want more than the first. */
#define NMD_FAILED_EXIT_STATUS 70
static void
nmd_failed_exit(void)
{
   const char *stay = getenv("MTL2_NATIVE_FAILED_EXIT");
   if (nmd_stay)
      return; /* mtl2-native-stay: the exit is how a marked process gets metal2vulkan, which this one does not */
   if (stay && !strcmp(stay, "0")) {
      static int said;
      if (!__atomic_exchange_n(&said, 1, __ATOMIC_SEQ_CST))
         nmd_log("native-metal: MTL2_NATIVE_FAILED_EXIT=0: this process stays on mali-metal after its failed command "
                 "buffer");
      return;
   }
   nmd_log("native-metal: a command buffer failed on the GPU: %s exits (status %d) so that it is started again, on "
           "metal2vulkan (the marker)", nmd_process(), NMD_FAILED_EXIT_STATUS);
   _exit(NMD_FAILED_EXIT_STATUS);
}

static void
nmd_release(NmbCommandBuffer *cb, void (*release)(NmbCommandBuffer *))
{
   uint64_t status = cb ? nmd_mm_status(cb) : 0;
   if ((status == 2 || status == 3) && release == nmd_mm_release) { /* committed, still running: mali-metal's release waits for it anyway (but on
                                      * its queue's own threads, from a handler, it does not: P1; nor does this) */
      nmd_mm_wait(cb, UINT64_MAX);
      status = nmd_mm_status(cb);
   }
   if (status == 5 && nmd_recover) {
      /* mtl2-native-recover: dropped in place, not marked; a long run of them restarts the process, unmarked */
      const unsigned long run = __atomic_add_fetch(&nmd_fail_run, 1, __ATOMIC_SEQ_CST);
      const unsigned long total = __atomic_add_fetch(&nmd_fail_total, 1, __ATOMIC_SEQ_CST);
      unsigned long p = 1;
      while (p < total && p <= (unsigned long)-1 / 10)
         p *= 10;
      if (p == total || run >= nmd_recover_run) {
         char why[256] = "";
         nmd_mm_error(cb, why, sizeof(why));
         nmd_log("native-metal: a command buffer failed on the GPU: %s; dropped, not marked (mtl2-native-recover): %lu "
                 "failed in this launch, %lu in a row", why[0] ? why : "no reason given", total, run);
      }
      if (run >= nmd_recover_run) {
         nmd_log("native-metal: %lu command buffers in a row failed on the GPU (MTL2_NATIVE_RECOVER_RUN %lu): %s exits "
                 "(status %d), not marked, so that it is started again on mali-metal", run, nmd_recover_run,
                 nmd_process(), NMD_FAILED_EXIT_STATUS);
         pthread_mutex_lock(&nmd_marker_lock);
         nmd_disarm(); /* no armed file: this end is no strike, so it never adds up to metal2vulkan */
         pthread_mutex_unlock(&nmd_marker_lock);
         _exit(NMD_FAILED_EXIT_STATUS);
      }
   } else if (status == 5) {
      char why[256] = "", reason[320];
      nmd_mm_error(cb, why, sizeof(why));
      snprintf(reason, sizeof(reason), "mali-metal: a command buffer failed on the GPU: %s",
               why[0] ? why : "no reason given");
      nmd_on_refusal("command_buffer_commit", reason);
      nmd_failed_exit();
   } else if (status == 4) {
      __atomic_store_n(&nmd_fail_run, 0, __ATOMIC_SEQ_CST);
      unsigned long n = __atomic_add_fetch(&nmd_completed, 1, __ATOMIC_SEQ_CST), p = 1;
      while (p < n && p <= (unsigned long)-1 / 10)
         p *= 10;
      if (!__atomic_load_n(&nmd_proven, __ATOMIC_SEQ_CST) && n >= nmd_proven_cbs && nmd_seconds() >= nmd_proven_s) {
         char path[512];
         unsigned long secs = nmd_seconds();
         int now_proven = 0;
         pthread_mutex_lock(&nmd_marker_lock);
         if (!__atomic_load_n(&nmd_refused, __ATOMIC_SEQ_CST) && !__atomic_exchange_n(&nmd_proven, 1, __ATOMIC_SEQ_CST)) {
            nmd_armed_path(path, sizeof(path));
            nmd_disarm();
            nmd_clear_strikes();
            now_proven = 1;
         }
         pthread_mutex_unlock(&nmd_marker_lock);
         if (now_proven)
            nmd_log("native-metal: this launch is proven (%lu command buffers completed in %lu s): %s is removed, so a "
                    "reboot, a kill or a crash from here does not send the next launch to metal2vulkan (a refusal or a "
                    "failed command buffer still does)", n, secs, path);
      } else if (p == n) {
         pthread_mutex_lock(&nmd_marker_lock);
         if (!__atomic_load_n(&nmd_refused, __ATOMIC_SEQ_CST) && !__atomic_load_n(&nmd_proven, __ATOMIC_SEQ_CST) &&
             !nmd_in_background)
            nmd_arm(n);
         pthread_mutex_unlock(&nmd_marker_lock);
      }
   }
   release(cb);
}

static void nmd_command_buffer_release(NmbCommandBuffer *cb) { nmd_release(cb, nmd_mm_release); }
static void nmd_command_buffer_release_later(NmbCommandBuffer *cb) { nmd_release(cb, nmd_mm_release_later); }

/* An app in the background is not armed: runningboardd suspends it there and may kill it at any time (memory, the
 * app switcher), which is no failure of mali-metal's, yet before 14 December it left the armed file, and the next launch
 * of Settings or Notes (N7: killed with 0 command buffers completed) was metal2vulkan's. Back in the foreground it is
 * armed again, until a clean exit or the proof. A refusal or a failed command buffer in the background still marks. */
void
nmd_app_state(int background)
{
   pthread_mutex_lock(&nmd_marker_lock);
   nmd_in_background = background;
   if (__atomic_load_n(&nmd_is_native, __ATOMIC_SEQ_CST) && !__atomic_load_n(&nmd_refused, __ATOMIC_SEQ_CST) &&
       !__atomic_load_n(&nmd_proven, __ATOMIC_SEQ_CST)) {
      if (background)
         nmd_disarm();
      else if (!nmd_armed)
         nmd_arm(__atomic_load_n(&nmd_completed, __ATOMIC_SEQ_CST));
   }
   pthread_mutex_unlock(&nmd_marker_lock);
}

#ifdef __APPLE__
/* UIKit posts these on the local centre (NSNotificationCenter's defaultCenter), on the main thread */
static void
nmd_app_note(CFNotificationCenterRef centre, void *observer, CFNotificationName name, const void *object,
             CFDictionaryRef info)
{
   nmd_app_state(CFEqual(name, CFSTR("UIApplicationDidEnterBackgroundNotification")));
}
#endif

/* A clean exit with no refusal and no failed command buffer: the armed marker goes, the next launch tries again. */
static void
nmd_clean_exit(void)
{
   char path[512];
   pthread_mutex_lock(&nmd_marker_lock);
   if (__atomic_load_n(&nmd_is_native, __ATOMIC_SEQ_CST) && !__atomic_load_n(&nmd_refused, __ATOMIC_SEQ_CST)) {
      nmd_armed_path(path, sizeof(path));
      nmd_disarm();
      nmd_clear_strikes();
   }
   pthread_mutex_unlock(&nmd_marker_lock);
}

int
nmd_native(void)
{
   return nmd_is_native;
}

bool (*nmd_texture_swizzle)(NmbTexture *, uint64_t);

/* metal2vulkan's device for this process, when it may have one. /var/local/mtl2-bridge (mtl2-clients' syntax) names the
 * processes that may; absent, every process may, as before the file existed. A PanVK device wires 57 MiB before its first
 * texture (docs/ios27/METAL-MEMORY.md), so a root that gives every process a device (METAL_EVERYWHERE=1) lists the
 * compositor alone: any other process draws on mali-metal or has no Metal device, as a process off mtl2-clients has none. */
static NmbDevice *
nmd_bridge_open(const char *loader, const char *cache)
{
   if (access(NMD_VAR "/mtl2-bridge", F_OK) == 0 && !nmd_listed(NMD_VAR "/mtl2-bridge")) {
      nmd_log("native-metal: not on mali-metal and not listed in mtl2-bridge: no Metal device for this process "
              "(metal2vulkan's wires 57 MiB a process; to allow it, add the process's name to %s)", NMD_VAR "/mtl2-bridge");
      return NULL;
   }
   if (nmbx_pass_descriptor_bytes() != sizeof(struct NmbRenderPassDescriptor)) /* it would misread every render pass */
      return nmd_log("native-metal: metal2vulkan's bridge was built from another NativeMetalObjects.h (a %llu-byte render "
                     "pass descriptor, this frontend's is %zu): no Metal device for this process; rebuild the bridge",
                     (unsigned long long)nmbx_pass_descriptor_bytes(), sizeof(struct NmbRenderPassDescriptor)), NULL;
   return nmb_device_open(loader, cache);
}

NmbDevice *
nmd_device_open(const char *loader, const char *cache)
{
   char path[512];
   if (__atomic_load_n(&nmd_is_native, __ATOMIC_SEQ_CST))
      return nmd.device_open("starbite", cache); /* a second device of the process: mali-metal's, as the first */
   if (!nmd_listed(NMD_VAR "/mtl2-native"))
      return nmd_bridge_open(loader, cache);
   nmd_stay = nmd_listed(NMD_VAR "/mtl2-native-stay");
   nmd_recover = !nmd_stay && nmd_listed(NMD_VAR "/mtl2-native-recover");
   if (!(nmd_recover_run = nmd_env_ul("MTL2_NATIVE_RECOVER_RUN", 30)))
      nmd_recover_run = 1;
   nmd_stay ? nmd_unmark() : (void)nmd_reap();
   nmd_marker_path(path, sizeof(path));
   FILE *m = nmd_stay ? NULL : fopen(path, "r");
   if (m) {
      char why[256] = {0};
      if (!fgets(why, sizeof(why), m))
         why[0] = 0;
      fclose(m);
      why[strcspn(why, "\n")] = 0;
      nmd_log("native-metal: listed in mtl2-native, but mali-metal refused on an earlier launch, or that launch did not "
              "end cleanly (%s: %s): metal2vulkan; delete the file to try mali-metal again", path, why);
      return nmd_bridge_open(loader, cache);
   }
   /* armed before the first call into mali-metal: from here a crash anywhere, the library's load included, leaves it */
   const time_t now = time(NULL);
   struct tm tm;
   strftime(nmd_launch, sizeof(nmd_launch), "%Y-%m-%d %H:%M:%S UTC", gmtime_r(&now, &tm));
   clock_gettime(CLOCK_MONOTONIC, &nmd_t0);
   nmd_proven_cbs = nmd_env_ul("MTL2_NATIVE_PROVEN_CBS", 600);
   nmd_proven_s = nmd_env_ul("MTL2_NATIVE_PROVEN_S", 15);
   char proven_from[160] = "";
   int proven_line = nmd_proven_for(nmd_process(), &nmd_proven_cbs, &nmd_proven_s);
   if (proven_line)
      snprintf(proven_from, sizeof(proven_from), ", %s line %d", NMD_PROVEN_FILE, proven_line);
   if (!nmd_arm(0)) {
      nmd_log("native-metal: listed in mtl2-native, but %s cannot be written (%s): metal2vulkan (without it a crash on "
              "mali-metal would come back at every launch)", path, strerror(errno));
      return nmd_bridge_open(loader, cache);
   }
   const char *slash = loader ? strrchr(loader, '/') : NULL;
   char lib[512];
   snprintf(lib, sizeof(lib), "%.*s%s", slash ? (int)(slash - loader + 1) : 0, slash ? loader : "", NMD_LIBRARY_NAME);
   void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
   if (!h) {
      nmd_log("native-metal: listed in mtl2-native, but %s does not load (%s): metal2vulkan", lib, dlerror());
      nmd_disarm();
      return nmd_bridge_open(loader, cache);
   }
   struct nmd_abi_entry {
      const char *name;
      void (*fn)(void);
      bool implemented;
   };
   const struct nmd_abi_entry *abi = (const struct nmd_abi_entry *)dlsym(h, "mmd_abi");
   const unsigned *count = (const unsigned *)dlsym(h, "mmd_abi_count");
   void (*hook)(void (*)(const char *, const char *)) =
      (void (*)(void (*)(const char *, const char *)))dlsym(h, "mm_set_refusal_hook");
   if (!abi || !count || !hook) {
      nmd_log("native-metal: %s has no mmd_abi/mm_set_refusal_hook: metal2vulkan", lib);
      nmd_disarm();
      dlclose(h);
      return nmd_bridge_open(loader, cache);
   }
   struct nmd_table t = nmd;
   unsigned implemented = 0;
   for (unsigned i = 0; i < sizeof(nmd_names) / sizeof(nmd_names[0]); i++) {
      unsigned j = 0;
      while (j < *count && strcmp(abi[j].name, nmd_names[i].name))
         j++;
      if (j == *count) {
         /* a library built from an older header than this frontend's: not used */
         nmd_log("native-metal: %s lacks %s (built from another NativeMetalObjects.h): metal2vulkan", lib,
                 nmd_names[i].name);
         nmd_disarm();
         dlclose(h);
         return nmd_bridge_open(loader, cache);
      }
      memcpy((char *)&t + nmd_names[i].offset, &abi[j].fn, sizeof(abi[j].fn));
      implemented += abi[j].implemented;
   }
   hook(nmd_on_refusal);
   /* N10: mali-metal's must-say lines (its hang report) to our log; a library from before N10 has no such hook */
   void (*log_hook)(void (*)(const char *)) = (void (*)(void (*)(const char *)))dlsym(h, "mm_set_log_hook");
   if (log_hook)
      log_hook(nmd_log_line);
   else
      nmd_log("native-metal: %s exports no mm_set_log_hook: its report of a hung job goes to its standard error "
              "(MM_LOG_FILE= in mtl2-env keeps a copy)", lib);
   NmbDevice *d = t.device_open("starbite", cache);
   if (!d) {
      const char *why = t.last_error();
      if (!__atomic_load_n(&nmd_refused, __ATOMIC_SEQ_CST)) {
         /* a device that does not open is a refusal of the process, whatever its reason: marked */
         __atomic_store_n(&nmd_refused, 1, __ATOMIC_SEQ_CST);
         nmd_log("native-metal: mali-metal refused the device (%s): metal2vulkan for this launch and the next", why);
         nmd_mark("device_open", why);
      } else {
         nmd_log("native-metal: mali-metal refused the device: metal2vulkan for this launch and the next");
      }
      hook(NULL);
      if (log_hook)
         log_hook(NULL);
      return nmd_bridge_open(loader, cache);
   }
   nmd_mm_release = t.command_buffer_release;
   nmd_mm_status = t.command_buffer_status;
   nmd_mm_error = t.command_buffer_error;
   nmd_mm_wait = t.command_buffer_wait;
   nmd_mm_release_later = t.command_buffer_release_later;
   t.command_buffer_release = nmd_command_buffer_release;
   t.command_buffer_release_later = nmd_command_buffer_release_later;
   nmd = t;
   /* Metal's texture swizzle: beside the ABI, so a library from before it still loads (and swizzles nothing, as before) */
   nmd_texture_swizzle = (bool (*)(NmbTexture *, uint64_t))dlsym(h, "mm_texture_swizzle");
   __atomic_store_n(&nmd_is_native, 1, __ATOMIC_SEQ_CST);
   atexit(nmd_clean_exit);
#ifdef __APPLE__
   CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), &nmd_in_background, nmd_app_note,
                                   CFSTR("UIApplicationDidEnterBackgroundNotification"), NULL,
                                   CFNotificationSuspensionBehaviorDeliverImmediately);
   CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), &nmd_in_background, nmd_app_note,
                                   CFSTR("UIApplicationWillEnterForegroundNotification"), NULL,
                                   CFNotificationSuspensionBehaviorDeliverImmediately);
#endif
   if (nmd_stay) {
      Dl_info at;
      nmd_log("native-metal: mali-metal for this process (%s at %p; %u of %u calls implemented, the rest refuse), listed "
              "in %s: it stays on mali-metal whatever happens (a refusal or a failed command buffer is logged, never "
              "marked; no armed file)", lib, dladdr((const void *)abi, &at) ? at.dli_fbase : NULL, implemented,
              (unsigned)(sizeof(nmd_names) / sizeof(nmd_names[0])), NMD_VAR "/mtl2-native-stay");
      return d;
   }
   if (nmd_recover)
      nmd_log("native-metal: listed in %s: a command buffer that fails on the GPU is dropped in place, never marked; %lu "
              "in a row restart this process, unmarked", NMD_VAR "/mtl2-native-recover", nmd_recover_run);
   nmd_armed_path(path, sizeof(path));
   /* N10.2: where the library is loaded, so a crash report's addresses symbolize (atos -l <this>) */
   Dl_info where;
   const void *base = dladdr((const void *)abi, &where) ? where.dli_fbase : NULL;
   nmd_log("native-metal: mali-metal for this process (%s at %p; %u of %u calls implemented, the rest refuse); %s stays "
           "until a clean exit or until this launch is proven (%lu command buffers and %lu s%s); before then %d crashes or "
           "kills in a row in this boot make the next launch metal2vulkan's, a reboot never does", lib, base, implemented,
           (unsigned)(sizeof(nmd_names) / sizeof(nmd_names[0])), path, nmd_proven_cbs, nmd_proven_s, proven_from,
           nmd_strikes_max());
   return d;
}
'''


def main():
    header, outdir = sys.argv[1:3]
    protos = gen_stubs.prototypes(header)
    with open(os.path.join(outdir, "NativeMetalDispatch.h"), "w") as h:
        h.write("/* Generated by tools/ios27/metal/gen-native-dispatch.py from NativeMetalObjects.h: do not edit. */\n")
        h.write("#ifndef NATIVE_METAL_DISPATCH_H\n#define NATIVE_METAL_DISPATCH_H\n#include \"bridge/NativeMetalObjects.h\"\n")
        h.write("#ifdef __cplusplus\nextern \"C\" {\n#endif\n")
        h.write("/* One entry per nmb_* call: metal2vulkan's bridge, or mali-metal's mmd_* when nmd_device_open picked it. */\n")
        h.write("struct nmd_table {\n")
        for ret, name, args in protos:
            sep = "" if ret.endswith("*") else " "
            h.write(f"   {ret}{sep}(*{name[4:]})({args});\n")
        h.write("};\nextern struct nmd_table nmd;\n")
        h.write("/* The device, from the driver /var/local/mtl2-native picks for this process (the bridge by default). */\n")
        h.write("NmbDevice *nmd_device_open(const char *loader, const char *cache);\n")
        h.write("/* 1 when this process runs on mali-metal. */\nint nmd_native(void);\n")
        h.write("/* mali-metal's mm_texture_swizzle (Metal's swizzle of a texture or a view no other object holds, MTLTextureSwizzleChannels as\n"
                " * four bytes, red's lowest): NULL on the bridge or with a library that has none. */\n"
                "extern bool (*nmd_texture_swizzle)(NmbTexture *, uint64_t);\n")
        h.write("/* The app went to the background (1) or came back (0): not armed while there (UIKit's notifications on Darwin). */\n")
        h.write("void nmd_app_state(int background);\n#ifdef __cplusplus\n}\n#endif\n#ifndef NMD_NO_MACROS\n")
        for _, name, _ in protos:
            h.write(f"#define {name} (nmd.{name[4:]})\n")
        h.write("#endif\n#endif\n")
    with open(os.path.join(outdir, "NativeMetalDispatch.c"), "w") as c:
        c.write("/* Generated by tools/ios27/metal/gen-native-dispatch.py from NativeMetalObjects.h: do not edit. */\n")
        c.write("#define _GNU_SOURCE\n#define NMD_NO_MACROS\n")
        c.write("#include <dirent.h>\n#include <dlfcn.h>\n#include <errno.h>\n#include <fcntl.h>\n#include <stdarg.h>\n#include <stdio.h>\n")
        c.write("#include <pthread.h>\n#include <stdlib.h>\n#include <string.h>\n#include <sys/stat.h>\n#include <time.h>\n")
        c.write("#include <unistd.h>\n#ifdef __APPLE__\n#include <CoreFoundation/CoreFoundation.h>\n#include <sys/sysctl.h>\n#include <sys/time.h>\n#endif\n")
        c.write("#include \"NativeMetalDispatch.h\"\n\n")
        # the mtl2-clients / mtl2-native parser, one copy for HotMetal2.mm and this file (tools/ios27/metal2/mtl2_clients.h)
        with open(os.path.join(here, '..', 'metal2', 'mtl2_clients.h')) as m:
            c.write("/* tools/ios27/metal2/mtl2_clients.h, copied in */\n" + m.read() + "\n")
        c.write("struct nmd_table nmd = {\n")
        for _, name, _ in protos:
            c.write(f"   {name},\n")
        c.write("};\n\nstatic const struct {\n   const char *name;\n   size_t offset;\n} nmd_names[] = {\n")
        for _, name, _ in protos:
            c.write(f"   {{\"{name}\", offsetof(struct nmd_table, {name[4:]})}},\n")
        c.write("};\n")
        # the start time, boot identity and strikes (tools/ios27/metal/native-dispatch-boot.h), copied in at its marker
        with open(os.path.join(here, 'native-dispatch-boot.h')) as b:
            boot = "/* tools/ios27/metal/native-dispatch-boot.h, copied in */\n" + b.read()
        assert RUNTIME.count("/*@NMD_BOOT@*/") == 1
        c.write(RUNTIME.replace("/*@NMD_BOOT@*/", boot))
    print(f"gen-native-dispatch: {len(protos)} nmb_* calls in the switch", file=sys.stderr)


main()
