/* SPDX-License-Identifier: MIT */
/*
 * What N7.1 (backboardd on mali-metal with the desk's warm cache, phone 1, 9 December) found, each with a twin that
 * tells the fix from its absence:
 *
 *   - texture size queries (QuartzCore's variable_blur_frag_lph asks its texture's width, height and levels): v6 has
 *     no instruction for them, and N7.1 refused the pipeline twice, after which Core Animation aborted ("Metal failed
 *     to build render pipeline"). They are read from the driver's table, as PanVK v6 reads them from its descriptors:
 *     one entry per queried texture, past the device buffers' (MM_KT_TEXTURES), filled at the draw from the bound
 *     texture's view;
 *   - MTLPipelineOptionFailOnBinaryArchiveMiss (0x4): Metal answers it from the archives listed, and ignores it with
 *     none listed (metal2vulkan too). mali-metal's archives keep nothing, its shader cache keeps every binary: with
 *     archives listed the creation is a lookup in the cache (found: built, nothing compiled; not found: a miss, which
 *     is not a refusal, nothing compiled, and the plain creation Core Animation then makes builds); none listed: built;
 *   - (found on the way, before any draw of N7.1 ran) a function's own samplers: QuartzCore's functions declare
 *     `constexpr sampler`s, which the translator puts past the API's indices; mali-metal bound only the encoder's,
 *     so every such draw failed ("fragment sampler N is not bound"). The pipeline makes them from their state words;
 *     and since the compiler counts as many samplers as textures, an index the function never names (a texture
 *     only queried, two textures through one sampler) gets a filler, where a sampler it declares and the draw did
 *     not bind is still named;
 *   - mipmaps of BGR5A1Unorm (format 43; N7.1 refused it by name): every filterable colour format with memory now
 *     generates, on the CPU, through floats (util_format), past the exact 8-bit path; integer formats (Metal cannot
 *     filter them), memoryless textures and arrays, cubes and 3D textures refuse by name.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <math.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#include "util/format/u_format.h"
#include "mmt_tables.h"

static struct {
   unsigned calls;
   char call[64], reason[512];
} n71_refusal;

static void
n71_on_refusal(const char *call, const char *reason)
{
   n71_refusal.calls++;
   snprintf(n71_refusal.call, sizeof(n71_refusal.call), "%s", call ? call : "");
   snprintf(n71_refusal.reason, sizeof(n71_refusal.reason), "%s", reason ? reason : "");
}

static const void *
n71_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

/* the uniform buffer UBO of the first tiler job past submission FROM: its bytes and entries */
static const uint8_t *
tiler_ubo(struct mm_fake_gpu *f, unsigned from, unsigned ubo, uint32_t *entries)
{
   for (unsigned s = from; s < f->nr_submits; s++) {
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n71_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            const void *u = d.uniform_buffers ? n71_cpu(f, d.uniform_buffers + ubo * pan_size(UNIFORM_BUFFER),
                                                        pan_size(UNIFORM_BUFFER))
                                              : NULL;
            if (!u)
               return NULL;
            pan_unpack((const struct mali_uniform_buffer_packed *)u, UNIFORM_BUFFER, ub);
            *entries = ub.entries;
            return n71_cpu(f, ub.pointer, (uint64_t)ub.entries * 16);
         }
         jc = h.next;
      }
   }
   return NULL;
}

static bool
size_entry(const uint8_t *t, unsigned i, uint32_t w, uint32_t h, uint32_t d, uint32_t levels)
{
   uint32_t e[4];
   memcpy(e, t + MM_KT_TEXTURES + 16 * i, sizeof(e));
   return e[0] == w && e[1] == h && e[2] == d && e[3] == levels;
}

static void
cache_rm(const char *dir)
{
   char cmd[128];
   snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
   CHECK(system(cmd) == 0, "the cache directory %s removed", dir);
}

/* ---- texture size queries --------------------------------------------------------------------------------- */

static void
test_texture_sizes(void)
{
   /* the compiler: texture 1 queried, the table uniform buffer 0 (the function has none of its own) */
   char cdir[] = "/tmp/mm-txs-XXXXXX";
   const bool cached = mkdtemp(cdir) != NULL;
   struct mm_fake_gpu *fg = mm_fake_gpu_new();
   struct mm_device *mdev = mm_device_new(&fg->gpu);
   if (cached)
      mm_device_set_cache(mdev, cdir);
   struct mm_air_library *vl0 = mm_air_library_new(mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   struct mm_air_library *fl0 = mm_air_library_new(mm_txs_fs_bc, mm_txs_fs_bc_size, true);
   struct mm_air_function *v0 = vl0 ? mm_air_function_new(vl0, "mm_tint_vs") : NULL;
   struct mm_air_function *f0 = fl0 ? mm_air_function_new(fl0, "mm_txs_fs") : NULL;
   struct pan_varying_layout layout;
   struct mm_shader vsh, fsh, again;
   const enum pipe_format rts[MM_MAX_COLORS] = {PIPE_FORMAT_B8G8R8A8_UNORM};
   const bool vok = v0 && f0 && mm_compile_air(mdev, v0, f0, NULL, &layout, NULL, &vsh);
   const bool fok = vok && mm_compile_air(mdev, f0, v0, &layout, NULL, rts, &fsh);
   CHECK(fok && fsh.texture_sizes == BITFIELD_BIT(1) && fsh.table_ubo == 0 && fsh.device_buffers == 0,
         "mm_txs_fs: texture 1's size read from the driver's table, uniform buffer 0 (N7.1: refused, \"texture size "
         "queries\"; sizes 0x%x, table %d): %s", fok ? fsh.texture_sizes : 0, fok ? fsh.table_ubo : 0,
         mm_last_error());
   CHECK(vok && vsh.texture_sizes == 0, "the vertex function queries nothing");
   const unsigned hits = mdev->cache_hits;
   CHECK(fok && cached && mm_compile_air(mdev, f0, v0, &layout, NULL, rts, &again) && mdev->cache_hits == hits + 1 &&
            again.texture_sizes == fsh.texture_sizes && again.table_ubo == fsh.table_ubo,
         "from the cache, the trailer keeps the queried textures and the table: %s", mm_last_error());
   mm_air_function_destroy(v0);
   mm_air_function_destroy(f0);
   mm_air_library_destroy(vl0);
   mm_air_library_destroy(fl0);
   mm_device_destroy(mdev);
   mm_fake_gpu_destroy(fg);
   if (cached)
      cache_rm(cdir);

   /* through the ABI: a draw, the tiler job's table read back */
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_txs_fs_bc, mm_txs_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_txs_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline whose fragment function queries a texture's size builds (N7.1: refused): %s",
         mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbTexture *t0 = mmd_texture_new(dev, &td);
   struct NmbTextureDescriptor md = {.type = 2, .format = 115, .width = 40, .height = 24, .levels = 4, .samples = 1};
   NmbTexture *m = mmd_texture_new(dev, &md);
   const uint64_t lv[2] = {1, 2}, sl[2] = {0, 1};
   NmbTexture *mview = m ? mmd_texture_new_view(m, 115, 2, lv, sl, false) : NULL;
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   CHECK(target && t0 && m && mview && smp, "textures, a view of levels 1-2, a sampler: %s", mmd_last_error());
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   /* 0: the texture (40x24, 4 levels); 1: its view of levels 1-2 (20x12, 2 levels); 2, the twin: texture 1 unbound,
    * which reads Metal's null texture (mo_null_image): 1x1, one level */
   for (unsigned run = 0; run < 3 && rp; run++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_texture(e, 2, t0, 0) &&
                mmd_encoder_set_sampler(e, 2, smp, 0) && (run == 2 || mmd_encoder_set_texture(e, 2, run ? mview : m, 1));
      CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "a draw that queries texture 1's size: %s", mmd_last_error());
      uint32_t n = 0;
      const uint8_t *t = tiler_ubo(f, subs, 0, &n);
      if (!run)
         CHECK(t && n == MM_KT_BYTES / 16 && size_entry(t, 1, 40, 24, 1, 4),
               "the tiler job's uniform buffer 0 is the table: texture 1's entry is 40x24, 1 layer, 4 levels");
      else if (run == 2)
         CHECK(t && size_entry(t, 1, 1, 1, 1, 1),
               "twin: texture 1 unbound, its size is the null texture's, 1x1 and 1 level (before: the draw failed)");
      else
         CHECK(t && n == MM_KT_BYTES / 16 && size_entry(t, 1, 20, 12, 1, 2) && !size_entry(t, 1, 40, 24, 1, 4),
               "a view of levels 1-2: its own size, 20x12 and 2 levels (the twin: the texture's 40x24, 4)");
      mmd_command_buffer_release(cb);
   }
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_sampler_release(smp);
   mmd_texture_release(mview);
   mmd_texture_release(m);
   mmd_texture_release(t0);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- a function's own samplers --------------------------------------------------------------------------------- */

/* the first tiler job past submission FROM: its sampler table's entry I (8 words) */
static bool
tiler_sampler(struct mm_fake_gpu *f, unsigned from, unsigned i, uint32_t words[8])
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n71_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            const void *w = d.samplers ? n71_cpu(f, d.samplers + i * pan_size(SAMPLER), pan_size(SAMPLER)) : NULL;
            if (w)
               memcpy(words, w, 32);
            return w != NULL;
         }
         jc = h.next;
      }
   return false;
}

static void
test_own_samplers(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_ctex_fs_bc, mm_ctex_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_ctex_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline whose fragment function has a sampler of its own builds: %s", mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td), *t0 = mmd_texture_new(dev, &td), *t1 = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .s_address = 2, .t_address = 2, .normalized = 1,
                                     .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   struct mmt_sampler_desc own, api;
   const bool packed = mmt_sampler_translate(1, 1, 2, 0, 0, 0, 0, 0.0f, 65504.0f, 0.0f, 1, 0, true, &own) &&
                       mmt_sampler_translate(0, 0, 0, 2, 2, 0, 0, 0.0f, 1000.0f, 0.0f, 1, 0, true, &api);
   /* 0: the API's sampler 0 bound; 1, the twin: not bound, which reads with the filler (nearest, clamp; never named) */
   for (unsigned run = 0; run < 2 && rp && packed; run++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      const bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                      mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_texture(e, 2, t0, 0) &&
                      mmd_encoder_set_texture(e, 2, t1, 1) && (run || mmd_encoder_set_sampler(e, 2, smp, 0));
      CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "a draw with the function's own sampler at index 1 (before: \"fragment sampler 1 is not bound\"): %s",
            mmd_last_error());
      uint32_t w0[8] = {0}, w1[8] = {0};
      tiler_sampler(f, subs, 0, w0);
      tiler_sampler(f, subs, 1, w1);
      if (getenv("MM_TEST_VERBOSE"))
         for (unsigned i = 0; i < 8; i++)
            fprintf(stderr, "sampler word %u: %08x %08x / %08x %08x\n", i, w0[i], api.opaque[i], w1[i], own.opaque[i]);
      if (!run)
         CHECK(tiler_sampler(f, subs, 0, w0) && tiler_sampler(f, subs, 1, w1) && !memcmp(w0, api.opaque, 32) &&
                  !memcmp(w1, own.opaque, 32) && memcmp(w0, w1, 32),
               "the draw's samplers: 0 the API's (nearest, repeat), 1 the function's own (linear, linear mips, clamp)");
      else {
         pan_unpack((const struct mali_sampler_packed *)w0, SAMPLER, fl);
         CHECK(tiler_sampler(f, subs, 0, w0) && tiler_sampler(f, subs, 1, w1) && memcmp(w0, api.opaque, 32) &&
                  fl.magnify_nearest && fl.minify_nearest && fl.wrap_mode_s == MALI_WRAP_MODE_CLAMP_TO_EDGE &&
                  fl.wrap_mode_t == MALI_WRAP_MODE_CLAMP_TO_EDGE && !memcmp(w1, own.opaque, 32),
               "twin: sampler 0 unbound reads with the filler (nearest, clamp), not the API's; 1 is still the own");
      }
      mmd_command_buffer_release(cb);
   }
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_sampler_release(smp);
   mmd_texture_release(t0);
   mmd_texture_release(t1);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- Metal's null texture, and texture slots a draw leaves empty --------------------------------------------- */

/* the first tiler job past submission FROM: its texture table's entry I */
static bool
tiler_texture(struct mm_fake_gpu *f, unsigned from, unsigned i, uint8_t out[64])
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n71_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            const void *w = d.textures ? n71_cpu(f, d.textures + i * pan_size(TEXTURE), pan_size(TEXTURE)) : NULL;
            if (w)
               memcpy(out, w, pan_size(TEXTURE));
            return w != NULL;
         }
         jc = h.next;
      }
   return false;
}

/* N8's draw replay (mm-pipelines MM_PIPELINES_DRAW=1, the owner's QuartzCore library): 62 of 74 pipelines could not
 * draw. 21 sample one texture at an index above 0 (image_rect_blit_frag: texture 3 alone), and Bifrost counts textures
 * up to the highest used, so slots 0-2 needed a descriptor nothing bound ("fragment texture 0 is not bound"); 41 read
 * the AIR front end's null texture (air.get_null_texture_*, a slot past their own textures 0..14) that mali-metal never
 * bound ("samples 16 textures ...; the draw binds 15"). Every empty slot now reads mo_null_image. */
static void
test_null_textures(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tex3_fs_bc, mm_tex3_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tex3_fs") : NULL;
   CHECK(vs && fs, "mm_tex3_fs (texture 3 alone and the null texture): %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "the pipeline builds: %s", mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td), *t3 = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   /* 0: texture 3 and sampler 0 bound, as QuartzCore binds them; 1, the twin: texture 3 left unbound as well */
   for (unsigned run = 0; run < 2 && rp; run++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      const bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                      mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_sampler(e, 2, smp, 0) &&
                      (run || mmd_encoder_set_texture(e, 2, t3, 3));
      CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "%s: a draw binding %s (before: \"fragment texture 0 is not bound\"): %s", run ? "twin" : "draw",
            run ? "no texture" : "texture 3 alone", mmd_last_error());
      uint8_t d[5][64];
      bool read = true;
      for (unsigned i = 0; i < 5; i++)
         read = read && tiler_texture(f, subs, i, d[i]);
      const size_t n = pan_size(TEXTURE);
      CHECK(read && !memcmp(d[0], d[1], n) && !memcmp(d[0], d[2], n) && !memcmp(d[0], d[4], n),
            "%s: slots 0-2 and the null texture's slot 4 hold one descriptor, the null texture's", run ? "twin" : "draw");
      if (read) {
         pan_unpack((const struct mali_texture_packed *)d[0], TEXTURE, nt);
         pan_unpack((const struct mali_texture_packed *)d[3], TEXTURE, bt);
         CHECK(nt.width == 1 && nt.height == 1, "the null texture is 1x1 (%ux%u)", nt.width, nt.height);
         if (!run)
            CHECK(bt.width == 64 && bt.height == 64 && memcmp(d[3], d[0], n), "slot 3 is the bound 64x64 texture");
         else
            CHECK(!memcmp(d[3], d[0], n), "twin: slot 3 unbound reads the null texture, never another's memory");
      }
      char *text = NULL;
      CHECK(subs < f->nr_submits && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text),
            "pandecode accepts the draw's chain:\n%s", text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_sampler_release(smp);
   mmd_texture_release(t3);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- varying records for slots the compiler emptied ------------------------------------------------------- */

/* the first vertex and tiler jobs past submission FROM: their varying records' addresses */
static bool
job_varyings(struct mm_fake_gpu *f, unsigned from, uint64_t *vertex, uint64_t *tiler)
{
   *vertex = *tiler = 0;
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n71_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_VERTEX) {
            pan_section_unpack(job, COMPUTE_JOB, DRAW, d);
            *vertex = d.varyings;
         } else if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            *tiler = d.varyings;
            return *vertex != 0;
         }
         jc = h.next;
      }
   return false;
}

/* N8's draw replay, past the null texture: pandecode refused 28 of 148 job chains, 181 varying records of format 0
 * ("XXX: INVALID") -- the slots QuartzCore's Vfx vertex functions number and the compiler then empties (an output
 * left undefined). No instruction reads such a record; it now holds the record of a varying nobody reads. */
static void
test_varying_holes(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_hole_vs_bc, mm_hole_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_hole_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(vs && fs, "mm_hole_vs (an output it never writes) and mm_tint_fs: %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "the pipeline builds: %s", mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0}, tint[4] = {1, 1, 1, 1};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbCommandBuffer *cb = rp ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const unsigned subs = f->nr_submits;
   const bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                   mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) &&
                   mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0);
   CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
            mmd_command_buffer_wait(cb, 1000) == 0,
         "the draw: %s", mmd_last_error());
   uint64_t vr = 0, tr = 0;
   const bool found = ok && job_varyings(f, subs, &vr, &tr);
   const unsigned n = found && tr > vr ? (unsigned)((tr - vr) / pan_size(ATTRIBUTE)) : 0;
   /* the vertex function's records come first, the fragment function's after them: their gap counts the former */
   CHECK(n == 3, "the vertex function has 3 varying slots (position, the empty one, uv), %u", n);
   unsigned constant = 0, invalid = 0;
   for (unsigned i = 0; i < n; i++) {
      const void *w = n71_cpu(f, vr + i * pan_size(ATTRIBUTE), pan_size(ATTRIBUTE));
      if (!w) {
         invalid++;
         continue;
      }
      pan_unpack((const struct mali_attribute_packed *)w, ATTRIBUTE, a);
      invalid += (a.format >> 12) == 0;
      constant += (a.format >> 12) == MALI_CONSTANT;
   }
   CHECK(n && !invalid && constant == 1,
         "every vertex record has a format; the empty slot's is CONSTANT (%u invalid, %u CONSTANT; before: 1 of "
         "format 0)", invalid, constant);
   char *text = NULL;
   CHECK(subs < f->nr_submits && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text),
         "pandecode accepts the chain (before: \"Format (v6): XXX: INVALID\"):\n%s", text ? text : "");
   free(text);
   if (cb)
      mmd_command_buffer_release(cb);
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- FailOnBinaryArchiveMiss ------------------------------------------------------------------------------- */

static NmbRenderPipeline *
txs_pipeline(NmbDevice *dev, NmbLibrary *vl, NmbLibrary *fl, const struct NmbPipelineOptions *options)
{
   NmbFunction *vs = mmd_function_new(vl, "mm_tint_vs");
   NmbFunction *fs = mmd_function_new(fl, "mm_txs_fs");
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new_with_options(dev, rpd, options) : NULL;
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   return rp;
}

static void
test_archive_miss(void)
{
   char dir[] = "/tmp/mm-n71-XXXXXX";
   if (!mkdtemp(dir)) {
      CHECK(false, "a cache directory");
      return;
   }
   NmbDevice *dev = mmd_device_open("fake", dir);
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_txs_fs_bc, mm_txs_fs_bc_size, true);
   NmbBinaryArchive *a = mmd_binary_archive_new(dev, NULL);
   NmbBinaryArchive *const archives[1] = {a};
   const struct NmbPipelineOptions lookup = {.flags = 4, .archives = archives, .archive_count = 1};
   const struct NmbPipelineOptions none = {.flags = 4};
   mm_set_refusal_hook(n71_on_refusal);
   n71_refusal.calls = 0;
   struct NmbShaderCacheStats s0 = {0}, s1 = {0}, s2 = {0}, s3 = {0};
   CHECK(vl && fl && a && mmd_device_shader_cache_stats(dev, &s0), "libraries and an archive: %s", mmd_last_error());

   /* a cold cache: a miss, honest and cheap -- nothing compiled, no refusal mark */
   NmbRenderPipeline *rp = txs_pipeline(dev, vl, fl, &lookup);
   mmd_device_shader_cache_stats(dev, &s1);
   CHECK(!rp && strstr(mmd_last_error(), "binary archive miss") && !strstr(mmd_last_error(), "not supported") &&
            n71_refusal.calls == 0 && s1.misses == s0.misses && s1.writes == s0.writes,
         "0x4 with an archive, not in the cache: a miss, nothing compiled, not a refusal (%s; %u refusals, %llu "
         "compiled)", mmd_last_error(), n71_refusal.calls, (unsigned long long)(s1.misses - s0.misses));
   /* what Core Animation does next: the plain creation, which builds and fills the cache */
   rp = txs_pipeline(dev, vl, fl, NULL);
   mmd_device_shader_cache_stats(dev, &s2);
   CHECK(rp && s2.misses == s1.misses + 2 && s2.writes == s1.writes + 2,
         "then the plain creation builds, compiling both functions: %s", mmd_last_error());
   mmd_render_pipeline_release(rp);
   /* in the cache: built from it, nothing compiled */
   rp = txs_pipeline(dev, vl, fl, &lookup);
   mmd_device_shader_cache_stats(dev, &s3);
   CHECK(rp && s3.misses == s2.misses && s3.hits >= s2.hits + 2,
         "0x4 with an archive, in the cache: built from it, nothing compiled (%llu found): %s",
         (unsigned long long)(s3.hits - s2.hits), mmd_last_error());
   mmd_render_pipeline_release(rp);
   /* the lookup mode ends with the call: the next plain creation of something new compiles */
   CHECK(!mm_cache_only_missed(), "the lookup mode does not outlive its call");
   /* no archive listed: the option is ignored, as Metal's */
   rp = txs_pipeline(dev, vl, fl, &none);
   CHECK(rp, "0x4 with no archive listed: built: %s", mmd_last_error());
   mmd_render_pipeline_release(rp);
   CHECK(n71_refusal.calls == 0, "no refusal mark at all (%u: %s)", n71_refusal.calls, n71_refusal.reason);

   /* a kernel: the same, by the compute call's name */
   NmbLibrary *cl = mmd_library_new(dev, mm_tg_cs_bc, mm_tg_cs_bc_size, true);
   NmbFunction *k = cl ? mmd_function_new(cl, "mm_tg_cs") : NULL;
   NmbComputePipeline *cp = k ? mmd_compute_pipeline_new_with_options(dev, k, &lookup) : NULL;
   CHECK(k && !cp && strstr(mmd_last_error(), "binary archive miss") && n71_refusal.calls == 0,
         "a kernel not in the cache, 0x4 with an archive: a miss (%s)", mmd_last_error());
   cp = k ? mmd_compute_pipeline_new(dev, k) : NULL;
   mmd_compute_pipeline_release(cp);
   cp = k ? mmd_compute_pipeline_new_with_options(dev, k, &lookup) : NULL;
   CHECK(cp, "then found: %s", mmd_last_error());
   mmd_compute_pipeline_release(cp);
   mmd_function_release(k);
   mmd_library_release(cl);

   mm_set_refusal_hook(NULL);
   mmd_binary_archive_release(a);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
   cache_rm(dir);
}

/* ---- mipmaps ----------------------------------------------------------------------------------------------- */

static bool
run_cb(NmbCommandBuffer *cb)
{
   return mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4;
}

/* An 8x4 texture of FORMAT whose 2x2 blocks hold two texels of A and two of B (by rows), 3 levels: levels 1 and 2
 * must be (A + B) / 2 within the format's precision. */
static void
mipmap_format(NmbDevice *dev, NmbQueue *q, uint64_t format, const char *name, const float a[4], const float b[4],
              float tolerance)
{
   const enum pipe_format pf = mm_pipe_format(format);
   const unsigned bpp = util_format_get_blocksize(pf);
   /* the reference: A and B as the format holds them (a single-channel format reads back 0, 0, 1 past red) */
   uint8_t ab[2][16];
   float a_[4], b_[4];
   util_format_pack_rgba(pf, ab[0], a, 1);
   util_format_pack_rgba(pf, ab[1], b, 1);
   util_format_unpack_rgba(pf, a_, ab[0], 1);
   util_format_unpack_rgba(pf, b_, ab[1], 1);
   struct NmbTextureDescriptor td = {.type = 2, .format = format, .width = 8, .height = 4, .levels = 3, .samples = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   uint8_t up[8 * 4 * 16];
   float row[8 * 4];
   for (unsigned y = 0; y < 4; y++) {
      for (unsigned x = 0; x < 8; x++)
         memcpy(row + 4 * x, (y & 1) ? b : a, 16);
      util_format_pack_rgba(pf, up + y * 8 * bpp, row, 8);
   }
   const uint64_t reg[6] = {0, 0, 0, 8, 4, 1};
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = t ? mmd_blit_encoder_new(cb) : NULL;
   const bool ok = t && mmd_texture_replace(t, reg, 0, 0, up, 8 * bpp, 0, 4 * 8 * bpp) && e &&
                   mmd_blit_generate_mipmaps(e, t) && mmd_encoder_end(e) && run_cb(cb);
   CHECK(ok, "%s (%llu): mipmaps generate (N7.1 refused format 43): %s", name, (unsigned long long)format,
         mmd_last_error());
   float worst = ok ? 0 : 1;
   for (unsigned level = 1; ok && level < 3; level++) {
      const unsigned w = 8 >> level, h = 4 >> level;
      uint8_t out[4 * 2 * 16];
      float got[4 * 2 * 4];
      const uint64_t lr[6] = {0, 0, 0, w, h, 1};
      if (!mmd_texture_get_bytes(t, out, w * bpp, 0, w * h * bpp, lr, level, 0)) {
         worst = 1;
         break;
      }
      for (unsigned y = 0; y < h; y++)
         util_format_unpack_rgba(pf, got + 4 * w * y, out + y * w * bpp, w);
      for (unsigned i = 0; i < w * h; i++)
         for (unsigned c = 0; c < 4; c++) {
            const float want = (a_[c] + b_[c]) * 0.5f, d = fabsf(got[4 * i + c] - want);
            worst = d > worst ? d : worst;
         }
   }
   CHECK(ok && worst <= tolerance, "%s: levels 1 and 2 are the mean of level 0 (worst %g, tolerance %g)", name, worst,
         tolerance);
   mmd_command_buffer_release(cb);
   mmd_texture_release(t);
}

static void
test_mipmaps(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   const float a[4] = {0, 1, 0.25f, 1}, b[4] = {1, 0, 0.75f, 1};
   const float ah[4] = {0, 1, 0.25f, 0}, bh[4] = {1, 0, 0.75f, 1}; /* alpha too, where it has more than one bit */
   mipmap_format(dev, q, 43, "BGR5A1Unorm", a, b, 1.0f / 31);
   mipmap_format(dev, q, 40, "B5G6R5Unorm", a, b, 1.0f / 31);
   mipmap_format(dev, q, 115, "RGBA16Float", ah, bh, 0.001f);
   mipmap_format(dev, q, 90, "RGB10A2Unorm", a, b, 1.0f / 1023);
   mipmap_format(dev, q, 92, "RG11B10Float", a, b, 0.01f);
   mipmap_format(dev, q, 55, "R32Float", ah, bh, 0);
   mipmap_format(dev, q, 125, "RGBA32Float", ah, bh, 0);
   mipmap_format(dev, q, 25, "R16Float", ah, bh, 0.001f);
   /* the 8-bit formats N7.1 also made (the exact path; the mean of 0 and 255 rounds to 128) */
   mipmap_format(dev, q, 30, "RG8Unorm", ah, bh, 1.0f / 255);
   mipmap_format(dev, q, 10, "R8Unorm", ah, bh, 1.0f / 255);
   mipmap_format(dev, q, 80, "BGRA8Unorm", ah, bh, 1.0f / 255);

   /* the twins: what still refuses, by name */
   mm_set_refusal_hook(n71_on_refusal);
   static const struct {
      struct NmbTextureDescriptor d;
      const char *what, *why;
   } refused[] = {
      {{.type = 2, .format = 73, .width = 8, .height = 8, .levels = 2, .samples = 1}, "RGBA8Uint", "format 73"},
      {{.type = 2, .format = 115, .width = 8, .height = 8, .levels = 2, .samples = 1, .options = 3 << 4},
       "a memoryless RGBA16Float", "memoryless"},
   };
   for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      NmbTexture *t = mmd_texture_new(dev, &refused[i].d);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_blit_encoder_new(cb);
      n71_refusal.calls = 0;
      CHECK(t && e && !mmd_blit_generate_mipmaps(e, t) && n71_refusal.calls == 1 &&
               !strcmp(n71_refusal.call, "blit_generate_mipmaps") && strstr(n71_refusal.reason, "not supported") &&
               strstr(n71_refusal.reason, refused[i].why),
            "twin: mipmaps of %s refuse by name (%s: %s; texture: %s)", refused[i].what, n71_refusal.call,
            n71_refusal.reason, t ? "made" : mmd_last_error());
      mmd_encoder_end(e);
      run_cb(cb);
      mmd_command_buffer_release(cb);
      mmd_texture_release(t);
   }
   /* the CPU path's own checks: what it cannot do it says, it writes nothing */
   uint8_t s[16] = {0}, d[4] = {0x5a, 0x5a, 0x5a, 0x5a};
   CHECK(!mm_mipmap_level_cpu(73, s, 2, 2, 8, d, 1, 1, 4) && d[0] == 0x5a && !mm_mipmap_format_ok(73) &&
            !mm_mipmap_format_ok(252 /* Depth32Float */) && mm_mipmap_format_ok(43) && mm_mipmap_format_ok(115),
         "mm_mipmap_format_ok: filterable colour formats only");
   mm_set_refusal_hook(NULL);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

void
mm_test_n71(void)
{
   test_texture_sizes();
   test_own_samplers();
   test_archive_miss();
   test_mipmaps();
   test_null_textures();
   test_varying_holes();
}
