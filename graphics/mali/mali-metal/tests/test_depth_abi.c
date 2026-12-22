/* SPDX-License-Identifier: MIT */
/*
 * MM_DEPTH=1 through the Metal object layer (the mmd_ ABI the frontend calls): depth and stencil textures, a pipeline
 * and a pass with them, setDepthStencilState / setStencilReferenceValue / setDepthBias reaching the draw's
 * RENDERER_STATE, a depth-only pass, the capability text; and with the switch off, the refusals as they were.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

static bool
waivers_say(NmbDevice *dev, const char *what)
{
   char text[4096] = "";
   mmd_device_family_waivers(dev, text, sizeof(text));
   return strstr(text, what) != NULL;
}

/* the fragment RENDERER_STATE of draw `index` of a vertex/tiler chain, from the fake GPU's memory */
static bool
abi_draw_state(struct mm_fake_gpu *f, uint64_t vtc, unsigned index, struct MALI_RENDERER_STATE *out)
{
   unsigned n = 0;
   for (uint64_t va = vtc; va;) {
      const void *job = mm_fake_gpu_cpu(f, va, pan_size(TILER_JOB));
      if (!job)
         return false;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER && n++ == index) {
         pan_section_unpack(job, TILER_JOB, DRAW, d);
         const void *p = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
         if (!p)
            return false;
         pan_cast_and_unpack(p, RENDERER_STATE, r);
         *out = r;
         return true;
      }
      va = h.next;
   }
   return false;
}

void
mm_test_depth_abi(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   CHECK(waivers_say(dev, "MM_DEPTH=1") && !waivers_say(dev, ": depth and stencil attachments;"),
         "the families' waivers with the switch on still list depth and stencil attachments whole");
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   const float tint[8] = {0, 0, 0, 0, 1, 0.5f, 0.25f, 1};
   NmbBuffer *ubo = mmd_buffer_new(dev, sizeof(tint), 0, tint);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbTexture *tex = mmd_texture_new(dev, &td);
   td.format = 252;
   NmbTexture *depth = mmd_texture_new(dev, &td);
   CHECK(depth, "a Depth32Float texture: %s", mmd_last_error());
   td.format = 250;
   NmbTexture *depth16 = mmd_texture_new(dev, &td);
   CHECK(depth16, "a Depth16Unorm texture: %s", mmd_last_error());
   td.format = 253;
   NmbTexture *stencil = mmd_texture_new(dev, &td);
   CHECK(stencil, "a Stencil8 texture: %s", mmd_last_error());
   /* Depth32Float_Stencil8 (260): tests/test_d32s8.c */
   td.format = 255;
   CHECK(!mmd_texture_new(dev, &td), "a Depth24Unorm_Stencil8 texture");
   td.format = 252;
   td.type = 7;
   td.depth = 4;
   CHECK(!mmd_texture_new(dev, &td) && strstr(mmd_last_error(), "depth or stencil texture"), "a 3D depth texture: %s",
         mmd_last_error());

   /* a depth texture's bytes: replaceRegion and getBytes, four bytes a texel */
   if (depth) {
      float *in = malloc(64 * 64 * 4), *out = calloc(64 * 64, 4);
      for (unsigned i = 0; i < 64 * 64; i++)
         in[i] = (float)i / (64 * 64);
      const uint64_t region[6] = {0, 0, 0, 64, 64, 1};
      CHECK(mmd_texture_replace(depth, region, 0, 0, in, 64 * 4, 0, 64 * 64 * 4), "replaceRegion of a depth texture: %s",
            mmd_last_error());
      CHECK(mmd_texture_get_bytes(depth, out, 64 * 4, 0, 64 * 64 * 4, region, 0, 0) && !memcmp(in, out, 64 * 64 * 4),
            "getBytes of a depth texture gives what was put: %s", mmd_last_error());
      free(in);
      free(out);
   }

   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbLibrary *lib = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tint_vs") : NULL;
   NmbFunction *fs = lib2 ? mmd_function_new(lib2, "mm_tint_fs") : NULL;
   CHECK(vbo && ubo && target && tex && smp && vs && fs, "objects: %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   rpd->depth_format = 252;
   rpd->stencil_format = 253;
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline with Depth32Float and Stencil8: %s", mmd_last_error());
   rpd->depth_format = 253;
   rpd->stencil_format = 0;
   CHECK(vs && fs && !mmd_render_pipeline_new(dev, rpd), "a pipeline whose depth format is Stencil8");
   /* a depth-only pipeline: no colour attachment */
   rpd->colors[0] = (struct NmbColorAttachment){0};
   rpd->depth_format = 250;
   NmbRenderPipeline *rp_z = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp_z, "a depth-only pipeline: %s", mmd_last_error());

   /* depthCompareFunction Less, depthWriteEnabled; front stencil Equal / Keep, IncrementClamp, Replace, masks 0x0f and
    * 0xf0; back stencil nil (Metal's default: always, keep) */
   struct NmbDepthStencilDescriptor dsd = {
      .compare = 1, .write = 1,
      .front = {.compare = 2, .failure = 0, .depth_failure = 3, .pass = 2, .read_mask = 0x0f, .write_mask = 0xf0},
      .back = {.compare = 7, .read_mask = 0xff, .write_mask = 0xff},
   };
   NmbDepthStencil *ds = mmd_depth_stencil_new(dev, &dsd);
   CHECK(ds, "a depth/stencil state: %s", mmd_last_error());

   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->depth = (struct NmbPassAttachment){.texture = depth, .load = 2, .store = 1, .clear = {0.5}};
   pass->stencil = (struct NmbPassAttachment){.texture = stencil, .load = 2, .store = 1, .clear = {9}};
   pass->width = pass->height = 64;
   struct NmbRenderPassDescriptor bad = *pass;
   bad.depth.texture = stencil;
   CHECK(!mmd_render_encoder_new(cb, &bad) && strstr(mmd_last_error(), "as the depth attachment"),
         "a Stencil8 texture as the depth attachment: %s", mmd_last_error());
   bad = *pass;
   bad.depth.clear[0] = 1.5;
   CHECK(!mmd_render_encoder_new(cb, &bad) && strstr(mmd_last_error(), "outside 0..1"), "a depth clear of 1.5: %s",
         mmd_last_error());
   bad = *pass;
   bad.depth.level = 1;
   CHECK(!mmd_render_encoder_new(cb, &bad) && strstr(mmd_last_error(), "a level it has"), "a depth level it has not: %s",
         mmd_last_error());
   NmbEncoder *enc = rp && depth && stencil ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(enc, "an encoder with depth and stencil: %s", mmd_last_error());
   if (enc) {
      const float offset[2] = {0.25f, -0.25f};
      CHECK(mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
               mmd_encoder_set_texture(enc, 2, tex, 0) && mmd_encoder_set_sampler(enc, 2, smp, 0) &&
               mmd_encoder_set_bytes(enc, 1, offset, sizeof(offset), 1) && mmd_encoder_set_buffer(enc, 2, ubo, 16, 0),
            "bindings: %s", mmd_last_error());
      CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "a draw with no depth/stencil state: %s", mmd_last_error());
      CHECK(mmd_render_set_depth_stencil(enc, ds) && mmd_render_set_stencil_reference(enc, 3, 7) &&
               mmd_render_set_depth_bias(enc, 1.0f, 2.0f, 0.5f),
            "the depth/stencil state: %s", mmd_last_error());
      CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "a draw with it: %s", mmd_last_error());
      /* a depth texture sampled by the fragment function (another one than the pass's) */
      CHECK(mmd_encoder_set_texture(enc, 2, depth16, 0) && mmd_render_draw(enc, 4, 0, 4, 1, 0),
            "a draw sampling a depth texture: %s", mmd_last_error());
      CHECK(mmd_render_set_pipeline(enc, rp_z) && !mmd_render_draw(enc, 4, 0, 4, 1, 0) &&
               strstr(mmd_last_error(), "format is not the pass's"),
            "a depth-only pipeline in a pass with colour: %s", mmd_last_error());
      CHECK(mmd_encoder_end(enc), "end: %s", mmd_last_error());
   }
   /* the depth-only pass (a shadow map), cleared to 1 and stored */
   struct NmbRenderPassDescriptor *zpass = calloc(1, sizeof(*zpass));
   zpass->depth = (struct NmbPassAttachment){.texture = depth16, .load = 2, .store = 1, .clear = {1.0}};
   zpass->width = zpass->height = 64;
   NmbEncoder *zenc = rp_z && depth16 ? mmd_render_encoder_new(cb, zpass) : NULL;
   CHECK(zenc, "a depth-only encoder: %s", mmd_last_error());
   if (zenc) {
      const float offset[2] = {0, 0};
      CHECK(mmd_render_set_pipeline(zenc, rp_z) && mmd_encoder_set_buffer(zenc, 1, vbo, 0, 0) &&
               mmd_encoder_set_texture(zenc, 2, tex, 0) && mmd_encoder_set_sampler(zenc, 2, smp, 0) &&
               mmd_encoder_set_bytes(zenc, 1, offset, sizeof(offset), 1) && mmd_encoder_set_buffer(zenc, 2, ubo, 16, 0) &&
               mmd_render_set_depth_stencil(zenc, ds) && mmd_render_set_depth_bias(zenc, 1.0f, 0.0f, 0.0f),
            "depth-only bindings: %s", mmd_last_error());
      CHECK(mmd_render_draw(zenc, 4, 0, 4, 1, 0), "a depth-only draw: %s", mmd_last_error());
      CHECK(mmd_encoder_end(zenc), "end: %s", mmd_last_error());
   }
   CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0, "commit: %s", mmd_last_error());
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   CHECK(f && f->nr_submits == 2, "two submissions (%u): a pass with depth is never merged", f ? f->nr_submits : 0);
   if (f && f->nr_submits == 2 && enc && zenc) {
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[0].vtc_jc, &text), "pandecode of the depth/stencil draws:\n%s", text);
      free(text);
      struct MALI_RENDERER_STATE r0, r1, r2, rz;
      const bool got = abi_draw_state(f, f->submits[0].vtc_jc, 0, &r0) && abi_draw_state(f, f->submits[0].vtc_jc, 1, &r1) &&
                       abi_draw_state(f, f->submits[0].vtc_jc, 2, &r2) && abi_draw_state(f, f->submits[1].vtc_jc, 0, &rz);
      CHECK(got, "the draws' renderer states");
      if (got) {
         CHECK(r0.multisample_misc.depth_function == MALI_FUNC_ALWAYS && !r0.multisample_misc.depth_write_mask &&
                  !r0.stencil_mask_misc.stencil_enable && !r0.stencil_mask_misc.front_facing_depth_bias,
               "no state set: function %u write %d stencil %d", r0.multisample_misc.depth_function,
               r0.multisample_misc.depth_write_mask, r0.stencil_mask_misc.stencil_enable);
         CHECK(r1.multisample_misc.depth_function == MALI_FUNC_LESS && r1.multisample_misc.depth_write_mask,
               "Less and write: function %u write %d", r1.multisample_misc.depth_function,
               r1.multisample_misc.depth_write_mask);
         CHECK(r1.stencil_mask_misc.stencil_enable && r1.stencil_mask_misc.stencil_mask_front == 0xf0 &&
                  r1.stencil_front.compare_function == MALI_FUNC_EQUAL && r1.stencil_front.mask == 0x0f &&
                  r1.stencil_front.stencil_fail == MALI_STENCIL_OP_KEEP &&
                  r1.stencil_front.depth_fail == MALI_STENCIL_OP_INCR_SAT &&
                  r1.stencil_front.depth_pass == MALI_STENCIL_OP_REPLACE && r1.stencil_front.reference_value == 3,
               "the front stencil: enable %d write mask 0x%x compare %u read mask 0x%x ops %u/%u/%u reference %u",
               r1.stencil_mask_misc.stencil_enable, r1.stencil_mask_misc.stencil_mask_front,
               r1.stencil_front.compare_function, r1.stencil_front.mask, r1.stencil_front.stencil_fail,
               r1.stencil_front.depth_fail, r1.stencil_front.depth_pass, r1.stencil_front.reference_value);
         CHECK(r1.stencil_back.compare_function == MALI_FUNC_ALWAYS && r1.stencil_back.reference_value == 7 &&
                  r1.stencil_back.depth_pass == MALI_STENCIL_OP_KEEP,
               "the back stencil (nil): compare %u reference %u", r1.stencil_back.compare_function,
               r1.stencil_back.reference_value);
         CHECK(r1.stencil_mask_misc.front_facing_depth_bias && r1.stencil_mask_misc.back_facing_depth_bias &&
                  r1.depth_units == 1.0f && r1.depth_factor == 2.0f && r1.depth_bias_clamp == 0.5f,
               "the bias in a float buffer: units %f factor %f clamp %f", r1.depth_units, r1.depth_factor,
               r1.depth_bias_clamp);
         CHECK(r2.multisample_misc.depth_function == MALI_FUNC_LESS, "the state stays for the next draw");
         /* the depth-only pass has no stencil attachment: the state's stencil test is off there; Depth16Unorm: the
          * bias in fixed-point units */
         CHECK(rz.multisample_misc.depth_function == MALI_FUNC_LESS && rz.multisample_misc.depth_write_mask &&
                  !rz.stencil_mask_misc.stencil_enable && rz.depth_units == 2.0f && rz.depth_factor == 0.0f,
               "depth-only: function %u write %d stencil %d units %f", rz.multisample_misc.depth_function,
               rz.multisample_misc.depth_write_mask, rz.stencil_mask_misc.stencil_enable, rz.depth_units);
      }
   }
   mmd_command_buffer_release(cb);

   /* a pass of no attachments (MapKit's SnapshotService): sized by renderTargetWidth/Height; without them, refused */
   NmbCommandBuffer *cbe = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor empty = {.width = 64, .height = 32};
   NmbEncoder *eenc = mmd_render_encoder_new(cbe, &empty);
   CHECK(eenc, "a pass of no attachments, 64x32: %s", mmd_last_error());
   if (eenc)
      CHECK(mmd_encoder_end(eenc), "end of the pass of no attachments: %s", mmd_last_error());
   mmd_command_buffer_release(cbe);
   cbe = mmd_command_buffer_new(q);
   empty.height = 0;
   CHECK(!mmd_render_encoder_new(cbe, &empty) && strstr(mmd_last_error(), "renderTargetWidth/Height"),
         "a pass of no attachments and no height: %s", mmd_last_error());
   mmd_command_buffer_release(cbe);

   /* the switch off: the refusals, by the names they had */
   unsetenv("MM_DEPTH");
   mm_switches_reread();
   CHECK(waivers_say(dev, ": depth and stencil attachments;") && !waivers_say(dev, "MM_DEPTH"),
         "switch off: the waivers do not list depth and stencil attachments");
   td = (struct NmbTextureDescriptor){.type = 2, .format = 252, .width = 64, .height = 64, .levels = 1, .samples = 1};
   CHECK(!mmd_texture_new(dev, &td) && strstr(mmd_last_error(), "not supported"), "switch off: a depth texture: %s",
         mmd_last_error());
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->depth_format = 252;
   rpd->stencil_format = 0;
   CHECK(vs && fs && !mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "M2: no depth/stencil"),
         "switch off: a pipeline with depth: %s", mmd_last_error());
   rpd->colors[0] = (struct NmbColorAttachment){0};
   CHECK(vs && fs && !mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "without colour attachment 0"),
         "switch off: a depth-only pipeline: %s", mmd_last_error());
   NmbCommandBuffer *cb2 = mmd_command_buffer_new(q);
   CHECK(!mmd_render_encoder_new(cb2, pass) && strstr(mmd_last_error(), "pass: a depth/stencil attachment"),
         "switch off: a pass with depth: %s", mmd_last_error());
   CHECK(!mmd_render_encoder_new(cb2, zpass) && strstr(mmd_last_error(), "pass: a depth/stencil attachment"),
         "switch off: a depth-only pass: %s", mmd_last_error());
   mmd_command_buffer_release(cb2);
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();
   mm_test_d32s8();

   free(pass);
   free(zpass);
   free(rpd);
   mmd_queue_release(q);
   mmd_depth_stencil_release(ds);
   mmd_render_pipeline_release(rp);
   mmd_render_pipeline_release(rp_z);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_sampler_release(smp);
   mmd_texture_release(tex);
   mmd_texture_release(target);
   mmd_texture_release(depth);
   mmd_texture_release(depth16);
   mmd_texture_release(stencil);
   mmd_buffer_release(ubo);
   mmd_buffer_release(vbo);
   mmd_device_release(dev);
}
