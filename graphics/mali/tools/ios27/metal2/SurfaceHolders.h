// SPDX-License-Identifier: MIT
// SWEET_MTL2_SURFACE_SWEEP=2 only (a diagnostic, part of NativeBridgeMetalFrontend.mm, included after NBTexture's
// implementation's forward pieces): who keeps the textures made over IOSurfaces. With the 30 s line of surfaceStatsLocked:
// how many textures over surfaces live and how many are over a surface nothing but this frontend holds (its import and
// the texture: IOSurface retain count 2 or less). Every 5 minutes, for two such textures, this process's writable memory is
// read (vm_read_overwrite: never a fault) for words that point at them, and each place found is named: inside an
// image (its globals: image + offset), or inside a malloc block (its start and size, and the image + offset its first word
// points into: an Objective-C class or a C++ vtable); then once more for the places that point at that block. Nothing is
// hooked and no callback is given to the system (an arm64 bundle's function pointers do not pass arm64e's checks).
#include <malloc/malloc.h>
static const uintptr_t kHolderXor=0x5a5aa5a55a5aa5a5ull;   // keys stored mixed, so the table itself is no hit
struct SurfaceHolder {IOSurfaceRef surface;};          // unretained: the texture holds it while this record exists
static std::mutex gHolderLock;
static std::unordered_map<uintptr_t,SurfaceHolder> gHolders;
static void holderNote(id texture,IOSurfaceRef surface) {
 std::lock_guard<std::mutex> lock(gHolderLock);
 gHolders[(uintptr_t)(__bridge const void *)texture^kHolderXor]=SurfaceHolder{surface};
}
static void holderForget(const void *texture) {
 std::lock_guard<std::mutex> lock(gHolderLock);
 gHolders.erase((uintptr_t)texture^kHolderXor);
}
// The classes of this process (objc_copyClassList; looked up, never messaged): a block whose first word, masked as an
// Objective-C isa, is one of them is named by its class
static std::vector<uintptr_t> gHolderClasses;
static void holderClassesLoad() {
 unsigned n=0;Class *all=objc_copyClassList(&n);
 gHolderClasses.clear();for(unsigned i=0;i<n;i++)gHolderClasses.push_back((uintptr_t)(__bridge void *)all[i]);
 free(all);std::sort(gHolderClasses.begin(),gHolderClasses.end());
}
static const char *holderClass(uintptr_t isa) {
 if(!std::binary_search(gHolderClasses.begin(),gHolderClasses.end(),isa))return nullptr;
 return class_getName((__bridge Class)(void *)isa);
}
static void holderName(uintptr_t a,char *out,size_t size) {
 if(const char *c=holderClass(a)){snprintf(out,size,"class %s",c);return;}
 Dl_info di;
 if(a && dladdr((void *)a,&di) && di.dli_fname) {
  const char *b=strrchr(di.dli_fname,'/');b=b?b+1:di.dli_fname;
  if(di.dli_sname && di.dli_saddr)snprintf(out,size,"%s+0x%lx (%s+0x%lx)",b,(unsigned long)(a-(uintptr_t)di.dli_fbase),di.dli_sname,
                                        (unsigned long)(a-(uintptr_t)di.dli_saddr));
  else snprintf(out,size,"%s+0x%lx",b,(unsigned long)(a-(uintptr_t)di.dli_fbase));
 } else snprintf(out,size,"0x%lx",(unsigned long)a);
}
// up to `max` addresses of words equal to `mixed ^ kHolderXor` in this task's private writable memory, outside `buf` (the
// scanner's own buffer) and the calling thread's stack
static size_t holderScan(uintptr_t mixed,uintptr_t *found,size_t max,const std::vector<uint64_t> &buf) {
 size_t n=0;vm_address_t at=0;
 pthread_t self=pthread_self();
 const uintptr_t stackHi=(uintptr_t)pthread_get_stackaddr_np(self),stackLo=stackHi-pthread_get_stacksize_np(self);
 const uintptr_t bufLo=(uintptr_t)buf.data(),bufHi=bufLo+buf.size()*8;
 for(;;) {
  vm_size_t size=0;natural_t depth=1;vm_region_submap_info_data_64_t info;mach_msg_type_number_t count=VM_REGION_SUBMAP_INFO_COUNT_64;
  if(vm_region_recurse_64(mach_task_self(),&at,&size,&depth,(vm_region_recurse_info_t)&info,&count)!=KERN_SUCCESS)break;
  if(info.is_submap){depth++;continue;}
  // (shared memory skipped: the surfaces themselves and other pixels, never where an object keeps a pointer)
  if((info.protection&(VM_PROT_READ|VM_PROT_WRITE))==(VM_PROT_READ|VM_PROT_WRITE) && size<=(1ull<<30) &&
     info.share_mode!=SM_SHARED && info.share_mode!=SM_TRUESHARED && info.share_mode!=SM_EMPTY) {
   for(vm_address_t p=at;p<at+size && n<max;) {
    const vm_size_t chunk=std::min<vm_size_t>(at+size-p,buf.size()*8);vm_size_t got=0;
    if(vm_read_overwrite(mach_task_self(),p,chunk,(vm_address_t)buf.data(),&got)==KERN_SUCCESS) {
     const uintptr_t needle=mixed^kHolderXor;
     for(size_t i=0;i<got/8 && n<max;i++) {
      if(buf[i]!=needle)continue;
      const uintptr_t where=(uintptr_t)p+i*8;
      if((where>=stackLo && where<stackHi) || (where>=bufLo && where<bufHi))continue;
      found[n++]=where;
     }
    }
    p+=chunk;
   }
  }
  at+=size;
  if(n>=max)break;
 }
 return n;
}
// the place `where` named: an image's globals, or a malloc block (start, size, what its first word points into); the
// block's start is returned (0: not in a block)
static uintptr_t holderPlace(uintptr_t where,char *out,size_t size) {
 Dl_info di;
 if(dladdr((void *)where,&di) && di.dli_fname){holderName(where,out,size);return 0;}
 for(uintptr_t back=0;back<=65536;back+=16) {
  const uintptr_t start=(where&~(uintptr_t)15)-back;
  const size_t bs=malloc_size((const void *)start);
  if(!bs)continue;
  if(start+bs<=where)break;
  uint64_t first=0;vm_size_t got=0;
  vm_read_overwrite(mach_task_self(),start,8,(vm_address_t)&first,&got);
  char name[200];holderName((uintptr_t)(first&0x007ffffffffffff8ull),name,sizeof name);
  snprintf(out,size,"block 0x%lx+%lu of %zu bytes, first word -> %s",(unsigned long)start,(unsigned long)(where-start),bs,name);
  return start;
 }
 vm_address_t at=where;vm_size_t rs=0;natural_t depth=8;vm_region_submap_info_data_64_t info;
 mach_msg_type_number_t count=VM_REGION_SUBMAP_INFO_COUNT_64;unsigned tag=0;
 if(vm_region_recurse_64(mach_task_self(),&at,&rs,&depth,(vm_region_recurse_info_t)&info,&count)==KERN_SUCCESS && at<=where)tag=info.user_tag;
 snprintf(out,size,"0x%lx (not in an image or a malloc block; memory tag %u%s)",(unsigned long)where,tag,tag==VM_MEMORY_STACK?": a thread's stack":"");
 return 0;
}
static uint64_t gHolderScanLast=0;
static void holderSay() {
 std::vector<uintptr_t> dead;size_t total=0,deadCount=0;
 {
  std::lock_guard<std::mutex> lock(gHolderLock);
  total=gHolders.size();
  for(auto &e:gHolders)if(CFGetRetainCount(e.second.surface)<=2){deadCount++;if(dead.size()<2)dead.push_back(e.first);}
 }
 char line[240];
 snprintf(line,sizeof line,"native-metal: holders: %zu textures over surfaces, %zu of them over a surface only this frontend holds",
          total,deadCount);
 sm2_logs(line);
 const uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
 if(deadCount<3 || (gHolderScanLast && now-gHolderScanLast<300000000000ull))return;
 gHolderScanLast=now;
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  std::vector<uint64_t> buf(1<<17);
  holderClassesLoad();
  for(uintptr_t mixed:dead) {
   uintptr_t hits[12];const size_t n=holderScan(mixed,hits,12,buf);
   char head[160];snprintf(head,sizeof head,"native-metal: holders: texture 0x%lx: %zu place(s) point at it",(unsigned long)(mixed^kHolderXor),n);
   sm2_logs(head);
   for(size_t i=0;i<n;i++) {
    char place[400];const uintptr_t block=holderPlace(hits[i],place,sizeof place);
    char l[520];snprintf(l,sizeof l,"native-metal: holders:  %zu: %s",i,place);sm2_logs(l);
    if(!block)continue;
    uintptr_t up[4];const size_t m=holderScan(block^kHolderXor,up,4,buf);
    for(size_t j=0;j<m;j++) {
     char place2[400];const uintptr_t block2=holderPlace(up[j],place2,sizeof place2);
     snprintf(l,sizeof l,"native-metal: holders:   %zu.%zu (points at that block): %s",i,j,place2);sm2_logs(l);
     // and once more, for the first three places: who holds the holder
     if(!block2 || i>=3)continue;
     uintptr_t up2[3];const size_t k=holderScan(block2^kHolderXor,up2,3,buf);
     for(size_t q=0;q<k;q++) {
      char place3[400];holderPlace(up2[q],place3,sizeof place3);
      snprintf(l,sizeof l,"native-metal: holders:    %zu.%zu.%zu (points at that one): %s",i,j,q,place3);sm2_logs(l);
     }
    }
   }
  }
 });
}
