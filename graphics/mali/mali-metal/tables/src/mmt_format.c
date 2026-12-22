/* SPDX-License-Identifier: MIT */
/*
 * Table 1: MTLPixelFormat -> Mali-G72 (Bifrost v6) pixel format, derived from Mesa 26.2.6
 * Panfrost's pan_pipe_format_v6 and pan_blendable_formats_v6 tables (src/panfrost/lib/pan_format.c).
 */
#include "mmt_internal.h"

#include <string.h>

#include "util/bitset.h"

#define F_YUV_2P       (1u << 0) /* two-plane YCbCr 4:2:0: luma R8 + chroma R8G8 */
#define F_HELD_RGBA16F (1u << 1) /* XR formats: device-memory held as RGBA16F (SWEET_MTL2_DEXR) */

struct mmt_format_entry {
   uint32_t mtl;
   enum pipe_format pipe;
   uint32_t flags;
   const char *why_not;
};

/* Sorted strictly ascending by `mtl` for binary search. */
/* clang-format off */
static const struct mmt_format_entry mmt_formats[] = {
   { MMT_MTL_PIXEL_FORMAT_INVALID, PIPE_FORMAT_NONE, 0,
     "MTLPixelFormatInvalid (0) is not a valid pixel format" },

   { MMT_MTL_PIXEL_FORMAT_A8_UNORM, PIPE_FORMAT_A8_UNORM },

   { MMT_MTL_PIXEL_FORMAT_R8_UNORM, PIPE_FORMAT_R8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_R8_UNORM_SRGB, PIPE_FORMAT_R8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_R8_SNORM, PIPE_FORMAT_R8_SNORM },
   { MMT_MTL_PIXEL_FORMAT_R8_UINT, PIPE_FORMAT_R8_UINT },
   { MMT_MTL_PIXEL_FORMAT_R8_SINT, PIPE_FORMAT_R8_SINT },

   { MMT_MTL_PIXEL_FORMAT_R16_UNORM, PIPE_FORMAT_R16_UNORM },
   { MMT_MTL_PIXEL_FORMAT_R16_SNORM, PIPE_FORMAT_R16_SNORM },
   { MMT_MTL_PIXEL_FORMAT_R16_UINT, PIPE_FORMAT_R16_UINT },
   { MMT_MTL_PIXEL_FORMAT_R16_SINT, PIPE_FORMAT_R16_SINT },
   { MMT_MTL_PIXEL_FORMAT_R16_FLOAT, PIPE_FORMAT_R16_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_RG8_UNORM, PIPE_FORMAT_R8G8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RG8_UNORM_SRGB, PIPE_FORMAT_R8G8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_RG8_SNORM, PIPE_FORMAT_R8G8_SNORM },
   { MMT_MTL_PIXEL_FORMAT_RG8_UINT, PIPE_FORMAT_R8G8_UINT },
   { MMT_MTL_PIXEL_FORMAT_RG8_SINT, PIPE_FORMAT_R8G8_SINT },

   /* Packed 16-bit: Metal B5G6R5 = VK R5G6B5 = Gallium B5G6R5; Metal ABGR4 = Gallium A4B4G4R4;
    * Metal BGR5A1 = Gallium B5G5R5A1; Metal A1BGR5 = Gallium A1B5G5R5 (not in pan_pipe_format_v6). */
   { MMT_MTL_PIXEL_FORMAT_B5G6R5_UNORM, PIPE_FORMAT_B5G6R5_UNORM },
   { MMT_MTL_PIXEL_FORMAT_A1BGR5_UNORM, PIPE_FORMAT_A1B5G5R5_UNORM },
   { MMT_MTL_PIXEL_FORMAT_ABGR4_UNORM, PIPE_FORMAT_A4B4G4R4_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BGR5A1_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM },

   { MMT_MTL_PIXEL_FORMAT_R32_UINT, PIPE_FORMAT_R32_UINT },
   { MMT_MTL_PIXEL_FORMAT_R32_SINT, PIPE_FORMAT_R32_SINT },
   { MMT_MTL_PIXEL_FORMAT_R32_FLOAT, PIPE_FORMAT_R32_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_RG16_UNORM, PIPE_FORMAT_R16G16_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RG16_SNORM, PIPE_FORMAT_R16G16_SNORM },
   { MMT_MTL_PIXEL_FORMAT_RG16_UINT, PIPE_FORMAT_R16G16_UINT },
   { MMT_MTL_PIXEL_FORMAT_RG16_SINT, PIPE_FORMAT_R16G16_SINT },
   { MMT_MTL_PIXEL_FORMAT_RG16_FLOAT, PIPE_FORMAT_R16G16_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB, PIPE_FORMAT_R8G8B8A8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_RGBA8_SNORM, PIPE_FORMAT_R8G8B8A8_SNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBA8_UINT, PIPE_FORMAT_R8G8B8A8_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBA8_SINT, PIPE_FORMAT_R8G8B8A8_SINT },

   { MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, PIPE_FORMAT_B8G8R8A8_SRGB },
   /* ARGB8: byte 0 is alpha (metal2vulkan: RGBA8 memory read through a rotated view) = Gallium's A8R8G8B8 array */
   { MMT_MTL_PIXEL_FORMAT_ARGB8_UNORM, PIPE_FORMAT_A8R8G8B8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_ARGB8_UNORM_SRGB, PIPE_FORMAT_A8R8G8B8_SRGB },

   { MMT_MTL_PIXEL_FORMAT_RGB10A2_UNORM, PIPE_FORMAT_R10G10B10A2_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RGB10A2_UINT, PIPE_FORMAT_R10G10B10A2_UINT },
   { MMT_MTL_PIXEL_FORMAT_RG11B10_FLOAT, PIPE_FORMAT_R11G11B10_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_RGB9E5_FLOAT, PIPE_FORMAT_R9G9B9E5_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_BGR10A2_UNORM, PIPE_FORMAT_B10G10R10A2_UNORM },

   { MMT_MTL_PIXEL_FORMAT_RG32_UINT, PIPE_FORMAT_R32G32_UINT },
   { MMT_MTL_PIXEL_FORMAT_RG32_SINT, PIPE_FORMAT_R32G32_SINT },
   { MMT_MTL_PIXEL_FORMAT_RG32_FLOAT, PIPE_FORMAT_R32G32_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_RGBA16_UNORM, PIPE_FORMAT_R16G16B16A16_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBA16_SNORM, PIPE_FORMAT_R16G16B16A16_SNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBA16_UINT, PIPE_FORMAT_R16G16B16A16_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBA16_SINT, PIPE_FORMAT_R16G16B16A16_SINT },
   { MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_RGBA32_UINT, PIPE_FORMAT_R32G32B32A32_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBA32_SINT, PIPE_FORMAT_R32G32B32A32_SINT },
   { MMT_MTL_PIXEL_FORMAT_RGBA32_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_BC1_RGBA, PIPE_FORMAT_DXT1_RGBA },
   { MMT_MTL_PIXEL_FORMAT_BC1_RGBA_SRGB, PIPE_FORMAT_DXT1_SRGBA },
   { MMT_MTL_PIXEL_FORMAT_BC2_RGBA, PIPE_FORMAT_DXT3_RGBA },
   { MMT_MTL_PIXEL_FORMAT_BC2_RGBA_SRGB, PIPE_FORMAT_DXT3_SRGBA },
   { MMT_MTL_PIXEL_FORMAT_BC3_RGBA, PIPE_FORMAT_DXT5_RGBA },
   { MMT_MTL_PIXEL_FORMAT_BC3_RGBA_SRGB, PIPE_FORMAT_DXT5_SRGBA },
   { MMT_MTL_PIXEL_FORMAT_BC4_R_UNORM, PIPE_FORMAT_RGTC1_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BC4_R_SNORM, PIPE_FORMAT_RGTC1_SNORM },
   { MMT_MTL_PIXEL_FORMAT_BC5_RG_UNORM, PIPE_FORMAT_RGTC2_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BC5_RG_SNORM, PIPE_FORMAT_RGTC2_SNORM },
   { MMT_MTL_PIXEL_FORMAT_BC6H_RGB_FLOAT, PIPE_FORMAT_BPTC_RGB_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_BC6H_RGB_UFLOAT, PIPE_FORMAT_BPTC_RGB_UFLOAT },
   { MMT_MTL_PIXEL_FORMAT_BC7_RGBA_UNORM, PIPE_FORMAT_BPTC_RGBA_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BC7_RGBA_UNORM_SRGB, PIPE_FORMAT_BPTC_SRGBA },

   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_2BPP, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_2BPP_SRGB, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_4BPP, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_4BPP_SRGB, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_2BPP, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_2BPP_SRGB, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_4BPP, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },
   { MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_4BPP_SRGB, PIPE_FORMAT_NONE, 0,
     "PVRTC is PowerVR-only: the Mali-G72 cannot sample it; decode in software" },

   { MMT_MTL_PIXEL_FORMAT_EAC_R11_UNORM, PIPE_FORMAT_ETC2_R11_UNORM },
   { MMT_MTL_PIXEL_FORMAT_EAC_R11_SNORM, PIPE_FORMAT_ETC2_R11_SNORM },
   { MMT_MTL_PIXEL_FORMAT_EAC_RG11_UNORM, PIPE_FORMAT_ETC2_RG11_UNORM },
   { MMT_MTL_PIXEL_FORMAT_EAC_RG11_SNORM, PIPE_FORMAT_ETC2_RG11_SNORM },
   { MMT_MTL_PIXEL_FORMAT_EAC_RGBA8, PIPE_FORMAT_ETC2_RGBA8 },
   { MMT_MTL_PIXEL_FORMAT_EAC_RGBA8_SRGB, PIPE_FORMAT_ETC2_SRGBA8 },
   { MMT_MTL_PIXEL_FORMAT_ETC2_RGB8, PIPE_FORMAT_ETC2_RGB8 },
   { MMT_MTL_PIXEL_FORMAT_ETC2_RGB8_SRGB, PIPE_FORMAT_ETC2_SRGB8 },
   { MMT_MTL_PIXEL_FORMAT_ETC2_RGB8A1, PIPE_FORMAT_ETC2_RGB8A1 },
   { MMT_MTL_PIXEL_FORMAT_ETC2_RGB8A1_SRGB, PIPE_FORMAT_ETC2_SRGB8A1 },

   { MMT_MTL_PIXEL_FORMAT_ASTC_4X4_SRGB, PIPE_FORMAT_ASTC_4x4_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X4_SRGB, PIPE_FORMAT_ASTC_5x4_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X5_SRGB, PIPE_FORMAT_ASTC_5x5_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X5_SRGB, PIPE_FORMAT_ASTC_6x5_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X6_SRGB, PIPE_FORMAT_ASTC_6x6_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X5_SRGB, PIPE_FORMAT_ASTC_8x5_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X6_SRGB, PIPE_FORMAT_ASTC_8x6_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X8_SRGB, PIPE_FORMAT_ASTC_8x8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X5_SRGB, PIPE_FORMAT_ASTC_10x5_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X6_SRGB, PIPE_FORMAT_ASTC_10x6_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X8_SRGB, PIPE_FORMAT_ASTC_10x8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X10_SRGB, PIPE_FORMAT_ASTC_10x10_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X10_SRGB, PIPE_FORMAT_ASTC_12x10_SRGB },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X12_SRGB, PIPE_FORMAT_ASTC_12x12_SRGB },

   { MMT_MTL_PIXEL_FORMAT_ASTC_4X4_LDR, PIPE_FORMAT_ASTC_4x4 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X4_LDR, PIPE_FORMAT_ASTC_5x4 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X5_LDR, PIPE_FORMAT_ASTC_5x5 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X5_LDR, PIPE_FORMAT_ASTC_6x5 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X6_LDR, PIPE_FORMAT_ASTC_6x6 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X5_LDR, PIPE_FORMAT_ASTC_8x5 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X6_LDR, PIPE_FORMAT_ASTC_8x6 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X8_LDR, PIPE_FORMAT_ASTC_8x8 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X5_LDR, PIPE_FORMAT_ASTC_10x5 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X6_LDR, PIPE_FORMAT_ASTC_10x6 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X8_LDR, PIPE_FORMAT_ASTC_10x8 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X10_LDR, PIPE_FORMAT_ASTC_10x10 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X10_LDR, PIPE_FORMAT_ASTC_12x10 },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X12_LDR, PIPE_FORMAT_ASTC_12x12 },

   { MMT_MTL_PIXEL_FORMAT_ASTC_4X4_HDR, PIPE_FORMAT_ASTC_4x4_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X4_HDR, PIPE_FORMAT_ASTC_5x4_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_5X5_HDR, PIPE_FORMAT_ASTC_5x5_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X5_HDR, PIPE_FORMAT_ASTC_6x5_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_6X6_HDR, PIPE_FORMAT_ASTC_6x6_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X5_HDR, PIPE_FORMAT_ASTC_8x5_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X6_HDR, PIPE_FORMAT_ASTC_8x6_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_8X8_HDR, PIPE_FORMAT_ASTC_8x8_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X5_HDR, PIPE_FORMAT_ASTC_10x5_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X6_HDR, PIPE_FORMAT_ASTC_10x6_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X8_HDR, PIPE_FORMAT_ASTC_10x8_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_10X10_HDR, PIPE_FORMAT_ASTC_10x10_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X10_HDR, PIPE_FORMAT_ASTC_12x10_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_ASTC_12X12_HDR, PIPE_FORMAT_ASTC_12x12_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_GBGR422, PIPE_FORMAT_G8B8_G8R8_422_UNORM },
   { MMT_MTL_PIXEL_FORMAT_BGRG422, PIPE_FORMAT_B8G8_R8G8_422_UNORM },

   { MMT_MTL_PIXEL_FORMAT_DEPTH16_UNORM, PIPE_FORMAT_Z16_UNORM },
   { MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, PIPE_FORMAT_Z32_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_STENCIL8, PIPE_FORMAT_S8_UINT },
   { MMT_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8, PIPE_FORMAT_Z24_UNORM_S8_UINT },
   { MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT },
   { MMT_MTL_PIXEL_FORMAT_X32_STENCIL8, PIPE_FORMAT_X32_S8X24_UINT },
   { MMT_MTL_PIXEL_FORMAT_X24_STENCIL8, PIPE_FORMAT_X24S8_UINT },

   /* RGBX: RGBA memory whose fourth channel reads 1 (metal2vulkan's x-channel twins); v6 has each (swizzle RGB1) */
   { MMT_MTL_PIXEL_FORMAT_RGBX8_UNORM, PIPE_FORMAT_R8G8B8X8_UNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBX8_UNORM_SRGB, PIPE_FORMAT_R8G8B8X8_SRGB },
   { MMT_MTL_PIXEL_FORMAT_RGBX8_SNORM, PIPE_FORMAT_R8G8B8X8_SNORM },
   { MMT_MTL_PIXEL_FORMAT_RGBX8_UINT, PIPE_FORMAT_R8G8B8X8_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX8_SINT, PIPE_FORMAT_R8G8B8X8_SINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX16_UINT, PIPE_FORMAT_R16G16B16X16_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX16_SINT, PIPE_FORMAT_R16G16B16X16_SINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX16_FLOAT, PIPE_FORMAT_R16G16B16X16_FLOAT },
   { MMT_MTL_PIXEL_FORMAT_RGBX32_UINT, PIPE_FORMAT_R32G32B32X32_UINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX32_SINT, PIPE_FORMAT_R32G32B32X32_SINT },
   { MMT_MTL_PIXEL_FORMAT_RGBX32_FLOAT, PIPE_FORMAT_R32G32B32X32_FLOAT },

   { MMT_MTL_PIXEL_FORMAT_YCBCR8_420_2P, PIPE_FORMAT_R8_UNORM, F_YUV_2P },

   { MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: two-plane XR10 is held as RGBA16Float, as metal2vulkan holds it in one image" },
   { MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10_SRGB, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: two-plane XR10 is held as RGBA16Float, as metal2vulkan holds it in one image" },
   { MMT_MTL_PIXEL_FORMAT_BGRA10_XR, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: device-memory XR is held as RGBA16Float (SWEET_MTL2_DEXR)" },
   { MMT_MTL_PIXEL_FORMAT_BGRA10_XR_SRGB, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: device-memory XR is held as RGBA16Float (SWEET_MTL2_DEXR)" },
   { MMT_MTL_PIXEL_FORMAT_BGR10_XR, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: device-memory XR is held as RGBA16Float (SWEET_MTL2_DEXR)" },
   { MMT_MTL_PIXEL_FORMAT_BGR10_XR_SRGB, PIPE_FORMAT_NONE, F_HELD_RGBA16F,
     "no Mali-G72 format: device-memory XR is held as RGBA16Float (SWEET_MTL2_DEXR)" },
};
/* clang-format on */

static const struct mmt_format_entry *
mmt_find_format(uint32_t mtl)
{
   unsigned lo = 0, hi = sizeof(mmt_formats) / sizeof(mmt_formats[0]);
   while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      if (mmt_formats[mid].mtl == mtl)
         return &mmt_formats[mid];
      if (mmt_formats[mid].mtl < mtl)
         lo = mid + 1;
      else
         hi = mid;
   }
   return NULL;
}

static bool
mmt_fill_from_pipe(enum pipe_format pipe, const struct mmt_format_entry *e,
                   struct mmt_pixel_format_info *out)
{
   out->held_as_rgba16f = (e->flags & F_HELD_RGBA16F) != 0;
   out->planes = (e->flags & F_YUV_2P) ? 2 : 1;

   if (e->why_not) {
      out->supported = false;
      out->reason = e->why_not;
      return false;
   }
   if (pipe == PIPE_FORMAT_NONE) {
      out->supported = false;
      out->reason = "no Gallium pipe format equivalent";
      return false;
   }

   const struct pan_format *fmt = &GENX(pan_pipe_format)[pipe];
   const struct pan_blendable_format *blend = &GENX(pan_blendable_formats)[pipe];
   const struct util_format_description *desc = util_format_description(pipe);

   out->block_w = desc->block.width;
   out->block_h = desc->block.height;
   out->bytes_per_block = desc->block.bits / 8;

   if (!fmt->hw) {
      out->supported = false;
      out->reason =
         "no Bifrost v6 hardware format (pan_pipe_format_v6 has none for this pipe format)";
      return false;
   }
   if (util_format_is_compressed(pipe) &&
       !(MMT_G72_TEXTURE_FEATURES0 & BITFIELD_BIT(fmt->texfeat_bit))) {
      out->supported = false;
      out->reason = "compressed format bit missing from Mali-G72 texture features";
      return false;
   }

   out->supported = true;
   out->reason = NULL;
   out->pipe_format = (uint32_t)pipe;
   out->tex_format_word = fmt->hw;
   out->mali_format = MALI_EXTRACT_INDEX(fmt->hw);
   out->swizzle = fmt->hw & BITFIELD_MASK(12);
   out->srgb = ((fmt->hw >> 20) & 1u) != 0;

   out->internal_format = blend->internal;
   out->writeback_format = blend->writeback;

   out->texturable = (fmt->bind & PAN_BIND_SAMPLER_VIEW) != 0;
   out->render_target = (fmt->bind & PAN_BIND_RENDER_TARGET) != 0 && !(e->flags & F_YUV_2P);
   out->depth_stencil = (fmt->bind & PAN_BIND_DEPTH_STENCIL) != 0;
   out->has_depth = util_format_has_depth(desc);
   out->has_stencil = util_format_has_stencil(desc);
   out->blendable_hw = blend->internal != 0 && out->render_target;
   out->linear_filter =
      out->texturable && !util_format_is_pure_integer(pipe) && !util_format_is_scaled(pipe);

   out->tib_size =
      (out->render_target || out->depth_stencil) ? pan_format_tib_size(pipe, out->blendable_hw) : 0;
   out->msaa = (out->render_target || out->depth_stencil) && !util_format_is_compressed(pipe);

   if (e->flags & F_YUV_2P) {
      out->reason = "biplanar YCbCr 4:2:0 on Bifrost v6: bind planes 0 (R8) and 1 (R8G8) separately";
   }
   return true;
}

bool
mmt_pixel_format(uint32_t mtl_format, struct mmt_pixel_format_info *out)
{
   memset(out, 0, sizeof(*out));
   const struct mmt_format_entry *e = mmt_find_format(mtl_format);
   if (!e) {
      out->reason = "unknown MTLPixelFormat (not in mmt_metal.h)";
      return false;
   }
   return mmt_fill_from_pipe(e->pipe, e, out);
}

bool
mmt_pixel_format_plane(const struct mmt_pixel_format_info *info, unsigned plane,
                       struct mmt_pixel_format_info *out)
{
   memset(out, 0, sizeof(*out));
   if (!info || !info->supported)
      return false;
   if (info->planes == 1) {
      if (plane != 0)
         return false;
      *out = *info;
      return true;
   }
   if (plane > 1)
      return false;

   static const struct mmt_format_entry plane_entries[2] = {
      { MMT_MTL_PIXEL_FORMAT_YCBCR8_420_2P, PIPE_FORMAT_R8_UNORM, F_YUV_2P, NULL },
      { MMT_MTL_PIXEL_FORMAT_YCBCR8_420_2P, PIPE_FORMAT_R8G8_UNORM, F_YUV_2P, NULL },
   };
   bool ok = mmt_fill_from_pipe(plane_entries[plane].pipe, &plane_entries[plane], out);
   if (ok && plane == 1) {
      /* 4:2:0 chroma samples cover 2x2 luma texels per 2-byte RG8 entry. */
      out->block_w = 2;
      out->block_h = 2;
   }
   return ok;
}

uint32_t
mmt_pixel_format_msaa_sample_counts(const struct mmt_pixel_format_info *info)
{
   if (!info || !info->supported || !info->msaa || info->tib_size == 0)
      return 0;

   /* panvk_get_sample_counts for G72 (arch 6, 8 KiB tile buffer, 8 max colour buffers, 4x4 min tile). */
   const unsigned max_tib_size = 8192, max_cbuf_atts = 8, min_tile_size = 16;
   uint32_t counts = 1u | 4u;
   unsigned max_msaa = max_tib_size / (max_cbuf_atts * info->tib_size * min_tile_size);
   if (max_msaa >= 8)
      counts |= 8u;
   if (max_msaa >= 16)
      counts |= 16u;
   return counts;
}

uint32_t
mmt_pipe_format(uint32_t mtl_format)
{
   struct mmt_pixel_format_info info;
   if (!mmt_pixel_format(mtl_format, &info))
      return PIPE_FORMAT_NONE;
   return info.pipe_format;
}
