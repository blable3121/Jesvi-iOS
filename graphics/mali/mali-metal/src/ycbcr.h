/* SPDX-License-Identifier: MIT */
/*
 * Two-plane YCbCr textures over an IOSurface's two planes (N13): Metal's formats 500-545 as Core Animation and
 * CoreVideo make them with newTextureWithDescriptor:iosurface:plane: over plane 0 -- the converted YCBCR8/10_4xx_2P
 * (500, 502, 503, 505-507) and their packed 10-bit forms (508-510), their _sRGB twins (520, 522, 523, 525-530), and
 * the code formats RGB8/10_4xx_2P (540-545; 542 over the render server's own '_RB4' surfaces, which widget snapshots
 * are drawn into). No Mali-G72 format reads two planes, so such a texture is held like the extended-range ones
 * (src/objects.c, mo_texture_new_xr): an RGBA16Float shadow in the driver's memory that the completion thread fills
 * from the planes before a pass that reads it (only the rows whose bytes changed) and writes back into the planes
 * after a pass that stores it. This file is the arithmetic, included by src/objects.c.
 *
 * What a texel reads (Metal's behaviour as measured on Apple GPUs and written down by metal2vulkan's YCbCr module,
 * which the bridge runs; the arithmetic here is this driver's own):
 *  - Codes: 8 bits a byte; 10 bits the high bits of a little-endian 16-bit word; packed, three 10-bit codes to a
 *    little-endian 32-bit word at bits 0, 10 and 20. The chroma plane's pair x is codes 2x (Cb) and 2x + 1 (Cr).
 *  - Chroma: the format's subsampling decides how the chroma plane is read (4:2:0: a pair per 2x2 texels, 4:2:2: per
 *    2x1, 4:4:4: per texel), at the plane's rows, whatever the surface's own (a surface of finer chroma serves a
 *    coarser format). Along a halved axis a texel weighs the nearer pair 3 and the farther 1 (the one before for an
 *    even coordinate, after for an odd one, clamped to the plane); along an axis not halved its own pair, 4. The sum
 *    S of the 16 weights rounds to a code, (S + 8) >> 4.
 *  - Converted (500-510): codes as 10-bit codes, Cb' = (Cb << (10 - b)) - 512 and Cr' alike; luma video range
 *    L = 9576 ((Y << (10 - b)) - 64), full range L = 256 floor((32768 Y + floor(m / 2)) / m), m = 2^b - 1; each of
 *    red, green and blue v / 2048 with v = clamp((L + kb Cb' + kr Cr' + 2048) >> 12, 0, 2048) for the channel's
 *    (kb, kr) of the range and matrix (mo_ycc_k); alpha 1. Every value is on the 1/2048 grid, exact in a half.
 *  - sRGB twins (520-530): q = clamp((T + 512) >> 10, 0, 8192) of the same sum T, decoded by the sRGB curve's knots at
 *    every 16th step joined by straight lines, rounded to nearest even, / 8192. A half does not hold every such step
 *    above 1/4 (metal2vulkan holds them as RGBA32Float); here they are rounded to the nearest half, within 2^-12.
 *  - Code formats (540-545): red Cr, green Y, blue Cb, each code / (2^b - 1), alpha 1.
 *  - The range is the surface's OSType's ('4..v', 'x4..', 'p4..' video; '4..f', 'xf..', 'pf..', '_RB4' full); the
 *    matrix its kIOSurfaceYCbCrMatrix when the texture is made: BT.601 (or none), BT.709, BT.2020, and SMPTE 240M read
 *    as BT.709; any other refuses by name.
 * What a render pass stores (YCBCR8/10_4xx_2P unpacked, and the 4:4:4 code formats 542 and 545): every texel of the
 * shadow back into both planes, the bytes between rows and planes kept. A code format's codes are
 * round(clamp(v, 0, 1) (2^b - 1)) of green (Y), blue (Cb) and red (Cr). A converted format's, from each channel's grid
 * step x = rint(clamp(v, 0, 1) 2048) (ties to even, NaN 0): a texel's term of a code's row c is (c . x) >> (20 + b - 8)
 * and a code clamp(o + ((sum + 2^(T - 1 + k)) >> (T + k)), 0, 2^b - 1) over the 2^k texels it covers (its own luma;
 * a chroma pair's 2x2, 2x1 or 1 block), T = 6 at 8 bits and 4 at 10; o the range's luma offset (16 << (b - 8) video,
 * 0 full) or 2^(b - 1) for chroma (mo_ycc_rows). Sizes whose chroma blocks do not tile, the sRGB twins, the packed and
 * the subsampled code formats are refused as targets by name (the bridge renders none of them either).
 */
#ifndef MM_YCBCR_H
#define MM_YCBCR_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { MO_YCC_CONVERTED, MO_YCC_SRGB, MO_YCC_CODES };

struct mo_ycc {
   uint8_t bits;   /* 8 or 10 */
   uint8_t unit;   /* the bytes a row holds its codes in: 1, 2, or 4 (packed: three codes a unit) */
   bool packed;
   uint8_t sx, sy; /* the format's chroma halved across, down */
   uint8_t out;    /* MO_YCC_* */
   bool video;     /* the surface's range */
   uint8_t matrix; /* 0 BT.601, 1 BT.709, 2 BT.2020 */
};

/* A two-plane format's layout; false for a format this driver does not hold (546-548, the packed code formats, which
 * the bridge refuses too; the one-plane 501, 504, 521, 524; the 12-bit, PQ and XR ones). */
static bool
mo_ycc_format(uint64_t format, struct mo_ycc *out)
{
   struct mo_ycc y = {0};
   unsigned sub; /* 0 4:2:0, 1 4:2:2, 2 4:4:4 */
   if (format >= 500 && format <= 510 && format != 501 && format != 504) {
      const unsigned i = format <= 503 ? (unsigned)(format == 500 ? 0 : format - 501) : (unsigned)((format - 505) % 3);
      sub = i;
      y.bits = format <= 503 ? 8 : 10;
      y.packed = format >= 508;
      y.out = MO_YCC_CONVERTED;
   } else if (format >= 520 && format <= 530 && format != 521 && format != 524) {
      sub = format <= 523 ? (unsigned)(format == 520 ? 0 : format - 521) : (unsigned)((format - 525) % 3);
      y.bits = format <= 523 ? 8 : 10;
      y.packed = format >= 528;
      y.out = MO_YCC_SRGB;
   } else if (format >= 540 && format <= 545) {
      sub = (unsigned)((format - 540) % 3);
      y.bits = format <= 542 ? 8 : 10;
      y.out = MO_YCC_CODES;
   } else
      return false;
   y.unit = y.packed ? 4 : (y.bits == 8 ? 1 : 2);
   y.sx = sub < 2;
   y.sy = sub == 0;
   if (out)
      *out = y;
   return true;
}

/* A surface's OSType: its codes' bits, packing, range and chroma subsampling; false for one no format reads here. */
static bool
mo_ycc_surface(uint32_t ostype, unsigned *bits, bool *packed, bool *video, unsigned *sx, unsigned *sy)
{
   static const struct { char cc[5]; uint8_t bits, packed, video, sub; } s[] = {
      {"420v", 8, 0, 1, 0},  {"420f", 8, 0, 0, 0},  {"422v", 8, 0, 1, 1},  {"422f", 8, 0, 0, 1},
      {"444v", 8, 0, 1, 2},  {"444f", 8, 0, 0, 2},  {"x420", 10, 0, 1, 0}, {"xf20", 10, 0, 0, 0},
      {"x422", 10, 0, 1, 1}, {"xf22", 10, 0, 0, 1}, {"x444", 10, 0, 1, 2}, {"xf44", 10, 0, 0, 2},
      {"p420", 10, 1, 1, 0}, {"pf20", 10, 1, 0, 0}, {"p422", 10, 1, 1, 1}, {"pf22", 10, 1, 0, 1},
      {"p444", 10, 1, 1, 2}, {"pf44", 10, 1, 0, 2}, {"_RB4", 8, 0, 0, 2},
   };
   for (unsigned i = 0; i < sizeof(s) / sizeof(s[0]); i++) {
      const uint32_t cc = (uint32_t)(uint8_t)s[i].cc[0] << 24 | (uint32_t)(uint8_t)s[i].cc[1] << 16 |
                          (uint32_t)(uint8_t)s[i].cc[2] << 8 | (uint8_t)s[i].cc[3];
      if (cc == ostype) {
         *bits = s[i].bits;
         *packed = s[i].packed;
         *video = s[i].video;
         *sx = s[i].sub < 2;
         *sy = s[i].sub == 0;
         return true;
      }
   }
   return false;
}

/* kIOSurfaceYCbCrMatrix: 0 BT.601 (and none), 1 BT.709 (and SMPTE 240M, which Metal reads as BT.709), 2 BT.2020; -1
 * for any other value */
static int
mo_ycc_matrix(const char *m)
{
   if (!m || !strcmp(m, "ITU_R_601_4"))
      return 0;
   if (!strcmp(m, "ITU_R_709_2") || !strcmp(m, "SMPTE_240M_1995"))
      return 1;
   if (!strcmp(m, "ITU_R_2020"))
      return 2;
   return -1;
}

/* The chroma plane's pairs across and down for a texture of w x h */
static inline uint64_t mo_ycc_cw(const struct mo_ycc *y, uint64_t w) { return y->sx ? (w + 1) / 2 : w; }
static inline uint64_t mo_ycc_ch(const struct mo_ycc *y, uint64_t h) { return y->sy ? (h + 1) / 2 : h; }

/* The bytes of a row of n codes */
static inline uint64_t
mo_ycc_row_bytes(const struct mo_ycc *y, uint64_t n)
{
   return (y->packed ? (n + 2) / 3 : n) * y->unit;
}

static inline unsigned
mo_ycc_code(const struct mo_ycc *y, const uint8_t *row, uint64_t i)
{
   if (y->unit == 1)
      return row[i];
   if (y->unit == 2)
      return (unsigned)(row[2 * i] | row[2 * i + 1] << 8) >> 6;
   const uint8_t *w = row + i / 3 * 4;
   const uint32_t word = (uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24;
   return (word >> (10 * (i % 3))) & 1023;
}

static inline void
mo_ycc_put(const struct mo_ycc *y, uint8_t *row, uint64_t i, unsigned code)
{
   if (y->unit == 1) {
      row[i] = (uint8_t)code;
      return;
   }
   if (y->unit == 2) {
      const unsigned v = code << 6; /* the low 6 bits 0 */
      row[2 * i] = (uint8_t)v;
      row[2 * i + 1] = (uint8_t)(v >> 8);
      return;
   }
   uint8_t *w = row + i / 3 * 4;
   uint32_t word = (uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24;
   const unsigned s = 10 * (i % 3);
   word = (word & ~(1023u << s)) | (code & 1023u) << s;
   w[0] = (uint8_t)word, w[1] = (uint8_t)(word >> 8), w[2] = (uint8_t)(word >> 16), w[3] = (uint8_t)(word >> 24);
}

/* (kb, kr) of red, green and blue, in units of 2^-23 of a 10-bit chroma step (Metal's, measured) */
static const int32_t mo_ycc_k[2 /* video */][3 /* matrix */][3][2] = {
   {{{-8, 11483}, {-2816, -5850}, {14518, 8}},   /* full, BT.601 */
    {{-1, 12900}, {-1534, -3835}, {15201, 1}},   /* full, BT.709 */
    {{0, 12080}, {-1348, -4680}, {15412, -1}}},  /* full, BT.2020 */
   {{{-9, 13123}, {-3218, -6686}, {16591, 9}},   /* video, BT.601 */
    {{-1, 14743}, {-1753, -4383}, {17373, 1}},   /* video, BT.709 */
    {{0, 13806}, {-1540, -5349}, {17614, -1}}},  /* video, BT.2020 */
};

static uint16_t mo_ycc_srgb_knot[513];

/* K[j]: the 1/8192 step nearest 8192 srgb(16 j / 8192) */
static void
mo_ycc_tables_make(void)
{
   for (unsigned j = 0; j <= 512; j++) {
      const double c = 16.0 * j / 8192.0;
      const double l = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
      mo_ycc_srgb_knot[j] = (uint16_t)lround(l * 8192.0);
   }
}

static inline unsigned
mo_ycc_srgb_step(unsigned q)
{
   const unsigned i = (q >> 4) < 511 ? q >> 4 : 511, f = q - 16 * i;
   const unsigned a = mo_ycc_srgb_knot[i], b = mo_ycc_srgb_knot[i + 1];
   const unsigned n = 16 * a + (b - a) * f;
   return (n + 7 + ((n >> 4) & 1)) >> 4;
}

/* Red, green and blue of one texel's codes, each as a step of mo_ycc_den: v / 2048 converted, v / 8192 sRGB, a code
 * / (2^b - 1) for the code formats */
static inline unsigned
mo_ycc_den(const struct mo_ycc *y)
{
   return y->out == MO_YCC_CONVERTED ? 2048 : y->out == MO_YCC_SRGB ? 8192 : (1u << y->bits) - 1;
}

static inline void
mo_ycc_texel(const struct mo_ycc *y, unsigned yc, unsigned cb, unsigned cr, unsigned rgb[3])
{
   const unsigned b = y->bits, max = (1u << b) - 1;
   if (y->out == MO_YCC_CODES) {
      rgb[0] = cr, rgb[1] = yc, rgb[2] = cb;
      return;
   }
   const int32_t l = y->video ? 9576 * ((int32_t)(yc << (10 - b)) - 64)
                              : 256 * (int32_t)((yc * 32768u + max / 2) / max);
   const int32_t cbp = (int32_t)(cb << (10 - b)) - 512, crp = (int32_t)(cr << (10 - b)) - 512;
   for (unsigned c = 0; c < 3; c++) {
      const int32_t t = l + mo_ycc_k[y->video][y->matrix][c][0] * cbp + mo_ycc_k[y->video][y->matrix][c][1] * crp;
      if (y->out == MO_YCC_CONVERTED) {
         const int32_t v = (t + 2048) >> 12;
         rgb[c] = v < 0 ? 0 : v > 2048 ? 2048 : (unsigned)v;
      } else {
         const int32_t q = (t + 512) >> 10;
         rgb[c] = mo_ycc_srgb_step(q < 0 ? 0 : q > 8192 ? 8192 : (unsigned)q);
      }
   }
}

/* The chroma codes of texel (x, y) of a w x h texture from the chroma plane (rows pitch apart) */
static inline void
mo_ycc_chroma(const struct mo_ycc *y, const uint8_t *plane, uint64_t pitch, uint64_t cw, uint64_t ch, uint64_t x,
              uint64_t yy, unsigned *cb, unsigned *cr)
{
   uint64_t cx[2], cy[2];
   unsigned wx[2], wy[2];
   if (y->sx) {
      cx[0] = x / 2;
      cx[1] = (x & 1) ? (cx[0] + 1 < cw ? cx[0] + 1 : cw - 1) : (cx[0] ? cx[0] - 1 : 0);
      wx[0] = 3, wx[1] = 1;
   } else
      cx[0] = cx[1] = x, wx[0] = 4, wx[1] = 0;
   if (y->sy) {
      cy[0] = yy / 2;
      cy[1] = (yy & 1) ? (cy[0] + 1 < ch ? cy[0] + 1 : ch - 1) : (cy[0] ? cy[0] - 1 : 0);
      wy[0] = 3, wy[1] = 1;
   } else
      cy[0] = cy[1] = yy, wy[0] = 4, wy[1] = 0;
   unsigned sb = 0, sr = 0;
   for (unsigned j = 0; j < 2; j++)
      for (unsigned i = 0; i < 2; i++) {
         const unsigned w = wx[i] * wy[j];
         if (!w)
            continue;
         const uint8_t *row = plane + cy[j] * pitch;
         sb += w * mo_ycc_code(y, row, 2 * cx[i]);
         sr += w * mo_ycc_code(y, row, 2 * cx[i] + 1);
      }
   *cb = (sb + 8) >> 4;
   *cr = (sr + 8) >> 4;
}

/* Whether a render pass stores into a texture of this layout and size (the file's comment) */
static bool
mo_ycc_renders(const struct mo_ycc *y, uint64_t w, uint64_t h)
{
   if (y->packed || y->out == MO_YCC_SRGB)
      return false;
   if (y->out == MO_YCC_CODES)
      return !y->sx && !y->sy;
   return !(y->sx && (w & 1)) && !(y->sy && (h & 1));
}

/* A channel's grid step: rint(clamp(v, 0, 1) 2048), ties to even, NaN 0 */
static inline int64_t
mo_ycc_grid(float v)
{
   if (v != v)
      return 0;
   v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
   return (int64_t)nearbyint((double)v * 2048.0);
}

/* The rows c (red, green, blue, at 2^-26 of a code) and offsets of the luma, Cb and Cr codes */
static void
mo_ycc_rows(const struct mo_ycc *y, int64_t c[3][3], int64_t o[3])
{
   static const int32_t q15[3][3][3] = { /* BT.601, BT.709, BT.2020: luma, Cb, Cr rows of red, green, blue */
      {{9797, 19235, 3736}, {-5537, -10846, 16383}, {16384, -13730, -2654}},
      {{6967, 23436, 2365}, {-3756, -12629, 16384}, {16384, -14884, -1501}},
      {{8608, 22217, 1943}, {-4574, -11810, 16384}, {16384, -15067, -1318}},
   };
   /* video range: the rows Metal stores 8-bit codes at, each at its bits n (10-bit codes: n - 2) */
   static const int32_t video[3][3][4] = {
      {{8381, 16455, 3196, 18}, {-4845, -9491, 14336, 18}, {7168, -6007, -1161, 17}},
      {{5960, 20049, 2023, 18}, {-1643, -5525, 7168, 17}, {14336, -13023, -1313, 18}},
      {{3682, 9503, 831, 17}, {-4003, -10334, 14336, 18}, {14336, -13183, -1153, 18}},
   };
   const unsigned b = y->bits;
   for (unsigned r = 0; r < 3; r++) {
      o[r] = r ? 1 << (b - 1) : (y->video ? 16 << (b - 8) : 0);
      for (unsigned k = 0; k < 3; k++) {
         if (y->video) {
            const unsigned n = (unsigned)video[y->matrix][r][3] - (b == 10 ? 2 : 0);
            c[r][k] = (int64_t)video[y->matrix][r][k] * ((int64_t)1 << (26 - n));
         } else
            c[r][k] = (int64_t)q15[y->matrix][r][k] * (r ? (int64_t)1 << b : (int64_t)(1 << b) - 1);
      }
   }
}

static inline unsigned
mo_ycc_clamp_code(int64_t v, unsigned max)
{
   return v < 0 ? 0 : v > (int64_t)max ? max : (unsigned)v;
}

#endif
