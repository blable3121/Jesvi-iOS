/* SPDX-License-Identifier: MIT */
/*
 * What N5 (backboardd on mali-metal, phone 1, 9 December) and the replay of its pipeline journal through mm-pipelines
 * with QuartzCore's own library found, each with the shader shape that reaches it and a twin that tells the fix from
 * its absence:
 *
 *   - a vertex function whose position.w is computed: Bifrost's noperspective sysval, which the pipeline answers from
 *     its fragment function (as PanVK inlines it); without, "Unhandled intrinsic load_noperspective_varyings_pan";
 *   - [[vertex_id]] and [[instance_id]] on v6: the raw vertex offset and the base instance, FAU words 3 and 7;
 *   - vertex formats past Float1..4 (QuartzCore's colours are Half4);
 *   - a specialized function whose constant data the front end's folding rebuilds (a use-after-free under ASan);
 *   - `device` buffers in render functions (23 of the replay's 35 pipelines, QuartzCore's fixed_vert_lph_spc): the
 *     driver's table, one more uniform buffer, as a kernel's;
 *   - blending into an RGBA16Float attachment (the replay's other 6 pipelines), MIN and a blend colour: blend shaders,
 *     as PanVK's (GENX(pan_blend_create_shader), FAU words 0-3 the blend colour);
 *   - a function constant branched on through a stack struct (QuartzCore's fixed_frag, 29 of the replay's pipelines and
 *     about 1.9 s each on this host): the front end's folding sees through the scratch (fold_through_scratch);
 *   - a shader cache made away from the phone (mm-pipelines over its journal, MM_PIPELINES_CACHE) and installed on it: an
 *     entry is named and checked by content alone, so one made in one directory, process and build loads in another.
 *
 * The GLSL type cache (the crash N5 died of) is test_compute.c's mm_test_scratch, run first.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

/* test_cache_portable's content keys (below); MM_TEST_PRINT_CACHE_KEYS=1 prints them */
#define MM_TEST_CACHE_KEY_0 "97887b70224138fd4865c2da8560fae54bc9d17ae1fdddba64658548f07d09ea.bin"
#define MM_TEST_CACHE_KEY_1 "acef3512cab93b3fff9bef7bc0d5becf1af2c8169f815b508ad3a00671179cee.bin"
#include "cache_golden.h"

#include "nir_air.h"
#include "compiler/nir/nir.h"
#include "compiler/glsl_types.h"
#include "lib/pan_blend.h"
#include "lib/pan_format.h"
#include "util/format/u_format.h"

static const void *
n5_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

/* the vertex function compiled against a fragment function: its code */
static bool
vs_code(struct mm_device *dev, struct mm_fake_gpu *f, const struct mm_air_function *vs, const struct mm_air_function *fs,
        void **code, uint32_t *size)
{
   struct pan_varying_layout layout;
   struct mm_shader sh;
   if (!mm_compile_air(dev, vs, fs, NULL, &layout, NULL, &sh))
      return false;
   const void *c = n5_cpu(f, sh.code, sh.code_size);
   *code = c ? malloc(sh.code_size) : NULL;
   if (*code)
      memcpy(*code, c, sh.code_size);
   *size = sh.code_size;
   return *code != NULL;
}

static void
test_noperspective(void)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = mm_device_new(&f->gpu);
   struct mm_air_library *vl = mm_air_library_new(mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   struct mm_air_library *fl = mm_air_library_new(mm_np_fs_bc, mm_np_fs_bc_size, true);
   struct mm_air_function *vs = vl ? mm_air_function_new(vl, "mm_vid_vs") : NULL;
   struct mm_air_function *np = fl ? mm_air_function_new(fl, "mm_np_fs") : NULL;
   struct mm_air_library *sl = mm_air_library_new(mm_sm_fs_bc, mm_sm_fs_bc_size, true);
   struct mm_air_function *sm = sl ? mm_air_function_new(sl, "mm_sm_fs") : NULL;
   CHECK(vs && np && sm, "mm_vid_vs, mm_np_fs, mm_sm_fs: %s", mm_last_error());
   void *a = NULL, *b = NULL, *c = NULL;
   uint32_t na = 0, nb = 0, nc = 0;
   CHECK(vs && np && vs_code(dev, f, vs, np, &a, &na), "a vertex function with a computed w against a no_perspective "
         "fragment input compiles: %s", mm_last_error());
   CHECK(vs && sm && vs_code(dev, f, vs, sm, &b, &nb), "and against a perspective one: %s", mm_last_error());
   CHECK(vs && vs_code(dev, f, vs, NULL, &c, &nc), "and with no fragment function: %s", mm_last_error());
   CHECK(a && b && (na != nb || memcmp(a, b, na)), "twin: the no_perspective output is multiplied by w only against "
         "mm_np_fs (%u and %u bytes of code)", na, nb);
   CHECK(b && c && nb == nc && !memcmp(b, c, nb), "a perspective input asks the vertex function for what no fragment "
         "function does");
   free(a);
   free(b);
   free(c);
   /* the fragment side: a no_perspective input divided by w (pan_nir_lower_noperspective_fs), compiled against it */
   struct pan_varying_layout layout;
   struct mm_shader vsh, fsh;
   const enum pipe_format rts[MM_MAX_COLORS] = {PIPE_FORMAT_B8G8R8A8_UNORM};
   CHECK(vs && np && mm_compile_air(dev, vs, np, NULL, &layout, NULL, &vsh) &&
            mm_compile_air(dev, np, vs, &layout, NULL, rts, &fsh) && fsh.info.varyings.noperspective != 0,
         "mm_np_fs reads its input without perspective (mask 0x%x): %s", np ? fsh.info.varyings.noperspective : 0,
         mm_last_error());
   mm_air_function_destroy(vs);
   mm_air_function_destroy(np);
   mm_air_function_destroy(sm);
   mm_air_library_destroy(vl);
   mm_air_library_destroy(fl);
   mm_air_library_destroy(sl);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

/* the vertex job's push uniforms in the first submission past `from` */
static const uint32_t *
vertex_push(struct mm_fake_gpu *f, unsigned from, unsigned *nwords)
{
   for (unsigned s = from; s < f->nr_submits; s++) {
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n5_cpu(f, jc, pan_size(COMPUTE_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_VERTEX) {
            pan_section_unpack(job, COMPUTE_JOB, DRAW, d);
            *nwords = 8;
            return d.push_uniforms ? n5_cpu(f, d.push_uniforms, 32) : NULL;
         }
         jc = h.next;
      }
   }
   return NULL;
}

static void
test_vertex_id(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline of [[vertex_id]], [[instance_id]], a computed w and a no_perspective input: %s",
         mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const uint16_t idx[3] = {7, 9, 8};
   NmbBuffer *ib = mmd_buffer_new(dev, sizeof(idx), 0, idx);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   for (unsigned indexed = 0; indexed < 2 && rp; indexed++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      CHECK(e && mmd_render_set_pipeline(e, rp) &&
               (indexed ? mmd_render_draw_indexed(e, 3, 3, 0 /* UInt16 */, ib, 0, 1, 2, 0)
                        : mmd_render_draw(e, 3, 5, 3, 1, 0)) &&
               mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "%s draw: %s", indexed ? "an indexed" : "a", mmd_last_error());
      unsigned n = 0;
      const uint32_t *w = vertex_push(f, subs, &n);
      const uint32_t want = indexed ? 7 + 2 : 5;
      CHECK(w && w[3] == want && w[7] == 0, "%s: FAU word 3, the raw vertex offset, is %u (vertexStart, or the lowest "
            "index plus baseVertex, as PanVK's raw_offset); word 7, the base instance, 0 (%u, %u)",
            indexed ? "indexed" : "plain", want, w ? w[3] : 0, w ? w[7] : 0);
      mmd_command_buffer_release(cb);
   }
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(ib);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);

   /* a specialized function whose constant data folds away: the front end's info must not point at freed memory */
   NmbLibrary *cl = mmd_library_new(dev, mm_fcfold_fs_bc, mm_fcfold_fs_bc_size, true);
   const int32_t two = 2;
   const struct NmbConstant k = {.type = 29 /* MTLDataTypeInt */, .name = "pick", .bytes = &two, .length = 4};
   NmbFunction *ff = cl ? mmd_function_new_specialized(cl, "mm_fcfold_fs", &k, 1) : NULL;
   rpd->fragment = ff;
   NmbRenderPipeline *rp2 = ff ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp2, "mm_fcfold_fs specialized (pick 2) builds, its folded constant data kept, not freed: %s",
         mmd_last_error());
   mmd_render_pipeline_release(rp2);
   mmd_function_release(ff);
   mmd_library_release(cl);
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

static void
test_vertex_formats(void)
{
   unsigned taken = 0;
   bool all_fetchable = true;
   for (uint32_t m = 0; m < 64; m++) {
      const enum pipe_format p = mm_vertex_pipe_format(m);
      if (p == PIPE_FORMAT_NONE)
         continue;
      taken++;
      const struct pan_format *pf = GENX(pan_format_from_pipe_format)(p);
      all_fetchable &= pf && (pf->bind & PAN_BIND_VERTEX_BUFFER) && pf->hw;
   }
   CHECK(all_fetchable && taken >= 48, "%u Metal vertex formats taken, each one Bifrost fetches", taken);
   CHECK(mm_vertex_pipe_format(27) == PIPE_FORMAT_R16G16B16A16_FLOAT && mm_vertex_pipe_format(25) == PIPE_FORMAT_R16G16_FLOAT &&
            mm_vertex_pipe_format(9) == PIPE_FORMAT_R8G8B8A8_UNORM && mm_vertex_pipe_format(42) == PIPE_FORMAT_B8G8R8A8_UNORM &&
            mm_vertex_pipe_format(53) == PIPE_FORMAT_R16_FLOAT && mm_vertex_pipe_format(31) == PIPE_FORMAT_R32G32B32A32_FLOAT,
         "Half4 (QuartzCore's colours), Half2, UChar4Normalized, its BGRA twin, Half, Float4");
   CHECK(mm_vertex_pipe_format(0) == PIPE_FORMAT_NONE && mm_vertex_pipe_format(43) == PIPE_FORMAT_NONE &&
            mm_vertex_pipe_format(44) == PIPE_FORMAT_NONE && mm_vertex_pipe_format(56) == PIPE_FORMAT_NONE,
         "Invalid, the values Metal does not define, and past the last: none");

   /* through the ABI: a Half4 colour attribute beside a Float2 position (the built-in pos/uv vertex function) */
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbLibrary *lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL;
   NmbFunction *fs = lib ? mmd_function_new(lib, "mm_fs_solid") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){25 /* Half2 */, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){12, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a Half2 attribute: %s", mmd_last_error());
   mmd_render_pipeline_release(rp);
   rpd->attributes[1].format = 43;
   CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "vertex attribute 1 (format 43"),
         "a vertex format Metal does not define refuses by name: %s", mmd_last_error());
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_device_release(dev);
}

/* a draw's job of `type` in the first submission past `from`: its uniform buffer table's entry `ubo`, as GPU memory */
static const uint8_t *
draw_ubo(struct mm_fake_gpu *f, unsigned from, enum mali_job_type type, unsigned ubo, uint32_t *entries)
{
   for (unsigned s = from; s < f->nr_submits; s++) {
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n5_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == type) {
            uint64_t ubos;
            if (type == MALI_JOB_TYPE_TILER) {
               pan_section_unpack(job, TILER_JOB, DRAW, d);
               ubos = d.uniform_buffers;
            } else {
               pan_section_unpack(job, COMPUTE_JOB, DRAW, d);
               ubos = d.uniform_buffers;
            }
            const void *u = ubos ? n5_cpu(f, ubos + ubo * pan_size(UNIFORM_BUFFER), pan_size(UNIFORM_BUFFER)) : NULL;
            if (!u)
               return NULL;
            pan_unpack((const struct mali_uniform_buffer_packed *)u, UNIFORM_BUFFER, ub);
            *entries = ub.entries;
            return n5_cpu(f, ub.pointer, (uint64_t)ub.entries * 16);
         }
         jc = h.next;
      }
   }
   return NULL;
}

static bool
table_entry(const uint8_t *t, unsigned i, uint64_t addr, uint32_t size)
{
   uint32_t e[4];
   memcpy(e, t + MM_KT_BUFFERS + 16 * i, sizeof(e));
   return e[0] == (uint32_t)addr && e[1] == (uint32_t)(addr >> 32) && e[2] == size && e[3] == 0;
}

static void
test_device_buffers(void)
{
   /* the compiler: the table past the function's own uniform buffers, the device buffers named */
   struct mm_fake_gpu *fg = mm_fake_gpu_new();
   struct mm_device *mdev = mm_device_new(&fg->gpu);
   char cdir[] = "/tmp/mm-devbuf-XXXXXX";
   const bool cached = mkdtemp(cdir) != NULL;
   if (cached)
      mm_device_set_cache(mdev, cdir);
   struct mm_air_library *vl0 = mm_air_library_new(mm_devbuf_vs_bc, mm_devbuf_vs_bc_size, true);
   struct mm_air_library *fl0 = mm_air_library_new(mm_devbuf_fs_bc, mm_devbuf_fs_bc_size, true);
   struct mm_air_function *v0 = vl0 ? mm_air_function_new(vl0, "mm_devbuf_vs") : NULL;
   struct mm_air_function *f0 = fl0 ? mm_air_function_new(fl0, "mm_devbuf_fs") : NULL;
   struct pan_varying_layout layout;
   struct mm_shader vsh, fsh;
   const enum pipe_format rts[MM_MAX_COLORS] = {PIPE_FORMAT_B8G8R8A8_UNORM};
   const bool vok = v0 && f0 && mm_compile_air(mdev, v0, f0, NULL, &layout, NULL, &vsh);
   CHECK(vok && vsh.table_ubo == 2 && vsh.device_buffers == BITFIELD_BIT(2) && (vsh.info.ubo_mask & 0x6) == 0x6 &&
            !vsh.info.writes_global,
         "mm_devbuf_vs: the table is uniform buffer 2 (past constant buffer 1), device buffer 2 read (table %d, "
         "buffers 0x%x, ubo mask 0x%x): %s", vok ? vsh.table_ubo : 0, vok ? vsh.device_buffers : 0,
         vok ? vsh.info.ubo_mask : 0, mm_last_error());
   const bool fok = vok && mm_compile_air(mdev, f0, v0, &layout, NULL, rts, &fsh);
   CHECK(fok && fsh.table_ubo == 0 && fsh.device_buffers == (BITFIELD_BIT(0) | BITFIELD_BIT(3)) &&
            fsh.info.writes_global,
         "mm_devbuf_fs: the table is uniform buffer 0, device buffers 0 and 3, and it writes global memory (table "
         "%d, buffers 0x%x): %s", fok ? fsh.table_ubo : 0, fok ? fsh.device_buffers : 0, mm_last_error());
   /* again from the cache: the trailer gives the same */
   struct mm_shader again;
   const unsigned hits = mdev->cache_hits;
   CHECK(vok && cached && mm_compile_air(mdev, v0, f0, NULL, &layout, NULL, &again) && mdev->cache_hits == hits + 1 &&
            again.table_ubo == vsh.table_ubo && again.device_buffers == vsh.device_buffers,
         "the cached binary's trailer keeps the table and the buffers: %s", mm_last_error());
   /* a device buffer declared and never read: no table (QuartzCore's fixed_frag_lph_cph; a "broken trailer" else) */
   struct mm_air_library *ul = mm_air_library_new(mm_devbuf_unused_fs_bc, mm_devbuf_unused_fs_bc_size, true);
   struct mm_air_function *uf = ul ? mm_air_function_new(ul, "mm_devbuf_unused_fs") : NULL;
   struct mm_shader ush;
   for (unsigned pass = 0; pass < 2; pass++)
      CHECK(vok && uf && mm_compile_air(mdev, uf, v0, &layout, NULL, rts, &ush) && ush.table_ubo == -1 &&
               ush.device_buffers == 0,
            "a device buffer declared and not read: no table, %s: %s", pass ? "from the cache" : "compiled",
            mm_last_error());
   mm_air_function_destroy(uf);
   mm_air_library_destroy(ul);
   if (cached) {
      char cmd[96];
      snprintf(cmd, sizeof(cmd), "rm -rf %s", cdir);
      CHECK(system(cmd) == 0, "the cache directory removed");
   }
   mm_air_function_destroy(v0);
   mm_air_function_destroy(f0);
   mm_air_library_destroy(vl0);
   mm_air_library_destroy(fl0);
   mm_device_destroy(mdev);
   mm_fake_gpu_destroy(fg);

   /* through the ABI: a draw, its tables read back from the jobs, pandecode over the chain */
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_devbuf_vs_bc, mm_devbuf_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_devbuf_fs_bc, mm_devbuf_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_devbuf_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_devbuf_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline whose vertex and fragment functions use device buffers builds (N5's replay: refused): %s",
         mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float pos[12] = {-1, -1, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1};
   const float k[8] = {0, 0, 0, 0, 1, 0.5f, 0.25f, 1};
   const float tint[4] = {1, 0, 0, 1};
   NmbBuffer *pb = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   NmbBuffer *kb = mmd_buffer_new(dev, sizeof(k), 0, k);
   NmbBuffer *nb = mmd_buffer_new(dev, 64, 0, NULL);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   for (unsigned twin = 0; twin < 2 && rp; twin++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, pb, 16, 2) &&
                mmd_encoder_set_bytes(e, 1, tint, sizeof(tint), 1) && mmd_encoder_set_buffer(e, 2, kb, 0, 0) &&
                (twin || mmd_encoder_set_buffer(e, 2, nb, 0, 3));
      if (twin) {
         /* the twin: device buffer 3 not bound, an error naming it, no draw */
         CHECK(ok && !mmd_render_draw(e, 3, 0, 3, 1, 0) &&
                  strstr(mmd_last_error(), "fragment function uses device buffer 3, which the draw does not bind"),
               "twin: a device buffer the function uses and the draw does not bind is named: %s", mmd_last_error());
         mmd_encoder_discard(e);
         mmd_command_buffer_release(cb);
         continue;
      }
      CHECK(ok && mmd_render_draw(e, 3, 0, 3, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "a draw with device buffers: %s", mmd_last_error());
      uint32_t ve = 0, fe = 0;
      const uint8_t *vt = draw_ubo(f, subs, MALI_JOB_TYPE_VERTEX, 2, &ve);
      const uint8_t *ft = draw_ubo(f, subs, MALI_JOB_TYPE_TILER, 0, &fe);
      CHECK(vt && ve == MM_KT_BYTES / 16 && table_entry(vt, 2, mmd_buffer_gpu_address(pb) + 16, sizeof(pos) - 16),
            "the vertex job's uniform buffer 2 is the driver's table, entry 2 the position buffer at its offset (%u "
            "entries)", ve);
      CHECK(ft && fe == MM_KT_BYTES / 16 && table_entry(ft, 0, mmd_buffer_gpu_address(kb), sizeof(k)) &&
               table_entry(ft, 3, mmd_buffer_gpu_address(nb), 64) && table_entry(ft, 1, 0, 0),
            "the tiler job's uniform buffer 0 is the fragment table: entries 0 and 3 the buffers, 1 empty");
      char *text = NULL;
      CHECK(subs < f->nr_submits && mm_test_decode(f, f->submits[subs].vtc_jc, &text),
            "pandecode of the draw with device buffers:\n%s", text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(pb);
   mmd_buffer_release(kb);
   mmd_buffer_release(nb);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* the draw's fragment RSD (the tiler job's state) in the first submission past `from`: its BLEND records */
static const struct mali_blend_packed *
draw_blends(struct mm_fake_gpu *f, unsigned from, unsigned count, uint64_t *fs_push)
{
   for (unsigned s = from; s < f->nr_submits; s++) {
      for (uint64_t jc = f->submits[s].vtc_jc; jc;) {
         const void *job = n5_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            *fs_push = d.push_uniforms;
            return n5_cpu(f, d.state + pan_size(RENDERER_STATE), count * pan_size(BLEND));
         }
         jc = h.next;
      }
   }
   return NULL;
}

/* PanVK's emit_blend_desc (panvk_vX_blend.c), its blend-shader branch, v6: for a word-for-word comparison */
static void
panvk_blend_shader_desc(const struct pan_blend_equation eq, enum pipe_format format, uint64_t fs_code,
                        uint32_t ret_offset, uint64_t blend_shader, struct mali_blend_packed *bd)
{
   pan_pack(bd, BLEND, cfg) {
      cfg.srgb = util_format_is_srgb(format);
      cfg.load_destination = pan_blend_reads_dest(eq);
      cfg.round_to_fb_precision = true;
      cfg.blend_constant = 0;
      cfg.internal.mode = MALI_BLEND_MODE_SHADER;
      cfg.internal.shader.pc = (uint32_t)blend_shader;
      cfg.internal.shader.return_value = ret_offset ? fs_code + ret_offset : 0;
   }
}

static NmbRenderPipeline *
mrt_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, uint64_t rgb_op, uint64_t dst_rgb, uint64_t rgb_op0)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   /* QuartzCore's drawable pipelines (the replay's TcimA3S1Xhfu_Isrc): BGRA8 premultiplied over, an RGBA16Float
    * second attachment blended the same way */
   d->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf, .blending = 1, .rgb_operation = rgb_op0,
                                              .source_rgb = 1, .destination_rgb = 5, .source_alpha = 1,
                                              .destination_alpha = 5};
   d->colors[1] = (struct NmbColorAttachment){.format = 115, .write_mask = 0xf, .blending = 1, .rgb_operation = rgb_op,
                                              .source_rgb = 1, .destination_rgb = dst_rgb, .source_alpha = 1,
                                              .destination_alpha = 5};
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   d->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   d->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

static void
test_blend_shaders(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *ml = mmd_library_new(dev, mm_mrt_fs_bc, mm_mrt_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL;
   NmbFunction *fs = ml ? mmd_function_new(ml, "mm_mrt_fs") : NULL;
   NmbRenderPipeline *rp = vs && fs ? mrt_pipeline(dev, vs, fs, 0, 5, 0) : NULL;
   CHECK(rp, "premultiplied over into an RGBA16Float attachment builds (the replay: \"needs a blend shader\"): %s",
         mmd_last_error());
   NmbRenderPipeline *same = rp ? mrt_pipeline(dev, vs, fs, 0, 5, 0) : NULL;
   NmbRenderPipeline *minp = rp ? mrt_pipeline(dev, vs, fs, 3 /* Min */, 5, 0) : NULL;
   NmbRenderPipeline *konst = rp ? mrt_pipeline(dev, vs, fs, 0, 12 /* OneMinusBlendColor */, 0) : NULL;
   /* a blend shader on attachment 0 too: its BLEND is not the fragment shader's last, so the shader returns */
   NmbRenderPipeline *min0 = rp ? mrt_pipeline(dev, vs, fs, 0, 5, 3) : NULL;
   CHECK(same && minp && konst && min0, "MIN and a blend colour into it build too: %s", mmd_last_error());

   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1,
                                     .usage = 5};
   NmbTexture *t0 = mmd_texture_new(dev, &td);
   td.format = 115;
   NmbTexture *t1 = mmd_texture_new(dev, &td);
   const float quad[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vb = mmd_buffer_new(dev, sizeof(quad), 0, quad);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = t0, .load = 2, .store = 1};
   pass->colors[1] = (struct NmbPassAttachment){.texture = t1, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbRenderPipeline *order[5] = {rp, same, minp, konst, min0};
   uint32_t pcs[5] = {0};
   const float color[4] = {0.25f, 0.5f, 0.75f, 1};
   for (unsigned i = 0; i < 5 && t0 && t1 && order[i]; i++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      CHECK(e && mmd_render_set_pipeline(e, order[i]) && mmd_render_set_blend_color(e, color) &&
               mmd_encoder_set_buffer(e, 1, vb, 0, 30) && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) &&
               mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "draw %u: %s", i, mmd_last_error());
      uint64_t push = 0;
      const struct mali_blend_packed *b = draw_blends(f, subs, 2, &push);
      if (!b) {
         CHECK(false, "draw %u: its BLEND records", i);
         mmd_command_buffer_release(cb);
         continue;
      }
      pan_unpack(&b[0], BLEND, b0);
      pan_unpack(&b[1], BLEND, b1);
      pcs[i] = b1.internal.shader.pc;
      CHECK(b0.internal.mode == (i == 4 ? MALI_BLEND_MODE_SHADER : MALI_BLEND_MODE_FIXED_FUNCTION) &&
               b1.internal.mode == MALI_BLEND_MODE_SHADER,
            "draw %u: attachment 0 blends in %s, attachment 1 in a blend shader (modes %u, %u)", i,
            i == 4 ? "a blend shader (MIN)" : "the fixed-function unit", b0.internal.mode, b1.internal.mode);
      if (i == 4) {
         const struct mm_pipeline *mp0 = mm_objects_pipeline(order[i]);
         const struct pan_blend_equation eq0 = {
            .blend_enable = true, .rgb_func = PIPE_BLEND_MIN, .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
            .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA, .alpha_func = PIPE_BLEND_ADD,
            .alpha_src_factor = PIPE_BLENDFACTOR_ONE, .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
            .color_mask = 0xf};
         const uint32_t ret0 = mp0->fs.info.bifrost.blend[0].return_offset;
         struct mali_blend_packed want0;
         panvk_blend_shader_desc(eq0, PIPE_FORMAT_B8G8R8A8_UNORM, mp0->fs.code, ret0, mp0->blend_shader[0], &want0);
         CHECK(ret0 && b0.internal.shader.return_value == (uint32_t)(mp0->fs.code + ret0) &&
                  !memcmp(&want0, &b[0], sizeof(want0)),
               "attachment 0's blend shader returns into the fragment shader (offset %u), PanVK's record word for "
               "word", ret0);
      }
      /* PanVK's record for the same shader, equation and fragment shader */
      const struct mm_pipeline *mp = mm_objects_pipeline(order[i]);
      struct pan_blend_equation eq = {
         .blend_enable = true, .is_float = true, .rgb_func = i == 2 ? PIPE_BLEND_MIN : PIPE_BLEND_ADD,
         .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
         .rgb_dst_factor = i == 3 ? PIPE_BLENDFACTOR_INV_CONST_COLOR : PIPE_BLENDFACTOR_INV_SRC_ALPHA,
         .alpha_func = PIPE_BLEND_ADD, .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
         .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA, .color_mask = 0xf};
      struct mali_blend_packed want;
      panvk_blend_shader_desc(eq, PIPE_FORMAT_R16G16B16A16_FLOAT, mp->fs.code,
                              mp->fs.info.bifrost.blend[1].return_offset, mp->blend_shader[1], &want);
      CHECK(!memcmp(&want, &b[1], sizeof(want)), "draw %u: attachment 1's record is PanVK's emit_blend_desc's, word "
            "for word (return offset %u)", i, mp->fs.info.bifrost.blend[1].return_offset);
      CHECK((mp->blend_shader[1] >> 32) == (mp->fs.code >> 32) && !(mp->blend_shader[1] & 15),
            "draw %u: the blend shader in the fragment shader's 4 GB, 16-byte aligned", i);
      const float *w = push ? n5_cpu(f, push, 16) : NULL;
      CHECK(w && !memcmp(w, color, 16) && mp->fs.info.fau.count >= MM_FS_FAU_WORDS,
            "draw %u: the fragment function's FAU words 0-3 are the blend colour (%u words)", i,
            mp->fs.info.fau.count);
      char *text = NULL;
      CHECK(subs < f->nr_submits && mm_test_decode(f, f->submits[subs].vtc_jc, &text),
            "draw %u: pandecode clean, the blend shader disassembled:\n%s", i, text ? text : "");
      if (i == 0)
         CHECK(text && strstr(text, "Blend") != NULL, "pandecode saw the blend shader record");
      free(text);
      mmd_command_buffer_release(cb);
   }
   CHECK(pcs[0] && pcs[0] == pcs[1] && pcs[4] == pcs[0] && pcs[2] != pcs[0] && pcs[3] != pcs[0] && pcs[2] != pcs[3],
         "one blend shader per equation and format, kept by the device (0x%x 0x%x 0x%x 0x%x)", pcs[0], pcs[1],
         pcs[2], pcs[3]);
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(vb);
   mmd_texture_release(t0);
   mmd_texture_release(t1);
   mmd_render_pipeline_release(rp);
   mmd_render_pipeline_release(same);
   mmd_render_pipeline_release(minp);
   mmd_render_pipeline_release(konst);
   mmd_render_pipeline_release(min0);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(ml);
   mmd_device_release(dev);
}

/* N5's backboardd, before it died (n5-backboardd-lines-phone1-1209.txt): every call it made that the phone's build
 * refused, in its order -- a depth/stencil state, a blit encoder, seven 1D textures -- each now made, no refusal */
static struct {
   unsigned calls;
   char call[64], reason[256];
} n5_refusal;

static void
n5_on_refusal(const char *call, const char *reason)
{
   n5_refusal.calls++;
   snprintf(n5_refusal.call, sizeof(n5_refusal.call), "%s", call ? call : "(encoder)");
   snprintf(n5_refusal.reason, sizeof(n5_refusal.reason), "%s", reason);
}

static void
test_n5_calls(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   n5_refusal.calls = 0;
   mm_set_refusal_hook(n5_on_refusal);
   /* nmb_depth_stencil_new: the journal has no descriptor; Metal's default (Always, no write, no stencil) and
    * CoreAnimation's likeliest (LessEqual, written) */
   struct NmbDepthStencilDescriptor dflt = {.compare = 7}, lequal = {.compare = 3, .write = 1};
   dflt.front = dflt.back = lequal.front = lequal.back = (struct NmbStencil){7, 0, 0, 0, 0xff, 0xff};
   NmbDepthStencil *ds0 = mmd_depth_stencil_new(dev, &dflt), *ds1 = mmd_depth_stencil_new(dev, &lequal);
   CHECK(ds0 && ds1, "nmb_depth_stencil_new (N5: refused, the first refusal): %s", mmd_last_error());
   /* nmb_blit_encoder_new on a command buffer, ended and committed empty */
   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *b = cb ? mmd_blit_encoder_new(cb) : NULL;
   CHECK(b && mmd_encoder_end(b) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
         "nmb_blit_encoder_new (N5: \"command buffer refused: blitCommandEncoder\"): %s", mmd_last_error());
   /* the seven type-0 textures, in the journal's order */
   static const struct {
      uint64_t format, width;
   } tex[7] = {{23, 3072}, {23, 3072}, {23, 3072}, {25, 4096}, {55, 1024}, {55, 4096}, {105, 1024}};
   NmbTexture *t[7] = {0};
   unsigned made = 0;
   for (unsigned i = 0; i < 7; i++) {
      struct NmbTextureDescriptor td = {.type = 0, .format = tex[i].format, .width = tex[i].width, .height = 1,
                                        .depth = 1, .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
      t[i] = mmd_texture_new(dev, &td);
      made += t[i] != NULL;
      CHECK(t[i], "texture type 0 format %llu %llux1x1 (N5: refused): %s", (unsigned long long)tex[i].format,
            (unsigned long long)tex[i].width, mmd_last_error());
   }
   CHECK(made == 7 && n5_refusal.calls == 0, "N5's refused calls: all made, no refusal (%u made; %u refusals, the "
         "last %s: %s)", made, n5_refusal.calls, n5_refusal.call, n5_refusal.reason);
   mm_set_refusal_hook(NULL);
   for (unsigned i = 0; i < 7; i++)
      mmd_texture_release(t[i]);
   mmd_command_buffer_release(cb);
   mmd_queue_release(q);
   mmd_depth_stencil_release(ds0);
   mmd_depth_stencil_release(ds1);
   mmd_device_release(dev);
}

/* What the folding left: if-nodes, instructions, and whether any is a sine (the tinted branch's). */
struct fcs_census {
   unsigned ifs, instrs, sines;
};

static struct fcs_census
fcs_count(nir_shader *nir)
{
   struct fcs_census c = {0};
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(b, impl) {
         nir_cf_node *parent = b->cf_node.parent;
         if (parent && parent->type == nir_cf_node_if && nir_if_first_then_block(nir_cf_node_as_if(parent)) == b)
            c.ifs++;
         nir_foreach_instr(i, b) {
            c.instrs++;
            if (i->type == nir_instr_type_alu && nir_instr_as_alu(i)->op == nir_op_fsin)
               c.sines++;
         }
      }
   }
   return c;
}

static nir_shader *
fcs_translate(void *ctx, bool tint, bool through_scratch)
{
   struct air_function_constant_value v = {.index = 0, .name = "tint", .type = 53 /* MTLDataTypeBool */};
   v.bytes[0] = tint;
   struct air_to_nir_options opts = {.fold_through_scratch = through_scratch};
   struct air_shader_info info;
   const char *err = NULL;
   nir_shader *nir = air_to_nir_specialized(ctx, mm_fcscratch_fs_bc, mm_fcscratch_fs_bc_size, "mm_fcscratch_fs", &opts,
                                            pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false), &info,
                                            &v, 1, &err);
   CHECK(nir, "mm_fcscratch_fs (tint %d, through scratch %d) translates: %s", tint, through_scratch,
         err ? err : "?");
   return nir;
}

static void
test_fold_through_scratch(void)
{
   glsl_type_singleton_init_or_ref(); /* a device holds this; these translations run without one */
   void *ctx = ralloc_context(NULL);
   /* the twin first: without the option the flag stays behind its scratch round trip, the branch and the sine kept */
   nir_shader *opaque = fcs_translate(ctx, false, false);
   struct fcs_census o = opaque ? fcs_count(opaque) : (struct fcs_census){0};
   CHECK(opaque && opaque->scratch_size && o.ifs == 1 && o.sines == 1,
         "without fold_through_scratch: the scratch kept (%u bytes), one branch (%u), its sine (%u)",
         opaque ? opaque->scratch_size : 0, o.ifs, o.sines);
   /* tint false: no scratch, no branch, no sine, and what is stored is float4(0.25) */
   nir_shader *off = fcs_translate(ctx, false, true);
   struct fcs_census a = off ? fcs_count(off) : (struct fcs_census){0};
   bool quarter = false;
   if (off) {
      nir_foreach_function_impl(impl, off) {
         nir_foreach_block(b, impl) {
            nir_foreach_instr(i, b) {
               if (i->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
               if (in->intrinsic != nir_intrinsic_store_deref && in->intrinsic != nir_intrinsic_store_output)
                  continue;
               nir_src *val = in->intrinsic == nir_intrinsic_store_deref ? &in->src[1] : &in->src[0];
               if (!nir_src_is_const(*val) || nir_src_num_components(*val) != 4)
                  continue;
               quarter = true;
               for (unsigned k = 0; k < 4; k++)
                  quarter &= nir_src_comp_as_float(*val, k) == 0.25;
            }
         }
      }
   }
   CHECK(off && !off->scratch_size && a.ifs == 0 && a.sines == 0 && quarter,
         "tint false through scratch: no scratch (%u), no branch (%u), no sine (%u), float4(0.25) stored (%d)",
         off ? off->scratch_size : 0, a.ifs, a.sines, quarter);
   /* tint true: the branch folds the other way, the sine kept and nothing else to choose */
   nir_shader *on = fcs_translate(ctx, true, true);
   struct fcs_census b = on ? fcs_count(on) : (struct fcs_census){0};
   CHECK(on && !on->scratch_size && b.ifs == 0 && b.sines == 1,
         "tint true through scratch: no scratch (%u), no branch (%u), the sine kept (%u)", on ? on->scratch_size : 0,
         b.ifs, b.sines);
   CHECK(a.instrs < o.instrs, "folding through scratch leaves less (%u instructions, %u without)", a.instrs, o.instrs);
   ralloc_free(ctx);
   glsl_type_singleton_decref();

   /* and through the driver: mali-metal sets the option, both specializations build */
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_fcscratch_fs_bc, mm_fcscratch_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL;
   for (int tint = 0; tint < 2; tint++) {
      const uint8_t t = tint;
      const struct NmbConstant k = {.type = 53 /* MTLDataTypeBool */, .name = "tint", .bytes = &t, .length = 1};
      NmbFunction *fs = fl ? mmd_function_new_specialized(fl, "mm_fcscratch_fs", &k, 1) : NULL;
      struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
      rpd->vertex = vs;
      rpd->fragment = fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
      rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
      rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
      NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
      CHECK(rp, "mm_fcscratch_fs specialized (tint %d) builds through the driver: %s", tint, mmd_last_error());
      mmd_render_pipeline_release(rp);
      free(rpd);
      mmd_function_release(fs);
   }
   mmd_function_release(vs);
   mmd_library_release(fl);
   mmd_library_release(vl);
   mmd_device_release(dev);
}

/* The entries of DIR/mali-metal, sorted by name (at most 8). */
static unsigned
cache_entries(const char *dir, char names[8][80])
{
   char path[512];
   snprintf(path, sizeof(path), "%s/mali-metal", dir);
   DIR *d = opendir(path);
   unsigned n = 0;
   for (struct dirent *e; d && (e = readdir(d));) {
      const size_t len = strlen(e->d_name);
      if (len > 4 && !strcmp(e->d_name + len - 4, ".bin") && len < 80 && n < 8)
         memcpy(names[n++], e->d_name, len + 1);
   }
   if (d)
      closedir(d);
   for (unsigned i = 1; i < n; i++)
      for (unsigned j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
         char t[80];
         memcpy(t, names[j], 80);
         memcpy(names[j], names[j - 1], 80);
         memcpy(names[j - 1], t, 80);
      }
   return n;
}

static void *
cache_read(const char *dir, const char *name, size_t *size)
{
   char path[600];
   snprintf(path, sizeof(path), "%s/mali-metal/%s", dir, name);
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   *size = (size_t)ftell(f);
   fseek(f, 0, SEEK_SET);
   void *b = malloc(*size ? *size : 1);
   if (b && fread(b, 1, *size, f) != *size) {
      free(b);
      b = NULL;
   }
   fclose(f);
   return b;
}

static void
cache_rm(const char *dir)
{
   char names[8][80], path[600];
   const unsigned n = cache_entries(dir, names);
   for (unsigned i = 0; i < n; i++) {
      snprintf(path, sizeof(path), "%s/mali-metal/%s", dir, names[i]);
      unlink(path);
   }
   snprintf(path, sizeof(path), "%s/mali-metal", dir);
   rmdir(path);
   rmdir(dir);
}

/* One specialized pipeline (mm_tri_vs, mm_fcscratch_fs with tint) on a device whose cache is DIR; its cache counts. */
static bool
cache_pipeline(const char *dir, struct NmbShaderCacheStats *c)
{
   NmbDevice *dev = mmd_device_open("fake", dir);
   if (!dev)
      return false;
   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_fcscratch_fs_bc, mm_fcscratch_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL;
   const uint8_t on = 1;
   const struct NmbConstant k = {.type = 53 /* MTLDataTypeBool */, .name = "tint", .bytes = &on, .length = 1};
   NmbFunction *fs = fl ? mmd_function_new_specialized(fl, "mm_fcscratch_fs", &k, 1) : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 115 /* RGBA16Float */, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   const bool ok = rp && mmd_device_shader_cache_stats(dev, c);
   mmd_render_pipeline_release(rp);
   free(rpd);
   mmd_function_release(fs);
   mmd_function_release(vs);
   mmd_library_release(fl);
   mmd_library_release(vl);
   mmd_device_release(dev);
   return ok;
}

static void
test_cache_portable(void)
{
   /* made in one directory (the desk's replay) */
   char a[] = "/tmp/mm-cache-a-XXXXXX", b[] = "/tmp/mm-cache-b-XXXXXX", c[] = "/tmp/mm-cache-c-XXXXXX";
   if (!mkdtemp(a) || !mkdtemp(b) || !mkdtemp(c)) {
      CHECK(false, "three cache directories");
      return;
   }
   struct NmbShaderCacheStats s1 = {0}, s2 = {0}, s3 = {0};
   CHECK(cache_pipeline(a, &s1) && s1.misses == 2 && s1.writes == 2 && s1.hits == 0,
         "a cold cache: both functions compiled and written (%llu compiled, %llu written, %llu found): %s",
         (unsigned long long)s1.misses, (unsigned long long)s1.writes, (unsigned long long)s1.hits, mmd_last_error());
   char names[8][80];
   const unsigned n = cache_entries(a, names);
   /* The names are the keys, and the keys are content: these two are what the G72 (gpu_id 0x62210010), this
    * fixture, MM_CACHE_VERSION 8 and these struct sizes give -- on this host, on the Mac mini and on the phone. A
    * build that puts a path, a pointer, a time or anything of the machine into a key moves them, and the phone's
    * first launch would then find nothing of a cache made at the desk: change them only with MM_CACHE_VERSION. */
   static const char *const golden[2] = {
      MM_TEST_CACHE_KEY_0,
      MM_TEST_CACHE_KEY_1,
   };
   CHECK(n == 2 && !strcmp(names[0], golden[0]) && !strcmp(names[1], golden[1]),
         "the two entries' names are the content keys (%u entries: %s %s)", n, n > 0 ? names[0] : "-",
         n > 1 ? names[1] : "-");
   if (getenv("MM_TEST_PRINT_CACHE_KEYS"))
      fprintf(stderr, "cache keys: %s %s\n", n > 0 ? names[0] : "-", n > 1 ? names[1] : "-");
   /* the same pipeline again, from nothing, in another directory: the same files, byte for byte (no pointer, no
    * padding, no time in an entry) */
   CHECK(cache_pipeline(c, &s3) && s3.writes == 2, "a second cold cache written");
   char names_c[8][80];
   bool same = cache_entries(c, names_c) == n && n == 2;
   for (unsigned i = 0; same && i < n; i++) {
      size_t za = 0, zc = 0;
      void *ba = cache_read(a, names[i], &za), *bc = cache_read(c, names_c[i], &zc);
      same = ba && bc && !strcmp(names[i], names_c[i]) && za == zc && !memcmp(ba, bc, za);
      free(ba);
      free(bc);
   }
   CHECK(same, "two cold caches made apart are the same files, byte for byte");
   /* installed somewhere else (the phone's /var/local/m2v-cache/u501/mali-metal), by copying the files */
   char b_mm[600];
   snprintf(b_mm, sizeof(b_mm), "%s/mali-metal", b);
   mkdir(b_mm, 0755);
   for (unsigned i = 0; i < n; i++) {
      size_t z = 0;
      void *bytes = cache_read(a, names[i], &z);
      char path[700];
      snprintf(path, sizeof(path), "%s/%s", b_mm, names[i]);
      FILE *f = bytes ? fopen(path, "wb") : NULL;
      if (f) {
         fwrite(bytes, 1, z, f);
         fclose(f);
      }
      free(bytes);
   }
   CHECK(cache_pipeline(b, &s2) && s2.hits == 2 && s2.misses == 0 && s2.writes == 0,
         "the copied cache, in another directory and process: both found, nothing compiled (%llu found, %llu "
         "compiled, %llu written)", (unsigned long long)s2.hits, (unsigned long long)s2.misses,
         (unsigned long long)s2.writes);
   /* the twin: a byte of an entry changed is refused and compiled again, never used */
   if (n == 2) {
      char path[700];
      snprintf(path, sizeof(path), "%s/%s", b_mm, names[1]);
      FILE *f = fopen(path, "r+b");
      if (f) {
         fseek(f, -1, SEEK_END);
         const int last = fgetc(f);
         fseek(f, -1, SEEK_END);
         fputc(last ^ 0x40, f);
         fclose(f);
      }
      struct NmbShaderCacheStats s4 = {0};
      CHECK(cache_pipeline(b, &s4) && s4.hits == 1 && s4.misses == 1,
            "an entry with one byte changed: not used, compiled again (%llu found, %llu compiled)",
            (unsigned long long)s4.hits, (unsigned long long)s4.misses);
   }
   /* made on another machine and another compiler: the two entries in cache_golden.h were written by an x86-64
    * gcc build. Every build (the Mac mini's arm64 clang, the phone's) must find them by name and load them; it
    * need not have compiled the same bytes (gcc and clang emit some NIR in another order, so a few of N5's
    * entries differ between the two, equivalently), since an entry carries its own sum and nothing of the
    * machine that made it. */
   char g[] = "/tmp/mm-cache-g-XXXXXX";
   if (mkdtemp(g)) {
      char g_mm[600];
      snprintf(g_mm, sizeof(g_mm), "%s/mali-metal", g);
      mkdir(g_mm, 0755);
      const struct {
         const char *name;
         const unsigned char *bytes;
         unsigned size;
      } made_elsewhere[2] = {
         {MM_TEST_CACHE_KEY_0, mm_cache_golden_0, sizeof(mm_cache_golden_0)},
         {MM_TEST_CACHE_KEY_1, mm_cache_golden_1, sizeof(mm_cache_golden_1)},
      };
      for (unsigned i = 0; i < 2; i++) {
         char path[700];
         snprintf(path, sizeof(path), "%s/%s", g_mm, made_elsewhere[i].name);
         FILE *f = fopen(path, "wb");
         if (f) {
            fwrite(made_elsewhere[i].bytes, 1, made_elsewhere[i].size, f);
            fclose(f);
         }
      }
      struct NmbShaderCacheStats s5 = {0};
      CHECK(cache_pipeline(g, &s5) && s5.hits == 2 && s5.misses == 0 && s5.writes == 0,
            "entries made by another build on another machine (x86-64, gcc): both found, nothing compiled (%llu "
            "found, %llu compiled)", (unsigned long long)s5.hits, (unsigned long long)s5.misses);
      cache_rm(g);
   } else {
      CHECK(false, "a fourth cache directory");
   }
   /* MM_TEST_KEEP_CACHE=1 keeps the first cold cache (to remake cache_golden.h, with MM_CACHE_VERSION) */
   if (getenv("MM_TEST_KEEP_CACHE"))
      fprintf(stderr, "cache kept: %s/mali-metal\n", a);
   else
      cache_rm(a);
   cache_rm(b);
   cache_rm(c);
}

void
mm_test_n5(void)
{
   test_noperspective();
   test_vertex_id();
   test_vertex_formats();
   test_device_buffers();
   test_blend_shaders();
   test_n5_calls();
   test_fold_through_scratch();
   test_cache_portable();
}
