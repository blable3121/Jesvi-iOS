/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

/* Every MTLPixelFormat enum constant in mmt_metal.h (155 entries), used to enforce complete coverage. */
const uint32_t mmt_all_pixel_formats[] = {
   MMT_MTL_PIXEL_FORMAT_INVALID,
   MMT_MTL_PIXEL_FORMAT_A8_UNORM,
   MMT_MTL_PIXEL_FORMAT_R8_UNORM,
   MMT_MTL_PIXEL_FORMAT_R8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_R8_SNORM,
   MMT_MTL_PIXEL_FORMAT_R8_UINT,
   MMT_MTL_PIXEL_FORMAT_R8_SINT,
   MMT_MTL_PIXEL_FORMAT_R16_UNORM,
   MMT_MTL_PIXEL_FORMAT_R16_SNORM,
   MMT_MTL_PIXEL_FORMAT_R16_UINT,
   MMT_MTL_PIXEL_FORMAT_R16_SINT,
   MMT_MTL_PIXEL_FORMAT_R16_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RG8_UNORM,
   MMT_MTL_PIXEL_FORMAT_RG8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_RG8_SNORM,
   MMT_MTL_PIXEL_FORMAT_RG8_UINT,
   MMT_MTL_PIXEL_FORMAT_RG8_SINT,
   MMT_MTL_PIXEL_FORMAT_B5G6R5_UNORM,
   MMT_MTL_PIXEL_FORMAT_A1BGR5_UNORM,
   MMT_MTL_PIXEL_FORMAT_ABGR4_UNORM,
   MMT_MTL_PIXEL_FORMAT_BGR5A1_UNORM,
   MMT_MTL_PIXEL_FORMAT_R32_UINT,
   MMT_MTL_PIXEL_FORMAT_R32_SINT,
   MMT_MTL_PIXEL_FORMAT_R32_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RG16_UNORM,
   MMT_MTL_PIXEL_FORMAT_RG16_SNORM,
   MMT_MTL_PIXEL_FORMAT_RG16_UINT,
   MMT_MTL_PIXEL_FORMAT_RG16_SINT,
   MMT_MTL_PIXEL_FORMAT_RG16_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM,
   MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_RGBA8_SNORM,
   MMT_MTL_PIXEL_FORMAT_RGBA8_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBA8_SINT,
   MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM,
   MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_ARGB8_UNORM,
   MMT_MTL_PIXEL_FORMAT_ARGB8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_RGB10A2_UNORM,
   MMT_MTL_PIXEL_FORMAT_RGB10A2_UINT,
   MMT_MTL_PIXEL_FORMAT_RG11B10_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RGB9E5_FLOAT,
   MMT_MTL_PIXEL_FORMAT_BGR10A2_UNORM,
   MMT_MTL_PIXEL_FORMAT_RG32_UINT,
   MMT_MTL_PIXEL_FORMAT_RG32_SINT,
   MMT_MTL_PIXEL_FORMAT_RG32_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RGBA16_UNORM,
   MMT_MTL_PIXEL_FORMAT_RGBA16_SNORM,
   MMT_MTL_PIXEL_FORMAT_RGBA16_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBA16_SINT,
   MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RGBA32_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBA32_SINT,
   MMT_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
   MMT_MTL_PIXEL_FORMAT_BC1_RGBA,
   MMT_MTL_PIXEL_FORMAT_BC1_RGBA_SRGB,
   MMT_MTL_PIXEL_FORMAT_BC2_RGBA,
   MMT_MTL_PIXEL_FORMAT_BC2_RGBA_SRGB,
   MMT_MTL_PIXEL_FORMAT_BC3_RGBA,
   MMT_MTL_PIXEL_FORMAT_BC3_RGBA_SRGB,
   MMT_MTL_PIXEL_FORMAT_BC4_R_UNORM,
   MMT_MTL_PIXEL_FORMAT_BC4_R_SNORM,
   MMT_MTL_PIXEL_FORMAT_BC5_RG_UNORM,
   MMT_MTL_PIXEL_FORMAT_BC5_RG_SNORM,
   MMT_MTL_PIXEL_FORMAT_BC6H_RGB_FLOAT,
   MMT_MTL_PIXEL_FORMAT_BC6H_RGB_UFLOAT,
   MMT_MTL_PIXEL_FORMAT_BC7_RGBA_UNORM,
   MMT_MTL_PIXEL_FORMAT_BC7_RGBA_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_2BPP,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_2BPP_SRGB,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_4BPP,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_4BPP_SRGB,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_2BPP,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_2BPP_SRGB,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_4BPP,
   MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_4BPP_SRGB,
   MMT_MTL_PIXEL_FORMAT_EAC_R11_UNORM,
   MMT_MTL_PIXEL_FORMAT_EAC_R11_SNORM,
   MMT_MTL_PIXEL_FORMAT_EAC_RG11_UNORM,
   MMT_MTL_PIXEL_FORMAT_EAC_RG11_SNORM,
   MMT_MTL_PIXEL_FORMAT_EAC_RGBA8,
   MMT_MTL_PIXEL_FORMAT_EAC_RGBA8_SRGB,
   MMT_MTL_PIXEL_FORMAT_ETC2_RGB8,
   MMT_MTL_PIXEL_FORMAT_ETC2_RGB8_SRGB,
   MMT_MTL_PIXEL_FORMAT_ETC2_RGB8A1,
   MMT_MTL_PIXEL_FORMAT_ETC2_RGB8A1_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_4X4_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X4_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X5_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X5_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X6_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X5_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X6_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X8_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X5_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X6_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X8_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X10_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X10_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X12_SRGB,
   MMT_MTL_PIXEL_FORMAT_ASTC_4X4_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X4_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X5_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X5_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X6_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X5_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X6_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X8_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X5_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X6_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X8_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X10_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X10_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X12_LDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_4X4_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X4_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_5X5_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X5_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_6X6_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X5_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X6_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_8X8_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X5_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X6_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X8_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_10X10_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X10_HDR,
   MMT_MTL_PIXEL_FORMAT_ASTC_12X12_HDR,
   MMT_MTL_PIXEL_FORMAT_GBGR422,
   MMT_MTL_PIXEL_FORMAT_BGRG422,
   MMT_MTL_PIXEL_FORMAT_DEPTH16_UNORM,
   MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT,
   MMT_MTL_PIXEL_FORMAT_STENCIL8,
   MMT_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8,
   MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8,
   MMT_MTL_PIXEL_FORMAT_X32_STENCIL8,
   MMT_MTL_PIXEL_FORMAT_X24_STENCIL8,
   MMT_MTL_PIXEL_FORMAT_RGBX8_UNORM,
   MMT_MTL_PIXEL_FORMAT_RGBX8_UNORM_SRGB,
   MMT_MTL_PIXEL_FORMAT_RGBX8_SNORM,
   MMT_MTL_PIXEL_FORMAT_RGBX8_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBX8_SINT,
   MMT_MTL_PIXEL_FORMAT_RGBX16_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBX16_SINT,
   MMT_MTL_PIXEL_FORMAT_RGBX16_FLOAT,
   MMT_MTL_PIXEL_FORMAT_RGBX32_UINT,
   MMT_MTL_PIXEL_FORMAT_RGBX32_SINT,
   MMT_MTL_PIXEL_FORMAT_RGBX32_FLOAT,
   MMT_MTL_PIXEL_FORMAT_YCBCR8_420_2P,
   MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10,
   MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10_SRGB,
   MMT_MTL_PIXEL_FORMAT_BGRA10_XR,
   MMT_MTL_PIXEL_FORMAT_BGRA10_XR_SRGB,
   MMT_MTL_PIXEL_FORMAT_BGR10_XR,
   MMT_MTL_PIXEL_FORMAT_BGR10_XR_SRGB,
};

const unsigned mmt_all_pixel_formats_count =
   sizeof(mmt_all_pixel_formats) / sizeof(mmt_all_pixel_formats[0]);

static bool
is_expected_unsupported(uint32_t mtl)
{
   if (mtl == MMT_MTL_PIXEL_FORMAT_INVALID || mtl == MMT_MTL_PIXEL_FORMAT_A1BGR5_UNORM ||
       mtl == MMT_MTL_PIXEL_FORMAT_GBGR422 || mtl == MMT_MTL_PIXEL_FORMAT_BGRG422)
      return true;
   if (mtl >= MMT_MTL_PIXEL_FORMAT_PVRTC_RGB_2BPP &&
       mtl <= MMT_MTL_PIXEL_FORMAT_PVRTC_RGBA_4BPP_SRGB)
      return true;
   if (mtl >= MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10 && mtl <= MMT_MTL_PIXEL_FORMAT_BGR10_XR_SRGB)
      return true;
   return false;
}

void
mmt_test_format(void)
{
   struct mmt_pixel_format_info info;

   /* Every defined Metal format either succeeds or returns an explicit non-NULL reason. */
   for (unsigned i = 0; i < mmt_all_pixel_formats_count; i++) {
      uint32_t mtl = mmt_all_pixel_formats[i];
      if (i > 0)
         CHECK(mtl > mmt_all_pixel_formats[i - 1], "format list order at %u", i);

      bool ok = mmt_pixel_format(mtl, &info);
      if (is_expected_unsupported(mtl)) {
         CHECK(!ok && !info.supported && info.reason != NULL,
               "format %u must be explicitly unsupported with reason", mtl);
         CHECK(info.tex_format_word == 0 && !info.texturable && !info.render_target && !info.msaa,
               "unsupported format %u leaked capabilities", mtl);
      } else {
         CHECK(ok && info.supported, "format %u should be supported (reason=%s)", mtl,
               info.reason ? info.reason : "none");
         CHECK(info.tex_format_word != 0 && info.bytes_per_block > 0 && info.block_w > 0 &&
                  info.block_h > 0,
               "format %u missing layout/hw fields", mtl);
      }
   }

   /* Unknown numeric formats must fail cleanly. */
   const uint32_t unknown[] = { 2, 44, 100, 120, 171, 251, 501, 9999 };
   for (unsigned i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++) {
      CHECK(!mmt_pixel_format(unknown[i], &info) && !info.supported && info.reason != NULL,
            "unknown format %u must be rejected", unknown[i]);
      CHECK(mmt_pipe_format(unknown[i]) == 0, "mmt_pipe_format(%u) must be 0", unknown[i]);
   }

   /* CoreAnimation / SpringBoard / Metal key formats. */
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, &info) && info.render_target &&
            info.blendable_hw && info.linear_filter && info.msaa && !info.srgb &&
            info.bytes_per_block == 4 && info.tib_size == 4,
         "BGRA8Unorm mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, &info) && info.srgb &&
            info.blendable_hw,
         "BGRA8Unorm_sRGB mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT, &info) && info.render_target &&
            !info.blendable_hw && info.linear_filter && info.msaa && info.bytes_per_block == 8 &&
            info.tib_size == 8,
         "RGBA16Float mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_R32_FLOAT, &info) && info.render_target &&
            !info.blendable_hw && info.linear_filter && info.bytes_per_block == 4 &&
            info.tib_size == 4,
         "R32Float mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGBA32_FLOAT, &info) && info.render_target &&
            !info.blendable_hw && info.bytes_per_block == 16 && info.tib_size == 16,
         "RGBA32Float mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RG11B10_FLOAT, &info) && info.render_target &&
            !info.blendable_hw && info.linear_filter && info.bytes_per_block == 4,
         "RG11B10Float mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGB9E5_FLOAT, &info) && info.texturable &&
            !info.render_target && !info.msaa && info.linear_filter,
         "RGB9E5Float must be texturable-only on v6");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGBA8_UINT, &info) && info.render_target &&
            !info.blendable_hw && !info.linear_filter,
         "RGBA8Uint must not support linear filtering or hw blending");

   /* ASTC / ETC2 / EAC block sizes. */
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_ASTC_8X8_SRGB, &info) && info.texturable &&
            !info.render_target && !info.msaa && info.srgb && info.block_w == 8 &&
            info.block_h == 8 && info.bytes_per_block == 16,
         "ASTC 8x8 sRGB mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_EAC_R11_UNORM, &info) && info.block_w == 4 &&
            info.block_h == 4 && info.bytes_per_block == 8 && !info.render_target,
         "EAC R11 mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_EAC_RG11_UNORM, &info) && info.block_w == 4 &&
            info.block_h == 4 && info.bytes_per_block == 16,
         "EAC RG11 mismatch");

   /* Depth / stencil. */
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, &info) && info.depth_stencil &&
            info.has_depth && !info.has_stencil && !info.render_target,
         "Depth32Float mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_STENCIL8, &info) && info.depth_stencil &&
            !info.has_depth && info.has_stencil,
         "Stencil8 mismatch");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8, &info) &&
            info.depth_stencil && info.has_depth && info.has_stencil,
         "Depth32Float_Stencil8 mismatch");

   /* YCbCr 4:2:0 two-plane. */
   struct mmt_pixel_format_info y, uv, bad_p;
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_YCBCR8_420_2P, &info) && info.planes == 2 &&
            info.texturable && info.linear_filter && !info.render_target &&
            info.bytes_per_block == 1,
         "YCbCr8_420_2P mismatch");
   CHECK(mmt_pixel_format_plane(&info, 0, &y) && y.bytes_per_block == 1 && y.block_w == 1,
         "YCbCr plane 0 mismatch");
   CHECK(mmt_pixel_format_plane(&info, 1, &uv) && uv.bytes_per_block == 2 && uv.block_w == 2 &&
            uv.block_h == 2,
         "YCbCr plane 1 mismatch");
   CHECK(!mmt_pixel_format_plane(&info, 2, &bad_p), "YCbCr plane 2 must fail");

   /* XR formats: unsupported on HW, marked held_as_rgba16f. */
   CHECK(!mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_BGR10_XR, &info) && info.held_as_rgba16f,
         "BGR10_XR held_as_rgba16f mismatch");
   /* 550/551, the private two-plane XR10 CoreAnimation renders its XR layers into (N8.2's refusal): held the same way */
   CHECK(!mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10, &info) && info.held_as_rgba16f,
         "RGB10A8_2P_XR10 held_as_rgba16f mismatch");
   CHECK(!mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGB10A8_2P_XR10_SRGB, &info) && info.held_as_rgba16f,
         "RGB10A8_2P_XR10_sRGB held_as_rgba16f mismatch");

   /* MSAA sample counts from 8 KiB tile buffer budget. */
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, &info) &&
            mmt_pixel_format_msaa_sample_counts(&info) == (1u | 4u | 8u | 16u),
         "BGRA8 MSAA sample counts");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT, &info) &&
            mmt_pixel_format_msaa_sample_counts(&info) == (1u | 4u | 8u),
         "RGBA16F MSAA sample counts");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_RGBA32_FLOAT, &info) &&
            mmt_pixel_format_msaa_sample_counts(&info) == (1u | 4u),
         "RGBA32F MSAA sample counts");
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_ASTC_4X4_LDR, &info) &&
            mmt_pixel_format_msaa_sample_counts(&info) == 0,
         "compressed MSAA sample counts must be 0");
}
