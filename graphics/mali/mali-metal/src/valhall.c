/* SPDX-License-Identifier: MIT */
/*
 * The Mali-G77's half of the encoder (Valhall, PAN_ARCH 9): what a compiled function, a pipeline, a draw and a dispatch
 * are in its records. src/encoder.c has the half both chips share and the Mali-G72's.
 *
 * What is not as on the G72:
 *  - No RENDERER_STATE. A function is a SHADER_PROGRAM record; blending, depth and stencil have records of their own,
 *    and the draw carries the rest as flags.
 *  - A draw is one job (MALLOC_VERTEX), not two. The tiler itself runs the vertex function, for the vertices it finds
 *    in the index buffer, and puts positions and varyings in memory it takes from the tiler heap: no varying buffers,
 *    no range of vertices to know, no padding of instances.
 *  - Vertex functions run in two halves, the position first and the varyings only for what is not culled.
 *  - A shader names what it reads by a table and an index (enum mm_table). The draw gives each stage its tables.
 *
 * It follows Mesa 26.2.6's Gallium driver (src/gallium/drivers/panfrost/pan_jm.c, pan_cmdstream.c), which is the one
 * that drives this generation through the same job manager; functions of Mesa's are named where they are followed.
 */
#include <string.h>

#include "mm_private.h"
#include "mmt_tables.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/pan_nir.h"
#include "lib/pan_format.h"
#include "lib/pan_shader.h"
#include "util/format/u_format.h"

#if PAN_ARCH != 9
#error "valhall.c is the Mali-G77's: build it with -DPAN_ARCH=9"
#endif

/* The numbers src/zs.c and tables/src/mmt_raster.c write, which are built as v6's */
static_assert(MALI_FUNC_NEVER == 0 && MALI_FUNC_LESS == 1 && MALI_FUNC_EQUAL == 2 && MALI_FUNC_LEQUAL == 3 &&
              MALI_FUNC_GREATER == 4 && MALI_FUNC_NOT_EQUAL == 5 && MALI_FUNC_GEQUAL == 6 && MALI_FUNC_ALWAYS == 7, "");
static_assert(MALI_STENCIL_OP_KEEP == 0 && MALI_STENCIL_OP_REPLACE == 1 && MALI_STENCIL_OP_ZERO == 2 &&
              MALI_STENCIL_OP_INVERT == 3 && MALI_STENCIL_OP_INCR_WRAP == 4 && MALI_STENCIL_OP_DECR_WRAP == 5 &&
              MALI_STENCIL_OP_INCR_SAT == 6 && MALI_STENCIL_OP_DECR_SAT == 7, "");
static_assert(MALI_DRAW_MODE_POINTS == 1 && MALI_DRAW_MODE_LINES == 2 && MALI_DRAW_MODE_LINE_STRIP == 4 &&
              MALI_DRAW_MODE_TRIANGLES == 8 && MALI_DRAW_MODE_TRIANGLE_STRIP == 10, "");

static_assert(pan_size(BUFFER) == MM_DESCRIPTOR_SIZE && pan_size(ATTRIBUTE) == MM_DESCRIPTOR_SIZE &&
              pan_size(SAMPLER) == MM_DESCRIPTOR_SIZE && pan_size(TEXTURE) == MM_DESCRIPTOR_SIZE, "");

#define MM_RESOURCES ALIGN_POT(MM_TABLES, MALI_RESOURCE_TABLE_SIZE_ALIGNMENT)
/* The buffer a vertex attribute the pipeline does not describe reads: 16 zero bytes, after the vertex buffers */
#define MM_ZERO_VERTEX_BUFFER(p) ((p)->attribute_buffer_count)

/* ---- compiling: tables and indices ------------------------------------------------------------------------------ */

/* Gallium's va_lower_res_indices, for what an AIR function or a built-in one has: textures, samplers, uniform buffers,
 * vertex attributes, a kernel's images. */
static bool
lower_res_index(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(instr);
   if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      nir_def *tex_offset = nir_steal_tex_src(tex, nir_tex_src_texture_offset);
      nir_def *samp_offset = nir_steal_tex_src(tex, nir_tex_src_sampler_offset);
      if (tex_offset)
         nir_tex_instr_add_src(tex, nir_tex_src_texture_offset,
                               pan_nir_res_handle(b, MM_TABLE_TEXTURE, tex->texture_index, tex_offset));
      else
         tex->texture_index = pan_res_handle(MM_TABLE_TEXTURE, tex->texture_index);
      /* a fetch has no sampler, but the instruction names one: the first, which every table has (mm_draw_jobs) */
      if (!nir_tex_instr_need_sampler(tex))
         tex->sampler_index = pan_res_handle(MM_TABLE_SAMPLER, 0);
      else if (samp_offset)
         nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset,
                               pan_nir_res_handle(b, MM_TABLE_SAMPLER, tex->sampler_index, samp_offset));
      else
         tex->sampler_index = pan_res_handle(MM_TABLE_SAMPLER, tex->sampler_index);
      return true;
   }
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ubo:
      nir_src_rewrite(&intr->src[0], pan_nir_res_handle(b, MM_TABLE_UBO, 0, intr->src[0].ssa));
      return true;
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_store:
      nir_src_rewrite(&intr->src[0], pan_nir_res_handle(b, MM_TABLE_IMAGE, 0, intr->src[0].ssa));
      return true;
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
      if (b->shader->info.stage != MESA_SHADER_VERTEX && b->shader->info.stage != MESA_SHADER_FRAGMENT)
         return false;
      nir_intrinsic_set_base(intr, pan_res_handle(MM_TABLE_ATTRIBUTE, nir_intrinsic_base(intr)));
      return true;
   default:
      return false;
   }
}

bool
mm_lower_res_indices(nir_shader *nir)
{
   bool progress = false;
   NIR_PASS(progress, nir, nir_shader_instructions_pass, lower_res_index, nir_metadata_control_flow, NULL);
   return progress;
}

/* ---- a compiled function ---------------------------------------------------------------------------------------- */

static enum mali_flush_to_zero_mode
mm_ftz_mode(const struct pan_shader_info *info)
{
   /* panfrost_ftz_mode() */
   if (info->ftz_fp32)
      return info->ftz_fp16 ? MALI_FLUSH_TO_ZERO_MODE_ALWAYS : MALI_FLUSH_TO_ZERO_MODE_DX11;
   return MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
}

void
mm_pack_program(void *out, const struct pan_shader_info *info, uint64_t code)
{
   pan_cast_and_pack(out, SHADER_PROGRAM, cfg) {
      cfg.stage = pan_shader_stage(info);
      if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT) {
         cfg.fragment_coverage_bitmask_type = MALI_COVERAGE_BITMASK_TYPE_GL;
         cfg.requires_helper_threads = info->contains_barrier;
      }
      cfg.register_allocation = pan_register_allocation(info->work_reg_count);
      cfg.binary = code;
      cfg.preload.r48_r63 = info->preload >> 48;
      cfg.flush_to_zero_mode = mm_ftz_mode(info);
   }
}

/* The device's constants, once: pipelines are made on several threads, and one that loses the race leaves 64 bytes */
static bool
mm_device_constants(struct mm_device *dev)
{
   if (__atomic_load_n(&dev->constants, __ATOMIC_ACQUIRE))
      return true;
   struct pan_ptr t = pan_pool_alloc_aligned(&dev->state.base, 32 + pan_size(SAMPLER), 32);
   if (!t.cpu)
      return false;
   memset(t.cpu, 0, 32);
   pan_cast_and_pack((char *)t.cpu + 32, SAMPLER, cfg) {
      cfg.seamless_cube_map = false;
      cfg.normalized_coordinates = false;
      cfg.clamp_integer_array_indices = false;
      cfg.minify_nearest = cfg.magnify_nearest = true;
   }
   uint64_t none = 0;
   __atomic_compare_exchange_n(&dev->constants, &none, t.gpu, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
   return true;
}

/* The SHADER_PROGRAMs of a vertex function, in this order (Gallium's, pan_cmdstream.c): */
enum { MM_VS_POINTS, MM_VS_OTHER, MM_VS_VARYINGS, MM_VS_PROGRAMS };

bool
mm_shader_state(struct mm_device *dev, struct mm_shader *sh)
{
   const struct pan_shader_info *info = &sh->info;
   const bool vertex = info->stage == MESA_SHADER_VERTEX;
   struct pan_ptr t = pan_pool_alloc_desc_array(&dev->state.base, vertex ? MM_VS_PROGRAMS : 1, SHADER_PROGRAM);
   if (!t.cpu || !mm_device_constants(dev))
      return false;
   sh->program = t.gpu;
   if (!vertex) {
      mm_pack_program(t.cpu, info, sh->code);
      return true;
   }
   struct mali_shader_program_packed *program = t.cpu;
   /* the position's half, with the point size and without (the compiler gives a second copy of the code that leaves its
    * store out: a point size written for a triangle would be read as an extended position) */
   for (unsigned i = MM_VS_POINTS; i <= MM_VS_OTHER; i++) {
      pan_pack(&program[i], SHADER_PROGRAM, cfg) {
         cfg.stage = MALI_SHADER_STAGE_VERTEX;
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
         cfg.register_allocation = pan_register_allocation(info->work_reg_count);
         cfg.binary = sh->code + (i == MM_VS_OTHER ? info->vs.no_psiz_offset : 0);
         cfg.preload.r48_r63 = info->preload >> 48;
         cfg.flush_to_zero_mode = mm_ftz_mode(info);
      }
   }
   memset(&program[MM_VS_VARYINGS], 0, sizeof(program[0]));
   if (info->vs.secondary_enable) {
      pan_pack(&program[MM_VS_VARYINGS], SHADER_PROGRAM, cfg) {
         cfg.stage = MALI_SHADER_STAGE_VERTEX;
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_FULL;
         cfg.register_allocation = pan_register_allocation(info->vs.secondary_work_reg_count);
         cfg.binary = sh->code + info->vs.secondary_offset;
         cfg.preload.r48_r63 = info->vs.secondary_preload >> 48;
         cfg.flush_to_zero_mode = mm_ftz_mode(info);
      }
   }
   return true;
}

/* ---- a pipeline ------------------------------------------------------------------------------------------------- */

/* panfrost_emit_depth_stencil() */
static void
mm_pack_zs(void *out, const struct mm_pipeline *p, const struct mm_zs_resolved *r, const struct mm_draw_zs *zs)
{
   const struct pan_shader_info *fs = &p->fs.info;
   pan_cast_and_pack(out, DEPTH_STENCIL, cfg) {
      cfg.front_compare_function = r->front.compare;
      cfg.front_stencil_fail = r->front.stencil_fail;
      cfg.front_depth_fail = r->front.depth_fail;
      cfg.front_depth_pass = r->front.depth_pass;
      cfg.back_compare_function = r->back.compare;
      cfg.back_stencil_fail = r->back.stencil_fail;
      cfg.back_depth_fail = r->back.depth_fail;
      cfg.back_depth_pass = r->back.depth_pass;
      cfg.stencil_test_enable = r->stencil;
      cfg.stencil_from_shader = fs->fs.writes_stencil;
      cfg.front_write_mask = r->front.write_mask;
      cfg.back_write_mask = r->back.write_mask;
      cfg.front_value_mask = r->front.read_mask;
      cfg.back_value_mask = r->back.read_mask;
      cfg.front_reference_value = r->front.reference;
      cfg.back_reference_value = r->back.reference;
      /* Metal's default depthClipMode, clip: what is outside [0, 1] is not drawn */
      cfg.depth_cull_enable = true;
      cfg.depth_clamp_mode = MALI_DEPTH_CLAMP_MODE_0_1;
      cfg.depth_source = pan_depth_source(fs);
      cfg.depth_write_enable = r->depth_write;
      cfg.depth_function = r->depth_function;
      if (r->bias) {
         /* setDepthBias:slopeScale:clamp:. The unit is one step of the buffer, a fixed-point one's too, unlike v6's
          * (measured: 8 is 8 steps of a Depth16Unorm; Gallium doubles it on every generation) */
         cfg.depth_bias_enable = true;
         cfg.depth_units = zs->bias;
         cfg.depth_factor = zs->slope_scale;
         cfg.depth_bias_clamp = zs->bias_clamp;
      }
   }
}

static bool
mm_pack_blends(struct mm_pipeline *p)
{
   const struct pan_shader_info *fs = &p->fs.info;
   struct pan_ptr t = pan_pool_alloc_desc_array(&p->dev->state.base, p->rt_count, BLEND);
   if (!t.cpu)
      return false;
   p->blends = t.gpu;
   p->fs_required = fs->fs.sidefx || fs->writes_global || fs->fs.writes_depth || fs->fs.writes_stencil || p->alpha_to_coverage;
   /* a function that reads its target ([[color(n)]]: glass, blend filters) needs what is under it, whatever its alpha */
   p->overdraw_alpha0 = p->overdraw_alpha1 = !fs->fs.outputs_read;
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      const struct mm_blend_state *b = &p->blend[rt];
      const enum pipe_format format = p->rt_formats[rt];
      const bool writes = format != PIPE_FORMAT_NONE && ((fs->outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1);
      const bool on = writes && b->color_mask != 0;
      if (writes)
         p->rt_mask |= BITFIELD_BIT(rt);
      if (format != PIPE_FORMAT_NONE && !on)
         p->overdraw_alpha1 = false; /* (what is under it stays in this one: mm_pipeline_hides) */
      if (on) {
         /* panfrost_overdraw_alpha(): alpha 0 leaves every target as it was, alpha 1 hides it. The second is what a
          * screen of layers is made of: an opaque window under a blended pipeline is not shaded where it is covered. */
         const bool whole = b->opaque && b->color_mask == 0xf;
         p->fs_required = true;
         p->overdraw_alpha0 &= !b->opaque && !p->blend_shader[rt] && b->alpha_zero_nop;
         p->overdraw_alpha1 &= !p->blend_shader[rt] && (whole || b->alpha_one_store);
      }
      struct mali_blend_equation_packed eqp;
      memcpy(&eqp, &b->equation, sizeof(eqp));
      pan_unpack(&eqp, BLEND_EQUATION, eq);
      pan_pack(&((struct mali_blend_packed *)t.cpu)[rt], BLEND, cfg) {
         if (format == PIPE_FORMAT_NONE) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
            /* read by nothing while the unit is off; a decode of the record is clean */
            cfg.equation.rgb.a = cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
            cfg.equation.rgb.b = cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
            cfg.equation.rgb.c = cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
            continue;
         }
         cfg.srgb = util_format_is_srgb(format);
         cfg.load_destination = on && b->load_destination;
         cfg.round_to_fb_precision = true;
         cfg.enable = on;
         if (on && p->blend_shader[rt]) {
            p->has_blend_shader = true;
            cfg.internal.mode = MALI_BLEND_MODE_SHADER;
            cfg.internal.shader.pc = (uint32_t)p->blend_shader[rt];
            continue;
         }
         cfg.equation = eq;
         cfg.internal.mode = !on         ? MALI_BLEND_MODE_OFF
                             : b->opaque ? MALI_BLEND_MODE_OPAQUE
                                         : MALI_BLEND_MODE_FIXED_FUNCTION;
         cfg.internal.fixed_function.num_comps = 4;
         cfg.internal.fixed_function.rt = rt;
         uint32_t memory = GENX(pan_dithered_format_from_pipe_format)(format, false);
         /* Mesa gives R5G6B5 the order RGB1 from Valhall on, and the G77 then blends with a source alpha of 0 (measured:
          * SourceAlpha over a B5G6R5Unorm target drew nothing). In the order RGBA, v6's, the function's alpha counts. */
         if ((memory & 0xfff) == MALI_RGB_COMPONENT_ORDER_RGB1)
            memory = (memory & ~0xfffu) | MALI_RGB_COMPONENT_ORDER_RGBA;
         cfg.internal.fixed_function.conversion.memory_format = memory;
      }
   }
   return true;
}

/* The vertex function's attributes (panfrost_pack_attribute). The buffers have a table of their own, so these do not
 * change from draw to draw. An attribute the vertex descriptor leaves out reads zeros, as Metal's. */
static bool
mm_pack_attributes(struct mm_pipeline *p)
{
   p->nr_attributes = p->vs.info.attribute_count;
   if (!p->nr_attributes)
      return true;
   struct pan_ptr t = pan_pool_alloc_desc_array(&p->dev->state.base, p->nr_attributes, ATTRIBUTE);
   if (!t.cpu)
      return false;
   p->attributes = t.gpu;
   for (unsigned i = 0; i < p->nr_attributes; i++) {
      const struct mm_vertex_attribute *a = i < p->attribute_count && p->attrs[i].format ? &p->attrs[i] : NULL;
      pan_pack(&((struct mali_attribute_packed *)t.cpu)[i], ATTRIBUTE, cfg) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
         cfg.table = MM_TABLE_ATTRIBUTE_BUFFER;
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset_enable = true;
         cfg.format = GENX(pan_format_from_pipe_format)(a ? mm_vertex_pipe_format(a->format)
                                                          : PIPE_FORMAT_R32G32B32A32_FLOAT)->hw;
         cfg.buffer_index = a ? a->buffer : MM_ZERO_VERTEX_BUFFER(p);
         cfg.offset = a ? a->offset : 0;
         cfg.stride = a ? p->buffer_stride[a->buffer] : 0;
      }
   }
   return true;
}

/* The varyings the fragment function reads past the 256 bytes LD_VAR_BUF reaches (pan_ld_var_buf_off_size): those it
 * reads with LD_VAR, by an attribute record (Gallium's panfrost_emit_varying_descs for a VERTEX_PACKET). */
static bool
mm_pack_far_varyings(struct mm_pipeline *p)
{
   if (!p->fs.info.bifrost.uses_ld_var)
      return true;
   const struct pan_varying_layout *vs = &p->vs_layout, *fs = &p->fs.info.varyings.formats;
   struct pan_ptr t = pan_pool_alloc_desc_array(&p->dev->state.base, MAX2(fs->count, 1), ATTRIBUTE);
   if (!t.cpu)
      return false;
   memset(t.cpu, 0, MAX2(fs->count, 1) * pan_size(ATTRIBUTE));
   p->far_varyings = t.gpu;
   for (unsigned i = 0; i < fs->count; i++) {
      const struct pan_varying_slot *f = pan_varying_layout_slot_at(fs, i);
      const struct pan_varying_slot *v = f ? pan_varying_layout_find_slot(vs, f->location) : NULL;
      if (!v || v->section != PAN_VARYING_SECTION_GENERIC)
         continue;
      const nir_alu_type base = nir_alu_type_get_base_type(f->alu_type);
      const nir_alu_type bits = nir_alu_type_get_type_size(v->alu_type);
      pan_pack(&((struct mali_attribute_packed *)t.cpu)[i], ATTRIBUTE, cfg) {
         cfg.attribute_type = MALI_ATTRIBUTE_TYPE_VERTEX_PACKET;
         cfg.offset_enable = false;
         cfg.format = GENX(pan_format_from_pipe_format)(pan_varying_format(base | bits, v->ncomps))->hw;
         cfg.table = 61; /* the hardware's own: the tiler's vertices */
         cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
         cfg.offset = 1024 + v->offset;
         cfg.buffer_index = 0;
         cfg.attribute_stride = vs->generic_size_B;
         cfg.packet_stride = vs->generic_size_B + 16;
      }
   }
   return true;
}

bool
mm_pipeline_state(struct mm_pipeline *p)
{
   const struct pan_varying_layout *fs = &p->fs.info.varyings.formats;
   for (unsigned i = 0; i < fs->count; i++) {
      const struct pan_varying_slot *slot = pan_varying_layout_slot_at(fs, i);
      if (slot && slot->location != VARYING_SLOT_POS && !pan_varying_layout_find_slot(&p->vs_layout, slot->location)) {
         mm_set_error("mali-metal: the fragment function reads varying %u, which the vertex function does not write",
                      (unsigned)slot->location);
         return false;
      }
   }
   struct pan_ptr zs = pan_pool_alloc_desc(&p->dev->state.base, DEPTH_STENCIL);
   if (!zs.cpu)
      return false;
   struct mm_zs_resolved none;
   mm_zs_resolve(NULL, false, false, &none);
   mm_pack_zs(zs.cpu, p, &none, NULL);
   p->zs_none = zs.gpu;
   p->can_kill = mm_pipeline_hides(p);
   p->earlyzs = pan_earlyzs_analyze(&p->fs.info, PAN_ARCH);
   return mm_pack_blends(p) && mm_pack_attributes(p) && mm_pack_far_varyings(p);
}

/* ---- a stage's tables ------------------------------------------------------------------------------------------- */

void
mm_pack_ubo(void *table, unsigned index, uint64_t gpu, uint32_t size)
{
   pan_pack(&((struct mali_buffer_packed *)table)[index], BUFFER, cfg) {
      cfg.address = gpu;
      cfg.size = ALIGN_POT(size, 16); /* whole vec4s, as v6's: the compiler may load one across the end */
   }
}

/* panfrost_emit_resources(): an array of RESOURCE, its count in the pointer's low bits */
uint64_t
mm_resources(struct mm_pass *pass, const struct mm_table_ref t[MM_TABLES])
{
   struct pan_ptr r = pan_pool_alloc_aligned(&pass->pool.base, MM_RESOURCES * pan_size(RESOURCE), 64);
   if (!r.cpu)
      return 0;
   struct mali_resource_packed *out = r.cpu;
   for (unsigned i = 0; i < MM_RESOURCES; i++) {
      if (i >= MM_TABLES || !t[i].count) {
         memset(&out[i], 0, sizeof(out[i]));
         continue;
      }
      pan_pack(&out[i], RESOURCE, cfg) {
         cfg.address = t[i].gpu;
         cfg.size = (uint64_t)t[i].count * MM_DESCRIPTOR_SIZE;
      }
   }
   return r.gpu | MM_RESOURCES;
}

/* The tables of one stage of a draw, or of a kernel */
static uint64_t
mm_stage_resources(struct mm_pass *pass, const struct pan_shader_info *info, uint64_t ubos, uint64_t textures,
                   uint64_t samplers, struct mm_table_ref attributes, struct mm_table_ref buffers,
                   struct mm_table_ref images)
{
   const struct mm_table_ref t[MM_TABLES] = {
      [MM_TABLE_UBO] = {ubos, ubos ? info->ubo_count : 0},
      [MM_TABLE_ATTRIBUTE] = attributes,
      [MM_TABLE_ATTRIBUTE_BUFFER] = buffers,
      /* a fetch names sampler 0 whether the function has one or not */
      [MM_TABLE_SAMPLER] = info->sampler_count  ? (struct mm_table_ref){samplers, info->sampler_count}
                           : info->texture_count ? (struct mm_table_ref){pass->dev->constants + 32, 1}
                                                 : (struct mm_table_ref){0},
      [MM_TABLE_TEXTURE] = {textures, textures ? info->texture_count : 0},
      [MM_TABLE_IMAGE] = images,
   };
   return mm_resources(pass, t);
}

static void
mm_shader_env(struct MALI_SHADER_ENVIRONMENT *env, const struct mm_pass *pass, const struct pan_shader_info *info,
              uint64_t resources, uint64_t program, uint64_t push)
{
   env->resources = resources;
   env->shader = program;
   env->thread_storage = pass->tls.gpu;
   env->fau = push;
   env->fau_count = push ? DIV_ROUND_UP(info->fau.count, 2) : 0;
}

/* ---- a draw ----------------------------------------------------------------------------------------------------- */

/* The draw's DEPTH_STENCIL: the pipeline's own without a depth or stencil attachment, the last one of the pass again
 * when nothing of it changed. */
static uint64_t
mm_draw_zs_record(struct mm_pass *pass, const struct mm_draw_state *s, const struct mm_zs_resolved *r)
{
   const struct mm_pipeline *p = s->p;
   if (!pass->z_image && !pass->s_image)
      return p->zs_none;
   if (pass->zs_last_rsd && !memcmp(&pass->zs_last, &s->d->zs, sizeof(s->d->zs)) &&
       (pass->zs_last_pipeline == p ||
        (pass->zs_last_pipeline->fs.info.fs.writes_depth == p->fs.info.fs.writes_depth &&
         pass->zs_last_pipeline->fs.info.fs.writes_stencil == p->fs.info.fs.writes_stencil)))
      return pass->zs_last_rsd;
   struct pan_ptr t = pan_pool_alloc_desc(&pass->pool.base, DEPTH_STENCIL);
   if (!t.cpu)
      return 0;
   mm_pack_zs(t.cpu, p, r, &s->d->zs);
   pass->zs_last_rsd = t.gpu;
   pass->zs_last_pipeline = p;
   memset(&pass->zs_last, 0, sizeof(pass->zs_last)); /* its padding too: compared whole */
   pass->zs_last = s->d->zs;
   pass->zs_states++;
   return t.gpu;
}

/* The vertex buffers' table, and the zeros of an attribute without one */
static struct mm_table_ref
mm_vertex_buffers(struct mm_pass *pass, const struct mm_draw_state *s)
{
   const struct mm_pipeline *p = s->p;
   struct mm_table_ref t = {0};
   if (!p->nr_attributes)
      return t;
   struct pan_ptr b = pan_pool_alloc_desc_array(&pass->pool.base, p->attribute_buffer_count + 1, BUFFER);
   if (!b.cpu)
      return t;
   struct mali_buffer_packed *out = b.cpu;
   for (unsigned i = 0; i < p->attribute_buffer_count; i++) {
      pan_pack(&out[i], BUFFER, cfg) {
         cfg.address = s->d->vertex_buffers[i];
         cfg.size = s->d->vertex_buffer_size[i];
      }
   }
   pan_pack(&out[MM_ZERO_VERTEX_BUFFER(p)], BUFFER, cfg) {
      cfg.address = pass->dev->constants;
      cfg.size = 16;
   }
   return (struct mm_table_ref){b.gpu, p->attribute_buffer_count + 1};
}

bool mm_relaxed_draws = true; /* off: the tests' twin */

/* jm_launch_draw() with jm_emit_malloc_vertex_job(), jm_emit_primitive() and jm_emit_tiler_draw() */
bool
mm_draw_jobs(struct mm_pass *pass, const struct mm_draw_state *s)
{
   const struct mm_draw *d = s->d;
   const struct mm_pipeline *p = s->p;
   const struct pan_shader_info *vs = &p->vs.info, *fs = &p->fs.info;
   const bool points = d->primitive == MM_PRIM_POINT;
   const bool lines = d->primitive == MM_PRIM_LINE || d->primitive == MM_PRIM_LINE_STRIP;
   const bool psiz = points && vs->vs.writes_point_size;
   const bool varyings = vs->vs.secondary_enable && p->fs_required;
   const struct mm_table_ref none = {0};

   struct mm_zs_resolved zs;
   mm_zs_resolve(&d->zs, pass->z_image != NULL, pass->s_image != NULL, &zs);
   const uint64_t zs_record = mm_draw_zs_record(pass, s, &zs);

   struct pan_ptr job = pan_pool_alloc_desc(&pass->pool.base, MALLOC_VERTEX_JOB);
   const struct mm_table_ref buffers = mm_vertex_buffers(pass, s);
   const uint64_t vs_resources =
      mm_stage_resources(pass, vs, s->ubos[0], s->textures[0], s->samplers[0],
                         (struct mm_table_ref){p->attributes, p->nr_attributes}, buffers, none);
   const uint64_t fs_resources =
      !p->fs_required ? 0
                      : mm_stage_resources(pass, fs, s->ubos[1], s->textures[1], s->samplers[1],
                                           (struct mm_table_ref){p->far_varyings, p->far_varyings ? fs->varyings.formats.count : 0},
                                           none, none);
   if (!zs_record || !job.cpu || !vs_resources || (p->fs_required && !fs_resources) || (p->nr_attributes && !buffers.gpu))
      return false;

   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, PRIMITIVE, cfg) {
      cfg.draw_mode = s->mode;
      if (psiz)
         cfg.point_size_array_format = MALI_POINT_SIZE_ARRAY_FORMAT_FP16;
      /* the first vertex is the one a flat varying is of (TILER_CONTEXT.first_provoking_vertex) */
      cfg.allow_rotating_primitives = !lines && !fs->bifrost.uses_flat_shading;
      cfg.low_depth_cull = true;
      cfg.high_depth_cull = true;
      cfg.secondary_shader = varyings;
      cfg.index_count = d->vertex_count;
      if (d->index_size) {
         cfg.index_type = d->index_size == 4 ? MALI_INDEX_TYPE_UINT32 : MALI_INDEX_TYPE_UINT16;
         cfg.base_vertex_offset = d->base_vertex;
         cfg.primitive_restart = d->primitive == MM_PRIM_LINE_STRIP || d->primitive == MM_PRIM_TRIANGLE_STRIP;
      } else {
         cfg.index_type = MALI_INDEX_TYPE_NONE;
         cfg.base_vertex_offset = d->vertex_start;
      }
   }
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, INSTANCE_COUNT, cfg)
      cfg.count = s->instances;
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, ALLOCATION, cfg) {
      /* 16 bytes of position, then the varyings; a draw with none still says 16 (the hardware's requirement) */
      const unsigned size = varyings ? p->vs_layout.generic_size_B : 0;
      cfg.vertex_packet_stride = size + 16;
      cfg.vertex_attribute_stride = size;
   }
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, TILER, cfg)
      cfg.address = pass->tiler_ctx_desc.gpu;
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, SCISSOR, cfg) {
      cfg.scissor_minimum_x = s->minx;
      cfg.scissor_minimum_y = s->miny;
      cfg.scissor_maximum_x = s->maxx;
      cfg.scissor_maximum_y = s->maxy;
   }
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, PRIMITIVE_SIZE, cfg) {
      /* a point's size is in its vertex; a line is one pixel wide, and so is a point without a size */
      if (psiz)
         cfg.size_array = 0;
      else
         cfg.fixed_sized = 1.0f;
   }
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, INDICES, cfg)
      cfg.address = d->index_size ? d->index_gpu : 0;

   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, DRAW, cfg) {
      const bool msaa = p->sample_count > 1;
      /* Metal's winding is the one seen in the target; points and lines have no faces, and the hardware would cull
       * them all the same */
      cfg.flags_0.cull_front_face = d->cull_front && !lines && !points;
      cfg.flags_0.cull_back_face = d->cull_back && !lines && !points;
      cfg.flags_0.front_face_ccw = d->front_ccw;
      cfg.flags_0.multisample_enable = msaa;
      cfg.flags_0.aligned_line_ends = true;
      cfg.flags_1.sample_mask = 0xFFFF;
      cfg.vertex_array.packet = true;
      cfg.minimum_z = s->minz;
      cfg.maximum_z = s->maxz;
      cfg.depth_stencil = zs_record;
      if (!p->fs_required) {
         /* depth or stencil only: no function runs for a pixel */
         cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.flags_0.allow_forward_pixel_to_kill = true;
         cfg.flags_0.allow_forward_pixel_to_be_killed = true;
         cfg.flags_0.overdraw_alpha0 = true;
         cfg.flags_0.overdraw_alpha1 = true;
         continue;
      }
      const struct pan_earlyzs_state early = pan_earlyzs_get(p->earlyzs, zs.depth_write || zs.writes_s, p->alpha_to_coverage,
                                                             zs.always_passes, PAN_EARLYZS_ZS_TILEBUF_NOT_READ);
      cfg.flags_0.pixel_kill_operation = early.kill;
      cfg.flags_0.zs_update_operation = early.update;
      cfg.flags_0.allow_forward_pixel_to_kill = p->can_kill && !(mm_off & MM_OFF_KILL);
      cfg.flags_0.allow_forward_pixel_to_be_killed = !fs->writes_global && !(mm_off & MM_OFF_KILLED);
      cfg.flags_0.overdraw_alpha0 = p->overdraw_alpha0 && !(mm_off & MM_OFF_ALPHA0);
      cfg.flags_0.overdraw_alpha1 = p->overdraw_alpha1 && !(mm_off & MM_OFF_ALPHA1);
      /* a blend shader writes the sample it runs for */
      cfg.flags_0.evaluate_per_sample = msaa && (p->has_blend_shader || fs->fs.sample_shading);
      cfg.flags_0.shader_modifies_coverage = fs->fs.writes_coverage || fs->fs.can_discard || p->alpha_to_coverage;
      cfg.flags_0.alpha_to_coverage = p->alpha_to_coverage;
      cfg.flags_1.render_target_mask = p->rt_mask;
      cfg.blend = p->blends;
      cfg.blend_count = p->rt_count;
      mm_shader_env(&cfg.shader, pass, fs, fs_resources, p->fs.program, s->push[1]);
   }
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, POSITION, cfg)
      mm_shader_env(&cfg, pass, vs, vs_resources, p->vs.program + (points ? MM_VS_POINTS : MM_VS_OTHER) * pan_size(SHADER_PROGRAM),
                    s->push[0]);
   pan_section_pack(job.cpu, MALLOC_VERTEX_JOB, VARYING, cfg) {
      if (varyings)
         mm_shader_env(&cfg, pass, vs, vs_resources, p->vs.program + MM_VS_VARYINGS * pan_size(SHADER_PROGRAM), s->push[0]);
   }

   pan_jc_add_job(&pass->vtc_jc, MALI_JOB_TYPE_MALLOC_VERTEX, false, false, 0, 0, &job, false);
   /* Each draw depends on the one before it, relaxed (job header, relax_dependency_2): the G77 then starts its vertices
    * while the last one's are under way, and 673 draws take 0.6 ms in place of 2.3 at 800 MHz. The tiler keeps the draws'
    * order all the same (mmtest pictures order: 720 overlapping draws, dear and cheap ones mixed). */
   if (mm_relaxed_draws && !(mm_off & MM_OFF_RELAXED))
      ((uint32_t *)job.cpu)[4] |= 1u << 15;
   mm_pass_note_draw(pass, s, job.gpu, job.gpu, 0, 1);
   return true;
}

/* ---- a kernel's dispatch ---------------------------------------------------------------------------------------- */

/* jm_launch_grid() */
bool
mm_dispatch_job(struct mm_pass *pass, const struct mm_dispatch_state *s, struct pan_ptr *out)
{
   const struct pan_shader_info *info = &s->k->cs.info;
   const struct mm_table_ref none = {0};
   struct pan_ptr job = pan_pool_alloc_desc(&pass->pool.base, COMPUTE_JOB);
   const uint64_t resources = mm_stage_resources(pass, info, s->ubos, s->textures, s->samplers, none, none,
                                                 (struct mm_table_ref){s->images, s->image_count});
   if (!job.cpu || !resources)
      return false;
   pan_section_pack(job.cpu, COMPUTE_JOB, PAYLOAD, cfg) {
      cfg.workgroup_size_x = s->group_size[0];
      cfg.workgroup_size_y = s->group_size[1];
      cfg.workgroup_size_z = s->group_size[2];
      cfg.workgroup_count_x = s->groups[0];
      cfg.workgroup_count_y = s->groups[1];
      cfg.workgroup_count_z = s->groups[2];
      cfg.allow_merging_workgroups = info->cs.allow_merging_workgroups;
      cfg.task_increment = 1;
      cfg.task_axis = MALI_TASK_AXIS_Z;
      mm_shader_env(&cfg.compute, pass, info, resources, s->k->cs.program, s->push);
      cfg.compute.thread_storage = s->thread_storage;
   }
   *out = job;
   return true;
}
