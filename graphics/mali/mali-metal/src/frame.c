/* SPDX-License-Identifier: MIT */
/*
 * Frame shaders: MTLLoadActionLoad. The G72 starts every tile from its clear colour, so a target whose contents must
 * survive the pass is read back into the tile buffer by a pre-frame shader, before the tile's own draws. Built as
 * PanVK builds it (panvk_vX_cmd_frame_shaders.c, cmd_preload_color_attachments and the v6 cmd_emit_dcd): Mesa's
 * own shader for the load (GENX(pan_fb_load_shader_key_fill), GENX(pan_get_fb_shader), lib/pan_fb_nir.c), its
 * system values (the render area) in push uniforms, one texture per loaded target, a nearest sampler, and the
 * DRAW descriptor the framebuffer descriptor points at (pre_frame_0).
 *
 * Mode INTERSECT: only the tiles a draw touches are loaded. A tile no draw touches is neither loaded nor written
 * back, so the target keeps what it had, which is what Metal's load and store mean.
 *
 * MM_DEPTH: a depth or stencil attachment's load is the second pre-frame shader (pre_frame_1), as PanVK's
 * cmd_preload_zs_attachments: the same shader builder with its Z/S key, the attachments' textures at the depth and
 * stencil locations, the clear values in the push uniforms, and the v6 state of cmd_emit_dcd for a shader that writes
 * depth or stencil (late Z/S update, the depth write and the stencil replace on, never killed).
 */
#include <string.h>

#include "mm_private.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/pan_nir.h"
#include "lib/pan_format.h"
#include "lib/pan_shader.h"
#include "lib/pan_texture.h"
#include "util/bitscan.h"
#include "util/u_dynarray.h"

/* The frame shader's push uniforms, as PanVK's panvk_fb_sysvals: the render area in pixels (inclusive), the depth and
 * stencil clear values (a Z/S load whose border clears), the layer (always 0: one layer). */
struct mm_fb_sysvals {
   struct pan_fb_bbox render_area_px;
   float clear_depth;
   uint8_t clear_stencil;
   uint8_t pad;
   uint16_t layer_id;
};
static_assert(sizeof(struct mm_fb_sysvals) == 16, "two FAU words, as before the clear values");

/* Locations the key writes (FRAG_RESULT_DEPTH, FRAG_RESULT_STENCIL, FRAG_RESULT_DATA0 + rt), in the order their
 * textures sit in the texture table (PanVK's key_locations_written). */
static uint32_t
mm_key_locations(const struct pan_fb_shader_key *key)
{
   uint32_t locations = 0;
   if (pan_fb_shader_key_target_written(&key->z))
      locations |= BITFIELD_BIT(FRAG_RESULT_DEPTH);
   if (pan_fb_shader_key_target_written(&key->s))
      locations |= BITFIELD_BIT(FRAG_RESULT_STENCIL);
   for (unsigned rt = 0; rt < PAN_MAX_RTS; rt++) {
      if (pan_fb_shader_key_target_written(&key->rts[rt]))
         locations |= BITFIELD_BIT(FRAG_RESULT_DATA0 + rt);
   }
   return locations;
}

static bool
mm_frame_lower(nir_builder *b, nir_instr *instr, void *data)
{
   const struct pan_fb_shader_key *key = data;

   if (instr->type == nir_instr_type_tex) {
      /* The texture table holds the written targets' textures, in location order (panvk's compact_tex_indices). */
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      const uint32_t locations = mm_key_locations(key);
      const unsigned index = util_bitcount(locations & BITFIELD_MASK(tex->texture_index));
#if PAN_ARCH >= 9
      /* one table with the sampler first (mm_frame_emit) */
      tex->texture_index = pan_res_handle(0, 1 + index);
      tex->sampler_index = pan_res_handle(0, 0);
#else
      tex->texture_index = index;
      tex->sampler_index = 0;
#endif
      return true;
   }
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *val;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_fb_render_area_pan:
      val = nir_load_push_constant(b, 4, 16, nir_imm_int(b, offsetof(struct mm_fb_sysvals, render_area_px)));
      break;
   case nir_intrinsic_load_clear_value_pan:
      /* PanVK's lower_sysval: only depth and stencil clears are pushed (Bifrost needs no colour ones) */
      switch (nir_intrinsic_io_semantics(intr).location) {
      case FRAG_RESULT_DEPTH:
         val = nir_load_push_constant(b, 1, 32, nir_imm_int(b, offsetof(struct mm_fb_sysvals, clear_depth)));
         break;
      case FRAG_RESULT_STENCIL:
         val = nir_u2u32(b, nir_load_push_constant(b, 1, 8, nir_imm_int(b, offsetof(struct mm_fb_sysvals, clear_stencil))));
         break;
      default:
         return false;
      }
      break;
   case nir_intrinsic_load_layer_id:
      val = nir_imm_int(b, 0); /* one layer */
      break;
   default:
      return false;
   }
   nir_def_replace(&intr->def, val);
   return true;
}

/* The compiled load shader for a key, compiled once a device (the keys are few: one per colour format set). */
static const struct mm_frame_shader *mm_frame_shader_locked(struct mm_device *dev, const struct pan_fb_shader_key *key);

/* Under the device's tables_lock: passes are encoded on any thread. The table grows as needed (it held 8 kinds, and the
 * ninth refused: Core Animation's colour formats and load sets are more than that over a session). Each shader is its
 * own allocation, so a pointer to one stays good as the table grows. */
static const struct mm_frame_shader *
mm_frame_shader(struct mm_device *dev, const struct pan_fb_shader_key *key)
{
   pthread_mutex_lock(&dev->tables_lock);
   const struct mm_frame_shader *fs = mm_frame_shader_locked(dev, key);
   pthread_mutex_unlock(&dev->tables_lock);
   return fs;
}

static const struct mm_frame_shader *
mm_frame_shader_locked(struct mm_device *dev, const struct pan_fb_shader_key *key)
{
   for (unsigned i = 0; i < dev->frame_shader_count; i++) {
      if (!memcmp(&dev->frame_shaders[i]->key, key, sizeof(*key)))
         return dev->frame_shaders[i];
   }
   if (dev->frame_shader_count == dev->frame_shader_cap) {
      const unsigned cap = dev->frame_shader_cap ? 2 * dev->frame_shader_cap : 8;
      struct mm_frame_shader **t = realloc(dev->frame_shaders, cap * sizeof(*t));
      if (!t) {
         mm_set_error("mali-metal: out of memory");
         return NULL;
      }
      dev->frame_shaders = t;
      dev->frame_shader_cap = cap;
   }

   const uint64_t gpu_id = dev->gpu->gpu_id;
   const nir_shader_compiler_options *options =
      pan_get_nir_shader_compiler_options(pan_arch(gpu_id), MESA_SHADER_FRAGMENT, false);
   nir_shader *nir = GENX(pan_get_fb_shader)(key, options);
   NIR_PASS(_, nir, nir_shader_instructions_pass, mm_frame_lower, nir_metadata_control_flow, (void *)key);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .is_blit = true,
      .fau.reserved = DIV_ROUND_UP(sizeof(struct mm_fb_sysvals), 4),
   };
   struct mm_frame_shader *fs = calloc(1, sizeof(*fs));
   if (!fs) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   fs->key = *key;

   pan_preprocess_nir(nir, gpu_id);
   pan_postprocess_nir(nir, &inputs, &fs->info);
   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_shader_compile(nir, &inputs, &binary, &fs->info);
   ralloc_free(nir);
   if (binary.size == 0) {
      util_dynarray_fini(&binary);
      free(fs);
      mm_set_error("mali-metal: the Bifrost compiler gave no code for the attachment load");
      return NULL;
   }
   fs->code = mm_code_upload(dev, binary.data, binary.size);
   fs->code_size = binary.size;
   util_dynarray_fini(&binary);
   if (!fs->code) {
      free(fs);
      return NULL;
   }
#if PAN_ARCH >= 9
   struct pan_ptr program = pan_pool_alloc_desc(&dev->state.base, SHADER_PROGRAM);
   if (!program.cpu) {
      free(fs);
      return NULL;
   }
   mm_pack_program(program.cpu, &fs->info, fs->code);
   fs->program = program.gpu;
#endif
   dev->frame_shaders[dev->frame_shader_count++] = fs;
   return fs;
}

#if PAN_ARCH < 9
static enum mali_register_file_format
mm_reg_fmt(enum pan_fb_shader_data_type data_type)
{
   switch (data_type) {
   case PAN_FB_SHADER_DATA_TYPE_U32:
      return MALI_REGISTER_FILE_FORMAT_U32;
   case PAN_FB_SHADER_DATA_TYPE_I32:
      return MALI_REGISTER_FILE_FORMAT_I32;
   default:
      return MALI_REGISTER_FILE_FORMAT_F32;
   }
}
#endif

/* One pre-frame shader's DRAW: the colour load (zs false, DCDS[0]) or the depth/stencil load (zs true, DCDS[1]) */
static bool
mm_frame_emit(struct mm_pass *pass, const struct pan_fb_shader_key *keyp, bool zs, struct pan_ptr dcds,
              struct pan_fb_frame_shaders *out)
{
   const struct pan_fb_shader_key key = *keyp;
   const struct mm_frame_shader *fs = mm_frame_shader(pass->dev, &key);
   if (!fs)
      return false;
   const bool preload_z = zs && pan_fb_shader_key_target_written(&key.z);
   const bool preload_s = zs && pan_fb_shader_key_target_written(&key.s);

   const uint32_t locations = mm_key_locations(&key);
   const unsigned tex_count = util_bitcount(locations);
   const unsigned rt_count = pass->layout.rt_count;
   struct pan_pool *pool = &pass->pool.base;

#if PAN_ARCH >= 9
   /* The sampler and the textures in one table, a RESOURCE that names it, and for a colour load one BLEND per target:
    * opaque into the targets loaded, off elsewhere (panvk_vX_cmd_frame_shaders.c, cmd_emit_dcd) */
   struct pan_ptr descs = pan_pool_alloc_desc_array(pool, 1 + tex_count, SAMPLER);
   struct pan_ptr resources =
      pan_pool_alloc_aligned(pool, MALI_RESOURCE_TABLE_SIZE_ALIGNMENT * pan_size(RESOURCE), 64);
   struct pan_ptr blends = pan_pool_alloc_desc_array(pool, rt_count, BLEND);
   struct pan_ptr zsd = pan_pool_alloc_desc(pool, DEPTH_STENCIL);
   struct pan_ptr faus = pan_pool_alloc_aligned(pool, sizeof(struct mm_fb_sysvals), 16);
   if (!descs.cpu || !resources.cpu || !blends.cpu || !zsd.cpu || !faus.cpu)
      return false;
   static_assert(pan_size(SAMPLER) == pan_size(TEXTURE), "one table");
   const struct pan_ptr sampler = descs;
   const struct pan_ptr textures = {.cpu = (char *)descs.cpu + pan_size(SAMPLER), .gpu = descs.gpu + pan_size(SAMPLER)};
   memset(resources.cpu, 0, MALI_RESOURCE_TABLE_SIZE_ALIGNMENT * pan_size(RESOURCE));
   pan_cast_and_pack(resources.cpu, RESOURCE, cfg) {
      cfg.address = descs.gpu;
      cfg.size = (1 + tex_count) * pan_size(TEXTURE);
   }
   pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
      cfg.depth_function = MALI_FUNC_ALWAYS;
      cfg.depth_write_enable = preload_z;
      if (preload_z)
         cfg.depth_source = MALI_DEPTH_SOURCE_SHADER;
      cfg.stencil_test_enable = preload_s;
      cfg.stencil_from_shader = preload_s;
      cfg.front_compare_function = cfg.back_compare_function = MALI_FUNC_ALWAYS;
      cfg.front_stencil_fail = cfg.back_stencil_fail = MALI_STENCIL_OP_REPLACE;
      cfg.front_depth_fail = cfg.back_depth_fail = MALI_STENCIL_OP_REPLACE;
      cfg.front_depth_pass = cfg.back_depth_pass = MALI_STENCIL_OP_REPLACE;
      cfg.front_write_mask = cfg.back_write_mask = 0xFF;
      cfg.front_value_mask = cfg.back_value_mask = 0xFF;
      cfg.depth_cull_enable = false;
   }
   struct mali_blend_packed *bds = blends.cpu;
#else
   /* The renderer state and one BLEND per target: opaque into the targets loaded, off elsewhere (panvk's fill_bds). */
   struct pan_ptr rsd = pan_pool_alloc_desc_aggregate(pool, PAN_DESC(RENDERER_STATE), PAN_DESC_ARRAY(rt_count, BLEND));
   struct pan_ptr vpd = pan_pool_alloc_desc(pool, VIEWPORT);
   struct pan_ptr sampler = pan_pool_alloc_desc(pool, SAMPLER);
   struct pan_ptr textures = pan_pool_alloc_desc_array(pool, tex_count, TEXTURE);
   struct pan_ptr faus = pan_pool_alloc_aligned(pool, sizeof(struct mm_fb_sysvals), 16);
   if (!rsd.cpu || !vpd.cpu || !sampler.cpu || !textures.cpu || !faus.cpu)
      return false;

   pan_cast_and_pack(rsd.cpu, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(&fs->info, fs->code, &cfg);
      cfg.shader.texture_count = tex_count;
      cfg.shader.sampler_count = 1;
      cfg.multisample_misc.sample_mask = 0xFFFF;
      cfg.multisample_misc.multisample_enable = pass->layout.sample_count > 1;
      cfg.multisample_misc.evaluate_per_sample = fs->info.fs.sample_shading;
      cfg.multisample_misc.depth_function = MALI_FUNC_ALWAYS;
      cfg.multisample_misc.depth_write_mask = preload_z;
      cfg.stencil_mask_misc.stencil_enable = preload_s;
      cfg.stencil_mask_misc.stencil_mask_front = 0xFF;
      cfg.stencil_mask_misc.stencil_mask_back = 0xFF;
      cfg.stencil_front.compare_function = MALI_FUNC_ALWAYS;
      cfg.stencil_front.stencil_fail = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.depth_fail = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.depth_pass = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.mask = 0xFF;
      cfg.stencil_back = cfg.stencil_front;
      if (preload_z || preload_s) {
         /* writing Z/S requires late updates; and on v6 a frame shader that writes Z/S must neither kill nor be
          * killed (PanVK: it can time the GPU out) */
         cfg.properties.zs_update_operation = MALI_PIXEL_KILL_FORCE_LATE;
         cfg.properties.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_LATE;
      } else {
         /* Skipping ATEST requires forcing Z/S early; a colour load may be killed by the draws over it (v6). */
         cfg.properties.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.properties.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
      }
      cfg.properties.allow_forward_pixel_to_kill = !zs;
      cfg.properties.allow_forward_pixel_to_be_killed = !zs;
   }
   struct mali_blend_packed *bds = (void *)((char *)rsd.cpu + pan_size(RENDERER_STATE));
#endif
   for (unsigned i = 0; i < rt_count; i++) {
      pan_pack(&bds[i], BLEND, cfg) {
         if (!pan_fb_shader_key_target_written(&key.rts[i]) || pass->layout.rt_formats[i] == PIPE_FORMAT_NONE) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
            if (zs || PAN_ARCH >= 9) {
               /* the Z/S load writes no colour: every unit off, as PanVK's fill_bds, with an equation and a format
                * that name something (read by nothing while the unit is off; a decode of the record is clean) */
               cfg.equation.rgb.a = cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
               cfg.equation.rgb.b = cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
               cfg.equation.rgb.c = cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
               cfg.internal.fixed_function.num_comps = 4;
               cfg.internal.fixed_function.conversion.memory_format =
                  GENX(pan_dithered_format_from_pipe_format)(PIPE_FORMAT_R8G8B8A8_UNORM, false);
#if PAN_ARCH < 9
               cfg.internal.fixed_function.conversion.register_format = MALI_REGISTER_FILE_FORMAT_F32;
#endif
            }
            continue;
         }
         cfg.round_to_fb_precision = true;
         cfg.srgb = util_format_is_srgb(pass->layout.rt_formats[i]);
         cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
         cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
         cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
         cfg.equation.color_mask = 0xf;
         cfg.internal.fixed_function.num_comps = 4;
         cfg.internal.fixed_function.conversion.memory_format =
            GENX(pan_dithered_format_from_pipe_format)(pass->layout.rt_formats[i], false);
         cfg.internal.fixed_function.rt = i;
#if PAN_ARCH < 9
         cfg.internal.fixed_function.conversion.register_format = mm_reg_fmt(key.rts[i].data_type);
#endif
      }
   }

   /* The whole render area, on 32x32 tiles. */
#if PAN_ARCH < 9 /* v9 runs a frame shader on whole tiles */
   const struct pan_fb_bbox bbox = pan_fb_bbox_align(pass->layout.render_area_px, 32, 32);
   pan_cast_and_pack(vpd.cpu, VIEWPORT, cfg) {
      cfg.scissor_minimum_x = bbox.min_x;
      cfg.scissor_minimum_y = bbox.min_y;
      cfg.scissor_maximum_x = bbox.max_x;
      cfg.scissor_maximum_y = bbox.max_y;
   }
#endif
   pan_cast_and_pack(sampler.cpu, SAMPLER, cfg) {
      cfg.seamless_cube_map = false;
      cfg.normalized_coordinates = false;
      cfg.clamp_integer_array_indices = false;
      cfg.minify_nearest = true;
      cfg.magnify_nearest = true;
   }

   /* One texture per loaded target, in location order: each target's own descriptor, packed with its image. */
   unsigned idx = 0;
   u_foreach_bit(loc, locations) {
      const struct mm_image *img = loc == FRAG_RESULT_DEPTH     ? pass->z_image
                                   : loc == FRAG_RESULT_STENCIL ? pass->s_image
                                                                : pass->load_images[loc - FRAG_RESULT_DATA0];
      if (!img || img->memoryless) {
         mm_set_error("mali-metal: an attachment load without its image");
         return false;
      }
      memcpy((char *)textures.cpu + idx++ * pan_size(TEXTURE), &img->texture, pan_size(TEXTURE));
   }

   const struct mm_fb_sysvals sysvals = {
      .render_area_px = pass->layout.render_area_px,
      .clear_depth = pass->load.z.clear.depth,
      .clear_stencil = pass->load.s.clear.stencil,
   };
   memcpy(faus.cpu, &sysvals, sizeof(sysvals));

   const unsigned idx_dcd = zs ? 1 : 0;
#if PAN_ARCH >= 9
   uint32_t targets = 0;
   for (unsigned i = 0; i < rt_count; i++)
      targets |= pass->layout.rt_formats[i] != PIPE_FORMAT_NONE ? BITFIELD_BIT(i) : 0;
   pan_cast_and_pack((char *)dcds.cpu + idx_dcd * pan_size(DRAW), DRAW, cfg) {
      /* a Z/S load updates late; a colour load skips ATEST, which wants early */
      cfg.flags_0.zs_update_operation = zs ? MALI_PIXEL_KILL_FORCE_LATE : MALI_PIXEL_KILL_FORCE_EARLY;
      cfg.flags_0.pixel_kill_operation = zs ? MALI_PIXEL_KILL_FORCE_LATE : MALI_PIXEL_KILL_FORCE_EARLY;
      cfg.flags_0.allow_forward_pixel_to_kill = !zs && !(mm_off & MM_OFF_LOAD_KILL);
      cfg.flags_0.allow_forward_pixel_to_be_killed = !(mm_off & MM_OFF_LOAD_KILL);
      cfg.flags_0.clean_fragment_write = !(mm_off & MM_OFF_LOAD_CLEAN); /* untouched tiles are never written back */
      cfg.flags_0.multisample_enable = pass->layout.sample_count > 1;
      cfg.flags_0.evaluate_per_sample = fs->info.fs.sample_shading;
      cfg.flags_1.sample_mask = 0xFFFF;
      cfg.flags_1.render_target_mask = targets;
      cfg.maximum_z = 1.0f;
      cfg.depth_stencil = zsd.gpu;
      if (!zs) {
         cfg.blend = blends.gpu;
         cfg.blend_count = rt_count;
      }
      cfg.shader.resources = resources.gpu | MALI_RESOURCE_TABLE_SIZE_ALIGNMENT;
      cfg.shader.shader = fs->program;
      cfg.shader.thread_storage = pass->tls.gpu;
      cfg.shader.fau = faus.gpu;
      cfg.shader.fau_count = DIV_ROUND_UP(sizeof(struct mm_fb_sysvals), 8);
   }
#else
   pan_cast_and_pack((char *)dcds.cpu + idx_dcd * pan_size(DRAW), DRAW, cfg) {
      cfg.thread_storage = pass->tls.gpu;
      cfg.state = rsd.gpu;
      cfg.viewport = vpd.gpu;
      cfg.textures = textures.gpu;
      cfg.samplers = sampler.gpu;
      cfg.push_uniforms = faus.gpu;
      cfg.clean_fragment_write = true; /* untouched tiles are never written back */
   }
#endif

   bool always = (mm_off & MM_OFF_LOAD_SOME) || (preload_z && pass->load.z.always) || (preload_s && pass->load.s.always);
   for (unsigned rt = 0; rt < PAN_MAX_RTS; rt++)
      always |= pan_fb_shader_key_target_written(&key.rts[rt]) && pass->load.rts[rt].always;
   out->dcd_pointer = dcds.gpu;
   /* v6 has no EARLY_ZS_ALWAYS (7.2 on): the Z/S load runs as the colour one, on the tiles a draw touches */
   out->modes[idx_dcd] = always ? MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS : MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT;
   if (zs)
      pass->zs_frame_shader_code = fs->code;
   else
      pass->frame_shader_code = fs->code;
   return true;
}

bool
mm_pass_frame_shaders(struct mm_pass *pass, struct pan_fb_frame_shaders *out)
{
   *out = (struct pan_fb_frame_shaders){.dcd_pointer = 0};

   struct pan_fb_shader_key color, zs;
   const bool load_color = GENX(pan_fb_load_shader_key_fill)(&color, &pass->layout, &pass->load, false);
   const bool load_zs = pan_fb_has_zs(&pass->layout) && GENX(pan_fb_load_shader_key_fill)(&zs, &pass->layout, &pass->load, true);
   if (!load_color && !load_zs)
      return true; /* nothing to load */

   /* pre-frame 0 (colour), 1 (Z/S), post-frame: the framebuffer descriptor points at the three */
   struct pan_ptr dcds = pan_pool_alloc_desc_array(&pass->pool.base, 3, DRAW);
   if (!dcds.cpu)
      return false;
   memset(dcds.cpu, 0, 3 * pan_size(DRAW));
   return (!load_color || mm_frame_emit(pass, &color, false, dcds, out)) &&
          (!load_zs || mm_frame_emit(pass, &zs, true, dcds, out));
}
