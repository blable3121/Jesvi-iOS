/* SPDX-License-Identifier: MIT */
/*
 * The fake GPU for the host tests: buffers are host memory at GPU addresses given out by the kernel driver's own
 * allocator (drivers/gpu/mali/hakios.mali_va.h: from 32 MB up, below 4 GB, a 64 KB guard after each buffer, code never
 * across a 16 MB line), and a submission is recorded, not run. The tests read the chains back through these
 * buffers and hand them to Mesa's pandecode.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mali_metal.h"
#include "../../drivers/gpu/mali/hakios.mali_va.h"

static bool
fake_bo_add(struct mm_fake_gpu *f, void *host, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   unsigned slot = MM_FAKE_MAX_BOS;

   for (unsigned i = 0; i < MM_FAKE_MAX_BOS; i++) {
      if (!f->live[i]) {
         slot = i;
         break;
      }
   }
   if (slot == MM_FAKE_MAX_BOS || size == 0) {
      mm_set_error("fake GPU: no buffer slot left (or a size of nothing)");
      return false;
   }
   uint64_t va = mali_va_alloc(f->va, size, exec);
   if (va == 0) {
      mm_set_error("fake GPU: no GPU addresses left for %llu bytes", (unsigned long long)size);
      return false;
   }
   void *cpu = host ? host : calloc(1, size);
   if (!cpu) {
      mali_va_free(f->va, va, size);
      mm_set_error("fake GPU: out of host memory");
      return false;
   }
   *out = (struct mm_bo){.cpu = cpu, .gpu = va, .size = size, .exec = exec, .imported = host != NULL, .name = name};
   f->bos[slot] = *out;
   f->live[slot] = true;
   if (slot >= f->nr_bos)
      f->nr_bos = slot + 1;
   f->bytes_live += size;
   return true;
}

static bool
fake_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   struct mm_fake_gpu *f = impl;
   pthread_mutex_lock(&f->lock);
   const bool ok = fake_bo_add(f, NULL, size, exec, name, out);
   pthread_mutex_unlock(&f->lock);
   return ok;
}

static bool
fake_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   if (!cpu || ((uintptr_t)cpu & 4095) || (size & 4095)) {
      mm_set_error("fake GPU: an import must be whole pages");
      return false;
   }
   struct mm_fake_gpu *f = impl;
   pthread_mutex_lock(&f->lock);
   const bool ok = fake_bo_add(f, cpu, size, false, name, out);
   pthread_mutex_unlock(&f->lock);
   return ok;
}

static void
fake_bo_free(void *impl, struct mm_bo *bo)
{
   struct mm_fake_gpu *f = impl;

   pthread_mutex_lock(&f->lock);
   for (unsigned i = 0; i < f->nr_bos; i++) {
      if (f->live[i] && f->bos[i].gpu == bo->gpu) {
         mali_va_free(f->va, bo->gpu, bo->size);
         if (!f->bos[i].imported)
            free(f->bos[i].cpu);
         f->live[i] = false;
         f->bytes_live -= bo->size;
         memset(bo, 0, sizeof(*bo));
         break;
      }
   }
   pthread_mutex_unlock(&f->lock);
}

static bool
fake_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   struct mm_fake_gpu *f = impl;

   pthread_mutex_lock(&f->lock);
   if ((vtc_jc && !mm_fake_gpu_find(f, vtc_jc, 32)) || (frag_jc && !mm_fake_gpu_find(f, frag_jc, 32))) {
      pthread_mutex_unlock(&f->lock);
      mm_set_error("fake GPU: a job chain outside every buffer");
      return false;
   }
   /* the last MM_FAKE_MAX_SUBMITS are kept: submission n (from 1) at submits[(n - 1) % MM_FAKE_MAX_SUBMITS] */
   f->submits[f->nr_submits % MM_FAKE_MAX_SUBMITS] = (struct mm_fake_submit){vtc_jc, frag_jc};
   *seqno = ++f->nr_submits;
   pthread_mutex_unlock(&f->lock);
   return true;
}

static int
fake_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   struct mm_fake_gpu *f = impl;
   (void)timeout_ns;
   pthread_mutex_lock(&f->lock);
   while (f->held)
      pthread_cond_wait(&f->released, &f->lock);
   const int r = seqno <= f->nr_submits ? 0 : -1;
   pthread_mutex_unlock(&f->lock);
   return r;
}

static bool
fake_is_imported(void *impl, uint64_t gpu)
{
   struct mm_fake_gpu *f = impl;
   bool imported = false;
   pthread_mutex_lock(&f->lock);
   for (unsigned i = 0; i < f->nr_bos && !imported; i++)
      imported = f->live[i] && f->bos[i].imported && gpu >= f->bos[i].gpu && gpu < f->bos[i].gpu + f->bos[i].size;
   pthread_mutex_unlock(&f->lock);
   return imported;
}

static const struct mm_gpu_ops fake_ops = {
   .bo_new = fake_bo_new,
   .bo_import = fake_bo_import,
   .bo_free = fake_bo_free,
   .submit = fake_submit,
   .wait = fake_wait,
   .is_imported = fake_is_imported,
};

struct mm_fake_gpu *
mm_fake_gpu_new(void)
{
   struct mm_fake_gpu *f = calloc(1, sizeof(*f));
   if (!f)
      return NULL;
   f->va = calloc(1, sizeof(*f->va));
   if (!f->va) {
      free(f);
      return NULL;
   }
   f->gpu = (struct mm_gpu){
      .ops = &fake_ops,
      .impl = f,
      .gpu_id = MM_GPU_ID,
      .tiler_features = MM_G72_TILER_FEATURES, /* the G77's are the same */
   };
   pthread_mutex_init(&f->lock, NULL);
   pthread_cond_init(&f->released, NULL);
   return f;
}

void
mm_fake_gpu_hold(struct mm_fake_gpu *f, bool held)
{
   pthread_mutex_lock(&f->lock);
   f->held = held;
   pthread_cond_broadcast(&f->released);
   pthread_mutex_unlock(&f->lock);
}

void
mm_fake_gpu_destroy(struct mm_fake_gpu *f)
{
   if (!f)
      return;
   for (unsigned i = 0; i < f->nr_bos; i++) {
      if (f->live[i] && !f->bos[i].imported)
         free(f->bos[i].cpu);
   }
   free(f->va);
   pthread_mutex_destroy(&f->lock);
   pthread_cond_destroy(&f->released);
   free(f);
}

const struct mm_bo *
mm_fake_gpu_find(const struct mm_fake_gpu *f, uint64_t va, uint64_t size)
{
   for (unsigned i = 0; i < f->nr_bos; i++) {
      const struct mm_bo *b = &f->bos[i];
      if (f->live[i] && va >= b->gpu && size <= b->size && va - b->gpu <= b->size - size)
         return b;
   }
   return NULL;
}

void *
mm_fake_gpu_cpu(const struct mm_fake_gpu *f, uint64_t va, uint64_t size)
{
   const struct mm_bo *b = mm_fake_gpu_find(f, va, size);
   return b ? (char *)b->cpu + (va - b->gpu) : NULL;
}
