/* SPDX-License-Identifier: MIT */
/*
 * G1: the held formats' conversions as built-in fragment functions (src/conv.h). The arithmetic is src/conv_body.h,
 * built twice here: as NIR, compiled with the other built-in shaders (src/shaders.c, mm_compile_nir), and as C over
 * 32-bit lanes (mm_conv_emulate), which the tests run against the CPU path (objects.c) for every format, matrix, range
 * and direction. Both are made from the same lines, operation for operation.
 */
#include <string.h>

#include "conv.h"
#include "mm_private.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "ycbcr.h"
#pragma GCC diagnostic pop

#include "compiler/nir/nir_builder.h"
#include "lib/pan_shader.h"

unsigned mm_conv_mutation;

unsigned
mm_conv_targets(const struct mm_conv_key *k, uint64_t f[2])
{
   f[1] = 0;
   switch (k->kind) {
   case MM_CONV_XR_LOAD:
   case MM_CONV_YCC_LOAD:
      f[0] = 113; /* RGBA16Uint: the shadow's half bits */
      return 1;
   case MM_CONV_XR_STORE:
      if (k->x6)
         f[0] = k->bpp == 2 ? 23 /* R16Uint */ : 63 /* RG16Uint */;
      else if (k->bpp == 8)
         f[0] = 113;
      else {
         f[0] = 53; /* R32Uint: the 'w30r' word */
         if (k->alpha) {
            f[1] = 13; /* R8Uint: the alpha plane */
            return 2;
         }
      }
      return 1;
   case MM_CONV_YCC_STORE_LUMA:
      f[0] = k->unit == 2 ? 23 : 13;
      return 1;
   case MM_CONV_YCC_STORE_CHROMA:
      f[0] = k->unit == 2 ? 63 : 33;
      return 1;
   case MM_CONV_YCC_STORE_444:
      f[0] = k->unit == 2 ? 23 : 13;
      f[1] = k->unit == 2 ? 63 : 33;
      return 2;
   default:
      f[0] = 0;
      return 0;
   }
}

/* ---- the NIR build ----------------------------------------------------------------------------------------------- */

typedef nir_def *cn_v;

static void
cn_txf(nir_builder *b, unsigned slot, nir_def *x, nir_def *y, nir_def *out[4])
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
   tex->op = nir_texop_txf;
   tex->dest_type = nir_type_uint32;
   tex->texture_index = slot;
   tex->sampler_index = slot;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec2(b, x, y));
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   for (unsigned i = 0; i < 4; i++)
      out[i] = nir_channel(b, &tex->def, i);
}

static void
cn_pixel(nir_builder *b, nir_def **x, nir_def **y)
{
   nir_def *p = nir_u2u32(b, nir_load_pixel_coord(b));
   *x = nir_channel(b, p, 0);
   *y = nir_channel(b, p, 1);
}

static void
cn_out(nir_builder *b, unsigned rt, nir_def *const v[4])
{
   nir_store_output(b, nir_vec4(b, v[0], v[1], v[2], v[3]), nir_imm_int(b, 0), .base = rt,
                    .src_type = nir_type_uint32, .io_semantics.location = FRAG_RESULT_DATA0 + rt,
                    .io_semantics.num_slots = 1, .write_mask = 0xf);
}

#define cv cn_v
#define CB_CTX nir_builder *
#define CB_(n) cn_##n
#define K(c) nir_imm_int(ctx, (int)(uint32_t)(c))
#define ADD(a, b) nir_iadd(ctx, a, b)
#define SUB(a, b) nir_isub(ctx, a, b)
#define MUL(a, b) nir_imul(ctx, a, b)
#define AND(a, b) nir_iand(ctx, a, b)
#define OR(a, b) nir_ior(ctx, a, b)
#define SHL(a, n) nir_ishl_imm(ctx, a, n)
#define SHRU(a, n) nir_ushr_imm(ctx, a, n)
#define SHRS(a, n) nir_ishr_imm(ctx, a, n)
#define SHRUV(a, b) nir_ushr(ctx, a, b)
#define IMIN(a, b) nir_imin(ctx, a, b)
#define IMAX(a, b) nir_imax(ctx, a, b)
#define UDIVK(a, k) nir_udiv_imm(ctx, a, k)
#define SEL(c, a, b) nir_bcsel(ctx, nir_ine_imm(ctx, c, 0), a, b)
#define TXF(slot, x, y, out) cn_txf(ctx, slot, x, y, out)
#define PIXEL(x, y) cn_pixel(ctx, &(x), &(y))
#define PUSH(i) nir_load_push_constant(ctx, 1, 32, nir_imm_int(ctx, 4 * (i)))
#define OUT(rt, v) cn_out(ctx, rt, v)
#include "conv_body.h"
#undef cv
#undef CB_CTX
#undef CB_
#undef K
#undef ADD
#undef SUB
#undef MUL
#undef AND
#undef OR
#undef SHL
#undef SHRU
#undef SHRS
#undef SHRUV
#undef IMIN
#undef IMAX
#undef UDIVK
#undef SEL
#undef TXF
#undef PIXEL
#undef PUSH
#undef OUT

bool
mm_conv_compile(struct mm_device *dev, const struct mm_conv_key *key, const struct pan_varying_layout *vs_layout,
                struct mm_shader *out)
{
   if (!key || !key->kind) {
      mm_set_error("mali-metal: a conversion function without its key");
      return false;
   }
   const unsigned arch = pan_arch(dev->gpu->gpu_id);
   const nir_shader_compiler_options *options = pan_get_nir_shader_compiler_options(arch, MESA_SHADER_FRAGMENT, false);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "mm_fs_convert");
   cn_body(&b, key);
   for (unsigned i = 0; i < 3; i++) {
      BITSET_SET(b.shader->info.textures_used, i);
      BITSET_SET(b.shader->info.samplers_used, i);
   }
   return mm_compile_nir(dev, b.shader, vs_layout, NULL, out);
}

/* ---- the C build: the emulation ---------------------------------------------------------------------------------- */

struct ce_ctx {
   const struct mm_conv_plane *tex, *rt;
   const uint32_t *push;
   uint32_t x, y;
   uint64_t outside;
};
typedef uint32_t ce_v;

static void
ce_txf(struct ce_ctx *c, unsigned slot, uint32_t x, uint32_t y, uint32_t out[4])
{
   const struct mm_conv_plane *p = &c->tex[slot];
   memset(out, 0, 4 * sizeof(uint32_t));
   if (!p->bytes || x >= p->w || y >= p->h) {
      c->outside++;
      return;
   }
   const uint8_t *t = p->bytes + y * p->pitch + (uint64_t)x * p->channels * p->size;
   for (unsigned i = 0; i < p->channels; i++) {
      uint32_t v = 0;
      for (unsigned j = 0; j < p->size; j++)
         v |= (uint32_t)t[i * p->size + j] << (8 * j);
      out[i] = v;
   }
}

static void
ce_out(struct ce_ctx *c, unsigned rt, const uint32_t v[4])
{
   const struct mm_conv_plane *p = &c->rt[rt];
   if (!p->bytes || c->x >= p->w || c->y >= p->h)
      return;
   uint8_t *t = p->bytes + c->y * p->pitch + (uint64_t)c->x * p->channels * p->size;
   for (unsigned i = 0; i < p->channels; i++)
      for (unsigned j = 0; j < p->size; j++)
         t[i * p->size + j] = (uint8_t)(v[i] >> (8 * j));
}

static inline uint32_t ce_imin(uint32_t a, uint32_t b) { return (int32_t)a < (int32_t)b ? a : b; }
static inline uint32_t ce_imax(uint32_t a, uint32_t b) { return (int32_t)a > (int32_t)b ? a : b; }
static inline uint32_t ce_shrs(uint32_t a, unsigned n) { return (uint32_t)((int32_t)a >> n); }

#define cv ce_v
#define CB_CTX struct ce_ctx *
#define CB_(n) ce_##n
#define K(c) ((uint32_t)(c))
#define ADD(a, b) ((uint32_t)((a) + (b)))
#define SUB(a, b) ((uint32_t)((a) - (b)))
#define MUL(a, b) ((uint32_t)((uint32_t)(a) * (uint32_t)(b)))
#define AND(a, b) ((uint32_t)((a) & (b)))
#define OR(a, b) ((uint32_t)((a) | (b)))
#define SHL(a, n) ((uint32_t)((uint32_t)(a) << (n)))
#define SHRU(a, n) ((uint32_t)(a) >> (n))
#define SHRS(a, n) ce_shrs(a, n)
#define SHRUV(a, b) ((uint32_t)(a) >> ((b) & 31))
#define IMIN(a, b) ce_imin(a, b)
#define IMAX(a, b) ce_imax(a, b)
#define UDIVK(a, k) ((uint32_t)(a) / (uint32_t)(k))
#define SEL(c, a, b) ((c) ? (a) : (b))
#define TXF(slot, x, y, out) ce_txf(ctx, slot, x, y, out)
#define PIXEL(x, y) ((x) = ctx->x, (y) = ctx->y)
#define PUSH(i) (ctx->push[i])
#define OUT(rt, v) ce_out(ctx, rt, v)
#include "conv_body.h"

uint64_t
mm_conv_emulate(const struct mm_conv_key *key, const struct mm_conv_plane tex[3], const struct mm_conv_plane rt[2],
                const uint32_t push[4])
{
   struct ce_ctx c = {.tex = tex, .rt = rt, .push = push};
   for (c.y = 0; c.y < rt[0].h; c.y++)
      for (c.x = 0; c.x < rt[0].w; c.x++)
         ce_body(&c, key);
   return c.outside;
}
