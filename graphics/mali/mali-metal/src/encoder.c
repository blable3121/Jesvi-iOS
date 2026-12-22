/* SPDX-License-Identifier: MIT */
/*
 * The render-pass encoder: a Metal render pass and its draws as Bifrost v6 job chains.
 *
 * Every descriptor is packed by Mesa's genxml (pan_pack and friends) and, where Mesa has a helper that PanVK's JM path
 * uses on this GPU today, by that helper: the framebuffer descriptor and its render targets by GENX(pan_emit_fb_desc)
 * (pan_fb.h, as panvk_vX_cmd_buffer.c), the texture descriptor by GENX(pan_sampled_texture_emit), job chaining by
 * pan_jc_add_job, the tile size by GENX(pan_select_fb_tile_size), the tiler hierarchy by
 * GENX(pan_select_tiler_hierarchy_mask). The draw itself follows Gallium's JM path (pan_jm.c: jm_launch_draw's
 * non-IDVS branch, a VERTEX job then a TILER job depending on it) and its varying linkage (pan_cmdstream.c).
 *
 * What the pass does with Metal's load and store actions is the whole point of a tile-based driver:
 *   MTLLoadActionClear     -> PAN_FB_LOAD_CLEAR: the tile buffer starts at the clear colour (no memory read)
 *   MTLLoadActionDontCare  -> PAN_FB_LOAD_NONE: nothing read
 *   MTLLoadActionLoad      -> PAN_FB_LOAD_IMAGE: a frame shader reads the target in (M2: needs the preload shader)
 *   MTLStoreActionStore    -> the render target writes the tile back
 *   MTLStoreActionDontCare -> no write-back at all (memoryless attachments cost no bandwidth)
 */
#ifdef __APPLE__
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "conv.h"
#include "mm_private.h"
#include "mmt_tables.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "drm-uapi/drm_fourcc.h"
#include "lib/pan_blend.h"
#include "lib/pan_earlyzs.h"
#include "lib/pan_encoder.h"
#include "lib/pan_afbc.h"
#include "lib/pan_format.h"
#include "lib/pan_mod.h"
#include "lib/pan_props.h"
#include "lib/pan_samples.h"
#include "lib/pan_shader.h"
#include "lib/pan_texture.h"
#include "util/format/u_format.h"
#include "util/hash_table.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"
#include "model/pan_model.h"

/* ---- errors -------------------------------------------------------------------------------------------------- */

static _Thread_local char mm_error[256];

const char *
mm_last_error(void)
{
   return mm_error;
}

static _Thread_local const char *mm_call;
static void (*mm_refusal)(const char *call, const char *reason);

void
mm_set_refusal_hook(void (*hook)(const char *call, const char *reason))
{
   mm_refusal = hook;
}

static void (*mm_log_hook)(const char *line);

void
mm_set_log_hook(void (*hook)(const char *line))
{
   mm_log_hook = hook;
}

static FILE *mm_vfile; /* MM_LOG_FILE (mm_switches_init) */

void
mm_log(const char *fmt, ...)
{
   char line[512];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   void (*hook)(const char *) = mm_log_hook;
   if (hook)
      hook(line);
   if (mm_vfile) /* MM_LOG_FILE: a copy, whether or not a hook took it */
      fprintf(mm_vfile, "%s\n", line);
   else if (!hook)
      fprintf(stderr, "%s\n", line);
}

void
mm_set_call(const char *call)
{
   mm_call = call;
}

void
mm_refuse_now(const char *call, const char *reason)
{
   void (*hook)(const char *, const char *) = mm_refusal;
   if (hook)
      hook(call, reason);
}

void
mm_set_error(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(mm_error, sizeof(mm_error), fmt, ap);
   va_end(ap);
   /* A refusal (something this driver does not do, as opposed to a failure such as running out of memory): the
    * frontend's hook logs it once and keeps the process on metal2vulkan from its next launch (NATIVE-METAL.md, §7). */
   static const char refused[] = "mali-metal: not supported";
   if (mm_refusal && !strncmp(mm_error, refused, sizeof(refused) - 1))
      mm_refusal(mm_call, mm_error);
   mm_call = NULL;
}

int mm_verbose;

void (*mm_cache_clean_hook)(const void *cpu, uint64_t size);

void
mm_cache_clean_invalidate(const void *cpu, uint64_t size)
{
   if (mm_cache_clean_hook) {
      mm_cache_clean_hook(cpu, size);
      return;
   }
#if defined(__aarch64__)
   /* From EL0. On iOS 27 it is not trapped: N1e measured 128 KiB in 13 us, about 10 GB/s (iOS 16.5's kernel trapped it,
    * about 0.67 us a 64-byte line, docs/metal.md). What keeps it cheap is syncing only a pass's ranges (mm_pass_uses). */
   uintptr_t a = (uintptr_t)cpu & ~(uintptr_t)63;
   const uintptr_t end = (uintptr_t)cpu + size;
   for (; a < end; a += 64)
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
   __asm__ volatile("dsb sy" ::: "memory");
#else
   (void)cpu;
   (void)size;
#endif
}

/*
 * GPU fault hunt (10 December, faults A-D on both phones): the pass's job descriptors are written through a
 * write-combined (Normal non-cacheable) mapping, and the pass goes to the GPU from another thread (the queue's submit
 * thread) after a mutex: that orders the writes for the other processors (DMB ISH), not for the GPU, which is outside
 * the inner shareable domain; the kernel's barriers run on the submitting processor, not on this one. A DSB SY here,
 * on the processor that wrote them, has every write out of its write buffers before the pass leaves it: at a pass's
 * end and at the commit. MM_NO_PASS_DSB=1 leaves it out (A/B runs: mmtest stress).
 */
void
mm_pass_barrier(void)
{
#if defined(__aarch64__)
   static int off = -1;
   int v = __atomic_load_n(&off, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *e = getenv("MM_NO_PASS_DSB");
      v = e && e[0] && e[0] != '0';
      __atomic_store_n(&off, v, __ATOMIC_RELAXED);
   }
   if (!v)
      __asm__ volatile("dsb sy" ::: "memory");
#endif
}

unsigned mm_write_barrier_mutation;
uint64_t mm_write_barriers;

/* P8: the same after memory the GPU reads was written off the encoding thread: code, texture descriptors, pipeline
 * state (the pipeline threads), XR conversions (the completion thread), buffer and texture uploads (any thread). */
void
mm_write_barrier(void)
{
   if (mm_write_barrier_mutation)
      return;
   __atomic_fetch_add(&mm_write_barriers, 1, __ATOMIC_RELAXED);
   mm_pass_barrier();
}

/* N10.2: the mapping at A, up to END: *next is where the next look starts (the mapping's end, or the next mapping's
 * start when A is in a hole); the bytes from A the processors may read there, 0 in a hole or an unreadable mapping.
 * backboardd took SIGSEGV in DC CIVAC over an imported buffer of 1.13 MiB whose owner had unmapped it (80 KiB of
 * something else was mapped at its address by then): a length is never trusted beyond what is mapped. */
static uint64_t
mm_readable_run(uintptr_t a, uintptr_t end, uintptr_t *next)
{
#if defined(__APPLE__)
   vm_address_t r = (vm_address_t)a;
   vm_size_t rs = 0;
   vm_region_basic_info_data_64_t info;
   mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
   mach_port_t obj = MACH_PORT_NULL;
   if (vm_region_64(mach_task_self(), &r, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) !=
       KERN_SUCCESS) {
      *next = end; /* nothing mapped at or after a */
      return 0;
   }
   if (obj != MACH_PORT_NULL)
      mach_port_deallocate(mach_task_self(), obj);
   if ((uintptr_t)r > a) {
      *next = (uintptr_t)r < end ? (uintptr_t)r : end;
      return 0;
   }
   const uintptr_t re = (uintptr_t)r + rs;
   *next = re > a && re < end ? re : end;
   return (info.protection & VM_PROT_READ) ? *next - a : 0;
#elif defined(__linux__)
   FILE *m = fopen("/proc/self/maps", "r");
   char line[512];
   *next = end;
   if (!m)
      return end - a; /* no way to tell: as before */
   uint64_t run = 0;
   while (fgets(line, sizeof(line), m)) {
      unsigned long lo, hi;
      char perms[8];
      if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3 || hi <= a)
         continue;
      if (lo > a) {
         *next = lo < end ? lo : end;
         break;
      }
      *next = hi < end ? hi : end;
      run = perms[0] == 'r' ? *next - a : 0;
      break;
   }
   fclose(m);
   return run;
#else
   *next = end;
   return end - a;
#endif
}

uint64_t
mm_readable_bytes(const void *cpu, uint64_t size)
{
   const uintptr_t a = (uintptr_t)cpu;
   const uintptr_t end = size > UINTPTR_MAX - a ? UINTPTR_MAX : a + size;
   uint64_t total = 0;
   for (uintptr_t at = a; at < end;) {
      uintptr_t next = end;
      const uint64_t run = mm_readable_run(at, end, &next);
      if (!run)
         break;
      total += run;
      at += run;
   }
   return total;
}

static uint64_t
mm_fnv1a(uint64_t h, const void *data, size_t len)
{
   const uint8_t *p = data;
   for (size_t i = 0; i < len; i++) {
      h ^= p[i];
      h *= 1099511628211ull;
   }
   return h;
}

/* N13: the identity of the memory under [a, end) as the regions that map it say, for the import cache (drm_bo_import):
 * runs of one VM object at consecutive offsets and one protection, each hashed as (object, offset at the run's start,
 * protection, length). Not the regions' bounds (a neighbour's mprotect splits a region without changing a page under
 * it), and not the object's reference or share counts: another process mapping the surface, or this one taking another
 * view of it, changes those every frame and made the cache miss (PR 531's key). Another object, another offset into it
 * (a remap), another protection or a hole changes the tag; a hole or an unreadable run gives 0, never a hit. */
struct mm_tag_acc {
   uint64_t h, at, end;
   uint64_t object, next, prot, start, len;
   bool run, bad;
};

static void
mm_tag_flush(struct mm_tag_acc *t)
{
   if (!t->run)
      return;
   const uint64_t rec[4] = {t->object, t->start, t->prot, t->len};
   t->h = mm_fnv1a(t->h, rec, sizeof(rec));
   t->run = false;
}

static void
mm_tag_add(struct mm_tag_acc *t, const struct mm_map_rec *r)
{
   if (t->bad || t->at >= t->end || r->hi <= t->at)
      return;
   if (r->lo > t->at || !(r->prot & 1 /* readable */)) {
      t->bad = true;
      return;
   }
   const uint64_t e = r->hi < t->end ? r->hi : t->end;
   const uint64_t off = r->offset + (t->at - r->lo);
   if (t->run && t->object == r->object && t->next == off && t->prot == r->prot) {
      t->len += e - t->at;
      t->next += e - t->at;
   } else {
      mm_tag_flush(t);
      *t = (struct mm_tag_acc){.h = t->h, .at = t->at, .end = t->end, .object = r->object, .next = off + (e - t->at),
                               .prot = r->prot, .start = off, .len = e - t->at, .run = true};
   }
   t->at = e;
}

static uint64_t
mm_tag_finish(struct mm_tag_acc *t)
{
   if (t->bad || t->at < t->end)
      return 0;
   mm_tag_flush(t);
   return t->h ? t->h : 1;
}

uint64_t
mm_mapping_tag_of(const struct mm_map_rec *recs, unsigned n, const void *cpu, uint64_t size)
{
   if (!cpu || !size)
      return 0;
   const uintptr_t a = (uintptr_t)cpu;
   struct mm_tag_acc t = {.h = 14695981039346656037ull, .at = a,
                          .end = size > UINTPTR_MAX - a ? UINTPTR_MAX : a + size};
   for (unsigned i = 0; i < n; i++)
      mm_tag_add(&t, &recs[i]);
   return mm_tag_finish(&t);
}

uint64_t
mm_mapping_tag(const void *cpu, uint64_t size)
{
   if (!cpu || !size)
      return 0;
   const uintptr_t a = (uintptr_t)cpu;
   struct mm_tag_acc t = {.h = 14695981039346656037ull, .at = a,
                          .end = size > UINTPTR_MAX - a ? UINTPTR_MAX : a + size};
#if defined(__APPLE__)
   while (t.at < t.end && !t.bad) {
      vm_address_t r = (vm_address_t)t.at;
      vm_size_t rs = 0;
      vm_region_basic_info_data_64_t basic;
      mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
      mach_port_t obj = MACH_PORT_NULL;
      if (vm_region_64(mach_task_self(), &r, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&basic, &cnt, &obj) !=
          KERN_SUCCESS)
         return 0;
      if (obj != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(), obj);
      if (!rs)
         return 0;
      vm_address_t er = r;
      vm_size_t ers = 0;
      vm_region_top_info_data_t top = {0};
      mach_msg_type_number_t ecnt = VM_REGION_TOP_INFO_COUNT;
      mach_port_t eobj = MACH_PORT_NULL;
      if (vm_region_64(mach_task_self(), &er, &ers, VM_REGION_TOP_INFO, (vm_region_info_t)&top, &ecnt, &eobj) !=
          KERN_SUCCESS || er != r)
         return 0;
      if (eobj != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(), eobj);
      const struct mm_map_rec rec = {.lo = (uint64_t)r, .hi = (uint64_t)r + rs, .object = (uint64_t)top.obj_id,
                                     .offset = (uint64_t)basic.offset, .refs = (uint64_t)top.ref_count,
                                     .share = (uint32_t)top.share_mode,
                                     .prot = (uint32_t)(((basic.protection & VM_PROT_READ) ? 1u : 0u) |
                                                        ((basic.protection & VM_PROT_WRITE) ? 2u : 0u) |
                                                        ((basic.protection & VM_PROT_EXECUTE) ? 4u : 0u))};
      const uint64_t before = t.at;
      mm_tag_add(&t, &rec);
      if (t.at == before)
         return 0;
   }
#elif defined(__linux__)
   FILE *m = fopen("/proc/self/maps", "r");
   if (!m)
      return 1;
   char line[512];
   while (t.at < t.end && !t.bad && fgets(line, sizeof(line), m)) {
      unsigned long lo = 0, hi = 0, off = 0, ino = 0;
      char perms[8] = "", dev[32] = "";
      if (sscanf(line, "%lx-%lx %7s %lx %31s %lu", &lo, &hi, perms, &off, dev, &ino) < 5 || hi <= t.at)
         continue;
      /* the object: a file's device and inode; anonymous memory 0 (its offset is its address) */
      const uint64_t object = ino ? mm_fnv1a(mm_fnv1a(14695981039346656037ull, dev, strlen(dev)), &ino, sizeof(ino))
                                  : 0;
      const struct mm_map_rec rec = {.lo = lo, .hi = hi, .object = object, .offset = off,
                                     .prot = (uint32_t)((perms[0] == 'r' ? 1u : 0u) | (perms[1] == 'w' ? 2u : 0u) |
                                                        (perms[2] == 'x' ? 4u : 0u) | (perms[3] == 's' ? 8u : 0u))};
      mm_tag_add(&t, &rec);
   }
   fclose(m);
#endif
   return mm_tag_finish(&t);
}

uint64_t
mm_cache_clean_invalidate_mapped(const void *cpu, uint64_t size, uint64_t *skipped)
{
   const uintptr_t a = (uintptr_t)cpu;
   const uintptr_t end = size > UINTPTR_MAX - a ? UINTPTR_MAX : a + size;
   uint64_t done = 0;
   for (uintptr_t at = a; at < end;) {
      uintptr_t next = end;
      const uint64_t run = mm_readable_run(at, end, &next);
      if (run)
         mm_cache_clean_invalidate((const void *)at, run);
      done += run;
      if (next <= at)
         break;
      at = next;
   }
   if (skipped)
      *skipped = (uint64_t)(end - a) - done;
   return done;
}

/* ---- the pool Mesa's pan_pool_alloc_* draw from ------------------------------------------------------------------ */

void
mm_pool_init(struct mm_pool *pool, struct mm_gpu *gpu, size_t slab, bool exec, const char *name)
{
   memset(pool, 0, sizeof(*pool));
   pan_pool_init(&pool->base, slab);
   pool->gpu = gpu;
   pool->exec = exec;
   pool->name = name;
}

/* A device's pool: allocations from any thread. N7.1's journal has backboardd making pipelines on two threads at once
 * (one a 75 ms compile while the other made seven), and textures (their descriptors are in the state pool) come from
 * others: a bump allocator without the lock hands two callers the same bytes. */
void
mm_pool_init_locked(struct mm_pool *pool, struct mm_gpu *gpu, size_t slab, bool exec, const char *name)
{
   mm_pool_init(pool, gpu, slab, exec, name);
   pthread_mutex_init(&pool->lock, NULL);
   pool->locked = true;
}

/* ---- the device's cache of pass buffers (N11) ------------------------------------------------------------------- */

#define MM_BO_CACHE_LIMIT (32ull << 20) /* bytes kept: a frame's passes on the phone use well under 4 MiB */

static void
mm_bo_cache_init(struct mm_bo_cache *c, struct mm_gpu *gpu)
{
   memset(c, 0, sizeof(*c));
   pthread_mutex_init(&c->lock, NULL);
   c->gpu = gpu;
   c->limit = MM_BO_CACHE_LIMIT;
}

unsigned mm_cache_mutation; /* 1: the ownership checks off (the twin of P3's); 2: passes leak their buffers (the leak test's) */

static unsigned
mm_owned_slot(const struct mm_bo_cache *c, uint64_t gpu)
{
   uint64_t h = gpu * 0x9e3779b97f4a7c15ull;
   return (unsigned)(h >> 32) & (c->owned_cap - 1);
}

/* c->lock held. False: a live pass owns it already. */
static bool
mm_owned_add(struct mm_bo_cache *c, uint64_t gpu)
{
   if (!gpu)
      return true;
   if (2 * (c->owned_n + 1) > c->owned_cap) {
      const unsigned cap = c->owned_cap ? 2 * c->owned_cap : 256;
      uint64_t *t = calloc(cap, sizeof(*t));
      if (!t)
         return true; /* not followed: no refusal */
      uint64_t *old = c->owned;
      const unsigned old_cap = c->owned_cap;
      c->owned = t;
      c->owned_cap = cap;
      for (unsigned i = 0; i < old_cap; i++) {
         if (!old[i])
            continue;
         unsigned j = mm_owned_slot(c, old[i]);
         while (t[j])
            j = (j + 1) & (cap - 1);
         t[j] = old[i];
      }
      free(old);
   }
   unsigned i = mm_owned_slot(c, gpu);
   while (c->owned[i]) {
      if (c->owned[i] == gpu)
         return false;
      i = (i + 1) & (c->owned_cap - 1);
   }
   c->owned[i] = gpu;
   c->owned_n++;
   return true;
}

/* c->lock held: backward-shift deletion */
static void
mm_owned_remove(struct mm_bo_cache *c, uint64_t gpu)
{
   if (!gpu || !c->owned_cap)
      return;
   const unsigned mask = c->owned_cap - 1;
   unsigned i = mm_owned_slot(c, gpu);
   while (c->owned[i] && c->owned[i] != gpu)
      i = (i + 1) & mask;
   if (!c->owned[i])
      return;
   c->owned[i] = 0;
   c->owned_n--;
   for (unsigned j = (i + 1) & mask; c->owned[j]; j = (j + 1) & mask) {
      const unsigned want = mm_owned_slot(c, c->owned[j]);
      /* move j back to i when its home is not in (i, j] cyclically */
      if ((j > i && (want <= i || want > j)) || (j < i && (want <= i && want > j))) {
         c->owned[i] = c->owned[j];
         c->owned[j] = 0;
         i = j;
      }
   }
}

static void
mm_bo_cache_finish(struct mm_bo_cache *c)
{
   for (unsigned i = 0; i < c->n; i++)
      c->gpu->ops->bo_free(c->gpu->impl, &c->bos[i]);
   free(c->bos);
   c->bos = NULL;
   c->n = c->cap = 0;
   c->bytes = 0;
   free(c->owned);
   c->owned = NULL;
   c->owned_n = c->owned_cap = 0;
   pthread_mutex_destroy(&c->lock);
}

/* A cached buffer of at least `size` bytes and at most twice that (the smallest such), or false. */
static bool
mm_bo_cache_take(struct mm_bo_cache *c, uint64_t size, bool exec, struct mm_bo *out)
{
   pthread_mutex_lock(&c->lock);
   int best = -1;
   for (unsigned i = 0; i < c->n; i++) {
      const struct mm_bo *b = &c->bos[i];
      if (b->size >= size && b->size <= 2 * size && b->exec == exec && (best < 0 || b->size < c->bos[best].size))
         best = i;
   }
   while (best >= 0) {
      *out = c->bos[best];
      c->bytes -= out->size;
      memmove(&c->bos[best], &c->bos[best + 1], (c->n - best - 1) * sizeof(*c->bos));
      c->n--;
      if (mm_cache_mutation || mm_owned_add(c, out->gpu)) {
         c->reuses++;
         break;
      }
      /* a live pass owns it: not ours to hand out (nor to free); dropped, and the search goes on */
      c->double_owned++;
      mm_log("mali-metal: pass cache: buffer 0x%llx (%llu bytes) is a live pass's already: not handed out again "
             "(%llu times)", (unsigned long long)out->gpu, (unsigned long long)out->size,
             (unsigned long long)c->double_owned);
      best = -1;
      for (unsigned i = 0; i < c->n; i++) {
         const struct mm_bo *b = &c->bos[i];
         if (b->size >= size && b->size <= 2 * size && b->exec == exec && (best < 0 || b->size < c->bos[best].size))
            best = i;
      }
   }
   pthread_mutex_unlock(&c->lock);
   return best >= 0;
}

/* A new buffer a pass owns (c->lock taken here). */
static void
mm_bo_cache_own_new(struct mm_bo_cache *c, const struct mm_bo *bo)
{
   pthread_mutex_lock(&c->lock);
   if (!mm_owned_add(c, bo->gpu) && !mm_cache_mutation) {
      c->double_owned++;
      mm_log("mali-metal: pass cache: a new buffer at 0x%llx is a live pass's already (%llu times)",
             (unsigned long long)bo->gpu, (unsigned long long)c->double_owned);
   }
   pthread_mutex_unlock(&c->lock);
}

/* A pass's buffer goes: no longer owned (c->lock taken here). */
static void
mm_bo_cache_disown(struct mm_bo_cache *c, uint64_t gpu)
{
   pthread_mutex_lock(&c->lock);
   mm_owned_remove(c, gpu);
   pthread_mutex_unlock(&c->lock);
}

/* Keeps BO for a later pass; past the limit, the oldest go back to the kernel. */
static void
mm_bo_cache_put(struct mm_bo_cache *c, struct mm_bo *bo)
{
   pthread_mutex_lock(&c->lock);
   bool kept = false;
   if (!mm_cache_mutation) {
      bool twice = false;
      for (unsigned i = 0; i < c->n && !twice; i++)
         twice = c->bos[i].gpu == bo->gpu;
      if (twice) { /* in the cache already: a second put would hand it to two passes */
         c->double_put++;
         pthread_mutex_unlock(&c->lock);
         mm_log("mali-metal: pass cache: buffer 0x%llx put back twice: the second refused (%llu times)",
                (unsigned long long)bo->gpu, (unsigned long long)c->double_put);
         memset(bo, 0, sizeof(*bo));
         return;
      }
   }
   if (bo->size <= c->limit) {
      if (c->n == c->cap) {
         const unsigned cap = c->cap ? 2 * c->cap : 32;
         struct mm_bo *bos = realloc(c->bos, cap * sizeof(*bos));
         if (bos) {
            c->bos = bos;
            c->cap = cap;
         }
      }
      if (c->n < c->cap) {
         c->bos[c->n++] = *bo;
         c->bytes += bo->size;
         kept = true;
      }
   }
   unsigned drop = 0;
   while (drop < c->n && c->bytes > c->limit)
      c->bytes -= c->bos[drop++].size;
   struct mm_bo trimmed[64];
   unsigned nt = 0;
   for (unsigned i = 0; i < drop; i++) {
      if (nt == ARRAY_SIZE(trimmed)) {
         c->gpu->ops->bo_free(c->gpu->impl, &c->bos[i]); /* rare: freed under the lock */
         continue;
      }
      trimmed[nt++] = c->bos[i];
   }
   memmove(c->bos, c->bos + drop, (c->n - drop) * sizeof(*c->bos));
   c->n -= drop;
   c->trims += drop;
   pthread_mutex_unlock(&c->lock);
   for (unsigned i = 0; i < nt; i++)
      c->gpu->ops->bo_free(c->gpu->impl, &trimmed[i]);
   if (!kept)
      c->gpu->ops->bo_free(c->gpu->impl, bo);
}

void
mm_device_bo_cache_refusals(struct mm_device *dev, uint64_t *double_owned, uint64_t *double_put)
{
   struct mm_bo_cache *c = &dev->bo_cache;
   pthread_mutex_lock(&c->lock);
   if (double_owned)
      *double_owned = c->double_owned;
   if (double_put)
      *double_put = c->double_put;
   pthread_mutex_unlock(&c->lock);
}

/* P8: gives back the oldest buffers until at most `keep` bytes stay (0: all) */
uint64_t
mm_device_bo_cache_trim_to(struct mm_device *dev, uint64_t keep, unsigned *count)
{
   struct mm_bo_cache *c = &dev->bo_cache;
   pthread_mutex_lock(&c->lock);
   unsigned n = 0;
   uint64_t bytes = 0;
   while (n < c->n && c->bytes - bytes > keep)
      bytes += c->bos[n++].size;
   struct mm_bo *gone = n ? malloc(n * sizeof(*gone)) : NULL;
   if (n && !gone) {
      pthread_mutex_unlock(&c->lock);
      if (count)
         *count = 0;
      return 0;
   }
   if (n) {
      memcpy(gone, c->bos, n * sizeof(*gone));
      memmove(c->bos, c->bos + n, (c->n - n) * sizeof(*c->bos));
   }
   c->n -= n;
   c->bytes -= bytes;
   c->trims += n;
   if (!c->n) {
      free(c->bos);
      c->bos = NULL;
      c->cap = 0;
   }
   pthread_mutex_unlock(&c->lock);
   for (unsigned i = 0; i < n; i++)
      c->gpu->ops->bo_free(c->gpu->impl, &gone[i]);
   free(gone);
   if (count)
      *count = n;
   return bytes;
}

uint64_t
mm_device_bo_cache_trim(struct mm_device *dev, unsigned *count)
{
   return mm_device_bo_cache_trim_to(dev, 0, count);
}

void
mm_device_bo_cache_put_test(struct mm_device *dev, struct mm_bo *bo)
{
   mm_bo_cache_put(&dev->bo_cache, bo);
}

bool
mm_device_bo_cache_take_test(struct mm_device *dev, uint64_t size, struct mm_bo *out)
{
   return mm_bo_cache_take(&dev->bo_cache, size, false, out);
}

void
mm_device_bo_cache_disown_test(struct mm_device *dev, uint64_t gpu)
{
   mm_bo_cache_disown(&dev->bo_cache, gpu);
}

void
mm_device_bo_cache_stats(struct mm_device *dev, struct mm_bo_cache_stats *out)
{
   struct mm_bo_cache *c = &dev->bo_cache;
   pthread_mutex_lock(&c->lock);
   *out = (struct mm_bo_cache_stats){c->creates, c->reuses, c->trims, c->bytes, c->n};
   pthread_mutex_unlock(&c->lock);
}

void
mm_device_bo_cache_limit(struct mm_device *dev, uint64_t limit)
{
   struct mm_bo_cache *c = &dev->bo_cache;
   pthread_mutex_lock(&c->lock);
   c->limit = limit;
   /* what is over the new limit goes back now */
   while (c->n && c->bytes > c->limit) {
      struct mm_bo b = c->bos[0];
      memmove(c->bos, c->bos + 1, (c->n - 1) * sizeof(*c->bos));
      c->n--;
      c->bytes -= b.size;
      c->trims++;
      c->gpu->ops->bo_free(c->gpu->impl, &b);
   }
   pthread_mutex_unlock(&c->lock);
}

static void
mm_pool_stats(struct mm_pool *pool, unsigned *bos, uint64_t *bytes)
{
   if (pool->locked)
      pthread_mutex_lock(&pool->lock);
   uint64_t b = 0;
   for (unsigned i = 0; i < pool->nr_bos; i++)
      b += pool->bos[i].size;
   if (bos)
      *bos = pool->nr_bos;
   if (bytes)
      *bytes = b;
   if (pool->locked)
      pthread_mutex_unlock(&pool->lock);
}

void
mm_device_pool_stats(struct mm_device *dev, unsigned *state_bos, uint64_t *state_bytes, unsigned *code_bos,
                     uint64_t *code_bytes)
{
   mm_pool_stats(&dev->state, state_bos, state_bytes);
   mm_pool_stats(&dev->code, code_bos, code_bytes);
}

void
mm_pool_finish(struct mm_pool *pool)
{
   for (unsigned i = 0; i < pool->nr_bos; i++) {
      if (pool->cache)
         mm_bo_cache_disown(pool->cache, pool->bos[i].gpu);
      if (pool->cache && (mm_cache_mutation & 2))
         continue; /* the leak test's twin: a pass's buffers neither kept nor given back */
      if (pool->cache && pool->recycle)
         mm_bo_cache_put(pool->cache, &pool->bos[i]);
      else
         pool->gpu->ops->bo_free(pool->gpu->impl, &pool->bos[i]);
   }
   free(pool->bos);
   pool->bos = NULL;
   pool->nr_bos = pool->cap_bos = 0;
   if (pool->locked)
      pthread_mutex_destroy(&pool->lock);
   pool->locked = false;
}

unsigned mm_zero_mutation;

/* P6: the bytes up to `end` of the pool's current buffer read zero, and the 128 after it (a record the GPU prefetches
 * past), each byte zeroed once a use of the buffer. */
static void
mm_pool_zero_to(struct mm_pool *pool, const struct mm_bo *bo, uint64_t end)
{
   end = MIN2(end + 128, bo->size);
   if (pool->zeroed_to >= end)
      return;
   memset((char *)bo->cpu + pool->zeroed_to, 0, end - pool->zeroed_to);
   pool->zeroed += end - pool->zeroed_to;
   pool->zeroed_to = end;
}

static struct pan_ptr
mm_pool_alloc_unlocked(struct mm_pool *pool, size_t sz, unsigned alignment)
{
   struct pan_ptr none = {0};

   if (alignment == 0)
      alignment = 1;
   if (pool->nr_bos) {
      struct mm_bo *bo = &pool->bos[pool->nr_bos - 1];
      /* the alignment as wide as the address: a 32-bit mask cut an address past 4 GB, and every allocation took a new
       * buffer */
      uint64_t at = ALIGN_POT(bo->gpu + pool->used, (uint64_t)alignment) - bo->gpu;
      if (at + sz <= bo->size) {
         pool->used = at + sz;
         pool->total += sz;
         mm_pool_zero_to(pool, bo, pool->used);
         return (struct pan_ptr){.cpu = (char *)bo->cpu + at, .gpu = bo->gpu + at};
      }
   }
   /* No limit but memory's: a device's pools grow for as long as the process makes pipelines and textures (a fixed 64
    * buffers of 64 KB stopped pipeline creation after about 180 of Core Animation's: an abort, not a fallback). */
   if (pool->nr_bos == pool->cap_bos) {
      const unsigned cap = pool->cap_bos ? 2 * pool->cap_bos : 16;
      struct mm_bo *bos = realloc(pool->bos, cap * sizeof(*bos));
      if (!bos) {
         mm_set_error("mali-metal: out of memory (pool %s, %u buffers)", pool->name, pool->nr_bos);
         return none;
      }
      pool->bos = bos;
      pool->cap_bos = cap;
   }
   uint64_t size = MAX2(pool->base.slab_size, ALIGN_POT(sz + alignment, 4096));
   struct mm_bo *bo = &pool->bos[pool->nr_bos];
   if (pool->cache && mm_bo_cache_take(pool->cache, size, pool->exec, bo)) {
      /* a finished pass's buffer: no kernel call; zeroed, as a new one is (some records are packed in part), but only
       * as far as it is handed out (mm_pool_zero_to): P5's flick passes use a few KiB of a 64 KiB buffer, and the
       * whole-buffer memset was the render thread's bzero */
      pool->zeroed_to = mm_zero_mutation ? bo->size : 0;
      if (mm_zero_mutation) {
         memset(bo->cpu, 0, bo->size);
         pool->zeroed += bo->size;
      }
   } else {
      pool->zeroed_to = UINT64_MAX; /* the kernel's new buffer reads zero */
      if (!pool->gpu->ops->bo_new(pool->gpu->impl, size, pool->exec, pool->name, bo))
         return none;
      if (pool->cache) {
         mm_bo_cache_own_new(pool->cache, bo);
         pthread_mutex_lock(&pool->cache->lock);
         pool->cache->creates++;
         pthread_mutex_unlock(&pool->cache->lock);
      }
   }
   pool->nr_bos++;
   /* GPU buffers are at least 64 KB aligned: the alignment holds at offset 0. */
   pool->used = sz;
   pool->total += sz;
   mm_pool_zero_to(pool, bo, pool->used);
   return (struct pan_ptr){.cpu = bo->cpu, .gpu = bo->gpu};
}

static struct pan_ptr
mm_pool_alloc(struct mm_pool *pool, size_t sz, unsigned alignment)
{
   if (!pool->locked)
      return mm_pool_alloc_unlocked(pool, sz, alignment);
   pthread_mutex_lock(&pool->lock);
   const struct pan_ptr p = mm_pool_alloc_unlocked(pool, sz, alignment);
   pthread_mutex_unlock(&pool->lock);
   return p;
}

struct mm_code {
   const void *cpu;
   uint64_t gpu;
   uint32_t size;
};

uint64_t
mm_code_upload(struct mm_device *dev, const void *data, uint32_t size)
{
   const uint64_t key = XXH64(data, size, size);
   pthread_mutex_lock(&dev->code_lock);
   struct mm_code *c = _mesa_hash_table_u64_search(dev->codes, key);
   if (c && c->size == size && !memcmp(c->cpu, data, size)) {
      dev->code_bytes_shared += size;
      pthread_mutex_unlock(&dev->code_lock);
      return c->gpu;
   }
   const struct pan_ptr p = pan_pool_alloc_aligned(&dev->code.base, size, 128);
   if (!p.cpu) {
      pthread_mutex_unlock(&dev->code_lock);
      return 0;
   }
   memcpy(p.cpu, data, size);
   mm_write_barrier(); /* P8: code is written on the pipeline threads, read by passes other threads send */
   dev->code_bytes += size;
   if (!c && (c = ralloc(dev->codes, struct mm_code))) { /* a collision keeps the first: the second is a plain copy */
      *c = (struct mm_code){.cpu = p.cpu, .gpu = p.gpu, .size = size};
      _mesa_hash_table_u64_insert(dev->codes, key, c);
   }
   pthread_mutex_unlock(&dev->code_lock);
   return p.gpu;
}

PAN_POOL_ALLOCATOR(struct mm_pool, mm_pool_alloc)

/* ---- device ---------------------------------------------------------------------------------------------------- */

/* The tiler heap: panvk's JM path gives the tiler a fixed heap BO; 16 MB is what the first G72 draw used
 * (tools/ios27/gpu/starlte-g72-tri.c, HEAP_BYTES) and what the hierarchy mask is chosen against. */
#if PAN_ARCH >= 9
/* the vertices' positions and varyings are in it too: 32 bytes and more each (16 MiB are full at half a million) */
#define MM_TILER_HEAP_BYTES (64u << 20)
#else
#define MM_TILER_HEAP_BYTES (16u << 20)
#endif

/* N10: the switches for experiments on a phone (mtl2-env lines, read at device open; none set changes nothing), and
 * where MM_VERBOSE's lines go: MM_LOG_FILE, up to MM_LOG_MAX_MB (16), else standard error (/dev/null in backboardd). */
struct mm_switches mm_sw;

FILE *
mm_verbose_out(void)
{
   return mm_vfile ? mm_vfile : stderr;
}

uint32_t
mm_switch_pass_limit(void)
{
   return mm_sw.pass_limit ? mm_sw.pass_limit : UINT32_MAX;
}

unsigned
mm_switch_hang_reports(void)
{
   return mm_sw.hang_reports ? mm_sw.hang_reports : 1;
}

/* After a pass's verbose lines: past the cap the file stops growing and MM_VERBOSE turns off. */
void
mm_verbose_check(void)
{
   if (mm_vfile && mm_verbose && ftell(mm_vfile) > (long)mm_sw.log_max_bytes) {
      mm_verbose = 0;
      mm_log("mali-metal: switch: MM_LOG_FILE reached MM_LOG_MAX_MB (%u MiB): verbose lines stop",
             (unsigned)(mm_sw.log_max_bytes >> 20));
   }
}

unsigned
mm_env_uint(const char *name, unsigned dflt, unsigned max)
{
   const char *v = getenv(name);
   if (!v || !*v)
      return dflt;
   char *end;
   const unsigned long n = strtoul(v, &end, 10);
   return *end || n > max ? dflt : (unsigned)n;
}

unsigned mm_off;

void
mm_off_ask(void)
{
   static int live = -1;
   if (live < 0) {
      mm_off = mm_env_uint("MM_OFF", 0, UINT32_MAX - 1);
      live = (int)mm_env_uint("MM_LIVE", 0, 1);
   }
#ifdef __APPLE__
   unsigned now;
   size_t size = sizeof(now);
   if (live && !sysctlbyname("kern.hakios.mali_off", &now, &size, NULL, 0) && now != mm_off) {
      mm_log("mali-metal: shortcuts off: %#x", now);
      mm_off = now;
   }
#endif
}

static void
mm_switches_init(void)
{
   if (mm_vfile)
      fclose(mm_vfile);
   mm_vfile = NULL;
   memset(&mm_sw, 0, sizeof(mm_sw));
   if (getenv("MM_VERBOSE") && getenv("MM_VERBOSE")[0] == '1')
      mm_verbose = 1;
   mm_sw.log_max_bytes = (uint64_t)mm_env_uint("MM_LOG_MAX_MB", 16, 4096) << 20;
   const char *file = getenv("MM_LOG_FILE");
   if (file && *file) { /* MM_VERBOSE's lines, if it is on, and the report of a hung job (mm_log) */
      mm_vfile = fopen(file, "a");
      if (mm_vfile)
         setvbuf(mm_vfile, NULL, _IOLBF, 0);
      mm_log("mali-metal: switch: mali-metal's lines (the hang report, MM_VERBOSE's) also to %s%s%s", file, mm_vfile ? "" : ": cannot open it: ",
             mm_vfile ? "" : strerror(errno));
   }
   const char *skip = getenv("MM_SKIP_PIPELINES");
   if (skip && *skip)
      snprintf(mm_sw.skip_pipelines, sizeof(mm_sw.skip_pipelines), "%s", skip);
   mm_sw.draw_limit = mm_env_uint("MM_DRAW_LIMIT", UINT32_MAX, UINT32_MAX);
   mm_sw.pass_limit = mm_env_uint("MM_PASS_LIMIT", UINT32_MAX, UINT32_MAX);
   mm_sw.skip_instanced = mm_env_uint("MM_SKIP_INSTANCED", 0, 1);
   mm_sw.skip_indexed = mm_env_uint("MM_SKIP_INDEXED", 0, 1);
   mm_sw.skip_blend_shaders = mm_env_uint("MM_SKIP_BLEND_SHADERS", 0, 1);
   mm_sw.skip_textured = mm_env_uint("MM_SKIP_TEXTURED", 0, 1);
   mm_sw.no_tiler = mm_env_uint("MM_NO_TILER", 0, 1);
   mm_sw.tiler_heap_bytes = mm_env_uint("MM_TILER_HEAP_MB", MM_TILER_HEAP_BYTES >> 20, 256) << 20;
   if (!mm_sw.tiler_heap_bytes)
      mm_sw.tiler_heap_bytes = MM_TILER_HEAP_BYTES;
   mm_sw.hang_reports = mm_env_uint("MM_HANG_REPORTS", 1, 1000);
   mm_sw.lazy_heap = mm_env_uint("MM_LAZY_HEAP", 0, 1);
   if (mm_sw.lazy_heap)
      mm_log("mali-metal: switch: MM_LAZY_HEAP=1: the tiler heap (%u MiB) is made at a device's first render pass, not "
             "when it opens", (unsigned)(mm_sw.tiler_heap_bytes >> 20));
   mm_sw.idle_heap = mm_env_uint("MM_IDLE_HEAP", 0, 1);
   if (mm_sw.idle_heap)
      mm_log("mali-metal: switch: MM_IDLE_HEAP=1: the tiler heap is given back when the process has not drawn for the "
             "deep-idle time, at memory pressure and when it enters the background; the next render pass makes it again");
   mm_sw.depth = mm_env_uint("MM_DEPTH", 0, 1);
   if (mm_sw.depth)
      mm_log("mali-metal: switch: MM_DEPTH=1: depth and stencil attachments (Depth16Unorm, Depth32Float, Stencil8)");
   mm_sw.msaa = mm_env_uint("MM_MSAA", 0, 1);
   if (mm_sw.msaa)
      mm_log("mali-metal: switch: MM_MSAA=1: 4 samples a pixel, resolved at the store (MultisampleResolve)");
   mm_sw.visible = mm_env_uint("MM_VISIBLE", 0, 1);
   if (mm_sw.visible)
      mm_log("mali-metal: switch: MM_VISIBLE=1: visible functions are held, and kernels write textures (attribute "
             "images)");
   mm_sw.any = mm_sw.skip_pipelines[0] || mm_sw.draw_limit != UINT32_MAX || mm_sw.pass_limit != UINT32_MAX ||
               mm_sw.skip_instanced || mm_sw.skip_indexed || mm_sw.skip_blend_shaders || mm_sw.skip_textured ||
               mm_sw.no_tiler;
   if (mm_sw.any || mm_sw.tiler_heap_bytes != MM_TILER_HEAP_BYTES || mm_sw.hang_reports != 1)
      mm_log("mali-metal: switch: experiments on: skip pipelines \"%s\", draw limit %d, pass limit %d, skip instanced %u "
             "indexed %u blend shaders %u textured %u, no tiler jobs %u, tiler heap %u MiB, hang reports %u",
             mm_sw.skip_pipelines, (int)mm_sw.draw_limit, (int)mm_sw.pass_limit, mm_sw.skip_instanced,
             mm_sw.skip_indexed, mm_sw.skip_blend_shaders, mm_sw.skip_textured, mm_sw.no_tiler,
             (unsigned)(mm_sw.tiler_heap_bytes >> 20), mm_sw.hang_reports);
}

void
mm_switches_reread(void)
{
   mm_switches_init();
}

static void
mm_switches_read(void)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;
   pthread_once(&once, mm_switches_init);
}

bool
mm_switch_depth(void)
{
   mm_switches_read();
   return mm_sw.depth != 0;
}

bool
mm_switch_visible(void)
{
   mm_switches_read();
   return mm_sw.visible != 0;
}

bool
mm_switch_msaa(void)
{
   mm_switches_read();
   return mm_sw.msaa != 0;
}

struct mm_device *
mm_device_new(struct mm_gpu *gpu)
{
   struct mm_device *dev = calloc(1, sizeof(*dev));
   if (!dev) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   dev->gpu = gpu;
   mm_switches_read();
   /* Mesa's table has the generation's small part, the G57 (9.0.1), and not the G77 (9.0.0): the same shader core
    * design and tile buffer. The compiler is told the chip's own number. */
   const bool g77 = pan_prod_id(gpu->gpu_id) == PAN_PROD_ID(9, 0, 0);
   dev->model = pan_get_model(g77 ? MM_G57_GPU_ID : gpu->gpu_id, 0);
   if (!dev->model || pan_arch(gpu->gpu_id) != PAN_ARCH) {
      mm_set_error("mali-metal: GPU 0x%llx is not a %s GPU Mesa knows", (unsigned long long)gpu->gpu_id,
                   PAN_ARCH >= 9 ? "Valhall v9" : "Bifrost v6");
      free(dev);
      return NULL;
   }
   /* Mesa's GLSL type cache, for as long as the device can compile: Bifrost's own passes build GLSL types
    * (nir_lower_scratch_to_var in bifrost_postprocess_nir makes array types for a shader's private arrays), and without
    * the cache that is a NULL dereference -- N5's backboardd, SIGSEGV at 4 in linear_zalloc_child. PanVK holds it from
    * vk_instance; this is the same reference count, so metal2vulkan in the same process shares it. */
   glsl_type_singleton_init_or_ref();
   dev->glsl_types = true;
   /* As pan_query_tiler_features(): bits 8..11 of TILER_FEATURES are the hierarchy's maximum levels. */
   dev->tiler_max_levels = (gpu->tiler_features >> 8) & 0xf;
   mm_pool_init_locked(&dev->state, gpu, 64 * 1024, false, "mm-state");
   mm_pool_init_locked(&dev->code, gpu, 64 * 1024, true, "mm-code");
   mm_bo_cache_init(&dev->bo_cache, gpu);
   pthread_mutex_init(&dev->tables_lock, NULL);
   pthread_mutex_init(&dev->code_lock, NULL);
   pthread_mutex_init(&dev->heap_lock, NULL);
   dev->locks = true;
   if (!(dev->codes = _mesa_hash_table_u64_create(NULL))) {
      mm_set_error("mali-metal: out of memory");
      mm_device_destroy(dev);
      return NULL;
   }

   /* MM_LAZY_HEAP=1: a device that never begins a render pass (a framework that only asks for one, a compute-only
    * client) holds no tiler heap: the 16 MiB are wired kernel memory from the moment they are made. */
   dev->heap_lazy = mm_sw.lazy_heap != 0;
   if ((!dev->heap_lazy || mm_lazy_heap_mutation == 1) && !mm_device_heap_ensure(dev)) {
      mm_device_destroy(dev);
      return NULL;
   }
   return dev;
}

unsigned mm_lazy_heap_mutation;

/* The tiler heap and the sample positions, made when absent (heap_lock held): at device open, or (MM_LAZY_HEAP=1) by
 * the first render pass, or by the first pass after the heap was given back (MM_IDLE_HEAP=1). */
static bool
mm_device_heap_ensure_locked(struct mm_device *dev, bool *made)
{
   struct mm_gpu *gpu = dev->gpu;
   *made = false;
   if (dev->tiler_heap.size && mm_lazy_heap_mutation != 2)
      return true;
   struct mm_bo heap = {0}, positions = {0};
   if (!gpu->ops->bo_new(gpu->impl, mm_sw.tiler_heap_bytes, false, "mm-tiler-heap", &heap))
      return false;
   if (!dev->sample_positions.size &&
       !gpu->ops->bo_new(gpu->impl, pan_sample_positions_buffer_size(), false, "mm-sample-positions", &positions)) {
      gpu->ops->bo_free(gpu->impl, &heap);
      return false;
   }
   if (positions.size) {
      pan_upload_sample_positions(positions.cpu);
      dev->sample_positions = positions;
   }
   dev->tiler_heap = heap; /* mutation 2 (a heap a pass, the check gone) leaks the one before: the test's twin */
   dev->heap_makes++;
   *made = true;
   return true;
}

static void
mm_device_heap_made_log(const struct mm_device *dev, unsigned makes)
{
   if (makes > 1 && mm_lazy_heap_mutation != 2)
      mm_log("mali-metal: tiler heap: %u MiB made again (it was given back: MM_IDLE_HEAP=1)",
             (unsigned)(mm_sw.tiler_heap_bytes >> 20));
   else if (dev->heap_lazy)
      mm_log("mali-metal: tiler heap: %u MiB made at the first render pass (MM_LAZY_HEAP=1)",
             (unsigned)(mm_sw.tiler_heap_bytes >> 20));
}

/* False with mm_set_error's caller to say why when the GPU has no memory for them; the next pass tries again. */
bool
mm_device_heap_ensure(struct mm_device *dev)
{
   bool made = false;
   pthread_mutex_lock(&dev->heap_lock);
   const bool ok = mm_device_heap_ensure_locked(dev, &made);
   const unsigned makes = dev->heap_makes;
   pthread_mutex_unlock(&dev->heap_lock);
   if (made)
      mm_device_heap_made_log(dev, makes);
   return ok;
}

unsigned mm_idle_heap_mutation;

/* A render pass begins: the heap made if it is not there, and held until mm_device_heap_drop (the pass's descriptors
 * name its address). A give-back that was waiting for the passes alive is called off: the process is drawing. */
static bool
mm_device_heap_hold(struct mm_device *dev)
{
   bool made = false;
   pthread_mutex_lock(&dev->heap_lock);
   const bool ok = mm_device_heap_ensure_locked(dev, &made);
   if (ok) {
      dev->heap_users++;
      dev->heap_release_wanted = false;
   }
   const unsigned makes = dev->heap_makes;
   pthread_mutex_unlock(&dev->heap_lock);
   if (made)
      mm_device_heap_made_log(dev, makes);
   return ok;
}

/* heap_lock held: the heap freed when no pass holds it (mm_idle_heap_mutation 1: whoever holds it). */
static uint64_t
mm_device_heap_release_locked(struct mm_device *dev, struct mm_bo *gone)
{
   if (!dev->tiler_heap.size)
      return 0;
   if (dev->heap_users && mm_idle_heap_mutation != 1) {
      dev->heap_release_wanted = true;
      return 0;
   }
   *gone = dev->tiler_heap;
   dev->tiler_heap = (struct mm_bo){0};
   dev->heap_releases++;
   dev->heap_release_wanted = false;
   return gone->size;
}

unsigned mm_heap_mark_mutation;

/* USED: the bytes of the heap the pass's tiler wrote (0: not known, or the pass did not complete) */
static void
mm_device_heap_drop(struct mm_device *dev, uint64_t used)
{
   struct mm_bo gone = {0};
   pthread_mutex_lock(&dev->heap_lock);
   if (dev->heap_users)
      dev->heap_users--;
   if (used) {
      dev->heap_measured++;
      dev->heap_last = used;
      /* mm_heap_mark_mutation 1: the last pass's instead of the most */
      if (used > dev->heap_high || mm_heap_mark_mutation == 1)
         dev->heap_high = used;
   }
   /* mm_idle_heap_mutation 2: a give-back that had to wait is forgotten */
   const uint64_t bytes = dev->heap_release_wanted && !dev->heap_users && mm_idle_heap_mutation != 2
                             ? mm_device_heap_release_locked(dev, &gone)
                             : 0;
   pthread_mutex_unlock(&dev->heap_lock);
   if (bytes) {
      dev->gpu->ops->bo_free(dev->gpu->impl, &gone);
      mm_log("mali-metal: tiler heap: %u MiB given back (the last pass that used it ended); the next render pass makes "
             "it again", (unsigned)(bytes >> 20));
   }
}

/* The tiler heap given back to the GPU's memory: now when no render pass is alive, else when the last one ends (unless
 * a pass begins first). The bytes freed now. The sample positions (1 KiB) stay. The next render pass makes a heap. */
uint64_t
mm_device_heap_release(struct mm_device *dev)
{
   struct mm_bo gone = {0};
   pthread_mutex_lock(&dev->heap_lock);
   const uint64_t bytes = mm_device_heap_release_locked(dev, &gone);
   pthread_mutex_unlock(&dev->heap_lock);
   if (bytes)
      dev->gpu->ops->bo_free(dev->gpu->impl, &gone);
   return bytes;
}

void
mm_device_heap_stats(struct mm_device *dev, struct mm_heap_stats *out)
{
   pthread_mutex_lock(&dev->heap_lock);
   *out = (struct mm_heap_stats){.bytes = dev->tiler_heap.size, .positions_bytes = dev->sample_positions.size,
                                 .makes = dev->heap_makes, .lazy = dev->heap_lazy, .users = dev->heap_users,
                                 .releases = dev->heap_releases, .release_wanted = dev->heap_release_wanted,
                                 .high_water = dev->heap_high, .last_used = dev->heap_last,
                                 .measured = dev->heap_measured};
   pthread_mutex_unlock(&dev->heap_lock);
}

/* One line for the log: how much of the heap the passes used. False (and nothing written) before any pass was read. */
bool
mm_device_heap_line(struct mm_device *dev, char *out, size_t size)
{
   struct mm_heap_stats hs;
   mm_device_heap_stats(dev, &hs);
   if (!hs.measured)
      return false;
   snprintf(out, size, "mali-metal: tiler heap: high-water %llu KiB of %u MiB (the last pass %llu KiB; %llu passes read; "
            "made %u times, given back %u)", (unsigned long long)((hs.high_water + 1023) >> 10),
            (unsigned)(mm_sw.tiler_heap_bytes >> 20), (unsigned long long)((hs.last_used + 1023) >> 10),
            (unsigned long long)hs.measured, hs.makes, hs.releases);
   return true;
}

void
mm_device_shader_stats(const struct mm_device *dev, unsigned *compiles, unsigned *hits, unsigned *stores)
{
   *compiles = dev->air_compiles;
   *hits = dev->cache_hits;
   *stores = dev->cache_stores;
}

void
mm_device_destroy(struct mm_device *dev)
{
   if (!dev)
      return;
   mm_pool_finish(&dev->state);
   mm_pool_finish(&dev->code);
   if (dev->locks)
      mm_bo_cache_finish(&dev->bo_cache);
   _mesa_hash_table_u64_destroy(dev->codes);
   for (unsigned i = 0; i < dev->frame_shader_count; i++)
      free(dev->frame_shaders[i]);
   free(dev->frame_shaders);
   free(dev->blend_shaders);
   free(dev->payload_free);
   if (dev->locks) {
      pthread_mutex_destroy(&dev->tables_lock);
      pthread_mutex_destroy(&dev->code_lock);
      pthread_mutex_destroy(&dev->heap_lock);
   }
   if (dev->glsl_types)
      glsl_type_singleton_decref();
   if (dev->tiler_heap.size)
      dev->gpu->ops->bo_free(dev->gpu->impl, &dev->tiler_heap);
   if (dev->sample_positions.size)
      dev->gpu->ops->bo_free(dev->gpu->impl, &dev->sample_positions);
   free(dev);
}

struct mm_gpu *
mm_device_gpu(struct mm_device *dev)
{
   return dev->gpu;
}

/* ---- images ---------------------------------------------------------------------------------------------------- */

/* The pipe format of a Metal pixel format the images take, or NONE with the refusal set. */
static enum pipe_format
mm_image_format(uint64_t mtl_format)
{
   enum pipe_format format = mm_texture_pipe_format(mtl_format);
   if (format == PIPE_FORMAT_NONE)
      mm_set_error("mali-metal: not supported: MTLPixelFormat %llu (M2: uncompressed one-plane colour formats; "
                   "N11: 2D ASTC)", (unsigned long long)mtl_format);
   return format;
}

/* A linear image's props and layout. An explicit row pitch (an IOSurface, a buffer's bytes) is one level of a 1D or
 * 2D image, the layout an imported image has (what pan_image_layout_init gives a linear image with wsi_row_pitch_B
 * set); a row pitch of 0 is Mesa's own layout of the levels (pan_image_layout_init, no constraints: each level's rows
 * aligned as the format needs, each level at a 64-byte boundary after the one before), the textures of levels the
 * driver allocates. A 3D image (depth z slices) is always Mesa's layout: each level's slices surface_stride_B apart,
 * as PanVK lays out a linear VK_IMAGE_TYPE_3D image. Metal's 3D limit is 2048 a side. */
static bool
mm_image_layout(struct pan_image *image, struct pan_image_plane *plane, enum pipe_format format,
                enum mali_texture_dimension dim, uint32_t width, uint32_t height, uint32_t depth, unsigned levels,
                uint32_t row_pitch, unsigned layers, unsigned samples)
{
   /* bytes of a texel block: one pixel, or one compressed block (ASTC: 16), whose rows of blocks are a row here */
   const unsigned bpp = util_format_get_blocksize(format);
   const bool compressed = util_format_is_compressed(format);
   const unsigned row_align = pan_linear_or_tiled_row_align_req(PAN_ARCH, format, 0);
   const bool three_d = dim == MALI_TEXTURE_DIMENSION_3D;
   /* a cube: six square faces as array layers, in Mesa's layout only (v6's TEXTURE takes the faces as surfaces of
    * one array stride each: pan_emit_iview_texture_payload) */
   const bool cube = dim == MALI_TEXTURE_DIMENSION_CUBE;
   const unsigned max_levels = util_logbase2(MAX3(width, height, three_d ? depth : 1)) + 1;
   if (width == 0 || height == 0 || width > 8192 || height > 8192 || levels == 0 || levels > max_levels ||
       (samples != 1 && !(samples == 4 && dim == MALI_TEXTURE_DIMENSION_2D && levels == 1 && layers == 1 &&
                          depth == 1 && !row_pitch && !compressed)) ||
       (cube && (width != height || row_pitch)) || layers == 0 || layers > 2048 ||
       (layers > 1 && (dim != MALI_TEXTURE_DIMENSION_2D || row_pitch)) ||
       (dim == MALI_TEXTURE_DIMENSION_1D && height != 1) || depth == 0 || (!three_d && depth != 1) ||
       (three_d && (row_pitch || width > 2048 || height > 2048 || depth > 2048)) ||
       (compressed && dim != MALI_TEXTURE_DIMENSION_2D) ||
       (row_pitch && (levels > 1 || row_pitch < util_format_get_nblocksx(format, width) * bpp ||
                      row_pitch % row_align != 0 || row_pitch % bpp != 0))) {
      mm_set_error("mali-metal: a %ux%ux%u linear image of %u levels, %u samples, %u bytes a row, is not one the GPU "
                   "takes", width, height, depth, levels, samples, row_pitch);
      return false;
   }
   *image = (struct pan_image){
      .props =
         {
            .modifier = DRM_FORMAT_MOD_LINEAR,
            .format = format,
            .extent_px = {.width = width, .height = height, .depth = depth},
            .nr_samples = samples,
            .dim = dim,
            .nr_slices = levels,
            .array_size = cube ? 6 : layers, /* a 2D array (MTLTextureType2DArray): its slices, Mesa's layers */
         },
      .mod_handler = GENX(pan_mod_get_handler)(DRM_FORMAT_MOD_LINEAR),
   };
   *plane = (struct pan_image_plane){0};
   image->planes[0] = plane;
   if (!row_pitch) {
      if (!pan_image_layout_init(PAN_ARCH, image, 0, NULL)) {
         mm_set_error("mali-metal: no linear layout for a %ux%u image of %u levels", width, height, levels);
         return false;
      }
      return true;
   }
   const uint64_t surface = (uint64_t)row_pitch * util_format_get_nblocksy(format, height); /* rows of blocks */
   plane->layout.slices[0].offset_B = 0;
   plane->layout.slices[0].size_B = surface;
   plane->layout.slices[0].tiled_or_linear.row_stride_B = row_pitch;
   plane->layout.slices[0].tiled_or_linear.surface_stride_B = surface;
   plane->layout.data_size_B = surface;
   plane->layout.array_stride_B = surface;
   return true;
}


/* What a texture size query reads for a bound texture (MM_KT_TEXTURES): the view's level 0 width and height, its depth
 * (3D) or layer count, and its level count -- the fields PanVK's v6 load_tex_size and load_tex_levels decode from the
 * TEXTURE descriptor (stored minus one there; plain here). */
void
mm_texture_size_entry(const struct mm_image *img, uint32_t out[4])
{
   const struct pan_image_view *v = &img->view;
   const struct pan_image_props *p = &img->image.props;
   const unsigned l = v->first_level;
   out[0] = MAX2(p->extent_px.width >> l, 1u);
   out[1] = MAX2(p->extent_px.height >> l, 1u);
   out[2] = v->dim == MALI_TEXTURE_DIMENSION_3D ? MAX2(p->extent_px.depth >> l, 1u)
                                                 : v->last_layer_or_z_slice - v->first_layer_or_z_slice + 1;
   out[3] = v->last_level - v->first_level + 1;
}

uint64_t
mm_image_size(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (format == PIPE_FORMAT_NONE ||
       !mm_image_layout(&image, &plane, format, MALI_TEXTURE_DIMENSION_2D, width, height, 1, levels, 0, 1, 1))
      return 0;
   return plane.layout.data_size_B;
}

uint64_t
mm_image_size_3d(uint64_t mtl_format, uint32_t width, uint32_t height, uint32_t depth, unsigned levels)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (format == PIPE_FORMAT_NONE ||
       !mm_image_layout(&image, &plane, format, MALI_TEXTURE_DIMENSION_3D, width, height, depth, levels, 0, 1, 1))
      return 0;
   return plane.layout.data_size_B;
}

/* The texture descriptor of the image's view, packed once: a draw copies its 32 bytes into the draw's texture table. */
static bool
mm_image_emit(struct mm_image *img)
{
   struct mm_device *dev = img->dev;
   const uint32_t size = GENX(pan_texture_estimate_payload_size)(&img->view);
   const uint32_t align = GENX(pan_texture_get_payload_alignment)(&img->view);
   struct pan_ptr payload = {0};
   if (!(mm_cache_mutation & 4)) { /* P3: a destroyed image's payload of this size (the twin: none) */
      pthread_mutex_lock(&dev->code_lock);
      for (unsigned i = dev->nr_payload_free; i-- > 0;) {
         const struct mm_payload_free *f = &dev->payload_free[i];
         if (f->size == size && f->align == align) {
            payload = (struct pan_ptr){.cpu = f->cpu, .gpu = f->gpu};
            dev->payload_free[i] = dev->payload_free[--dev->nr_payload_free];
            dev->payload_reuses++;
            break;
         }
      }
      pthread_mutex_unlock(&dev->code_lock);
   }
   if (!payload.cpu)
      payload = pan_pool_alloc_aligned(&dev->state.base, size, align);
   if (!payload.cpu)
      return false;
   memset(payload.cpu, 0, size);
   struct pan_image_view view = img->view;
   if (PAN_ARCH >= 9 && util_format_is_depth_or_stencil(view.format)) {
      /* v9's depth formats read (d, 0, 0, 0); Metal's missing channels are (0, 0, 1) */
      static const unsigned char metal[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1};
      util_format_compose_swizzles(metal, img->view.swizzle, view.swizzle);
   }
   GENX(pan_sampled_texture_emit)(&view, &img->texture, &payload);
   mm_write_barrier(); /* P8: the descriptors out to the GPU before another thread's pass reads them */
   img->payload = payload.gpu;
   img->payload_cpu = payload.cpu;
   img->payload_size = size;
   img->payload_align = align;
   return true;
}

/* P3: an image's payload kept for the next image of its size (images go once the GPU is done with them: a command
 * buffer holds its textures until it completes, as it holds their memory, which goes to the resource cache) */
static void
mm_image_payload_free(struct mm_image *img)
{
   struct mm_device *dev = img->dev;
   if (!img->payload_cpu || !dev)
      return;
   pthread_mutex_lock(&dev->code_lock);
   if (dev->nr_payload_free == dev->cap_payload_free && dev->cap_payload_free < 16384) {
      const unsigned cap = dev->cap_payload_free ? 2 * dev->cap_payload_free : 64;
      struct mm_payload_free *n = realloc(dev->payload_free, cap * sizeof(*n));
      if (n) {
         dev->payload_free = n;
         dev->cap_payload_free = cap;
      }
   }
   if (dev->nr_payload_free < dev->cap_payload_free)
      dev->payload_free[dev->nr_payload_free++] =
         (struct mm_payload_free){img->payload, img->payload_cpu, img->payload_size, img->payload_align};
   pthread_mutex_unlock(&dev->code_lock);
}

void
mm_device_payload_stats(struct mm_device *dev, unsigned *free_count, uint64_t *reuses)
{
   pthread_mutex_lock(&dev->code_lock);
   if (free_count)
      *free_count = dev->nr_payload_free;
   if (reuses)
      *reuses = dev->payload_reuses;
   pthread_mutex_unlock(&dev->code_lock);
}

/* dim: 2D, 1D (MTLTextureType1D: a row, height 1) as PanVK makes a VK_IMAGE_TYPE_1D image and its 1D view -- a 1D
 * descriptor for the shader's 1D sample (one coordinate), the same linear layout as a 2D image one row high -- or 3D
 * (MTLTextureType3D: QuartzCore's colour cubes), its view every z slice, as PanVK's VK_IMAGE_VIEW_TYPE_3D. */
static struct mm_image *
mm_image_create(struct mm_device *dev, uint64_t mtl_format, enum mali_texture_dimension dim, uint32_t width,
                uint32_t height, uint32_t depth, unsigned levels, uint64_t gpu_base, uint32_t row_pitch,
                unsigned layers, unsigned samples)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   if (format == PIPE_FORMAT_NONE)
      return NULL;
   if (gpu_base % 64 != 0) {
      mm_set_error("mali-metal: a linear image at 0x%llx is not one the GPU takes", (unsigned long long)gpu_base);
      return NULL;
   }
   struct mm_image *img = calloc(1, sizeof(*img));
   if (!img) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   if (!mm_image_layout(&img->image, &img->plane, format, dim, width, height, depth, levels, row_pitch, layers,
                        samples)) {
      free(img);
      return NULL;
   }
   img->dev = dev;
   img->memoryless = gpu_base == 0; /* the tile buffer only: a target never loaded, stored or sampled */
   img->plane.base = gpu_base;
   img->view = (struct pan_image_view){
      .format = format,
      .dim = dim,
      .first_level = 0,
      .last_level = levels - 1,
      .first_layer_or_z_slice = 0,
      .last_layer_or_z_slice = dim == MALI_TEXTURE_DIMENSION_3D ? depth - 1 /* PanVK's 3D view; v6's TEXTURE takes
                                                                              * the depth from the image */
                               : dim == MALI_TEXTURE_DIMENSION_CUBE ? 5 /* the six faces: one cube */
                                                                    : layers - 1, /* a 2D array: every layer */
      .swizzle = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
      .planes = {{.image = &img->image, .plane_idx = 0}},
      .nr_samples = samples,
      .astc.hdr = util_format_is_astc_hdr(format), /* as PanVK's image view sets it */
   };
   if (!mm_image_emit(img)) {
      free(img);
      return NULL;
   }
   return img;
}

struct mm_image *
mm_image_new_dim(struct mm_device *dev, uint64_t mtl_format, bool one_d, uint32_t width, uint32_t height,
                 unsigned levels, uint64_t gpu_base, uint32_t row_pitch)
{
   return mm_image_create(dev, mtl_format, one_d ? MALI_TEXTURE_DIMENSION_1D : MALI_TEXTURE_DIMENSION_2D, width,
                          height, 1, levels, gpu_base, row_pitch, 1, 1);
}

struct mm_image *
mm_image_new_3d(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, uint32_t depth,
                unsigned levels, uint64_t gpu_base)
{
   return mm_image_create(dev, mtl_format, MALI_TEXTURE_DIMENSION_3D, width, height, depth, levels, gpu_base, 0, 1, 1);
}

struct mm_image *
mm_image_new_cube(struct mm_device *dev, uint64_t mtl_format, uint32_t size, unsigned levels, uint64_t gpu_base)
{
   return mm_image_create(dev, mtl_format, MALI_TEXTURE_DIMENSION_CUBE, size, size, 1, levels, gpu_base, 0, 1, 1);
}

/* A 2D array (MTLTextureType2DArray: Spotlight's 360x360 RGBA16Float one): `layers` 2D images in Mesa's linear layout,
 * each a whole chain of levels, mm_image_face_stride bytes apart, as PanVK lays out a VK_IMAGE_VIEW_TYPE_2D_ARRAY image;
 * its view is every layer (a 2D descriptor of array_size layers, which the shader's array index selects). */
struct mm_image *
mm_image_new_array(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, unsigned layers,
                   unsigned levels, uint64_t gpu_base)
{
   return mm_image_create(dev, mtl_format, MALI_TEXTURE_DIMENSION_2D, width, height, 1, levels, gpu_base, 0, layers, 1);
}

struct mm_image *
mm_image_new_msaa(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, unsigned samples,
                  uint64_t gpu_base)
{
   return mm_image_create(dev, mtl_format, MALI_TEXTURE_DIMENSION_2D, width, height, 1, 1, gpu_base, 0, 1, samples);
}

uint64_t
mm_image_size_msaa(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned samples)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (format == PIPE_FORMAT_NONE ||
       !mm_image_layout(&image, &plane, format, MALI_TEXTURE_DIMENSION_2D, width, height, 1, 1, 0, 1, samples))
      return 0;
   return plane.layout.data_size_B;
}

uint64_t
mm_image_size_array(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned layers, unsigned levels)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (format == PIPE_FORMAT_NONE ||
       !mm_image_layout(&image, &plane, format, MALI_TEXTURE_DIMENSION_2D, width, height, 1, levels, 0, layers, 1))
      return 0;
   return plane.layout.data_size_B;
}

unsigned
mm_image_layers(const struct mm_image *img)
{
   return img->image.props.array_size;
}

/* Where a view's first layer starts: a layer view's (mm_image_new_layer_view) layer, array strides from the image's */
uint64_t
mm_image_layer_offset(const struct mm_image *img)
{
   return img->view.dim == MALI_TEXTURE_DIMENSION_3D || img->image.props.array_size < 2
             ? 0
             : (uint64_t)img->view.first_layer_or_z_slice * img->plane.layout.array_stride_B;
}

/* One layer (a cube's face, an array's slice) of one level of an image, as a 2D view: a render pass's target there
 * (pan_fb_store_iview takes the view's layer) or a 2D texture view of the slice, as PanVK's 2D view of one layer. */
struct mm_image *
mm_image_new_layer_view(const struct mm_image *of, unsigned layer, unsigned level)
{
   const unsigned levels = of->view.last_level - of->view.first_level + 1;
   const unsigned layers = of->view.last_layer_or_z_slice - of->view.first_layer_or_z_slice + 1;
   if (of->view.dim == MALI_TEXTURE_DIMENSION_3D || layer >= layers || level >= levels) {
      mm_set_error("mali-metal: a view of layer %u, level %u of an image of %u layers and %u levels", layer, level,
                   layers, levels);
      return NULL;
   }
   struct mm_image *img = malloc(sizeof(*img));
   if (!img) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   *img = *of;
   img->image.planes[0] = &img->plane;
   img->view.planes[0].image = &img->image;
   img->view.dim = MALI_TEXTURE_DIMENSION_2D;
   img->view.first_level = img->view.last_level = of->view.first_level + level;
   img->view.first_layer_or_z_slice = img->view.last_layer_or_z_slice = of->view.first_layer_or_z_slice + layer;
   if (!mm_image_emit(img)) {
      free(img);
      return NULL;
   }
   return img;
}

uint64_t
mm_image_size_cube(uint64_t mtl_format, uint32_t size, unsigned levels)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (format == PIPE_FORMAT_NONE ||
       !mm_image_layout(&image, &plane, format, MALI_TEXTURE_DIMENSION_CUBE, size, size, 1, levels, 0, 1, 1))
      return 0;
   return plane.layout.data_size_B;
}

bool
mm_image_is_cube(const struct mm_image *img)
{
   return img->view.dim == MALI_TEXTURE_DIMENSION_CUBE;
}

uint64_t
mm_image_face_stride(const struct mm_image *img)
{
   return img->image.props.array_size > 1 ? img->plane.layout.array_stride_B : 0;
}

bool
mm_image_is_3d(const struct mm_image *img)
{
   return img->view.dim == MALI_TEXTURE_DIMENSION_3D;
}

/* A 3D image's level: its z slices and how far apart they are (1 and 0 for a 1D or 2D image) */
void
mm_image_level_3d(const struct mm_image *img, unsigned level, uint32_t *depth, uint64_t *z_stride)
{
   const unsigned l = img->view.first_level + level;
   const bool three_d = img->image.props.dim == MALI_TEXTURE_DIMENSION_3D;
   *depth = three_d ? u_minify(img->image.props.extent_px.depth, l) : 1;
   *z_stride = three_d ? img->plane.layout.slices[l].tiled_or_linear.surface_stride_B : 0;
}

uint64_t
mm_image_afbc_modifier(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels)
{
   const enum pipe_format format = mm_image_format(mtl_format);
   if (format == PIPE_FORMAT_NONE || util_format_is_compressed(format) || util_format_is_depth_or_stencil(format))
      return DRM_FORMAT_MOD_LINEAR;
   if (width < 16 || height < 16 || width > 8192 || height > 8192 || levels == 0 ||
       levels > util_logbase2(MAX2(width, height)) + 1)
      return DRM_FORMAT_MOD_LINEAR;
   if (!pan_afbc_supports_format(PAN_ARCH, format))
      return DRM_FORMAT_MOD_LINEAR;
   uint64_t mod = AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 | AFBC_FORMAT_MOD_SPARSE;
   if (pan_afbc_can_ytr(format))
      mod |= AFBC_FORMAT_MOD_YTR;
   const uint64_t modifier = DRM_FORMAT_MOD_ARM_AFBC(mod);
   if (!pan_afbc_check_params(pan_afbc_format(PAN_ARCH, format, 0), modifier))
      return DRM_FORMAT_MOD_LINEAR;
   return modifier;
}

static bool
mm_image_afbc_layout(struct pan_image *image, struct pan_image_plane *plane, enum pipe_format format, uint64_t modifier,
                     uint32_t width, uint32_t height, unsigned levels)
{
   *image = (struct pan_image){
      .props =
         {
            .modifier = modifier,
            .format = format,
            .extent_px = {.width = width, .height = height, .depth = 1},
            .nr_samples = 1,
            .dim = MALI_TEXTURE_DIMENSION_2D,
            .nr_slices = levels,
            .array_size = 1,
         },
      .mod_handler = GENX(pan_mod_get_handler)(modifier),
   };
   *plane = (struct pan_image_plane){0};
   image->planes[0] = plane;
   if (!image->mod_handler || !pan_image_layout_init(PAN_ARCH, image, 0, NULL)) {
      mm_set_error("mali-metal: no AFBC layout for a %ux%u image of %u levels", width, height, levels);
      return false;
   }
   return true;
}

uint64_t
mm_image_size_afbc(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels)
{
   const uint64_t modifier = mm_image_afbc_modifier(mtl_format, width, height, levels);
   if (modifier == DRM_FORMAT_MOD_LINEAR)
      return 0;
   const enum pipe_format format = mm_image_format(mtl_format);
   struct pan_image image;
   struct pan_image_plane plane;
   if (!mm_image_afbc_layout(&image, &plane, format, modifier, width, height, levels))
      return 0;
   return plane.layout.data_size_B;
}

struct mm_image *
mm_image_new_afbc(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels,
                  uint64_t gpu_base)
{
   const uint64_t modifier = mm_image_afbc_modifier(mtl_format, width, height, levels);
   if (modifier == DRM_FORMAT_MOD_LINEAR)
      return NULL;
   const enum pipe_format format = mm_image_format(mtl_format);
   if (gpu_base == 0 || gpu_base % 64 != 0) {
      mm_set_error("mali-metal: an AFBC image at 0x%llx is not one the GPU takes", (unsigned long long)gpu_base);
      return NULL;
   }
   struct mm_image *img = calloc(1, sizeof(*img));
   if (!img) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   if (!mm_image_afbc_layout(&img->image, &img->plane, format, modifier, width, height, levels)) {
      free(img);
      return NULL;
   }
   img->dev = dev;
   img->plane.base = gpu_base;
   img->view = (struct pan_image_view){
      .format = format,
      .dim = MALI_TEXTURE_DIMENSION_2D,
      .first_level = 0,
      .last_level = levels - 1,
      .first_layer_or_z_slice = 0,
      .last_layer_or_z_slice = 0,
      .swizzle = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
      .planes = {{.image = &img->image, .plane_idx = 0}},
      .nr_samples = 1,
   };
   if (!mm_image_emit(img)) {
      free(img);
      return NULL;
   }
   return img;
}

bool
mm_image_is_afbc(const struct mm_image *img)
{
   return img && drm_is_afbc(img->image.props.modifier);
}

unsigned mm_afbc_zero_mutation;

uint64_t
mm_image_afbc_zero_headers(const struct mm_image *img, void *cpu)
{
   if (!mm_image_is_afbc(img) || !cpu)
      return 0;
   uint64_t n = 0;
   for (unsigned l = 0; l < img->image.props.nr_slices; l++) {
      const struct pan_image_slice_layout *s = &img->plane.layout.slices[l];
      if (mm_afbc_zero_mutation != 1)
         memset((char *)cpu + s->offset_B, 0, s->afbc.header.surface_size_B);
      n += s->afbc.header.surface_size_B;
   }
   return n;
}

struct mm_image *
mm_image_new_levels(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels,
                    uint64_t gpu_base, uint32_t row_pitch)
{
   return mm_image_new_dim(dev, mtl_format, false, width, height, levels, gpu_base, row_pitch);
}

bool
mm_image_is_1d(const struct mm_image *img)
{
   return img->view.dim == MALI_TEXTURE_DIMENSION_1D;
}

struct mm_image *
mm_image_new(struct mm_device *dev, uint64_t mtl_format, uint32_t width, uint32_t height, uint64_t gpu_base,
             uint32_t row_pitch)
{
   return mm_image_new_levels(dev, mtl_format, width, height, 1, gpu_base, row_pitch);
}

/* A view of levels first..last of an image (newTextureViewWithPixelFormat:textureType:levels:slices:, and the one level
 * a render pass attachment names) as a format of the same size: the same memory and layout, its own descriptor. Its
 * level 0 is the image's level first: what it samples with no mip filter, what a pass renders into. */

unsigned mm_swizzle_mutation;

/* Metal's swizzle (mali_metal.h): Panfrost's sampled texture descriptor reads the view's channels so, composed with the
 * format's own (GENX(pan_sampled_texture_emit)). The descriptor is packed again into a new payload; the old one stays in
 * the pool, as a pass may still read it, so only a change costs one (a texture's swizzle is set once, when it is made). */
bool
mm_image_swizzle(struct mm_image *img, uint32_t metal)
{
   static const unsigned char pipe[6] = {PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X,
                                         PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
   unsigned char sw[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
   for (unsigned i = 0; metal && i < 4; i++) {
      const unsigned c = (metal >> (8 * i)) & 0xff;
      if (c > 5) {
         mm_set_error("mali-metal: not supported: swizzle %08x (channel %u is %u; MTLTextureSwizzle is 0-5)", metal, i,
                      c);
         return false;
      }
      sw[i] = pipe[c];
   }
   if (mm_swizzle_mutation == 1)
      memcpy(sw, (unsigned char[4]){PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W}, sizeof(sw));
   if (!memcmp(img->view.swizzle, sw, sizeof(sw)))
      return true;
   const struct mm_image keep = *img;
   memcpy(img->view.swizzle, sw, sizeof(sw));
   if (!mm_image_emit(img)) {
      *img = keep;
      return false;
   }
   return true;
}

struct mm_image *
mm_image_new_view(const struct mm_image *of, uint64_t mtl_format, unsigned first_level, unsigned last_level)
{
   return mm_image_new_slices_view(of, mtl_format, first_level, last_level, 0, 0);
}

/* The same of some of its layers (a cube's faces, an array's slices), as a 2D image or a 2D array; 0 layers: as it is */
struct mm_image *
mm_image_new_slices_view(const struct mm_image *of, uint64_t mtl_format, unsigned first_level, unsigned last_level,
                         unsigned first_layer, unsigned layers)
{
   const enum pipe_format format = mtl_format ? mm_image_format(mtl_format) : of->view.format;
   if (format == PIPE_FORMAT_NONE)
      return NULL;
   const unsigned levels = of->view.last_level - of->view.first_level + 1;
   if (layers && (of->view.dim == MALI_TEXTURE_DIMENSION_3D ||
                  first_layer + (uint64_t)layers >
                     of->view.last_layer_or_z_slice - of->view.first_layer_or_z_slice + 1)) {
      mm_set_error("mali-metal: a view of layers %u+%u the image has not", first_layer, layers);
      return NULL;
   }
   /* a compressed or AFBC image is viewed as its own format only: Bifrost v6 cannot reinterpret AFBC */
   if (first_level > last_level || last_level >= levels ||
       util_format_get_blocksize(format) != util_format_get_blocksize(of->view.format) ||
       ((util_format_is_compressed(format) || util_format_is_compressed(of->view.format) ||
         drm_is_afbc(of->image.props.modifier)) &&
        format != of->view.format)) {
      mm_set_error("mali-metal: a view of levels %u..%u as %s of an image of %u levels as %s", first_level, last_level,
                   util_format_short_name(format), levels, util_format_short_name(of->view.format));
      return NULL;
   }
   struct mm_image *img = malloc(sizeof(*img));
   if (!img) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   *img = *of;
   img->image.planes[0] = &img->plane;
   img->view.planes[0].image = &img->image;
   img->view.format = format;
   img->view.astc.hdr = util_format_is_astc_hdr(format);
   img->view.first_level = of->view.first_level + first_level;
   img->view.last_level = of->view.first_level + last_level;
   if (layers) {
      if (img->view.dim == MALI_TEXTURE_DIMENSION_CUBE)
         img->view.dim = MALI_TEXTURE_DIMENSION_2D;
      img->view.first_layer_or_z_slice += first_layer;
      img->view.last_layer_or_z_slice = img->view.first_layer_or_z_slice + layers - 1;
   }
   if (!mm_image_emit(img)) {
      free(img);
      return NULL;
   }
   return img;
}

void
mm_image_destroy(struct mm_image *img)
{
   if (img)
      mm_image_payload_free(img);
   free(img);
}

unsigned
mm_image_levels(const struct mm_image *img)
{
   return img->view.last_level - img->view.first_level + 1;
}

/* Level `level` of the view: its size, its place from the image's base, its row pitch. */
void
mm_image_level(const struct mm_image *img, unsigned level, uint32_t *width, uint32_t *height, uint64_t *offset,
               uint32_t *row_pitch)
{
   const unsigned l = img->view.first_level + level;
   const struct pan_image_slice_layout *slice = &img->plane.layout.slices[l];
   if (width)
      *width = u_minify(img->image.props.extent_px.width, l);
   if (height)
      *height = u_minify(img->image.props.extent_px.height, l);
   if (offset)
      *offset = slice->offset_B;
   if (row_pitch)
      *row_pitch = slice->tiled_or_linear.row_stride_B;
}

/* generateMipmapsForTexture: on the CPU, for every colour format Metal lets it filter (and so lets it mipmap): each
 * row of two source rows unpacked to floats by Mesa's util_format (sRGB to linear light, packed and float formats
 * as the GPU's sampler reads them), the 2x2 mean, packed back (clamped and rounded as util_format packs). Pure
 * integer, depth/stencil, compressed and multi-plane formats are not filterable: false. */
bool
mm_mipmap_format_ok(uint64_t mtl_format)
{
   struct mmt_pixel_format_info fi;
   if (mtl_format > UINT32_MAX || !mmt_pixel_format((uint32_t)mtl_format, &fi) || !fi.supported ||
       fi.block_w != 1 || fi.block_h != 1 || fi.planes != 1 || fi.depth_stencil || !fi.linear_filter ||
       !fi.render_target)
      return false;
   const enum pipe_format pf = mm_pipe_format(mtl_format);
   if (pf == PIPE_FORMAT_NONE || util_format_is_pure_integer(pf) || util_format_is_depth_or_stencil(pf) ||
       util_format_is_compressed(pf) || util_format_get_blocksize(pf) != fi.bytes_per_block)
      return false;
   const struct util_format_unpack_description *u = util_format_unpack_description(pf);
   const struct util_format_pack_description *k = util_format_pack_description(pf);
   return u && u->unpack_rgba && k && k->pack_rgba_float;
}

/* Level `to` (dw x dh, pitch dp) from the level above it (sw x sh, pitch sp): the mean of each 2x2 block, a 1-texel
 * edge (an odd or 1 size) clamped, as mo_mipmap_level's 8-bit path. */
bool
mm_mipmap_level_cpu(uint64_t mtl_format, const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sp, uint8_t *dst,
                    uint32_t dw, uint32_t dh, uint32_t dp)
{
   if (!mm_mipmap_format_ok(mtl_format) || !sw || !sh || !dw || !dh)
      return false;
   const enum pipe_format pf = mm_pipe_format(mtl_format);

   float *r0 = malloc(sizeof(float) * 4 * ((size_t)sw * 2 + dw));
   if (!r0)
      return false;
   float *r1 = r0 + 4 * (size_t)sw, *o = r1 + 4 * (size_t)sw;
   for (uint32_t y = 0; y < dh; y++) {
      const uint32_t y0 = y * 2 < sh ? y * 2 : sh - 1, y1 = y * 2 + 1 < sh ? y * 2 + 1 : y0;
      util_format_unpack_rgba(pf, r0, src + (uint64_t)y0 * sp, sw);
      util_format_unpack_rgba(pf, r1, src + (uint64_t)y1 * sp, sw);
      for (uint32_t x = 0; x < dw; x++) {
         const uint32_t x0 = x * 2 < sw ? x * 2 : sw - 1, x1 = x * 2 + 1 < sw ? x * 2 + 1 : x0;
         for (unsigned c = 0; c < 4; c++)
            o[4 * x + c] = (r0[4 * x0 + c] + r0[4 * x1 + c] + r1[4 * x0 + c] + r1[4 * x1 + c]) * 0.25f;
      }
      util_format_pack_rgba(pf, dst + (uint64_t)y * dp, o, dw);
   }
   free(r0);
   return true;
}

uint64_t
mm_image_gpu(const struct mm_image *img)
{
   return img->plane.base + img->plane.layout.slices[img->view.first_level].offset_B;
}

uint32_t
mm_image_row_pitch(const struct mm_image *img)
{
   return img->plane.layout.slices[img->view.first_level].tiled_or_linear.row_stride_B;
}

/* ---- samplers -------------------------------------------------------------------------------------------------- */

static enum mali_wrap_mode
mm_wrap(uint32_t mtl_address)
{
   switch (mtl_address) {
   case 2: /* MTLSamplerAddressModeRepeat */
      return MALI_WRAP_MODE_REPEAT;
   case 3: /* MirrorRepeat */
      return MALI_WRAP_MODE_MIRRORED_REPEAT;
   case 4: /* ClampToZero */
   case 5: /* ClampToBorderColor */
      return MALI_WRAP_MODE_CLAMP_TO_BORDER;
   case 1: /* MirrorClampToEdge */
      return MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE;
   default: /* 0 ClampToEdge */
      return MALI_WRAP_MODE_CLAMP_TO_EDGE;
   }
}

/* A sampler packed by mali-metal/tables (mmt_sampler_translate: Metal's sampler descriptor as v6's SAMPLER, checked
 * there against Mesa's own packing). */
struct mm_sampler *
mm_sampler_new_packed(struct mm_device *dev, const uint32_t words[8])
{
   (void)dev;
   struct mm_sampler *s = calloc(1, sizeof(*s));
   if (!s) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   memcpy(&s->packed, words, sizeof(s->packed));
   return s;
}

struct mm_sampler *
mm_sampler_new(struct mm_device *dev, uint32_t min_filter, uint32_t mag_filter, uint32_t s_address,
               uint32_t t_address)
{
   (void)dev;
   struct mm_sampler *s = calloc(1, sizeof(*s));
   if (!s) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   /* As Gallium's panfrost_create_sampler_state for v6, no mipmaps (MTLSamplerMipFilterNotMipmapped). */
   pan_pack(&s->packed, SAMPLER, cfg) {
      cfg.magnify_nearest = mag_filter == 0;
      cfg.minify_nearest = min_filter == 0;
      cfg.normalized_coordinates = true;
      cfg.minimum_lod = 0;
      cfg.maximum_lod = 0;
      cfg.wrap_mode_s = mm_wrap(s_address);
      cfg.wrap_mode_t = mm_wrap(t_address);
      cfg.wrap_mode_r = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.mipmap_mode = MALI_MIPMAP_MODE_NONE;
      cfg.compare_function = MALI_FUNC_NEVER;
      cfg.seamless_cube_map = true;
      if (min_filter == 0 && mag_filter == 0)
         cfg.round_to_nearest_even = false;
   }
   return s;
}

const uint32_t *
mm_sampler_words(const struct mm_sampler *s)
{
   return (const uint32_t *)&s->packed;
}

void
mm_sampler_destroy(struct mm_sampler *s)
{
   free(s);
}

/* ---- pipelines ------------------------------------------------------------------------------------------------- */

#if PAN_ARCH < 9 /* Valhall has no varying records: src/valhall.c */
static unsigned
mm_varying_index(unsigned present, enum pan_special_varying v)
{
   return util_bitcount(present & BITFIELD_MASK(v));
}

static mali_pixel_format
mm_special_format(enum pan_special_varying v)
{
   /* Gallium's pan_varying_formats[] with the v6 default swizzle (pan_special_format). */
   switch (v) {
   case PAN_VARY_POSITION:
      return (MALI_SNAP_4 << 12) | pan_get_default_swizzle(4);
   case PAN_VARY_FRAGCOORD:
      return (MALI_RGBA32F << 12) | pan_get_default_swizzle(4);
   case PAN_VARY_PSIZ:
      return (MALI_R16F << 12) | pan_get_default_swizzle(1);
   default:
      UNREACHABLE("special varying");
   }
}

static void
mm_emit_varying(struct mali_attribute_packed *out, gl_varying_slot loc, enum pipe_format format, unsigned present,
                unsigned offset, enum pan_special_varying pos_varying)
{
   /* panfrost_bi_emit_varying(), without point sprites or front facing (v6 reads both with LD_VAR_SPECIAL). The
    * point size (N11), when the vertex function writes it, goes to its own fp16 buffer, the tiler's size array. */
   pan_pack(out, ATTRIBUTE, cfg) {
      cfg.offset_enable = false;
      if (loc == VARYING_SLOT_POS) {
         cfg.buffer_index = mm_varying_index(present, pos_varying);
         cfg.format = mm_special_format(pos_varying);
         cfg.offset = 0;
      } else if (loc == VARYING_SLOT_PSIZ && (present & BITFIELD_BIT(PAN_VARY_PSIZ))) {
         cfg.buffer_index = mm_varying_index(present, PAN_VARY_PSIZ);
         cfg.format = mm_special_format(PAN_VARY_PSIZ);
         cfg.offset = 0;
      } else if (format == PIPE_FORMAT_NONE) {
         cfg.buffer_index = 0;
         cfg.format = MALI_CONSTANT << 12;
         cfg.offset = 0;
      } else {
         cfg.buffer_index = mm_varying_index(present, PAN_VARY_GENERAL);
         cfg.format = GENX(pan_format_from_pipe_format)(format)->hw;
         cfg.offset = offset;
      }
   }
}

static bool
mm_link_varyings(struct mm_pipeline *p)
{
   /* panfrost_bi_emit_varying_descs(): the VS's records, then the FS's, each FS input matched to the VS output at
    * the same location and read in the VS's memory format. */
   const struct pan_varying_layout *vs = &p->vs_layout;
   const struct pan_varying_layout *fs = &p->fs.info.varyings.formats;
   bool matched[VARYING_SLOT_MAX] = {false};

   p->general_stride = vs->generic_size_B;
   p->present = BITFIELD_BIT(PAN_VARY_POSITION) | (p->general_stride ? BITFIELD_BIT(PAN_VARY_GENERAL) : 0);
   /* Gallium's panfrost_bi_varying_present(): a function that writes the point size gets the buffer for it at every
    * draw (2 bytes a vertex); a point draw hands it to the tiler, the others leave it unread. */
   if (p->vs.info.vs.writes_point_size)
      p->present |= BITFIELD_BIT(PAN_VARY_PSIZ);
   p->vs_varying_count = vs->count;
   p->fs_varying_count = fs->count;

   struct pan_ptr t = pan_pool_alloc_desc_array(&p->dev->state.base, MAX2(vs->count + fs->count, 1), ATTRIBUTE);
   if (!t.cpu)
      return false;
   struct mali_attribute_packed *descs = t.cpu;
   memset(descs, 0, pan_size(ATTRIBUTE) * MAX2(vs->count + fs->count, 1));
   p->varyings = t.gpu;

   /* A slot the compiler emptied (an output or input it removed after numbering them: N8's draw replay found 181 in
    * QuartzCore's Vfx vertex functions) is read by no instruction; Gallium leaves its record as the pool left it,
    * mali-metal writes the record of a varying nobody reads (format CONSTANT), so every record the job points at is
    * one the hardware -- and pandecode -- can read. */
   for (unsigned i = 0; i < vs->count + fs->count; i++)
      mm_emit_varying(&descs[i], VARYING_SLOT_VAR0, PIPE_FORMAT_NONE, p->present, 0, PAN_VARY_POSITION);

   for (unsigned i = 0; i < fs->count; i++) {
      const struct pan_varying_slot *fs_slot = pan_varying_layout_slot_at(fs, i);
      if (!fs_slot)
         continue;
      const struct pan_varying_slot *vs_slot = pan_varying_layout_find_slot(vs, fs_slot->location);
      enum pipe_format format = PIPE_FORMAT_NONE;
      unsigned offset = 0;
      if (vs_slot) {
         offset = vs_slot->offset;
         nir_alu_type base = nir_alu_type_get_base_type(fs_slot->alu_type);
         nir_alu_type bits = nir_alu_type_get_type_size(vs_slot->alu_type);
         if (vs_slot->section == PAN_VARYING_SECTION_GENERIC)
            format = pan_varying_format(base | bits, vs_slot->ncomps);
         matched[fs_slot->location] = true;
      } else if (fs_slot->location != VARYING_SLOT_POS) {
         mm_set_error("mali-metal: the fragment function reads varying %u, which the vertex function does not write",
                      (unsigned)fs_slot->location);
         return false;
      }
      mm_emit_varying(&descs[vs->count + i], fs_slot->location, format, p->present, offset, PAN_VARY_FRAGCOORD);
   }
   for (unsigned i = 0; i < vs->count; i++) {
      const struct pan_varying_slot *slot = pan_varying_layout_slot_at(vs, i);
      if (!slot)
         continue;
      enum pipe_format format = PIPE_FORMAT_NONE;
      if (matched[slot->location] && slot->section == PAN_VARYING_SECTION_GENERIC)
         format = pan_varying_format(slot->alu_type, slot->ncomps);
      mm_emit_varying(&descs[i], slot->location, format, p->present, slot->offset, PAN_VARY_POSITION);
   }
   return true;
}

#endif

/* ---- blend shaders (M3): what the fixed-function blend unit cannot do ---------------------------------------------- */

/* MTLBlendOperation (Add, Subtract, ReverseSubtract, Min, Max) and MTLBlendFactor as Gallium's, for pan_blend */
static bool
mm_pipe_blend_func(uint8_t op, enum pipe_blend_func *out)
{
   static const enum pipe_blend_func f[] = {PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT,
                                            PIPE_BLEND_MIN, PIPE_BLEND_MAX};
   if (op >= ARRAY_SIZE(f))
      return false;
   *out = f[op];
   return true;
}

static bool
mm_pipe_blend_factor(uint8_t factor, enum pipe_blendfactor *out)
{
   static const enum pipe_blendfactor f[] = {
      PIPE_BLENDFACTOR_ZERO,          PIPE_BLENDFACTOR_ONE,           PIPE_BLENDFACTOR_SRC_COLOR,
      PIPE_BLENDFACTOR_INV_SRC_COLOR, PIPE_BLENDFACTOR_SRC_ALPHA,     PIPE_BLENDFACTOR_INV_SRC_ALPHA,
      PIPE_BLENDFACTOR_DST_COLOR,     PIPE_BLENDFACTOR_INV_DST_COLOR, PIPE_BLENDFACTOR_DST_ALPHA,
      PIPE_BLENDFACTOR_INV_DST_ALPHA, PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE,
      PIPE_BLENDFACTOR_CONST_COLOR,   PIPE_BLENDFACTOR_INV_CONST_COLOR, PIPE_BLENDFACTOR_CONST_ALPHA,
      PIPE_BLENDFACTOR_INV_CONST_ALPHA, PIPE_BLENDFACTOR_SRC1_COLOR,  PIPE_BLENDFACTOR_INV_SRC1_COLOR,
      PIPE_BLENDFACTOR_SRC1_ALPHA,    PIPE_BLENDFACTOR_INV_SRC1_ALPHA,
   };
   if (factor >= ARRAY_SIZE(f))
      return false;
   *out = f[factor];
   return true;
}

/* Metal's equation of a blend-shader attachment as pan_blend's (blending on: tables asks for a shader only then) */
static bool
mm_blend_equation(const struct mm_blend_state *b, enum pipe_format format, struct pan_blend_equation *eq)
{
   enum pipe_blend_func rf, af;
   enum pipe_blendfactor rs, rd, as, ad;
   if (!mm_pipe_blend_func(b->metal[0], &rf) || !mm_pipe_blend_factor(b->metal[1], &rs) ||
       !mm_pipe_blend_factor(b->metal[2], &rd) || !mm_pipe_blend_func(b->metal[3], &af) ||
       !mm_pipe_blend_factor(b->metal[4], &as) || !mm_pipe_blend_factor(b->metal[5], &ad))
      return false;
   memset(eq, 0, sizeof(*eq));
   eq->blend_enable = true;
   eq->is_float = util_format_is_float(format);
   eq->rgb_func = rf;
   eq->rgb_src_factor = rs;
   eq->rgb_dst_factor = rd;
   eq->alpha_func = af;
   eq->alpha_src_factor = as;
   eq->alpha_dst_factor = ad;
   eq->color_mask = b->color_mask;
   return true;
}

/* panvk's lower_load_blend_const: the blend colour is FAU words 0-3 */
static bool
mm_lower_blend_const(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_blend_const_color_rgba)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_load_push_constant(b, intr->def.num_components, intr->def.bit_size,
                                                      nir_imm_int(b, 0)));
   return true;
}

/* panvk's get_blend_shader: GENX(pan_blend_create_shader) compiled as a blend shader, one per key and device */
static uint64_t mm_blend_shader_locked(struct mm_device *dev, const struct pan_blend_shader_key *k);

static uint64_t
mm_blend_shader(struct mm_device *dev, enum pipe_format format, const struct pan_blend_equation *eq,
                nir_alu_type src0_type, nir_alu_type src1_type, unsigned rt, unsigned samples)
{
   struct pan_blend_shader_key key;
   memset(&key, 0, sizeof(key));
   key.format = format;
   key.src0_type = src0_type;
   key.src1_type = src1_type;
   key.rt = rt;
   key.nr_samples = PAN_ARCH >= 9 ? samples : 1; /* v9 runs it a sample (DRAW.evaluate_per_sample) */
   key.equation = *eq;
   pthread_mutex_lock(&dev->tables_lock);
   const uint64_t code = mm_blend_shader_locked(dev, &key);
   pthread_mutex_unlock(&dev->tables_lock);
   if (!code)
      mm_set_error("mali-metal: the Bifrost compiler gave no blend shader for colour attachment %u", rt);
   return code;
}

/* mm_blend_shader's, under the device's tables_lock */
static uint64_t
mm_blend_shader_locked(struct mm_device *dev, const struct pan_blend_shader_key *k)
{
   const struct pan_blend_shader_key key = *k;
   const enum pipe_format format = key.format;
   const nir_alu_type src0_type = key.src0_type, src1_type = key.src1_type;
   const unsigned rt = key.rt;
   const struct pan_blend_equation *eq = &key.equation;
   for (unsigned i = 0; i < dev->blend_shader_count; i++)
      if (!memcmp(&dev->blend_shaders[i].key, &key, sizeof(key)))
         return dev->blend_shaders[i].code;

   struct pan_blend_state state;
   memset(&state, 0, sizeof(state));
   state.rt_count = rt + 1;
   state.rts[rt].format = format;
   state.rts[rt].nr_samples = key.nr_samples;
   state.rts[rt].equation = *eq;
   nir_shader *nir = GENX(pan_blend_create_shader)(&state, src0_type, src1_type, rt);
   if (!nir)
      return 0;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, mm_lower_blend_const, nir_metadata_control_flow, NULL);
   struct pan_compile_inputs inputs = {
      .gpu_id = dev->gpu->gpu_id,
      .is_blend = true,
      .fau.reserved = MM_FS_FAU_WORDS, /* the blend colour, the fragment function's words 0-3 */
   };
   struct pan_shader_info info;
   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_preprocess_nir(nir, inputs.gpu_id);
   pan_postprocess_nir(nir, &inputs, &info);
   pan_shader_compile(nir, &inputs, &binary, &info);
   ralloc_free(nir);
   const uint64_t code = binary.size ? mm_code_upload(dev, binary.data, binary.size) : 0;
   util_dynarray_fini(&binary);
   if (!code)
      return 0;
   dev->blend_shaders_compiled++;
   if (dev->blend_shader_count == dev->blend_shader_cap) {
      const unsigned cap = dev->blend_shader_cap ? 2 * dev->blend_shader_cap : 16;
      struct mm_blend_shader *t = realloc(dev->blend_shaders, cap * sizeof(*t));
      if (!t)
         return code; /* made, not kept: the next pipeline that needs it makes it again */
      dev->blend_shaders = t;
      dev->blend_shader_cap = cap;
   }
   dev->blend_shaders[dev->blend_shader_count++] = (struct mm_blend_shader){.key = key, .code = code};
   return code;
}

/* Forward pixel kill only when every target of the pass is written whole and nothing reads the destination
 * (pan_allow_forward_pixel_to_kill): a pixel is killed for all of them, so a target this function leaves alone would
 * lose what the draws under it wrote (the glass' second target: squares of old frames at every unlock). Alpha-to-coverage
 * drops samples by the fragment's alpha: what is under it may show. */
bool
mm_pipeline_hides(const struct mm_pipeline *p)
{
   const struct pan_shader_info *fs = &p->fs.info;
   bool fpk = fs->fs.can_fpk && !fs->fs.outputs_read && !p->alpha_to_coverage;
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      const struct mm_blend_state *b = &p->blend[rt];
      const bool writes = p->rt_formats[rt] != PIPE_FORMAT_NONE && ((fs->outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1);
      if (p->rt_formats[rt] == PIPE_FORMAT_NONE)
         continue;
      fpk &= writes && !b->load_destination && b->color_mask == 0xf;
   }
   return fpk && ((fs->outputs_written >> FRAG_RESULT_DATA0) & 1);
}

#if PAN_ARCH < 9
static struct MALI_STENCIL
mm_stencil(const struct mm_zs_side *s)
{
   return (struct MALI_STENCIL){
      .reference_value = s->reference,
      .mask = s->read_mask,
      .compare_function = s->compare,
      .stencil_fail = s->stencil_fail,
      .depth_fail = s->depth_fail,
      .depth_pass = s->depth_pass,
   };
}

/* The fragment RENDERER_STATE of pipeline P. zs NULL: the pipeline's own, packed once (a pass with no depth or
 * stencil attachment). Otherwise a draw's, in a pass with a depth (has_z; z_float: Depth32Float) or a stencil (has_s)
 * attachment. */
static void
mm_fs_rsd(const struct mm_pipeline *p, const struct mm_draw_zs *zs, bool has_z, bool has_s, bool z_float,
          struct mali_renderer_state_packed *out)
{
   const struct pan_shader_info *fs = &p->fs.info;
   struct mm_zs_resolved r;
   mm_zs_resolve(zs, has_z, has_s, &r);

   /* panfrost_prepare_fs_state() for: no depth/stencil, no MSAA, colour targets blended by the
    * fixed-function unit (mali-metal/tables' equation) or written whole (OPAQUE). */
   const bool fpk = mm_pipeline_hides(p);
   const struct pan_earlyzs_state earlyzs = pan_earlyzs_get(pan_earlyzs_analyze(fs, PAN_ARCH),
                                                            r.depth_write || r.writes_s, p->alpha_to_coverage, r.always_passes,
                                                            PAN_EARLYZS_ZS_TILEBUF_NOT_READ);
   struct mali_renderer_state_packed rsd;
   pan_pack(&rsd, RENDERER_STATE, cfg) {
      cfg.properties.pixel_kill_operation = earlyzs.kill;
      cfg.properties.zs_update_operation = earlyzs.update;
      cfg.properties.allow_forward_pixel_to_kill = fpk;
      /* early ZS check for FPK is the driver's on v6 (panvk_draw_prepare_fs_rsd) */
      cfg.properties.allow_forward_pixel_to_be_killed = !fs->writes_global && earlyzs.kill != MALI_PIXEL_KILL_FORCE_LATE;
      cfg.multisample_misc.sample_mask = 0xFFFF;
      /* MM_MSAA: coverage a sample (Gallium's and PanVK's multisample_enable); the function runs once a pixel */
      cfg.multisample_misc.multisample_enable = p->sample_count > 1;
      /* no overdraw hints (PanVK v6 sets none): alpha0 lets the GPU drop a fragment of alpha 0, which an opaque
       * (replace) target must still write -- a compositor's transparent pixels */
      /* N1d: the tile buffer's depth test runs with no depth attachment too, and its function is a field whose zero
       * is NEVER: left at zero every fragment failed it and the triangle was binned but never written. PanVK's state
       * for no depth/stencil test and Metal's default depthClipMode (clip): */
      cfg.multisample_misc.depth_function = r.depth_function;
      cfg.multisample_misc.depth_write_mask = r.depth_write;
      cfg.multisample_misc.fixed_function_near_discard = true;
      cfg.multisample_misc.fixed_function_far_discard = true;
      cfg.multisample_misc.fixed_function_depth_range_fixed = true;
      cfg.multisample_misc.shader_depth_range_fixed = true;
      cfg.stencil_mask_misc.stencil_enable = r.stencil;
      /* Metal's alphaToCoverageEnabled (panfrost_prepare_fs_state): render target 0's alpha masks the samples written.
       * MercuryPosterExtension's celosia layers are drawn unblended at two samples with their opacity as alpha: with
       * the mask off a layer of opacity 0 wrote its colour over what was under it (the lock screen's blown-out top). */
      cfg.stencil_mask_misc.alpha_to_coverage = p->alpha_to_coverage;
      cfg.stencil_mask_misc.alpha_test_compare_function = MALI_FUNC_ALWAYS;
      cfg.stencil_mask_misc.stencil_mask_front = r.front.write_mask;
      cfg.stencil_mask_misc.stencil_mask_back = r.back.write_mask;
      if (r.stencil) {
         /* panvk_draw_prepare_fs_rsd: the test's functions, operations, read masks and reference values */
         cfg.stencil_front = mm_stencil(&r.front);
         cfg.stencil_back = mm_stencil(&r.back);
      } else {
         cfg.stencil_front.mask = 0xFF;
         cfg.stencil_back.mask = 0xFF;
      }
      if (r.bias) {
         /* setDepthBias:slopeScale:clamp:. The constant is in units of the depth buffer's resolution: a fixed-point
          * buffer's unit is half the hardware's (Gallium's panfrost_z_depth_offset), a float buffer's is the
          * hardware's own. */
         cfg.stencil_mask_misc.front_facing_depth_bias = true;
         cfg.stencil_mask_misc.back_facing_depth_bias = true;
         cfg.depth_units = z_float ? zs->bias : 2.0f * zs->bias;
         cfg.depth_factor = zs->slope_scale;
         cfg.depth_bias_clamp = zs->bias_clamp;
      }
   }
   pan_merge(&rsd, &p->fs.rsd, RENDERER_STATE);
   *out = rsd;
}

static bool
mm_pack_fs_state(struct mm_pipeline *p)
{
   const struct pan_shader_info *fs = &p->fs.info;
   struct pan_ptr t =
      pan_pool_alloc_desc_aggregate(&p->dev->state.base, PAN_DESC(RENDERER_STATE), PAN_DESC_ARRAY(p->rt_count, BLEND));
   if (!t.cpu)
      return false;
   struct mali_renderer_state_packed rsd;
   mm_fs_rsd(p, NULL, false, false, false, &rsd);
   memcpy(t.cpu, &rsd, sizeof(rsd));

   /* panfrost_emit_blend(), fixed function, one record per target; a target the function does not write (or a
    * missing one) has its unit off. */
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      const struct mm_blend_state *b = &p->blend[rt];
      const enum pipe_format format = p->rt_formats[rt];
      const bool writes = format != PIPE_FORMAT_NONE && ((fs->outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1);
      const bool on = writes && b->color_mask != 0;
      struct mali_blend_packed *blend =
         (struct mali_blend_packed *)((char *)t.cpu + pan_size(RENDERER_STATE) + rt * pan_size(BLEND));
      struct mali_blend_equation_packed eqp;
      memcpy(&eqp, &b->equation, sizeof(eqp));
      pan_unpack(&eqp, BLEND_EQUATION, eq);
      pan_pack(blend, BLEND, cfg) {
         if (format == PIPE_FORMAT_NONE) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
            if (rt == 0) {
               /* MM_DEPTH, a depth-only pipeline's one colour slot: off, as PanVK's, with an equation and a format
                * that name something (the unit reads neither while it is off; a decode of the record is clean) */
               cfg.equation.rgb.a = cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
               cfg.equation.rgb.b = cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
               cfg.equation.rgb.c = cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
               cfg.internal.fixed_function.num_comps = 4;
               cfg.internal.fixed_function.conversion.memory_format =
                  GENX(pan_dithered_format_from_pipe_format)(PIPE_FORMAT_R8G8B8A8_UNORM, false);
               cfg.internal.fixed_function.conversion.register_format = MALI_REGISTER_FILE_FORMAT_F32;
            }
            continue;
         }
         cfg.srgb = util_format_is_srgb(format);
         cfg.load_destination = on && b->load_destination;
         cfg.round_to_fb_precision = true;
         cfg.enable = on;
         if (on && p->blend_shader[rt]) {
            /* emit_blend_desc with a blend shader: the shader's address, and where it returns to (0: the BLEND
             * that called it ends the fragment shader, and so the thread); no fixed-function fields */
            const uint32_t ret = fs->bifrost.blend[rt].return_offset;
            cfg.internal.mode = MALI_BLEND_MODE_SHADER;
            cfg.internal.shader.pc = (uint32_t)p->blend_shader[rt];
            cfg.internal.shader.return_value = ret ? (uint32_t)(p->fs.code + ret) : 0;
            continue;
         }
         cfg.equation = eq;
         cfg.internal.mode = !on ? MALI_BLEND_MODE_OFF : b->opaque ? MALI_BLEND_MODE_OPAQUE : MALI_BLEND_MODE_FIXED_FUNCTION;
         cfg.internal.fixed_function.num_comps = 4;
         cfg.internal.fixed_function.alpha_zero_nop = !b->opaque && b->alpha_zero_nop;
         cfg.internal.fixed_function.alpha_one_store = !b->opaque && b->alpha_one_store;
         cfg.internal.fixed_function.conversion.memory_format = GENX(pan_dithered_format_from_pipe_format)(format, false);
         cfg.internal.fixed_function.rt = rt;
         cfg.internal.fixed_function.conversion.register_format =
            writes ? pan_blend_type_from_nir(fs->bifrost.blend[rt].type) : MALI_REGISTER_FILE_FORMAT_F32;
      }
   }
   p->fs_rsd = t.gpu;
   p->fs_rsd_cpu = t.cpu; /* the state pool's memory lives as long as the device: a draw's copy reads the BLENDs */
   return true;
}

bool
mm_shader_state(struct mm_device *dev, struct mm_shader *sh)
{
   (void)dev;
   pan_pack(&sh->rsd, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(&sh->info, sh->code, &cfg);
   }
   return true;
}

bool
mm_pipeline_state(struct mm_pipeline *p)
{
   struct pan_ptr vs_rsd = pan_pool_alloc_desc(&p->dev->state.base, RENDERER_STATE);
   if (!vs_rsd.cpu)
      return false;
   memcpy(vs_rsd.cpu, &p->vs.rsd, sizeof(p->vs.rsd));
   p->vs_rsd = vs_rsd.gpu;
   return mm_link_varyings(p) && mm_pack_fs_state(p);
}
#endif

struct mm_pipeline *
mm_pipeline_new(struct mm_device *dev, const struct mm_pipeline_desc *desc)
{
   enum pipe_format rt_formats[MM_MAX_COLORS] = {PIPE_FORMAT_NONE, PIPE_FORMAT_NONE, PIPE_FORMAT_NONE,
                                                 PIPE_FORMAT_NONE};
   unsigned rt_count = 0;
   for (unsigned rt = 0; rt < MM_MAX_COLORS; rt++) {
      if (!desc->color_formats[rt])
         continue;
      rt_formats[rt] = mm_pipe_format(desc->color_formats[rt]);
      if (rt_formats[rt] == PIPE_FORMAT_NONE) {
         mm_set_error("mali-metal: not supported: colour format %llu (attachment %u)",
                      (unsigned long long)desc->color_formats[rt], rt);
         return NULL;
      }
      rt_count = rt + 1;
   }
   /* MM_DEPTH: the depth and stencil attachments' formats. Off, a pipeline with one refuses by name. */
   enum pipe_format z_format = PIPE_FORMAT_NONE, s_format = PIPE_FORMAT_NONE;
   if (desc->depth_format || desc->stencil_format) {
      mm_switches_read();
      if (!mm_sw.depth) {
         mm_set_error("mali-metal: not supported: a render pipeline with a depth or stencil attachment (depth format "
                      "%llu, stencil format %llu; MM_DEPTH=1 turns it on)",
                      (unsigned long long)desc->depth_format, (unsigned long long)desc->stencil_format);
         return NULL;
      }
      z_format = desc->depth_format ? mm_zs_pipe_format(desc->depth_format) : PIPE_FORMAT_NONE;
      s_format = desc->stencil_format ? mm_zs_pipe_format(desc->stencil_format) : PIPE_FORMAT_NONE;
      if ((desc->depth_format && (z_format == PIPE_FORMAT_NONE || mm_zs_format_kind(desc->depth_format) != 1)) ||
          (desc->stencil_format && (s_format == PIPE_FORMAT_NONE || mm_zs_format_kind(desc->stencil_format) != 2))) {
         mm_set_error("mali-metal: not supported: depth attachment format %llu, stencil attachment format %llu (a "
                      "depth attachment is Depth16Unorm 250 or Depth32Float 252, a stencil attachment Stencil8 253)",
                      (unsigned long long)desc->depth_format, (unsigned long long)desc->stencil_format);
         return NULL;
      }
   }
   /* MM_MSAA: rasterSampleCount. Off, a pipeline of more than one sample refuses by name; on, 4 is what there is. */
   if (desc->sample_count > 1 && (!mm_switch_msaa() || desc->sample_count != 4)) {
      mm_set_error("mali-metal: not supported: a render pipeline of %u samples (%s)", desc->sample_count,
                   mm_switch_msaa() ? "MM_MSAA: 4" : "MM_MSAA=1 turns 4 on");
      return NULL;
   }
   if (rt_formats[0] == PIPE_FORMAT_NONE && rt_count) {
      mm_set_error("mali-metal: not supported: a render pipeline without colour attachment 0");
      return NULL;
   }
   /* a depth-only pipeline, or one of no attachments: one colour slot with no format, as a framebuffer always has one
    * (PanVK) */
   rt_count = MAX2(rt_count, 1);
   if (desc->attribute_count > ARRAY_SIZE(desc->attributes)) {
      mm_set_error("mali-metal: %u vertex attributes", desc->attribute_count);
      return NULL;
   }
   /* The vertex descriptor, before any compile: a refusal costs no compile when the caller asks again (N11: Core
    * Animation asks for a pipeline it failed to get again). A slot the descriptor leaves unset (format 0,
    * MTLVertexFormatInvalid) or does not reach is not refused: Metal binds no buffer there and the function reads
    * zeros, so the draw packs a constant-zero record for it (as for an attribute past the descriptor). */
   unsigned attribute_buffer_count = 0;
   for (unsigned i = 0; i < desc->attribute_count; i++) {
      const struct mm_vertex_attribute *a = &desc->attributes[i];
      if (a->format == 0 /* MTLVertexFormatInvalid */)
         continue;
      if (mm_vertex_pipe_format(a->format) == PIPE_FORMAT_NONE || a->buffer >= ARRAY_SIZE(desc->buffer_stride)) {
         mm_set_error("mali-metal: not supported: vertex attribute %u (format %u, buffer %u)", i, a->format,
                      a->buffer);
         return NULL;
      }
      attribute_buffer_count = MAX2(attribute_buffer_count, a->buffer + 1);
   }
   struct mm_pipeline *p = calloc(1, sizeof(*p));
   if (!p) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   p->dev = dev;
   snprintf(p->label, sizeof(p->label), "%s / %s",
            desc->vs_air ? mm_air_function_name(desc->vs_air) : "built-in", 
            desc->fs_air ? mm_air_function_name(desc->fs_air) : "built-in");
   memcpy(p->rt_formats, rt_formats, sizeof(rt_formats));
   p->rt_count = rt_count;
   p->z_format = z_format;
   p->s_format = s_format;
   p->sample_count = MAX2(desc->sample_count, 1);
   p->alpha_to_coverage = desc->alpha_to_coverage;
   for (unsigned rt = 0; rt < MM_MAX_COLORS; rt++) {
      if (desc->blend[rt].set) {
         p->blend[rt] = desc->blend[rt];
      } else {
         /* blending off, every channel: pan_pack_blend() of Metal's default equation */
         const struct pan_blend_equation eq = {
            .rgb_func = PIPE_BLEND_ADD,
            .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
            .rgb_dst_factor = PIPE_BLENDFACTOR_ZERO,
            .alpha_func = PIPE_BLEND_ADD,
            .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
            .alpha_dst_factor = PIPE_BLENDFACTOR_ZERO,
            .color_mask = 0xf,
         };
         p->blend[rt].equation = pan_pack_blend(eq);
         p->blend[rt].color_mask = 0xf;
         p->blend[rt].opaque = true;
      }
   }

   if (!(desc->vs_air ? mm_compile_air_linked(dev, desc->vs_air, desc->fs_air, NULL, &p->vs_layout, NULL, desc->vs_linked,
                                     desc->vs_linked_count, &p->vs)
                      : mm_compile_builtin(dev, desc->vs, NULL, &p->vs_layout, NULL, &p->vs)))
      goto fail;
   if (desc->fs_air && !desc->vs_air) {
      mm_set_error("mali-metal: not supported: an AIR fragment function after a built-in vertex function");
      goto fail;
   }
   if (!(desc->fs_air ? mm_compile_air_linked(dev, desc->fs_air, desc->vs_air, &p->vs_layout, NULL, p->rt_formats,
                                     desc->fs_linked, desc->fs_linked_count, &p->fs)
         : desc->fs == MM_FS_CONVERT ? mm_conv_compile(dev, desc->conv, &p->vs_layout, &p->fs)
                                     : mm_compile_builtin(dev, desc->fs, &p->vs_layout, NULL, desc->solid_color, &p->fs)))
      goto fail;
   if (p->vs.info.stage != MESA_SHADER_VERTEX || p->fs.info.stage != MESA_SHADER_FRAGMENT) {
      mm_set_error("mali-metal: a pipeline needs a vertex and a fragment function");
      goto fail;
   }
   /* Vertex attributes: formats and offsets checked before any compile, buffers per draw. */
   p->attribute_count = desc->attribute_count;
   p->attribute_buffer_count = attribute_buffer_count;
   memcpy(p->buffer_stride, desc->buffer_stride, sizeof(p->buffer_stride));
   memcpy(p->attrs, desc->attributes, sizeof(p->attrs));

   /* Blend shaders: an attachment the fixed-function unit cannot blend, the function writing it */
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      struct mm_blend_state *b = &p->blend[rt];
      const bool writes = p->rt_formats[rt] != PIPE_FORMAT_NONE &&
                          ((p->fs.info.outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1);
      if (!b->shader || !writes || !b->color_mask)
         continue;
      struct pan_blend_equation eq;
      if (!mm_blend_equation(b, p->rt_formats[rt], &eq)) {
         mm_set_error("mali-metal: a blend equation outside Metal's on colour attachment %u", rt);
         goto fail;
      }
      b->load_destination = pan_blend_reads_dest(eq);
      b->opaque = false;
      p->blend_shader[rt] = mm_blend_shader(dev, p->rt_formats[rt], &eq, p->fs.info.bifrost.blend[rt].type,
                                            p->fs.info.bifrost.blend_src1_type, rt, p->sample_count);
      if (!p->blend_shader[rt])
         goto fail;
      /* Bifrost: the blend shader and the fragment shader in one 4 GB region, 16-byte aligned; the fragment shader's
       * return address 8-byte aligned (emit_blend_desc's assertions) */
      if ((p->blend_shader[rt] >> 32) != (p->fs.code >> 32) || (p->blend_shader[rt] & 15) || (p->fs.code & 7)) {
         mm_set_error("mali-metal: the blend shader of colour attachment %u (0x%llx) and its fragment shader "
                      "(0x%llx) are not in one 4 GB region", rt, (unsigned long long)p->blend_shader[rt],
                      (unsigned long long)p->fs.code);
         goto fail;
      }
   }

   if (!mm_pipeline_state(p))
      goto fail;
   mm_write_barrier(); /* P8: its state records (attributes, renderer state) out to the GPU from the pipeline's thread */
   return p;

fail:
   free(p);
   return NULL;
}

void
mm_pipeline_destroy(struct mm_pipeline *p)
{
   free(p);
}

uint32_t
mm_pipeline_vs_size(const struct mm_pipeline *p)
{
   return p->vs.code_size;
}

uint32_t
mm_pipeline_fs_size(const struct mm_pipeline *p)
{
   return p->fs.code_size;
}

void
mm_pipeline_counts(const struct mm_pipeline *p, uint32_t *fs_textures, uint32_t *fs_samplers)
{
   if (fs_textures)
      *fs_textures = MIN2(p->fs.info.texture_count, MM_MAX_TEXTURES);
   if (fs_samplers)
      *fs_samplers = MIN2(p->fs.info.sampler_count, MM_MAX_SAMPLERS);
}

void
mm_pipeline_vs_counts(const struct mm_pipeline *p, uint32_t *vs_textures, uint32_t *vs_samplers)
{
   if (vs_textures)
      *vs_textures = MIN2(p->vs.info.texture_count, MM_MAX_TEXTURES);
   if (vs_samplers)
      *vs_samplers = MIN2(p->vs.info.sampler_count, MM_MAX_SAMPLERS);
}

/* ---- the render pass ------------------------------------------------------------------------------------------- */

/* A range the pass reads or writes, once: a range that overlaps or touches one already listed widens it (their union
 * is contiguous, so it covers nothing the pass does not use), a written one marks it written. The list grows: before
 * N10.2 a pass of more than 128 ranges synced every imported buffer of the process instead, whatever its owner had
 * done with it (N10.1's SIGSEGV: one its owner had unmapped). Out of memory, *all as before (each walk is clamped to
 * the mapping, mm_cache_clean_invalidate_mapped). */
enum { MM_PIXELS = 1 << MM_CHAIN_FRAGMENT, MM_VERTICES = 1 << MM_CHAIN_VERTEX }; /* the chain that uses it */

static int
mm_cmp_range(const void *a, const void *b)
{
   const struct mm_range *ra = a, *rb = b;
   return ra->gpu < rb->gpu ? -1 : ra->gpu > rb->gpu ? 1 : 0;
}

const char *const mm_use_kind_names[MM_USE_KINDS] = {"target", "texture", "index buffer", "vertex buffer",
                                                     "vertex constant buffer", "fragment constant buffer",
                                                     "vertex device buffer", "fragment device buffer",
                                                     "compute buffer"};

/* P8: a merged range is named for the largest single use in it */
void
mm_range_take_why(struct mm_range *into, const struct mm_range *from)
{
   if (from->big > into->big) {
      into->big = from->big;
      into->kind = from->kind;
      into->slot = from->slot;
   }
}

/* Whether two uses are one range: they overlap, or touch and are used alike. What is only read stays apart from what is
 * written next to it (another buffer, or surface): nobody waits for it. */
static bool
mm_ranges_join(const struct mm_range *a, const struct mm_range *b)
{
   const uint64_t end_a = a->gpu + a->size, end_b = b->gpu + b->size;
   if (a->gpu == end_b || b->gpu == end_a)
      return a->written == b->written;
   return a->gpu < end_b && b->gpu < end_a;
}

static void
mm_pass_uses_finalize(struct mm_pass *pass)
{
   if (!pass->uses_dirty || pass->nr_uses <= 1) {
      pass->uses_dirty = false;
      return;
   }
   qsort(pass->uses, pass->nr_uses, sizeof(*pass->uses), mm_cmp_range);
   unsigned merged = 0;
   for (unsigned i = 0; i < pass->nr_uses; i++) {
      const struct mm_range r = pass->uses[i];
      if (merged && mm_ranges_join(&pass->uses[merged - 1], &r)) {
         const uint64_t hi_prev = pass->uses[merged - 1].gpu + pass->uses[merged - 1].size;
         const uint64_t hi_cur = r.gpu + r.size;
         if (hi_cur > hi_prev)
            pass->uses[merged - 1].size = hi_cur - pass->uses[merged - 1].gpu;
         pass->uses[merged - 1].written |= r.written;
         pass->uses[merged - 1].chains |= r.chains;
         mm_range_take_why(&pass->uses[merged - 1], &r);
      } else {
         pass->uses[merged++] = r;
      }
   }
   pass->nr_uses = merged;
   pass->uses_dirty = false;
}

static void
mm_pass_use(struct mm_pass *pass, uint64_t gpu, uint64_t size, bool written, unsigned chains, unsigned kind, unsigned slot)
{
   const struct mm_range me = {.gpu = gpu, .size = size, .written = written, .chains = (uint8_t)chains,
                               .kind = (uint8_t)kind, .slot = (uint8_t)slot, .big = size};
   if (!gpu || !size || size > UINT64_MAX - gpu)
      return;
   if (pass->nr_uses) {
      if (pass->nr_uses <= 16 && !pass->uses_dirty) {
         for (unsigned i = 0; i < pass->nr_uses; i++) {
            struct mm_range *u = &pass->uses[i];
            if (mm_ranges_join(u, &me)) {
               const uint64_t lo = MIN2(u->gpu, gpu), hi = MAX2(u->gpu + u->size, gpu + size);
               u->gpu = lo;
               u->size = hi - lo;
               u->written |= written;
               u->chains |= me.chains;
               mm_range_take_why(u, &me);
               return;
            }
         }
      } else {
         struct mm_range *last = &pass->uses[pass->nr_uses - 1];
         if (mm_ranges_join(last, &me)) {
            const uint64_t lo = MIN2(last->gpu, gpu), hi = MAX2(last->gpu + last->size, gpu + size);
            last->gpu = lo;
            last->size = hi - lo;
            last->written |= written;
            last->chains |= me.chains;
            mm_range_take_why(last, &me);
            return;
         }
      }
   }
   if (pass->nr_uses == pass->cap_uses) {
      const unsigned cap = pass->cap_uses ? 2 * pass->cap_uses : 32;
      struct mm_range *grown = realloc(pass->uses, cap * sizeof(*grown));
      if (!grown) {
         pass->uses_all = true;
         return;
      }
      pass->uses = grown;
      pass->cap_uses = cap;
   }
   pass->uses[pass->nr_uses++] = me;
   if (pass->nr_uses > 16)
      pass->uses_dirty = true;
}

/* The whole of an image's memory (every level; a view's image is its texture's). */
static void
mm_pass_use_image(struct mm_pass *pass, const struct mm_image *img, bool written, unsigned chains, unsigned kind, unsigned slot)
{
   if (img && !img->memoryless)
      mm_pass_use(pass, img->plane.base, img->plane.layout.data_size_B, written, chains, kind, slot);
}

struct mm_pass_about
mm_pass_about(const struct mm_pass *pass)
{
   struct mm_pass_about a = {.draws = pass->compute ? pass->dispatches : pass->draws};

   if (!pass->compute) {
      a.width = pass->layout.width_px;
      a.height = pass->layout.height_px;
      a.targets = pass->layout.rt_count;
      for (unsigned rt = 0; rt < pass->layout.rt_count; rt++)
         a.loads |= pass->load.rts[rt].in_bounds_load == PAN_FB_LOAD_IMAGE;
   }
   return a;
}

unsigned
mm_pass_uses(const struct mm_pass *pass, const struct mm_range **ranges, bool *all)
{
   mm_pass_uses_finalize((struct mm_pass *)pass);
   *ranges = pass->uses;
   *all = pass->uses_all;
   return pass->nr_uses;
}

/* MM_MSAA: a colour attachment of a pass of four samples. The multisampled image is the tile buffer's alone (a
 * memoryless image: Metal's usual multisampled target, and what this slice has); what leaves the pass is the average
 * of each pixel's samples, written by the hardware into the resolve image -- a format the fixed-function unit can
 * average (Mesa's pan_format_supports_msaa_average: the blendable ones), the attachment's own. */
static bool
mm_pass_msaa_color_ok(const struct mm_pass_color *c, unsigned rt, uint32_t width, uint32_t height)
{
   if (!c->image->memoryless && c->image->view.nr_samples != 4) {
      mm_set_error("mali-metal: attachment %u is not a 4-sample image (MM_MSAA: %u samples)", rt,
                   c->image->view.nr_samples);
      return false;
   }
   if (c->store != MM_STORE_RESOLVE)
      return true;
   const struct mm_image *r = c->resolve;
   if (!r || r->memoryless) {
      mm_set_error("mali-metal: attachment %u resolves into %s", rt, r ? "a memoryless image" : "no image");
      return false;
   }
   uint32_t rw, rh;
   mm_image_level(r, 0, &rw, &rh, NULL, NULL);
   if (width > rw || height > rh) {
      mm_set_error("mali-metal: a %ux%u pass resolves into a %ux%u image (attachment %u)", width, height, rw, rh, rt);
      return false;
   }
   if (r->view.format != c->image->view.format || r->view.dim != MALI_TEXTURE_DIMENSION_2D) {
      mm_set_error("mali-metal: not supported: attachment %u (%s) resolves into %s image of format %s", rt,
                   util_format_short_name(c->image->view.format),
                   r->view.dim != MALI_TEXTURE_DIMENSION_2D ? "a non-2D" : "an",
                   util_format_short_name(r->view.format));
      return false;
   }
   if (!GENX(pan_format_supports_msaa_average)(r->view.format)) {
      mm_set_error("mali-metal: not supported: a multisample resolve of format %s (the hardware averages its "
                   "blendable formats only)", util_format_short_name(r->view.format));
      return false;
   }
   return true;
}

struct mm_pass *
mm_pass_begin(struct mm_device *dev, const struct mm_pass_desc *desc)
{
   const struct mm_image *c0 = desc->colors[0].image;
   mm_off_ask();
   /* MM_DEPTH: the depth and stencil attachments. Off, a pass with one refuses by name. */
   const struct mm_pass_zs *zs_att[2] = {&desc->depth, &desc->stencil};
   static const char *const zs_name[2] = {"depth", "stencil"};
   const bool has_zs = desc->depth.image || desc->stencil.image;
   if (has_zs) {
      mm_switches_read();
      if (!mm_sw.depth) {
         mm_set_error("mali-metal: not supported: a render pass with a depth or stencil attachment (MM_DEPTH=1 turns "
                      "it on)");
         return NULL;
      }
   }
   bool any_color = false;
   for (unsigned rt = 0; rt < MM_MAX_COLORS; rt++)
      any_color |= desc->colors[rt].image != NULL;
   /* no attachments at all: sized by the descriptor alone (Metal's renderTargetWidth/Height), one colour slot with
    * no format as a depth-only pass has, nothing written back */
   if (!any_color && !has_zs && (!desc->width || !desc->height)) {
      mm_set_error("mali-metal: a render pass with no attachments and no size");
      return NULL;
   }
   if (!c0) {
      for (unsigned rt = 1; rt < MM_MAX_COLORS; rt++) {
         if (desc->colors[rt].image) {
            mm_set_error("mali-metal: not supported: a render pass with colour attachment %u and not 0", rt);
            return NULL;
         }
      }
   }
   const struct mm_image *size_of = c0 ? c0 : desc->depth.image ? desc->depth.image : desc->stencil.image;
   uint32_t w0 = 0, h0 = 0;
   if (size_of)
      mm_image_level(size_of, 0, &w0, &h0, NULL, NULL);
   const uint32_t width = desc->width ? desc->width : w0;
   const uint32_t height = desc->height ? desc->height : h0;
   /* MM_MSAA: four samples a pixel. Off, such a pass refuses by name. */
   const bool msaa = desc->sample_count > 1;
   if (msaa && (!mm_switch_msaa() || desc->sample_count != 4)) {
      mm_set_error("mali-metal: not supported: a render pass of %u samples (%s)", desc->sample_count,
                   mm_switch_msaa() ? "MM_MSAA: 4" : "MM_MSAA=1 turns 4 on");
      return NULL;
   }
   if (msaa && ((desc->depth.image && !desc->depth.image->memoryless) ||
                (desc->stencil.image && !desc->stencil.image->memoryless))) {
      mm_set_error("mali-metal: not supported: a multisampled depth or stencil attachment that is loaded or stored "
                   "(MM_MSAA: in the tile buffer only)");
      return NULL;
   }
   unsigned rt_count = 0;
   for (unsigned rt = 0; rt < MM_MAX_COLORS; rt++) {
      const struct mm_pass_color *c = &desc->colors[rt];
      if (!c->image)
         continue;
      uint32_t cw, ch; /* the level the attachment's view starts at */
      mm_image_level(c->image, 0, &cw, &ch, NULL, NULL);
      if (width > cw || height > ch) {
         mm_set_error("mali-metal: a %ux%u pass on a %ux%u target (attachment %u)", width, height, cw, ch, rt);
         return NULL;
      }
      if (c->load > MM_LOAD_CLEAR || c->store > (msaa ? MM_STORE_RESOLVE : MM_STORE_STORE)) {
         mm_set_error("mali-metal: not supported: load action %u, store action %u (attachment %u)", c->load, c->store,
                      rt);
         return NULL;
      }
      if (msaa && !mm_pass_msaa_color_ok(c, rt, width, height))
         return NULL;
      if (c->image->memoryless && (c->load == MM_LOAD_LOAD || c->store == MM_STORE_STORE)) {
         mm_set_error("mali-metal: a memoryless attachment %u %s", rt,
                      c->load == MM_LOAD_LOAD ? "cannot be loaded" : "cannot be stored");
         return NULL;
      }
      if (util_format_is_depth_or_stencil(c->image->view.format)) {
         mm_set_error("mali-metal: a depth or stencil image as colour attachment %u", rt);
         return NULL;
      }
      rt_count = rt + 1;
   }
   for (unsigned i = 0; i < 2; i++) {
      const struct mm_pass_zs *a = zs_att[i];
      if (!a->image)
         continue;
      const enum pipe_format f = a->image->view.format;
      if (i == 0 ? (f != PIPE_FORMAT_Z16_UNORM && f != PIPE_FORMAT_Z32_FLOAT) : f != PIPE_FORMAT_S8_UINT) {
         mm_set_error("mali-metal: not supported: a %s attachment of format %s", zs_name[i], util_format_short_name(f));
         return NULL;
      }
      if (a->image->view.dim != MALI_TEXTURE_DIMENSION_2D) {
         mm_set_error("mali-metal: not supported: a %s attachment that is not a 2D image", zs_name[i]);
         return NULL;
      }
      uint32_t aw, ah;
      mm_image_level(a->image, 0, &aw, &ah, NULL, NULL);
      if (width > aw || height > ah) {
         mm_set_error("mali-metal: a %ux%u pass on a %ux%u target (%s attachment)", width, height, aw, ah, zs_name[i]);
         return NULL;
      }
      if (a->load > MM_LOAD_CLEAR || a->store > MM_STORE_STORE) {
         mm_set_error("mali-metal: not supported: load action %u, store action %u (%s attachment)", a->load, a->store,
                      zs_name[i]);
         return NULL;
      }
      if (a->image->memoryless && (a->load == MM_LOAD_LOAD || a->store == MM_STORE_STORE)) {
         mm_set_error("mali-metal: a memoryless %s attachment %s", zs_name[i],
                      a->load == MM_LOAD_LOAD ? "cannot be loaded" : "cannot be stored");
         return NULL;
      }
   }
   if (desc->depth.image && !(desc->depth.clear_depth >= 0.0f && desc->depth.clear_depth <= 1.0f)) {
      mm_set_error("mali-metal: a depth clear value outside 0..1");
      return NULL;
   }
   /* a depth-only pass: one colour slot with no format, as PanVK's framebuffer of no colour attachments */
   rt_count = MAX2(rt_count, 1);

   /* the tiler heap and the sample positions this pass's descriptors name (MM_LAZY_HEAP=1: made here, the first time) */
   if (!mm_device_heap_hold(dev))
      return NULL;

   struct mm_pass *pass = calloc(1, sizeof(*pass));
   if (!pass) {
      mm_device_heap_drop(dev, 0);
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   pass->dev = dev;
   pass->holds_heap = true;
   mm_pool_init(&pass->pool, dev->gpu, 64 * 1024, false, "mm-pass");
   pass->pool.cache = &dev->bo_cache;

   /* The layout, as panvk's CmdBeginRendering: the colour targets, no depth, a tile buffer budget from the model (the
    * targets' bytes a pixel choose the tile size: 16 bytes of BGRA8 + RGBA16F + R32F give 16x16 tiles). */
   pass->layout = (struct pan_fb_layout){
      .width_px = width,
      .height_px = height,
      .render_area_px = pan_fb_bbox_from_xywh(0, 0, width, height),
      .tiling_area_px = pan_fb_bbox_from_xywh(0, 0, width, height),
      .sample_count = msaa ? 4 : 1,
      .rt_count = rt_count,
      .z_format = desc->depth.image ? desc->depth.image->view.format : PIPE_FORMAT_NONE,
      .s_format = desc->stencil.image ? desc->stencil.image->view.format : PIPE_FORMAT_NONE,
      .tile_rt_budget_B = pan_query_optimal_tib_size(PAN_ARCH, dev->model),
      .tile_z_budget_B = pan_query_optimal_z_tib_size(PAN_ARCH, dev->model),
   };
   for (unsigned rt = 0; rt < rt_count; rt++) {
      const struct mm_image *img = desc->colors[rt].image;
      pass->layout.rt_formats[rt] = img ? img->image.props.format : PIPE_FORMAT_NONE;
   }
   GENX(pan_select_fb_tile_size)(&pass->layout);

   for (unsigned rt = 0; rt < rt_count; rt++) {
      const struct mm_pass_color *c = &desc->colors[rt];
      if (!c->image)
         continue;
      if (c->load == MM_LOAD_CLEAR) {
         pass->load.rts[rt] = (struct pan_fb_load_target){
            .in_bounds_load = PAN_FB_LOAD_CLEAR,
            .border_load = PAN_FB_LOAD_CLEAR,
            .msaa = PAN_FB_MSAA_COPY_ALL,
            /* Every tile, drawn on or not (clean tile write enable), as panvk's VK_ATTACHMENT_LOAD_OP_CLEAR: without
             * it the GPU writes back only the tiles a primitive touched, and a pass of no draws writes nothing at
             * all (N1c). */
            .always = true,
         };
         memcpy(pass->load.rts[rt].clear.color.f, c->clear, sizeof(c->clear));
      } else if (c->load == MM_LOAD_LOAD) {
         /* MTLLoadActionLoad: the pre-frame shader of src/frame.c reads the target back into the tiles the draws
          * touch. */
         pass->load.rts[rt] = pan_fb_load_iview(&c->image->view);
         pass->load_images[rt] = c->image;
      }
      /* a memoryless target, or a don't-care store: nothing is written back (the tile buffer only) */
      if (c->store == MM_STORE_STORE)
         pass->store.rts[rt] = pan_fb_store_iview(&c->image->view);
      if (c->load == MM_LOAD_LOAD || c->store == MM_STORE_STORE)
         mm_pass_use_image(pass, c->image, c->store == MM_STORE_STORE, MM_PIXELS, MM_USE_TARGET, rt);
      /* MM_MSAA, MTLStoreActionMultisampleResolve: the tile's four samples averaged by the writeback into the
       * one-sample resolve image (MALI_MSAA_AVERAGE, as Panfrost's multisampled render to texture); every tile, as a
       * clear's (the pass begins with no image load) */
      if (c->store == MM_STORE_RESOLVE) {
         pass->store.rts[rt] = (struct pan_fb_store_target){
            .store = true,
            .msaa = PAN_FB_MSAA_COPY_AVERAGE,
            .iview = &c->resolve->view,
         };
         mm_pass_use_image(pass, c->resolve, true, MM_PIXELS, MM_USE_TARGET, rt);
      }
   }
   /* MM_DEPTH: the depth and the stencil attachment, as PanVK's CmdBeginRendering fills pan_fb_load.z/.s and
    * pan_fb_store.zs/.s for two images (prepare_zs_attachments): a clear into every tile, a load by the Z/S pre-frame
    * shader (src/frame.c), a store through the ZS_CRC_EXTENSION's writeback. */
   for (unsigned i = 0; i < 2; i++) {
      const struct mm_pass_zs *a = zs_att[i];
      if (!a->image)
         continue;
      struct pan_fb_load_target *lt = i == 0 ? &pass->load.z : &pass->load.s;
      if (a->load == MM_LOAD_CLEAR) {
         *lt = (struct pan_fb_load_target){
            .in_bounds_load = PAN_FB_LOAD_CLEAR,
            .border_load = PAN_FB_LOAD_CLEAR,
            .msaa = PAN_FB_MSAA_COPY_ALL,
            .always = true,
         };
         if (i == 0)
            lt->clear.depth = a->clear_depth;
         else
            lt->clear.stencil = (uint8_t)a->clear_stencil;
      } else if (a->load == MM_LOAD_LOAD) {
         *lt = pan_fb_load_iview(&a->image->view);
      }
      if (a->store == MM_STORE_STORE) {
         if (i == 0)
            pass->store.zs = pan_fb_store_iview(&a->image->view);
         else
            pass->store.s = pan_fb_store_iview(&a->image->view);
      }
      if (a->load == MM_LOAD_LOAD || a->store == MM_STORE_STORE)
         mm_pass_use_image(pass, a->image, a->store == MM_STORE_STORE, MM_PIXELS, MM_USE_TARGET, MM_MAX_COLORS + i);
   }
   pass->z_image = desc->depth.image;
   pass->s_image = desc->stencil.image;
   pass->z_load = (uint8_t)desc->depth.load;
   pass->z_store = (uint8_t)desc->depth.store;
   pass->s_load = (uint8_t)desc->stencil.load;
   pass->s_store = (uint8_t)desc->stencil.store;
   GENX(pan_align_fb_tiling_area)(&pass->layout, &pass->store);
   /* MM_PASS_MERGE: the pass as begun (mm_pass_same_targets, mm_pass_continue) */
   for (unsigned rt = 0; rt < rt_count; rt++) {
      const struct mm_pass_color *c = &desc->colors[rt];
      if (!c->image)
         continue;
      pass->target_base[rt] = c->image->plane.base;
      pass->target_level[rt] = c->image->view.first_level;
      pass->target_format[rt] = (uint32_t)c->image->view.format;
      pass->target_load[rt] = (uint8_t)c->load;
      pass->target_store[rt] = (uint8_t)c->store;
      if (c->image->memoryless)
         pass->target_memoryless |= BITFIELD_BIT(rt);
   }
   pass->load0 = pass->load;
   pass->store0 = pass->store;
   memcpy(pass->load_images0, pass->load_images, sizeof(pass->load_images0));

   /* Thread storage: emitted here without scratch (tls.size 0), as Gallium emits it for a batch without spills, and
    * again at the end of the pass when a draw's shader spills (mm_pass_scratch). */
   pass->tls = pan_pool_alloc_desc(&pass->pool.base, LOCAL_STORAGE);
   pass->tiler_heap_desc = pan_pool_alloc_desc(&pass->pool.base, TILER_HEAP);
   pass->tiler_ctx_desc = pan_pool_alloc_desc(&pass->pool.base, TILER_CONTEXT);
   if (!pass->tls.cpu || !pass->tiler_heap_desc.cpu || !pass->tiler_ctx_desc.cpu) {
      mm_pass_destroy(pass);
      return NULL;
   }
   GENX(pan_emit_tls)(&pass->tls_info, pass->tls.cpu);

   /* The tiler: jm_emit_tiler_desc() / panvk cmd_prepare_tiler_context(). */
   mm_pass_heap_take(pass, 0, dev->tiler_heap.size);
   /* (for the part of the heap the pass may have to do with: mm_order_next) */
   pass->hierarchy_mask = GENX(pan_select_tiler_hierarchy_mask)(width, height, dev->tiler_max_levels, pass->layout.tile_size_px,
                                                                dev->tiler_heap.size / (dev->gpu->ops->give ? 2 : 1));
   pan_cast_and_pack(pass->tiler_ctx_desc.cpu, TILER_CONTEXT, tiler) {
      tiler.hierarchy_mask = pass->hierarchy_mask;
      tiler.fb_width = width;
      tiler.fb_height = height;
      tiler.heap = pass->tiler_heap_desc.gpu;
      tiler.sample_pattern = pan_sample_pattern(pass->layout.sample_count);
#if PAN_ARCH >= 9
      tiler.first_provoking_vertex = true; /* Metal's flat varyings take the first vertex (v6: PRIMITIVE's) */
#endif
   }
#if PAN_ARCH >= 9
   pass->tiler_ctx.valhall.desc = pass->tiler_ctx_desc.gpu;
#else
   pass->tiler_ctx.bifrost.desc = pass->tiler_ctx_desc.gpu;
#endif
   return pass;
}

uint64_t
mm_pass_heap_need(const struct mm_pass *pass)
{
   return pass->compute ? 0 : pass->heap_need;
}

uint64_t
mm_pass_heap_size(const struct mm_pass *pass)
{
   return pass->dev->tiler_heap.size;
}

void
mm_pass_heap_take(struct mm_pass *pass, uint64_t offset, uint64_t size)
{
   pass->heap_at = pass->dev->tiler_heap.gpu + offset;
   pass->heap_bytes = size;
   pan_cast_and_pack(pass->tiler_heap_desc.cpu, TILER_HEAP, heap) {
      heap.size = size;
      heap.base = pass->heap_at;
      heap.bottom = pass->heap_at;
      heap.top = pass->heap_at + size;
   }
}

#if PAN_ARCH < 9
/* mesa_vertices_per_prim() of Metal's primitive types */
static unsigned
mm_vertices_per_prim(uint32_t primitive)
{
   return primitive == MM_PRIM_POINT ? 1 : primitive <= MM_PRIM_LINE_STRIP ? 2 : 3;
}
#endif

static enum mali_draw_mode
mm_draw_mode(uint32_t primitive)
{
   uint32_t mode; /* MM_PRIM_* are Metal's MTLPrimitiveType values: mali-metal/tables' translation */
   return mmt_draw_mode(primitive, &mode) ? (enum mali_draw_mode)mode : MALI_DRAW_MODE_NONE;
}

#if PAN_ARCH < 9
/* A varying buffer of `count` vertices of `stride` bytes (panfrost_bi_emit_varyings_buffer). */
static uint64_t
mm_varying_buffer(struct mm_pass *pass, struct mali_attribute_buffer_packed *slot, unsigned stride, unsigned count)
{
   const unsigned size = stride * count;
   struct pan_ptr t = pan_pool_alloc_aligned(&pass->pool.base, size, 64);
   if (!t.cpu)
      return 0;
   if (mm_verbose)
      memset(t.cpu, 0xee, size); /* what the GPU did not write reads 0xeeeeeeee in the dump */
   pan_pack(slot, ATTRIBUTE_BUFFER, cfg) {
      cfg.stride = stride;
      cfg.size = size;
      cfg.pointer = t.gpu;
   }
   return t.gpu;
}

#endif

/* P5: a constant buffer the GPU cannot read in place (setBytes:, or bound at an offset off 16 bytes: a UNIFORM_BUFFER
 * record's address is in 16-byte units), copied into the pass. Only what the function can read of it is copied
 * (`bound`: its air.buffer_size, mm_shader.ubo_read), not the rest of the buffer: N12.1's render thread spent 76 % of
 * its samples in this memcpy (spindump, 10 Dec), up to 64 KiB a draw read out of the buffer's own memory -- Core
 * Animation binds a 48-byte block deep in a megabyte of uniforms. An unknown bound (a pointer the function indexes)
 * keeps the old copy, counted (mm_draw_stats.ubo_unbounded). The copy is written once, front to back, and the pass's
 * memory is never read. *size: in, what is bound (at most 64 KiB); out, what the record covers. 0: out of memory. */
static uint64_t
mm_ubo_copy(struct mm_pass *pass, const struct mm_buffer_binding *b, uint32_t bound, uint32_t *size)
{
   uint32_t n = *size;
   if (bound && bound < n)
      n = bound;
   else if (!bound && b->gpu)
      pass->stats.ubo_unbounded++;
   const uint32_t aligned = ALIGN_POT(MAX2(n, 1u), 16);
   struct pan_ptr c = pan_pool_alloc_aligned(&pass->pool.base, aligned, 16);
   if (!c.cpu)
      return 0;
   memcpy(c.cpu, b->cpu, n);
   if (aligned > n)
      memset((uint8_t *)c.cpu + n, 0, aligned - n);
   pass->stats.ubo_copies++;
   pass->stats.ubo_copy_bytes += n;
   if (b->gpu)
      pass->stats.buffer_read_bytes += n; /* out of a GPU buffer's mapping (write-combined on the phone) */
   *size = n;
   return c.gpu;
}

/* An experiment's draw left out (mm_sw), counted and said once a pipeline-and-reason. */
static bool
mm_switch_skips(struct mm_pass *pass, const struct mm_pipeline *p, const struct mm_draw *d)
{
   const char *why = NULL;
   if (pass->draws + pass->skipped >= mm_sw.draw_limit)
      why = "MM_DRAW_LIMIT";
   else if (mm_sw.skip_instanced && d->instance_count > 1)
      why = "MM_SKIP_INSTANCED";
   else if (mm_sw.skip_indexed && d->index_size)
      why = "MM_SKIP_INDEXED";
   else if (mm_sw.skip_textured && p->fs.info.texture_count)
      why = "MM_SKIP_TEXTURED";
   for (unsigned rt = 0; !why && mm_sw.skip_blend_shaders && rt < MM_MAX_COLORS; rt++)
      if (p->blend_shader[rt])
         why = "MM_SKIP_BLEND_SHADERS";
   if (!why && mm_sw.skip_pipelines[0]) {
      char list[sizeof(mm_sw.skip_pipelines)], *save = NULL;
      snprintf(list, sizeof(list), "%s", mm_sw.skip_pipelines);
      for (char *name = strtok_r(list, ", ", &save); name && !why; name = strtok_r(NULL, ", ", &save))
         if (strstr(p->label, name))
            why = "MM_SKIP_PIPELINES";
   }
   if (!why)
      return false;
   pass->skipped++;
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   static const void *said[64];
   static const char *said_why[64];
   static unsigned nr_said;
   pthread_mutex_lock(&lock);
   bool new = true;
   for (unsigned i = 0; i < nr_said && new; i++)
      new = !(said[i] == p && said_why[i] == why);
   if (new && nr_said < 64) {
      said[nr_said] = p;
      said_why[nr_said++] = why;
      mm_log("mali-metal: switch: %s leaves out draws of %s", why, p->label);
   }
   pthread_mutex_unlock(&lock);
   return true;
}

void
mm_pass_note_draw(struct mm_pass *pass, const struct mm_draw_state *s, uint64_t vertex_job, uint64_t tiler_job,
                  uint32_t padded, uint32_t jobs)
{
   const struct mm_draw *d = s->d;
   if (pass->nr_notes == pass->cap_notes) {
      const unsigned cap = pass->cap_notes ? 2 * pass->cap_notes : 16;
      struct mm_draw_note *notes = realloc(pass->notes, cap * sizeof(*notes));
      if (notes) { /* without room the report says less, the draw is not refused */
         pass->notes = notes;
         pass->cap_notes = cap;
      }
   }
   if (pass->nr_notes < pass->cap_notes)
      pass->notes[pass->nr_notes++] = (struct mm_draw_note){
         .vertex_job = vertex_job, .tiler_job = tiler_job, .pipeline = s->p, .first = s->first, .range = s->range,
         .instances = s->instances, .padded = padded, .count = d->vertex_count, .index_size = d->index_size,
         .primitive = d->primitive, .textures = d->texture_count};
   pass->jobs += jobs;
}

/* ---- a draw's jobs on Bifrost v6 -------------------------------------------------------------------------------- */

#if PAN_ARCH < 9
void
mm_pack_ubo(void *table, unsigned index, uint64_t gpu, uint32_t size)
{
   pan_pack(&((struct mali_uniform_buffer_packed *)table)[index], UNIFORM_BUFFER, cfg) {
      cfg.entries = DIV_ROUND_UP(size, 16);
      cfg.pointer = gpu;
   }
}

bool
mm_draw_jobs(struct mm_pass *pass, const struct mm_draw_state *s)
{
   const struct mm_draw *d = s->d;
   const struct mm_pipeline *p = s->p;
   const uint32_t first = s->first, range = s->range, instances = s->instances;

   /* Instances (PanVK's jm draw and Gallium's, non-IDVS): the vertex job shades instances x range vertices, each
    * instance `padded` apart in the varyings (pan_padded_vertex_count, a size the hardware can divide by); the
    * per-vertex attributes repeat with that period (1D_MODULUS). One instance keeps the plain layout. */
   const unsigned padded = instances > 1 ? pan_padded_vertex_count(range) : range;

   struct pan_pool *pool = &pass->pool.base;
   struct pan_ptr vertex = pan_pool_alloc_desc(pool, COMPUTE_JOB);
   struct pan_ptr tiler = pan_pool_alloc_desc(pool, TILER_JOB);
   struct pan_ptr viewport = pan_pool_alloc_desc(pool, VIEWPORT);
   const unsigned nr_attr_bufs = p->attribute_buffer_count + 1; /* + the empty one that stops Bifrost's prefetch */
   const unsigned nr_attrs = MAX2(p->attribute_count, p->vs.info.attribute_count);
   struct pan_ptr attr_bufs = pan_pool_alloc_desc_array(pool, nr_attr_bufs, ATTRIBUTE_BUFFER);
   struct pan_ptr attrs = pan_pool_alloc_desc_array(pool, MAX2(nr_attrs, 1), ATTRIBUTE);
   const unsigned nr_vary_bufs = util_bitcount(p->present);
   struct pan_ptr vary_bufs = pan_pool_alloc_desc_array(pool, nr_vary_bufs + 1, ATTRIBUTE_BUFFER);
   if (!vertex.cpu || !tiler.cpu || !viewport.cpu || !attr_bufs.cpu || !attrs.cpu || !vary_bufs.cpu)
      return false;

   /* Vertex attributes (panfrost_emit_vertex_data): buffer addresses rounded down to 64 bytes, the rest in the
    * record's offset. */
   struct mali_attribute_buffer_packed *ab = attr_bufs.cpu;
   unsigned misalign[ARRAY_SIZE(p->buffer_stride)] = {0};
   for (unsigned b = 0; b < p->attribute_buffer_count; b++) {
      const uint64_t addr = d->vertex_buffers[b];
      misalign[b] = addr & 63;
      pan_pack(&ab[b], ATTRIBUTE_BUFFER, cfg) {
         /* every buffer steps per vertex (a per-instance step function refuses at the pipeline) */
         cfg.type = instances > 1 ? MALI_ATTRIBUTE_TYPE_1D_MODULUS : MALI_ATTRIBUTE_TYPE_1D;
         if (instances > 1)
            cfg.divisor = padded;
         cfg.pointer = addr & ~63ull;
         cfg.stride = p->buffer_stride[b];
         cfg.size = d->vertex_buffer_size[b] + misalign[b];
      }
   }
   pan_pack(&ab[p->attribute_buffer_count], ATTRIBUTE_BUFFER, cfg)
      ;
   struct mali_attribute_packed *ar = attrs.cpu;
   for (unsigned i = 0; i < MAX2(nr_attrs, 1); i++) {
      if (i < p->attribute_count && p->attrs[i].format != 0) {
         const struct mm_vertex_attribute *a = &p->attrs[i];
         pan_pack(&ar[i], ATTRIBUTE, cfg) {
            cfg.buffer_index = a->buffer;
            cfg.format = GENX(pan_format_from_pipe_format)(mm_vertex_pipe_format(a->format))->hw;
            cfg.offset = a->offset + misalign[a->buffer];
         }
      } else {
         pan_pack(&ar[i], ATTRIBUTE, cfg)
            cfg.format = MALI_PACK_FMT(CONSTANT, 0000, L);
      }
   }

   /* Varying buffers (panfrost_bi_emit_varying_descriptor): the general section, then the positions; the records
    * that point into them were packed with the pipeline. */
   struct mali_attribute_buffer_packed *vb = vary_bufs.cpu;
   /* the VS writes at the vertex id, from 0; instances `padded` apart (PanVK: padded x instances; `first` more kept) */
   const unsigned count = first + (instances > 1 ? padded * instances : range);
   memset(&vb[nr_vary_bufs], 0, sizeof(*vb));
   if (p->present & BITFIELD_BIT(PAN_VARY_GENERAL)) {
      if (!mm_varying_buffer(pass, &vb[mm_varying_index(p->present, PAN_VARY_GENERAL)], p->general_stride, count))
         return false;
   }
   const uint64_t positions =
      mm_varying_buffer(pass, &vb[mm_varying_index(p->present, PAN_VARY_POSITION)], sizeof(float) * 4, count);
   if (!positions)
      return false;
   uint64_t psiz = 0;
   if (p->present & BITFIELD_BIT(PAN_VARY_PSIZ)) {
      psiz = mm_varying_buffer(pass, &vb[mm_varying_index(p->present, PAN_VARY_PSIZ)], 2, count);
      if (!psiz)
         return false;
   }
   /* a point's size: the function's point_size (fp16, per vertex), or Metal's default of one pixel */
   const bool size_array = d->primitive == MM_PRIM_POINT && psiz;
   if (pass->dbg_draws < ARRAY_SIZE(pass->dbg_positions)) {
      pass->dbg_positions[pass->dbg_draws] = positions;
      pass->dbg_counts[pass->dbg_draws++] = count;
   }

   pan_cast_and_pack(viewport.cpu, VIEWPORT, cfg) {
      cfg.scissor_minimum_x = s->minx;
      cfg.scissor_minimum_y = s->miny;
      cfg.scissor_maximum_x = s->maxx;
      cfg.scissor_maximum_y = s->maxy;
      cfg.minimum_z = s->minz;
      cfg.maximum_z = s->maxz;
   }

   /* jm_launch_draw(), non-IDVS: the vertex job shades the range, from `first`, once an instance. */
   struct mali_invocation_packed invocation;
   if (instances > 1) {
      pan_pack_work_groups_compute(&invocation, 1, range, instances, 1, 1, 1, true, false);
   } else {
      pan_pack(&invocation, INVOCATION, cfg) {
         cfg.invocations = range - 1;
         cfg.size_y_shift = 0;
         cfg.size_z_shift = 0;
         cfg.workgroups_x_shift = 0;
         cfg.workgroups_y_shift = 0;
         cfg.workgroups_z_shift = 32;
         cfg.thread_group_split = MALI_SPLIT_MIN_EFFICIENT;
      }
   }

   memcpy(pan_section_ptr(vertex.cpu, COMPUTE_JOB, INVOCATION), &invocation, pan_size(INVOCATION));
   pan_section_pack(vertex.cpu, COMPUTE_JOB, PARAMETERS, cfg) {
      cfg.job_task_split = 5;
   }
   pan_section_pack(vertex.cpu, COMPUTE_JOB, DRAW, cfg) {
      cfg.state = p->vs_rsd;
      cfg.attributes = attrs.gpu;
      cfg.attribute_buffers = attr_bufs.gpu;
      cfg.varyings = p->vs_varying_count ? p->varyings : 0;
      cfg.varying_buffers = cfg.varyings ? vary_bufs.gpu : 0;
      cfg.thread_storage = pass->tls.gpu;
      cfg.offset_start = first; /* both jobs, as panvk: the vertex job shades the vertices the tiler reads */
      cfg.instance_size = instances > 1 ? padded : 1;
      cfg.uniform_buffers = s->ubos[0];
      cfg.textures = s->textures[0];
      cfg.samplers = s->samplers[0];
      cfg.push_uniforms = s->push[0];
   }

   memcpy(pan_section_ptr(tiler.cpu, TILER_JOB, INVOCATION), &invocation, pan_size(INVOCATION));
   pan_section_pack(tiler.cpu, TILER_JOB, PRIMITIVE, cfg) {
      cfg.draw_mode = s->mode;
      cfg.first_provoking_vertex = true; /* Metal's flat varyings take the first vertex */
      cfg.low_depth_cull = true;
      cfg.high_depth_cull = true;
      cfg.index_count = d->vertex_count;
      if (d->index_size) {
         /* panvk's direct indexed draw: the indices, and the offset that takes index `first - base_vertex` to the
          * vertex job's first vertex. */
         cfg.index_type = d->index_size == 4 ? MALI_INDEX_TYPE_UINT32 : MALI_INDEX_TYPE_UINT16;
         cfg.indices = d->index_gpu;
         cfg.base_vertex_offset = (int64_t)d->base_vertex - first;
         if (d->primitive == MM_PRIM_LINE_STRIP || d->primitive == MM_PRIM_TRIANGLE_STRIP)
            cfg.primitive_restart = MALI_PRIMITIVE_RESTART_IMPLICIT;
      } else {
         cfg.index_type = MALI_INDEX_TYPE_NONE;
      }
      cfg.job_task_split = 6;
      cfg.secondary_shader = false;
      if (size_array)
         cfg.point_size_array_format = MALI_POINT_SIZE_ARRAY_FORMAT_FP16;
   }
   pan_section_pack(tiler.cpu, TILER_JOB, PRIMITIVE_SIZE, cfg) {
      if (size_array)
         cfg.size_array = psiz;
      else
         cfg.fixed_sized = 1.0f; /* Metal draws lines one pixel wide, and points one pixel without point_size */
   }
   /* MM_DEPTH: in a pass with a depth or a stencil attachment the draw's own RENDERER_STATE and BLENDs, with its
    * depth/stencil state (PanVK makes one a draw whose state changed; so here: the last one again for the same
    * pipeline and state) */
   uint64_t fs_rsd = p->fs_rsd;
   if (pass->z_image || pass->s_image) {
      if (pass->zs_last_rsd && pass->zs_last_pipeline == p && !memcmp(&pass->zs_last, &d->zs, sizeof(d->zs))) {
         fs_rsd = pass->zs_last_rsd;
      } else {
         struct pan_ptr t = pan_pool_alloc_desc_aggregate(&pass->pool.base, PAN_DESC(RENDERER_STATE),
                                                          PAN_DESC_ARRAY(p->rt_count, BLEND));
         if (!t.cpu)
            return false;
         struct mali_renderer_state_packed rsd;
         mm_fs_rsd(p, &d->zs, pass->z_image != NULL, pass->s_image != NULL,
                   pass->layout.z_format == PIPE_FORMAT_Z32_FLOAT, &rsd);
         memcpy(t.cpu, &rsd, sizeof(rsd));
         memcpy((char *)t.cpu + pan_size(RENDERER_STATE), (const char *)p->fs_rsd_cpu + pan_size(RENDERER_STATE),
                p->rt_count * pan_size(BLEND));
         fs_rsd = pass->zs_last_rsd = t.gpu;
         pass->zs_last_pipeline = p;
         memset(&pass->zs_last, 0, sizeof(pass->zs_last)); /* its padding too: compared whole */
         pass->zs_last = d->zs;
         pass->zs_states++;
      }
   }
   pan_section_pack(tiler.cpu, TILER_JOB, TILER, cfg) {
      cfg.address = pass->tiler_ctx_desc.gpu;
   }
   pan_section_pack(tiler.cpu, TILER_JOB, PADDING, cfg)
      ;
   pan_section_pack(tiler.cpu, TILER_JOB, DRAW, cfg) {
      /* Metal's winding is the one seen in the target, as Vulkan's: panvk's mapping, with our y flip in the viewport
       * transform before the tiler sees the positions. */
      cfg.cull_front_face = d->cull_front;
      cfg.cull_back_face = d->cull_back;
      cfg.front_face_ccw = d->front_ccw;
      cfg.position = positions;
      cfg.state = fs_rsd;
      cfg.viewport = viewport.gpu;
      cfg.varyings = p->fs_varying_count ? p->varyings + pan_size(ATTRIBUTE) * p->vs_varying_count : 0;
      cfg.varying_buffers = cfg.varyings ? vary_bufs.gpu : 0;
      cfg.thread_storage = pass->tls.gpu;
      cfg.offset_start = first;
      cfg.instance_size = instances > 1 ? padded : 1;
      /* panvk_emit_tiler_dcd: the primitives of an instance, padded as a vertex count is */
      cfg.instance_primitive_size = pan_padded_vertex_count(
         DIV_ROUND_UP(instances > 1 ? padded : d->vertex_count, mm_vertices_per_prim(d->primitive)));
      cfg.uniform_buffers = s->ubos[1];
      cfg.textures = s->textures[1];
      cfg.samplers = s->samplers[1];
      cfg.push_uniforms = s->push[1];
   }

   const unsigned vertex_index =
      pan_jc_add_job(&pass->vtc_jc, MALI_JOB_TYPE_VERTEX, false, false, 0, 0, &vertex, false);
   if (!mm_sw.no_tiler) /* MM_NO_TILER: the vertex jobs alone (an experiment: nothing is drawn) */
      pan_jc_add_job(&pass->vtc_jc, MALI_JOB_TYPE_TILER, false, false, vertex_index, 0, &tiler, false);
   if (pass->dbg_draws && pass->dbg_draws <= ARRAY_SIZE(pass->dbg_tiler_job)) {
      pass->dbg_vertex_job[pass->dbg_draws - 1] = vertex.gpu;
      pass->dbg_tiler_job[pass->dbg_draws - 1] = tiler.gpu;
   }
   mm_pass_note_draw(pass, s, vertex.gpu, tiler.gpu, padded, mm_sw.no_tiler ? 1 : 2);
   return true;
}
#endif

/* The vertices an indexed draw shades, [*first, *first + *range): the range of its indices, read here on the CPU as
 * PanVK's STARBITE_PANVK_CPU_DIRECT path does (no helper jobs). Strips restart at the all-ones index, which Metal
 * always enables. False with mm_set_error, or with *range 0: nothing to draw. */
static bool
mm_draw_indices(struct mm_pass *pass, const struct mm_draw *d, uint32_t *first, uint32_t *range)
{
   if (!d->index_cpu) {
      mm_set_error("mali-metal: not supported: indices the CPU cannot read (a private index buffer)");
      return false;
   }
   pass->stats.index_read_bytes += (uint64_t)d->vertex_count * d->index_size;
   const bool strip = d->primitive == MM_PRIM_LINE_STRIP || d->primitive == MM_PRIM_TRIANGLE_STRIP;
   const uint32_t restart = d->index_size == 2 ? UINT16_MAX : UINT32_MAX;
   uint32_t lo = UINT32_MAX, hi = 0;
   for (uint32_t i = 0; i < d->vertex_count; i++) {
      uint32_t v;
      if (d->index_size == 2) {
         uint16_t h;
         memcpy(&h, (const char *)d->index_cpu + 2 * i, 2);
         v = h;
      } else {
         memcpy(&v, (const char *)d->index_cpu + 4 * i, 4);
      }
      if (strip && v == restart)
         continue;
      lo = MIN2(lo, v);
      hi = MAX2(hi, v);
   }
   *range = 0;
   if (lo > hi)
      return true; /* restarts only: nothing to draw */
   const int64_t f = (int64_t)lo + d->base_vertex;
   if (f < 0 || f + (hi - lo) >= INT32_MAX) {
      mm_set_error("mali-metal: base vertex %d moves index %u to vertex %lld", d->base_vertex, lo, (long long)f);
      return false;
   }
   *first = (uint32_t)f;
   *range = hi - lo + 1;
   return true;
}

/* Whether the draw needs the range of its indices. Bifrost v6 does: its vertex job shades a range. The Mali-G77's
 * tiler asks for the vertices it finds in the index buffer itself, so there the range only bounds what is cleaned out
 * of the processor's cache, which a buffer of the driver's own does not need: reading a draw's indices back out of
 * write-combined memory costs more than the rest of the draw. */
static bool
mm_draw_wants_range(const struct mm_pass *pass, const struct mm_draw *d)
{
   const struct mm_gpu *gpu = pass->dev->gpu;
   if (PAN_ARCH < 9 || !gpu->ops->is_imported)
      return PAN_ARCH < 9 || d->index_cpu;
   if (!d->index_cpu)
      return false;
   for (unsigned b = 0; b < d->pipeline->attribute_buffer_count; b++)
      if (gpu->ops->is_imported(gpu->impl, d->vertex_buffers[b]))
         return true;
   u_foreach_bit(i, d->pipeline->vs.device_buffers & d->pipeline->vs.dev_known)
      if (d->buffers[0][i].gpu && gpu->ops->is_imported(gpu->impl, d->buffers[0][i].gpu))
         return true;
   return false;
}

/* MM_SAY=TEXT (MM_SAY=all: every one): the draws whose functions' names have TEXT in them, each different one once: what
 * they draw into and read */
static void
mm_say_draw(const struct mm_draw *d)
{
   static const char *text;
   static uint32_t said[512]; /* (the lines' hashes; two that meet in a slot say each other again, no more) */
   char line[700];
   if (!text) {
      text = getenv("MM_SAY");
      text = text ? text : "";
   }
   if (!text[0] || (strcmp(text, "all") != 0 && !strstr(d->pipeline->label, text)))
      return;
   int at = snprintf(line, sizeof(line), "draw: %s: into", d->pipeline->label);
   for (unsigned i = 0; i < d->pipeline->rt_count && at < (int)sizeof(line) - 80; i++)
      at += snprintf(line + at, sizeof(line) - at, " %s", util_format_short_name(d->pipeline->rt_formats[i]));
   at += snprintf(line + at, sizeof(line) - at, " reads");
   for (unsigned i = 0; i < d->texture_count && at < (int)sizeof(line) - 100; i++) {
      const struct mm_image *t = d->textures[i];
      if (t)
         at += snprintf(line + at, sizeof(line) - at, " %u: %s as %s %ux%u%s;", i, util_format_short_name(t->image.props.format),
                        util_format_short_name(t->view.format), t->image.props.extent_px.width, t->image.props.extent_px.height,
                        drm_is_afbc(t->image.props.modifier) ? " AFBC" : "");
   }
   uint32_t hash = 2166136261u;
   for (const char *c = line; *c; c++)
      hash = (hash ^ (uint8_t)*c) * 16777619u;
   if (__atomic_exchange_n(&said[hash % ARRAY_SIZE(said)], hash, __ATOMIC_RELAXED) != hash)
      mm_log("%s", line);
}

bool
mm_pass_draw(struct mm_pass *pass, const struct mm_draw *d)
{
   const struct mm_pipeline *p = d->pipeline;
   if (pass->ended) {
      mm_set_error("mali-metal: a draw after the pass ended");
      return false;
   }
   if (!p) {
      mm_set_error("mali-metal: a draw without a render pipeline state");
      return false;
   }
   for (unsigned rt = 0; rt < MM_MAX_COLORS; rt++) {
      const enum pipe_format pass_format = rt < pass->layout.rt_count ? pass->layout.rt_formats[rt] : PIPE_FORMAT_NONE;
      if (p->rt_formats[rt] != pass_format) {
         mm_set_error("mali-metal: the pipeline's colour attachment %u format is not the pass's", rt);
         return false;
      }
   }
   if (p->sample_count != pass->layout.sample_count) {
      mm_set_error("mali-metal: the pipeline's sample count (%u) is not the pass's (%u)", p->sample_count,
                   pass->layout.sample_count);
      return false;
   }
   if (p->z_format != pass->layout.z_format || p->s_format != pass->layout.s_format) {
      mm_set_error("mali-metal: the pipeline's depth or stencil attachment format is not the pass's (%s/%s, the "
                   "pass %s/%s)", util_format_short_name(p->z_format), util_format_short_name(p->s_format),
                   util_format_short_name(pass->layout.z_format), util_format_short_name(pass->layout.s_format));
      return false;
   }
   const enum mali_draw_mode mode = mm_draw_mode(d->primitive);
   if (mode == MALI_DRAW_MODE_NONE) {
      mm_set_error("mali-metal: not supported: primitive %u", d->primitive);
      return false;
   }
   if (d->vertex_count == 0)
      return true; /* Metal draws nothing, and so do we */
   mm_say_draw(d);
   if (mm_sw.any && mm_switch_skips(pass, p, d))
      return true;
   const struct {
      const char *name;
      const struct pan_shader_info *info;
      struct mm_image *const *textures;
      struct mm_sampler *const *samplers;
      uint32_t texture_count, sampler_count;
   } stage_tex[2] = {
      {"vertex", &p->vs.info, d->vs_textures, d->vs_samplers, d->vs_texture_count, d->vs_sampler_count},
      {"fragment", &p->fs.info, d->textures, d->samplers, d->texture_count, d->sampler_count},
   };
   for (unsigned s = 0; s < 2; s++) {
      if (stage_tex[s].texture_count < stage_tex[s].info->texture_count ||
          stage_tex[s].sampler_count < stage_tex[s].info->sampler_count) {
         mm_set_error("mali-metal: the %s function samples %u textures with %u samplers; the draw binds %u and %u",
                      stage_tex[s].name, stage_tex[s].info->texture_count, stage_tex[s].info->sampler_count,
                      stage_tex[s].texture_count, stage_tex[s].sampler_count);
         return false;
      }
   }
   struct mm_draw vd;
   bool copied = false;
   for (unsigned b = 0; b < p->attribute_buffer_count; b++) {
      if (!d->vertex_buffers[b] && d->vertex_bytes[b] && d->vertex_buffer_size[b]) {
         /* setVertexBytes (CoreAnimation's quads): the bytes into the pass, as panvk's push of a CPU buffer */
         if (!copied) {
            vd = *d;
            d = &vd;
            copied = true;
         }
         struct pan_ptr t = pan_pool_alloc_aligned(&pass->pool.base, ALIGN_POT(vd.vertex_buffer_size[b], 64), 64);
         if (!t.cpu) {
            mm_set_error("mali-metal: out of memory for %llu bytes of vertices",
                         (unsigned long long)vd.vertex_buffer_size[b]);
            return false;
         }
         memcpy(t.cpu, vd.vertex_bytes[b], vd.vertex_buffer_size[b]);
         vd.vertex_buffers[b] = t.gpu;
      }
      if (!d->vertex_buffers[b]) {
         mm_set_error("mali-metal: vertex buffer %u is not bound", b);
         return false;
      }
   }

   const uint32_t instances = MAX2(d->instance_count, 1);
   struct mm_draw_state st = {.d = d, .p = p, .mode = mode, .instances = instances};

   /* The viewport (MTLViewport: y down in the target, NDC y up); without one, the whole target */
   const double vx = d->viewport[2] > 0 ? d->viewport[0] : 0, vy = d->viewport[2] > 0 ? d->viewport[1] : 0;
   const double vw = d->viewport[2] > 0 ? d->viewport[2] : pass->layout.width_px;
   const double vh = d->viewport[2] > 0 ? d->viewport[3] : pass->layout.height_px;
   const double zn = d->viewport[2] > 0 ? d->viewport[4] : 0.0, zf = d->viewport[2] > 0 ? d->viewport[5] : 1.0;

   /* Viewport and scissor (panfrost_emit_viewport): inclusive maxima, clamped to the target. */
   unsigned minx = MIN2(pass->layout.width_px, (unsigned)MAX2(vx, 0.0));
   unsigned miny = MIN2(pass->layout.height_px, (unsigned)MAX2(vy, 0.0));
   unsigned maxx = MIN2(pass->layout.width_px, (unsigned)MAX2(vx + vw, 0.0));
   unsigned maxy = MIN2(pass->layout.height_px, (unsigned)MAX2(vy + vh, 0.0));
   if (d->scissor[2]) {
      minx = MAX2(minx, d->scissor[0]);
      miny = MAX2(miny, d->scissor[1]);
      maxx = MIN2(maxx, d->scissor[0] + d->scissor[2]);
      maxy = MIN2(maxy, d->scissor[1] + d->scissor[3]);
   }
   if (minx >= maxx || miny >= maxy)
      return true; /* the scissor culls everything: Metal draws nothing */
   st.minx = minx;
   st.miny = miny;
   st.maxx = maxx - 1;
   st.maxy = maxy - 1;
   st.minz = MIN2(zn, zf);
   st.maxz = MAX2(zn, zf);

   /* The vertices the draw shades, [first, first + range): Metal's for a plain draw, the range of its indices for an
    * indexed one. */
   uint32_t first = d->vertex_start, range = d->vertex_count;
   if (d->index_size) {
      if (d->index_size != 2 && d->index_size != 4) {
         mm_set_error("mali-metal: not supported: %u-byte indices", d->index_size);
         return false;
      }
      if (!d->index_gpu) {
         mm_set_error("mali-metal: not supported: indices the CPU cannot read (a private index buffer)");
         return false;
      }
      if (mm_draw_wants_range(pass, d)) {
         if (!mm_draw_indices(pass, d, &first, &range))
            return false;
         if (!range)
            return true;
      } else {
         first = range = 0; /* not known, and nothing asks */
      }
   }

   st.first = first;
   st.range = range;
   if (PAN_ARCH < 9 && instances > 1 && (uint64_t)pan_padded_vertex_count(range) * instances + first >= INT32_MAX) {
      mm_set_error("mali-metal: %u instances of %u vertices", instances, range);
      return false;
   }

   struct pan_pool *pool = &pass->pool.base;
   /* Push uniforms: the vertex function's viewport transform (MTLViewport: y down in the target, NDC y up), then
    * any constant the compiler promoted. */
   for (unsigned stage = 0; stage < 2; stage++) {
      const struct pan_shader_info *info = stage ? &p->fs.info : &p->vs.info;
      if (!info->fau.count)
         continue;
      const unsigned words = ALIGN_POT(info->fau.count, 2);
      struct pan_ptr t = pan_pool_alloc_aligned(pool, words * 4, 16);
      if (!t.cpu)
         return false;
      uint32_t *w = t.cpu;
      memset(w, 0, words * 4);
      if (stage == 0) {
         const float sysvals[8] = {vw / 2, -vh / 2, zf - zn, 0, vx + vw / 2, vy + vh / 2, zn, 0};
         memcpy(w, sysvals, MIN2(sizeof(sysvals), words * 4));
         if (words > 3)
            w[3] = PAN_ARCH >= 9 ? 0 : first; /* raw vertex offset: Metal's vertexStart, or the lowest index plus baseVertex, as PanVK */
         if (words > 7)
            w[7] = d->base_instance; /* base instance: the front end adds it to [[instance_id]] */
      } else {
         memcpy(w, d->blend_color, MIN2(sizeof(d->blend_color), words * 4)); /* MM_FS_FAU_WORDS: a blend shader's */
      }
      pan_fau_foreach_imm(&info->fau, i)
         w[i] = info->fau.words[i].constant;
      st.push[stage] = t.gpu;
   }

   /* Textures and samplers: tables of the descriptors packed when the objects were made, one pair per stage. */
   for (unsigned s = 0; s < 2; s++) {
      const struct pan_shader_info *info = stage_tex[s].info;
      if (info->texture_count) {
         struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->texture_count, TEXTURE);
         if (!t.cpu)
            return false;
         for (unsigned i = 0; i < info->texture_count; i++) {
            const struct mm_image *img = stage_tex[s].textures[i];
            if (!img) {
               mm_set_error("mali-metal: %s texture %u is not bound", stage_tex[s].name, i);
               return false;
            }
            if (img->memoryless) {
               mm_set_error("mali-metal: %s texture %u is memoryless (a target read with [[color(n)]], not sampled)",
                            stage_tex[s].name, i);
               return false;
            }
            memcpy((char *)t.cpu + i * pan_size(TEXTURE), &img->texture, pan_size(TEXTURE));
         }
         st.textures[s] = t.gpu;
      }
      if (info->sampler_count) {
         struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->sampler_count, SAMPLER);
         if (!t.cpu)
            return false;
         for (unsigned i = 0; i < info->sampler_count; i++) {
            if (!stage_tex[s].samplers[i]) {
               mm_set_error("mali-metal: %s sampler %u is not bound", stage_tex[s].name, i);
               return false;
            }
            memcpy((char *)t.cpu + i * pan_size(SAMPLER), &stage_tex[s].samplers[i]->packed, pan_size(SAMPLER));
         }
         st.samplers[s] = t.gpu;
      }
   }

   /* Constant buffers: each stage's uniform buffer table by Metal buffer index (panfrost_emit_const_buf, without its
    * sysval UBO: ours are pushed). The compiler pushes none of them (no pushable_ubos), so every load reads the table.
    * Bytes the GPU cannot read in place (setBytes:, or an offset off 16 bytes) are copied into the pass. */
   /* P6: what the GPU reads in place of each constant buffer (mm_pass_use below); a copied one it does not read */
   uint32_t ubo_in_place[2] = {0}, ubo_gpu_read[2][MM_MAX_BUFFERS];
   for (unsigned stage = 0; stage < 2; stage++) {
      const struct pan_shader_info *info = stage ? &p->fs.info : &p->vs.info;
      if (!info->ubo_count)
         continue;
      struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->ubo_count, MM_UBO_RECORD);
      if (!t.cpu)
         return false;
      /* The slots below the highest that the function does not read (a vertex buffer's index, say): 16 zero bytes. */
      const uint32_t used = info->ubo_mask & BITFIELD_MASK(info->ubo_count);
      if (used != BITFIELD_MASK(info->ubo_count)) {
         if (!pass->zero_ubo_gpu) {
            struct pan_ptr z = pan_pool_alloc_aligned(pool, 16, 16);
            if (!z.cpu)
               return false;
            memset(z.cpu, 0, 16);
            pass->zero_ubo_gpu = z.gpu;
         }
         for (unsigned i = 0; i < info->ubo_count; i++) {
            mm_pack_ubo(t.cpu, i, pass->zero_ubo_gpu, 16);
         }
      }
      const struct mm_shader *sh = stage ? &p->fs : &p->vs;
      u_foreach_bit(i, used) {
         if ((int)i == sh->const_ubo) {
            mm_pack_ubo(t.cpu, i, sh->const_data, sh->const_size);
            continue;
         }
         if ((int)i == sh->table_ubo) {
            /* The driver's table (MM_KT_BUFFERS): each `device` buffer's address and length, as a kernel's. */
            struct pan_ptr table = pan_pool_alloc_aligned(pool, MM_KT_BYTES, 16);
            if (!table.cpu)
               return false;
            memset(table.cpu, 0, MM_KT_BYTES);
            u_foreach_bit(j, sh->texture_sizes) {
               const struct mm_image *img = j < stage_tex[stage].texture_count ? stage_tex[stage].textures[j] : NULL;
               if (!img) {
                  mm_set_error("mali-metal: the %s function queries the size of texture %u, which the draw does not "
                               "bind", stage ? "fragment" : "vertex", j);
                  return false;
               }
               uint32_t entry[4];
               mm_texture_size_entry(img, entry);
               memcpy((uint8_t *)table.cpu + MM_KT_TEXTURES + 16 * j, entry, sizeof(entry));
            }
            u_foreach_bit(j, sh->device_buffers) {
               const struct mm_buffer_binding *b =
                  (d->buffer_mask_valid && !((d->buffer_mask[stage] >> j) & 1)) ? NULL : &d->buffers[stage][j];
               uint64_t addr = b ? b->gpu : 0;
               if (!b || !b->size) {
                  mm_set_error("mali-metal: the %s function uses device buffer %u, which the draw does not bind",
                               stage ? "fragment" : "vertex", j);
                  return false;
               }
               if (!addr) { /* setVertexBytes: and its kind: the bytes, copied into the pass */
                  const uint32_t aligned = ALIGN_POT(b->size, 16);
                  struct pan_ptr c = pan_pool_alloc_aligned(pool, aligned, 16);
                  if (!c.cpu)
                     return false;
                  memcpy(c.cpu, b->cpu, b->size);
                  if (aligned > b->size)
                     memset((uint8_t *)c.cpu + b->size, 0, aligned - b->size);
                  addr = c.gpu;
               }
               const uint32_t entry[4] = {(uint32_t)addr, (uint32_t)(addr >> 32), b->size, 0};
               memcpy((uint8_t *)table.cpu + MM_KT_BUFFERS + 16 * j, entry, sizeof(entry));
            }
            mm_pack_ubo(t.cpu, i, table.gpu, MM_KT_BYTES);
            continue;
         }
         const struct mm_buffer_binding *b =
            (i < MM_MAX_BUFFERS && (!d->buffer_mask_valid || ((d->buffer_mask[stage] >> i) & 1)))
               ? &d->buffers[stage][i]
               : NULL;
         if (!b || !b->size) {
            mm_set_error("mali-metal: the %s function reads constant buffer %u, which the draw does not bind",
                         stage ? "fragment" : "vertex", i);
            return false;
         }
         uint32_t size = MIN2(b->size, 16u << 12); /* the descriptor's 4096 16-byte entries */
         uint64_t addr = b->gpu;
         if (!addr || (addr & 15)) {
            if (!b->cpu) {
               mm_set_error("mali-metal: not supported: constant buffer %u at an address off 16 bytes, not mapped", i);
               return false;
            }
            if (!(addr = mm_ubo_copy(pass, b, sh->ubo_read[i], &size)))
               return false;
         } else if (i < MM_MAX_BUFFERS) {
            ubo_in_place[stage] |= 1u << i;
            ubo_gpu_read[stage][i] = sh->ubo_read[i] ? MIN2(size, sh->ubo_read[i]) : size;
         }
         mm_pack_ubo(t.cpu, i, addr, size);
      }
      st.ubos[stage] = t.gpu;
   }

   if (!mm_draw_jobs(pass, &st))
      return false;

   /* What the draw reads (its textures, vertex buffers and buffers bound by address) and what its shaders may write
    * (a buffer, where a stage writes global memory), for the caller's cache maintenance of imported memory. The
    * copies the pass made (setBytes:, setVertexBytes:, a constant buffer off 16 bytes) are the pass's own memory.
    * P6: only the bytes the GPU reads -- the vertices drawn of a vertex buffer, what a function reads of a constant
    * buffer in place (air.buffer_size), nothing of a binding no function reads (a vertex descriptor's buffer is read
    * through its attributes) -- not the rest of each binding: Core Animation draws out of one 4.3 MiB no-copy buffer,
    * and P4's "sync why" (phone 2, 10 Dec) found the whole of it cleaned before every submit, idle or not. A
    * `device` buffer keeps its whole binding (the function indexes it) -- P8: unless it is a vertex function's read
    * at k x vertex_id + c (QuartzCore's fixed_vert_lph_spc; P7's "sync why", phone 2), bounded by the vertices. */
   for (unsigned i = 0; i < d->vs_texture_count; i++)
      mm_pass_use_image(pass, d->vs_textures[i], false, MM_VERTICES, MM_USE_TEXTURE, i);
   for (unsigned i = 0; i < d->texture_count; i++)
      mm_pass_use_image(pass, d->textures[i], false, MM_PIXELS, MM_USE_TEXTURE, i);
   if (d->index_size)
      mm_pass_use(pass, d->index_gpu, (uint64_t)d->vertex_count * d->index_size, false, MM_VERTICES, MM_USE_INDEX, 0);
   for (unsigned b = 0; b < p->attribute_buffer_count; b++) {
      if (d->vertex_bytes[b] || mm_sync_mutation == 2)
         continue;
      uint64_t lo = 0, hi = d->vertex_buffer_size[b];
      if (mm_sync_mutation != 1) {
         uint32_t end = 0; /* the furthest byte of a vertex its attributes read */
         for (unsigned a = 0; a < p->attribute_count; a++)
            if (p->attrs[a].format && p->attrs[a].buffer == b)
               end = MAX2(end, p->attrs[a].offset +
                                  util_format_get_blocksize(mm_vertex_pipe_format(p->attrs[a].format)));
         const uint64_t stride = b < ARRAY_SIZE(p->buffer_stride) ? p->buffer_stride[b] : 0;
         if (range) {
            lo = stride * first;
            hi = MIN2(hi, end ? stride * (first + range - 1) + end : 0);
         } else if (!end) {
            hi = 0; /* no attribute reads it */
         }
      }
      if (lo < hi)
         mm_pass_use(pass, d->vertex_buffers[b] + lo, hi - lo, false, MM_VERTICES, MM_USE_VERTEX, b);
   }
   for (unsigned s = 0; s < 2; s++) {
      const struct mm_shader *sh = s ? &p->fs : &p->vs;
      const uint32_t mask = d->buffer_mask_valid ? d->buffer_mask[s] : BITFIELD_MASK(MM_MAX_BUFFERS);
      u_foreach_bit(i, mask) {
         if (i >= MM_MAX_BUFFERS || !d->buffers[s][i].size || !d->buffers[s][i].gpu)
            continue;
         const bool device = (sh->device_buffers >> i) & 1;
         uint64_t size = d->buffers[s][i].size, lo = 0;
         if (!device && mm_sync_mutation != 1)
            size = (ubo_in_place[s] >> i) & 1 ? ubo_gpu_read[s][i] : 0;
         if (device && !s && range && ((sh->dev_known >> i) & 1) && mm_dev_mutation != 1 && mm_sync_mutation != 1) {
            /* P8: a vertex function's device buffer, read at k x vertex_id + c: the vertices this draw shades */
            lo = (uint64_t)sh->dev_kmin[i] * first + sh->dev_cmin[i];
            size = MIN2(size, (uint64_t)sh->dev_kmax[i] * (first + range - 1) + sh->dev_end[i]);
            size = size > lo ? size - lo : 0;
         }
         if (size)
            mm_pass_use(pass, d->buffers[s][i].gpu + lo, size, sh->info.writes_global && device, s ? MM_PIXELS : MM_VERTICES,
                        device ? (s ? MM_USE_FS_DEVICE : MM_USE_VS_DEVICE) : (s ? MM_USE_FS_CONSTANT : MM_USE_VS_CONSTANT),
                        i);
      }
   }
   pass->max_tls = MAX3(pass->max_tls, p->vs.info.tls_size, p->fs.info.tls_size);
   for (unsigned rt = 0; rt < p->rt_count && rt < MM_MAX_COLORS; rt++) {
      if (p->rt_formats[rt] == PIPE_FORMAT_NONE)
         continue;
      if (((p->fs.info.outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1) && p->blend[rt].color_mask != 0)
         pass->rt_written_mask |= BITFIELD_BIT(rt);
      if (p->blend[rt].load_destination || ((p->fs.info.fs.outputs_read >> (FRAG_RESULT_DATA0 + rt)) & 1))
         pass->rt_read_mask |= BITFIELD_BIT(rt);
   }
   pass->draws++;
   /* a packet a vertex, were none shared, 16 bytes more a vertex for the lists of polygons, and a page a draw */
   pass->heap_need += (uint64_t)d->vertex_count * MAX2(d->instance_count, 1) * (p->vs_layout.generic_size_B + 32) + 4096;
   return true;
}

static struct pan_kmod_dev_props mm_wls_props(const struct mm_gpu *gpu);

/* Scratch for the pass's spills, as panvk_per_arch(cmd_close_batch): once the pass's draws are known, memory for the
 * largest spill of a thread times every thread the cores run at once, and the thread storage descriptor the vertex and
 * tiler jobs point at written again with it (a v6 framebuffer has none of its own). Without this a shader that spills
 * stores through address 0. */
static bool
mm_pass_scratch(struct mm_pass *pass)
{
   if (!pass->max_tls)
      return true;
   const struct pan_kmod_dev_props props = mm_wls_props(pass->dev->gpu);
   const unsigned size =
      pan_get_total_stack_size(pass->max_tls, pan_query_thread_tls_alloc(&props), pan_query_core_id_range(&props));
   struct pan_ptr scratch = pan_pool_alloc_aligned(&pass->pool.base, size, 4096);
   if (!scratch.cpu) {
      mm_set_error("mali-metal: out of memory for %u bytes of scratch (the pass's shaders spill %u bytes a thread)",
                   size, pass->max_tls);
      return false;
   }
   pass->tls_info.tls.size = pass->max_tls;
   pass->tls_info.tls.ptr = pass->scratch = scratch.gpu;
   GENX(pan_emit_tls)(&pass->tls_info, pass->tls.cpu);
   return true;
}

static void mm_pass_fold_stats(struct mm_pass *pass);

bool
mm_pass_end(struct mm_pass *pass, uint64_t *vtc_jc, uint64_t *frag_jc)
{
   struct mm_device *dev = pass->dev;

   if (pass->ended) {
      mm_set_error("mali-metal: the pass has ended already");
      return false;
   }
   pass->ended = true;
   mm_pass_uses_finalize(pass);
   mm_pass_fold_stats(pass);
   if (pass->compute) { /* dispatches only: their chain, and no fragment job */
      *vtc_jc = pass->vtc_jc.first_job;
      *frag_jc = 0;
      mm_pass_barrier();
      return true;
   }

   if (!mm_pass_scratch(pass))
      return false;

   /* Render-pass load/store hygiene: on passes with draws, elide provably redundant pre-frame loads (and matching
    * stores) when no draw reads or writes the attachment, or when an unread attachment is not stored. Never elides
    * MTLLoadActionClear (clean tile write must still clear) or 0-draw passes. */
   const char *no_hygiene = getenv("MM_NO_LOAD_HYGIENE");
   if (pass->draws > 0 && (!no_hygiene || !no_hygiene[0] || no_hygiene[0] == '0')) {
      for (unsigned rt = 0; rt < pass->layout.rt_count; rt++) {
         if (pass->load.rts[rt].in_bounds_load != PAN_FB_LOAD_IMAGE)
            continue;
         const bool written = (pass->rt_written_mask & BITFIELD_BIT(rt)) != 0;
         const bool read = (pass->rt_read_mask & BITFIELD_BIT(rt)) != 0;
         if (!written && !read) {
            pass->load.rts[rt] = (struct pan_fb_load_target){0};
            pass->load_images[rt] = NULL;
            pass->store.rts[rt] = (struct pan_fb_store_target){0};
         } else if (!pass->store.rts[rt].store && !read) {
            pass->load.rts[rt] = (struct pan_fb_load_target){0};
            pass->load_images[rt] = NULL;
         }
      }
   }

   /* The framebuffer descriptor and its render target, by Mesa's own emitter (as panvk_vX_cmd_buffer.c). */
   /* with a depth or stencil attachment the ZS_CRC_EXTENSION sits between the two (panvk_vX_cmd_buffer.c) */
   const bool has_zs = pan_fb_has_zs(&pass->layout);
   const unsigned zs_offset = ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(ZS_CRC_EXTENSION));
   const unsigned rts_offset =
      ALIGN_POT(has_zs ? zs_offset + pan_size(ZS_CRC_EXTENSION) : pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET));
   const unsigned fbd_size = rts_offset + pass->layout.rt_count * pan_size(RENDER_TARGET);
   pass->fbd = pan_pool_alloc_aligned(&pass->pool.base, fbd_size, pan_alignment(FRAMEBUFFER));
   pass->frag_job = pan_pool_alloc_desc(&pass->pool.base, FRAGMENT_JOB);
   if (!pass->fbd.cpu || !pass->frag_job.cpu)
      return false;

   struct pan_fb_frame_shaders frame_shaders;
   if (!mm_pass_frame_shaders(pass, &frame_shaders))
      return false;

   const struct pan_fb_desc_info info = {
      .fb = &pass->layout,
      .frame_shaders = frame_shaders,
      .load = &pass->load,
      .store = &pass->store,
      .sample_pos_array_pointer = dev->sample_positions.gpu + pan_sample_positions_offset(pan_sample_pattern(pass->layout.sample_count)),
      .provoking_vertex_first = true,
      .layer = 0,
      .tls = &pass->tls_info,
      .tiler_ctx = &pass->tiler_ctx,
   };
   const struct pan_fb_descs descs = {
      .fbd = pass->fbd.cpu,
      .zs_crc = has_zs ? (void *)((char *)pass->fbd.cpu + zs_offset) : NULL,
      .rts = (void *)((char *)pass->fbd.cpu + rts_offset),
   };
   const uint64_t tagged_fbd = pass->fbd.gpu | GENX(pan_emit_fb_desc)(&info, &descs);

   /* panvk_cmd_prepare_fragment_job(). */
   pan_section_pack(pass->frag_job.cpu, FRAGMENT_JOB, PAYLOAD, payload) {
      payload.bound_min_x = pass->layout.tiling_area_px.min_x >> MALI_TILE_SHIFT;
      payload.bound_min_y = pass->layout.tiling_area_px.min_y >> MALI_TILE_SHIFT;
      payload.bound_max_x = pass->layout.tiling_area_px.max_x >> MALI_TILE_SHIFT;
      payload.bound_max_y = pass->layout.tiling_area_px.max_y >> MALI_TILE_SHIFT;
      payload.framebuffer = tagged_fbd;
   }
   struct pan_jc frag = {0};
   pan_jc_add_job(&frag, MALI_JOB_TYPE_FRAGMENT, false, false, 0, 0, &pass->frag_job, false);
   pass->jobs++;

   *vtc_jc = pass->vtc_jc.first_job;
   *frag_jc = frag.first_job;
   mm_pass_barrier();
   return true;
}

/* ---- compute (M3) ----------------------------------------------------------------------------------------- */

struct mm_kernel *
mm_kernel_new(struct mm_device *dev, const struct mm_air_function *fn)
{
   struct mm_kernel *k = calloc(1, sizeof(*k));
   if (!k) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   if (!mm_compile_air_kernel(dev, fn, k)) {
      free(k);
      return NULL;
   }
   return k;
}

void
mm_kernel_destroy(struct mm_kernel *k)
{
   free(k); /* its code and state stay in the device's pools, as a pipeline's */
}

void
mm_kernel_get_props(const struct mm_kernel *k, struct mm_kernel_props *out)
{
   uint32_t constant = k->cs.info.ubo_mask & ~BITFIELD_BIT(k->table_ubo);
   if (k->cs.const_ubo >= 0)
      constant &= ~BITFIELD_BIT(k->cs.const_ubo);
   *out = (struct mm_kernel_props){
      .static_threadgroup_bytes = k->static_wls,
      .threadgroup_arg = k->tg_arg,
      .threadgroup_arg_base = k->tg_arg_base,
      .device_buffers = k->device_buffers,
      .constant_buffers = constant,
      .textures = k->cs.info.texture_count,
      .samplers = k->cs.info.sampler_count,
      .images = (uint32_t)k->cs.info.images_used,
      .work_registers = k->cs.info.work_reg_count,
      .scratch_bytes = k->cs.info.tls_size,
   };
}

struct mm_pass *
mm_compute_begin(struct mm_device *dev)
{
   struct mm_pass *pass = calloc(1, sizeof(*pass));
   if (!pass) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   pass->dev = dev;
   pass->compute = true;
   mm_pool_init(&pass->pool, dev->gpu, 64 * 1024, false, "mm-compute");
   pass->pool.cache = &dev->bo_cache;
   return pass;
}

/* What the shader cores are, where the kernel did not say (mm_gpu): the most a part of the generation has -- 32 core
 * ids, 384 threads a core on v6 and 1024 on v9 (panfrost_kmod.c's defaults) -- which can only over-allocate local
 * storage. */
static struct pan_kmod_dev_props
mm_wls_props(const struct mm_gpu *gpu)
{
   struct pan_kmod_dev_props p = {
      .gpu_id = gpu->gpu_id,
      .shader_present = gpu->shader_present ? gpu->shader_present : 0xffffffffull,
      .max_threads_per_core = gpu->max_threads_per_core ? gpu->max_threads_per_core : PAN_ARCH >= 9 ? 1024 : 384,
      .max_tasks_per_core = MAX2(gpu->max_tasks_per_core, 1),
   };
   p.max_threads_per_wg = gpu->max_threads_per_wg ? gpu->max_threads_per_wg : p.max_threads_per_core;
   return p;
}

unsigned mm_image_mutation;

#if PAN_ARCH < 9
bool
mm_dispatch_job(struct mm_pass *pass, const struct mm_dispatch_state *s, struct pan_ptr *job)
{
   const uint32_t *g = s->groups, *l = s->group_size;
   *job = pan_pool_alloc_desc(&pass->pool.base, COMPUTE_JOB);
   if (!job->cpu)
      return false;
   /* panvk_per_arch(cmd_dispatch), direct. */
   pan_pack_work_groups_compute(pan_section_ptr(job->cpu, COMPUTE_JOB, INVOCATION), g[0], g[1], g[2], l[0], l[1], l[2],
                                false, false);
   pan_section_pack(job->cpu, COMPUTE_JOB, PARAMETERS, cfg) {
      cfg.job_task_split =
         util_logbase2_ceil(l[0] + 1) + util_logbase2_ceil(l[1] + 1) + util_logbase2_ceil(l[2] + 1);
   }
   pan_section_pack(job->cpu, COMPUTE_JOB, DRAW, cfg) {
      cfg.state = s->k->rsd;
      cfg.thread_storage = s->thread_storage;
      cfg.uniform_buffers = s->ubos;
      cfg.push_uniforms = s->push;
      cfg.textures = s->textures;
      cfg.samplers = s->samplers;
      cfg.attributes = s->images;
      cfg.attribute_buffers = s->image_buffers;
   }
   return true;
}
#endif

bool
mm_pass_dispatch(struct mm_pass *pass, const struct mm_dispatch *d)
{
   const struct mm_kernel *k = d->kernel;
   if (!pass->compute || pass->ended) {
      mm_set_error("mali-metal: a dispatch %s", pass->ended ? "after the pass ended" : "in a render pass");
      return false;
   }
   if (!k) {
      mm_set_error("mali-metal: a dispatch without a compute pipeline state");
      return false;
   }
   const uint32_t *g = d->groups, *l = d->group_size;
   if (!l[0] || !l[1] || !l[2] || (uint64_t)l[0] * l[1] * l[2] > MM_DISPATCH_MAX_THREADS) {
      mm_set_error("mali-metal: a threadgroup of %ux%ux%u threads (1 to %u)", l[0], l[1], l[2],
                   MM_DISPATCH_MAX_THREADS);
      return false;
   }
   if (!g[0] || !g[1] || !g[2])
      return true; /* an empty grid: Metal runs nothing */
   /* v6's INVOCATION packs the six counts minus one into 32 bits, each in ceil(log2) of them
    * (pan_pack_work_groups_compute); v9's payload has a field for each. */
   unsigned bits = 0;
   for (unsigned i = 0; i < 3; i++)
      bits += util_logbase2_ceil(l[i]) + util_logbase2_ceil(g[i]);
   if (PAN_ARCH < 9 && bits > 32) {
      mm_set_error("mali-metal: not supported: a grid of %ux%ux%u threadgroups of %ux%ux%u (more than the job's "
                   "32 bits of invocation)", g[0], g[1], g[2], l[0], l[1], l[2]);
      return false;
   }
   const struct pan_shader_info *info = &k->cs.info;
   if (d->texture_count < info->texture_count || d->sampler_count < info->sampler_count) {
      mm_set_error("mali-metal: the kernel samples %u textures with %u samplers; the dispatch binds %u and %u",
                   info->texture_count, info->sampler_count, d->texture_count, d->sampler_count);
      return false;
   }
   const uint32_t wls = k->static_wls + (k->tg_arg ? d->threadgroup_length : 0);
   if (wls > MM_DISPATCH_MAX_WLS) {
      mm_set_error("mali-metal: %u bytes of threadgroup memory (at most %u)", wls, MM_DISPATCH_MAX_WLS);
      return false;
   }
   struct pan_pool *pool = &pass->pool.base;

   /* The driver's table (MM_KT_*). */
   struct pan_ptr table = pan_pool_alloc_aligned(pool, MM_KT_BYTES, 16);
   if (!table.cpu)
      return false;
   memset(table.cpu, 0, MM_KT_BYTES);
   uint32_t *tw = table.cpu;
   memcpy(tw + MM_KT_GROUP_SIZE / 4, l, 12);
   memcpy(tw + MM_KT_GROUPS / 4, g, 12);
   u_foreach_bit(i, k->device_buffers) {
      const struct mm_buffer_binding *b = &d->buffers[i];
      uint64_t addr = b->gpu;
      if (!b->size) {
         mm_set_error("mali-metal: the kernel uses device buffer %u, which the dispatch does not bind", i);
         return false;
      }
      if (!addr) { /* setBytes: the bytes, copied into the pass; the kernel's writes to them go nowhere, as Metal's */
         struct pan_ptr c = pan_pool_alloc_aligned(pool, ALIGN_POT(b->size, 16), 16);
         if (!c.cpu)
            return false;
         memset(c.cpu, 0, ALIGN_POT(b->size, 16));
         memcpy(c.cpu, b->cpu, b->size);
         addr = c.gpu;
      }
      const uint32_t entry[4] = {(uint32_t)addr, (uint32_t)(addr >> 32), b->size, 0};
      memcpy(tw + (MM_KT_BUFFERS + 16 * i) / 4, entry, sizeof(entry));
   }

   u_foreach_bit(i, k->texture_sizes) {
      if (!d->textures[i]) {
         mm_set_error("mali-metal: the kernel queries the size of texture %u, which the dispatch does not bind", i);
         return false;
      }
      mm_texture_size_entry(d->textures[i], tw + (MM_KT_TEXTURES + 16 * i) / 4);
   }

   /* Textures and samplers, as a draw's. */
   uint64_t textures = 0, samplers = 0;
   if (info->texture_count) {
      struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->texture_count, TEXTURE);
      if (!t.cpu)
         return false;
      for (unsigned i = 0; i < info->texture_count; i++) {
         if (!d->textures[i] || d->textures[i]->memoryless) {
            mm_set_error("mali-metal: kernel texture %u is %s", i, d->textures[i] ? "memoryless" : "not bound");
            return false;
         }
         memcpy((char *)t.cpu + i * pan_size(TEXTURE), &d->textures[i]->texture, pan_size(TEXTURE));
      }
      textures = t.gpu;
   }
   if (info->sampler_count) {
      struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->sampler_count, SAMPLER);
      if (!t.cpu)
         return false;
      for (unsigned i = 0; i < info->sampler_count; i++) {
         if (!d->samplers[i]) {
            mm_set_error("mali-metal: kernel sampler %u is not bound", i);
            return false;
         }
         memcpy((char *)t.cpu + i * pan_size(SAMPLER), &d->samplers[i]->packed, pan_size(SAMPLER));
      }
      samplers = t.gpu;
   }

   /* MM_VISIBLE: the textures the kernel writes (and reads as images). A Bifrost v6 has them as attribute images, as
    * Gallium's panfrost has them (pan_cmdstream.c, emit_image_attribs and emit_image_bufs): attribute n is Metal
    * texture n, its buffer record 2n the level's memory and 2n+1 that record's continuation with the level's size
    * and row stride; one empty record ends the buffers. Valhall has a TEXTURE for each, of the one level. */
   uint64_t attributes = 0, attribute_buffers = 0;
   const uint32_t images = (uint32_t)info->images_used;
   if (info->images_used) {
      if (!mm_sw.visible || (info->images_used >> MM_MAX_TEXTURES) ||
          (PAN_ARCH < 9 && info->attribute_count != util_last_bit(images))) {
         mm_set_error("mali-metal: not supported: a kernel that writes textures (MM_VISIBLE=1 turns it on)");
         return false;
      }
      const unsigned n = util_last_bit(images);
#if PAN_ARCH >= 9
      struct pan_ptr a = pan_pool_alloc_desc_array(pool, n, TEXTURE);
      if (!a.cpu)
         return false;
      memset(a.cpu, 0, n * pan_size(TEXTURE));
#else
      struct pan_ptr a = pan_pool_alloc_desc_array(pool, n, ATTRIBUTE);
      struct pan_ptr ab = pan_pool_alloc_desc_array(pool, 2 * n + 1, ATTRIBUTE_BUFFER);
      if (!a.cpu || !ab.cpu)
         return false;
      struct mali_attribute_packed *attr = a.cpu;
      struct mali_attribute_buffer_packed *bufs = ab.cpu;
      memset(attr, 0, n * pan_size(ATTRIBUTE));
      memset(bufs, 0, (2 * n + 1) * pan_size(ATTRIBUTE_BUFFER));
#endif
      for (unsigned i = 0; i < n; i++) {
         if (!(images & BITFIELD_BIT(i))) {
#if PAN_ARCH < 9
            pan_pack(&attr[i], ATTRIBUTE, cfg) {
               cfg.buffer_index = 2 * i;
               cfg.format = MALI_PACK_FMT(CONSTANT, 0000, L);
            }
#endif
            continue;
         }
         const struct mm_image *img = (d->written >> i) & 1 ? d->textures[i] : NULL;
         if (!img || img->memoryless) {
            mm_set_error("mali-metal: the kernel writes texture %u, which %s", i,
                         img ? "is memoryless" : "the dispatch does not bind");
            return false;
         }
         /* an sRGB texture: its linear twin, the kernel converting by the table's bit (mm_lower_srgb_images) */
         const bool srgb = util_format_is_srgb(img->view.format) && mm_image_mutation != 3;
         const enum pipe_format format = srgb ? util_format_linear(img->view.format) : img->view.format;
         if (srgb)
            tw[MM_KT_SRGB / 4] |= BITFIELD_BIT(i);
         const unsigned level = img->view.first_level;
         const unsigned hw = GENX(pan_format_from_pipe_format)(format)->hw;
         if (img->view.dim != MALI_TEXTURE_DIMENSION_2D || img->image.props.nr_samples > 1 ||
             img->image.props.array_size > 1 || img->image.props.modifier != DRM_FORMAT_MOD_LINEAR ||
             img->view.swizzle[0] != PIPE_SWIZZLE_X || img->view.swizzle[1] != PIPE_SWIZZLE_Y ||
             img->view.swizzle[2] != PIPE_SWIZZLE_Z || img->view.swizzle[3] != PIPE_SWIZZLE_W ||
             util_format_is_srgb(format) || util_format_is_compressed(format) ||
             util_format_is_depth_or_stencil(format) || !hw) {
            mm_set_error("mali-metal: not supported: the kernel writes texture %u, which is not a 2D texture of one "
                         "sample and a linear colour format (%s)", i, util_format_short_name(format));
            return false;
         }
#if PAN_ARCH >= 9
         struct pan_image_view view = img->view;
         view.format = format;
         view.last_level = level;
         struct pan_ptr payload = pan_pool_alloc_aligned(pool, GENX(pan_texture_estimate_payload_size)(&view),
                                                         GENX(pan_texture_get_payload_alignment)(&view));
         if (!payload.cpu)
            return false;
         if (mm_image_mutation != 1)
            GENX(pan_storage_texture_emit)(&view, (struct mali_texture_packed *)a.cpu + i, &payload);
#else
         const struct pan_image_slice_layout *slice = &img->plane.layout.slices[level];
         pan_pack(&attr[i], ATTRIBUTE, cfg) {
            cfg.buffer_index = 2 * i;
            cfg.offset_enable = false;
            cfg.format = hw;
         }
         pan_pack(&bufs[2 * i], ATTRIBUTE_BUFFER, cfg) {
            cfg.type = MALI_ATTRIBUTE_TYPE_3D_LINEAR;
            cfg.pointer = img->plane.base + slice->offset_B;
            cfg.stride = util_format_get_blocksize(format);
            cfg.size = pan_image_mip_level_size(&img->image, 0, level);
         }
         if (mm_image_mutation == 1)
            continue;
         pan_cast_and_pack(&bufs[2 * i + 1], ATTRIBUTE_BUFFER_CONTINUATION_3D, cfg) {
            cfg.s_dimension = u_minify(img->image.props.extent_px.width, level);
            cfg.t_dimension = u_minify(img->image.props.extent_px.height, level);
            cfg.r_dimension = 1;
            cfg.row_stride = slice->tiled_or_linear.row_stride_B;
         }
#endif
      }
      attributes = mm_image_mutation == 2 ? 0 : a.gpu;
#if PAN_ARCH < 9
      attribute_buffers = mm_image_mutation == 2 ? 0 : ab.gpu;
#endif
   }

   /* Uniform buffers: the kernel's constant buffers by Metal index, its constant data, the driver's table. */
   uint64_t ubos = 0;
   if (info->ubo_count) {
      struct pan_ptr t = pan_pool_alloc_desc_array(pool, info->ubo_count, MM_UBO_RECORD);
      struct pan_ptr z = pan_pool_alloc_aligned(pool, 16, 16);
      if (!t.cpu || !z.cpu)
         return false;
      memset(z.cpu, 0, 16);
      for (unsigned i = 0; i < info->ubo_count; i++) {
         uint64_t addr = z.gpu;
         uint32_t size = 16;
         if ((int)i == k->table_ubo) {
            addr = table.gpu;
            size = MM_KT_BYTES;
         } else if ((int)i == k->cs.const_ubo) {
            addr = k->cs.const_data;
            size = k->cs.const_size;
         } else if (info->ubo_mask & BITFIELD_BIT(i)) {
            const struct mm_buffer_binding *b = i < MM_MAX_BUFFERS ? &d->buffers[i] : NULL;
            if (!b || !b->size) {
               mm_set_error("mali-metal: the kernel reads constant buffer %u, which the dispatch does not bind", i);
               return false;
            }
            size = MIN2(b->size, 16u << 12);
            addr = b->gpu;
            if (!addr || (addr & 15)) {
               if (!b->cpu) {
                  mm_set_error("mali-metal: not supported: constant buffer %u at an address off 16 bytes, not "
                               "mapped", i);
                  return false;
               }
               if (!(addr = mm_ubo_copy(pass, b, k->cs.ubo_read[i], &size)))
                  return false;
            }
         }
         mm_pack_ubo(t.cpu, i, addr, size);
      }
      ubos = t.gpu;
   }

   /* Push uniforms: what the compiler promoted to immediates. */
   uint64_t push = 0;
   if (info->fau.count) {
      const unsigned words = ALIGN_POT(info->fau.count, 2);
      struct pan_ptr t = pan_pool_alloc_aligned(pool, words * 4, 16);
      if (!t.cpu)
         return false;
      uint32_t *w = t.cpu;
      memset(w, 0, words * 4);
      pan_fau_foreach_imm(&info->fau, i)
         w[i] = info->fau.words[i].constant;
      push = t.gpu;
   }

   /* Thread storage, as panvk_per_arch(cmd_dispatch_prepare_tls) and cmd_close_batch: scratch for spills, and the
    * workgroup local storage (Metal's threadgroup memory) of as many workgroups as the cores run at once. One
    * descriptor a dispatch: PanVK gives each dispatch a batch of its own for this. */
   const struct pan_kmod_dev_props props = mm_wls_props(pass->dev->gpu);
   const unsigned core_id_range = pan_query_core_id_range(&props);
   struct pan_tls_info tls = {0};
   struct mm_dispatch_report rep = {0};
   struct pan_ptr tsd = pan_pool_alloc_desc(pool, LOCAL_STORAGE);
   if (!tsd.cpu)
      return false;
   if (info->tls_size) {
      tls.tls.size = info->tls_size;
      const unsigned size =
         pan_get_total_stack_size(info->tls_size, pan_query_thread_tls_alloc(&props), core_id_range);
      struct pan_ptr scratch = pan_pool_alloc_aligned(pool, size, 4096);
      if (!scratch.cpu)
         return false;
      tls.tls.ptr = rep.scratch = scratch.gpu;
   }
   if (wls) {
      const struct pan_compute_dim local = {l[0], l[1], l[2]}, dim = {g[0], g[1], g[2]};
      tls.wls.size = wls;
      tls.wls.instances = pan_calc_wls_instances(&local, &props, &dim);
      const unsigned total = pan_calc_total_wls_size(wls, tls.wls.instances, core_id_range);
      struct pan_ptr mem = pan_pool_alloc_aligned(pool, total, 4096);
      if (!mem.cpu)
         return false;
      tls.wls.ptr = rep.wls = mem.gpu;
      rep.wls_size = wls;
      rep.wls_instances = tls.wls.instances;
      rep.wls_total = total;
   }
   GENX(pan_emit_tls)(&tls, tsd.cpu);

   const struct mm_dispatch_state st = {
      .k = k, .groups = g, .group_size = l, .textures = textures, .samplers = samplers, .ubos = ubos, .push = push,
      .thread_storage = tsd.gpu, .images = attributes, .image_buffers = attribute_buffers,
      .image_count = info->images_used ? util_last_bit(images) : 0};
   struct pan_ptr job;
   if (!mm_dispatch_job(pass, &st, &job))
      return false;
   /* Metal's serial dispatch: each job waits for every one before it (the job barrier). */
   pan_jc_add_job(&pass->vtc_jc, MALI_JOB_TYPE_COMPUTE, true, false, 0, 0, &job, false);
   pass->jobs++;
   rep.job = job.gpu;
   rep.thread_storage = tsd.gpu;
   rep.table = table.gpu;
   if (pass->dispatches < ARRAY_SIZE(pass->dbg_dispatch))
      pass->dbg_dispatch[pass->dispatches] = rep;
   pass->dispatches++;

   /* What it reads and may write, for the cache maintenance of imported memory. */
   for (unsigned i = 0; i < info->texture_count; i++)
      mm_pass_use_image(pass, d->textures[i], false, MM_VERTICES, MM_USE_TEXTURE, i);
   u_foreach_bit(i, images)
      mm_pass_use_image(pass, d->textures[i], true, MM_VERTICES, MM_USE_TEXTURE, i);
   for (unsigned i = 0; i < MM_MAX_BUFFERS; i++) {
      if (d->buffers[i].size && d->buffers[i].gpu)
         mm_pass_use(pass, d->buffers[i].gpu, d->buffers[i].size, (k->device_buffers >> i) & 1, MM_VERTICES, MM_USE_COMPUTE, i);
   }
   return true;
}

bool
mm_pass_dispatch_report(const struct mm_pass *pass, unsigned dispatch, struct mm_dispatch_report *out)
{
   if (!pass->compute || dispatch >= MIN2(pass->dispatches, ARRAY_SIZE(pass->dbg_dispatch)))
      return false;
   *out = pass->dbg_dispatch[dispatch];
   return true;
}

void
mm_pass_destroy(struct mm_pass *pass)
{
   mm_pass_destroy_done(pass, false);
}

/* The bytes of the tiler heap this pass's jobs wrote: the heap descriptor's bottom (its third 64-bit word, which the
 * GPU moves up as its tiler takes chunks) less the heap's base. 0 for a pass that never ran, a compute pass, or a
 * bottom outside the heap (not believed). A pass that is alive holds the heap, so the device's is the one it named. */
static uint64_t
mm_pass_heap_used(const struct mm_pass *pass)
{
   if (pass->compute || !pass->tiler_heap_desc.cpu)
      return 0;
   uint64_t bottom = 0;
   memcpy(&bottom, (const char *)pass->tiler_heap_desc.cpu + 16, 8);
   if (!pass->dev->tiler_heap.size || bottom <= pass->heap_at || bottom > pass->heap_at + pass->heap_bytes)
      return 0;
   return bottom - pass->heap_at;
}

/* GPU_DONE: the pass's jobs completed cleanly (or never ran), so its buffers may serve the next passes. */
void
mm_pass_destroy_done(struct mm_pass *pass, bool gpu_done)
{
   if (!pass)
      return;
   /* before the pool goes: where the GPU left the heap's bottom (it writes the descriptor as its tiler takes chunks) */
   const uint64_t used = pass->holds_heap && gpu_done ? mm_pass_heap_used(pass) : 0;
   pass->pool.recycle = gpu_done;
   mm_pool_finish(&pass->pool);
   if (pass->holds_heap)
      mm_device_heap_drop(pass->dev, used);
   free(pass->expect);
   free(pass->notes);
   free(pass->uses);
   free(pass);
}

/* The CPU address of [gpu, gpu + size) in the pass's descriptor pool, or NULL. */
static const void *
mm_pass_cpu(const struct mm_pass *pass, uint64_t gpu, uint64_t size)
{
   for (unsigned i = 0; i < pass->pool.nr_bos; i++) {
      const struct mm_bo *bo = &pass->pool.bos[i];
      if (gpu >= bo->gpu && gpu + size <= bo->gpu + bo->size)
         return (const char *)bo->cpu + (gpu - bo->gpu);
   }
   return NULL;
}

bool
mm_pass_chain_faulted(const struct mm_pass *pass, uint64_t first_job)
{
   unsigned n = 0;
   for (uint64_t job = first_job; job && n < 64; n++) {
      const void *cpu = mm_pass_cpu(pass, job, pan_size(JOB_HEADER));
      if (!cpu)
         break;
      uint32_t status = 0;
      uint64_t next = 0;
      memcpy(&status, cpu, 4);
      if (status != 0x01)
         return true;
      memcpy(&next, (const char *)cpu + 24, 8);
      if (next == job)
         break;
      job = next;
   }
   return false;
}

unsigned
mm_pass_job_reports(const struct mm_pass *pass, uint64_t first_job, struct mm_job_report *out, unsigned max)
{
   unsigned n = 0;
   for (uint64_t job = first_job; job && n < max;) {
      const void *cpu = mm_pass_cpu(pass, job, pan_size(JOB_HEADER));
      if (!cpu)
         break;
      pan_unpack((const struct mali_job_header_packed *)cpu, JOB_HEADER, h);
      out[n++] = (struct mm_job_report){
         .gpu = job,
         .type = h.type,
         .index = h.index,
         .exception = h.exception_status,
         .first_incomplete = h.first_incomplete_task,
         .fault = h.fault_pointer,
         .next = h.next,
      };
      memcpy(out[n - 1].words, (const char *)cpu + 16, sizeof(out[n - 1].words));
      if (h.next == job)
         break;
      job = h.next;
   }
   return n;
}

bool
mm_pass_record_jobs(struct mm_pass *pass, uint64_t vtc_jc, uint64_t frag_jc)
{
   free(pass->expect);
   pass->expect = NULL;
   pass->nr_expect = 0;
   const unsigned max = pass->jobs + 8;
   struct mm_job_report *r = malloc(max * sizeof(*r));
   struct mm_job_expect *e = malloc(max * sizeof(*e));
   if (!r || !e) {
      free(r);
      free(e);
      return false;
   }
   unsigned n = 0;
   const uint64_t chains[2] = {vtc_jc, frag_jc};
   for (unsigned c = 0; c < 2; c++) {
      if (!chains[c] || n >= max)
         continue;
      const unsigned got = mm_pass_job_reports(pass, chains[c], r, max - n);
      for (unsigned j = 0; j < got; j++) {
         e[n].gpu = r[j].gpu;
         memcpy(e[n].words, r[j].words, sizeof(e[n].words));
         n++;
      }
   }
   free(r);
   pass->expect = e;
   pass->nr_expect = n;
   return true;
}

unsigned
mm_pass_check_jobs(const struct mm_pass *pass, char *first, size_t first_size)
{
   unsigned changed = 0;
   if (first && first_size)
      first[0] = 0;
   for (unsigned i = 0; i < pass->nr_expect; i++) {
      const struct mm_job_expect *e = &pass->expect[i];
      const char *cpu = mm_pass_cpu(pass, e->gpu, pan_size(JOB_HEADER));
      uint32_t now[4];
      if (cpu)
         memcpy(now, cpu + 16, sizeof(now));
      if (cpu && !memcmp(now, e->words, sizeof(now)))
         continue;
      if (!changed++ && first && first_size) {
         int slab = -1;
         for (unsigned b = 0; b < pass->pool.nr_bos; b++)
            if (e->gpu >= pass->pool.bos[b].gpu && e->gpu < pass->pool.bos[b].gpu + pass->pool.bos[b].size)
               slab = (int)b;
         if (!cpu)
            snprintf(first, first_size, "job %u at 0x%llx: not in the pass's buffers any more", i,
                     (unsigned long long)e->gpu);
         else
            snprintf(first, first_size,
                     "job %u at 0x%llx (buffer %d of %u): written index %u next 0x%08x%08x (words %08x %08x %08x %08x), "
                     "now index %u next 0x%08x%08x (words %08x %08x %08x %08x)",
                     i, (unsigned long long)e->gpu, slab, pass->pool.nr_bos, e->words[0] >> 16, e->words[3],
                     e->words[2], e->words[0], e->words[1], e->words[2], e->words[3], now[0] >> 16, now[3], now[2],
                     now[0], now[1], now[2], now[3]);
      }
   }
   return changed;
}

const char *
mm_exception_name(uint32_t status)
{
   switch (status & 0xff) {
   case 0x00: return "not run";
   case 0x01: return "done";
   case 0x02: return "interrupted";
   case 0x03: return "stopped";
   case 0x04: return "terminated";
   case 0x08: return "active";
   case 0x40: return "job config fault";
   case 0x41: return "job power fault";
   case 0x42: return "job read fault";
   case 0x43: return "job write fault";
   case 0x44: return "job affinity fault";
   case 0x48: return "job bus fault";
   case 0x50: return "instr invalid pc";
   case 0x51: return "instr invalid enc";
   case 0x52: return "instr type mismatch";
   case 0x53: return "instr operand fault";
   case 0x54: return "instr tls fault";
   case 0x55: return "instr barrier fault";
   case 0x56: return "instr align fault";
   case 0x58: return "data invalid fault";
   case 0x59: return "tile range fault";
   case 0x5a: return "address range fault";
   case 0x60: return "out of memory";
   default: return "unknown";
   }
}

bool
mm_pass_rt_report(const struct mm_pass *pass, unsigned rt, struct mm_rt_report *out)
{
   if (!pass->fbd.cpu || rt >= pass->layout.rt_count)
      return false;
   const char *rts = (const char *)pass->fbd.cpu + ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET));
   pan_unpack((const struct mali_rgb_render_target_packed *)(rts + rt * pan_size(RENDER_TARGET)), RGB_RENDER_TARGET,
              r);
   *out = (struct mm_rt_report){
      .base = r.writeback_buffer.base,
      .row_stride = r.writeback_buffer.row_stride,
      .writeback_format = r.writeback_format,
      .internal_format = r.internal_format,
      .write_enable = r.write_enable,
   };
   return true;
}

/* The non-zero 32-bit words of [gpu, gpu + bytes), as the CPU reads them now. */
static void
mm_dump_words(FILE *f, const char *what, uint64_t gpu, const void *cpu, unsigned bytes)
{
   fprintf(f, "mali-metal:   %s at 0x%llx (%u bytes):", what, (unsigned long long)gpu, bytes);
   if (!cpu) {
      fprintf(f, " not mapped\n");
      return;
   }
   unsigned shown = 0;
   for (unsigned i = 0; i < bytes / 4; i++) {
      uint32_t w;
      memcpy(&w, (const char *)cpu + 4 * i, 4);
      if (w) {
         fprintf(f, "%s w%u=%08x", shown && shown % 8 == 0 ? "\nmali-metal:     " : "", i, w);
         shown++;
      }
   }
   fprintf(f, "%s\n", shown ? "" : " all zero");
}

/* Any buffer of the pass's or its device's: the descriptors of a draw live in both (the RSD is the pipeline's). */
static const void *
mm_dump_cpu(const struct mm_pass *pass, uint64_t gpu, uint64_t size)
{
   const struct mm_pool *pools[] = {&pass->pool, &pass->dev->state, &pass->dev->code};
   for (unsigned k = 0; k < ARRAY_SIZE(pools); k++) {
      for (unsigned i = 0; i < pools[k]->nr_bos; i++) {
         const struct mm_bo *bo = &pools[k]->bos[i];
         if (gpu >= bo->gpu && gpu + size <= bo->gpu + bo->size)
            return (const char *)bo->cpu + (gpu - bo->gpu);
      }
   }
   const struct mm_bo *h = &pass->dev->tiler_heap;
   if (gpu >= h->gpu && gpu + size <= h->gpu + h->size)
      return (const char *)h->cpu + (gpu - h->gpu);
   return NULL;
}

/* N1e: what the tiler wrote. The tiler context's polygon list pointer (words 0-1, the GPU's) and the heap's bottom
 * (the heap descriptor's words 4-5: how far the tiler allocated): the bytes between, and the non-zero words of the
 * heap's first 32 KiB (the hierarchy's headers). */
static void
mm_dump_polygon_list(const struct mm_pass *pass, FILE *f)
{
   const struct mm_bo *h = &pass->dev->tiler_heap;
   uint64_t plist = 0, bottom = 0;
   memcpy(&plist, pass->tiler_ctx_desc.cpu, 8);
   memcpy(&bottom, (const char *)pass->tiler_heap_desc.cpu + 16, 8);
   fprintf(f, "mali-metal:   tiler: polygon list 0x%llx, heap 0x%llx..0x%llx, bottom now 0x%llx\n",
           (unsigned long long)plist, (unsigned long long)h->gpu, (unsigned long long)(h->gpu + h->size),
           (unsigned long long)bottom);
   const uint64_t lo = plist & 0xffffffffffull;
   if (lo >= h->gpu && lo < h->gpu + h->size) {
      const uint64_t end = bottom > lo && bottom <= h->gpu + h->size ? bottom : lo + 0x800;
      const unsigned n = (unsigned)MIN2(end - lo + 0x80, 0x1000);
      mm_dump_words(f, "polygon list (from the context's pointer)", lo, (const char *)h->cpu + (lo - h->gpu), n);
   } else {
      fprintf(f, "mali-metal:   the polygon list pointer is outside the heap\n");
   }
   mm_dump_words(f, "tiler heap headers (first 32 KiB)", h->gpu, h->cpu, (unsigned)MIN2(h->size, 0x8000));
}

void
mm_pass_dump(const struct mm_pass *pass, FILE *f)
{
   if (pass->compute) {
      for (unsigned d = 0; d < MIN2(pass->dispatches, ARRAY_SIZE(pass->dbg_dispatch)); d++) {
         const struct mm_dispatch_report *r = &pass->dbg_dispatch[d];
         fprintf(f, "mali-metal:   dispatch %u: job 0x%llx, threadgroup memory %u bytes x %u instances (%u bytes at "
                 "0x%llx), scratch 0x%llx\n", d, (unsigned long long)r->job, r->wls_size, r->wls_instances,
                 r->wls_total, (unsigned long long)r->wls, (unsigned long long)r->scratch);
         mm_dump_words(f, "compute job", r->job, mm_pass_cpu(pass, r->job, pan_size(COMPUTE_JOB)),
                       pan_size(COMPUTE_JOB));
         mm_dump_words(f, "thread storage", r->thread_storage,
                       mm_pass_cpu(pass, r->thread_storage, pan_size(LOCAL_STORAGE)), pan_size(LOCAL_STORAGE));
         mm_dump_words(f, "driver table", r->table, mm_pass_cpu(pass, r->table, MM_KT_BYTES), MM_KT_BYTES);
      }
      return;
   }
   fprintf(f, "mali-metal:   tile size %u px, hierarchy mask 0x%x, tiling area (%u,%u)-(%u,%u)\n",
           pass->layout.tile_size_px, pass->hierarchy_mask, pass->layout.tiling_area_px.min_x,
           pass->layout.tiling_area_px.min_y, pass->layout.tiling_area_px.max_x, pass->layout.tiling_area_px.max_y);
   mm_dump_words(f, "framebuffer descriptor", pass->fbd.gpu, pass->fbd.cpu,
                 ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET)) + pan_size(RENDER_TARGET));
   mm_dump_words(f, "fragment job", pass->frag_job.gpu, pass->frag_job.cpu, pan_size(FRAGMENT_JOB));
   mm_dump_words(f, "tiler context", pass->tiler_ctx_desc.gpu, pass->tiler_ctx_desc.cpu, pan_size(TILER_CONTEXT));
   mm_dump_words(f, "tiler heap descriptor", pass->tiler_heap_desc.gpu, pass->tiler_heap_desc.cpu, pan_size(TILER_HEAP));
   mm_dump_polygon_list(pass, f);
   mm_dump_words(f, "thread storage", pass->tls.gpu, pass->tls.cpu, pan_size(LOCAL_STORAGE));
   for (unsigned d = 0; d < pass->dbg_draws; d++) {
      const float *pos = mm_pass_cpu(pass, pass->dbg_positions[d], (uint64_t)pass->dbg_counts[d] * 16);
      fprintf(f, "mali-metal:   draw %u: %u positions at 0x%llx%s\n", d, pass->dbg_counts[d],
              (unsigned long long)pass->dbg_positions[d], pos ? "" : " (not mapped)");
      for (unsigned v = 0; pos && v < MIN2(pass->dbg_counts[d], 6); v++) {
         uint32_t raw[4];
         memcpy(raw, pos + 4 * v, 16);
         fprintf(f, "mali-metal:     vertex %u: (%g, %g, %g, %g) = %08x %08x %08x %08x\n", v, pos[4 * v],
                 pos[4 * v + 1], pos[4 * v + 2], pos[4 * v + 3], raw[0], raw[1], raw[2], raw[3]);
      }
      if (d >= ARRAY_SIZE(pass->dbg_tiler_job) || !pass->dbg_tiler_job[d])
         continue;
      /* N1e: the draw's descriptors, every word, as the GPU left them */
#if PAN_ARCH >= 9
      const void *job = mm_dump_cpu(pass, pass->dbg_tiler_job[d], pan_size(MALLOC_VERTEX_JOB));
      mm_dump_words(f, "malloc vertex job", pass->dbg_tiler_job[d], job, pan_size(MALLOC_VERTEX_JOB));
      if (!job)
         continue;
      pan_section_unpack(job, MALLOC_VERTEX_JOB, DRAW, dd);
      pan_section_unpack(job, MALLOC_VERTEX_JOB, PRIMITIVE, pr);
      pan_section_unpack(job, MALLOC_VERTEX_JOB, SCISSOR, sc);
      fprintf(f, "mali-metal:     primitive: mode %u, index type %u, count %u, base vertex %d, second half %d; draw: cull "
                 "front %d back %d, ccw %d, kill %u update %u, fpk %d/%d, overdraw %d/%d, targets 0x%x, %u blends; scissor "
                 "(%u,%u)-(%u,%u), z %g..%g\n",
              pr.draw_mode, pr.index_type, (unsigned)pr.index_count, (int)pr.base_vertex_offset, pr.secondary_shader,
              dd.flags_0.cull_front_face, dd.flags_0.cull_back_face, dd.flags_0.front_face_ccw,
              dd.flags_0.pixel_kill_operation, dd.flags_0.zs_update_operation, dd.flags_0.allow_forward_pixel_to_kill,
              dd.flags_0.allow_forward_pixel_to_be_killed, dd.flags_0.overdraw_alpha0, dd.flags_0.overdraw_alpha1,
              dd.flags_1.render_target_mask, dd.blend_count, sc.scissor_minimum_x, sc.scissor_minimum_y,
              sc.scissor_maximum_x, sc.scissor_maximum_y, dd.minimum_z, dd.maximum_z);
      mm_dump_words(f, "depth/stencil", dd.depth_stencil, mm_dump_cpu(pass, dd.depth_stencil, pan_size(DEPTH_STENCIL)),
                    pan_size(DEPTH_STENCIL));
      if (dd.shader.shader)
         mm_dump_words(f, "fragment program", dd.shader.shader,
                       mm_dump_cpu(pass, dd.shader.shader, pan_size(SHADER_PROGRAM)), pan_size(SHADER_PROGRAM));
      if (dd.blend)
         mm_dump_words(f, "blends", dd.blend, mm_dump_cpu(pass, dd.blend, dd.blend_count * pan_size(BLEND)),
                       dd.blend_count * pan_size(BLEND));
#else
      const void *vj = mm_dump_cpu(pass, pass->dbg_vertex_job[d], pan_size(COMPUTE_JOB));
      const void *tj = mm_dump_cpu(pass, pass->dbg_tiler_job[d], pan_size(TILER_JOB));
      mm_dump_words(f, "vertex job", pass->dbg_vertex_job[d], vj, pan_size(COMPUTE_JOB));
      mm_dump_words(f, "tiler job (header, invocation, primitive, size, tiler, draw)", pass->dbg_tiler_job[d], tj,
                    pan_size(TILER_JOB));
      if (!tj)
         continue;
      pan_section_unpack(tj, TILER_JOB, DRAW, dd);
      pan_section_unpack(tj, TILER_JOB, PRIMITIVE, pr);
      fprintf(f, "mali-metal:     primitive: mode %u, index type %u, count %u, provoking first %d, depth cull %d/%d; "
                 "draw: cull front %d back %d, ccw %d, offset %d, instance size %u, primitive size %u\n",
              pr.draw_mode, pr.index_type, (unsigned)pr.index_count, pr.first_provoking_vertex, pr.low_depth_cull,
              pr.high_depth_cull, dd.cull_front_face, dd.cull_back_face, dd.front_face_ccw, (int)dd.offset_start,
              dd.instance_size, dd.instance_primitive_size);
      const void *vp = mm_dump_cpu(pass, dd.viewport, pan_size(VIEWPORT));
      mm_dump_words(f, "viewport", dd.viewport, vp, pan_size(VIEWPORT));
      if (vp) {
         pan_cast_and_unpack(vp, VIEWPORT, v);
         fprintf(f, "mali-metal:     viewport: scissor (%u,%u)-(%u,%u), z %g..%g\n", v.scissor_minimum_x,
                 v.scissor_minimum_y, v.scissor_maximum_x, v.scissor_maximum_y, v.minimum_z, v.maximum_z);
      }
      const void *rsd = mm_dump_cpu(pass, dd.state, pan_size(RENDERER_STATE) + pass->layout.rt_count * pan_size(BLEND));
      mm_dump_words(f, "fragment RSD + blends", dd.state, rsd,
                    pan_size(RENDERER_STATE) + pass->layout.rt_count * pan_size(BLEND));
      if (rsd) {
         pan_cast_and_unpack(rsd, RENDERER_STATE, r);
         fprintf(f, "mali-metal:     fragment RSD: shader 0x%llx, depth function %u, alpha test %u, sample mask 0x%x, "
                    "fpk %d/%d, kill %u update %u, stencil %d\n",
                 (unsigned long long)r.shader.shader, r.multisample_misc.depth_function,
                 r.stencil_mask_misc.alpha_test_compare_function, r.multisample_misc.sample_mask,
                 r.properties.allow_forward_pixel_to_kill, r.properties.allow_forward_pixel_to_be_killed,
                 r.properties.pixel_kill_operation, r.properties.zs_update_operation,
                 r.stencil_mask_misc.stencil_enable);
         for (unsigned rt = 0; rt < pass->layout.rt_count; rt++) {
            pan_cast_and_unpack((const char *)rsd + pan_size(RENDERER_STATE) + rt * pan_size(BLEND), BLEND, b);
            fprintf(f, "mali-metal:     blend %u: enable %d, mode %u, colour mask 0x%x, rt %u, register format %u\n", rt,
                    b.enable, b.internal.mode, b.equation.color_mask, b.internal.fixed_function.rt,
                    b.internal.fixed_function.conversion.register_format);
         }
      }
      if (vj) {
         pan_section_unpack(vj, COMPUTE_JOB, DRAW, vd);
         mm_dump_words(f, "vertex RSD", vd.state, mm_dump_cpu(pass, vd.state, pan_size(RENDERER_STATE)),
                       pan_size(RENDERER_STATE));
      }
#endif
   }
}

unsigned mm_ubo_mutation;
unsigned mm_sync_mutation;
unsigned mm_dev_mutation;

void
mm_pass_draw_stats(const struct mm_pass *pass, struct mm_draw_stats *out)
{
   *out = pass->stats;
   out->passes = 1;
   out->draws = pass->compute ? pass->dispatches : pass->draws;
   out->pass_bytes = pass->pool.total;
   out->pass_zeroed = pass->pool.zeroed;
}

void
mm_device_draw_stats(struct mm_device *dev, struct mm_draw_stats *out)
{
   const uint64_t *src = (const uint64_t *)&dev->draw_stats;
   uint64_t *dst = (uint64_t *)out;
   for (unsigned i = 0; i < sizeof(*out) / sizeof(uint64_t); i++)
      dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}

/* What the pass adds to the device's stats since it last folded them: a pass mm_pass_continue reopened folds only its
 * new draws (and counts once among the passes). */
static void
mm_pass_fold_stats(struct mm_pass *pass)
{
   struct mm_draw_stats st;
   mm_pass_draw_stats(pass, &st);
   const uint64_t *src = (const uint64_t *)&st, *old = (const uint64_t *)&pass->folded;
   uint64_t *dst = (uint64_t *)&pass->dev->draw_stats;
   for (unsigned i = 0; i < sizeof(st) / sizeof(uint64_t); i++)
      __atomic_fetch_add(&dst[i], src[i] - old[i], __ATOMIC_RELAXED);
   pass->folded = st;
}

/* ---- pass merging (MM_PASS_MERGE) ------------------------------------------------------------------------------ */

bool
mm_pass_same_targets(const struct mm_pass *pass, const struct mm_pass *next)
{
   if (pass->compute || next->compute || pass->layout.rt_count != next->layout.rt_count ||
       pass->layout.width_px != next->layout.width_px || pass->layout.height_px != next->layout.height_px)
      return false;
   /* MM_DEPTH: a pass with a depth or stencil attachment is its own (its load and store are not carried over) */
   if (pass->z_image || pass->s_image || next->z_image || next->s_image)
      return false;
   /* MM_MSAA: nor is a multisampled pass merged (its samples are not kept) */
   if (pass->layout.sample_count > 1 || next->layout.sample_count > 1)
      return false;
   for (unsigned rt = 0; rt < pass->layout.rt_count; rt++)
      if (pass->target_base[rt] != next->target_base[rt] || pass->target_level[rt] != next->target_level[rt] ||
          pass->target_format[rt] != next->target_format[rt])
         return false;
   return true;
}

const char *
mm_pass_why_not_continue(const struct mm_pass *pass, const struct mm_pass *next)
{
   if (!mm_pass_same_targets(pass, next))
      return "attachments";
   if (!pass->ended || next->ended || next->draws)
      return "state";
   if (pass->target_memoryless != next->target_memoryless)
      return "memoryless";
   if (pass->layout.sample_count != next->layout.sample_count)
      return "samples";
   /* a memoryless attachment holds nothing between passes: NEXT may take it as PASS left it (a don't-care load), not
    * cleared */
   for (unsigned rt = 0; rt < next->layout.rt_count; rt++) {
      if (pass->target_store[rt] == MM_STORE_RESOLVE)
         return "resolved";
      if (next->target_base[rt] && next->target_load[rt] == MM_LOAD_CLEAR)
         return (next->target_memoryless & BITFIELD_BIT(rt)) ? "memoryless cleared" : "clear";
   }
   if (pass->uses_all || next->uses_all)
      return "uses";
   return NULL;
}

size_t
mm_pass_describe_targets(const struct mm_pass *pass, char *out, size_t size)
{
   size_t n = (size_t)snprintf(out, size, "%ux%u, %u draws:", pass->layout.width_px, pass->layout.height_px,
                               pass->compute ? pass->dispatches : pass->draws);
   for (unsigned rt = 0; rt < pass->layout.rt_count && n < size; rt++)
      n += (size_t)snprintf(out + n, size - n, " rt%u %s0x%llx/l%u/f%u load %u store %u", rt,
                            (pass->target_memoryless & BITFIELD_BIT(rt)) ? "memoryless " : "",
                            (unsigned long long)pass->target_base[rt], pass->target_level[rt], pass->target_format[rt],
                            pass->target_load[rt], pass->target_store[rt]);
   return n;
}

bool
mm_pass_uses_conflict(const struct mm_pass *a, const struct mm_pass *b)
{
   const struct mm_range *ra, *rb;
   bool all_a, all_b;
   const unsigned na = mm_pass_uses(a, &ra, &all_a), nb = mm_pass_uses(b, &rb, &all_b);
   if (all_a || all_b)
      return true;
   /* not sorted: a pass of up to 16 ranges keeps them in the order they came (mm_pass_use); a few dozen each */
   for (unsigned i = 0; i < na; i++)
      for (unsigned j = 0; j < nb; j++)
         if ((ra[i].written || rb[j].written) && ra[i].gpu < rb[j].gpu + rb[j].size && rb[j].gpu < ra[i].gpu + ra[i].size)
            return true;
   return false;
}

bool
mm_pass_continue(struct mm_pass *pass, struct mm_pass *next)
{
   if (mm_pass_why_not_continue(pass, next)) {
      mm_set_error("mali-metal: a pass cannot continue into this one (%s)", mm_pass_why_not_continue(pass, next));
      return false;
   }
   /* NEXT's uses (its attachments, as it loads and stores them) are PASS's now */
   const struct mm_range *r;
   bool all;
   const unsigned n = mm_pass_uses(next, &r, &all);
   for (unsigned i = 0; i < n; i++)
      mm_pass_use(pass, r[i].gpu, r[i].size, r[i].written, r[i].chains, r[i].kind, r[i].slot);
   /* PASS's own load (its first draws come first), NEXT's store (what is kept at the end of both) */
   pass->load = pass->load0;
   memcpy(pass->load_images, pass->load_images0, sizeof(pass->load_images));
   pass->store = pass->store0 = next->store0;
   pass->layout.tiling_area_px = next->layout.tiling_area_px;
   pass->jobs--; /* the fragment job of its first end, which never runs: the next end makes another */
   pass->fbd = (struct pan_ptr){0};
   pass->frag_job = (struct pan_ptr){0};
   pass->ended = false;
   pass->continued++;
   /* NEXT never reached the GPU (its descriptors were written by the CPU only), so its buffers go back to the pass
    * cache like a completed pass's: freeing them made every merge cost fresh buffers (a create each, about 1 ms) */
   mm_pass_destroy_done(next, true);
   return true;
}

uint32_t
mm_pass_continued(const struct mm_pass *pass)
{
   return pass->continued;
}

void
mm_pass_get_stats(const struct mm_pass *pass, struct mm_pass_stats *out)
{
   *out = (struct mm_pass_stats){
      .draws = pass->draws,
      .jobs = pass->jobs,
      .descriptor_bytes = (uint32_t)pass->pool.total,
      .tile_size = pass->layout.tile_size_px,
      .tiler_hierarchy_mask = pass->hierarchy_mask,
      .fbd = pass->fbd.gpu,
      .tiler_ctx = pass->tiler_ctx_desc.gpu,
      .tiler_heap = pass->tiler_heap_desc.gpu,
      .sample_positions = pass->dev->sample_positions.gpu,
      .frame_shader = pass->frame_shader_code,
      .frame_shaders_compiled = pass->dev->frame_shader_count,
      .zs_frame_shader = pass->zs_frame_shader_code,
      .zs_states = pass->zs_states,
   };
}

/* ---- N1d: does a GPU write reach the memory the CPU reads? ------------------------------------------------------ */

int
mm_write_probe(struct mm_gpu *gpu, void *import, uint64_t import_size, FILE *f)
{
   enum { SIZE = 64 * 1024, MAX_JOBS = 6 };
   struct mm_bo jobs = {0}, target = {0}, imp = {0};
   if (!gpu->ops->bo_new(gpu->impl, SIZE, false, "probe-jobs", &jobs)) {
      fprintf(f, "mali-metal: probe: no job buffer: %s\n", mm_last_error());
      return 1;
   }
   if (!gpu->ops->bo_new(gpu->impl, SIZE, false, "probe-target", &target)) {
      fprintf(f, "mali-metal: probe: no target buffer: %s\n", mm_last_error());
      gpu->ops->bo_free(gpu->impl, &jobs);
      return 1;
   }
   const bool have_imp = import && import_size >= 16 && gpu->ops->bo_import &&
                         gpu->ops->bo_import(gpu->impl, import, import_size, "probe-import", &imp);
   if (import && !have_imp)
      fprintf(f, "mali-metal: probe: the caller's memory could not be imported: %s\n", mm_last_error());
   memset(jobs.cpu, 0, SIZE);
   memset(target.cpu, 0x5a, SIZE);
   if (have_imp) {
      memset(import, 0x5a, import_size);
      mm_cache_clean_invalidate_mapped(import, import_size, NULL);
   }

   struct {
      const char *where;
      uint64_t gpu;
      volatile const uint64_t *cpu;
   } dst[MAX_JOBS] = {
      {"the job buffer itself", jobs.gpu + 0x8000, (const uint64_t *)((char *)jobs.cpu + 0x8000)},
      {"a driver buffer, first word", target.gpu, (const uint64_t *)target.cpu},
      {"a driver buffer, last word", target.gpu + SIZE - 8, (const uint64_t *)((char *)target.cpu + SIZE - 8)},
   };
   unsigned n = 3;
   if (have_imp) {
      dst[n++] = (__typeof__(dst[0])){"imported memory, first word", imp.gpu, (const uint64_t *)import};
      dst[n++] = (__typeof__(dst[0])){"imported memory, last word", imp.gpu + import_size - 8,
                                     (const uint64_t *)((char *)import + import_size - 8)};
   }

   struct pan_jc jc = {0};
   for (unsigned k = 0; k < n; k++) {
      const struct pan_ptr job = {.cpu = (char *)jobs.cpu + 0x100 * k, .gpu = jobs.gpu + 0x100 * k};
      pan_section_pack(job.cpu, WRITE_VALUE_JOB, PAYLOAD, cfg) {
         cfg.address = dst[k].gpu;
         cfg.type = MALI_WRITE_VALUE_TYPE_IMMEDIATE_64;
         cfg.immediate_value = 0xc0de000000000000ull | (0x1111ull * (k + 1));
      }
      pan_jc_add_job(&jc, MALI_JOB_TYPE_WRITE_VALUE, false, false, 0, 0, &job, false);
   }
   __atomic_thread_fence(__ATOMIC_SEQ_CST);

   uint64_t seqno = 0;
   const bool caller_synced = gpu->sync_by_caller;
   gpu->sync_by_caller = false; /* the probe's submit and wait sync every imported buffer, as M1's did */
   const bool submitted = gpu->ops->submit(gpu->impl, jc.first_job, 0, &seqno);
   const int waited = submitted ? gpu->ops->wait(gpu->impl, seqno, 1000000000ull) : -1;
   gpu->sync_by_caller = caller_synced;
   fprintf(f, "mali-metal: probe: a chain of %u WRITE_VALUE jobs at 0x%llx (job slot 1): submit %s, wait -> %d\n", n,
           (unsigned long long)jc.first_job, submitted ? "ok" : mm_last_error(), waited);
   int wrong = submitted && waited == 0 ? 0 : 1;
   for (unsigned k = 0; k < n; k++) {
      uint32_t status;
      memcpy(&status, (char *)jobs.cpu + 0x100 * k, 4);
      const uint64_t want = 0xc0de000000000000ull | (0x1111ull * (k + 1)), got = *dst[k].cpu;
      fprintf(f, "mali-metal: probe: job %u, exception status 0x%02x (%s): %s at GPU 0x%llx reads 0x%016llx: %s\n", k,
              status, mm_exception_name(status), dst[k].where, (unsigned long long)dst[k].gpu, (unsigned long long)got,
              got == want ? "right" : "WRONG");
      wrong += got != want;
   }
   if (have_imp) {
      mm_cache_clean_invalidate_mapped(import, import_size, NULL);
      fprintf(f, "mali-metal: probe: after a DC CIVAC, imported memory reads 0x%016llx and 0x%016llx\n",
              (unsigned long long)*(volatile const uint64_t *)import,
              (unsigned long long)*(volatile const uint64_t *)((char *)import + import_size - 8));
      gpu->ops->bo_free(gpu->impl, &imp);
   }
   fprintf(f, "mali-metal: probe: %u of %u values arrived\n", n - MIN2((unsigned)wrong, n), n);
   gpu->ops->bo_free(gpu->impl, &target);
   gpu->ops->bo_free(gpu->impl, &jobs);
   return wrong ? 1 : 0;
}

/* N10: the report of a pass whose jobs the GPU did not finish (mo_complete, once a process). N9's hang said only
 * "async chain ... req 0 FAILED: js_status 0x8" in the kernel's log and "a job of pass 0 did not complete" in ours. */
static const struct mm_draw_note *
mm_note_of_job(const struct mm_pass *pass, uint64_t job, bool *is_tiler)
{
   for (unsigned i = 0; i < pass->nr_notes; i++) {
      if (pass->notes[i].vertex_job == job || pass->notes[i].tiler_job == job) {
         *is_tiler = pass->notes[i].tiler_job == job;
         return &pass->notes[i];
      }
   }
   return NULL;
}

static const char *
mm_job_type_name(unsigned type)
{
   switch (type) {
   case MALI_JOB_TYPE_NULL: return "null";
   case MALI_JOB_TYPE_WRITE_VALUE: return "write value";
   case MALI_JOB_TYPE_CACHE_FLUSH: return "cache flush";
   case MALI_JOB_TYPE_COMPUTE: return "compute";
#if PAN_ARCH < 9
   case MALI_JOB_TYPE_VERTEX: return "vertex";
   case MALI_JOB_TYPE_FUSED: return "fused";
#else
   case MALI_JOB_TYPE_MALLOC_VERTEX: return "malloc vertex";
#endif
   case MALI_JOB_TYPE_TILER: return "tiler";
   case MALI_JOB_TYPE_FRAGMENT: return "fragment";
   default: return "?";
   }
}

static void
mm_hang_draw(const struct mm_pass *pass, const char *what, const struct mm_draw_note *n)
{
   const struct mm_pipeline *p = n->pipeline;
   mm_log("mali-metal: hang: %s draw %u of %u: %s; primitive %u, %u %s, vertices %u+%u, instances %u (padded %u), "
          "%u texture slots", what, (unsigned)(n - pass->notes), pass->nr_notes, p ? p->label : "?", n->primitive,
          n->count, n->index_size == 4 ? "32-bit indices" : n->index_size ? "16-bit indices" : "vertices", n->first,
          n->range, n->instances, n->padded, n->textures);
   if (p)
      mm_log("mali-metal: hang:   vertex shader %u bytes, %u work registers, scratch %u, %u attributes, %u varyings, "
             "%u textures; fragment shader %u bytes, %u work registers, scratch %u, %u textures, writes memory %d",
             p->vs.code_size, p->vs.info.work_reg_count, p->vs.info.tls_size, p->vs.info.attribute_count,
             PAN_ARCH >= 9 ? p->vs_layout.count : p->vs_varying_count, p->vs.info.texture_count + p->vs.info.sampler_count, p->fs.code_size, p->fs.info.work_reg_count, p->fs.info.tls_size,
             p->fs.info.texture_count, p->fs.info.writes_global);
}

void
mm_pass_hang_report(const struct mm_pass *pass, const char *what, uint64_t vtc_jc, uint64_t frag_jc)
{
   mm_log("mali-metal: hang: %s: %u draws, %u jobs, %u targets at %ux%u px, tile size %u px, hierarchy mask 0x%x%s",
          what, pass->draws, pass->jobs, pass->layout.rt_count, pass->layout.width_px, pass->layout.height_px,
          pass->layout.tile_size_px, pass->hierarchy_mask, pass->compute ? " (compute)" : "");
   { /* P3: the job headers as the encoder wrote them against what memory holds now */
      char first[320];
      const unsigned changed = mm_pass_check_jobs(pass, first, sizeof(first));
      if (changed)
         mm_log("mali-metal: hang:   %u of %u job headers are not what the encoder wrote (another writer, or the GPU "
                "read memory the processor did not write): first %s", changed, pass->nr_expect, first);
      else
         mm_log("mali-metal: hang:   all %u job headers read as the encoder wrote them", pass->nr_expect);
   }
   const uint64_t chains[2] = {vtc_jc, frag_jc};
   const char *names[2] = {"vertex/tiler", "fragment"};
   for (unsigned c = 0; c < 2; c++) {
      if (!chains[c]) {
         mm_log("mali-metal: hang:   %s chain: none", names[c]);
         continue;
      }
      struct mm_job_report jobs[512];
      const unsigned n = mm_pass_job_reports(pass, chains[c], jobs, ARRAY_SIZE(jobs));
      unsigned by_status[3] = {0}; /* done, not run, other */
      int first_bad = -1;
      for (unsigned j = 0; j < n; j++) {
         const unsigned s = jobs[j].exception & 0xff;
         by_status[s == 0x01 ? 0 : s == 0x00 ? 1 : 2]++;
         if (first_bad < 0 && s != 0x01)
            first_bad = (int)j;
      }
      mm_log("mali-metal: hang:   %s chain 0x%llx: %u jobs%s, %u done, %u not run, %u otherwise", names[c],
             (unsigned long long)chains[c], n, n == ARRAY_SIZE(jobs) ? " or more" : "", by_status[0], by_status[1],
             by_status[2]);
      if (first_bad < 0)
         continue;
      /* the jobs around the first unfinished one: the last done before it, it, and the next two */
      for (int j = MAX2(first_bad - 1, 0); j < MIN2(first_bad + 3, (int)n); j++) {
         bool tiler = false;
         const struct mm_draw_note *note = mm_note_of_job(pass, jobs[j].gpu, &tiler);
         char of[48] = "";
         if (note)
            snprintf(of, sizeof(of), ", draw %u's", (unsigned)(note - pass->notes));
         mm_log("mali-metal: hang:   %s job %d at 0x%llx: %s (type %u) index %u%s, exception status 0x%02x (%s), "
                "first incomplete task %u, fault pointer 0x%llx%s", names[c], j, (unsigned long long)jobs[j].gpu,
                mm_job_type_name(jobs[j].type), jobs[j].type, jobs[j].index, of, jobs[j].exception,
                mm_exception_name(jobs[j].exception), jobs[j].first_incomplete, (unsigned long long)jobs[j].fault,
                j == first_bad ? "  <- the first not done" : "");
      }
      bool tiler = false;
      const struct mm_draw_note *note = mm_note_of_job(pass, jobs[first_bad].gpu, &tiler);
      if (note) {
         mm_hang_draw(pass, PAN_ARCH >= 9 ? "the job's" : tiler ? "the tiler job's" : "the vertex job's", note);
#if PAN_ARCH < 9
         const void *vj = mm_dump_cpu(pass, note->vertex_job, pan_size(COMPUTE_JOB));
         if (vj) {
            pan_section_unpack(vj, COMPUTE_JOB, INVOCATION, inv);
            pan_section_unpack(vj, COMPUTE_JOB, DRAW, dd);
            /* the word holds size x, y, z and workgroups x, y, z minus one each, from the shifts on */
            const unsigned shift[7] = {0, inv.size_y_shift, inv.size_z_shift, inv.workgroups_x_shift,
                                       inv.workgroups_y_shift, inv.workgroups_z_shift, 32};
            uint64_t total = 1;
            for (unsigned k = 0; k < 6; k++) {
               const unsigned bits = shift[k + 1] > shift[k] ? shift[k + 1] - shift[k] : 0;
               total *= bits ? (((uint64_t)inv.invocations >> shift[k]) & ((1ull << bits) - 1)) + 1 : 1;
            }
            mm_log("mali-metal: hang:   invocation: %llu invocations (word 0x%08x), shifts y %u z %u, workgroups x %u y "
                   "%u z %u, split %u; draw: offset %d, instance size %u, RSD 0x%llx, thread storage 0x%llx",
                   (unsigned long long)total, (unsigned)inv.invocations,
                   inv.size_y_shift, inv.size_z_shift, inv.workgroups_x_shift, inv.workgroups_y_shift,
                   inv.workgroups_z_shift, inv.thread_group_split, (int)dd.offset_start, dd.instance_size,
                   (unsigned long long)dd.state, (unsigned long long)dd.thread_storage);
         }
#endif
      }
   }
   if (pass->compute || !pass->fbd.cpu)
      return;
   for (unsigned rt = 0; rt < pass->layout.rt_count; rt++) {
      struct mm_rt_report r;
      if (mm_pass_rt_report(pass, rt, &r))
         mm_log("mali-metal: hang:   target %u: format %s, base 0x%llx, row stride %u, write enable %d, internal format %u",
                rt, util_format_short_name(pass->layout.rt_formats[rt]), (unsigned long long)r.base, r.row_stride,
                r.write_enable, r.internal_format);
   }
   uint64_t plist = 0, bottom = 0, top = 0;
   memcpy(&plist, pass->tiler_ctx_desc.cpu, 8);
   memcpy(&bottom, (const char *)pass->tiler_heap_desc.cpu + 16, 8);
   memcpy(&top, (const char *)pass->tiler_heap_desc.cpu + 24, 8);
   mm_log("mali-metal: hang:   tiler: heap 0x%llx..0x%llx (%llu KiB), descriptor bottom 0x%llx top 0x%llx, polygon list "
          "0x%llx; frame shader 0x%llx", (unsigned long long)pass->heap_at,
          (unsigned long long)(pass->heap_at + pass->heap_bytes), (unsigned long long)(pass->heap_bytes >> 10), (unsigned long long)bottom, (unsigned long long)top,
          (unsigned long long)plist, (unsigned long long)pass->frame_shader_code);
   mm_log("mali-metal: hang:   thread storage 0x%llx: scratch %u bytes a thread at 0x%llx", (unsigned long long)pass->tls.gpu,
          pass->max_tls, (unsigned long long)pass->scratch);
}
