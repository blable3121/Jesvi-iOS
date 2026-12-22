// SPDX-License-Identifier: MIT
// Converted surface textures that hold their image only while in use, part of NativeBridgeMetalFrontend.mm (included there
// before NBTexture's implementation; a file of its own for the size rule).
//
// A converted two-plane YCbCr texture over an IOSurface (formats 500 to 510, their sRGB twins 520 to 530, the code formats
// 540 to 545; read only: CoreAnimation's camera preview, a video's frames) holds, in the runtime, an image of the converted
// texels (an 828 x 1702 preview surface: RGBA16Float, 11 MiB, with a 2 MiB staging buffer) that the runtime converts again
// at every encoder that uses it (metal2vulkan ycbcr.rs, "When it converts"). The image is therefore only a cache of the
// surface's planes. backboardd makes such a texture over each of the camera's preview surfaces and keeps them, and with the
// camera open those images filled its GPU buffer cap within 10 s (`STARLTE GPU: buffer of 24576 KiB REFUSED for backboardd`,
// then VK_ERROR_OUT_OF_DEVICE_MEMORY and backboardd's SIGSEGV; docs/ios27/DISPLAY-LAYERS.md).
//
// Here such a texture holds its runtime texture only while a command buffer that binds it is in flight (counted per command
// buffer, given back at its completion), plus the last LazySurfaceIdleKeep idle ones, which a binding in the next frame finds
// still made. The runtime texture is otherwise made again, over the same surface and planes, at the next binding: what it
// reads is the surface's bytes at that encoder, as before. A texture used any other way (a view, a blit, its bytes, its GPU
// resource ID or handle, useResource, an argument buffer) keeps its runtime texture from then on, as before.
// mtl2-env SWEET_MTL2_YCC_KEEP=1: every such texture keeps its runtime texture (the behaviour before).
@interface NBTexture () {
@public
 NmbTexture *_handle;               // (the handle property's)
 NBBuffer *_lazyBuffer;             // the surface's import, made again over (the buffer property is nil for a texture over a surface)
 BOOL _lazySurface;                 // made again at a binding; NO once pinned
 unsigned _lazyUses;                // command buffers in flight that bind it
 NmbTextureDescriptor _lazyRequest;
 NmbSurfacePlane _lazyPlane;
 char _lazyMatrix[64];
}
@end
@interface NBTexture (LazySurface)
- (NmbTexture *)handleForUseIn:(NSMutableSet *)lazyTextures;
- (NmbTexture *)lazyPin;
- (void)lazyForget;
- (void)lazyAdopt:(const NmbTextureDescriptor &)request plane:(const NmbSurfacePlane &)plane buffer:(NBBuffer *)buffer;
+ (void)lazySurfacesDone:(NSArray *)textures;
@end
static std::mutex gLazyLock;
static std::vector<__unsafe_unretained NBTexture *> gLazyIdle;   // idle lazy textures holding a runtime texture, oldest first
static unsigned gLazyHeld,gLazyHeldHigh;                          // lazy textures holding a runtime texture now, the most so far
static uint64_t gLazyMade,gLazyDropped;
static const size_t LazySurfaceIdleKeep=2;
static bool lazyYCbCrFormat(uint64_t f) {return (f>=500 && f<=510) || (f>=520 && f<=530) || (f>=540 && f<=545);}
static bool lazySurfaceOff() {
 static int off=-1;
 if(off<0){const char *e=getenv("SWEET_MTL2_YCC_KEEP");off=(e && !strcmp(e,"1"))?1:0;}
 return off==1;
}
@implementation NBTexture (LazySurface)
// gLazyLock held: out of the idle list.
- (void)lazyUnidle {
 for(size_t i=0;i<gLazyIdle.size();i++)if(gLazyIdle[i]==self){gLazyIdle.erase(gLazyIdle.begin()+(ptrdiff_t)i);break;}
}
// The runtime texture over the same surface and planes again (made without gLazyLock: making it may wait on the device).
- (NmbTexture *)lazyMake {
 NmbSurfacePlane sp=_lazyPlane;sp.matrix=_lazyMatrix[0]?_lazyMatrix:nullptr;
 NmbTextureDescriptor req=_lazyRequest;
 NmbTexture *h=nmb_texture_new_iosurface(_lazyBuffer.handle,&req,&sp);
 if(!h)NBLOG(@"native-metal: converted surface texture (fmt %u) not made again: %@",(unsigned)req.format,lastError());
 return h;
}
// gLazyLock held: `h` becomes the runtime texture unless one is there already; the one not kept is returned (to release).
- (NmbTexture *)lazyInstall:(NmbTexture *)h {
 if(!h || _handle)return h;
 _handle=h;gLazyMade++;
 if(_lazySurface && ++gLazyHeld>gLazyHeldHigh) {
  gLazyHeldHigh=gLazyHeld;
  if(gLazyHeldHigh<=24)NBLOG(@"native-metal: converted surface textures holding an image: %u (most so far; %llu made again, %llu dropped)",
                             gLazyHeld,(unsigned long long)gLazyMade,(unsigned long long)gLazyDropped);
 }
 return nullptr;
}
// Any use but a binding (the handle property): the runtime texture stays from now on.
- (NmbTexture *)lazyPin {
 {
  std::lock_guard<std::mutex> lock(gLazyLock);
  if(!_lazySurface)return _handle;
  _lazySurface=NO;[self lazyUnidle];
  if(_handle){gLazyHeld--;return _handle;}   // pinned: no longer counted as lazy
 }
 NmbTexture *h=[self lazyMake];
 {std::lock_guard<std::mutex> lock(gLazyLock);h=[self lazyInstall:h];}
 if(h)nmb_texture_release(h);
 return _handle;
}
// A binding in a command buffer (its lazyTextures): counted once per command buffer until it completes (lazySurfacesDone).
- (NmbTexture *)handleForUseIn:(NSMutableSet *)lazyTextures {
 if(!_lazySurface)return _handle;
 {
  std::lock_guard<std::mutex> lock(gLazyLock);
  if(!_lazySurface)return _handle;
  if(![lazyTextures containsObject:self]){[lazyTextures addObject:self];_lazyUses++;[self lazyUnidle];}
  if(_handle)return _handle;
 }
 NmbTexture *h=[self lazyMake];
 {std::lock_guard<std::mutex> lock(gLazyLock);h=[self lazyInstall:h];}
 if(h)nmb_texture_release(h);
 return _handle;
}
// The command buffers that bound `textures` are done with them (completed, or gone uncommitted): the idle ones beyond the
// last LazySurfaceIdleKeep give their runtime texture back.
+ (void)lazySurfacesDone:(NSArray *)textures {
 std::vector<NmbTexture *> doomed;
 {
  std::lock_guard<std::mutex> lock(gLazyLock);
  for(NBTexture *t in textures) {
   if(t->_lazyUses)t->_lazyUses--;
   if(!t->_lazyUses && t->_lazySurface && t->_handle){[t lazyUnidle];gLazyIdle.push_back(t);}
  }
  while(gLazyIdle.size()>LazySurfaceIdleKeep) {
   NBTexture *t=gLazyIdle.front();gLazyIdle.erase(gLazyIdle.begin());
   doomed.push_back(t->_handle);t->_handle=nullptr;gLazyHeld--;gLazyDropped++;
  }
 }
 for(NmbTexture *h:doomed)nmb_texture_release(h);
}
// At creation over a surface: a converted texture, read only, becomes lazy (its first runtime texture idle until bound).
- (void)lazyAdopt:(const NmbTextureDescriptor &)request plane:(const NmbSurfacePlane &)plane buffer:(NBBuffer *)buffer {
 if(lazySurfaceOff() || !_handle || !buffer.handle || !lazyYCbCrFormat(request.format) || plane.has_ycbcr==false ||
    (request.usage&~(uint64_t)(MTLTextureUsageShaderRead|MTLTextureUsagePixelFormatView)))return;
 std::lock_guard<std::mutex> lock(gLazyLock);
 _lazyBuffer=buffer;_lazyRequest=request;_lazyPlane=plane;_lazyPlane.matrix=nullptr;
 _lazyMatrix[0]=0;if(plane.matrix)strlcpy(_lazyMatrix,plane.matrix,sizeof _lazyMatrix);
 _lazySurface=YES;_lazyUses=0;gLazyHeld++;gLazyIdle.push_back(self);
}
// At dealloc: out of the lists (its runtime texture, if any, is released by dealloc as before).
- (void)lazyForget {
 if(!_lazySurface)return;
 std::lock_guard<std::mutex> lock(gLazyLock);
 [self lazyUnidle];if(_handle)gLazyHeld--;_lazySurface=NO;
}
@end
