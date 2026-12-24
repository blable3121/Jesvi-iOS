// SPDX-License-Identifier: MIT
// Where a picture goes empty (MM_TEXTURE_PROBE=1, meant for one process: boot-arg exec_env=NAME:MM_TEXTURE_PROBE=1). When a
// command buffer that dispatched is done, the textures its encoders used are read back, in the order they were bound, and said:
//   PROBE <cb> <encoder's kind and binding> <kernel> <w>x<h> f<MTLPixelFormat> px<not zero>/<of> a<with alpha> max<the largest alpha, 0..255>
// What a texture holds is what the command buffer left in it. Part of NativeBridgeMetalFrontend.mm.
static bool texProbeOn() {
 static int on=-1;
 if(on<0){const char *e=getenv("MM_TEXTURE_PROBE");on=e && (e[0]=='1' || e[0]=='2')?e[0]-'0':0;}
 return on!=0;
}
static bool texProbeReads() {const char *e=getenv("MM_TEXTURE_PROBE");return e && e[0]=='1';}   // (2: the calls alone)
// CALL <us> <thread> ...: what the program asks of the device and its command buffers, as it asks
__attribute__((format(printf,1,2))) static void texProbeCall(const char *format,...) {
 char what[200],said[256];va_list list;va_start(list,format);vsnprintf(what,sizeof what,format,list);va_end(list);
 uint64_t thread=0;pthread_threadid_np(nullptr,&thread);
 snprintf(said,sizeof said,"CALL %llu %llu %s",(unsigned long long)nowUs(),(unsigned long long)thread,what);sm2_logs(said);
}
static unsigned texProbePixel(MTLPixelFormat f) {
 switch((unsigned)f){
 case 10:case 1:return 1;case 25:case 30:return 2;case 55:case 65:case 70:case 71:case 80:case 81:case 90:case 94:return 4;case 115:case 550:case 552:return 8;
 default:return 0;}
}
static void texProbeSay(id<MTLTexture> t,NSString *what,unsigned cb) {
 if((id)t==(id)NSNull.null){char name[256];snprintf(name,sizeof name,"PROBE %u %s",cb,what.UTF8String);sm2_logs(name);return;}
 const unsigned px=texProbePixel(t.pixelFormat),w=(unsigned)t.width,h=(unsigned)t.height;char said[256];
 if(!px || t.storageMode==MTLStorageModeMemoryless || (uint64_t)w*h>1u<<20){
  if([what hasPrefix:@"C"]){snprintf(said,sizeof said,"PROBE %u %s %ux%u f%u not read",cb,what.UTF8String,w,h,(unsigned)t.pixelFormat);sm2_logs(said);}
  return;}
 uint8_t *b=(uint8_t *)calloc((size_t)w*h,px);if(!b)return;
 [t getBytes:b bytesPerRow:w*px fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
 unsigned some=0,alpha=0;float most=0;
 for(size_t i=0;i<(size_t)w*h;i++){
  const uint8_t *p=b+i*px;bool any=false;for(unsigned k=0;k<px;k++)any|=p[k]!=0;some+=any;
  float a=0;
  if(px==1)a=p[0];else if(px==4 && t.pixelFormat>=70 && t.pixelFormat<=81)a=p[3];else if(px==8){__fp16 v;memcpy(&v,p+6,2);a=(float)v*255.f;}
  if(a>0)alpha++;
  if(a>most)most=a;
 }
 snprintf(said,sizeof said,"PROBE %u %s %ux%u f%u px%u/%u a%u max%.1f",cb,what.UTF8String,w,h,(unsigned)t.pixelFormat,some,w*h,alpha,most);sm2_logs(said);
 free(b);
}
static char texProbeKey;
static void texProbeNote(NBCommandBuffer *c,id<MTLTexture> t,NSString *what) {
 static const bool reads=texProbeReads();if(!reads)return;
 static std::atomic<unsigned> count{0};
 NSMutableArray *list=objc_getAssociatedObject(c,&texProbeKey);
 if(!list){
  list=[NSMutableArray new];objc_setAssociatedObject(c,&texProbeKey,list,OBJC_ASSOCIATION_RETAIN);
  const unsigned number=++count;
  [(id<MTLCommandBuffer>)c addCompletedHandler:^(id<MTLCommandBuffer> done){
   texProbeCall("%u done, status %lu%s%s",number,(unsigned long)done.status,done.error?": ":"",done.error?done.error.description.UTF8String:"");
   bool computes=false;for(NSArray *one in list)computes|=[one[1] hasPrefix:@"C"];
   for(NSArray *one in list)if(computes || list.count<12)texProbeSay(one[0],one[1],number);
  }];
 }
 if(list.count<64)[list addObject:@[t?:(id)NSNull.null,what]];
}
