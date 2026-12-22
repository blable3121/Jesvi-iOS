// SPDX-License-Identifier: MIT
// tools/ios27/metal2/SurfaceImportSweep.h: part of NativeBridgeMetalFrontend.mm (included after the native IOSurface import
// cache's declarations, before surfaceBuffer; a file of its own for the size rule). The rule itself is SurfaceSweep.h (plain
// C, host-tested); this is where the frontend applies it to its cache, and the 30 s lines of SWEET_MTL2_SURFACE_SWEEP=2.
// The sweep (on by default; SWEET_MTL2_SURFACE_SWEEP=0 in mtl2-env turns it off, =2 adds the diagnostics): an entry whose IOSurface nothing in the process holds but the
// entry itself, for a second, is let go (SurfaceSweep.h), looked at from lookups and, while one waits, from a timer, so
// an idle process gives back the frames of a film that has gone. Off: entries go only when newer imports push them out.
static int surfaceSweepMode() {
 static int on=-1;
 if(on<0)on=surface_sweep_mode(getenv("SWEET_MTL2_SURFACE_SWEEP"));
 return on;
}
static bool surfaceSweepOn() {return surfaceSweepMode()>0;}
// SWEET_MTL2_SURFACE_SWEEP=2: also a line every 30 s (from lookups and the sweep timer) of what this frontend holds
static uint64_t gSurfaceSweepLast=0,gSurfaceSweepDropped=0;
static uint64_t gSurfaceStatsLast=0;
static void holderSay();   // SurfaceHolders.h
static void surfaceStatsLocked(uint64_t now) {
 if(surfaceSweepMode()<2 || (gSurfaceStatsLast && now-gSurfaceStatsLast<30000000000ull))return;
 gSurfaceStatsLast=now;
 unsigned alone=0,two=0,more=0;
 for(const NativeSurfaceEntry &e:gNativeSurfaceCache) {
  const long rc=e.buffer.surfaceOwner?(long)CFGetRetainCount(e.buffer.surfaceOwner):0;
  if(rc<=1)alone++;else if(rc==2)two++;else more++;
 }
 char line[480];
 snprintf(line,sizeof(line),"native-metal: surfaces held: %ld imports (%ld MiB), %ld textures over surfaces; cache %zu (%zu MiB; "
          "retain 1: %u, 2: %u, 3+: %u); %llu let go so far; %ld resource groups",gSurfaceImportsLive.load(),gSurfaceImportBytes.load()>>20,
          gSurfaceTexturesLive.load(),gNativeSurfaceCache.size(),gNativeSurfaceCacheBytes>>20,alone,two,more,
          (unsigned long long)gSurfaceSweepDropped,gResourceGroupsLive.load());
 sm2_logs(line);
 snprintf(line,sizeof(line),"native-metal: also held: %ld command buffers (%lu in flight); %ld residency sets, %ld allocations "
          "(%ld textures over surfaces); calls add %lu remove %lu removeAll %lu commit %lu current %lu (last %llu) expired %lu (last %llu); "
          "allocated size asked %lu, working set asked %lu",gCommandBuffersLive.load(),(unsigned long)inFlightCount(),
          gResidencySetsLive.load(),gResidencyAllocations.load(),gResidencySurfaceTextures.load(),gResidencyCalls[0].load(),
          gResidencyCalls[1].load(),gResidencyCalls[2].load(),gResidencyCalls[3].load(),gResidencyCalls[4].load(),gResidencyCurrent.load(),
          gResidencyCalls[5].load(),gResidencyExpired.load(),gAllocatedAsked.load(),gWorkingSetAsked.load());
 sm2_logs(line);
 holderSay();
}
static bool gSurfaceSweepTimer=false;
static void surfaceSweepLater();
// gSurfaceImportLock held. Entries let go move to `out`, released by the caller after the lock (their NBBuffers' dealloc
// releases the import and the IOSurface).
static void surfaceSweepLocked(std::vector<NativeSurfaceEntry> &out) {
 const uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
 bool waiting=false;
 for(size_t i=0;i<gNativeSurfaceCache.size();) {
  NativeSurfaceEntry &e=gNativeSurfaceCache[i];
  IOSurfaceRef surface=e.buffer.surfaceOwner;
  const int step=surface_sweep_step(surface?(long)CFGetRetainCount(surface):0,&e.alone,now,SURFACE_SWEEP_AFTER_NS);
  if(step==SURFACE_SWEEP_DROP) {
   gNativeSurfaceCacheBytes-=e.bytes;
   if(++gSurfaceSweepDropped<=4 || (gSurfaceSweepDropped%256)==0) {
    char line[200];
    snprintf(line,sizeof(line),"native-metal: surface import of IOSurface %llu (%zu bytes) let go: nothing else held it for 1 s "
             "(%llu so far; %zu cached, %zu MiB; SWEET_MTL2_SURFACE_SWEEP=1)",(unsigned long long)e.identity,e.bytes,
             (unsigned long long)gSurfaceSweepDropped,gNativeSurfaceCache.size()-1,(gNativeSurfaceCacheBytes>>20));
    sm2_logs(line);
   }
   out.push_back(e);
   gNativeSurfaceCache.erase(gNativeSurfaceCache.begin()+(ptrdiff_t)i);
   continue;
  }
  waiting|=step==SURFACE_SWEEP_WAIT;
  i++;
 }
 gSurfaceSweepLast=now;
 surfaceStatsLocked(now);
 if((waiting || surfaceSweepMode()==2) && !gSurfaceSweepTimer){gSurfaceSweepTimer=true;surfaceSweepLater();}
}
static void surfaceSweepLater() {
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(SURFACE_SWEEP_AFTER_NS+SURFACE_SWEEP_EVERY_NS)),
                dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  std::vector<NativeSurfaceEntry> out;
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  gSurfaceSweepTimer=false;
  surfaceSweepLocked(out);
 });
}
