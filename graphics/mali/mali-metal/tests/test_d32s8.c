/* SPDX-License-Identifier: MIT */
/*
 * MM_DEPTH=1: Depth32Float_Stencil8 (260) through the mmd_ ABI. SpringBoard, WidgetRenderer and AegirPoster make their
 * depth/stencil targets in this format (phone log, 13 Dec: "texture type 2 format 260 ... not supported"). The texture
 * is a Depth32Float image and a Stencil8 image (Panfrost's separate stencil): a pipeline of 260/260 and a pass with the
 * texture as both its depth and its stencil attachment give the same fragment job as one with a Depth32Float and a
 * Stencil8 texture -- a D32 depth writeback and an S8 stencil writeback, at two places that do not overlap -- and the
 * twins (the stencil written over the depth, no stencil writeback, the depth format wrong) are caught. Its bytes are
 * refused by name; X32_Stencil8 views the stencil half; with the switch off, 260 is refused as before.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

struct zsig {
   bool ext;
   uint64_t z_base, s_base;
   unsigned z_format, s_format, z_stride, s_stride;
   bool z_write, s_write;
};

/* v9 dropped the packed format: what must not be written is then nothing it could write */
#if PAN_ARCH < 9
#define MM_ZS_FORMAT_D32_S8X24 MALI_ZS_FORMAT_D32_S8X24
#else
#define MM_ZS_FORMAT_D32_S8X24 0xff
#endif

static bool
zsig_read(struct mm_fake_gpu *f, uint64_t frag, struct zsig *z)
{
   memset(z, 0, sizeof(*z));
   const void *job = mm_fake_gpu_cpu(f, frag, pan_size(FRAGMENT_JOB));
   if (!job)
      return false;
   pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, payload);
   const uint8_t *fbd = mm_fake_gpu_cpu(f, payload.framebuffer & ~0x3full, 1024);
   if (!fbd)
      return false;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   z->ext = fb.has_zs_crc_extension;
   z->z_write = fb.z_write_enable;
   z->s_write = fb.s_write_enable;
   if (!z->ext)
      return true;
   pan_cast_and_unpack(fbd + ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(ZS_CRC_EXTENSION)), ZS_CRC_EXTENSION, ext);
   z->z_base = ext.zs.base;
   z->z_format = ext.zs.write_format;
   z->z_stride = (unsigned)ext.zs.row_stride;
   z->s_base = ext.s.base;
   z->s_format = ext.s.write_format;
   z->s_stride = (unsigned)ext.s.row_stride;
   return true;
}

/* 0 when a pass's Z/S writeback is a D32 depth and an S8 stencil of a 64x64 target, apart */
static int
zsig_check(const struct zsig *z)
{
   if (!z->ext || !z->z_write || !z->s_write)
      return 1;
   if (z->z_format != MALI_ZS_FORMAT_D32 || z->z_stride != 64 * 4)
      return 2;
   if (z->s_format != MALI_S_FORMAT_S8 || z->s_stride != 64)
      return 3;
   if (!z->z_base || !z->s_base)
      return 4;
   /* the two halves must not overlap: depth 64*64*4 bytes, stencil 64*64 */
   if (z->s_base < z->z_base + 64 * 64 * 4 && z->z_base < z->s_base + 64 * 64)
      return 5;
   return 0;
}

static NmbCommandBuffer *
zs_pass(NmbQueue *q, NmbRenderPipeline *rp, NmbTexture *target, NmbTexture *depth, NmbTexture *stencil, NmbBuffer *vbo,
        NmbDepthStencil *ds, NmbBuffer *ubo, NmbTexture *tex, NmbSampler *smp)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->depth = (struct NmbPassAttachment){.texture = depth, .load = 2, .store = 1, .clear = {1.0}};
   pass->stencil = (struct NmbPassAttachment){.texture = stencil, .load = 2, .store = 1, .clear = {5}};
   pass->width = pass->height = 64;
   NmbEncoder *enc = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(enc, "an encoder with depth and stencil: %s", mmd_last_error());
   bool ok = enc != NULL;
   if (enc) {
      const float offset[2] = {0, 0};
      ok = mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
           mmd_encoder_set_bytes(enc, 1, offset, sizeof(offset), 1) && mmd_encoder_set_buffer(enc, 2, ubo, 16, 0) &&
           mmd_encoder_set_texture(enc, 2, tex, 0) && mmd_encoder_set_sampler(enc, 2, smp, 0) &&
           mmd_render_set_depth_stencil(enc, ds) &&
           mmd_render_set_stencil_reference(enc, 3, 3) && mmd_render_draw(enc, 4, 0, 4, 1, 0) && mmd_encoder_end(enc);
      CHECK(ok, "a draw with depth and stencil: %s", mmd_last_error());
   }
   free(pass);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
   CHECK(ok, "commit: %s", mmd_last_error());
   if (!ok) {
      mmd_command_buffer_release(cb);
      return NULL;
   }
   return cb;
}

void
mm_test_d32s8(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbTexture *tex = mmd_texture_new(dev, &td);
   td.format = 252;
   NmbTexture *d32 = mmd_texture_new(dev, &td);
   td.format = 253;
   NmbTexture *s8 = mmd_texture_new(dev, &td);
   td.format = 260;
   NmbTexture *zs = mmd_texture_new(dev, &td);
   CHECK(zs, "a Depth32Float_Stencil8 texture: %s", mmd_last_error());
   struct NmbTextureDescriptor got = {0};
   if (zs)
      mmd_texture_describe(zs, &got);
   CHECK(got.format == 260 && got.width == 64 && got.height == 64, "it describes itself as 260 (%llu)",
         (unsigned long long)got.format);
   /* its bytes: refused by name, nothing written */
   if (zs) {
      uint8_t bytes[64 * 8] = {0};
      const uint64_t region[6] = {0, 0, 0, 64, 1, 1};
      CHECK(!mmd_texture_replace(zs, region, 0, 0, bytes, 64 * 8, 0, sizeof(bytes)), "replaceRegion of a 260 texture");
      CHECK(!mmd_texture_get_bytes(zs, bytes, 64 * 8, 0, sizeof(bytes), region, 0, 0), "getBytes of a 260 texture");
   }
   /* views: X32_Stencil8 is the stencil half; the whole texture as 260 is itself; anything else is refused */
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   NmbTexture *sv = zs ? mmd_texture_new_view(zs, 261, 2, lv, sl, true) : NULL;
   CHECK(sv, "an X32_Stencil8 view: %s", mmd_last_error());
   if (sv) {
      mmd_texture_describe(sv, &got);
      CHECK(got.format == 261, "the view is X32_Stencil8 (%llu)", (unsigned long long)got.format);
   }
   NmbTexture *same = zs ? mmd_texture_new_view(zs, 260, 2, lv, sl, true) : NULL;
   CHECK(same == zs, "a whole 260 view of it is the texture");
   CHECK(!zs || (!mmd_texture_new_view(zs, 252, 2, lv, sl, true) && strstr(mmd_last_error(), "Depth32Float_Stencil8")),
         "a Depth32Float view of it is refused by name: %s", mmd_last_error());

   const float tint[8] = {0, 0, 0, 0, 1, 0.5f, 0.25f, 1};
   NmbBuffer *ubo = mmd_buffer_new(dev, sizeof(tint), 0, tint);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbLibrary *lib = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tint_vs") : NULL;
   NmbFunction *fs = lib2 ? mmd_function_new(lib2, "mm_tint_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   rpd->depth_format = rpd->stencil_format = 260;
   NmbRenderPipeline *rp260 = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp260, "a Depth32Float_Stencil8 pipeline: %s", mmd_last_error());
   rpd->depth_format = 252;
   rpd->stencil_format = 253;
   NmbRenderPipeline *rp2 = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp2, "a Depth32Float + Stencil8 pipeline: %s", mmd_last_error());
   rpd->depth_format = 253;
   rpd->stencil_format = 260;
   CHECK(vs && fs && !mmd_render_pipeline_new(dev, rpd), "a pipeline whose depth is Stencil8 stays refused");
   /* no fragment function: a pipeline all the same, whose fragments have no colour (RenderBox's path_edges) */
   rpd->depth_format = rpd->stencil_format = 260;
   rpd->fragment = NULL;
   CHECK(vs && !mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "rasterizes nothing"),
         "no fragment function and rasterization off is refused by name: %s", mmd_last_error());
   rpd->rasterization = 1;
   NmbRenderPipeline *edges = vs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(edges, "a pipeline without a fragment function: %s", mmd_last_error());
   rpd->colors[0].format = 0;
   NmbRenderPipeline *edges_only = vs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(edges_only, "... and without a colour attachment: %s", mmd_last_error());
   rpd->vertex = NULL;
   CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "without a vertex function"),
         "no vertex function is refused by name: %s", mmd_last_error());
   struct NmbDepthStencilDescriptor dsd = {
      .compare = 1, .write = 1,
      .front = {.compare = 7, .pass = 2, .read_mask = 0xff, .write_mask = 0xff},
      .back = {.compare = 7, .pass = 2, .read_mask = 0xff, .write_mask = 0xff},
   };
   NmbDepthStencil *ds = mmd_depth_stencil_new(dev, &dsd);
   NmbQueue *q = mmd_queue_new(dev);
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   CHECK(vbo && target && d32 && s8 && zs && rp260 && rp2 && ds && q && f, "objects: %s", mmd_last_error());
   if (vbo && target && d32 && s8 && zs && rp260 && rp2 && ds && q && f) {
      /* the reference: two textures */
      NmbCommandBuffer *cb = zs_pass(q, rp2, target, d32, s8, vbo, ds, ubo, tex, smp);
      struct zsig ref = {0}, one = {0};
      const bool r_ok = cb && zsig_read(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].frag_jc, &ref);
      CHECK(r_ok && zsig_check(&ref) == 0, "the two-texture pass: D32 depth and S8 stencil apart (%d)",
            r_ok ? zsig_check(&ref) : -1);
      mmd_command_buffer_release(cb);
      /* the one texture as both attachments, with the 260 pipeline */
      cb = zs_pass(q, rp260, target, zs, zs, vbo, ds, ubo, tex, smp);
      const bool o_ok = cb && zsig_read(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].frag_jc, &one);
      CHECK(o_ok && zsig_check(&one) == 0, "the Depth32Float_Stencil8 pass: D32 depth and S8 stencil apart (%d: "
            "depth 0x%llx format %u, stencil 0x%llx format %u)", o_ok ? zsig_check(&one) : -1,
            (unsigned long long)one.z_base, one.z_format, (unsigned long long)one.s_base, one.s_format);
      if (cb) {
         char *text = NULL;
         CHECK(mm_test_decode(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].vtc_jc, &text),
               "pandecode of the 260 draw:\n%s", text ? text : "(none)");
         free(text);
      }
      mmd_command_buffer_release(cb);
      /* the twins the check must catch */
      if (o_ok) {
         struct zsig bad = one;
         bad.s_base = bad.z_base; /* the stencil written over the depth */
         CHECK(zsig_check(&bad) != 0, "twin: stencil over the depth is caught");
         bad = one;
         bad.s_write = false;
         CHECK(zsig_check(&bad) != 0, "twin: no stencil writeback is caught");
         bad = one;
         bad.z_format = MM_ZS_FORMAT_D32_S8X24;
         CHECK(zsig_check(&bad) != 0, "twin: a packed depth/stencil format is caught");
      }
      /* the 260 pipeline in a pass of two textures: the same formats, so it draws there too */
      cb = zs_pass(q, rp260, target, d32, s8, vbo, ds, ubo, tex, smp);
      CHECK(cb, "the 260 pipeline in a Depth32Float + Stencil8 pass");
      mmd_command_buffer_release(cb);
      /* the pipeline without a fragment function: its draw is decoded whole, its fragments write depth and stencil and
       * leave the colour attachment alone (one that draws colour, before it, is the twin) */
      for (unsigned k = 0; k < 2 && edges; k++) {
         cb = zs_pass(q, k ? edges : rp260, target, zs, zs, vbo, ds, ubo, tex, smp);
         CHECK(cb, "a draw %s a fragment function", k ? "without" : "with");
         if (!cb)
            continue;
         char *text = NULL;
         CHECK(mm_test_decode(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "pandecode:\n%s",
               text ? text : "(none)");
         const char *enable = text ? strstr(text, "Color Mask: ") : NULL;
         CHECK(text && enable && (atoi(enable + 12) != 0) == (k == 0), "colour is written only by a fragment function (%u):\n%s", k,
               text ? text : "(none)");
         free(text);
         struct zsig z = {0};
         CHECK(zsig_read(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].frag_jc, &z) && zsig_check(&z) == 0,
               "its depth and stencil are written");
         mmd_command_buffer_release(cb);
      }
      /* a 260 texture as a colour attachment, or as the stencil only of a pass whose depth is another texture */
      NmbCommandBuffer *cb3 = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
      pass->colors[0] = (struct NmbPassAttachment){.texture = zs, .load = 2, .store = 1};
      CHECK(!mmd_render_encoder_new(cb3, pass), "a 260 texture as colour attachment 0 is refused");
      free(pass);
      mmd_command_buffer_release(cb3);
   }
   /* the switch off: refused as before */
   unsetenv("MM_DEPTH");
   mm_switches_reread();
   td.format = 260;
   CHECK(!mmd_texture_new(dev, &td) && strstr(mmd_last_error(), "not supported"), "switch off: a 260 texture: %s",
         mmd_last_error());
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();

   free(rpd);
   mmd_queue_release(q);
   mmd_depth_stencil_release(ds);
   mmd_render_pipeline_release(rp260);
   mmd_render_pipeline_release(edges);
   mmd_render_pipeline_release(edges_only);
   mmd_render_pipeline_release(rp2);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_texture_release(sv);
   mmd_texture_release(same);
   mmd_texture_release(zs);
   mmd_texture_release(s8);
   mmd_texture_release(d32);
   mmd_texture_release(target);
   mmd_texture_release(tex);
   mmd_sampler_release(smp);
   mmd_buffer_release(ubo);
   mmd_buffer_release(vbo);
   mmd_device_release(dev);
}
