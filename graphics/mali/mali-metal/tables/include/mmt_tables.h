/* SPDX-License-Identifier: MIT */
/*
 * mali-metal/tables: Metal -> Mali-G72 (Bifrost v6) translation tables for mali-metal.
 *
 * Six tables: pixel formats, blend, depth/stencil, samplers, rasteriser/draw, render-pass actions.
 * Mesa's Panfrost definitions (genxml v6, pan_format, pan_blend, pan_clear, pan_fb) stay inside
 * the .c files so callers need only plain C11 and this header.
 */
#ifndef MMT_TABLES_H
#define MMT_TABLES_H

#include <stdbool.h>
#include <stdint.h>

#include "mmt_metal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Target GPU: Samsung Galaxy S9 (Exynos 9810) Mali-G72 MP18, Bifrost v6, r0p1. */
#define MMT_G72_GPU_ID 0x62210001ull
#define MMT_G72_PROD_ID 0x6221u
#define MMT_G72_REV_R0P1 1u
/* Hardware texture-features word 0 (ETC2/EAC, BC1-7, ASTC 2D/3D LDR+HDR; StarbiteMali/drm-shim). */
#define MMT_G72_TEXTURE_FEATURES0 0xffffffffu

/* ---- 1. Pixel formats ----------------------------------------------------------------------------------------- */

struct mmt_pixel_format_info {
   bool supported;            /* false: unsupported on Mali-G72 or unknown; `reason` says why */
   const char *reason;        /* static string when !supported (or advisory note), else NULL */

   uint32_t pipe_format;      /* enum pipe_format (0 = PIPE_FORMAT_NONE) */
   uint32_t tex_format_word;  /* v6 pan_format.hw: swizzle[0..11] | (mali_format << 12) | (srgb << 20) */
   uint32_t mali_format;      /* enum mali_format index: (tex_format_word >> 12) & 0xff */
   uint32_t swizzle;          /* 4 x 3-bit MALI_CHANNEL_* swizzle, bits 0..11 */
   bool srgb;                 /* sRGB bit (tex_format_word >> 20) & 1 */

   uint32_t internal_format;  /* enum mali_color_buffer_internal_format (0 = RAW_VALUE, not hw blendable) */
   uint32_t writeback_format; /* enum mali_color_format (0 when not hw blendable) */

   bool texturable;           /* valid in TEXTURE descriptor */
   bool render_target;        /* valid as colour attachment */
   bool blendable_hw;         /* fixed-function blendable tile-buffer format (else blend shader) */
   bool linear_filter;        /* MTLSamplerMinMagFilterLinear legal (not pure integer or scaled) */
   bool msaa;                 /* multisampled attachment supported (1x | 4x | ... on G72) */
   bool depth_stencil;        /* valid as depth/stencil attachment */
   bool has_depth;
   bool has_stencil;

   uint8_t block_w, block_h;  /* compression block footprint; 1x1 uncompressed */
   uint8_t bytes_per_block;   /* bytes per block in memory (per plane) */
   uint8_t planes;            /* 2 for YCBCR8_420_2P; 1 otherwise */
   uint32_t tib_size;         /* bytes per pixel in the tile buffer (pan_format_tib_size) */

   bool held_as_rgba16f;      /* BGRA10_XR / BGR10_XR: device-memory XR held as RGBA16F (SWEET_MTL2_DEXR) */
};

bool mmt_pixel_format(uint32_t mtl_format, struct mmt_pixel_format_info *out);
bool mmt_pixel_format_plane(const struct mmt_pixel_format_info *info, unsigned plane,
                            struct mmt_pixel_format_info *out);
uint32_t mmt_pixel_format_msaa_sample_counts(const struct mmt_pixel_format_info *info);
/* Convenience for mali-metal's mm_pipe_format(): returns enum pipe_format (0 = PIPE_FORMAT_NONE). */
uint32_t mmt_pipe_format(uint32_t mtl_format);

/* ---- 2. Blend state ------------------------------------------------------------------------------------------- */

struct mmt_blend_result {
   uint32_t equation_word;    /* packed v6 MALI_BLEND_EQUATION when !needs_shader */
   uint32_t mali_color_mask;  /* Mali R=1, G=2, B=4, A=8 write mask converted from MTLColorWriteMask */
   bool needs_shader;         /* true: Bifrost v6 needs a blend shader (MIN/MAX, const, non-hw-blendable RT, etc.) */
   bool opaque;               /* true: MALI_BLEND_MODE_OPAQUE (write_mask == all, no dst read) */
   bool load_destination;     /* true: tile buffer destination must be read */
   bool alpha_zero_nop;
   bool alpha_one_store;
   const char *reason;        /* static explanation when needs_shader */
};

/* Translates one colour attachment's blend state.
 * - `blend_enable`: Metal's blendingEnabled.
 * - `is_blendable_rt`: whether the target pixel format has a hw-blendable internal tile-buffer
 *   format on Bifrost v6 (from mmt_pixel_format_info.blendable_hw; false for float/snorm/int RTs).
 * - `is_float_rt`: whether the target pixel format is floating-point (for equation validation).
 * Returns false only for out-of-enum Metal values. */
bool mmt_blend_translate(bool blend_enable,
                         uint32_t rgb_op, uint32_t rgb_src_factor, uint32_t rgb_dst_factor,
                         uint32_t alpha_op, uint32_t alpha_src_factor, uint32_t alpha_dst_factor,
                         uint32_t write_mask, bool is_blendable_rt, bool is_float_rt,
                         struct mmt_blend_result *out);

/* ---- 3. Depth / stencil --------------------------------------------------------------------------------------- */

struct mmt_depth_stencil_state {
   uint32_t multisample_misc;  /* RSD word 8 fragment: depth_function, depth_write_mask, clip/clamp bits */
   uint32_t stencil_mask_misc; /* RSD word 9 fragment: stencil_enable, front/back write masks, depth bias bits */
   uint32_t stencil_front;     /* packed v6 MALI_STENCIL (reference_value = 0; OR at draw time) */
   uint32_t stencil_back;      /* packed v6 MALI_STENCIL */
   float depth_units;          /* scaled by 2x for fixed-point depth, raw for float depth */
   float depth_factor;
   float depth_bias_clamp;

   bool depth_test_enable;
   bool depth_write_enable;
   bool stencil_enable;
};

bool mmt_depth_stencil_translate(uint32_t depth_compare, bool depth_write,
                                 bool front_enabled,
                                 uint32_t front_func, uint32_t front_fail, uint32_t front_depth_fail,
                                 uint32_t front_depth_pass, uint8_t front_read_mask, uint8_t front_write_mask,
                                 bool back_enabled,
                                 uint32_t back_func, uint32_t back_fail, uint32_t back_depth_fail,
                                 uint32_t back_depth_pass, uint8_t back_read_mask, uint8_t back_write_mask,
                                 float depth_bias_units, float depth_bias_slope, float depth_bias_clamp,
                                 bool depth_bias_enable, bool is_float_depth,
                                 uint32_t depth_clip_mode, /* MTLDepthClipMode */
                                 struct mmt_depth_stencil_state *out);

/* ---- 4. Samplers ---------------------------------------------------------------------------------------------- */

struct mmt_sampler_desc {
   uint32_t opaque[8];           /* packed v6 MALI_SAMPLER */
   bool anisotropy_unsupported;  /* G72 r0p1 is below pan_model.min_rev_anisotropic (r0p3); descriptor still packed */
   const char *note;             /* advisory note when anisotropy_unsupported, else NULL */
};

bool mmt_sampler_translate(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
                           uint32_t s_address, uint32_t t_address, uint32_t r_address,
                           uint32_t compare_function, /* MTLCompareFunction (0 = Never / disabled) */
                           float min_lod, float max_lod, float lod_bias,
                           uint32_t max_anisotropy, uint32_t border_color,
                           bool normalized_coords, struct mmt_sampler_desc *out);

/* ---- 5. Rasteriser and draw state ----------------------------------------------------------------------------- */

bool mmt_draw_mode(uint32_t mtl_primitive, uint32_t *mali_draw_mode);
bool mmt_index_type(uint32_t mtl_index_type, uint32_t *mali_index_type);

struct mmt_draw_state {
   uint32_t front_face_ccw : 1;
   uint32_t cull_front : 1;
   uint32_t cull_back : 1;
   uint32_t fill_lines : 1;
   bool fill_unsupported; /* Bifrost v6 has no hardware wireframe fill */
   const char *reason;
};

bool mmt_draw_state_translate(uint32_t cull_mode, uint32_t winding, uint32_t fill_mode,
                              bool is_polygon, struct mmt_draw_state *out);

struct mmt_viewport {
   /* VS viewport sysvals: scale = (w/2, -h/2, zfar-znear, 0), offset = (x+w/2, y+h/2, znear, 0).
    * Metal NDC is Y-up while Mali framebuffer Y=0 is top-left, so scale[1] is negative. */
   float scale[4];
   float offset[4];
   float min_z, max_z;
   uint32_t scissor_min_x, scissor_min_y, scissor_max_x, scissor_max_y;
   bool empty;                /* true when viewport/scissor intersection is empty (draw culled) */
   uint32_t viewport_desc[8]; /* packed v6 MALI_VIEWPORT */
};

bool mmt_viewport_translate(double x, double y, double width, double height,
                            double znear, double zfar,
                            bool has_scissor, uint32_t scissor_x, uint32_t scissor_y,
                            uint32_t scissor_width, uint32_t scissor_height,
                            uint32_t framebuffer_width, uint32_t framebuffer_height,
                            struct mmt_viewport *out);

/* ---- 6. Render pass actions ------------------------------------------------------------------------------------ */

struct mmt_pass_attachment {
   uint32_t pre_frame_mode;   /* enum mali_pre_post_frame_shader_mode */
   bool preload;
   bool clear;
   uint32_t clear_value[4];   /* pan_pack_color(..., dithered=false) */
   bool write_enable;
   bool msaa_resolve;
   bool supported;
   const char *reason;
};

bool mmt_pass_attachment_translate(uint32_t load_action, uint32_t store_action,
                                   uint32_t mtl_pixel_format, uint32_t sample_count,
                                   const float clear_color[4],
                                   struct mmt_pass_attachment *out);

struct mmt_pass_zs {
   bool z_clear, s_clear;
   float z_clear_value;
   uint32_t s_clear_value;
   bool z_write_enable, s_write_enable;
   bool z_preload, s_preload;
   bool z_msaa_resolve, s_msaa_resolve;
   uint32_t z_internal_format; /* enum mali_z_internal_format */
   bool supported;
   const char *reason;
};

bool mmt_pass_zs_translate(uint32_t depth_load_action, uint32_t depth_store_action,
                           uint32_t stencil_load_action, uint32_t stencil_store_action,
                           uint32_t depth_mtl_format, uint32_t stencil_mtl_format,
                           uint32_t sample_count,
                           float depth_clear, uint32_t stencil_clear,
                           struct mmt_pass_zs *out);

#ifdef __cplusplus
}
#endif
#endif
