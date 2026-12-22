/* SPDX-License-Identifier: MIT-0 */
/*
 * tools/ios27/metal/native-dispatch-boot.h: the parts of native-metal's switch (gen-native-dispatch.py copies this file
 * into NativeMetalDispatch.c, after the armed file's path) that tell one launch from another: a process's start time, this
 * boot's identity, and the unclean ends in a row within one boot (a reboot never marks a process; a crash loop does).
 * Not a header of its own: it uses the generated file's nmd_log, nmd_process and NMD_VAR.
 */
/* A process's start time as the kernel has it, for telling a running launch from an earlier one that had its pid. False
 * when the process is not there. */
static bool
nmd_start_time(pid_t pid, char *out, size_t size)
{
#ifdef __APPLE__
   struct kinfo_proc kp;
   size_t len = sizeof(kp);
   int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
   memset(&kp, 0, sizeof(kp));
   if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0 || len != sizeof(kp) || kp.kp_proc.p_pid != pid)
      return false;
   snprintf(out, size, "%ld.%06d", (long)kp.kp_proc.p_starttime.tv_sec, (int)kp.kp_proc.p_starttime.tv_usec);
   return true;
#else
   char path[64], buf[1024];
   snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
   FILE *f = fopen(path, "r");
   if (!f)
      return false;
   size_t n = fread(buf, 1, sizeof(buf) - 1, f);
   fclose(f);
   buf[n] = 0;
   char *p = strrchr(buf, ')'); /* the name may hold spaces: the fields after it, starttime the 20th */
   for (int field = 2; p && field < 22; field++)
      p = strchr(p + 1, ' ');
   if (!p)
      return false;
   snprintf(out, size, "%.*s", (int)strcspn(p + 1, " "), p + 1);
   return true;
#endif
}

/* This boot's identity, for telling a launch a reboot ended from one that crashed or was killed in this boot:
 * MTL2_NATIVE_BOOT_ID when set (the host test), else kern.bootsessionuuid (Darwin) or /proc/sys/kernel/random/boot_id
 * (Linux), kern.boottime when the uuid is missing; "?" when none can be read (then every unclean end counts as one of this boot, as before). */
static void
nmd_boot_id(char *out, size_t size)
{
   const char *env = getenv("MTL2_NATIVE_BOOT_ID");
   if (env && *env) {
      snprintf(out, size, "%s", env);
      return;
   }
   snprintf(out, size, "?");
#ifdef __APPLE__
   char buf[64] = "";
   size_t len = sizeof(buf) - 1;
   if (sysctlbyname("kern.bootsessionuuid", buf, &len, NULL, 0) == 0 && len > 0) {
      buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
      snprintf(out, size, "%.*s", (int)strcspn(buf, "\n"), buf);
   } else {
      /* a kernel without the uuid: the boot time is as good (two boots never share a second) */
      struct timeval bt;
      size_t btl = sizeof(bt);
      if (sysctlbyname("kern.boottime", &bt, &btl, NULL, 0) == 0 && btl == sizeof(bt) && bt.tv_sec > 0)
         snprintf(out, size, "boottime %ld", (long)bt.tv_sec);
   }
#else
   FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
   if (f) {
      char buf[64];
      if (fgets(buf, sizeof(buf), f))
         snprintf(out, size, "%.*s", (int)strcspn(buf, "\n"), buf);
      fclose(f);
   }
#endif
   if (!out[0])
      snprintf(out, size, "?");
}

/* Unclean ends in a row within one boot, with no proven launch or clean exit between: <process>.strikes. A crash or a
 * kill of a launch that was not proven yet is one; the NMD_STRIKES-th in a row marks (a crash loop on mali-metal is a
 * fault of its own: the bridge from the next launch, never a boot loop). MTL2_NATIVE_STRIKES= sets the number. */
#define NMD_STRIKES 3

static int
nmd_strikes_max(void)
{
   const char *env = getenv("MTL2_NATIVE_STRIKES");
   int n = env && *env ? atoi(env) : NMD_STRIKES;
   return n >= 1 ? n : 1;
}

static void
nmd_strikes_path(char *out, size_t size)
{
   snprintf(out, size, "%s/mtl2-native-refused/%s.strikes", NMD_VAR, nmd_process());
}

static void
nmd_clear_strikes(void)
{
   char path[512];
   nmd_strikes_path(path, sizeof(path));
   unlink(path);
}
