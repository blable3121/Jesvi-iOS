// SPDX-License-Identifier: MIT
// tools/ios27/metal2/CallbackPool.h: an autorelease pool around the native frontend's callbacks from the runtime's own
// threads (NativeBridgeMetalFrontend.mm: a command buffer's completion and scheduling, a shared event's notification).
// On by default (phone 2, 13 Dec 2026: Safari video with it on the pin, backboardd flat); SWEET_MTL2_CALLBACK_POOL=0 in
// mtl2-env turns it off. Host test tests/callback-pool-test.sh.
//
// The runtime (mali-metal) calls these from threads it made itself, which live as long as the process and have no
// autorelease pool of their own. An object autoreleased there goes to the thread's implicit pool, which is emptied only
// when the thread ends: never. A completion autoreleases on every command buffer (the frontend's own lists of what it
// held, and whatever the client's completed handlers autorelease when they run there), so everything those lists name
// stays alive. In backboardd that was every video frame it composited: the texture over each frame's IOSurface was named
// by a few such arrays, so the texture, its import and the IOSurface (pages wired, mapped for the GPU) were never freed
// (phone 2, 13 Dec 2026: ~14 frames, ~18 MiB a 30 s of Safari video, without bound; under mfc=5 the video codec
// block's 16-piece frame pool ran dry in 40 s).
//
// On: each such callback runs inside its own pool, emptied when it returns, as a dispatch queue does for its blocks.
#ifndef SWEET_CALLBACK_POOL_H
#define SWEET_CALLBACK_POOL_H

#import <Foundation/Foundation.h>
#include <stdlib.h>
#include <string.h>

// on unless the value is exactly "0" (unset, empty or anything else: on)
static inline bool callbackPoolFrom(const char *value) {return !(value && !strcmp(value,"0"));}
static bool callbackPoolOn() {
 static int on=-1;
 if(on<0)on=callbackPoolFrom(getenv("SWEET_MTL2_CALLBACK_POOL"))?1:0;
 return on==1;
}
// `body`, inside an autorelease pool of its own when `pooled`
static inline void callbackPoolRun(bool pooled,void (^body)(void)) {
 if(pooled) {
  @autoreleasepool {body();}
 } else {
  body();
 }
}
#endif
