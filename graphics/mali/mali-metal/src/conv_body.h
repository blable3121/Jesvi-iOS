/* SPDX-License-Identifier: MIT */
/*
 * G1: the arithmetic of a conversion, once (src/conv.h). Included by src/convert.c twice: as NIR (each operation an
 * instruction of the fragment function) and as C over uint32_t (the emulation the tests compare with the CPU path).
 * Every value is a 32-bit lane; the includer defines:
 *
 *   cv, CB_CTX, CB_(name)            the value type, the context, a name of this build
 *   K(c)                             an immediate
 *   ADD SUB MUL AND OR               (a, b), wrapping
 *   SHL SHRU SHRS                    (a, n), n an immediate; SHRU logical, SHRS arithmetic
 *   SHRUV                            (a, b), b a value under 32
 *   IMIN IMAX                        (a, b), signed
 *   UDIVK                            (a, k), k an immediate
 *   SEL                              (c, a, b): c != 0 ? a : b
 *   TXF(slot, x, y, out[4])          the texel's channels (uint), x and y inside the texture
 *   PIXEL(x, y), PUSH(i)             the fragment's coordinates; push word i
 *   OUT(rt, v[4])                    target rt's channels
 *
 * The CPU path this follows: objects.c mo_xr_row_to_half / mo_xr_row_from_half (XR) and mo_ycc_load / mo_ycc_store
 * with src/ycbcr.h (YCbCr).
 */

/* An entry of the atlas: table row `base`, index i (under 65536) */
static cv
CB_(lut)(CB_CTX ctx, unsigned base, cv i)
{
   cv t[4];
   TXF(0, AND(i, K(255)), ADD(SHRU(i, 8), K(base)), t);
   return t[0];
}

/* Code i of a YCbCr plane row (mo_ycc_code) at texture slot, row y: a byte, a 16-bit unit's bits 6-15, or 10 bits of
 * a packed word (R32Uint: three codes a word). The channel ch of an unpacked texel (RG: chroma's Cb 0, Cr 1). */
static cv
CB_(ycc_code)(CB_CTX ctx, const struct mm_conv_key *k, unsigned slot, cv i, unsigned ch, cv y)
{
   cv t[4];
   if (k->packed) {
      const cv word = UDIVK(i, 3);
      TXF(slot, word, y, t);
      return AND(SHRUV(t[0], MUL(SUB(i, MUL(word, K(3))), K(10))), K(1023));
   }
   TXF(slot, i, y, t);
   return k->unit == 2 ? SHRU(t[ch], 6) : t[ch];
}

/* A YCbCr plane's code n of row y (n: luma index, or 2 * cx + q of the chroma row) */
static cv
CB_(ycc_chroma_code)(CB_CTX ctx, const struct mm_conv_key *k, cv cx, unsigned q, cv cy)
{
   if (k->packed)
      return CB_(ycc_code)(ctx, k, 2, ADD(SHL(cx, 1), K(q)), 0, cy);
   return CB_(ycc_code)(ctx, k, 2, cx, q, cy);
}

/* mo_ycc_texel's output to the shadow's half: the den table's entry */
static cv
CB_(ycc_half)(CB_CTX ctx, const struct mm_conv_key *k, cv v)
{
   if (k->out == MO_YCC_CODES)
      return CB_(lut)(ctx, k->bits == 8 ? MM_LUT_DEN255 : MM_LUT_DEN1023, v);
   return CB_(lut)(ctx, k->out == MO_YCC_CONVERTED ? MM_LUT_DEN2048 : MM_LUT_SRGB, v);
}

static void
CB_(ycc_load)(CB_CTX ctx, const struct mm_conv_key *k, cv x, cv y)
{
   const unsigned b = k->bits, max = (1u << b) - 1;
   const cv yc = CB_(ycc_code)(ctx, k, 1, x, 0, y);
   cv cb = K(0), cr = K(0);
   if (!k->plane1) {
      /* mo_ycc_chroma: the nearest chroma sample 3/4, the next one out 1/4 (clamped to the plane), per axis */
      cv cx[2], cy[2];
      unsigned wx[2], wy[2];
      if (k->sx) {
         cx[0] = SHRU(x, 1);
         cx[1] = SEL(AND(x, K(1)), IMIN(ADD(cx[0], K(1)), PUSH(0)), IMAX(SUB(cx[0], K(1)), K(0)));
         wx[0] = 3, wx[1] = mm_conv_mutation == 3 ? 0 : 1;
      } else
         cx[0] = cx[1] = x, wx[0] = 4, wx[1] = 0;
      if (k->sy) {
         cy[0] = SHRU(y, 1);
         cy[1] = SEL(AND(y, K(1)), IMIN(ADD(cy[0], K(1)), PUSH(1)), IMAX(SUB(cy[0], K(1)), K(0)));
         wy[0] = 3, wy[1] = 1;
      } else
         cy[0] = cy[1] = y, wy[0] = 4, wy[1] = 0;
      cv sb = K(8), sr = K(8);
      for (unsigned j = 0; j < 2; j++)
         for (unsigned i = 0; i < 2; i++) {
            const unsigned w = wx[i] * wy[j];
            if (!w)
               continue;
            sb = ADD(sb, MUL(K(w), CB_(ycc_chroma_code)(ctx, k, cx[i], 0, cy[j])));
            sr = ADD(sr, MUL(K(w), CB_(ycc_chroma_code)(ctx, k, cx[i], 1, cy[j])));
         }
      cb = SHRU(sb, 4);
      cr = SHRU(sr, 4);
   }
   cv rgb[3];
   if (k->out == MO_YCC_CODES) {
      rgb[0] = cr, rgb[1] = yc, rgb[2] = cb;
   } else {
      /* mo_ycc_texel, signed 32-bit: |t| < 2^25 */
      const cv l = k->video ? MUL(K(9576), SUB(SHL(yc, 10 - b), K(64)))
                            : MUL(K(256), UDIVK(ADD(MUL(yc, K(32768)), K(max / 2)), max));
      const cv cbp = SUB(SHL(cb, 10 - b), K(512)), crp = SUB(SHL(cr, 10 - b), K(512));
      for (unsigned c = 0; c < 3; c++) {
         const int32_t *kc = mo_ycc_k[k->video][k->matrix][c];
         const cv t = ADD(l, ADD(MUL(K((uint32_t)kc[0]), cbp), MUL(K((uint32_t)kc[1]), crp)));
         if (k->out == MO_YCC_CONVERTED)
            rgb[c] = IMIN(IMAX(SHRS(ADD(t, K(2048)), 12), K(0)), K(2048));
         else
            rgb[c] = IMIN(IMAX(SHRS(ADD(t, K(512)), 10), K(0)), K(8192));
      }
   }
   cv o[4] = {CB_(ycc_half)(ctx, k, rgb[0]), CB_(ycc_half)(ctx, k, rgb[1]), CB_(ycc_half)(ctx, k, rgb[2]),
              K(0x3c00)};
   OUT(0, o);
}

/* sum(c[r][j] * g[j]) >> ts in 32-bit lanes: c = ch * 2^12 + cl (cl in [0, 4096)), so the sum is
 * H * 2^12 + L with H = sum(ch * g), L = sum(cl * g) >= 0, and floor(sum / 2^ts) = (H + (L >> 12)) >> (ts - 12). */
static cv
CB_(ycc_term)(CB_CTX ctx, const int64_t c[3], const cv g[3], unsigned ts)
{
   cv h = K(0), l = K(0);
   for (unsigned j = 0; j < 3; j++) {
      const int64_t hi = c[j] >> 12, lo = c[j] & 4095;
      h = ADD(h, MUL(K((uint32_t)(int32_t)hi), g[j]));
      l = ADD(l, MUL(K((uint32_t)lo), g[j]));
   }
   return SHRS(ADD(h, SHRU(l, 12)), ts - 12);
}

static void
CB_(ycc_grid)(CB_CTX ctx, cv x, cv y, cv g[3])
{
   cv p[4];
   TXF(1, x, y, p);
   for (unsigned i = 0; i < 3; i++)
      g[i] = CB_(lut)(ctx, MM_LUT_GRID, p[i]);
}

static cv
CB_(ycc_put)(CB_CTX ctx, const struct mm_conv_key *k, cv code)
{
   return k->unit == 2 ? SHL(code, 6) : code; /* the low 6 bits 0 */
}

static void
CB_(ycc_store)(CB_CTX ctx, const struct mm_conv_key *k, cv x, cv y)
{
   const unsigned max = (1u << k->bits) - 1;
   cv luma[4] = {K(0), K(0), K(0), K(0)}, chroma[4] = {K(0), K(0), K(0), K(0)};
   if (k->out == MO_YCC_CODES) { /* 4:4:4 only: round(clamp(v) * max) of each channel */
      cv p[4], c[3];
      TXF(1, x, y, p);
      for (unsigned i = 0; i < 3; i++)
         c[i] = CB_(lut)(ctx, k->bits == 8 ? MM_LUT_CODE8 : MM_LUT_CODE10, p[i]);
      luma[0] = CB_(ycc_put)(ctx, k, c[1]);     /* Y: green */
      chroma[0] = CB_(ycc_put)(ctx, k, c[2]);   /* Cb: blue */
      chroma[1] = CB_(ycc_put)(ctx, k, c[0]);   /* Cr: red */
      OUT(0, luma);
      OUT(1, chroma);
      return;
   }
   struct mo_ycc yy = {.bits = k->bits, .video = k->video, .matrix = k->matrix};
   int64_t c[3][3], o[3];
   mo_ycc_rows(&yy, c, o);
   const unsigned tb = k->bits == 8 ? 6 : 4, ts = 26 - tb;
   const unsigned half_tb = mm_conv_mutation == 1 ? 0 : 1u << (tb - 1);
   if (k->kind != MM_CONV_YCC_STORE_CHROMA) {
      cv g[3];
      CB_(ycc_grid)(ctx, x, y, g);
      const cv term = CB_(ycc_term)(ctx, c[0], g, ts);
      const cv v = ADD(K((uint32_t)o[0]), SHRS(ADD(term, K(half_tb)), tb));
      luma[0] = CB_(ycc_put)(ctx, k, IMIN(IMAX(v, K(0)), K(max)));
      if (k->kind == MM_CONV_YCC_STORE_LUMA) {
         OUT(0, luma);
         return;
      }
   }
   /* chroma: a 2^kk block's terms summed (4:4:4: the texel's own) */
   const unsigned sx = k->kind == MM_CONV_YCC_STORE_444 ? 0 : k->sx, sy = k->kind == MM_CONV_YCC_STORE_444 ? 0 : k->sy;
   const unsigned kk = sx + sy;
   cv sum[2] = {K(0), K(0)};
   for (unsigned j = 0; j <= sy; j++)
      for (unsigned i = 0; i <= sx; i++) {
         cv g[3];
         CB_(ycc_grid)(ctx, ADD(SHL(x, sx), K(i)), ADD(SHL(y, sy), K(j)), g);
         for (unsigned q = 0; q < 2; q++)
            sum[q] = ADD(sum[q], CB_(ycc_term)(ctx, c[q + 1], g, ts));
      }
   for (unsigned q = 0; q < 2; q++) {
      const cv v = ADD(K((uint32_t)o[q + 1]), SHRS(ADD(sum[q], K(1u << (tb - 1 + kk))), tb + kk));
      chroma[q] = CB_(ycc_put)(ctx, k, IMIN(IMAX(v, K(0)), K(max)));
   }
   if (k->kind == MM_CONV_YCC_STORE_444) {
      OUT(0, luma);
      OUT(1, chroma);
   } else
      OUT(0, chroma);
}

static void
CB_(xr_load)(CB_CTX ctx, const struct mm_conv_key *k, cv x, cv y)
{
   cv in[4], o[4];
   TXF(1, x, y, in);
   if (k->x6) {
      const unsigned t = MM_LUT_X6_HALF + 4 * k->srgb;
      o[0] = CB_(lut)(ctx, t, SHRU(in[0], 6));
      o[1] = k->bpp == 4 ? CB_(lut)(ctx, t, SHRU(in[1], 6)) : K(0);
      o[2] = K(0);
      o[3] = K(0x3c00); /* a channel the format lacks reads 0, alpha 1 */
   } else if (k->bpp == 4) {
      const unsigned t = MM_LUT_XR_HALF + 4 * k->srgb;
      o[0] = CB_(lut)(ctx, t, AND(SHRU(in[0], 20), K(1023)));
      o[1] = CB_(lut)(ctx, t, AND(SHRU(in[0], 10), K(1023)));
      o[2] = CB_(lut)(ctx, t, AND(in[0], K(1023)));
      if (k->alpha) {
         cv a[4];
         TXF(2, x, y, a);
         o[3] = CB_(lut)(ctx, MM_LUT_A8_HALF, a[0]);
      } else
         o[3] = K(0x3c00);
   } else { /* BGRA10_XR: B, G, R, A words */
      const unsigned t = MM_LUT_XR_HALF + 4 * k->srgb;
      o[0] = CB_(lut)(ctx, t, SHRU(in[2], 6));
      o[1] = CB_(lut)(ctx, t, SHRU(in[1], 6));
      o[2] = CB_(lut)(ctx, t, SHRU(in[0], 6));
      o[3] = CB_(lut)(ctx, MM_LUT_XR_HALF + 8, SHRU(in[3], 6));
   }
   OUT(0, o);
}

static void
CB_(xr_store)(CB_CTX ctx, const struct mm_conv_key *k, cv x, cv y)
{
   cv p[4], o[4] = {K(0), K(0), K(0), K(0)};
   TXF(1, x, y, p);
   const unsigned r = mm_conv_mutation == 2 ? 2 : 0, b = 2 - r;
   if (k->x6) {
      const unsigned t = MM_LUT_X6_CODE + 256 * k->srgb;
      o[0] = SHL(CB_(lut)(ctx, t, p[0]), 6);
      o[1] = SHL(CB_(lut)(ctx, t, p[1]), 6);
   } else if (k->bpp == 4) {
      const unsigned t = MM_LUT_XR_CODE + 256 * k->srgb;
      o[0] = OR(OR(CB_(lut)(ctx, t, p[b]), SHL(CB_(lut)(ctx, t, p[1]), 10)), SHL(CB_(lut)(ctx, t, p[r]), 20));
      if (k->alpha) {
         cv a[4] = {CB_(lut)(ctx, MM_LUT_HALF_A8, p[3]), K(0), K(0), K(0)};
         OUT(0, o);
         OUT(1, a);
         return;
      }
   } else {
      const unsigned t = MM_LUT_XR_CODE + 256 * k->srgb;
      o[0] = SHL(CB_(lut)(ctx, t, p[b]), 6);
      o[1] = SHL(CB_(lut)(ctx, t, p[1]), 6);
      o[2] = SHL(CB_(lut)(ctx, t, p[r]), 6);
      o[3] = SHL(CB_(lut)(ctx, MM_LUT_XR_CODE + 512, p[3]), 6);
   }
   OUT(0, o);
}

static void
CB_(body)(CB_CTX ctx, const struct mm_conv_key *k)
{
   cv x, y;
   PIXEL(x, y);
   switch (k->kind) {
   case MM_CONV_XR_LOAD:
      CB_(xr_load)(ctx, k, x, y);
      break;
   case MM_CONV_XR_STORE:
      CB_(xr_store)(ctx, k, x, y);
      break;
   case MM_CONV_YCC_LOAD:
      CB_(ycc_load)(ctx, k, x, y);
      break;
   default:
      CB_(ycc_store)(ctx, k, x, y);
      break;
   }
}
