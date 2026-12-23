/* SPDX-License-Identifier: MIT */
/*
 * The GPU on HakiOS: mm_gpu_ops over the kernel's own service, "HakiosMali" (include/board/mali.h is what it is asked).
 *
 *   bo_new       new memory, write-combined in this process: nothing to clean. A buffer is its handle, no list is kept.
 *   bo_import    this process's own memory. It is cached and the GPU does not look into the cache, so the caller names what
 *                a pass uses of it (ops->sync), and that is cleaned here, with DC CIVAC.
 *   bo_surface   an IOSurface, by its ID. The kernel keeps its caches right around the passes that name it, has a pass wait
 *                for another program's that draws it, and tells the display when it is drawn.
 *   give         a pass's two chains at once, with what each waits for (src/order.c). It does not wait for the GPU.
 *   wait         reads how far the GPU has got in a page the kernel shares, and asks the kernel only when it has to sleep.
 *
 * A piece of memory imported twice has two addresses on the GPU. For the order of passes it also goes by what it is, its
 * address in this process and a surface's ID, so that a pass that reads it by one waits for a pass that wrote it by the
 * other.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../../../include/board/mali.h"
#include "iokit.h"
#include "mali_metal.h"

#define PAGE 16383ull /* what the kernel takes of a program's memory is whole pages of its own */
/* (beyond every address of the GPU's: a program's memory, and a surface's, which are at most 4 GB) */
#define OWN_ADDRESS (1ull << 62)
#define SURFACE_ADDRESS (1ull << 63)

/* Memory that was there before: the program's, or a surface */
struct own {
   uint8_t *cpu;    /* where the buffer begins in this process, and on the GPU */
   uint64_t gpu;
   uint64_t size;
   uint64_t tag;    /* the program's: what was mapped there (mm_mapping_tag) */
   uint32_t handle;
   uint32_t surface; /* its ID; 0: the program's memory */
   unsigned refs;
   bool stale;      /* something else is mapped there now: not to be found again */
};

struct hakios_gpu {
   struct mm_gpu gpu;
   io_connect_t kernel;
   const volatile struct hakios_mali_shown *shown;
   bool coherent;             /* the GPU sees the processors' caches */
   pthread_mutex_t lock;      /* own, stats */
   struct own *own;
   unsigned nr_own, cap_own;
   struct mm_drm_stats stats;
   pthread_mutex_t give_lock; /* passes get their numbers in the order they are given; and what follows */
   struct mm_order *order;
   uint64_t given;
   struct mm_range *ranges;   /* of the pass being given */
   uint32_t *surfaces;
   unsigned nr_ranges, cap_ranges, cap_surfaces;
};

static uint64_t
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static kern_return_t
ask(struct hakios_gpu *g, uint32_t what, void *structure, size_t size)
{
   size_t back = size;
   const bool open = what == HAKIOS_MALI_OPEN; /* (only an answer) */
   return IOConnectCallStructMethod(g->kernel, what, open ? NULL : structure, open ? 0 : size, structure, &back);
}

/* ---- memory ----------------------------------------------------------------------------------------------------- */

static void
count_new(struct hakios_gpu *g, unsigned kind, uint64_t bytes)
{
   g->stats.live_bos[kind]++;
   g->stats.live_bytes[kind] += bytes;
}

static bool
hakios_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   struct hakios_gpu *g = impl;
   struct hakios_mali_buffer b = {.kind = HAKIOS_MALI_NEW, .flags = exec ? HAKIOS_MALI_CODE : 0, .size = size};
   const kern_return_t r = ask(g, HAKIOS_MALI_BUFFER, &b, sizeof(b));
   if (r) {
      mm_set_error("mali-metal: no GPU memory: %llu bytes (%s): %#x", (unsigned long long)size, name ? name : "", (unsigned)r);
      return false;
   }
   *out = (struct mm_bo){.cpu = (void *)(uintptr_t)b.memory, .gpu = b.address, .size = size, .exec = exec, .name = name,
                         .handle = b.handle, .kind = (uint8_t)mm_bo_kind(name)};
   pthread_mutex_lock(&g->lock);
   g->stats.creates++;
   g->stats.creates_kind[out->kind]++;
   count_new(g, out->kind, size);
   pthread_mutex_unlock(&g->lock);
   return true;
}

/* Another user of what is known already (the lock held): SURFACE, or the program's memory [cpu, cpu + size) */
static struct own *
own_again(struct hakios_gpu *g, uint32_t surface, const uint8_t *cpu, uint64_t size)
{
   for (unsigned i = 0; i < g->nr_own; i++) {
      struct own *o = &g->own[i];
      if (o->surface != surface || o->stale || cpu < o->cpu || cpu + size > o->cpu + o->size)
         continue;
      if (!surface && (!o->tag || mm_mapping_tag(o->cpu, o->size) != o->tag)) {
         o->stale = true;
         continue;
      }
      o->refs++;
      g->stats.import_hits++;
      return o;
   }
   return NULL;
}

static void
own_bo(const struct own *o, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   *out = (struct mm_bo){.cpu = cpu, .gpu = o->gpu + (uint64_t)((uint8_t *)cpu - o->cpu), .size = size, .imported = true,
                         .kernel_syncs = o->surface != 0, .name = name, .handle = o->handle, .kind = MM_BO_KIND_IMPORT};
}

static bool
own_add(struct hakios_gpu *g, const struct own *o)
{
   pthread_mutex_lock(&g->lock);
   bool ok = true;
   if (g->nr_own == g->cap_own) {
      const unsigned cap = g->cap_own ? 2 * g->cap_own : 64;
      struct own *more = realloc(g->own, cap * sizeof(*more));
      if ((ok = more != NULL)) {
         g->own = more;
         g->cap_own = cap;
      }
   }
   if (ok) {
      g->own[g->nr_own++] = *o;
      g->stats.imports++;
      count_new(g, MM_BO_KIND_IMPORT, o->size);
   }
   pthread_mutex_unlock(&g->lock);
   if (!ok) {
      struct hakios_mali_buffer b = {.handle = o->handle};
      (void)ask(g, HAKIOS_MALI_FREE, &b, sizeof(b));
      mm_set_error("mali-metal: out of memory (%u imports)", g->nr_own);
   }
   return ok;
}

static bool
hakios_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   struct hakios_gpu *g = impl;
   const uint64_t at = (uintptr_t)cpu, lo = at & ~PAGE;
   if (!size || size > UINT64_MAX - PAGE - at || mm_readable_bytes(cpu, size) < size) {
      mm_set_error("mali-metal: %llu bytes at %p are not the caller's to give", (unsigned long long)size, cpu);
      return false;
   }
   pthread_mutex_lock(&g->lock);
   const struct own *again = own_again(g, 0, cpu, size);
   if (again)
      own_bo(again, cpu, size, name, out);
   pthread_mutex_unlock(&g->lock);
   if (again)
      return true;
   struct hakios_mali_buffer b = {.kind = HAKIOS_MALI_OWN, .memory = lo, .size = ((at + size + PAGE) & ~PAGE) - lo};
   const kern_return_t r = ask(g, HAKIOS_MALI_BUFFER, &b, sizeof(b));
   if (r) {
      mm_set_error("mali-metal: the GPU cannot have %llu bytes at %p: %#x", (unsigned long long)size, cpu, (unsigned)r);
      return false;
   }
   const struct own o = {.cpu = cpu, .gpu = b.address + (at - lo), .size = size, .tag = mm_mapping_tag(cpu, size),
                         .handle = b.handle, .refs = 1};
   own_bo(&o, cpu, size, name, out);
   return own_add(g, &o);
}

/* [cpu, cpu + size) of the surface ID, which begins at BASE in this process */
static bool
hakios_bo_surface(void *impl, uint32_t id, void *base, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   struct hakios_gpu *g = impl;
   /* (the caller begins at the page the surface begins in, and ends with a whole page) */
   const uint64_t before = (uintptr_t)base & PAGE;
   uint8_t *const first = (uint8_t *)base - before;
   if (!id || !base || (uint8_t *)cpu < first) {
      mm_set_error("mali-metal: no surface");
      return false;
   }
   pthread_mutex_lock(&g->lock);
   const struct own *again = own_again(g, id, cpu, size);
   if (again)
      own_bo(again, cpu, size, name, out);
   pthread_mutex_unlock(&g->lock);
   if (again)
      return true;
   struct hakios_mali_buffer b = {.kind = HAKIOS_MALI_SURFACE, .memory = id};
   const kern_return_t r = ask(g, HAKIOS_MALI_BUFFER, &b, sizeof(b));
   if (r) {
      mm_set_error("mali-metal: the GPU cannot have surface %u: %#x", id, (unsigned)r);
      return false;
   }
   const struct own o = {.cpu = first, .gpu = b.address - before, .size = (before + b.size + PAGE) & ~PAGE, .handle = b.handle,
                         .surface = id, .refs = 1};
   if (cpu > (void *)(first + o.size) || size > o.size - (uint64_t)((uint8_t *)cpu - first)) {
      (void)ask(g, HAKIOS_MALI_FREE, &b, sizeof(b));
      mm_set_error("mali-metal: surface %u has %llu bytes, not %llu", id, (unsigned long long)b.size, (unsigned long long)size);
      return false;
   }
   own_bo(&o, cpu, size, name, out);
   return own_add(g, &o);
}

static void
hakios_bo_free(void *impl, struct mm_bo *bo)
{
   struct hakios_gpu *g = impl;
   struct hakios_mali_buffer b = {.handle = bo->handle};
   uint64_t bytes = bo->size;
   bool last = b.handle != 0;

   pthread_mutex_lock(&g->lock);
   for (unsigned i = 0; bo->imported && i < g->nr_own; i++) {
      struct own *o = &g->own[i];
      if (o->handle != b.handle)
         continue;
      bytes = o->size;
      last = --o->refs == 0;
      if (last)
         *o = g->own[--g->nr_own];
      break;
   }
   if (last) {
      g->stats.closes++;
      g->stats.live_bos[bo->kind]--;
      g->stats.live_bytes[bo->kind] -= bytes;
   }
   pthread_mutex_unlock(&g->lock);
   /* (the kernel keeps it until the passes given before are over) */
   if (last)
      (void)ask(g, HAKIOS_MALI_FREE, &b, sizeof(b));
   memset(bo, 0, sizeof(*bo));
}

/* ---- the processors' caches ---------------------------------------------------------------------------------------- */

/* The program's own memory out of the caches: all of it (RANGES NULL), or what the ranges have of it; and of surfaces
 * what the ranges have, for a processor that is about to read one. */
static void
clean(struct hakios_gpu *g, const struct mm_range *ranges, unsigned n)
{
   static int said;
   uint64_t bytes = 0, skipped = 0;
   if (g->coherent)
      return; /* (the GPU sees them) */
   pthread_mutex_lock(&g->lock);
   for (unsigned i = 0; i < g->nr_own; i++) {
      const struct own *o = &g->own[i];
      const struct mm_range all = {.gpu = o->gpu, .size = o->size};
      if (!ranges && o->surface)
         continue;
      for (unsigned r = 0; r < (ranges ? n : 1); r++) {
         const struct mm_range *want = ranges ? &ranges[r] : &all;
         const uint64_t lo = want->gpu > o->gpu ? want->gpu : o->gpu;
         const uint64_t hi_w = want->gpu + want->size, hi_o = o->gpu + o->size, hi = hi_w < hi_o ? hi_w : hi_o;
         uint64_t gone = 0;
         if (lo >= hi)
            continue;
         bytes += mm_cache_clean_invalidate_mapped(o->cpu + (lo - o->gpu), hi - lo, &gone);
         skipped += gone;
      }
   }
   if (bytes) {
      g->stats.host_syncs++;
      g->stats.host_sync_bytes += bytes;
   }
   g->stats.host_sync_unmapped += skipped;
   pthread_mutex_unlock(&g->lock);
   if (skipped && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 4)
      mm_log("mali-metal: %llu bytes of imported memory are not mapped any more: left alone", (unsigned long long)skipped);
}

static void
hakios_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   clean(impl, ranges, n);
}

static bool
hakios_is_imported(void *impl, uint64_t gpu)
{
   struct hakios_gpu *g = impl;
   bool found = false;
   pthread_mutex_lock(&g->lock);
   for (unsigned i = 0; i < g->nr_own && !found; i++)
      found = !g->own[i].surface && gpu >= g->own[i].gpu && gpu < g->own[i].gpu + g->own[i].size;
   pthread_mutex_unlock(&g->lock);
   return found;
}

/* ---- passes ------------------------------------------------------------------------------------------------------- */

static bool
one_more(struct hakios_gpu *g, const struct mm_range *range)
{
   if (g->nr_ranges == g->cap_ranges) {
      const unsigned cap = g->cap_ranges ? 2 * g->cap_ranges : 128;
      struct mm_range *more = realloc(g->ranges, cap * sizeof(*more));
      if (!more)
         return false;
      g->ranges = more;
      g->cap_ranges = cap;
   }
   g->ranges[g->nr_ranges++] = *range;
   return true;
}

/* What the pass uses, as the order wants it (g->ranges): the ranges, and what they have of imported memory once more by
 * what it is; and the surfaces among it for the kernel (g->surfaces from AT on). A pass of which not everything is known
 * may use, and draw, every surface. */
static bool
uses(struct hakios_gpu *g, const struct mm_range *ranges, unsigned n, bool all, unsigned at, unsigned *surfaces)
{
   bool ok = true, sorted = true; /* (mostly they come by address, none over another: then most are never looked at) */
   *surfaces = g->nr_ranges = 0;
   for (unsigned r = 0; ok && r < n; r++) {
      ok = one_more(g, &ranges[r]);
      sorted &= r == 0 || ranges[r].gpu >= ranges[r - 1].gpu + ranges[r - 1].size;
   }
   pthread_mutex_lock(&g->lock);
   if (ok && g->cap_surfaces < at + g->nr_own) {
      uint32_t *more = realloc(g->surfaces, 2 * (at + g->nr_own) * sizeof(*more));
      if ((ok = more != NULL)) {
         g->surfaces = more;
         g->cap_surfaces = 2 * (at + g->nr_own);
      }
   }
   for (unsigned i = 0; ok && i < g->nr_own; i++) {
      const struct own *o = &g->own[i];
      const uint64_t end_o = o->gpu + o->size;
      bool used = all, drawn = all;
      unsigned r = 0;
      for (unsigned hi = n; sorted && r < hi;) { /* the first that ends behind its begin */
         const unsigned mid = (r + hi) / 2;
         if (ranges[mid].gpu + ranges[mid].size > o->gpu)
            hi = mid;
         else
            r = mid + 1;
      }
      for (; ok && r < n; r++) {
         struct mm_range part = ranges[r];
         if (sorted && part.gpu >= end_o)
            break;
         const uint64_t end_r = part.gpu + part.size, end = end_r < end_o ? end_r : end_o;
         const uint64_t from = part.gpu > o->gpu ? part.gpu : o->gpu;
         if (from >= end)
            continue;
         used = true;
         drawn |= part.written;
         part.size = end - from;
         part.gpu = OWN_ADDRESS + (uint64_t)(uintptr_t)o->cpu + (from - o->gpu);
         ok = one_more(g, &part);
         part.gpu = (SURFACE_ADDRESS | (uint64_t)o->surface << 32) + (from - o->gpu);
         ok = ok && (!o->surface || one_more(g, &part));
      }
      if (used && o->surface)
         g->surfaces[at + (*surfaces)++] = o->handle | (drawn ? HAKIOS_MALI_DRAWN : 0);
   }
   pthread_mutex_unlock(&g->lock);
   if (!ok)
      mm_set_error("mali-metal: out of memory for a pass's %u ranges", n);
   return ok;
}

/* Passes to the kernel, all in one call (one alone by GIVE). Theirs are the next numbers, so each one's order is known
 * before the kernel has any of them. */
static bool
hakios_give_all(void *impl, const struct mm_give *gives, unsigned n, unsigned *given, uint64_t *seqno)
{
   struct hakios_gpu *g = impl;
   struct hakios_mali_give asks[MM_GIVES];
   unsigned at = 0, ready = 0, taken = 0;
   kern_return_t r = 0;

   _Static_assert(MM_GIVES <= HAKIOS_MALI_GIVES, "a call takes them");
   const unsigned asked = n;
   if (n > MM_GIVES)
      n = MM_GIVES;
   if (!g->gpu.sync_by_caller)
      clean(g, NULL, 0);
   pthread_mutex_lock(&g->give_lock);
   const uint64_t before = g->given, done = __atomic_load_n(&g->shown->done, __ATOMIC_ACQUIRE);
   for (; ready < n; ready++) {
      const struct mm_give *one = &gives[ready];
      struct hakios_mali_give *a = &asks[ready];
      const struct mm_range *ranges = NULL;
      bool all = one->pass == NULL;
      const unsigned nr = one->pass ? mm_pass_uses(one->pass, &ranges, &all) : 0;

      *a = (struct hakios_mali_give){.pass.chain = {[HAKIOS_MALI_FRAGMENT] = one->frag_jc, [HAKIOS_MALI_VERTEX] = one->vtc_jc},
                                     .number = before + ready + 1};
      if (one->pass) {
         const struct mm_pass_about about = mm_pass_about(one->pass);
         a->what = HAKIOS_MALI_WHAT(about.width, about.height, about.draws, about.loads, about.targets);
      }
      if (!uses(g, ranges, nr, all, at, &a->count) ||
          !mm_order_next(g->order, one->pass, g->ranges, g->nr_ranges, all, done, a->pass.after))
         break;
      mm_order_given(g->order, a->number);
      at += a->count;
   }
   for (unsigned i = 0, from = 0; i < ready; from += asks[i++].count)
      asks[i].surfaces = (uintptr_t)(g->surfaces + from); /* (now: the list may have moved as it grew) */
   if (ready)
      mm_pass_barrier(); /* the passes' parts of the tiler heap are written: out to the GPU */
   if (ready == 1) {
      const uint64_t number = asks[0].number;
      r = ask(g, HAKIOS_MALI_GIVE, &asks[0], sizeof(asks[0]));
      taken = r == 0;
      if (taken && asks[0].number != number) { /* (never: no one else gives passes here) */
         mm_log("mali-metal: pass %llu became %llu", (unsigned long long)number, (unsigned long long)asks[0].number);
         mm_order_back(g->order, asks[0].number);
      }
      g->given = taken ? asks[0].number : before;
   } else if (ready) {
      struct hakios_mali_give_all together = {.gives = (uintptr_t)asks, .count = ready};
      r = ask(g, HAKIOS_MALI_GIVE_ALL, &together, sizeof(together));
      taken = r ? 0 : together.taken;
      r = r ? r : (kern_return_t)together.result;
      g->given = before + taken;
   }
   if (taken < ready) {
      mm_order_back(g->order, g->given);
      mm_set_error("mali-metal: the kernel did not take a pass: %#x", (unsigned)r);
   }
   if (taken)
      *seqno = g->given;
   *given = taken;
   pthread_mutex_lock(&g->lock);
   g->stats.submits += ready;
   g->stats.last_submit_vtc = g->stats.last_submit_frag = (int)r;
   pthread_mutex_unlock(&g->lock);
   for (unsigned i = 0; mm_verbose && i < ready; i++)
      fprintf(mm_verbose_out(), "mali-metal: pass %llu: vertices 0x%llx after %llu, pixels 0x%llx after %llu, %u surfaces: %#x\n",
              (unsigned long long)asks[i].number, (unsigned long long)gives[i].vtc_jc,
              (unsigned long long)asks[i].pass.after[HAKIOS_MALI_VERTEX], (unsigned long long)gives[i].frag_jc,
              (unsigned long long)asks[i].pass.after[HAKIOS_MALI_FRAGMENT], asks[i].count, i < taken ? 0 : (unsigned)r);
   pthread_mutex_unlock(&g->give_lock);
   return taken == asked;
}

static bool
hakios_give(void *impl, struct mm_pass *pass, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   const struct mm_give one = {pass, vtc_jc, frag_jc};
   unsigned given = 0;
   return hakios_give_all(impl, &one, 1, &given, seqno);
}

static bool
hakios_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   return hakios_give(impl, NULL, vtc_jc, frag_jc, seqno);
}

static int
hakios_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   struct hakios_gpu *g = impl;
   const uint64_t t0 = now_us(), us = timeout_ns / 1000 + (timeout_ns % 1000 != 0);
   struct hakios_mali_wait w = {.pass = seqno, .result = HAKIOS_MALI_LATE};
   kern_return_t r = 0;

   pthread_mutex_lock(&g->give_lock);
   const bool known = seqno != 0 && seqno <= g->given;
   pthread_mutex_unlock(&g->give_lock);
   if (!known) {
      mm_set_error("mali-metal: no pass %llu", (unsigned long long)seqno);
      return -1;
   }
   /* (a later pass's failure says nothing of this one: the kernel is asked) */
   if (__atomic_load_n(&g->shown->done, __ATOMIC_ACQUIRE) >= seqno && g->shown->failed < seqno)
      w.result = HAKIOS_MALI_DONE;
   for (uint64_t gone = 0; r == 0 && w.result == HAKIOS_MALI_LATE; gone = now_us() - t0) {
      const uint64_t left = us > gone ? us - gone : 0;
      w.microseconds = left < 1000000 ? left : 1000000;
      r = ask(g, HAKIOS_MALI_WAIT, &w, sizeof(w));
      if (left == 0)
         break;
   }
   if (r == 0 && w.result != HAKIOS_MALI_LATE && !g->gpu.sync_by_caller)
      clean(g, NULL, 0);
   const int rc = r != 0 || w.result == HAKIOS_MALI_FAILED ? -1 : w.result == HAKIOS_MALI_LATE ? 1 : 0;
   if (rc < 0)
      mm_set_error(r ? "mali-metal: waiting for pass %llu: %#x" : "mali-metal: pass %llu failed on the GPU",
                   (unsigned long long)seqno, (unsigned)r);
   pthread_mutex_lock(&g->lock);
   g->stats.waits++;
   g->stats.last_wait = rc;
   g->stats.last_wait_us = now_us() - t0;
   pthread_mutex_unlock(&g->lock);
   return rc;
}

/* ---- the device --------------------------------------------------------------------------------------------------- */

static void
hakios_stats(void *impl, struct mm_drm_stats *out)
{
   struct hakios_gpu *g = impl;
   pthread_mutex_lock(&g->lock);
   *out = g->stats;
   pthread_mutex_unlock(&g->lock);
}

static void
hakios_close(void *impl)
{
   struct hakios_gpu *g = impl;
   if (g->kernel)
      IOServiceClose(g->kernel); /* (its buffers go with it) */
   mm_order_free(g->order);
   free(g->ranges);
   free(g->surfaces);
   free(g->own);
   pthread_mutex_destroy(&g->give_lock);
   pthread_mutex_destroy(&g->lock);
   free(g);
}

static const struct mm_gpu_ops hakios_ops = {
   .bo_new = hakios_bo_new,
   .bo_import = hakios_bo_import,
   .bo_surface = hakios_bo_surface,
   .bo_free = hakios_bo_free,
   .submit = hakios_submit,
   .give = hakios_give,
   .give_all = hakios_give_all,
   .wait = hakios_wait,
   .sync = hakios_sync,
   .is_imported = hakios_is_imported,
   .stats = hakios_stats,
   .close = hakios_close,
};

struct mm_gpu *
mm_hakios_gpu_open(void)
{
   const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HakiosMali"));
   if (!service) {
      mm_set_error("mali-metal: no service HakiosMali: the kernel runs no Mali (boot-arg mali=1)");
      return NULL;
   }
   struct hakios_gpu *g = calloc(1, sizeof(*g));
   struct hakios_mali_open open = {0};
   kern_return_t r = -1;
   if (g) {
      pthread_mutex_init(&g->lock, NULL);
      pthread_mutex_init(&g->give_lock, NULL);
      g->order = mm_order_new();
      r = IOServiceOpen(service, mach_task_self(), 0, &g->kernel);
      if (r)
         g->kernel = 0;
      else
         r = ask(g, HAKIOS_MALI_OPEN, &open, sizeof(open));
   }
   IOObjectRelease(service);
   if (r || !g->order || !open.shown) {
      if (g)
         hakios_close(g);
      mm_set_error("mali-metal: HakiosMali would not open: %#x", (unsigned)r);
      return NULL;
   }
   if (PAN_ARCH != (open.info.gpu_id >> 28)) {
      hakios_close(g);
      mm_set_error("mali-metal: the GPU is 0x%08x, and this library is for generation %u", open.info.gpu_id, PAN_ARCH);
      return NULL;
   }
   g->shown = (const volatile struct hakios_mali_shown *)(uintptr_t)open.shown;
   g->coherent = open.flags & HAKIOS_MALI_COHERENT;
   g->gpu = (struct mm_gpu){
      .ops = &hakios_ops,
      .impl = g,
      /* without the revision's status (3:0): it names no other chip to Mesa, and it is in every program's key, so with
       * it a Note20 Ultra's (r0p1, status 1) found none of the programs shaders.pack holds for MM_GPU_ID */
      .gpu_id = open.info.gpu_id & ~0xfu,
      .tiler_features = open.info.tiler_features,
      .shader_present = open.info.shader_present,
      .max_threads_per_core = open.info.max_threads,
      .max_threads_per_wg = open.info.max_workgroup,
      .max_tasks_per_core = open.info.thread_features >> 24,
   };
   return &g->gpu;
}
