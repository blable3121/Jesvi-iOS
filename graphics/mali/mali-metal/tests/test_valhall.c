/* SPDX-License-Identifier: MIT */
/*
 * What only Valhall's tests have (PAN_ARCH >= 9; main.c leaves the groups that read v6's descriptors out there).
 *
 * A pipeline without a fragment function (RenderBox's path_edges: the lines of a shape drawn into depth and stencil,
 * which icons' glyphs are made with): made, and drawn with no fragment shader at all, where the same draw with one has
 * it. The draw's own words are read from pandecode's text.
 *
 * A kernel whose textures' slots are expressions of function constants (VideoToolbox's, all of them): each is read and
 * written at the slot the constants give, and one that is left out has none.
 *
 * A kernel with three samplers of its own and one texture: its table of samplers has all three.
 */
#include <stdlib.h>
#include <string.h>

#include "mali_metal.h"
#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

/* one draw of `prim` with rp into a 64x32 target and a Depth32Float_Stencil8 texture: its tiler job's text (the caller frees) */
static char *
zs_draw_text(NmbDevice *dev, NmbQueue *q, NmbRenderPipeline *rp, NmbTexture *target, NmbTexture *zs, NmbBuffer *vbo,
             NmbTexture *tex, NmbSampler *smp, NmbDepthStencil *ds, uint64_t prim)
{
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   if (target)
      pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->depth = (struct NmbPassAttachment){.texture = zs, .load = 2, .store = 1, .clear = {1.0}};
   pass->stencil = (struct NmbPassAttachment){.texture = zs, .load = 2, .store = 1};
   pass->width = 64;
   pass->height = 32;
   NmbEncoder *enc = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const double vp[6] = {0, 0, 64, 32, 0, 1};
   bool ok = enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 30) &&
             mmd_encoder_set_texture(enc, 2, tex, 0) && mmd_encoder_set_sampler(enc, 2, smp, 0) &&
             mmd_render_set_depth_stencil(enc, ds) && mmd_render_set_stencil_reference(enc, 1, 1) &&
             mmd_render_set_viewport(enc, vp) && mmd_render_draw(enc, prim, 0, 4, 1, 0);
   ok = enc && mmd_encoder_end(enc) && ok;
   ok = cb && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0 &&
        mmd_command_buffer_status(cb) == 4 && ok;
   CHECK(ok, "a draw into depth and stencil: %s", mmd_last_error());
   free(pass);
   char *text = NULL;
   if (ok)
      CHECK(mm_test_decode(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "pandecode:\n%s",
            text ? text : "(none)");
   mmd_command_buffer_release(cb);
   return text;
}

/* whether a draw has a fragment shader: the address in the first shader environment, after the draw's own words */
static bool
fragment_shader(const char *text)
{
   const char *draw = strstr(text, "Pixel kill operation:"), *env = draw ? strstr(draw, "\n    Shader: 0x") : NULL;
   CHECK(env, "the draw's fragment shader environment");
   return env && strtoull(env + 13, NULL, 16) != 0;
}

static void
test_no_fragment_function(void)
{
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL, *fs = fl ? mmd_function_new(fl, "mm_tri_fs") : NULL;
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td), *tex = mmd_texture_new(dev, &td);
   td.format = 260;
   NmbTexture *zs = mmd_texture_new(dev, &td);
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   struct NmbDepthStencilDescriptor dsd = {
      .compare = 7, .write = 1,
      .front = {.compare = 7, .pass = 2, .read_mask = 0xff, .write_mask = 0xff},
      .back = {.compare = 7, .pass = 2, .read_mask = 0xff, .write_mask = 0xff},
   };
   NmbDepthStencil *ds = mmd_depth_stencil_new(dev, &dsd);
   CHECK(q && vs && fs && target && tex && zs && vbo && smp && ds, "objects: %s", mmd_last_error());

   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   rpd->depth_format = rpd->stencil_format = 260;
   rpd->rasterization = 1;
   NmbRenderPipeline *with = mmd_render_pipeline_new(dev, rpd);
   CHECK(with, "a pipeline with depth, stencil and colour: %s", mmd_last_error());
   rpd->fragment = NULL;
   NmbRenderPipeline *without = mmd_render_pipeline_new(dev, rpd);
   CHECK(without, "a pipeline without a fragment function: %s", mmd_last_error());
   rpd->colors[0].format = 0;
   NmbRenderPipeline *alone = mmd_render_pipeline_new(dev, rpd);
   CHECK(alone, "... and without a colour attachment: %s", mmd_last_error());
   rpd->rasterization = 0;
   CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "rasterizes nothing"),
         "... with rasterization off it is refused by name: %s", mmd_last_error());
   rpd->rasterization = 1;
   rpd->vertex = NULL;
   CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "without a vertex function"),
         "no vertex function is refused by name: %s", mmd_last_error());
   free(rpd);

   if (with && without && alone && q && target && zs && ds) {
      const struct {
         NmbRenderPipeline *rp;
         NmbTexture *target;
         uint64_t prim;
      } draws[] = {{with, target, 4}, {without, target, 1}, {alone, NULL, 1}};
      for (unsigned i = 0; i < 3; i++) {
         char *text = zs_draw_text(dev, q, draws[i].rp, draws[i].target, zs, vbo, tex, smp, ds, draws[i].prim);
         CHECK(text && fragment_shader(text) == (i == 0) && strstr(text, "Depth write enable: true") &&
                  strstr(text, "Stencil test enable: true") &&
                  (strstr(text, "Pixel kill operation: Force Early") != NULL) == (i != 0),
               "draw %u: %s fragment shader, and depth and stencil written:\n%s", i, i ? "no" : "a", text ? text : "(none)");
         free(text);
      }
   }

   mmd_render_pipeline_release(with);
   mmd_render_pipeline_release(without);
   mmd_render_pipeline_release(alone);
   mmd_depth_stencil_release(ds);
   mmd_sampler_release(smp);
   mmd_buffer_release(vbo);
   mmd_texture_release(zs);
   mmd_texture_release(tex);
   mmd_texture_release(target);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

/* mm_slots_cs with its two constants (-2: not supplied), or NULL: refused */
static struct mm_kernel *
slots_kernel(struct mm_device *dev, int32_t from, int32_t to)
{
   struct mm_function_constant fc[2];
   unsigned n = 0;
   memset(fc, 0, sizeof(fc));
   const int32_t values[2] = {from, to};
   for (unsigned i = 0; i < 2; i++) {
      if (values[i] == -2)
         continue;
      fc[n].index = i;
      fc[n].type = 29 /* MTLDataTypeInt */;
      memcpy(fc[n++].bytes, &values[i], 4);
   }
   struct mm_air_library *lib = mm_air_library_new(mm_slots_cs_bc, mm_slots_cs_bc_size, true);
   struct mm_air_function *fn = lib ? mm_air_function_specialize(lib, "mm_slots_cs", fc, n) : NULL;
   struct mm_kernel *k = fn ? mm_kernel_new(dev, fn) : NULL;
   mm_air_function_destroy(fn);
   mm_air_library_destroy(lib);
   return k;
}

static void
test_texture_slots(void)
{
   setenv("MM_VISIBLE", "1", 1);
   mm_switches_reread();
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = mm_device_new(&f->gpu);
   static const struct {
      int32_t from, to;
      uint32_t textures, images;
   } cases[] = {{0, 1, 1, 0x2}, {3, 0, 4, 0x1}, {1, 2, 2, 0x4}, {-2, 1, 0, 0x2}, {-1, 5, 0, 0x20}};

   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      struct mm_kernel *k = slots_kernel(dev, cases[i].from, cases[i].to);
      CHECK(k && k->cs.info.images_used == cases[i].images && k->cs.info.texture_count == cases[i].textures,
            "slots %d and %d: a table of %u textures and written ones 0x%x wanted, %u and 0x%x read: %s", cases[i].from,
            cases[i].to, cases[i].textures, cases[i].images, k ? (unsigned)k->cs.info.texture_count : 0,
            k ? (unsigned)k->cs.info.images_used : 0, mm_last_error());
      mm_kernel_destroy(k);
   }
   struct mm_kernel *bad = slots_kernel(dev, 0, 4000);
   CHECK(!bad && strstr(mm_last_error(), "slot"), "a slot past Metal's is refused by name: %s", mm_last_error());
   mm_kernel_destroy(bad);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

static void
test_own_samplers(void)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = mm_device_new(&f->gpu);
   struct mm_air_library *lib = mm_air_library_new(mm_samplers_cs_bc, mm_samplers_cs_bc_size, true);
   struct mm_air_function *fn = lib ? mm_air_function_new(lib, "mm_samplers_cs") : NULL;
   struct mm_kernel *k = fn ? mm_kernel_new(dev, fn) : NULL;

   CHECK(k && k->cs.info.texture_count == 1 && k->cs.info.sampler_count == 3,
         "one texture read through three samplers: %u textures and %u samplers in the tables: %s",
         k ? (unsigned)k->cs.info.texture_count : 0, k ? (unsigned)k->cs.info.sampler_count : 0, mm_last_error());
   mm_kernel_destroy(k);
   mm_air_function_destroy(fn);
   mm_air_library_destroy(lib);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

void
mm_test_valhall(void)
{
   test_own_samplers();
   test_texture_slots();
   test_no_fragment_function();
}
