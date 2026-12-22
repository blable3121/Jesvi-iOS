// SPDX-License-Identifier: MIT
// tools/ios27/metal2/tests/callback_pool_test.mm: CallbackPool.h on macOS (callback-pool-test.sh). A thread of its own
// (pthread, as the runtime's are: no autorelease pool) runs callbacks that autorelease an object, then waits, alive:
// pooled, each object is freed when its callback returns; not pooled, they stay until the thread ends (the leak).
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdio.h>
#include "CallbackPool.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failed++; } } while (0)

struct Run {bool pooled;int count;__unsafe_unretained NSPointerArray *weak;dispatch_semaphore_t done,go;};
static void *thread(void *arg) {
 Run *r=(Run *)arg;
 for(int i=0;i<r->count;i++)
  callbackPoolRun(r->pooled,^{
   // what the frontend's completion does: an array naming a texture, autoreleased (as -[NSSet allObjects] gives it)
   NSObject *texture=[NSObject new];
   CFAutorelease(CFBridgingRetain(@[texture]));
   [r->weak addPointer:(__bridge void *)texture];
  });
 dispatch_semaphore_signal(r->done);
 dispatch_semaphore_wait(r->go,DISPATCH_TIME_FOREVER);   // alive, like the runtime's threads
 return nullptr;
}
static size_t alive(NSPointerArray *weak) {
 size_t n=0;
 for(NSUInteger i=0;i<weak.count;i++)if([weak pointerAtIndex:i])n++;
 return n;
}
static size_t runCallbacks(bool pooled,int count) {
 NSPointerArray *weak=[NSPointerArray weakObjectsPointerArray];
 Run r={pooled,count,weak,dispatch_semaphore_create(0),dispatch_semaphore_create(0)};
 pthread_t t;pthread_create(&t,nullptr,thread,&r);
 dispatch_semaphore_wait(r.done,DISPATCH_TIME_FOREVER);
 const size_t n=alive(weak);
 dispatch_semaphore_signal(r.go);pthread_join(t,nullptr);
 return n;
}
int main() {
 @autoreleasepool {
  // the switch: on unless "0"
  CHECK(callbackPoolFrom(nullptr));
  CHECK(callbackPoolFrom(""));
  CHECK(!callbackPoolFrom("0"));
  CHECK(callbackPoolFrom("00"));
  CHECK(callbackPoolFrom("2"));
  CHECK(callbackPoolFrom("10"));
  CHECK(callbackPoolFrom("1"));
  // pooled: nothing a callback autoreleased outlives it, on a thread that never empties a pool of its own
  CHECK(runCallbacks(true,64)==0);
  // not pooled (the behaviour before, and off): all of it is still alive while the thread lives
  CHECK(runCallbacks(false,64)==64);
  // the body runs exactly once either way
  __block int ran=0;
  callbackPoolRun(true,^{ran++;});callbackPoolRun(false,^{ran++;});
  CHECK(ran==2);
 }
 if(failed){printf("callback-pool: %d failure(s)\n",failed);return 1;}
 printf("callback-pool: ok\n");
 return 0;
}
