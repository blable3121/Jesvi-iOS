/* SPDX-License-Identifier: MIT */
/*
 * Shaders for M0: the two programs a textured draw needs, written with nir_builder and compiled by Mesa's Bifrost
 * compiler in this process, through the pipeline Mesa 26.2.6 asks every driver to follow (pan_compiler.h:
 * preprocess, postprocess, sysvals, compile). M0.5 puts the AIR front end (tools/mesa/air) in front of the same
 * pipeline; what comes out of it is the same struct mm_shader.
 *
 * The vertex shader's viewport transform is lowered by the compiler (bifrost_nir.c, nir_lower_viewport_transform);
 * the scale and offset it asks for become push uniforms at FAU words 0..2 and 4..6, filled per draw from
 * MTLViewport (as PanVK's graphics sysvals do).
 */
#include <string.h>

#include "mm_private.h"
#include "mmt_tables.h"

#include "compiler/nir/nir_builder.h"
#include "lib/pan_format.h"
#include "lib/pan_shader.h"
#include "util/format/u_format.h"
#include "util/u_dynarray.h"

/* A Metal pixel format the encoder takes as a linear image or a colour target: mali-metal/tables' uncompressed,
 * one-plane colour formats (compressed, planar, depth/stencil and the XR formats held as RGBA16F come later). */
enum pipe_format
mm_pipe_format(uint64_t mtl_format)
{
   struct mmt_pixel_format_info fi;
   if (mtl_format > UINT32_MAX || !mmt_pixel_format((uint32_t)mtl_format, &fi) || !fi.supported ||
       fi.block_w != 1 || fi.block_h != 1 || fi.planes != 1 || fi.held_as_rgba16f || fi.depth_stencil)
      return PIPE_FORMAT_NONE;
   return (enum pipe_format)fi.pipe_format;
}

/* A Metal pixel format the encoder takes as a sampled texture: the formats above, and the 2D ASTC ones (Metal's 186-236:
 * LDR, sRGB and HDR, every block size) -- Bifrost v6 samples them as Mesa's pan_format v6 table says (ASTC 2D LDR or
 * HDR, the block size in the surface pointer's low bits, pan_texture's astc_compression_tag). Never a render target. */
/* MM_DEPTH=1: the depth and stencil formats an attachment (and a sampled texture) takes, each one plane: Depth16Unorm
 * and Depth32Float (Bifrost v6's Z16 and Z32F, pan_format's v6 table), Stencil8 (S8). Not Depth24Unorm_Stencil8 (not
 * an iOS format: the capability query says no). Depth32Float_Stencil8 is not one format here: objects.c makes it of a
 * Depth32Float and a Stencil8 texture (mo_texture_new_d32s8), Panfrost's separate stencil. */
unsigned
mm_zs_format_kind(uint64_t mtl_format)
{
   return mtl_format == 250 || mtl_format == 252 ? 1 : mtl_format == 253 ? 2 : 0;
}

enum pipe_format
mm_zs_pipe_format(uint64_t mtl_format)
{
   struct mmt_pixel_format_info fi;
   if (!mm_switch_depth() || !mm_zs_format_kind(mtl_format) || !mmt_pixel_format((uint32_t)mtl_format, &fi) ||
       !fi.supported || !fi.depth_stencil || fi.planes != 1 || fi.block_w != 1 || fi.block_h != 1)
      return PIPE_FORMAT_NONE;
   const enum pipe_format pf = (enum pipe_format)fi.pipe_format;
   /* what the tables say and what the encoder packs must be one of these three, each with a hardware format */
   if ((pf != PIPE_FORMAT_Z16_UNORM && pf != PIPE_FORMAT_Z32_FLOAT && pf != PIPE_FORMAT_S8_UINT) ||
       !GENX(pan_format_from_pipe_format)(pf)->hw)
      return PIPE_FORMAT_NONE;
   return pf;
}

enum pipe_format
mm_texture_pipe_format(uint64_t mtl_format)
{
   const enum pipe_format pf = mm_pipe_format(mtl_format);
   if (pf != PIPE_FORMAT_NONE)
      return pf;
   const enum pipe_format zs = mm_zs_pipe_format(mtl_format);
   if (zs != PIPE_FORMAT_NONE)
      return zs;
   struct mmt_pixel_format_info fi;
   if (mtl_format > UINT32_MAX || !mmt_pixel_format((uint32_t)mtl_format, &fi) || !fi.supported || !fi.texturable ||
       fi.planes != 1 || fi.depth_stencil || fi.held_as_rgba16f)
      return PIPE_FORMAT_NONE;
   const struct util_format_description *d = util_format_description((enum pipe_format)fi.pipe_format);
   if (!d || d->layout != UTIL_FORMAT_LAYOUT_ASTC || d->block.depth != 1 || d->block.width != fi.block_w ||
       d->block.height != fi.block_h || d->block.bits / 8 != fi.bytes_per_block ||
       !GENX(pan_format_from_pipe_format)((enum pipe_format)fi.pipe_format)->hw)
      return PIPE_FORMAT_NONE;
   return (enum pipe_format)fi.pipe_format;
}

bool
mm_image_compressed_format(uint64_t mtl_format)
{
   return mm_pipe_format(mtl_format) == PIPE_FORMAT_NONE && mm_texture_pipe_format(mtl_format) != PIPE_FORMAT_NONE;
}

enum pipe_format
mm_vertex_pipe_format(uint32_t mtl_vertex_format)
{
   /* MTLVertexFormat's values (the SDK's public enum) and the Gallium format a Vulkan driver gives the same layout --
    * PanVK packs an attribute as GENX(pan_format_from_pipe_format)(vk_format_to_pipe_format(f))->hw, and so does the
    * encoder. QuartzCore's vertices are Float2/Float4 positions and coordinates and Half4 colours (N5's replay). */
   static const enum pipe_format formats[] = {
      [1] = PIPE_FORMAT_R8G8_UINT,           /* UChar2 */
      [2] = PIPE_FORMAT_R8G8B8_UINT,         /* UChar3 */
      [3] = PIPE_FORMAT_R8G8B8A8_UINT,       /* UChar4 */
      [4] = PIPE_FORMAT_R8G8_SINT,           /* Char2 */
      [5] = PIPE_FORMAT_R8G8B8_SINT,         /* Char3 */
      [6] = PIPE_FORMAT_R8G8B8A8_SINT,       /* Char4 */
      [7] = PIPE_FORMAT_R8G8_UNORM,          /* UChar2Normalized */
      [8] = PIPE_FORMAT_R8G8B8_UNORM,        /* UChar3Normalized */
      [9] = PIPE_FORMAT_R8G8B8A8_UNORM,      /* UChar4Normalized */
      [10] = PIPE_FORMAT_R8G8_SNORM,         /* Char2Normalized */
      [11] = PIPE_FORMAT_R8G8B8_SNORM,       /* Char3Normalized */
      [12] = PIPE_FORMAT_R8G8B8A8_SNORM,     /* Char4Normalized */
      [13] = PIPE_FORMAT_R16G16_UINT,        /* UShort2 */
      [14] = PIPE_FORMAT_R16G16B16_UINT,     /* UShort3 */
      [15] = PIPE_FORMAT_R16G16B16A16_UINT,  /* UShort4 */
      [16] = PIPE_FORMAT_R16G16_SINT,        /* Short2 */
      [17] = PIPE_FORMAT_R16G16B16_SINT,     /* Short3 */
      [18] = PIPE_FORMAT_R16G16B16A16_SINT,  /* Short4 */
      [19] = PIPE_FORMAT_R16G16_UNORM,       /* UShort2Normalized */
      [20] = PIPE_FORMAT_R16G16B16_UNORM,    /* UShort3Normalized */
      [21] = PIPE_FORMAT_R16G16B16A16_UNORM, /* UShort4Normalized */
      [22] = PIPE_FORMAT_R16G16_SNORM,       /* Short2Normalized */
      [23] = PIPE_FORMAT_R16G16B16_SNORM,    /* Short3Normalized */
      [24] = PIPE_FORMAT_R16G16B16A16_SNORM, /* Short4Normalized */
      [25] = PIPE_FORMAT_R16G16_FLOAT,       /* Half2 */
      [26] = PIPE_FORMAT_R16G16B16_FLOAT,    /* Half3 */
      [27] = PIPE_FORMAT_R16G16B16A16_FLOAT, /* Half4 */
      [28] = PIPE_FORMAT_R32_FLOAT,          /* Float */
      [29] = PIPE_FORMAT_R32G32_FLOAT,       /* Float2 */
      [30] = PIPE_FORMAT_R32G32B32_FLOAT,    /* Float3 */
      [31] = PIPE_FORMAT_R32G32B32A32_FLOAT, /* Float4 */
      [32] = PIPE_FORMAT_R32_SINT,           /* Int */
      [33] = PIPE_FORMAT_R32G32_SINT,        /* Int2 */
      [34] = PIPE_FORMAT_R32G32B32_SINT,     /* Int3 */
      [35] = PIPE_FORMAT_R32G32B32A32_SINT,  /* Int4 */
      [36] = PIPE_FORMAT_R32_UINT,           /* UInt */
      [37] = PIPE_FORMAT_R32G32_UINT,        /* UInt2 */
      [38] = PIPE_FORMAT_R32G32B32_UINT,     /* UInt3 */
      [39] = PIPE_FORMAT_R32G32B32A32_UINT,  /* UInt4 */
      [40] = PIPE_FORMAT_R10G10B10A2_SNORM,  /* Int1010102Normalized */
      [41] = PIPE_FORMAT_R10G10B10A2_UNORM,  /* UInt1010102Normalized */
      [42] = PIPE_FORMAT_B8G8R8A8_UNORM,     /* UChar4Normalized_BGRA */
      [45] = PIPE_FORMAT_R8_UINT,            /* UChar */
      [46] = PIPE_FORMAT_R8_SINT,            /* Char */
      [47] = PIPE_FORMAT_R8_UNORM,           /* UCharNormalized */
      [48] = PIPE_FORMAT_R8_SNORM,           /* CharNormalized */
      [49] = PIPE_FORMAT_R16_UINT,           /* UShort */
      [50] = PIPE_FORMAT_R16_SINT,           /* Short */
      [51] = PIPE_FORMAT_R16_UNORM,          /* UShortNormalized */
      [52] = PIPE_FORMAT_R16_SNORM,          /* ShortNormalized */
      [53] = PIPE_FORMAT_R16_FLOAT,          /* Half */
   };
   if (mtl_vertex_format >= ARRAY_SIZE(formats) || formats[mtl_vertex_format] == PIPE_FORMAT_NONE)
      return PIPE_FORMAT_NONE;
   /* and only what Bifrost fetches as a vertex attribute (pan_format's VTX bind) */
   const struct pan_format *pf = GENX(pan_format_from_pipe_format)(formats[mtl_vertex_format]);
   if (!pf || !(pf->bind & PAN_BIND_VERTEX_BUFFER))
      return PIPE_FORMAT_NONE;
   return formats[mtl_vertex_format];
}

/* load_viewport_scale / load_viewport_offset -> push uniforms (the driver-reserved FAU range). */
static bool
lower_vs_sysvals(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   unsigned offset;

   if (intr->intrinsic == nir_intrinsic_load_viewport_scale)
      offset = 0;
   else if (intr->intrinsic == nir_intrinsic_load_viewport_offset)
      offset = 16;
   else
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *val = nir_load_push_constant(b, intr->def.num_components, intr->def.bit_size, nir_imm_int(b, offset));
   nir_def_replace(&intr->def, val);
   return true;
}

static nir_shader *
build_vs_pos_uv(const nir_shader_compiler_options *options)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "mm_vs_pos_uv");
   nir_def *pos = nir_load_input(&b, 2, 32, nir_imm_int(&b, 0), .base = 0, .dest_type = nir_type_float32,
                                 .io_semantics.location = VERT_ATTRIB_GENERIC0, .io_semantics.num_slots = 1);
   nir_def *uv = nir_load_input(&b, 2, 32, nir_imm_int(&b, 0), .base = 1, .dest_type = nir_type_float32,
                                .io_semantics.location = VERT_ATTRIB_GENERIC1, .io_semantics.num_slots = 1);
   nir_def *clip = nir_vec4(&b, nir_channel(&b, pos, 0), nir_channel(&b, pos, 1), nir_imm_float(&b, 0.0),
                            nir_imm_float(&b, 1.0));
   nir_store_output(&b, clip, nir_imm_int(&b, 0), .base = 0, .src_type = nir_type_float32,
                    .io_semantics.location = VARYING_SLOT_POS, .io_semantics.num_slots = 1, .write_mask = 0xf);
   nir_store_output(&b, uv, nir_imm_int(&b, 0), .base = 1, .src_type = nir_type_float32,
                    .io_semantics.location = VARYING_SLOT_VAR0, .io_semantics.num_slots = 1, .write_mask = 0x3);
   return b.shader;
}

static nir_shader *
build_fs_textured(const nir_shader_compiler_options *options)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "mm_fs_textured");
   nir_def *bary = nir_load_barycentric(&b, nir_intrinsic_load_barycentric_pixel, INTERP_MODE_SMOOTH);
   nir_def *uv = nir_load_interpolated_input(&b, 2, 32, bary, nir_imm_int(&b, 0), .base = 0,
                                             .dest_type = nir_type_float32,
                                             .io_semantics.location = VARYING_SLOT_VAR0, .io_semantics.num_slots = 1);
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
   tex->op = nir_texop_tex;
   tex->dest_type = nir_type_float32;
   tex->texture_index = 0;
   tex->sampler_index = 0;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_store_output(&b, &tex->def, nir_imm_int(&b, 0), .base = 0, .src_type = nir_type_float32,
                    .io_semantics.location = FRAG_RESULT_DATA0, .io_semantics.num_slots = 1, .write_mask = 0xf);
   BITSET_SET(b.shader->info.textures_used, 0);
   BITSET_SET(b.shader->info.samplers_used, 0);
   return b.shader;
}

static nir_shader *
build_fs_solid(const nir_shader_compiler_options *options, const float c[4])
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "mm_fs_solid");
   nir_store_output(&b, nir_imm_vec4(&b, c[0], c[1], c[2], c[3]), nir_imm_int(&b, 0), .base = 0,
                    .src_type = nir_type_float32, .io_semantics.location = FRAG_RESULT_DATA0,
                    .io_semantics.num_slots = 1, .write_mask = 0xf);
   return b.shader;
}

bool
mm_compile_builtin(struct mm_device *dev, enum mm_builtin_shader which, const struct pan_varying_layout *vs_layout,
                   struct pan_varying_layout *vs_layout_out, const float solid[4], struct mm_shader *out)
{
   const uint64_t gpu_id = dev->gpu->gpu_id;
   const unsigned arch = pan_arch(gpu_id);
   const mesa_shader_stage stage = which == MM_VS_POS_UV ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
   const nir_shader_compiler_options *options = pan_get_nir_shader_compiler_options(arch, stage, false);
   nir_shader *nir;

   switch (which) {
   case MM_VS_POS_UV:
      nir = build_vs_pos_uv(options);
      break;
   case MM_FS_TEXTURED:
      nir = build_fs_textured(options);
      break;
   case MM_FS_SOLID:
      nir = build_fs_solid(options, solid);
      break;
   case MM_FS_NOTHING:
      nir = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "mm_fs_nothing").shader;
      break;
   default:
      mm_set_error("mali-metal: no builtin shader %d", (int)which);
      return false;
   }

   return mm_compile_nir(dev, nir, vs_layout, vs_layout_out, out);
}

/* A built-in function's NIR (this file's, src/convert.c's) through the pipeline above: preprocess, postprocess,
 * compile, upload; freed here. */
bool
mm_compile_nir(struct mm_device *dev, nir_shader *nir, const struct pan_varying_layout *vs_layout,
               struct pan_varying_layout *vs_layout_out, struct mm_shader *out)
{
   const uint64_t gpu_id = dev->gpu->gpu_id;
   const mesa_shader_stage stage = nir->info.stage;
   memset(out, 0, sizeof(*out));
   out->const_ubo = -1;
   out->table_ubo = -1;
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .no_idvs = PAN_ARCH < 9, /* M0 draws are a VERTEX job + a TILER job, as Gallium's non-IDVS path */
   };

   pan_preprocess_nir(nir, gpu_id);
#if PAN_ARCH >= 9
   mm_lower_res_indices(nir);
#endif

   struct pan_varying_layout layout;
   if (stage == MESA_SHADER_VERTEX) {
      memset(&layout, 0, sizeof(layout));
      pan_varying_collect_formats(&layout, nir, gpu_id, false, false);
      pan_build_varying_layout_compact(&layout, nir, gpu_id);
      inputs.varying_layout = &layout;
      inputs.fau.reserved = MM_VS_FAU_WORDS;
      if (vs_layout_out)
         *vs_layout_out = layout;
   } else {
      inputs.varying_layout = vs_layout; /* linked: the FS reads what the VS laid out */
      inputs.fau.reserved = MM_FS_FAU_WORDS;
   }

   pan_postprocess_nir(nir, &inputs, &out->info);
   if (stage == MESA_SHADER_VERTEX)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vs_sysvals, nir_metadata_control_flow, NULL);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_shader_compile(nir, &inputs, &binary, &out->info);
   ralloc_free(nir);

   if (binary.size == 0) {
      util_dynarray_fini(&binary);
      mm_set_error("mali-metal: the Bifrost compiler gave no code");
      return false;
   }

   out->code = mm_code_upload(dev, binary.data, binary.size);
   out->code_size = binary.size;
   util_dynarray_fini(&binary);
   if (!out->code)
      return false;

   return mm_shader_state(dev, out);
}
