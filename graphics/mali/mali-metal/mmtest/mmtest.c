/* SPDX-License-Identifier: MIT */
/*
 * mmtest: the M1 test of the native Metal driver, a command-line program that opens the device itself (no process is
 * switched to the native driver). It goes through the same calls the frontend makes (the mmd_* ABI).
 *
 *   mmtest [--backend panfrost|fake] [--verbose] device
 *   mmtest [--backend ...] [--target buffer|texture] clear W H R G B A [out.bgra]
 *                                                            clear a W x H BGRA8 target and read it back
 *   mmtest [--backend ...] [--target ...] [--cache DIR] [--builtin|--m2] triangle W H [out.bgra]
 *                                                            one textured triangle over the clear colour
 *   mmtest --reference triangle W H out.bgra                 the CPU's picture of the same (no GPU), for comparison
 *
 * The triangle's shaders are Metal's: mm_tri_vs and mm_tri_fs (mali-metal/shaders/mm_tri_*.ll, AIR assembled at build time),
 * through the AIR front end and Mesa's Bifrost compiler in this process; --cache DIR keeps the binaries in
 * DIR/mali-metal (a second run takes them from there), --builtin uses the nir_builder versions of M0 instead.
 * --m2 draws the same picture the way backboardd's passes draw: mm_tint_vs/mm_tint_fs read constant buffers (an offset
 * of 0 by setVertexBytes:, a tint of 1 from a buffer), the triangle is an indexed draw with a base vertex (behind a
 * junk vertex), and back faces are culled with Metal's default clockwise front -- the triangle is clockwise on the
 * target, so a wrong winding loses the whole triangle.
 *
 * The target is a no-copy buffer over 16 KiB aligned memory, as an IOSurface arrives. The triangle covers the target's
 * upper-left half: corners (0,0), (W,0), (0,H) in pixels, so with W = 2H no pixel centre lies on an edge and the
 * rasterisation rule does not matter; its texture is the 64x64 pattern of the host tests, sampled nearest, (u,v) =
 * (x/W, y/H), so no sample lands on a texel boundary either. The GPU's picture therefore has to match the CPU's
 * exactly. With --backend fake nothing executes: the program only proves the encoding path on the host.
 *
 * N1c (after the first phone run read its own 0x5a fill back): --verbose prints every SUBMIT's and wait's return value,
 * each job's header as the GPU left it (exception status, first incomplete task, fault pointer) and render target 0 as
 * the framebuffer descriptor names it; a no-copy target is read three times (at completion, 100 ms later, after mmtest's
 * own DC CIVAC); --target texture draws into the driver's own write-combined memory instead, where no cache line can be
 * stale, to tell a coherence fault from a GPU that wrote nothing.
 *
 * N1d (N1c's GPU wrote nothing, even into its own memory): a clear now writes every tile (clean tile write enable, as
 * panvk's LOAD_OP_CLEAR; without it a pass of no draws writes nothing back); --verbose also prints each job's status
 * before the submit, and after the wait the framebuffer descriptor, the fragment job, the tiler context and heap and
 * each draw's positions as the GPU left them (0xeeeeeeee: not written); `probe` runs WRITE_VALUE jobs into the
 * driver's memory, a no-copy page and the job buffer, with no tiler, shader or framebuffer in between.
 *
 * N1e (N1d: the clear right, the triangle binned -- the tiler allocated its polygon list -- and never written): the
 * fragment RSD's depth function was a zero field, NEVER, and the tile buffer's depth test runs without a depth
 * attachment too; it is ALWAYS now, with the rest of PanVK's state for no depth/stencil test (alpha test ALWAYS, depth
 * clip, no overdraw hints). --verbose adds each draw's vertex and tiler jobs, primitive, viewport, fragment RSD and
 * blend records (every word and the fields that decide visibility) and the polygon list from the tiler context's
 * pointer to the heap's bottom.
 *
 * N3 (M2): `features W H` runs M2's features on the GPU, each against the CPU's answer: MTLLoadActionLoad (the
 * triangle over a background the pass loads), setVertexBytes: (the triangle's vertices by value), backboardd's drawable
 * pass (colours 1 and 2 memoryless, a draw writing colours 0 and 1, one reading [[color(1)]] back), and a 5-level
 * texture (a pass into each level, a view of level 1 drawn into level 3, a fence between); then setPurgeableState.
 *
 * N10.1: `--hole triangle W H` is --m2's draw through mm_ahole_vs, which reads its uv from attribute 2, behind an
 * attribute it never reads. That is the shape of backboardd's hung vertex job: QuartzCore's fixed_vert_lph_spc reads
 * attributes 0, 1 and 3. The renderer state's attribute count was the number of attributes read (2 here), so the load
 * of attribute 2 was past it. On N10 that job never completed (js_status 0x8 at the kernel's 2 s). From N10.1 the
 * count is the last index read + 1, and the picture must equal --m2's.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mali_metal.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

/* Which build this is, in the first line of every run (the phone sheet's expected lines name it). */
#define MMTEST_TAG "n3"

static bool use_builtin, use_m2, use_hole, target_texture;

int mmtest_depth(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, bool fake);
int mmtest_pictures(NmbDevice *dev, NmbQueue *q, char **names, int count, bool fake); /* mmtest/pictures.c */

enum { FMT_RGBA8 = 70, FMT_BGRA8 = 80, LOAD_CLEAR = 2, STORE_STORE = 1, PRIM_TRIANGLE = 3, FLOAT2 = 29 };

struct target {
   void *mem; /* the no-copy buffer's pages; with --target texture, where its bytes are read back to */
   NmbBuffer *buf;
   NmbTexture *tex;
   uint32_t w, h, pitch;
   size_t size;
};

static uint32_t
pattern(unsigned i)
{
   return 0xff000000u | (i * 2654435761u >> 8); /* RGBA8 in memory: R in the low byte */
}

static uint8_t
unorm8(double v)
{
   v = v < 0 ? 0 : v > 1 ? 1 : v;
   return (uint8_t)(v * 255.0 + 0.5);
}

/* A BGRA8 pixel as a little-endian word, from an RGBA8 one. */
static uint32_t
rgba_to_bgra(uint32_t p)
{
   return (p & 0xff00ff00u) | ((p & 0xff) << 16) | ((p >> 16) & 0xff);
}

static uint32_t
clear_word(const double c[4])
{
   return (uint32_t)unorm8(c[3]) << 24 | (uint32_t)unorm8(c[0]) << 16 | (uint32_t)unorm8(c[1]) << 8 | unorm8(c[2]);
}

/* The CPU's triangle: inside strictly (no centre is on an edge), the nearest texel of the pattern. */
static void
reference(uint32_t *out, uint32_t w, uint32_t h, uint32_t pitch_px, uint32_t clear)
{
   for (uint32_t y = 0; y < h; y++) {
      for (uint32_t x = 0; x < w; x++) {
         const double cx = x + 0.5, cy = y + 0.5;
         uint32_t v = clear;
         if (cx / w + cy / h < 1.0) {
            const unsigned tu = (unsigned)(cx / w * 64), tv = (unsigned)(cy / h * 64);
            v = rgba_to_bgra(pattern(tv * 64 + tu));
         }
         out[y * pitch_px + x] = v;
      }
   }
}

static bool
write_file(const char *path, const uint32_t *px, uint32_t w, uint32_t h, uint32_t pitch_px)
{
   FILE *f = fopen(path, "wb");
   if (!f)
      return false;
   bool ok = true;
   for (uint32_t y = 0; y < h && ok; y++)
      ok = fwrite(px + (size_t)y * pitch_px, 4, w, f) == w;
   return fclose(f) == 0 && ok;
}

static bool
target_new(NmbDevice *dev, uint32_t w, uint32_t h, struct target *t)
{
   memset(t, 0, sizeof(*t));
   t->w = w;
   t->h = h;
   struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = w, .height = h, .levels = 1, .samples = 1};
   if (target_texture) {
      /* the driver's own memory (CREATE_BO, mapped write-combined: no cache line of it is ever stale) */
      t->pitch = w * 4;
      t->size = (size_t)t->pitch * h;
      t->mem = malloc(t->size);
      if (!t->mem)
         return false;
      memset(t->mem, 0x5a, t->size);
      t->tex = mmd_texture_new(dev, &td);
      return t->tex != NULL;
   }
   t->pitch = (uint32_t)mmd_device_linear_bytes_per_row(dev, FMT_BGRA8, w);
   t->size = ((size_t)t->pitch * h + 16383) & ~(size_t)16383;
   if (posix_memalign(&t->mem, 16384, t->size) != 0)
      return false;
   memset(t->mem, 0x5a, t->size); /* not the clear colour: an unwritten pixel shows */
   t->buf = mmd_buffer_new_no_copy(dev, t->mem, t->size, 0);
   t->tex = t->buf ? mmd_texture_new_on_buffer(t->buf, &td, 0, t->pitch, true) : NULL;
   return t->tex != NULL;
}

static void
target_describe(const struct target *t)
{
   if (target_texture)
      printf("mali-metal: mmtest %s, target: the driver's texture (read back with getBytes)\n", MMTEST_TAG);
   else
      printf("mali-metal: mmtest %s, target: a no-copy buffer at %p, GPU 0x%llx, %u bytes a row, %zu bytes\n", MMTEST_TAG,
             t->mem, t->buf ? (unsigned long long)mmd_buffer_gpu_address(t->buf) : 0ull, t->pitch, t->size);
}

/* Where the GPU's pixels are for the CPU: a texture's copied out (getBytes), a no-copy buffer's in place. */
static bool
target_read(struct target *t)
{
   if (!target_texture)
      return true;
   const uint64_t region[6] = {0, 0, 0, t->w, t->h, 1};
   return mmd_texture_get_bytes(t->tex, t->mem, t->pitch, t->size, t->size, region, 0, 0);
}

static void
sleep_ms(unsigned ms)
{
   struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000};
   nanosleep(&ts, NULL);
}

/* The driver cleaned and invalidated the no-copy buffer's lines after the wait; a second and a third read say whether
 * a late GPU write or a stale line were the trouble: after 100 ms, then after mmtest's own DC CIVAC over the target. */
typedef unsigned (*count_fn)(const struct target *, const void *ctx);

static void
target_reread(struct target *t, count_fn count, const void *ctx, const char *what)
{
   if (target_texture)
      return;
   sleep_ms(100);
   printf("mali-metal: read-back after 100 ms: %u %s\n", count(t, ctx), what);
   mm_cache_clean_invalidate(t->mem, t->size);
   printf("mali-metal: read-back after mmtest's own DC CIVAC: %u %s\n", count(t, ctx), what);
}

/* --verbose: what the kernel interface said */
static void
drm_report(NmbDevice *dev, bool fake)
{
   if (!mm_verbose || fake)
      return;
   struct mm_drm_stats st;
   mm_drm_gpu_stats(mm_objects_gpu(dev), &st);
   printf("mali-metal: drm: %llu submits (last: vertex/tiler %d, fragment %d, errno %d), %llu waits (last: %d, errno %d, "
          "%llu us), imported memory synced %llu times, %llu bytes\n", (unsigned long long)st.submits,
          st.last_submit_vtc, st.last_submit_frag, st.last_submit_errno, (unsigned long long)st.waits, st.last_wait,
          st.last_wait_errno, (unsigned long long)st.last_wait_us, (unsigned long long)st.host_syncs,
          (unsigned long long)st.host_sync_bytes);
}

static void
target_free(struct target *t)
{
   mmd_texture_release(t->tex);
   mmd_buffer_release(t->buf);
   free(t->mem);
   t->mem = NULL;
}

/* Commits, waits; 0 when the command buffer completed, 1 when it faulted or failed. */
static int
run(NmbCommandBuffer *cb)
{
   if (!mmd_command_buffer_commit(cb) || mmd_command_buffer_wait(cb, 5000) != 0) {
      fprintf(stderr, "mali-metal: commit: %s\n", mmd_last_error());
      return 1;
   }
   if (mmd_command_buffer_status(cb) != 4) {
      char err[256];
      mmd_command_buffer_error(cb, err, sizeof(err));
      fprintf(stderr, "mali-metal: the command buffer failed (status %llu): %s\n",
              (unsigned long long)mmd_command_buffer_status(cb), err);
      return 1;
   }
   return 0;
}

static unsigned
count_differ(const uint32_t *a, const uint32_t *b, uint32_t w, uint32_t h, uint32_t pitch_px)
{
   unsigned n = 0;
   for (uint32_t y = 0; y < h; y++)
      for (uint32_t x = 0; x < w; x++)
         n += a[y * pitch_px + x] != b[y * pitch_px + x];
   return n;
}

static int
cmd_device(NmbDevice *dev)
{
   char name[96];
   const struct mm_gpu *g = mm_objects_gpu(dev);
   mmd_device_name(dev, name, sizeof(name));
   printf("mali-metal: mmtest %s\n", MMTEST_TAG);
   printf("mali-metal: device %s, gpu_id 0x%08llx, tiler levels %u\n", name, (unsigned long long)g->gpu_id,
          (g->tiler_features >> 8) & 0xf);
   return 0;
}

/* N1d: WRITE_VALUE jobs into the driver's memory, into a 16 KiB aligned no-copy page and into the job buffer itself:
 * whether a GPU write reaches what the CPU reads, without a tiler, a shader or a framebuffer in between. */
static int
cmd_probe(NmbDevice *dev)
{
   void *mem = NULL;
   if (posix_memalign(&mem, 16384, 16384) != 0)
      return 1;
   printf("mali-metal: mmtest %s, probe\n", MMTEST_TAG);
   fflush(stdout);
   const int rc = mm_write_probe(mm_objects_gpu(dev), mem, 16384, stdout);
   free(mem);
   return rc;
}

static unsigned
count_clear(const struct target *t, const void *ctx)
{
   const uint32_t want = *(const uint32_t *)ctx, *px = t->mem;
   unsigned good = 0;
   for (uint32_t y = 0; y < t->h; y++)
      for (uint32_t x = 0; x < t->w; x++)
         good += px[y * (t->pitch / 4) + x] == want;
   return good;
}

static unsigned
count_triangle(const struct target *t, const void *ctx)
{
   return count_differ(ctx, t->mem, t->w, t->h, t->pitch / 4);
}

static int
cmd_clear(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, const double c[4], const char *out, bool fake)
{
   struct target t;
   if (!target_new(dev, w, h, &t)) {
      fprintf(stderr, "mali-metal: target: %s\n", mmd_last_error());
      return 1;
   }
   target_describe(&t);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
   pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
   memcpy(pass.colors[0].clear, c, sizeof(pass.colors[0].clear));
   NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
   int faults = !enc || !mmd_encoder_end(enc);
   if (faults)
      fprintf(stderr, "mali-metal: encoder: %s\n", mmd_last_error());
   else
      faults = run(cb);
   const uint32_t want = clear_word(c), *px = t.mem;
   if (!target_read(&t))
      fprintf(stderr, "mali-metal: getBytes: %s\n", mmd_last_error());
   const unsigned good = count_clear(&t, &want);
   printf("mali-metal: clear %ux%u BGRA8: %u/%u pixels 0x%08x (bytes B G R A = %02x %02x %02x %02x)%s\n", w, h, good,
          w * h, want, want & 0xff, (want >> 8) & 0xff, (want >> 16) & 0xff, want >> 24,
          fake ? " (fake GPU: nothing executes)" : "");
   if (good != w * h)
      printf("mali-metal: first pixel 0x%08x, last 0x%08x\n", px[0], px[(h - 1) * (t.pitch / 4) + w - 1]);
   if (!fake)
      target_reread(&t, count_clear, &want, "pixels right");
   printf("mali-metal: faults %d\n", faults);
   drm_report(dev, fake);
   if (out && !write_file(out, px, w, h, t.pitch / 4))
      fprintf(stderr, "mali-metal: cannot write %s\n", out);
   mmd_command_buffer_release(cb);
   target_free(&t);
   return faults || (!fake && good != w * h);
}

static int
cmd_triangle(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, const char *out, bool fake)
{
   static const double clear[4] = {0.25, 0.5, 0.75, 1};
   int rc = 1;
   struct target t;
   uint32_t *tex_px = malloc(64 * 64 * 4), *want = NULL;
   NmbBuffer *vbo = NULL;
   NmbTexture *tex = NULL;
   NmbSampler *smp = NULL;
   NmbLibrary *lib = NULL, *lib2 = NULL;
   NmbFunction *vs = NULL, *fs = NULL;
   NmbRenderPipeline *rp = NULL;
   NmbCommandBuffer *cb = NULL;

   if (!tex_px || !target_new(dev, w, h, &t)) {
      fprintf(stderr, "mali-metal: target: %s\n", mmd_last_error());
      free(tex_px);
      return 1;
   }
   /* Metal's clip space: y up; the target's pixels: y down. --m2: behind a junk vertex its draw skips by base vertex 1,
    * then the indices 0 1 2, then the tint (1,1,1,1) at offset 16. */
   const float v[] = {-1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1};
   float v2[4 + 12 + 4 + 4];
   const float junk[4] = {9, 9, 9, 9}, one[4] = {1, 1, 1, 1};
   memcpy(v2, junk, sizeof(junk));
   memcpy(v2 + 4, v, sizeof(v));
   memcpy(v2 + 16, junk, sizeof(junk));
   memcpy(v2 + 20, one, sizeof(one));
   const uint16_t indices[4] = {0, 1, 2, 0};
   NmbBuffer *ibo = use_m2 ? mmd_buffer_new(dev, sizeof(indices), 0, indices) : NULL;
   vbo = use_m2 ? mmd_buffer_new(dev, sizeof(v2), 0, v2) : mmd_buffer_new(dev, sizeof(v), 0, v);
   for (unsigned i = 0; i < 64 * 64; i++)
      tex_px[i] = pattern(i);
   struct NmbTextureDescriptor tt = {.type = 2, .format = FMT_RGBA8, .width = 64, .height = 64, .levels = 1, .samples = 1};
   tex = mmd_texture_new(dev, &tt);
   const uint64_t region[6] = {0, 0, 0, 64, 64, 1};
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
   smp = mmd_sampler_new(dev, &sd);
   if (use_builtin) {
      lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
      vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL;
      fs = lib ? mmd_function_new(lib, "mm_fs_textured") : NULL;
   } else if (use_m2) {
      lib = use_hole ? mmd_library_new(dev, mm_ahole_vs_bc, mm_ahole_vs_bc_size, true)
                     : mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
      lib2 = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
      vs = lib ? mmd_function_new(lib, use_hole ? "mm_ahole_vs" : "mm_tint_vs") : NULL;
      fs = lib2 ? mmd_function_new(lib2, "mm_tint_fs") : NULL;
   } else {
      /* two bare AIR modules, one function each */
      lib = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
      lib2 = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
      vs = lib ? mmd_function_new(lib, "mm_tri_vs") : NULL;
      fs = lib2 ? mmd_function_new(lib2, "mm_tri_fs") : NULL;
   }
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   if (rpd && vs && fs) {
      rpd->vertex = vs;
      rpd->fragment = fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = FMT_BGRA8, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){FLOAT2, 0, 0};
      rpd->attributes[1] = (struct NmbVertexAttribute){FLOAT2, 8, 0};
      if (use_hole) /* mm_ahole_vs: uv is attribute 2; attribute 1 is read by nobody */
         rpd->attributes[2] = (struct NmbVertexAttribute){FLOAT2, 8, 0};
      rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
      rp = mmd_render_pipeline_new(dev, rpd);
   }
   if (rp) {
      unsigned compiled, hits, stores;
      mm_objects_shader_stats(dev, &compiled, &hits, &stores);
      printf("mali-metal: shaders %s: %u compiled, %u from the cache, %u stored\n",
             use_builtin ? "built-in (nir_builder)"
             : use_hole  ? "AIR (mm_ahole_vs, mm_tint_fs: attributes 0 and 2)"
             : use_m2    ? "AIR (mm_tint_vs, mm_tint_fs)"
                         : "AIR (mm_tri_vs, mm_tri_fs)",
             compiled, hits, stores);
   }
   free(rpd);
   if (!vbo || (use_m2 && !ibo) || !tex || !mmd_texture_replace(tex, region, 0, 0, tex_px, 256, 0, 64 * 64 * 4) || !smp || !rp) {
      fprintf(stderr, "mali-metal: setup: %s\n", mmd_last_error());
      goto out;
   }

   target_describe(&t);
   cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
   pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
   memcpy(pass.colors[0].clear, clear, sizeof(clear));
   NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
   const double vp[6] = {0, 0, w, h, 0, 1};
   int faults = !enc || !mmd_render_set_pipeline(enc, rp) || !mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) ||
                !mmd_encoder_set_texture(enc, 2, tex, 0) || !mmd_encoder_set_sampler(enc, 2, smp, 0) ||
                !mmd_render_set_viewport(enc, vp);
   if (!faults && use_m2) {
      static const float offset[2] = {0, 0};
      faults = !mmd_encoder_set_bytes(enc, 1, offset, sizeof(offset), 1) ||
               !mmd_encoder_set_buffer(enc, 2, vbo, sizeof(float) * 20, 0) ||
               !mmd_render_set_raster(enc, 2 /* back */, 0 /* clockwise */, 0) ||
               !mmd_render_draw_indexed(enc, PRIM_TRIANGLE, 3, 0, ibo, 0, 1, 1, 0);
   } else if (!faults) {
      faults = !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0);
   }
   faults = faults || !mmd_encoder_end(enc);
   if (faults)
      fprintf(stderr, "mali-metal: encoding: %s\n", mmd_last_error());
   else
      faults = run(cb);

   want = malloc((size_t)t.pitch * h);
   if (!want)
      goto out;
   reference(want, w, h, t.pitch / 4, clear_word(clear));
   if (!target_read(&t))
      fprintf(stderr, "mali-metal: getBytes: %s\n", mmd_last_error());
   const unsigned differ = count_differ(want, t.mem, w, h, t.pitch / 4);
   printf("mali-metal: triangle %ux%u: %u pixels differ from the host reference%s\n", w, h, differ,
          fake ? " (fake GPU: nothing executes)" : "");
   if (!fake)
      target_reread(&t, count_triangle, want, "pixels differ");
   printf("mali-metal: faults %d\n", faults);
   drm_report(dev, fake);
   if (out && !write_file(out, t.mem, w, h, t.pitch / 4))
      fprintf(stderr, "mali-metal: cannot write %s\n", out);
   rc = faults || (!fake && differ != 0);
out:
   mmd_command_buffer_release(cb);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_sampler_release(smp);
   mmd_texture_release(tex);
   mmd_buffer_release(vbo);
   mmd_buffer_release(ibo);
   target_free(&t);
   free(want);
   free(tex_px);
   return rc;
}


/* ---- GPU fault hunt (10 December): many passes whose job chains cross slabs, slabs recycled and given back ------- */

/* A small LCG: the same sequence of draw counts on every run of the same seed. */
static uint32_t
stress_rand(uint32_t *state)
{
   *state = *state * 1664525u + 1013904223u;
   return *state >> 8;
}

/* `mmtest stress W H PASSES [MAXDRAWS [IDLE_US [TRIM_EVERY [SEED]]]]`: PASSES one-pass command buffers, each the same
 * textured triangle drawn 1..MAXDRAWS times (so its vertex/tiler chain ends in a different slab, at a different job, every
 * pass). The main thread encodes and commits; the queue's submit thread submits, as for an app. After each commit the
 * encoding thread sleeps IDLE_US before it waits: a processor that wrote the pass's last jobs (often the first job of a
 * fresh slab) and then goes idle. Every TRIM_EVERY passes the pass cache is given back to the kernel (as the idle trim
 * does after an app closes), so the next passes take fresh buffers, often at GPU addresses just freed. Each pass's
 * picture is checked against the CPU's. MM_NO_PASS_DSB=1 leaves out the encoder's barrier (the fix) for an A/B run.
 * MM_STRESS_SPLIT=1: each command buffer is three render encoders instead of one: the target cleared with the first 1..n
 * draws, then one draw into a second 32x32 target, then the target again (Load) with the rest of the draws (0 or more).
 * With MM_PASS_MERGE=2 the third encoder continues the first pass after the second one (the picture must not change). */
static int
cmd_stress(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, unsigned passes, unsigned max_draws, unsigned idle_us,
           unsigned trim_every, uint32_t seed, bool fake)
{
   static const double clear[4] = {0.25, 0.5, 0.75, 1};
   int rc = 1;
   struct target t, t2 = {0};
   uint32_t *tex_px = malloc(64 * 64 * 4), *want = NULL;
   NmbBuffer *vbo = NULL;
   NmbTexture *tex = NULL;
   NmbSampler *smp = NULL;
   NmbLibrary *lib = NULL, *lib2 = NULL;
   NmbFunction *vs = NULL, *fs = NULL;
   NmbRenderPipeline *rp = NULL;

   if (!tex_px || !target_new(dev, w, h, &t)) {
      fprintf(stderr, "mali-metal: target: %s\n", mmd_last_error());
      free(tex_px);
      return 1;
   }
   const float v[] = {-1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1};
   vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   for (unsigned i = 0; i < 64 * 64; i++)
      tex_px[i] = pattern(i);
   struct NmbTextureDescriptor tt = {.type = 2, .format = FMT_RGBA8, .width = 64, .height = 64, .levels = 1, .samples = 1};
   tex = mmd_texture_new(dev, &tt);
   const uint64_t region[6] = {0, 0, 0, 64, 64, 1};
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
   smp = mmd_sampler_new(dev, &sd);
   lib = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   lib2 = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   vs = lib ? mmd_function_new(lib, "mm_tri_vs") : NULL;
   fs = lib2 ? mmd_function_new(lib2, "mm_tri_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   if (rpd && vs && fs) {
      rpd->vertex = vs;
      rpd->fragment = fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = FMT_BGRA8, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){FLOAT2, 0, 0};
      rpd->attributes[1] = (struct NmbVertexAttribute){FLOAT2, 8, 0};
      rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
      rp = mmd_render_pipeline_new(dev, rpd);
   }
   free(rpd);
   want = malloc((size_t)t.pitch * h);
   if (!vbo || !tex || !mmd_texture_replace(tex, region, 0, 0, tex_px, 256, 0, 64 * 64 * 4) || !smp || !rp || !want) {
      fprintf(stderr, "mali-metal: setup: %s\n", mmd_last_error());
      goto out;
   }
   reference(want, w, h, t.pitch / 4, clear_word(clear));
   target_describe(&t);
   const char *nodsb = getenv("MM_NO_PASS_DSB"), *split_env = getenv("MM_STRESS_SPLIT");
   const bool split = split_env && split_env[0] && split_env[0] != '0';
   if (split && !target_new(dev, 32, 32, &t2)) {
      fprintf(stderr, "mali-metal: second target: %s\n", mmd_last_error());
      goto out;
   }
   printf("mali-metal: stress: %u passes of 1..%u draws at %ux%u, encoder idle %u us after each commit, trim every %u "
          "passes, seed %u, encoder barrier %s%s\n", passes, max_draws, w, h, idle_us, trim_every, seed,
          nodsb && nodsb[0] && nodsb[0] != '0' ? "OFF (MM_NO_PASS_DSB)" : "on",
          split ? ", each split in three encoders (MM_STRESS_SPLIT)" : "");
   fflush(stdout);

   uint32_t rnd = seed ? seed : 1;
   unsigned failed = 0, wrong = 0, trims = 0, said = 0;
   mm_pass_checks = 1;
   uint64_t draws = 0;
   const double vp[6] = {0, 0, w, h, 0, 1};
   struct timespec start, end;
   clock_gettime(CLOCK_MONOTONIC, &start);
   for (unsigned p = 0; p < passes; p++) {
      const unsigned n = 1 + stress_rand(&rnd) % (max_draws ? max_draws : 1);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
      pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
      memcpy(pass.colors[0].clear, clear, sizeof(clear));
      NmbEncoder *enc = cb ? mmd_render_encoder_new(cb, &pass) : NULL;
      bool ok = enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
                mmd_encoder_set_texture(enc, 2, tex, 0) && mmd_encoder_set_sampler(enc, 2, smp, 0) &&
                mmd_render_set_viewport(enc, vp);
      const unsigned first = split ? 1 + stress_rand(&rnd) % n : n;
      for (unsigned d = 0; ok && d < first; d++)
         ok = mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0);
      ok = ok && mmd_encoder_end(enc);
      if (ok && split) {
         static const double clear2[4] = {1, 0, 0, 1};
         const double vp2[6] = {0, 0, 32, 32, 0, 1};
         struct NmbRenderPassDescriptor pass2 = {.width = 32, .height = 32};
         pass2.colors[0] = (struct NmbPassAttachment){.texture = t2.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
         memcpy(pass2.colors[0].clear, clear2, sizeof(clear2));
         NmbEncoder *e2 = mmd_render_encoder_new(cb, &pass2);
         ok = e2 && mmd_render_set_pipeline(e2, rp) && mmd_encoder_set_buffer(e2, 1, vbo, 0, 0) &&
              mmd_encoder_set_texture(e2, 2, tex, 0) && mmd_encoder_set_sampler(e2, 2, smp, 0) &&
              mmd_render_set_viewport(e2, vp2) && mmd_render_draw(e2, PRIM_TRIANGLE, 0, 3, 1, 0) && mmd_encoder_end(e2);
         struct NmbRenderPassDescriptor pass3 = {.width = w, .height = h};
         pass3.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = 1 /* Load */, .store = STORE_STORE};
         NmbEncoder *e3 = ok ? mmd_render_encoder_new(cb, &pass3) : NULL;
         ok = e3 && mmd_render_set_pipeline(e3, rp) && mmd_encoder_set_buffer(e3, 1, vbo, 0, 0) &&
              mmd_encoder_set_texture(e3, 2, tex, 0) && mmd_encoder_set_sampler(e3, 2, smp, 0) &&
              mmd_render_set_viewport(e3, vp);
         for (unsigned d = first; ok && d < n; d++)
            ok = mmd_render_draw(e3, PRIM_TRIANGLE, 0, 3, 1, 0);
         ok = ok && mmd_encoder_end(e3);
      }
      if (!ok) {
         fprintf(stderr, "mali-metal: stress: pass %u: encoding: %s\n", p, mmd_last_error());
         mmd_command_buffer_release(cb);
         goto out;
      }
      draws += n;
      const bool committed = mmd_command_buffer_commit(cb);
      if (idle_us) {
         const struct timespec idle = {.tv_sec = idle_us / 1000000, .tv_nsec = (long)(idle_us % 1000000) * 1000};
         nanosleep(&idle, NULL);
      }
      int st = -1;
      if (!committed || mmd_command_buffer_wait(cb, 5000) != 0 || (st = (int)mmd_command_buffer_status(cb)) != 4) {
         char err[256] = "";
         mmd_command_buffer_error(cb, err, sizeof(err));
         failed++;
         printf("mali-metal: stress: pass %u (%u draws) FAILED (status %d): %s\n", p, n, st, err);
      } else if (!fake) {
         if (!target_read(&t))
            fprintf(stderr, "mali-metal: getBytes: %s\n", mmd_last_error());
         const unsigned differ = count_differ(want, t.mem, w, h, t.pitch / 4);
         if (differ) {
            wrong++;
            if (said++ < 20)
               printf("mali-metal: stress: pass %u (%u draws): %u pixels differ\n", p, n, differ);
         }
      }
      mmd_command_buffer_release(cb);
      if (trim_every && (p + 1) % trim_every == 0) {
         mm_objects_trim(dev, "mmtest stress");
         trims++;
      }
      if ((p + 1) % 500 == 0) {
         printf("mali-metal: stress: %u passes, %u failed, %u wrong\n", p + 1, failed, wrong);
         fflush(stdout);
      }
   }
   clock_gettime(CLOCK_MONOTONIC, &end);
   struct mm_bo_cache_stats pc = {0};
   mm_device_bo_cache_stats(mm_objects_mm_device(dev), &pc);
   uint64_t before = 0, queued = 0;
   mm_objects_pass_changes(&before, &queued);
   printf("mali-metal: stress: %u passes (%llu draws) in %.1f s: %u failed, %u with wrong pixels; %u trims; pass buffers "
          "made %llu, reused %llu; pass memory changed: before the submit %llu, while queued %llu\n", passes,
          (unsigned long long)draws, (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9,
          failed, wrong, trims, (unsigned long long)pc.creates, (unsigned long long)pc.reuses,
          (unsigned long long)before, (unsigned long long)queued);
   drm_report(dev, fake);
   rc = failed != 0 || wrong != 0 || queued != 0 || before != 0;
out:
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_sampler_release(smp);
   mmd_texture_release(tex);
   mmd_buffer_release(vbo);
   target_free(&t);
   target_free(&t2);
   free(want);
   free(tex_px);
   return rc;
}

/* ---- N3: M2's features on the GPU, each against the CPU's answer --------------------------------------------------- */

enum { FMT_RGBA16F = 115, FMT_R32F = 55, LOAD_LOAD = 1, LOAD_DONT_CARE = 0, STORE_DONT_CARE = 0 };

static NmbRenderPipeline *
feature_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, bool three)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   if (!d)
      return NULL;
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = FMT_BGRA8, .write_mask = 0xf};
   if (three) {
      d->colors[1] = (struct NmbColorAttachment){.format = FMT_RGBA16F, .write_mask = 0xf};
      d->colors[2] = (struct NmbColorAttachment){.format = FMT_R32F, .write_mask = 0xf};
   }
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){FLOAT2, 0, 0};
   d->attributes[1] = (struct NmbVertexAttribute){FLOAT2, 8, 0};
   d->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

/* The background a loaded target starts with: not the clear colour, not the pattern, different in every pixel. */
static uint32_t
background(uint32_t x, uint32_t y)
{
   return 0xff000000u | (x * 37u + y * 101u) * 2654435761u >> 8;
}

static unsigned
channel_off(uint32_t a, uint32_t b)
{
   unsigned worst = 0;
   for (unsigned s = 0; s < 32; s += 8) {
      const int d = (int)((a >> s) & 0xff) - (int)((b >> s) & 0xff);
      const unsigned m = (unsigned)(d < 0 ? -d : d);
      worst = m > worst ? m : worst;
   }
   return worst;
}

static int
cmd_features(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, bool fake)
{
   static const double clear[4] = {0.25, 0.5, 0.75, 1};
   const char *nothing = fake ? " (fake GPU: nothing executes)" : "";
   /* the triangle of `triangle` (pos, uv), and one over the whole viewport */
   static const float tri[] = {-1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1};
   static const float full[] = {-1, 1, 0, 0, 3, 1, 2, 0, -1, -3, 0, 2};
   int faults = 0, rc = 1;
   unsigned bad_load = ~0u, bad_vbytes = ~0u, bad_mrt = ~0u, bad_levels = ~0u, level_px = 0;
   struct target t;
   uint32_t *tex_px = malloc(64 * 64 * 4), *want = NULL;
   NmbLibrary *lv = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *lf = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbLibrary *lm = mmd_library_new(dev, mm_mrt_fs_bc, mm_mrt_fs_bc_size, true);
   NmbLibrary *lx = mmd_library_new(dev, mm_fetch_fs_bc, mm_fetch_fs_bc_size, true);
   NmbFunction *vs = lv ? mmd_function_new(lv, "mm_tri_vs") : NULL, *fs = lf ? mmd_function_new(lf, "mm_tri_fs") : NULL;
   NmbFunction *mfs = lm ? mmd_function_new(lm, "mm_mrt_fs") : NULL, *xfs = lx ? mmd_function_new(lx, "mm_fetch_fs") : NULL;
   NmbRenderPipeline *ptex = vs && fs ? feature_pipeline(dev, vs, fs, false) : NULL;
   NmbRenderPipeline *pmrt = vs && mfs ? feature_pipeline(dev, vs, mfs, true) : NULL;
   NmbRenderPipeline *pfetch = vs && xfs ? feature_pipeline(dev, vs, xfs, true) : NULL;
   struct NmbTextureDescriptor tt = {.type = 2, .format = FMT_RGBA8, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *tex = mmd_texture_new(dev, &tt);
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   struct NmbTextureDescriptor md = {.type = 2, .format = FMT_RGBA16F, .width = w, .height = h, .levels = 1,
                                     .samples = 1, .usage = 4, .options = 3 << 4 /* memoryless */};
   NmbTexture *m1 = mmd_texture_new(dev, &md);
   md.format = FMT_R32F;
   NmbTexture *m2 = mmd_texture_new(dev, &md);
   /* the levels: 128x64 BGRA8, 5 levels, in the driver's memory */
   struct NmbTextureDescriptor ld = {.type = 2, .format = FMT_BGRA8, .width = 128, .height = 64, .levels = 5,
                                     .samples = 1, .usage = 5};
   NmbTexture *lt = mmd_texture_new(dev, &ld);
   const uint64_t view_levels[2] = {1, 1}, view_slices[2] = {0, 1};
   NmbTexture *view1 = lt ? mmd_texture_new_view(lt, FMT_BGRA8, 2, view_levels, view_slices, false) : NULL;
   NmbFence *fence = mmd_fence_new(dev);
   const uint64_t region[6] = {0, 0, 0, 64, 64, 1};
   printf("mali-metal: mmtest %s, features %ux%u\n", MMTEST_TAG, w, h);
   if (!tex_px || !ptex || !pmrt || !pfetch || !tex || !smp || !m1 || !m2 || !lt || !view1 || !fence ||
       !target_new(dev, w, h, &t)) {
      fprintf(stderr, "mali-metal: setup: %s\n", mmd_last_error());
      goto out;
   }
   for (unsigned i = 0; i < 64 * 64; i++)
      tex_px[i] = pattern(i);
   const size_t want_size = (size_t)t.pitch * h > 128 * 64 * 4 ? (size_t)t.pitch * h : 128 * 64 * 4;
   if (!(want = malloc(want_size)) || !mmd_texture_replace(tex, region, 0, 0, tex_px, 256, 0, 64 * 64 * 4)) {
      target_free(&t);
      fprintf(stderr, "mali-metal: setup: %s\n", mmd_last_error());
      goto out;
   }
   const double vp[6] = {0, 0, w, h, 0, 1};
   const uint32_t pitch_px = t.pitch / 4;

   /* 1. MTLLoadActionLoad: the target holds a background, a pass loads it and draws the triangle; the tiles the
    * triangle touches are written back whole, so the background must come back where the triangle is not. */
   {
      uint32_t *px = t.mem;
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            px[y * pitch_px + x] = background(x, y);
      const uint64_t all[6] = {0, 0, 0, w, h, 1};
      if (target_texture && !mmd_texture_replace(t.tex, all, 0, 0, t.mem, t.pitch, 0, t.size))
         faults = 1;
      NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(tri), 0, tri);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
      pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_LOAD, .store = STORE_STORE};
      NmbEncoder *enc = vbo ? mmd_render_encoder_new(cb, &pass) : NULL;
      int f = !enc || !mmd_render_set_pipeline(enc, ptex) || !mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) ||
              !mmd_encoder_set_texture(enc, 2, tex, 0) || !mmd_encoder_set_sampler(enc, 2, smp, 0) ||
              !mmd_render_set_viewport(enc, vp) || !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0) ||
              !mmd_encoder_end(enc);
      if (f)
         fprintf(stderr, "mali-metal: load: %s\n", mmd_last_error());
      else
         f = run(cb);
      faults |= f;
      reference(want, w, h, pitch_px, 0);
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            if ((x + 0.5) / w + (y + 0.5) / h >= 1.0)
               want[y * pitch_px + x] = background(x, y);
      target_read(&t);
      bad_load = count_differ(want, t.mem, w, h, pitch_px);
      printf("mali-metal: load (MTLLoadActionLoad, the triangle over a background): %u pixels differ from the host "
             "reference%s\n", bad_load, nothing);
      mmd_command_buffer_release(cb);
      mmd_buffer_release(vbo);
   }

   /* 2. setVertexBytes: the triangle's vertices by value (CoreAnimation's quads), over the clear colour. */
   {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
      pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
      memcpy(pass.colors[0].clear, clear, sizeof(clear));
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      int f = !enc || !mmd_render_set_pipeline(enc, ptex) || !mmd_encoder_set_bytes(enc, 1, tri, sizeof(tri), 0) ||
              !mmd_encoder_set_texture(enc, 2, tex, 0) || !mmd_encoder_set_sampler(enc, 2, smp, 0) ||
              !mmd_render_set_viewport(enc, vp) || !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0) ||
              !mmd_encoder_end(enc);
      if (f)
         fprintf(stderr, "mali-metal: vertex bytes: %s\n", mmd_last_error());
      else
         f = run(cb);
      faults |= f;
      reference(want, w, h, pitch_px, clear_word(clear));
      target_read(&t);
      bad_vbytes = count_differ(want, t.mem, w, h, pitch_px);
      printf("mali-metal: vertex bytes (setVertexBytes: triangle): %u pixels differ from the host reference%s\n",
             bad_vbytes, nothing);
      mmd_command_buffer_release(cb);
   }

   /* 3. backboardd's drawable pass: colour 0 the target, colours 1 (RGBA16Float) and 2 (R32Float) memoryless; a draw
    * writes colours 0 and 1, a second reads [[color(1)]] back and writes colour 0:
    * m = (0.25, v, u, 0.5), colour 0 = (u, v, 0, 1) * 0.5 + m = (0.5u + 0.25, 1.5v, u, 1) inside, clear outside. */
   {
      static const double black[4] = {0, 0, 0, 1};
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
      pass.colors[0] = (struct NmbPassAttachment){.texture = t.tex, .load = LOAD_CLEAR, .store = STORE_STORE};
      memcpy(pass.colors[0].clear, black, sizeof(black));
      pass.colors[1] = (struct NmbPassAttachment){.texture = m1, .load = LOAD_CLEAR, .store = STORE_DONT_CARE};
      pass.colors[2] = (struct NmbPassAttachment){.texture = m2, .load = LOAD_DONT_CARE, .store = STORE_DONT_CARE};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      int f = !enc || !mmd_render_set_viewport(enc, vp) || !mmd_encoder_set_bytes(enc, 1, tri, sizeof(tri), 0) ||
              !mmd_render_set_pipeline(enc, pmrt) || !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0) ||
              !mmd_render_set_pipeline(enc, pfetch) || !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0) ||
              !mmd_encoder_end(enc);
      if (f)
         fprintf(stderr, "mali-metal: colours and fetch: %s\n", mmd_last_error());
      else
         f = run(cb);
      faults |= f;
      target_read(&t);
      const uint32_t *px = t.mem;
      unsigned worst = 0;
      bad_mrt = 0;
      for (uint32_t y = 0; y < h; y++) {
         for (uint32_t x = 0; x < w; x++) {
            const double u = (x + 0.5) / w, v = (y + 0.5) / h;
            const double c[4] = {0.5 * u + 0.25, 1.5 * v, u, 1};
            const uint32_t expect = u + v < 1.0 ? clear_word(c) : clear_word(black);
            const unsigned off = channel_off(expect, px[y * pitch_px + x]);
            bad_mrt += off > 1;
            worst = off > worst ? off : worst;
         }
      }
      printf("mali-metal: colours 0-2 (two memoryless) and a [[color(1)]] fetch: %u pixels off by more than 1 "
             "(worst %u)%s\n", bad_mrt, worst, nothing);
      mmd_command_buffer_release(cb);
   }

   /* 4. Levels and a view: each level of a 5-level texture cleared to its own colour by a pass into it; then a pass
    * into level 3 draws a view of level 1 over the whole level (nearest, one colour); a fence between the two. Read
    * back with getBytes level by level: levels 0, 1, 2, 4 their colours, level 3 level 1's. */
   {
      static const double colour[5][4] = {
         {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 1}, {0, 1, 1, 1},
      };
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      int f = 0;
      for (unsigned l = 0; l < 5 && !f; l++) {
         struct NmbRenderPassDescriptor pass = {.width = 128 >> l, .height = 64 >> l};
         pass.colors[0] = (struct NmbPassAttachment){.texture = lt, .level = l, .load = LOAD_CLEAR,
                                                     .store = STORE_STORE};
         memcpy(pass.colors[0].clear, colour[l], sizeof(colour[l]));
         NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
         f = !enc || (l == 4 && !mmd_encoder_update_fence(enc, fence, 2)) || !mmd_encoder_end(enc);
      }
      if (!f) {
         struct NmbRenderPassDescriptor pass = {.width = 16, .height = 8};
         pass.colors[0] = (struct NmbPassAttachment){.texture = lt, .level = 3, .load = LOAD_DONT_CARE,
                                                     .store = STORE_STORE};
         const double vp3[6] = {0, 0, 16, 8, 0, 1};
         NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
         f = !enc || !mmd_encoder_wait_fence(enc, fence, 2) || !mmd_render_set_pipeline(enc, ptex) ||
             !mmd_encoder_set_bytes(enc, 1, full, sizeof(full), 0) || !mmd_encoder_set_texture(enc, 2, view1, 0) ||
             !mmd_encoder_set_sampler(enc, 2, smp, 0) || !mmd_render_set_viewport(enc, vp3) ||
             !mmd_render_draw(enc, PRIM_TRIANGLE, 0, 3, 1, 0) || !mmd_encoder_end(enc);
      }
      if (f)
         fprintf(stderr, "mali-metal: levels: %s\n", mmd_last_error());
      else
         f = run(cb);
      faults |= f;
      bad_levels = 0;
      for (unsigned l = 0; l < 5; l++) {
         const uint32_t lw = 128 >> l, lh = 64 >> l;
         const uint64_t lr[6] = {0, 0, 0, lw, lh, 1};
         memset(want, 0, (size_t)lw * lh * 4);
         if (!mmd_texture_get_bytes(lt, want, lw * 4, 0, (uint64_t)lw * lh * 4, lr, l, 0)) {
            fprintf(stderr, "mali-metal: levels: getBytes: %s\n", mmd_last_error());
            faults = 1;
         }
         const uint32_t expect = clear_word(colour[l == 3 ? 1 : l]);
         unsigned wrong = 0;
         for (uint32_t i = 0; i < lw * lh; i++)
            wrong += want[i] != expect;
         if (wrong)
            printf("mali-metal: level %u (%ux%u): %u pixels not 0x%08x (first 0x%08x)\n", l, lw, lh, wrong, expect,
                   want[0]);
         bad_levels += wrong;
         level_px += lw * lh;
      }
      printf("mali-metal: levels (5 levels: a pass into each, a view of level 1 drawn into level 3, a fence): %u of %u "
             "pixels wrong%s\n", bad_levels, level_px, nothing);
      mmd_command_buffer_release(cb);
   }
   const uint64_t was = mmd_texture_set_purgeable_state(lt, 3), then = mmd_texture_set_purgeable_state(lt, 2);
   printf("mali-metal: purgeable state: %llu, then %llu\n", (unsigned long long)was, (unsigned long long)then);
   printf("mali-metal: faults %d\n", faults);
   drm_report(dev, fake);
   rc = faults || (!fake && (bad_load || bad_vbytes || bad_mrt || bad_levels));
   target_free(&t);
out:
   mmd_fence_release(fence);
   mmd_texture_release(view1);
   mmd_texture_release(lt);
   mmd_texture_release(m1);
   mmd_texture_release(m2);
   mmd_texture_release(tex);
   mmd_sampler_release(smp);
   mmd_render_pipeline_release(ptex);
   mmd_render_pipeline_release(pmrt);
   mmd_render_pipeline_release(pfetch);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_function_release(mfs);
   mmd_function_release(xfs);
   mmd_library_release(lv);
   mmd_library_release(lf);
   mmd_library_release(lm);
   mmd_library_release(lx);
   free(tex_px);
   free(want);
   return rc;
}

static int
usage(void)
{
   fprintf(stderr, "usage: mmtest [--backend panfrost|fake] [--verbose] device\n"
                   "       mmtest [--verbose] probe\n"
                   "       mmtest [--backend panfrost|fake] [--verbose] [--target buffer|texture] clear W H R G B A [out.bgra]\n"
                   "       mmtest [--backend panfrost|fake] [--verbose] [--target buffer|texture] [--cache DIR] [--builtin|--m2|--hole]\n"
                   "              triangle W H [out.bgra]\n"
                   "       mmtest [--backend panfrost|fake] [--verbose] [--target buffer|texture] features W H\n"
                   "       MM_DEPTH=1 mmtest [--backend panfrost|fake] depth W H   (depth and stencil against the CPU's)\n"
                   "       MM_MSAA=1 mmtest [--backend panfrost|fake|remote] pictures [NAME...]   (each feature against the CPU's)\n"
                   "       mmtest --reference triangle W H out.bgra\n"
                   "       mmtest [--backend panfrost|fake] [--target buffer|texture] stress W H PASSES [MAXDRAWS [IDLE_US\n"
                   "              [TRIM_EVERY [SEED]]]] (defaults 300 2000 8 1)\n"
                   "  --verbose: every submit's and wait's return value, each job's status, the render target's address\n"
                   "  --target texture: draw into the driver's own memory instead of a no-copy buffer\n"
                   "  --hole: --m2's draw with a vertex function that reads attributes 0 and 2 (N10's hung job)\n");
   return 2;
}

static bool
dims(const char *ws, const char *hs, uint32_t *w, uint32_t *h)
{
   *w = (uint32_t)strtoul(ws, NULL, 0);
   *h = (uint32_t)strtoul(hs, NULL, 0);
   return *w >= 1 && *h >= 1 && *w <= 4096 && *h <= 4096;
}

int
main(int argc, char **argv)
{
   const char *backend = "panfrost", *cache = NULL;
   bool ref = false;
   int i = 1;
   for (; i < argc && argv[i][0] == '-'; i++) {
      if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc)
         backend = argv[++i];
      else if (strcmp(argv[i], "--reference") == 0)
         ref = true;
      else if (strcmp(argv[i], "--cache") == 0 && i + 1 < argc)
         cache = argv[++i];
      else if (strcmp(argv[i], "--builtin") == 0)
         use_builtin = true;
      else if (strcmp(argv[i], "--m2") == 0)
         use_m2 = true;
      else if (strcmp(argv[i], "--hole") == 0)
         use_m2 = use_hole = true;
      else if (strcmp(argv[i], "--verbose") == 0)
         mm_verbose = 1;
      else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc && !strcmp(argv[i + 1], "texture"))
         target_texture = true, i++;
      else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc && !strcmp(argv[i + 1], "buffer"))
         target_texture = false, i++;
      else
         return usage();
   }
   if (i >= argc)
      return usage();
   if (use_builtin && use_m2)
      return usage(); /* the built-in shaders read no constant buffers */
   const char *cmd = argv[i++];
   const int left = argc - i;
   uint32_t w = 0, h = 0;

   if (ref) {
      if (strcmp(cmd, "triangle") != 0 || left != 3 || !dims(argv[i], argv[i + 1], &w, &h))
         return usage();
      static const double clear[4] = {0.25, 0.5, 0.75, 1};
      uint32_t *px = malloc((size_t)w * h * 4);
      if (!px)
         return 1;
      reference(px, w, h, w, clear_word(clear));
      const bool ok = write_file(argv[i + 2], px, w, h, w);
      free(px);
      printf("mali-metal: reference triangle %ux%u written to %s\n", w, h, argv[i + 2]);
      return ok ? 0 : 1;
   }

   NmbDevice *dev = mmd_device_open(backend, cache);
   if (!dev) {
      fprintf(stderr, "mali-metal: no device: %s\n", mmd_last_error());
      return 1;
   }
   NmbQueue *q = mmd_queue_new(dev);
   const bool fake = strcmp(backend, "fake") == 0;
   int rc;
   if (strcmp(cmd, "device") == 0 && left == 0) {
      rc = cmd_device(dev);
   } else if (strcmp(cmd, "probe") == 0 && left == 0 && !fake) {
      rc = cmd_probe(dev);
   } else if (strcmp(cmd, "clear") == 0 && (left == 6 || left == 7) && dims(argv[i], argv[i + 1], &w, &h)) {
      const double c[4] = {atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), atof(argv[i + 5])};
      rc = cmd_clear(dev, q, w, h, c, left == 7 ? argv[i + 6] : NULL, fake);
   } else if (strcmp(cmd, "triangle") == 0 && (left == 2 || left == 3) && dims(argv[i], argv[i + 1], &w, &h)) {
      rc = cmd_triangle(dev, q, w, h, left == 3 ? argv[i + 2] : NULL, fake);
   } else if (strcmp(cmd, "stress") == 0 && left >= 3 && left <= 7 && dims(argv[i], argv[i + 1], &w, &h)) {
      rc = cmd_stress(dev, q, w, h, (unsigned)strtoul(argv[i + 2], NULL, 0),
                      left > 3 ? (unsigned)strtoul(argv[i + 3], NULL, 0) : 300,
                      left > 4 ? (unsigned)strtoul(argv[i + 4], NULL, 0) : 2000,
                      left > 5 ? (unsigned)strtoul(argv[i + 5], NULL, 0) : 8,
                      left > 6 ? (uint32_t)strtoul(argv[i + 6], NULL, 0) : 1, fake);
   } else if (strcmp(cmd, "depth") == 0 && left == 2 && dims(argv[i], argv[i + 1], &w, &h)) {
      rc = mmtest_depth(dev, q, w, h, fake); /* mmtest/depth.c: MM_DEPTH=1's phone test */
   } else if (strcmp(cmd, "pictures") == 0) {
      rc = mmtest_pictures(dev, q, argv + i, left, fake);
   } else if (strcmp(cmd, "features") == 0 && left == 2 && dims(argv[i], argv[i + 1], &w, &h)) {
      rc = cmd_features(dev, q, w, h, fake);
   } else {
      rc = usage();
   }
   mmd_queue_release(q);
   mmd_device_release(dev);
   return rc;
}
