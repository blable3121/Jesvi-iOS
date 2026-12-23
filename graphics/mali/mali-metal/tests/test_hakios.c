/* SPDX-License-Identifier: MIT */
/*
 * HakiOS's backend (src/hakios_gpu.c) and the order of passes (src/order.c) against a stand-in for the kernel's service
 * HakiosMali, which answers include/board/mali.h's requests as BoardMali.cpp does and counts what it would refuse. The
 * fake GPU's address space is its memory.
 */
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../../../include/board/mali.h"
#include "../src/iokit.h"
#include "../src/mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

extern unsigned mm_order_mutation;

#define PASSES 256
static struct {
   struct mm_fake_gpu *mem;
   bool present, hold;
   unsigned opened, bad, waits, news, owns, surfaces, frees;
   struct { struct mm_bo bo; uint32_t kind; } bo[1024]; /* by handle - 1; kind + 1, 0: none */
   struct { struct hakios_mali_give give; uint32_t surfaces[16]; } pass[PASSES];
   uint64_t given;
   uint32_t chip;
   int refuse;            /* the next request with this selector fails */
   uint64_t refuse_pass;  /* pass number refuse_pass, given with others, is not taken (once) */
   unsigned calls;        /* that gave passes */
   uint8_t *surface[4];   /* the pixels of surfaces 1 to 3, 64 KiB each */
   uint8_t *shown_page;
} K;
#define SHOWN ((struct hakios_mali_shown *)K.shown_page)

void *IOServiceMatching(const char *name) { return (void *)name; }

io_service_t
IOServiceGetMatchingService(mach_port_t port, void *matching)
{
   (void)port;
   return K.present && !strcmp(matching, "HakiosMali") ? 7 : 0;
}

kern_return_t
IOServiceOpen(io_service_t service, mach_port_t task, uint32_t type, io_connect_t *connect)
{
   (void)task, (void)type;
   K.bad += service != 7;
   K.opened++;
   *connect = 9;
   return 0;
}

kern_return_t IOServiceClose(io_connect_t connect) { K.bad += connect != 9; K.opened--; return 0; }
kern_return_t IOObjectRelease(io_object_t object) { K.bad += object != 7; return 0; }

static int
k_buffer(struct hakios_mali_buffer *b)
{
   struct mm_bo bo = {0};
   bool ok = false;
   if (b->kind == HAKIOS_MALI_NEW) {
      K.news++;
      ok = K.mem->gpu.ops->bo_new(K.mem->gpu.impl, (b->size + 16383) & ~16383ull, b->flags & HAKIOS_MALI_CODE, "kernel", &bo);
   } else if (b->kind == HAKIOS_MALI_OWN) {
      K.owns++;
      if ((b->memory | b->size) & 16383)
         return K.bad++, 0xe00002c2;
      ok = K.mem->gpu.ops->bo_import(K.mem->gpu.impl, (void *)(uintptr_t)b->memory, b->size, "kernel", &bo);
   } else {
      K.surfaces++;
      if (b->memory == 0 || b->memory > 3)
         return 0xe00002f0;
      ok = K.mem->gpu.ops->bo_import(K.mem->gpu.impl, K.surface[b->memory], 65536, "kernel", &bo);
   }
   for (unsigned i = 0; ok && i < 1024; i++)
      if (!K.bo[i].kind) {
         K.bo[i].bo = bo;
         K.bo[i].kind = b->kind + 1;
         b->handle = i + 1;
         b->size = bo.size;
         b->address = bo.gpu;
         b->memory = (uintptr_t)bo.cpu;
         return 0;
      }
   return 0xe00002bd;
}

static int
k_give(struct hakios_mali_give *g)
{
   const uint64_t n = K.given + 1, vtc = g->pass.chain[HAKIOS_MALI_VERTEX], frag = g->pass.chain[HAKIOS_MALI_FRAGMENT];
   uint64_t number;
   if (g->pass.after[0] >= n || g->pass.after[1] >= n || g->count > 16 || !K.mem->gpu.ops->submit(K.mem->gpu.impl, vtc, frag, &number))
      return K.bad++, 0xe00002c2;
   if (g->count)
      memcpy(K.pass[n % PASSES].surfaces, (void *)(uintptr_t)g->surfaces, g->count * 4);
   for (unsigned i = 0; i < g->count; i++) {
      const uint32_t h = K.pass[n % PASSES].surfaces[i] & ~HAKIOS_MALI_DRAWN;
      K.bad += !h || h > 1024 || K.bo[h - 1].kind != HAKIOS_MALI_SURFACE + 1;
   }
   for (unsigned c = 0; c < 2; c++) /* the GPU marks each job done */
      for (uint64_t job = g->pass.chain[c]; job;) {
         uint32_t *w = mm_fake_gpu_cpu(K.mem, job, 32);
         if (!w)
            return K.bad++, 0xe00002c2;
         w[0] = 1;
         job = w[6] | (uint64_t)w[7] << 32;
      }
   g->number = K.given = n;
   K.pass[n % PASSES].give = *g;
   if (!K.hold)
      SHOWN->done = n;
   return 0;
}

kern_return_t
IOConnectCallStructMethod(io_connect_t connect, uint32_t selector, const void *in, size_t in_size, void *out, size_t *out_size)
{
   static const size_t sizes[] = {sizeof(struct hakios_mali_open), sizeof(struct hakios_mali_buffer), sizeof(struct hakios_mali_buffer),
                                  sizeof(struct hakios_mali_give), sizeof(struct hakios_mali_wait),
                                  sizeof(struct hakios_mali_give_all)};
   if (connect != 9 || selector > HAKIOS_MALI_GIVE_ALL || *out_size != sizes[selector] ||
       (selector == HAKIOS_MALI_OPEN ? in || in_size : in_size != sizes[selector]))
      return K.bad++, 0xe00002c2;
   if (K.refuse == (int)selector)
      return K.refuse = -1, 0xe00002bc;
   if (selector == HAKIOS_MALI_OPEN) {
      struct hakios_mali_open *o = out;
      *o = (struct hakios_mali_open){.info = {.gpu_id = K.chip, .shader_present = 0x670077, .tiler_features = 0x809,
                                              .max_threads = 1024, .max_workgroup = 1024, .thread_features = 4u << 24, .passes = 64},
                                     .shown = (uintptr_t)K.shown_page};
      return 0;
   }
   memmove(out, in, in_size);
   if (selector == HAKIOS_MALI_BUFFER)
      return k_buffer(out);
   K.calls += selector == HAKIOS_MALI_GIVE || selector == HAKIOS_MALI_GIVE_ALL;
   if (selector == HAKIOS_MALI_GIVE)
      return k_give(out);
   if (selector == HAKIOS_MALI_GIVE_ALL) {
      struct hakios_mali_give_all *a = out;
      const struct hakios_mali_give *gives = (const void *)(uintptr_t)a->gives;
      K.bad += a->count > HAKIOS_MALI_GIVES;
      for (a->taken = 0; a->taken < a->count; a->taken++) {
         struct hakios_mali_give one = gives[a->taken];
         if (K.given + 1 == K.refuse_pass) {
            K.refuse_pass = 0;
            a->result = 0xe00002bc;
            return 0;
         }
         K.bad += one.number != K.given + 1; /* it foresaw the number */
         if ((a->result = (uint32_t)k_give(&one)))
            return 0;
      }
      return 0;
   }
   if (selector == HAKIOS_MALI_FREE) {
      const uint32_t h = ((struct hakios_mali_buffer *)out)->handle;
      K.frees++;
      if (!h || h > 1024 || !K.bo[h - 1].kind)
         return K.bad++, 0xe00002c2;
      K.mem->gpu.ops->bo_free(K.mem->gpu.impl, &K.bo[h - 1].bo);
      K.bo[h - 1].kind = 0;
      return 0;
   }
   struct hakios_mali_wait *w = out;
   K.waits++;
   if (w->pass > K.given)
      return K.bad++, 0xe00002c2;
   if (SHOWN->done < w->pass)
      usleep(200);
   w->result = SHOWN->failed == w->pass ? HAKIOS_MALI_FAILED : SHOWN->done >= w->pass ? HAKIOS_MALI_DONE : HAKIOS_MALI_LATE;
   return 0;
}

static unsigned
k_live(void)
{
   unsigned n = 0;
   for (unsigned i = 0; i < 1024; i++)
      n += K.bo[i].kind != 0;
   return n;
}

static void
k_reset(void)
{
   if (K.mem)
      mm_fake_gpu_destroy(K.mem);
   uint8_t *page = K.shown_page ? K.shown_page : aligned_alloc(16384, 4 * 65536);
   memset(&K, 0, sizeof(K));
   memset(page, 0, 4 * 65536);
   K.shown_page = page;
   for (unsigned i = 1; i < 4; i++)
      K.surface[i] = page + i * 65536;
   K.mem = mm_fake_gpu_new();
   K.present = true;
   K.refuse = -1;
   K.chip = MM_GPU_ID | 1; /* the revision's status, as a Note20 Ultra's says */
}

static struct mm_fake_gpu *
k_memory(NmbDevice *d)
{
   (void)d;
   return K.mem;
}

/* ---- the frame ------------------------------------------------------------------------------------------------------ */

static void
test_frame(void)
{
   k_reset();
   mm_test_frame("hakios", k_memory);
   CHECK(K.bad == 0, "%u requests the kernel would refuse", K.bad);
   CHECK(K.given == 1 && K.owns == 1, "one pass, given at once (%llu), and one import (%u)", (unsigned long long)K.given, K.owns);
   CHECK(k_live() == 0 && K.opened == 0, "nothing left behind: %u buffers, %u connections", k_live(), K.opened);
}

/* ---- the device ----------------------------------------------------------------------------------------------------- */

static void
test_open(void)
{
   k_reset();
   K.present = false;
   CHECK(!mm_hakios_gpu_open() && strstr(mm_last_error(), "no service HakiosMali"), "no service: %s", mm_last_error());
   K.present = true;
   K.refuse = HAKIOS_MALI_OPEN;
   CHECK(!mm_hakios_gpu_open() && strstr(mm_last_error(), "would not open") && !K.opened, "refused: %s", mm_last_error());
   K.chip = 0x70900000;
   CHECK(!mm_hakios_gpu_open() && strstr(mm_last_error(), "0x70900000") && !K.opened, "another chip: %s", mm_last_error());
   K.chip = MM_GPU_ID | 1; /* the revision's status, as a Note20 Ultra's says */
   struct mm_gpu *g = mm_hakios_gpu_open();
   CHECK(g && g->gpu_id == MM_GPU_ID /* the key of what shaders.pack holds */ && g->shader_present == 0x670077 && g->tiler_features == 0x809 &&
            g->max_threads_per_core == 1024 && g->max_threads_per_wg == 1024 && g->max_tasks_per_core == 4,
         "what the chip says of itself");
   if (g)
      g->ops->close(g->impl);
   CHECK(!K.opened && !K.bad, "closed");
}

/* ---- memory --------------------------------------------------------------------------------------------------------- */

static uint64_t cleaned;
static void count_clean(const void *p, uint64_t n) { (void)p; cleaned += n; }

static void
test_memory(void)
{
   k_reset();
   struct mm_gpu *g = mm_hakios_gpu_open();
   CHECK(g, "device: %s", mm_last_error());
   if (!g)
      return;
   g->sync_by_caller = true;
   mm_cache_clean_hook = count_clean;
   struct mm_bo a, b, c, s, t;
   CHECK(g->ops->bo_new(g->impl, 4096, true, "mm-code", &a) && a.exec && a.handle && a.cpu, "a buffer of code");
   g->ops->bo_free(g->impl, &a);
   CHECK(K.frees == 1 && !K.bad && !a.handle, "freed by its handle");
   K.refuse = HAKIOS_MALI_BUFFER;
   CHECK(!g->ops->bo_new(g->impl, 4096, false, "x", &a) && strstr(mm_last_error(), "0xe00002bc"), "none left: %s", mm_last_error());

   uint8_t *mine = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   uint8_t *page = (uint8_t *)(((uintptr_t)mine + 16383) & ~(uintptr_t)16383);
   CHECK(g->ops->bo_import(g->impl, page + 4096, 8192, "m", &b) && b.imported && !b.kernel_syncs && b.cpu == page + 4096 && !K.bad,
         "whole pages for the kernel");
   CHECK(mm_fake_gpu_cpu(K.mem, b.gpu, 8192) == page + 4096, "its first byte is the caller's");
   CHECK(g->ops->bo_import(g->impl, page + 8192, 4096, "m", &c) && c.gpu == b.gpu + 4096 && K.owns == 1, "a part of it again: the same import");
   CHECK(g->ops->is_imported(g->impl, b.gpu + 100) && !g->ops->is_imported(g->impl, b.gpu + 8192), "imported, and where it ends");
   g->ops->bo_free(g->impl, &b);
   CHECK(K.frees == 1, "still used");
   cleaned = 0;
   const struct mm_range part = {.gpu = c.gpu - 64, .size = 128};
   g->ops->sync(g->impl, &part, 1);
   CHECK(cleaned == 128, "the range's part cleaned (%llu)", (unsigned long long)cleaned);

   CHECK(g->ops->bo_surface(g->impl, 2, K.surface[2], K.surface[2], 65536, "s", &s) && s.imported && s.kernel_syncs, "a surface: %s", mm_last_error());
   CHECK(g->ops->bo_surface(g->impl, 2, K.surface[2], K.surface[2], 65536, "s", &t) && t.gpu == s.gpu && K.surfaces == 1, "again: the same");
   CHECK(!g->ops->is_imported(g->impl, s.gpu), "its caches are the kernel's to keep");
   cleaned = 0;
   g->ops->sync(g->impl, NULL, 0);
   CHECK(cleaned == 8192, "every import but the surfaces cleaned (%llu)", (unsigned long long)cleaned);
   const struct mm_range look = {.gpu = s.gpu, .size = 4096, .written = true};
   g->ops->sync(g->impl, &look, 1);
   CHECK(cleaned == 8192 + 4096, "a surface when it is asked for by name");
   CHECK(!g->ops->bo_surface(g->impl, 5, page, page, 4096, "s", &a) && !g->ops->bo_surface(g->impl, 1, K.surface[1], K.surface[1], 131072, "s", &a),
         "no such surface; more than it has");
   g->ops->bo_free(g->impl, &c);
   g->ops->bo_free(g->impl, &s);
   g->ops->bo_free(g->impl, &t);
   CHECK(k_live() == 0 && !K.bad, "%u buffers left, %u bad requests", k_live(), K.bad);
   struct mm_drm_stats st;
   g->ops->stats(g->impl, &st);
   uint64_t live = 0;
   for (unsigned k = 0; k < MM_BO_KINDS; k++)
      live += st.live_bos[k] + st.live_bytes[k];
   CHECK(live == 0 && st.imports == 2 && st.import_hits == 2, "counted: %llu alive, %llu imports, %llu again", (unsigned long long)live,
         (unsigned long long)st.imports, (unsigned long long)st.import_hits);
   munmap(mine, 65536);
   mm_cache_clean_hook = NULL;
   g->ops->close(g->impl);
}

/* ---- waiting -------------------------------------------------------------------------------------------------------- */

static void
test_wait(void)
{
   k_reset();
   struct mm_gpu *g = mm_hakios_gpu_open();
   struct mm_bo bo;
   uint64_t n[3];
   if (!g || !g->ops->bo_new(g->impl, 4096, false, "t", &bo))
      return;
   g->sync_by_caller = true;
   memset(bo.cpu, 0, 4096);
   K.hold = true;
   for (unsigned i = 0; i < 3; i++)
      CHECK(g->ops->submit(g->impl, bo.gpu, 0, &n[i]) && n[i] == i + 1 &&
               K.pass[n[i]].give.pass.after[HAKIOS_MALI_VERTEX] == i, "pass %u, of which nothing is known: after all before", i + 1);
   CHECK(g->ops->wait(g->impl, n[0], 1000000) == 1 && K.waits > 0, "not over: late");
   K.waits = 0;
   SHOWN->done = 2;
   CHECK(g->ops->wait(g->impl, n[1], UINT64_MAX) == 0 && K.waits == 0, "over: read from the page, the kernel not asked");
   SHOWN->failed = 2;
   CHECK(g->ops->wait(g->impl, n[1], UINT64_MAX) == -1 && strstr(mm_last_error(), "pass 2 failed"), "failed: %s", mm_last_error());
   CHECK(g->ops->wait(g->impl, n[0], UINT64_MAX) == 0, "another's failure is not its own");
   CHECK(g->ops->wait(g->impl, 4, 0) == -1 && g->ops->wait(g->impl, 0, 0) == -1 && !K.bad, "a pass never given");
   K.refuse = HAKIOS_MALI_GIVE;
   uint64_t none = 77;
   CHECK(!g->ops->submit(g->impl, bo.gpu, 0, &none) && none == 77 && strstr(mm_last_error(), "did not take"), "refused: %s", mm_last_error());
   CHECK(g->ops->submit(g->impl, bo.gpu, 0, &none) && none == 4, "and the next is the fourth");
   /* several in one call; one refused in the middle: those before it are given, those after it not */
   struct mm_give gives[MM_GIVES + 1];
   unsigned given = 99;
   for (unsigned i = 0; i <= MM_GIVES; i++)
      gives[i] = (struct mm_give){NULL, bo.gpu, 0};
   K.calls = 0;
   CHECK(g->ops->give_all(g->impl, gives, 5, &given, &none) && given == 5 && none == 9 && K.given == 9 && K.calls == 1 && !K.bad,
         "five in a call: %u, the last is %llu (%u calls, %u bad)", given, (unsigned long long)none, K.calls, K.bad);
   for (unsigned i = 5; i <= 9; i++)
      CHECK(K.pass[i].give.pass.after[HAKIOS_MALI_VERTEX] == i - 1, "pass %u after the one before it", i);
   K.refuse_pass = 12;
   CHECK(!g->ops->give_all(g->impl, gives, 4, &given, &none) && given == 2 && none == 11 && strstr(mm_last_error(), "did not take"),
         "the third of four refused: %u given, the last is %llu: %s", given, (unsigned long long)none, mm_last_error());
   CHECK(g->ops->submit(g->impl, bo.gpu, 0, &none) && none == 12 && K.pass[12].give.pass.after[HAKIOS_MALI_VERTEX] == 11,
         "the next has the refused one's number, and waits for those that were given");
   K.refuse_pass = 13;
   none = 77;
   CHECK(!g->ops->give_all(g->impl, gives, 3, &given, &none) && given == 0 && none == 77, "the first refused: none given");
   K.refuse = HAKIOS_MALI_GIVE_ALL;
   CHECK(!g->ops->give_all(g->impl, gives, 3, &given, &none) && given == 0 && none == 77, "the whole call refused");
   CHECK(!g->ops->give_all(g->impl, gives, MM_GIVES + 1, &given, &none) && given == MM_GIVES && none == 12 + MM_GIVES && !K.bad,
         "no more than a call takes: %u (%u bad)", given, K.bad);
   g->ops->bo_free(g->impl, &bo);
   g->ops->close(g->impl);
}

/* ---- the order: random passes, and whether any of them could run too early ------------------------------------------- */

struct model {
   struct mm_range r[6];
   unsigned n;
   bool all;
   uint64_t after[MM_CHAINS], heap_lo, heap_hi;
};

static bool
model_clash(const struct model *later, unsigned chain, const struct model *earlier)
{
   if (later->all || earlier->all)
      return true;
   for (unsigned i = 0; i < later->n; i++)
      for (unsigned j = 0; j < earlier->n; j++) {
         const struct mm_range *a = &later->r[i], *b = &earlier->r[j];
         if ((a->chains & (1u << chain)) && (a->written || b->written) && a->gpu < b->gpu + b->size && b->gpu < a->gpu + a->size)
            return true;
      }
   return chain == MM_CHAIN_VERTEX && later->heap_lo < earlier->heap_hi && earlier->heap_lo < later->heap_hi;
}

/* early: pairs that could run together and must not; idle: chains that wait for a pass they have nothing to do with */
static void
order_run(unsigned seed, unsigned *early, unsigned *idle, unsigned *beside)
{
   static struct model m[600];
   struct mm_device dev = {.tiler_heap = {.gpu = 1ull << 40, .size = 64 << 20}};
   uint8_t desc[64];
   struct mm_order *o = mm_order_new();
   uint64_t done = 0;
   srand(seed);
   *early = *idle = *beside = 0;
   for (unsigned n = 1; n < 600; n++) {
      struct model *me = &m[n];
      struct mm_pass pass = {.dev = &dev, .tiler_heap_desc = {.cpu = desc}};
      memset(me, 0, sizeof(*me));
      me->n = rand() % 7;
      me->all = rand() % 50 == 0;
      for (unsigned i = 0; i < me->n; i++)
         me->r[i] = (struct mm_range){.gpu = 0x100000 + rand() % 24 * 4096, .size = 4096 * (1 + rand() % 2),
                                      .written = rand() % 4 == 0, .chains = 1 + rand() % 3};
      const unsigned kind = rand() % 10; /* no draws, too much for a half, or an ordinary one */
      pass.heap_need = kind == 0 ? 0 : kind == 1 ? 40 << 20 : 1 << 20;
      if (!mm_order_next(o, &pass, me->r, me->n, me->all, done, me->after))
         return;
      if (pass.heap_need) {
         me->heap_lo = pass.heap_at;
         me->heap_hi = pass.heap_at + pass.heap_bytes;
         *early += pass.heap_bytes < pass.heap_need || me->heap_lo < dev.tiler_heap.gpu ||
                   me->heap_hi > dev.tiler_heap.gpu + dev.tiler_heap.size;
      }
      mm_order_given(o, n);
      for (unsigned c = 0; c < MM_CHAINS; c++) {
         for (uint64_t e = done + 1; e < n; e++)
            if (e > me->after[c] && model_clash(me, c, &m[e]))
               ++*early;
         if (me->after[c] > done && !model_clash(me, c, &m[me->after[c]]) && me->after[c] + 64 != n)
            ++*idle;
         *beside += me->after[c] + 1 < n;
      }
      /* the kernel takes 64 at once */
      if (rand() % 3)
         done += rand() % (n - done + 1);
      if (n - done >= 64)
         done = n - 63;
   }
   mm_order_free(o);
}

static void
test_order(void)
{
   unsigned early = 0, idle = 0, beside = 0;
   for (unsigned seed = 1; seed <= 40; seed++) {
      unsigned e, i, b;
      order_run(seed, &e, &i, &b);
      early += e, idle += i, beside += b;
   }
   CHECK(early == 0, "24000 random passes: %u could have run before what they need", early);
   CHECK(idle == 0, "and %u waited for a pass they have nothing to do with", idle);
   CHECK(beside > 10000, "%u chains could run beside the pass before", beside);
   for (mm_order_mutation = 1; mm_order_mutation <= 2; mm_order_mutation++) {
      order_run(1, &early, &idle, &beside);
      CHECK(early > 0, "twin %u (%s) is caught", mm_order_mutation, mm_order_mutation == 1 ? "a write does not wait for a read" : "the heap's halves not waited for");
   }
   mm_order_mutation = 0;
}

/* ---- Metal's passes ------------------------------------------------------------------------------------------------- */

static NmbRenderPipeline *
quad(NmbDevice *dev)
{
   NmbLibrary *lib = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tri_vs") : NULL, *fs = lib2 ? mmd_function_new(lib2, "mm_tri_fs") : NULL;
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   d->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   d->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = vs && fs ? mmd_render_pipeline_new(dev, d) : NULL;
   free(d);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   return p;
}

/* A chain as glass draws it: a page into a surface, a blur of it into A, of A into B, and B back onto the surface. */
static void
test_chain(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("hakios", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbBuffer *pixels = mmd_buffer_new_surface(dev, 3, K.surface[3], K.surface[3], 65536);
   NmbBuffer *unused = mmd_buffer_new_surface(dev, 1, K.surface[1], K.surface[1], 65536);
   const struct NmbSurfacePlane sp = {.bytes_per_row = 256};
   NmbTexture *screen = pixels ? mmd_texture_new_iosurface(pixels, &td, &sp) : NULL;
   NmbTexture *a = mmd_texture_new(dev, &td), *b = mmd_texture_new(dev, &td);
   CHECK(q && screen && a && b && unused && K.surfaces == 2, "a surface as a target: %s", mmd_last_error());
   if (!q || !screen || !a || !b)
      return;
   K.hold = true;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   NmbTexture *page = mmd_texture_new(dev, &td), *from[4] = {page, screen, a, b}, *to[4] = {screen, a, b, screen};
   const struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbRenderPipeline *pipe = quad(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   CHECK(vbo && page && smp && pipe && cb, "what the chain draws with: %s", mmd_last_error());
   for (unsigned i = 0; i < 4 && pipe; i++) {
      struct NmbRenderPassDescriptor rp = {.width = 64, .height = 64};
      rp.colors[0] = (struct NmbPassAttachment){.texture = to[i], .load = 2, .store = 1};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
      CHECK(enc && mmd_render_set_pipeline(enc, pipe) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 30) &&
               mmd_encoder_set_texture(enc, 2, from[i], 0) && mmd_encoder_set_sampler(enc, 2, smp, 0) &&
               mmd_render_draw(enc, 4, 0, 4, 1, 0) && mmd_encoder_end(enc), "pass %u: %s", i + 1, mmd_last_error());
   }
   CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait_scheduled(cb), "committed: %s", mmd_last_error());
   CHECK(K.given == 4 && !K.bad, "four passes given while none is over (%llu, %u bad)", (unsigned long long)K.given, K.bad);
   for (unsigned n = 1; n <= 4 && K.given == 4; n++) {
      const struct hakios_mali_pass *p = &K.pass[n].give.pass;
      CHECK(p->after[HAKIOS_MALI_FRAGMENT] == n - 1, "pass %u: its pixels after pass %u's (%llu)", n, n - 1,
            (unsigned long long)p->after[HAKIOS_MALI_FRAGMENT]);
      CHECK(p->after[HAKIOS_MALI_VERTEX] == (n > 2 ? n - 2 : 0), "its vertices beside them: after %llu", (unsigned long long)p->after[HAKIOS_MALI_VERTEX]);
      const bool on = n == 1 || n == 2 || n == 4;
      const uint32_t drawn = n == 2 ? 0 : HAKIOS_MALI_DRAWN;
      CHECK(K.pass[n].give.count == on && (!on || (K.bo[(K.pass[n].surfaces[0] & 0xffff) - 1].bo.cpu == K.surface[3] &&
                                                 (K.pass[n].surfaces[0] & HAKIOS_MALI_DRAWN) == drawn)),
            "the surface named by the passes that use it, drawn by those that draw it (pass %u: %u)", n, K.pass[n].give.count);
   }
   K.hold = false;
   __atomic_store_n(&SHOWN->done, K.given, __ATOMIC_RELEASE);
   CHECK(mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4, "and they end");
   mmd_command_buffer_release(cb);
   mmd_render_pipeline_release(pipe);
   mmd_sampler_release(smp);
   mmd_buffer_release(vbo);
   mmd_texture_release(page);
   mmd_texture_release(a);
   mmd_texture_release(b);
   mmd_texture_release(screen);
   mmd_buffer_release(pixels);
   mmd_buffer_release(unused);
   mmd_queue_release(q);
   mmd_device_release(dev);
   CHECK(k_live() == 0 && K.opened == 0 && !K.bad, "%u buffers left", k_live());
}

void
mm_test_hakios(void)
{
   test_open();
   test_memory();
   test_wait();
   test_order();
   test_frame();
   test_chain();
   if (K.mem)
      mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
   K.present = false;
}
