/* SPDX-License-Identifier: MIT */
/*
 * The PC's half of the remote GPU: a backend (mm_gpu_ops) whose buffers are this process's memory and whose submissions
 * run on a phone's Mali-G77 (remote/phone.c), the buffers' changes sent before and what the GPU wrote brought back
 * after. The GPU addresses are the phone's. mmd_device_open("remote") opens it, where it is linked.
 *
 * MM_REMOTE_PORT (9977) is where the relay (remote/relay.py) connects; MM_REMOTE_RUNS runs each submission so many
 * times and says how long it took. Passes are run one by one as they come, or with MM_REMOTE_TOGETHER=1 kept until one of
 * them is waited for and then run all at once, each after what src/order.c says and no more, as on HakiOS.
 */
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mali_metal.h"
#include "wire.h"

struct remote_bo {
   uint8_t *cpu, *sent;
   uint64_t gpu, size;
   bool imported, quiet;
};

struct remote {
   struct mm_gpu gpu;
   int wire;
   bool dead;
   unsigned runs;
   uint64_t submits, ran;  /* given to it; the last of them that has run (together) */
   struct mm_order *order; /* together */
   pthread_mutex_t lock;
   struct remote_bo *bos;
   unsigned nr_bos;
   bool failed[4096]; /* by submission, modulo */
};

static bool
wire_put(struct remote *r, const void *p, uint64_t n)
{
   for (const uint8_t *b = p; n && !r->dead;) {
      const ssize_t w = send(r->wire, b, n > 1 << 20 ? 1 << 20 : n, MSG_NOSIGNAL);
      if (w <= 0)
         r->dead = true;
      else
         b += w, n -= w;
   }
   return !r->dead;
}

static bool
wire_get(struct remote *r, void *p, uint64_t n)
{
   for (uint8_t *b = p; n && !r->dead;) {
      const ssize_t g = recv(r->wire, b, n > 1 << 20 ? 1 << 20 : n, 0);
      if (g <= 0)
         r->dead = true;
      else
         b += g, n -= g;
   }
   return !r->dead;
}

static bool
remote_add(struct remote *r, void *host, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   const bool quiet = name && strstr(name, "heap");
   const uint64_t whole = (size + 4095) & ~4095ull;
   const struct wire_ask ask = {.op = WIRE_ALLOC, .a = whole, .b = (exec ? WIRE_CODE : 0) | (quiet ? WIRE_QUIET : 0)};
   uint64_t va = 0;
   if (!wire_put(r, &ask, sizeof(ask)) || !wire_get(r, &va, sizeof(va)) || !va) {
      mm_set_error("remote GPU: no buffer of %llu bytes", (unsigned long long)size);
      return false;
   }
   unsigned i = 0;
   while (i < r->nr_bos && r->bos[i].gpu)
      i++;
   if (i == r->nr_bos) {
      r->bos = realloc(r->bos, (r->nr_bos + 64) * sizeof(*r->bos));
      memset(&r->bos[r->nr_bos], 0, 64 * sizeof(*r->bos));
      r->nr_bos += 64;
   }
   struct remote_bo *b = &r->bos[i];
   *b = (struct remote_bo){.cpu = host ? host : calloc(1, whole), .sent = calloc(1, whole), .gpu = va, .size = whole,
                           .imported = host != NULL, .quiet = quiet};
   if (getenv("MM_REMOTE_TRACE"))
      fprintf(stderr, "remote GPU: %s: %llu bytes at 0x%llx%s\n", name ? name : "?", (unsigned long long)size, (unsigned long long)va, exec ? ", code" : "");
   *out = (struct mm_bo){.cpu = b->cpu, .gpu = va, .size = size, .exec = exec, .imported = b->imported, .name = name};
   return true;
}

static bool
remote_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   struct remote *r = impl;
   pthread_mutex_lock(&r->lock);
   const bool ok = size && remote_add(r, NULL, size, exec, name, out);
   pthread_mutex_unlock(&r->lock);
   return ok;
}

static bool
remote_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   if (!cpu || ((uintptr_t)cpu & 4095) || (size & 4095)) {
      mm_set_error("remote GPU: an import must be whole pages");
      return false;
   }
   struct remote *r = impl;
   pthread_mutex_lock(&r->lock);
   const bool ok = remote_add(r, cpu, size, false, name, out);
   pthread_mutex_unlock(&r->lock);
   return ok;
}

static void remote_go(struct remote *r);

static void
remote_bo_free(void *impl, struct mm_bo *bo)
{
   struct remote *r = impl;
   pthread_mutex_lock(&r->lock);
   if (r->order)
      remote_go(r); /* (those kept may use it) */
   for (unsigned i = 0; i < r->nr_bos; i++) {
      struct remote_bo *b = &r->bos[i];
      if (b->gpu && b->gpu == bo->gpu) {
         wire_put(r, &(struct wire_ask){.op = WIRE_FREE, .a = b->gpu}, sizeof(struct wire_ask));
         if (!b->imported)
            free(b->cpu);
         free(b->sent);
         memset(b, 0, sizeof(*b));
         memset(bo, 0, sizeof(*bo));
         break;
      }
   }
   pthread_mutex_unlock(&r->lock);
}

static void
remote_send_changes(struct remote *r, struct remote_bo *b)
{
   for (uint64_t at = 0; at < b->size;) {
      if (!memcmp(b->cpu + at, b->sent + at, 64)) {
         at += 64;
         continue;
      }
      uint64_t end = at;
      while (end < b->size && memcmp(b->cpu + end, b->sent + end, 64)) {
         memcpy(b->sent + end, b->cpu + end, 64);
         end += 64;
      }
      wire_put(r, &(struct wire_ask){.op = WIRE_WRITE, .a = b->gpu + at, .b = end - at}, sizeof(struct wire_ask));
      wire_put(r, b->sent + at, end - at);
      at = end;
   }
}

static void
remote_take_changes(struct remote *r)
{
   for (struct wire_part part; wire_get(r, &part, sizeof(part)) && part.bytes;) {
      struct remote_bo *b = NULL;
      for (unsigned i = 0; i < r->nr_bos && !b; i++)
         if (r->bos[i].gpu && part.address >= r->bos[i].gpu && part.address < r->bos[i].gpu + r->bos[i].size)
            b = &r->bos[i];
      if (!b || part.bytes > b->size - (part.address - b->gpu)) {
         r->dead = true;
         break;
      }
      uint8_t *to = b->sent + (part.address - b->gpu);
      wire_get(r, to, part.bytes);
      memcpy(b->cpu + (part.address - b->gpu), to, part.bytes);
   }
}

/* ---- passes kept until somebody waits, and then run beside each other (MM_REMOTE_TOGETHER) -------------------------- */

/* Those kept run now (the lock held) */
static void
remote_go(struct remote *r)
{
   const unsigned n = (unsigned)(r->submits - r->ran);
   uint32_t events[WIRE_KEPT][2];
   struct wire_ran ran = {0};
   if (!n)
      return;
   wire_put(r, &(struct wire_ask){.op = WIRE_GO, .runs = r->runs}, sizeof(struct wire_ask));
   wire_get(r, events, n * sizeof(events[0]));
   wire_get(r, &ran, sizeof(ran));
   remote_take_changes(r);
   for (unsigned i = 0; i < n; i++) {
      const uint64_t number = ++r->ran;
      const bool bad = r->dead || events[i][0] > 1 || events[i][1] > 1;
      r->failed[number % 4096] = bad;
      if (bad)
         fprintf(stderr, "remote GPU: pass %u of %u together (%llu) FAILED: vertex/tiler event 0x%x, fragment event 0x%x%s\n", i + 1, n,
                 (unsigned long long)number, events[i][0], events[i][1], r->dead ? " (the phone is gone)" : "");
   }
   if (r->runs > 1)
      fprintf(stderr, "remote GPU: %u passes together: best %.1f us, middle %.1f us of %u runs\n", n, ran.best_ns / 1e3,
              ran.middle_ns / 1e3, r->runs);
}

static bool
remote_give(void *impl, struct mm_pass *pass, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   struct remote *r = impl;
   const struct mm_range *ranges = NULL;
   bool all = pass == NULL;
   const unsigned n = pass ? mm_pass_uses(pass, &ranges, &all) : 0;
   struct wire_ask ask = {.op = WIRE_GIVE, .a = vtc_jc, .b = frag_jc};
   pthread_mutex_lock(&r->lock);
   if (r->submits - r->ran == WIRE_KEPT)
      remote_go(r);
   bool ok = mm_order_next(r->order, pass, ranges, n, all, r->ran, ask.after);
   if (ok) {
      for (unsigned i = 0; i < r->nr_bos; i++)
         if (r->bos[i].gpu && !r->bos[i].quiet)
            remote_send_changes(r, &r->bos[i]);
      ok = wire_put(r, &ask, sizeof(ask));
      *seqno = ++r->submits;
      mm_order_given(r->order, *seqno);
      if (getenv("MM_REMOTE_TRACE"))
         fprintf(stderr, "remote GPU: pass %llu: vertices after %llu, pixels after %llu\n", (unsigned long long)*seqno,
                 (unsigned long long)ask.after[MM_CHAIN_VERTEX], (unsigned long long)ask.after[MM_CHAIN_FRAGMENT]);
   }
   pthread_mutex_unlock(&r->lock);
   if (r->dead)
      mm_set_error("remote GPU: the phone is gone");
   return ok;
}

static bool
remote_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   struct remote *r = impl;
   pthread_mutex_lock(&r->lock);
   for (unsigned i = 0; i < r->nr_bos; i++)
      if (r->bos[i].gpu && !r->bos[i].quiet)
         remote_send_changes(r, &r->bos[i]);
   struct wire_ran ran = {0};
   wire_put(r, &(struct wire_ask){.op = WIRE_RUN, .runs = r->runs, .a = vtc_jc, .b = frag_jc}, sizeof(struct wire_ask));
   wire_get(r, &ran, sizeof(ran));
   remote_take_changes(r);
   if (getenv("MM_REMOTE_TRACE")) { /* each job's header and what follows it, as the GPU left them */
      uint64_t jc = vtc_jc;
      for (unsigned n = 0; jc && n < 8; n++) {
         const uint32_t *w = NULL;
         for (unsigned i = 0; i < r->nr_bos; i++)
            if (r->bos[i].gpu && jc >= r->bos[i].gpu && jc + 384 <= r->bos[i].gpu + r->bos[i].size)
               w = (const uint32_t *)(r->bos[i].cpu + (jc - r->bos[i].gpu));
         if (!w)
            break;
         fprintf(stderr, "remote GPU: job 0x%llx:", (unsigned long long)jc);
         for (unsigned i = 0; i < 48; i++)
            fprintf(stderr, "%s%08x", i % 8 ? " " : "\n   ", w[i]);
         fprintf(stderr, "\n");
         jc = w[6] | (uint64_t)w[7] << 32;
      }
   }
   const bool bad = r->dead || (vtc_jc && ran.vertex_event != 1) || (frag_jc && ran.fragment_event != 1);
   *seqno = ++r->submits;
   r->failed[*seqno % 4096] = bad;
   if (bad)
      fprintf(stderr, "remote GPU: submission %llu FAILED: vertex/tiler event 0x%x, fragment event 0x%x%s\n", (unsigned long long)r->submits,
              ran.vertex_event, ran.fragment_event, r->dead ? " (the phone is gone)" : "");
   else if (r->runs > 1)
      fprintf(stderr, "remote GPU: submission %llu: best %.1f us (vertex %.1f, fragment %.1f), middle %.1f us of %u runs; by the GPU's "
              "clock: vertex-gpu %.1f, fragment-gpu %.1f\n",
              (unsigned long long)r->submits, ran.best_ns / 1e3, ran.vertex_ns / 1e3, ran.fragment_ns / 1e3, ran.middle_ns / 1e3, r->runs,
              ran.vertex_gpu_ns / 1e3, ran.fragment_gpu_ns / 1e3);
   const bool gone = r->dead;
   pthread_mutex_unlock(&r->lock);
   if (gone)
      mm_set_error("remote GPU: the phone is gone");
   return !gone;
}

static int
remote_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   struct remote *r = impl;
   (void)timeout_ns;
   pthread_mutex_lock(&r->lock);
   if (r->order && seqno > r->ran)
      remote_go(r);
   const int rc = seqno <= r->submits && !r->failed[seqno % 4096] ? 0 : -1;
   pthread_mutex_unlock(&r->lock);
   return rc;
}

static bool
remote_is_imported(void *impl, uint64_t gpu)
{
   (void)impl, (void)gpu;
   return false; /* everything is sent, whoever owns it */
}

static void
remote_close(void *impl)
{
   struct remote *r = impl;
   close(r->wire);
   for (unsigned i = 0; i < r->nr_bos; i++) {
      if (!r->bos[i].gpu)
         continue;
      if (!r->bos[i].imported)
         free(r->bos[i].cpu);
      free(r->bos[i].sent);
   }
   free(r->bos);
   mm_order_free(r->order);
   pthread_mutex_destroy(&r->lock);
   free(r);
}

static const struct mm_gpu_ops remote_ops = {
   .bo_new = remote_bo_new,
   .bo_import = remote_bo_import,
   .bo_free = remote_bo_free,
   .submit = remote_submit,
   .wait = remote_wait,
   .is_imported = remote_is_imported,
   .close = remote_close,
};

static const struct mm_gpu_ops together_ops = {
   .bo_new = remote_bo_new,
   .bo_import = remote_bo_import,
   .bo_free = remote_bo_free,
   .submit = remote_submit,
   .give = remote_give,
   .wait = remote_wait,
   .is_imported = remote_is_imported,
   .close = remote_close,
};

static struct mm_gpu *
remote_open(void)
{
   const char *together = getenv("MM_REMOTE_TOGETHER");
   const char *port = getenv("MM_REMOTE_PORT"), *runs = getenv("MM_REMOTE_RUNS");
   struct remote *r = calloc(1, sizeof(*r));
   struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(port ? atoi(port) : 9977)};
   const int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
   setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
   if (!r || s < 0 || bind(s, (struct sockaddr *)&at, sizeof(at)) || listen(s, 1) ||
       poll(&(struct pollfd){.fd = s, .events = POLLIN}, 1, 15000) != 1 || (r->wire = accept(s, NULL, NULL)) < 0) {
      mm_set_error("remote GPU: no relay came (remote/relay.py)");
      close(s);
      free(r);
      return NULL;
   }
   close(s);
   setsockopt(r->wire, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
   r->runs = runs ? (unsigned)atoi(runs) : 1;
   pthread_mutex_init(&r->lock, NULL);
   r->gpu = (struct mm_gpu){.ops = &remote_ops, .impl = r, .gpu_id = MM_GPU_ID, .tiler_features = MM_G77_TILER_FEATURES,
                            .shader_present = 0x670077};
   if (together && *together == '1') {
      r->gpu.ops = &together_ops;
      r->order = mm_order_new();
   }
   return &r->gpu;
}

__attribute__((constructor)) static void
here(void)
{
   mm_gpu_remote = remote_open;
}
