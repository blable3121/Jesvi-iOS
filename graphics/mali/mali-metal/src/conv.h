/* SPDX-License-Identifier: MIT */
/*
 * G1: the held formats' conversions on the GPU. The XR formats (550-555 over 'w30r' and 'b3a8' memory, 576-579) and
 * the two-plane YCbCr formats (500-545, '_RB4' 542 included) are held in an RGBA16Float shadow (objects.c, N11-N13).
 * Their CPU conversions are replaced by fragment passes chained into the command buffer that uses the texture:
 *
 *   load:  the planes, read as integer textures, into the shadow, rendered as RGBA16Uint (the half bits);
 *   store: the shadow, read as RGBA16Uint, into the planes, rendered as integer targets (the codes' bits).
 *
 * The arithmetic is integer only: the CPU path's own tables (objects.c, mo_conv_lut_fill) in one R16Uint texture,
 * the lookup atlas, and src/ycbcr.h's fixed-point maths over 32-bit lanes, so a GPU result is the CPU path's, bit for
 * bit. src/conv_body.h holds the arithmetic once; src/convert.c builds it as NIR (the built-in fragment function
 * MM_FS_CONVERT) and as C (mm_conv_emulate, which the tests run against the CPU path).
 *
 * Textures of a conversion pass, the fragment stage's: 0 the atlas, 1 the first source (a plane, or the shadow), 2 the
 * second (the alpha or chroma plane). Push words 0 and 1 (the draw's blend colour, MM_FS_FAU_WORDS): the chroma
 * plane's last column and row, for a YCbCr load's filter.
 */
#ifndef MM_CONV_H
#define MM_CONV_H

#include <stdbool.h>
#include <stdint.h>

enum mm_conv_kind {
   MM_CONV_XR_LOAD = 1,     /* XR planes -> shadow */
   MM_CONV_XR_STORE,        /* shadow -> XR planes: target 0 the colour plane, 1 the alpha plane ('b3a8') */
   MM_CONV_YCC_LOAD,        /* luma and chroma planes -> shadow */
   MM_CONV_YCC_STORE_LUMA,  /* shadow -> luma plane (w x h) */
   MM_CONV_YCC_STORE_CHROMA,/* shadow -> chroma plane (cw x ch): the 2x2, 2x1 block's mean */
   MM_CONV_YCC_STORE_444,   /* shadow -> luma (target 0) and chroma (target 1), both w x h */
};

/* What a conversion function is built for; every field a compile-time constant of it. */
struct mm_conv_key {
   uint8_t kind;
   /* XR */
   uint8_t bpp;   /* 2, 4 (one or two x6 words, or a 'w30r' word) or 8 (BGRA10_XR) */
   uint8_t x6;    /* R10Unorm_X6 / RG10Unorm_X12 */
   uint8_t srgb;  /* the _sRGB twin's tables */
   uint8_t alpha; /* RGB10A8_2P_XR10: the alpha plane */
   /* YCbCr (struct mo_ycc) */
   uint8_t bits, unit, packed, sx, sy, out, video, matrix;
   uint8_t plane1; /* plane 1 of an unpacked surface: the codes are the luma, the chroma codes 0 */
};
_Static_assert(sizeof(struct mm_conv_key) <= 24, "mm_conv_info's key bytes");

/* The lookup atlas: 256 entries a row, each table on whole rows, filled from the CPU path's tables. */
enum {
   MM_CONV_LUT_W = 256,
   MM_LUT_XR_HALF = 0,                      /* 3 x 1024: an XR code to a half ([0] colour, [1] sRGB, [2] alpha) */
   MM_LUT_X6_HALF = MM_LUT_XR_HALF + 12,    /* 2 x 1024: an x6 code to a half ([1] sRGB) */
   MM_LUT_A8_HALF = MM_LUT_X6_HALF + 8,     /* 256: an alpha byte to a half */
   MM_LUT_XR_CODE = MM_LUT_A8_HALF + 1,     /* 3 x 65536: a half to an XR code */
   MM_LUT_X6_CODE = MM_LUT_XR_CODE + 768,   /* 2 x 65536: a half to an x6 code */
   MM_LUT_HALF_A8 = MM_LUT_X6_CODE + 512,   /* 65536: a half to an alpha byte */
   MM_LUT_GRID = MM_LUT_HALF_A8 + 256,      /* 65536: a half to its step of 2048 (mo_ycc_grid) */
   MM_LUT_CODE8 = MM_LUT_GRID + 256,        /* 65536: a half to an 8-bit code, round(clamp(v) * 255) */
   MM_LUT_CODE10 = MM_LUT_CODE8 + 256,      /* 65536: ... to a 10-bit code */
   MM_LUT_DEN2048 = MM_LUT_CODE10 + 256,    /* 2049: i / 2048 as a half */
   MM_LUT_SRGB = MM_LUT_DEN2048 + 9,        /* 8193: the half of mo_ycc_srgb_step(q) / 8192 */
   MM_LUT_DEN255 = MM_LUT_SRGB + 33,        /* 256: i / 255 */
   MM_LUT_DEN1023 = MM_LUT_DEN255 + 1,      /* 1024: i / 1023 */
   MM_CONV_LUT_H = MM_LUT_DEN1023 + 4,
};

/* A plane as the emulation reads and writes it: bytes, pitch, size in texels, channels and bytes a channel (the
 * integer format the GPU pass uses: R8Uint 1x1, RG8Uint 2x1, R16Uint 1x2, RG16Uint 2x2, RGBA16Uint 4x2, R32Uint 1x4). */
struct mm_conv_plane {
   uint8_t *bytes;
   uint64_t pitch;
   uint32_t w, h;
   uint8_t channels, size;
};

/* The emulation's run of one conversion over its target (w x h of target 0): textures as the pass binds them (index
 * 0 the atlas), targets as it renders them. Returns the number of reads outside a texture (0: none; a read outside
 * is a fault of the arithmetic, and reads 0). */
uint64_t mm_conv_emulate(const struct mm_conv_key *key, const struct mm_conv_plane tex[3],
                         const struct mm_conv_plane rt[2], const uint32_t push[4]);

/* Test mutations (0: none): 1 the luma's rounding term dropped, 2 an XR store's red and blue swapped, 3 the chroma
 * filter's far weight 0 (the arithmetic: both builds take it); 4 a converted use's flags kept (objects.c: the CPU
 * converts too and the command buffer runs synced); 5 no shadow counted current (a load before every reading pass);
 * 6 two held textures over the same planes not seen as sharing them (an _sRGB twin reads before the other's store).
 * Mutation-twin tests only. */
extern unsigned mm_conv_mutation;

/* Targets and their formats (MTLPixelFormat) for a key; the count. */
unsigned mm_conv_targets(const struct mm_conv_key *key, uint64_t formats[2]);

struct mm_device;
struct mm_shader;
struct pan_varying_layout;
/* The NIR of the key's fragment function, compiled for the device (encoder.c: a pipeline's MM_FS_CONVERT) */
bool mm_conv_compile(struct mm_device *dev, const struct mm_conv_key *key, const struct pan_varying_layout *vs_layout,
                     struct mm_shader *out);

#endif
