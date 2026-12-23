/* SPDX-License-Identifier: MIT */
/*
 * P1 (10 Dec): the first native backboardd deadlocked at its first frame. Core Animation's completed handler drops the
 * frontend's last reference to its command buffer; the release waited for that command buffer to finish completing,
 * that is for the handler it was called from, on the queue's completion thread; the queue stopped and the render
 * thread waited for "scheduled" for good. These are the cases of a handler that releases, commits, waits or tears down
 * on a queue thread, and the watchdog that ends a wait which no longer sees its queue move.
 *
 * Each case runs in a child of this program (mali_metal_test --queue-case NAME MUTATION WATCHDOG_S ALARM_S [stay]) with
 * an alarm, so that a deadlock is a child killed by SIGALRM, not a suite that hangs. Each has a mutation twin: the same
 * case with the fix reverted (mm_queue_mutation, MM_QM_*) must end by that alarm.
 */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"

/* ---- the child: one case ---------------------------------------------------------------------------------------- */

struct qctx {
   NmbDevice *dev;
   NmbQueue *q;
   NmbTexture *target;
   NmbBuffer *buf;
   struct NmbRenderPassDescriptor rp;
};

static pthread_mutex_t qt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qt_cond = PTHREAD_COND_INITIALIZER;
static unsigned qt_completed; /* completed handlers run */
static int qt_bad;            /* a check in a handler failed */

static void
qt_fail(const char *what)
{
   fprintf(stderr, "queue case: %s\n", what);
   __atomic_store_n(&qt_bad, 1, __ATOMIC_SEQ_CST);
}

static void
qt_count(void)
{
   pthread_mutex_lock(&qt_lock);
   qt_completed++;
   pthread_cond_broadcast(&qt_cond);
   pthread_mutex_unlock(&qt_lock);
}

/* until n completed handlers ran (the child's alarm bounds it) */
static void
qt_wait_completed(unsigned n)
{
   pthread_mutex_lock(&qt_lock);
   while (qt_completed < n)
      pthread_cond_wait(&qt_cond, &qt_lock);
   pthread_mutex_unlock(&qt_lock);
}

static void
qt_sleep_ms(unsigned ms)
{
   struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000l};
   nanosleep(&ts, NULL);
}

static bool
qt_open(struct qctx *c)
{
   memset(c, 0, sizeof(*c));
   c->dev = mmd_device_open("fake", NULL);
   c->q = c->dev ? mmd_queue_new(c->dev) : NULL;
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   c->target = c->dev ? mmd_texture_new(c->dev, &td) : NULL;
   c->buf = c->dev ? mmd_buffer_new(c->dev, 4096, 0, NULL) : NULL;
   c->rp = (struct NmbRenderPassDescriptor){.width = 32, .height = 32};
   c->rp.colors[0] = (struct NmbPassAttachment){.texture = c->target, .load = 2, .store = 1};
   if (!c->q || !c->target || !c->buf) {
      fprintf(stderr, "queue case: objects: %s\n", mmd_last_error());
      return false;
   }
   return true;
}

/* The device's own objects; the queue and the device as the case left them (released, or not) */
static void
qt_close_objects(struct qctx *c)
{
   mmd_buffer_release(c->buf);
   mmd_texture_release(c->target);
}

/* until every queue is freed (a queue released in a handler is freed by its threads as they leave) */
static bool
qt_queues_gone(void)
{
   for (int i = 0; i < 2000 && mm_queues_alive(); i++)
      qt_sleep_ms(1);
   return mm_queues_alive() == 0;
}

/* A command buffer of `passes` render passes; synced: with a blit too, so it runs on the submit thread step by step
 * (mo_run_synced_cb) */
static NmbCommandBuffer *
qt_cb(struct qctx *c, NmbQueue *q, unsigned passes, bool synced)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   if (!cb)
      return NULL;
   for (unsigned p = 0; p < passes; p++) {
      NmbEncoder *e = mmd_render_encoder_new(cb, &c->rp);
      if (!e || !mmd_encoder_end(e))
         qt_fail("a render pass");
   }
   if (synced) {
      NmbEncoder *e = mmd_blit_encoder_new(cb);
      if (!e || !mmd_blit_fill_buffer(e, c->buf, 0, 256, 7) || !mmd_encoder_end(e))
         qt_fail("a blit");
   }
   return cb;
}

/* The frontend's NBCommandBuffer, as far as references go: the render thread holds one until it has waited for
 * "scheduled" (commitAndWaitUntilSubmitted), the completed handler holds the other; the last one out releases. */
struct tcb {
   NmbCommandBuffer *cb;
   int refs;
};

static void
tcb_put(struct tcb *t)
{
   if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_SEQ_CST) == 0) {
      mmd_command_buffer_release(t->cb);
      free(t);
   }
}

/* the phone's case exactly: the render thread has let go, so the completed handler's release is the last */
static void
qt_completed_last(void *context)
{
   struct tcb *t = context;
   for (int i = 0; i < 5000 && __atomic_load_n(&t->refs, __ATOMIC_SEQ_CST) != 1; i++)
      qt_sleep_ms(1);
   if (__atomic_load_n(&t->refs, __ATOMIC_SEQ_CST) != 1)
      qt_fail("the completed handler does not hold the last reference");
   tcb_put(t);
   qt_count();
}

static void
qt_nothing(void *context)
{
   (void)context;
}

/* One frame of backboardd's: commit, wait until scheduled, let go. */
static bool
qt_frame(struct qctx *c, NmbQueue *q, unsigned passes, bool synced)
{
   struct tcb *t = calloc(1, sizeof(*t));
   t->cb = qt_cb(c, q, passes, synced);
   t->refs = 2;
   if (!t->cb || !mmd_command_buffer_on_scheduled(t->cb, qt_nothing, NULL) ||
       !mmd_command_buffer_on_completed(t->cb, qt_completed_last, t) || !mmd_command_buffer_commit(t->cb)) {
      fprintf(stderr, "queue case: a frame: %s\n", mmd_last_error());
      return false;
   }
   const bool ok = mmd_command_buffer_wait_scheduled(t->cb);
   tcb_put(t);
   return ok;
}

static int
case_completed_release(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   const unsigned frames = 24;
   for (unsigned f = 0; f < frames; f++)
      if (!qt_frame(&c, c.q, 1 + f % 3, f % 8 == 5))
         return 1;
   qt_wait_completed(frames);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* the last reference dropped in the scheduled handler (on the submit thread), the render thread gone already */
static void
qt_scheduled_last(void *context)
{
   struct tcb *t = context;
   for (int i = 0; i < 5000 && __atomic_load_n(&t->refs, __ATOMIC_SEQ_CST) != 1; i++)
      qt_sleep_ms(1);
   tcb_put(t);
}

static void
qt_counted(void *context)
{
   (void)context;
   qt_count();
}

static int
case_scheduled_release(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   const unsigned frames = 12;
   for (unsigned f = 0; f < frames; f++) {
      struct tcb *t = calloc(1, sizeof(*t));
      t->cb = qt_cb(&c, c.q, 1 + f % 2, f % 4 == 3);
      t->refs = 2;
      if (!mmd_command_buffer_on_scheduled(t->cb, qt_scheduled_last, t) ||
          !mmd_command_buffer_on_completed(t->cb, qt_counted, NULL) || !mmd_command_buffer_commit(t->cb))
         return 1;
      tcb_put(t);
   }
   qt_wait_completed(frames);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* A handler that commits: A's completed handler commits N (synced: it waits for the queue to retire everything before
 * it) and waits until N is scheduled, which the submit thread does while A's handler runs; B's scheduled handler
 * commits M and waits for it to be scheduled, which only its own thread could do: not waited for, false. */
static struct qctx *hc_ctx;
static int hc_n_scheduled = -1, hc_m_scheduled = -1;

static void
hc_a_completed(void *context)
{
   NmbCommandBuffer *self = context;
   NmbCommandBuffer *n = qt_cb(hc_ctx, hc_ctx->q, 1, true);
   if (!n || !mmd_command_buffer_on_completed(n, qt_counted, NULL) || !mmd_command_buffer_commit(n)) {
      qt_fail("N's commit");
      return;
   }
   hc_n_scheduled = mmd_command_buffer_wait_scheduled(n);
   mmd_command_buffer_release(n); /* still running: released, not waited for */
   mmd_command_buffer_release(self);
   qt_count();
}

static void
hc_b_scheduled(void *context)
{
   (void)context;
   NmbCommandBuffer *m = qt_cb(hc_ctx, hc_ctx->q, 1, false);
   if (!m || !mmd_command_buffer_on_completed(m, qt_counted, NULL) || !mmd_command_buffer_commit(m)) {
      qt_fail("M's commit");
      return;
   }
   hc_m_scheduled = mmd_command_buffer_wait_scheduled(m);
   mmd_command_buffer_release(m);
}

static void
hc_b_completed(void *context)
{
   mmd_command_buffer_release(context);
   qt_count();
}

static int
case_handler_commits(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   hc_ctx = &c;
   NmbCommandBuffer *a = qt_cb(&c, c.q, 2, false);
   if (!mmd_command_buffer_on_completed(a, hc_a_completed, a) || !mmd_command_buffer_commit(a))
      return 1;
   qt_wait_completed(2); /* A and N */
   NmbCommandBuffer *b = qt_cb(&c, c.q, 1, false);
   if (!mmd_command_buffer_on_scheduled(b, hc_b_scheduled, NULL) || !mmd_command_buffer_on_completed(b, hc_b_completed, b) ||
       !mmd_command_buffer_commit(b))
      return 1;
   qt_wait_completed(4); /* B and M */
   if (hc_n_scheduled != 1 || hc_m_scheduled != 0) {
      fprintf(stderr, "queue case: N scheduled %d (want 1), M scheduled %d (want 0: not waited for)\n", hc_n_scheduled,
              hc_m_scheduled);
      return 1;
   }
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* Handlers that wait for other command buffers of their queue: what the other thread brings about is waited for, what
 * only the waiting thread could is not (1 / false, at once). */
static NmbCommandBuffer *hw_cb[3];
static int hw_r[6] = {-1, -1, -1, -1, -1, -1};

static void
hw_a_completed(void *context)
{
   (void)context;
   hw_r[0] = mmd_command_buffer_wait(hw_cb[1], 0);       /* B: only this thread completes it: 1 */
   hw_r[1] = mmd_command_buffer_wait(hw_cb[0], 0);       /* A itself: its status is set, 0 */
   hw_r[2] = mmd_command_buffer_wait_scheduled(hw_cb[2]); /* C: the submit thread schedules it: true */
   qt_count();
}

static void
hw_b_scheduled(void *context)
{
   (void)context;
   hw_r[3] = mmd_command_buffer_wait(hw_cb[0], 0); /* A, earlier: the completion thread completes it: 0 */
   hw_r[4] = mmd_command_buffer_wait(hw_cb[1], 0); /* B itself: it is not on the completion thread yet: 1 */
}

static void
hw_c_scheduled(void *context)
{
   (void)context;
   hw_r[5] = mmd_command_buffer_wait_scheduled(hw_cb[2]); /* C itself, its handlers running: true */
}

static int
case_handler_waits(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   for (int i = 0; i < 3; i++)
      hw_cb[i] = qt_cb(&c, c.q, 2, false);
   if (!mmd_command_buffer_on_completed(hw_cb[0], hw_a_completed, NULL) ||
       !mmd_command_buffer_on_scheduled(hw_cb[1], hw_b_scheduled, NULL) ||
       !mmd_command_buffer_on_completed(hw_cb[1], qt_counted, NULL) ||
       !mmd_command_buffer_on_scheduled(hw_cb[2], hw_c_scheduled, NULL) ||
       !mmd_command_buffer_on_completed(hw_cb[2], qt_counted, NULL))
      return 1;
   for (int i = 0; i < 3; i++)
      if (!mmd_command_buffer_commit(hw_cb[i]))
         return 1;
   qt_wait_completed(3);
   for (int i = 0; i < 3; i++)
      mmd_command_buffer_release(hw_cb[i]);
   const int want[6] = {1, 0, 1, 0, 1, 1};
   for (int i = 0; i < 6; i++)
      if (hw_r[i] != want[i]) {
         fprintf(stderr, "queue case: handler wait %d -> %d, want %d\n", i, hw_r[i], want[i]);
         return 1;
      }
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* backboardd builds on two threads: many command buffers in flight on one queue from two producers, pure-GPU and
 * synced mixed, every one let go in its completed handler. */
static struct qctx *tp_ctx;
static pthread_mutex_t tp_encode = PTHREAD_MUTEX_INITIALIZER;

static void *
tp_producer(void *arg)
{
   const unsigned seed = (unsigned)(uintptr_t)arg;
   for (unsigned f = 0; f < 120; f++) {
      const unsigned r = (f * 2654435761u) ^ seed;
      struct tcb *t = calloc(1, sizeof(*t));
      pthread_mutex_lock(&tp_encode); /* encoding stays one thread at a time; commits, waits and releases do not */
      t->cb = qt_cb(tp_ctx, tp_ctx->q, 1 + r % 3, r % 11 == 0);
      pthread_mutex_unlock(&tp_encode);
      t->refs = 2;
      if (!t->cb || !mmd_command_buffer_on_scheduled(t->cb, qt_nothing, NULL) ||
          !mmd_command_buffer_on_completed(t->cb, qt_completed_last, t) ||
          !(r % 3 ? mmd_command_buffer_commit_here(t->cb) : mmd_command_buffer_commit(t->cb))) {
         qt_fail("a producer's commit");
         return NULL;
      }
      if (r % 5 != 0 && !mmd_command_buffer_wait_scheduled(t->cb))
         qt_fail("a producer's wait for scheduled");
      tcb_put(t);
   }
   return NULL;
}

static int
case_two_producers(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   tp_ctx = &c;
   pthread_t th[2];
   for (int i = 0; i < 2; i++)
      pthread_create(&th[i], NULL, tp_producer, (void *)(uintptr_t)(0x9e37u * (i + 1)));
   for (int i = 0; i < 2; i++)
      pthread_join(th[i], NULL);
   qt_wait_completed(240);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* commit_here: with nothing before it a command buffer's passes go to the GPU on the thread that commits; mixed with
 * plain commits and synced ones, all complete in the order of their commits. */
static const struct mm_gpu_ops *ch_real;
static void *ch_impl;
static pthread_t ch_caller;
static unsigned ch_here, ch_there, ch_next;

static void
ch_note(void)
{
   __atomic_fetch_add(pthread_equal(pthread_self(), ch_caller) ? &ch_here : &ch_there, 1, __ATOMIC_SEQ_CST);
}

static bool
ch_give(void *impl, struct mm_pass *pass, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   ch_note();
   return ch_real->give(ch_impl, pass, vtc_jc, frag_jc, seqno);
}

static bool
ch_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   ch_note();
   return ch_real->submit(ch_impl, vtc_jc, frag_jc, seqno);
}

static void
ch_completed(void *context)
{
   if (ch_next++ != (unsigned)(uintptr_t)context)
      qt_fail("completed out of the order of the commits");
   qt_count();
}

static int
case_commit_here(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   struct mm_gpu *gpu = mm_objects_gpu(c.dev);
   static struct mm_gpu_ops ops;
   ops = *gpu->ops;
   ch_real = gpu->ops;
   ch_impl = gpu->impl;
   if (ops.give)
      ops.give = ch_give;
   ops.submit = ch_submit;
   gpu->ops = &ops;
   ch_caller = pthread_self();
   unsigned n = 0;
   int elsewhere = 0;
   for (; n < 12; n++) { /* one at a time: here, and scheduled when the commit returns */
      NmbCommandBuffer *cb = qt_cb(&c, c.q, 1 + n % 3, false);
      if (!mmd_command_buffer_on_completed(cb, ch_completed, (void *)(uintptr_t)n) || !mmd_command_buffer_commit_here(cb) ||
          !mmd_command_buffer_wait_scheduled(cb))
         return 1;
      qt_wait_completed(n + 1);
      mmd_command_buffer_release(cb);
   }
   if (ch_there || ch_here != 24) {
      fprintf(stderr, "queue case: %u passes on the thread that commits (want 24), %u elsewhere (want 0)\n", ch_here, ch_there);
      elsewhere = 3;
   }
   for (; n < 400; n++) { /* as they come */
      const unsigned r = n * 2654435761u >> 16;
      NmbCommandBuffer *cb = qt_cb(&c, c.q, 1 + r % 3, r % 7 == 0);
      const bool here = r % 3 != 0;
      if (!mmd_command_buffer_on_completed(cb, ch_completed, (void *)(uintptr_t)n) ||
          !(here ? mmd_command_buffer_commit_here(cb) : mmd_command_buffer_commit(cb)) ||
          (r % 5 && !mmd_command_buffer_wait_scheduled(cb)))
         return 1;
      mmd_command_buffer_release(cb);
   }
   qt_wait_completed(n);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   gpu->ops = ch_real;
   mmd_device_release(c.dev);
   return qt_queues_gone() && !qt_bad ? elsewhere : 1;
}

/* The queue and the device released from handlers: cb1's completed handler lets go of cb1, the queue and the device
 * while cb2 is still in flight; cb2's completed handler drops the queue's last reference, on its completion thread. */
static struct qctx *qr_ctx;

static void
qr_first(void *context)
{
   mmd_command_buffer_release(context);
   mmd_queue_release(qr_ctx->q);
   mmd_device_release(qr_ctx->dev); /* goes with the queue */
   qt_count();
}

static void
qr_second(void *context)
{
   qt_close_objects(qr_ctx); /* what cb2 used, released while it finishes */
   mmd_command_buffer_release(context);
   qt_count();
}

static int
case_queue_release(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   qr_ctx = &c;
   NmbCommandBuffer *cb1 = qt_cb(&c, c.q, 2, false), *cb2 = qt_cb(&c, c.q, 1, true);
   if (!mmd_command_buffer_on_completed(cb1, qr_first, cb1) || !mmd_command_buffer_on_completed(cb2, qr_second, cb2) ||
       !mmd_command_buffer_commit(cb1) || !mmd_command_buffer_commit(cb2))
      return 1;
   qt_wait_completed(2);
   return qt_queues_gone() && !qt_bad ? 0 : 1;
}

/* release_later, by the thread that commits: before the commit, right after it, after a while, after the completed
 * handler: it waits for nothing, everything goes (the sanitizer sees what stays), and with the queue released first the
 * last of them ends the queue on its own thread. */
static int
case_release_later(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   for (unsigned n = 0, committed = 0; n < 400; n++) {
      const unsigned r = n * 2654435761u >> 16;
      NmbCommandBuffer *cb = qt_cb(&c, c.q, 1 + r % 4, r % 11 == 0);
      if (n == 399) /* the queue's own reference goes before the last command buffer's */
         mmd_queue_release(c.q);
      if (r % 13 == 0 && n != 399) {
         mmd_command_buffer_release_later(cb);
         continue;
      }
      if (!mmd_command_buffer_on_completed(cb, qt_counted, NULL) ||
          !(r % 3 ? mmd_command_buffer_commit_here(cb) : mmd_command_buffer_commit(cb)))
         return 1;
      committed++;
      if (r % 5 == 1)
         qt_sleep_ms(1);
      if (r % 5 == 2 || n == 399)
         qt_wait_completed(committed);
      mmd_command_buffer_release_later(cb);
   }
   qt_close_objects(&c);
   const bool gone = qt_queues_gone();
   mmd_device_release(c.dev);
   return gone && !qt_bad ? 0 : 1;
}

/* The watchdog: long GPU work that makes progress does not fire it (120 ms a command buffer, 16 of them, 0.4 s bound,
 * the render thread waiting about 2 s in all). */
static const struct mm_gpu_ops *wd_real;
static void *wd_real_impl;

static int
wd_slow_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   qt_sleep_ms(120);
   return wd_real->wait(wd_real_impl, seqno, timeout_ns);
}

static int
case_watchdog_progress(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   struct mm_gpu *gpu = mm_objects_gpu(c.dev);
   static struct mm_gpu_ops ops;
   ops = *gpu->ops;
   wd_real = gpu->ops;
   wd_real_impl = gpu->impl;
   ops.wait = wd_slow_wait;
   gpu->ops = &ops;
   NmbCommandBuffer *cbs[16];
   for (int i = 0; i < 16; i++) {
      cbs[i] = qt_cb(&c, c.q, 1, false);
      if (!mmd_command_buffer_commit(cbs[i]))
         return 1;
   }
   const int scheduled = mmd_command_buffer_wait_scheduled(cbs[15]);
   const int waited = mmd_command_buffer_wait(cbs[15], 0);
   for (int i = 0; i < 16; i++)
      mmd_command_buffer_release(cbs[i]);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   gpu->ops = wd_real;
   mmd_device_release(c.dev);
   return scheduled && waited == 0 && qt_queues_gone() ? 0 : 1;
}

/* MTL2_NATIVE_FAILED_EXIT=0: the watchdog says what it saw and the wait goes on (a scheduled handler of 1.2 s, a 0.3 s
 * bound) */
static void
ws_slow(void *context)
{
   (void)context;
   qt_sleep_ms(1200);
}

static int
case_watchdog_stays(void)
{
   struct qctx c;
   if (!qt_open(&c))
      return 1;
   NmbCommandBuffer *cb = qt_cb(&c, c.q, 1, false);
   if (!mmd_command_buffer_on_scheduled(cb, ws_slow, NULL) || !mmd_command_buffer_commit(cb))
      return 1;
   const bool ok = mmd_command_buffer_wait_scheduled(cb) && mmd_command_buffer_wait(cb, 0) == 0;
   mmd_command_buffer_release(cb);
   qt_close_objects(&c);
   mmd_queue_release(c.q);
   mmd_device_release(c.dev);
   return ok && qt_queues_gone() ? 0 : 1;
}

static void
qt_refused(const char *call, const char *reason)
{
   fprintf(stderr, "REFUSED %s: %s\n", call ? call : "?", reason ? reason : "");
}

int
mm_test_queue_child(int argc, char **argv)
{
   if (argc < 6)
      return 2;
   const char *name = argv[2];
   setenv("MM_WATCHDOG_S", argv[4], 1);
   if (argc > 6 && !strcmp(argv[6], "stay"))
      setenv("MTL2_NATIVE_FAILED_EXIT", "0", 1);
   mm_queue_mutation = (unsigned)strtoul(argv[3], NULL, 0);
   alarm((unsigned)strtoul(argv[5], NULL, 0));
   mm_set_refusal_hook(qt_refused);
   static const struct {
      const char *name;
      int (*run)(void);
   } cases[] = {
      {"completed-release", case_completed_release}, {"scheduled-release", case_scheduled_release},
      {"handler-commits", case_handler_commits},     {"handler-waits", case_handler_waits},
      {"two-producers", case_two_producers},         {"queue-release", case_queue_release},
      {"watchdog-progress", case_watchdog_progress}, {"watchdog-stays", case_watchdog_stays},
      {"commit-here", case_commit_here},             {"release-later", case_release_later},
   };
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
      if (!strcmp(cases[i].name, name))
         return cases[i].run();
   fprintf(stderr, "queue case: no case %s\n", name);
   return 2;
}

/* ---- the parent: each case and its twin -------------------------------------------------------------------------- */

const char *mm_test_self;

struct qrun {
   int status;      /* exit status, or 128 + the signal */
   double seconds;
   char out[8192];  /* the child's standard error (and output) */
};

static void
qt_run(const char *name, unsigned mutation, const char *watchdog, unsigned alarm_s, bool stay, struct qrun *r)
{
   memset(r, 0, sizeof(*r));
   char path[] = "/tmp/mm-queue-case.XXXXXX";
   const int fd = mkstemp(path);
   if (fd < 0) {
      r->status = -1;
      return;
   }
   unlink(path);
   char mut[16], al[16];
   snprintf(mut, sizeof(mut), "%u", mutation);
   snprintf(al, sizeof(al), "%u", alarm_s);
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   const pid_t pid = fork();
   if (pid == 0) {
      dup2(fd, 1);
      dup2(fd, 2);
      char *args[] = {(char *)mm_test_self, "--queue-case", (char *)name, mut, (char *)watchdog, al,
                      stay ? "stay" : NULL, NULL};
      execv(mm_test_self, args);
      _exit(127);
   }
   int st = 0;
   while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
      ;
   clock_gettime(CLOCK_MONOTONIC, &t1);
   r->seconds = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
   r->status = pid < 0 ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
   lseek(fd, 0, SEEK_SET);
   const ssize_t n = read(fd, r->out, sizeof(r->out) - 1);
   r->out[n > 0 ? n : 0] = 0;
   close(fd);
}

void
mm_test_queue(void)
{
   if (!mm_test_self) {
      CHECK(false, "the queue cases need this program's path");
      return;
   }
   /* each case, then its twin with the fix reverted: the twin must hang (the alarm ends it) */
   static const struct {
      const char *name;
      unsigned mutation;
   } cases[] = {
      {"completed-release", MM_QM_RELEASE_WAITS},
      {"scheduled-release", MM_QM_RELEASE_WAITS},
      {"handler-commits", MM_QM_HANDLER_WAITS_BLOCK | MM_QM_FLOW_AFTER_HANDLERS},
      {"handler-waits", MM_QM_HANDLER_WAITS_BLOCK},
      {"two-producers", MM_QM_RELEASE_WAITS},
      {"queue-release", MM_QM_UNREF_JOINS},
   };
   struct qrun r;
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      qt_run(cases[i].name, 0, "0", 60, false, &r);
      CHECK(r.status == 0, "queue case %s: exit %d in %.1f s:\n%s", cases[i].name, r.status, r.seconds, r.out);
      qt_run(cases[i].name, cases[i].mutation, "0", 2, false, &r);
      CHECK(r.status == 128 + SIGALRM, "queue case %s, its mutation twin (0x%x): hangs until the alarm: exit %d in %.1f s:\n%s",
            cases[i].name, cases[i].mutation, r.status, r.seconds, r.out);
   }
   qt_run("commit-here", 0, "5", 60, false, &r);
   CHECK(r.status == 0, "queue case commit-here: exit %d in %.1f s:\n%s", r.status, r.seconds, r.out);
   qt_run("commit-here", MM_QM_COMMIT_THERE, "5", 60, false, &r);
   CHECK(r.status == 3, "queue case commit-here, its mutation twin: the submit thread's passes are seen: exit %d:\n%s", r.status, r.out);
   qt_run("release-later", 0, "5", 60, false, &r);
   CHECK(r.status == 0, "queue case release-later: exit %d in %.1f s:\n%s", r.status, r.seconds, r.out);
   /* the same cases with the watchdog at its default: it never fires on them */
   qt_run("two-producers", 0, "5", 60, false, &r);
   CHECK(r.status == 0 && !strstr(r.out, "watchdog"), "two producers under the default watchdog: exit %d:\n%s", r.status,
         r.out);
   /* the phone's deadlock (P1, the fix reverted) with a 0.5 s watchdog: the queue's threads logged, the marker (the
    * refusal hook), exit 70 */
   qt_run("completed-release", MM_QM_RELEASE_WAITS, "0.5", 20, false, &r);
   CHECK(r.status == 70 && strstr(r.out, "mali-metal: watchdog: a wait for command buffer") &&
            strstr(r.out, "completion thread: running completed handlers") &&
            strstr(r.out, "REFUSED command_buffer_wait_scheduled: mali-metal: watchdog:") &&
            strstr(r.out, "exits (status 70)") && strstr(r.out, "REFUSED") < strstr(r.out, "exits (status 70)"),
         "the watchdog on P1's deadlock: exit %d in %.1f s:\n%s", r.status, r.seconds, r.out);
   /* long GPU work with progress: no watchdog */
   qt_run("watchdog-progress", 0, "0.4", 60, false, &r);
   CHECK(r.status == 0 && r.seconds > 1.5 && !strstr(r.out, "watchdog"),
         "slow GPU work that progresses: no watchdog: exit %d in %.1f s:\n%s", r.status, r.seconds, r.out);
   /* its mutation twin: no progress for longer than the bound (a 0.1 s bound under 120 ms waits) fires it */
   qt_run("watchdog-progress", 0, "0.1", 60, false, &r);
   CHECK(r.status == 70 && strstr(r.out, "waiting for the GPU"),
         "a 0.1 s bound under 120 ms GPU waits fires: exit %d:\n%s", r.status, r.out);
   /* MTL2_NATIVE_FAILED_EXIT=0: said once, and the wait goes on */
   qt_run("watchdog-stays", 0, "0.3", 60, true, &r);
   CHECK(r.status == 0 && strstr(r.out, "scheduled handlers") && strstr(r.out, "stays and waits on"),
         "the watchdog with MTL2_NATIVE_FAILED_EXIT=0: exit %d:\n%s", r.status, r.out);
}
