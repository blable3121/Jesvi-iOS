/* SPDX-License-Identifier: MIT */
/*
 * [[clip_distance]] vertex outputs on Bifrost v6: the AIR translator writes VARYING_SLOT_CLIP_DIST0 (planes 0..3) and
 * VARYING_SLOT_CLIP_DIST1 (planes 4..7) as generic float varyings, and mm_air_lower_clip_distance injects fragment inputs
 * and demote_if(plane < 0.0f) when compiling the paired fragment shader.
 * Checks:
 *   - mm_air_lower_clip_distance emits demote_if that folds to true for (0.25, -0.5) and false for (0.25, 0.0), while
 *     the twin without lowering does not discard;
 *   - a render pipeline pairing mm_clip_vs (float[2] [[clip_distance]]) with mm_tint_fs compiles, draws on the fake
 *     GPU, and decodes cleanly through pandecode.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"
#include "nir_air.h"

#include "compiler/nir/nir_builder.h"
#include "pan_nir.h"
#include "lib/pan_shader.h"

struct clip_fix_state {
   float d0, d1;
};

static bool
clip_fix_input(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct clip_fix_state *st = data;
   if (intr->intrinsic != nir_intrinsic_load_interpolated_input && intr->intrinsic != nir_intrinsic_load_input)
      return false;
   if (nir_intrinsic_io_semantics(intr).location != VARYING_SLOT_CLIP_DIST0)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_vec2(b, st->d0, st->d1));
   return true;
}

static bool
clip_demotes(bool lower, float d0, float d1, bool *out_replaced)
{
   nir_builder bld = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                    pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false),
                                                    "mm_clip_test");
   nir_builder *b = &bld;
   nir_shader *nir = b->shader;
   nir_variable *colour = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "colour");
   colour->data.location = FRAG_RESULT_DATA0;
   nir_store_var(b, colour, nir_imm_vec4(b, 1.0f, 0.0f, 0.0f, 1.0f), 0xf);

   struct pan_varying_layout vs_layout = {.count = 1};
   vs_layout.slots[0] = (struct pan_varying_slot){
      .location = VARYING_SLOT_CLIP_DIST0,
      .alu_type = nir_type_float32,
      .ncomps = 2,
      .section = PAN_VARYING_SECTION_GENERIC,
   };
   if (lower)
      mm_air_lower_clip_distance(nir, &vs_layout);

   air_lower_panfrost_nir(nir);
   struct clip_fix_state st = {d0, d1};
   bool replaced = false;
   NIR_PASS(replaced, nir, nir_shader_intrinsics_pass, clip_fix_input, nir_metadata_control_flow, &st);
   *out_replaced = replaced;
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
   } while (progress);

   bool demoted = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_demote)
               demoted = true;
            else if (intr->intrinsic == nir_intrinsic_demote_if &&
                     (!nir_src_is_const(intr->src[0]) || nir_src_as_bool(intr->src[0])))
               demoted = true;
         }
      }
   }
   ralloc_free(nir);
   return demoted;
}

void
mm_test_clip(void)
{
   glsl_type_singleton_init_or_ref();
   bool replaced = false;
   CHECK(clip_demotes(true, 0.25f, -0.5f, &replaced) && replaced,
         "clip distance (0.25, -0.5) must demote (replaced=%d)", replaced);
   CHECK(!clip_demotes(true, 0.25f, 0.0f, &replaced) && replaced,
         "clip distance (0.25, 0.0) must keep fragment (replaced=%d)", replaced);
   CHECK(!clip_demotes(false, 0.25f, -0.5f, &replaced) && !replaced,
         "twin without mm_air_lower_clip_distance must not emit demote");
   glsl_type_singleton_decref();

   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_clip_vs_bc, mm_clip_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_clip_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(vs && fs, "mm_clip_vs / mm_tint_fs: %s", mmd_last_error());

   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   free(rpd);
   CHECK(rp != NULL, "clip_distance pipeline: %s", mmd_last_error());

   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float verts[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(verts), 0, verts);
   const float tint[4] = {1, 1, 1, 1};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 32;
   NmbCommandBuffer *cb = rp ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const unsigned subs = f->nr_submits;
   bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
             mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0) &&
             mmd_render_draw(e, MM_PRIM_TRIANGLE_STRIP, 0, 4, 1, 0) &&
             mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
             mmd_command_buffer_wait(cb, 1000) == 0;
   CHECK(ok, "clip_distance draw failed: %s", mmd_last_error());
   char *text = NULL;
   CHECK(!ok || (subs < f->nr_submits && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text)),
         "pandecode clip_distance chain:\n%s", text ? text : "");
   free(text);
   if (cb)
      mmd_command_buffer_release(cb);
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   if (rp)
      mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}
