/* SPDX-License-Identifier: MIT */
/*
 * MM_DEPTH=1: depth and stencil attachments, on the fake GPU. Every descriptor the encoder writes for them is read
 * back from the fake GPU's memory and compared, field by field, with what Mesa's genxml says Bifrost v6 reads and
 * with what the pass and the draw asked for:
 *   - the FRAMEBUFFER's Z/S parameters (internal depth format, clear values, write enables, the extension bit);
 *   - the ZS_CRC_EXTENSION's depth and stencil writeback (base, row stride, format, block format);
 *   - a draw's own RENDERER_STATE (depth function and write, stencil words, references, masks, depth bias, the
 *     early/late Z/S update), and its BLENDs (the pipeline's);
 *   - the Z/S pre-frame shader's DRAW (MTLLoadActionLoad of depth or stencil): its mode, state, textures, uniforms;
 *   - a depth texture's TEXTURE descriptor when a function samples it.
 * Mesa's pandecode decodes every chain without a complaint. Each group of checks has broken-variant twins: the same
 * checker over a deliberately damaged copy must report a problem. With the switch off the refusals are as before.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmt_tables.h"
#include "lib/pan_format.h"
#include "lib/pan_earlyzs.h"

#define W 256
#define H 128
#define FMT_D16 250
#define FMT_D32F 252
#define FMT_S8 253

struct zchecker {
   struct mm_fake_gpu *f;
   bool quiet;
   unsigned problems;
};

#define ZPROBLEM(c, ...)                                                                                       \
   do {                                                                                                         \
      (c)->problems++;                                                                                          \
      if (!(c)->quiet) {                                                                                        \
         fprintf(stderr, "  depth: ");                                                                          \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

static const void *
zat(struct zchecker *c, uint64_t va, uint64_t size, const char *what)
{
   const void *p = va ? mm_fake_gpu_cpu(c->f, va, size) : NULL;
   if (!p)
      ZPROBLEM(c, "%s at 0x%llx (+%llu) is outside every buffer", what, (unsigned long long)va,
               (unsigned long long)size);
   return p;
}

struct zfix {
   struct mm_fake_gpu *f;
   struct mm_device *dev;
   struct mm_bo color_bo, d32_bo, d16_bo, s8_bo, vbo;
   struct mm_image *color, *d32, *d16, *s8, *d32_memoryless;
   struct mm_sampler *sampler;
};

static bool
zfix_init(struct zfix *x)
{
   memset(x, 0, sizeof(*x));
   x->f = mm_fake_gpu_new();
   struct mm_gpu *g = &x->f->gpu;
   x->dev = mm_device_new(g);
   CHECK(x->dev, "device: %s", mm_last_error());
   if (!x->dev)
      return false;
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "colour", &x->color_bo), "colour");
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "depth32", &x->d32_bo), "depth32");
   CHECK(g->ops->bo_new(g->impl, W * 2 * H, false, "depth16", &x->d16_bo), "depth16");
   CHECK(g->ops->bo_new(g->impl, W * H, false, "stencil", &x->s8_bo), "stencil");
   CHECK(g->ops->bo_new(g->impl, 4096, false, "vertices", &x->vbo), "vbo");
   x->color = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W, H, x->color_bo.gpu, W * 4);
   x->d32 = mm_image_new(x->dev, FMT_D32F, W, H, x->d32_bo.gpu, W * 4);
   x->d16 = mm_image_new(x->dev, FMT_D16, W, H, x->d16_bo.gpu, W * 2);
   x->s8 = mm_image_new(x->dev, FMT_S8, W, H, x->s8_bo.gpu, W);
   x->d32_memoryless = mm_image_new(x->dev, FMT_D32F, W, H, 0, W * 4);
   x->sampler = mm_sampler_new(x->dev, 1, 1, 0, 0);
   CHECK(x->color && x->d32 && x->d16 && x->s8 && x->d32_memoryless && x->sampler, "images: %s", mm_last_error());
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   memcpy(x->vbo.cpu, v, sizeof(v));
   return x->color && x->d32 && x->d16 && x->s8 && x->d32_memoryless && x->sampler;
}

static void
zfix_finish(struct zfix *x)
{
   mm_sampler_destroy(x->sampler);
   mm_image_destroy(x->color);
   mm_image_destroy(x->d32);
   mm_image_destroy(x->d16);
   mm_image_destroy(x->s8);
   mm_image_destroy(x->d32_memoryless);
   mm_device_destroy(x->dev);
   mm_fake_gpu_destroy(x->f);
}

/* What a pass's framebuffer descriptor must say of depth and stencil */
struct zexpect {
   bool has_z, has_s;
   enum mali_z_internal_format z_internal;
   float z_clear;
   uint32_t s_clear;
   uint64_t z_base, s_base; /* the writeback's memory; 0: not stored */
   uint32_t z_pitch, s_pitch;
   enum mali_zs_format z_write_format;
   bool color;           /* colour attachment 0 is there */
   bool load_zs;         /* a Z/S pre-frame shader (pre_frame_1) */
   bool clean_tiles;     /* an attachment is cleared: every tile is written back, so the load runs on every tile */
   bool load_color;      /* a colour one (pre_frame_0) */
   unsigned zs_textures; /* textures the Z/S load reads */
   uint64_t tex_base[2]; /* their memory, depth first */
   uint32_t width, height;
};

static void
check_zs_fbd(struct zchecker *c, uint64_t frag, const struct mm_pass_stats *st, const struct zexpect *e)
{
   const void *job = zat(c, frag, pan_size(FRAGMENT_JOB), "fragment job");
   if (!job)
      return;
   pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, payload);
   if ((payload.framebuffer & ~0x3full) != st->fbd)
      ZPROBLEM(c, "the fragment job's framebuffer 0x%llx is not the pass's 0x%llx",
               (unsigned long long)payload.framebuffer, (unsigned long long)st->fbd);
   /* the tag: MFBD, with the extension bit when there is depth or stencil (pan_emit_fb_desc) */
   struct mali_framebuffer_pointer_packed tagp = {.opaque = {(uint32_t)(payload.framebuffer & 0x3f)}};
   pan_unpack(&tagp, FRAMEBUFFER_POINTER, tag);
   const bool tagged_zs = tag.zs_crc_extension_present;
   if (tag.render_target_count != 1 || !tag.type /* MFBD */)
      ZPROBLEM(c, "the framebuffer pointer's tag: %u render targets, type %u", tag.render_target_count, tag.type);
   if (tagged_zs != (e->has_z || e->has_s))
      ZPROBLEM(c, "the framebuffer pointer's Z/S tag is %d", tagged_zs);
   const unsigned zs_off = ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(ZS_CRC_EXTENSION));
   const unsigned rt_off = ALIGN_POT(zs_off + pan_size(ZS_CRC_EXTENSION), pan_alignment(RENDER_TARGET));
   const uint8_t *fbd = zat(c, st->fbd, rt_off + pan_size(RENDER_TARGET), "framebuffer descriptor");
   if (!fbd)
      return;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   if (fb.width != e->width || fb.height != e->height)
      ZPROBLEM(c, "framebuffer %ux%u, not %ux%u", fb.width, fb.height, e->width, e->height);
   if (fb.render_target_count != 1)
      ZPROBLEM(c, "%u render targets", fb.render_target_count);
   if (!fb.has_zs_crc_extension)
      ZPROBLEM(c, "no ZS/CRC extension in a pass with depth or stencil");
   if (e->has_z) {
      if (fb.z_internal_format != e->z_internal)
         ZPROBLEM(c, "internal depth format %u, not %u", fb.z_internal_format, e->z_internal);
      if (fb.z_clear != e->z_clear)
         ZPROBLEM(c, "depth clear %f, not %f", fb.z_clear, e->z_clear);
   }
   if (fb.z_write_enable != (e->z_base != 0))
      ZPROBLEM(c, "depth write enable %d with the depth store %s", fb.z_write_enable, e->z_base ? "on" : "off");
   if (fb.s_write_enable != (e->s_base != 0))
      ZPROBLEM(c, "stencil write enable %d with the stencil store %s", fb.s_write_enable, e->s_base ? "on" : "off");
   if (e->has_s && fb.s_clear != e->s_clear)
      ZPROBLEM(c, "stencil clear 0x%x, not 0x%x", fb.s_clear, e->s_clear);
   if (fb.sample_count != 1)
      ZPROBLEM(c, "%u samples", fb.sample_count);

   pan_cast_and_unpack(fbd + zs_off, ZS_CRC_EXTENSION, ext);
   if (e->z_base) {
      if (ext.zs.base != e->z_base || ext.zs.row_stride != e->z_pitch)
         ZPROBLEM(c, "depth writeback 0x%llx pitch %llu, not 0x%llx pitch %u", (unsigned long long)ext.zs.base,
                  (unsigned long long)ext.zs.row_stride, (unsigned long long)e->z_base, e->z_pitch);
      if (ext.zs.write_format != e->z_write_format)
         ZPROBLEM(c, "depth writeback format %u, not %u", ext.zs.write_format, e->z_write_format);
      if (ext.zs.block_format != MALI_BLOCK_FORMAT_LINEAR || ext.zs.msaa != MALI_MSAA_SINGLE)
         ZPROBLEM(c, "depth writeback block format %u, msaa %u", ext.zs.block_format, ext.zs.msaa);
      if (!zat(c, ext.zs.base, (uint64_t)e->z_pitch * e->height, "the depth writeback's memory"))
         ZPROBLEM(c, "the depth writeback does not fit its buffer");
   } else if (ext.zs.base) {
      ZPROBLEM(c, "a depth writeback at 0x%llx without a store", (unsigned long long)ext.zs.base);
   }
   if (e->s_base) {
      if (ext.s.base != e->s_base || ext.s.row_stride != e->s_pitch)
         ZPROBLEM(c, "stencil writeback 0x%llx pitch %llu, not 0x%llx pitch %u", (unsigned long long)ext.s.base,
                  (unsigned long long)ext.s.row_stride, (unsigned long long)e->s_base, e->s_pitch);
      if (ext.s.write_format != MALI_S_FORMAT_S8 || ext.s.block_format != MALI_BLOCK_FORMAT_LINEAR)
         ZPROBLEM(c, "stencil writeback format %u, block format %u", ext.s.write_format, ext.s.block_format);
      if (!zat(c, ext.s.base, (uint64_t)e->s_pitch * e->height, "the stencil writeback's memory"))
         ZPROBLEM(c, "the stencil writeback does not fit its buffer");
   } else if (ext.s.base) {
      ZPROBLEM(c, "a stencil writeback at 0x%llx without a store", (unsigned long long)ext.s.base);
   }

   /* the colour target after the extension: there, or a slot with no memory (a depth-only pass) */
   pan_cast_and_unpack(fbd + rt_off, RENDER_TARGET, rt);
   if (e->color ? (rt.rgb.writeback_buffer.base == 0 || !rt.rgb.write_enable) : rt.rgb.write_enable)
      ZPROBLEM(c, "colour target 0 base 0x%llx, write %d in a pass %s colour",
               (unsigned long long)rt.rgb.writeback_buffer.base, rt.rgb.write_enable, e->color ? "with" : "without");

   /* the pre-frame shaders */
   const enum mali_pre_post_frame_shader_mode never = MALI_PRE_POST_FRAME_SHADER_MODE_NEVER;
   if ((fb.pre_frame_1 != never) != e->load_zs)
      ZPROBLEM(c, "Z/S pre-frame mode %u", fb.pre_frame_1);
   if ((fb.pre_frame_0 != never) != e->load_color)
      ZPROBLEM(c, "colour pre-frame mode %u", fb.pre_frame_0);
   if (fb.post_frame != never)
      ZPROBLEM(c, "a post-frame shader");
   if (!e->load_zs)
      return;
   /* INTERSECT (v6 has no EARLY_ZS_ALWAYS), which Mesa's emitter makes ALWAYS when clean tiles are written back (a
    * cleared attachment beside it: pan_fix_frame_shader_mode) */
   const enum mali_pre_post_frame_shader_mode mode =
      e->clean_tiles ? MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS : MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT;
   if (fb.pre_frame_1 != mode)
      ZPROBLEM(c, "the Z/S load's mode is %u, not %u", fb.pre_frame_1, mode);
   const uint8_t *dcds = zat(c, fb.frame_shader_dcds, 3 * pan_size(DRAW), "frame shader DCDs");
   if (!dcds)
      return;
   pan_cast_and_unpack(dcds + pan_size(DRAW), DRAW, d);
   const uint8_t *rsd = zat(c, d.state, pan_size(RENDERER_STATE) + pan_size(BLEND), "the Z/S load's renderer state");
   if (rsd) {
      pan_cast_and_unpack(rsd, RENDERER_STATE, r);
      const struct mm_bo *code = mm_fake_gpu_find(c->f, r.shader.shader & ~0xfull, 16);
      if (!code || !code->exec || (r.shader.shader & ~0xfull) != st->zs_frame_shader)
         ZPROBLEM(c, "the Z/S load's shader 0x%llx (the pass's 0x%llx)", (unsigned long long)r.shader.shader,
                  (unsigned long long)st->zs_frame_shader);
      if (r.shader.texture_count != e->zs_textures || r.shader.sampler_count != 1)
         ZPROBLEM(c, "the Z/S load reads %u textures, %u samplers", r.shader.texture_count, r.shader.sampler_count);
      if (r.multisample_misc.depth_function != MALI_FUNC_ALWAYS ||
          r.multisample_misc.depth_write_mask != (e->tex_base[0] != 0))
         ZPROBLEM(c, "the Z/S load's depth function %u, write %d", r.multisample_misc.depth_function,
                  r.multisample_misc.depth_write_mask);
      if (r.stencil_mask_misc.stencil_enable != (e->tex_base[1] != 0) ||
          r.stencil_mask_misc.stencil_mask_front != 0xff || r.stencil_mask_misc.stencil_mask_back != 0xff ||
          r.stencil_front.compare_function != MALI_FUNC_ALWAYS ||
          r.stencil_front.depth_pass != MALI_STENCIL_OP_REPLACE ||
          r.stencil_back.depth_pass != MALI_STENCIL_OP_REPLACE)
         ZPROBLEM(c, "the Z/S load's stencil state (enable %d)", r.stencil_mask_misc.stencil_enable);
      if (r.properties.zs_update_operation != MALI_PIXEL_KILL_FORCE_LATE ||
          r.properties.pixel_kill_operation != MALI_PIXEL_KILL_FORCE_LATE)
         ZPROBLEM(c, "the Z/S load does not update Z/S late");
      if (r.properties.allow_forward_pixel_to_kill || r.properties.allow_forward_pixel_to_be_killed)
         ZPROBLEM(c, "the Z/S load may kill or be killed (a GPU timeout on v6)");
      pan_cast_and_unpack(rsd + pan_size(RENDERER_STATE), BLEND, bl);
      if (bl.enable || bl.internal.mode != MALI_BLEND_MODE_OFF)
         ZPROBLEM(c, "the Z/S load writes colour");
   }
   const uint8_t *tex = zat(c, d.textures, e->zs_textures * pan_size(TEXTURE), "the Z/S load's textures");
   unsigned n = 0;
   for (unsigned i = 0; tex && i < 2; i++) {
      if (!e->tex_base[i])
         continue;
      pan_cast_and_unpack(tex + n++ * pan_size(TEXTURE), TEXTURE, t);
      if (t.width != W || t.height != H || t.levels != 1)
         ZPROBLEM(c, "Z/S load texture %u is %ux%u, %u levels", i, t.width, t.height, t.levels);
      const uint64_t *surf = zat(c, t.surfaces, 16, "Z/S load texture's surface");
      if (surf && surf[0] != e->tex_base[i])
         ZPROBLEM(c, "Z/S load texture %u reads 0x%llx, not 0x%llx", i, (unsigned long long)surf[0],
                  (unsigned long long)e->tex_base[i]);
   }
   const uint16_t *area = zat(c, d.push_uniforms, 16, "the Z/S load's uniforms");
   if (area && (area[0] != 0 || area[1] != 0 || area[2] != W - 1 || area[3] != H - 1))
      ZPROBLEM(c, "the Z/S load's render area %u,%u..%u,%u", area[0], area[1], area[2], area[3]);
   if (!zat(c, d.samplers, pan_size(SAMPLER), "the Z/S load's sampler") || !d.viewport || !d.thread_storage)
      ZPROBLEM(c, "the Z/S load's sampler, viewport or thread storage");
}

/* What draw number `index` (0-based) of the vertex/tiler chain must carry in its fragment RENDERER_STATE */
struct rexpect {
   enum mali_func depth_function;
   bool depth_write, stencil, bias;
   uint8_t mask_front, mask_back;
   struct MALI_STENCIL front, back;
   float units, factor, clamp;
   bool writes_zs, always_passes; /* what Mesa's early-Z/S table is asked (pan_earlyzs_get) */
   const struct mm_pipeline *pipeline;
};

static uint64_t
draw_state(struct zchecker *c, uint64_t vtc, unsigned index)
{
   unsigned n = 0;
   for (uint64_t va = vtc; va;) {
      const void *job = zat(c, va, pan_size(JOB_HEADER), "job");
      if (!job)
         return 0;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER && n++ == index) {
         if (!zat(c, va, pan_size(TILER_JOB), "tiler job"))
            return 0;
         pan_section_unpack(job, TILER_JOB, DRAW, d);
         return d.state;
      }
      va = h.next;
   }
   ZPROBLEM(c, "no draw %u in the chain", index);
   return 0;
}

static void
check_stencil(struct zchecker *c, const char *side, const struct MALI_STENCIL *got, const struct MALI_STENCIL *want)
{
   if (got->compare_function != want->compare_function || got->stencil_fail != want->stencil_fail ||
       got->depth_fail != want->depth_fail || got->depth_pass != want->depth_pass || got->mask != want->mask ||
       got->reference_value != want->reference_value)
      ZPROBLEM(c, "%s stencil: compare %u ops %u/%u/%u read mask 0x%x reference %u; wanted %u %u/%u/%u 0x%x %u", side,
               got->compare_function, got->stencil_fail, got->depth_fail, got->depth_pass, got->mask,
               got->reference_value, want->compare_function, want->stencil_fail, want->depth_fail, want->depth_pass,
               want->mask, want->reference_value);
}

static void
check_draw_rsd(struct zchecker *c, uint64_t vtc, unsigned index, const struct rexpect *e)
{
   const uint64_t state = draw_state(c, vtc, index);
   const struct mm_pipeline *p = e->pipeline;
   const unsigned size = pan_size(RENDERER_STATE) + p->rt_count * pan_size(BLEND);
   const uint8_t *rsd = zat(c, state, size, "a draw's renderer state");
   if (!rsd)
      return;
   if (state == p->fs_rsd)
      ZPROBLEM(c, "draw %u uses the pipeline's state, which has no depth or stencil", index);
   pan_cast_and_unpack(rsd, RENDERER_STATE, r);
   if ((r.shader.shader & ~0xfull) != p->fs.code)
      ZPROBLEM(c, "draw %u's fragment shader 0x%llx is not the pipeline's", index, (unsigned long long)r.shader.shader);
   if (r.multisample_misc.depth_function != e->depth_function || r.multisample_misc.depth_write_mask != e->depth_write)
      ZPROBLEM(c, "draw %u: depth function %u write %d, wanted %u %d", index, r.multisample_misc.depth_function,
               r.multisample_misc.depth_write_mask, e->depth_function, e->depth_write);
   if (!r.multisample_misc.fixed_function_near_discard || !r.multisample_misc.fixed_function_far_discard ||
       !r.multisample_misc.fixed_function_depth_range_fixed || r.multisample_misc.sample_mask != 0xffff)
      ZPROBLEM(c, "draw %u: not Metal's depth clip (near/far discard, range 0..1)", index);
   if (r.stencil_mask_misc.stencil_enable != e->stencil || r.stencil_mask_misc.stencil_mask_front != e->mask_front ||
       r.stencil_mask_misc.stencil_mask_back != e->mask_back)
      ZPROBLEM(c, "draw %u: stencil enable %d write masks 0x%x/0x%x, wanted %d 0x%x/0x%x", index,
               r.stencil_mask_misc.stencil_enable, r.stencil_mask_misc.stencil_mask_front,
               r.stencil_mask_misc.stencil_mask_back, e->stencil, e->mask_front, e->mask_back);
   if (r.stencil_mask_misc.alpha_test_compare_function != MALI_FUNC_ALWAYS || r.stencil_mask_misc.alpha_to_coverage)
      ZPROBLEM(c, "draw %u: an alpha test or alpha to coverage", index);
   check_stencil(c, "front", &r.stencil_front, &e->front);
   check_stencil(c, "back", &r.stencil_back, &e->back);
   if (r.stencil_mask_misc.front_facing_depth_bias != e->bias || r.stencil_mask_misc.back_facing_depth_bias != e->bias ||
       r.depth_units != e->units || r.depth_factor != e->factor || r.depth_bias_clamp != e->clamp)
      ZPROBLEM(c, "draw %u: depth bias %d/%d units %f factor %f clamp %f, wanted %d %f %f %f", index,
               r.stencil_mask_misc.front_facing_depth_bias, r.stencil_mask_misc.back_facing_depth_bias, r.depth_units,
               r.depth_factor, r.depth_bias_clamp, e->bias, e->units, e->factor, e->clamp);
   const struct pan_earlyzs_state ez = pan_earlyzs_get(pan_earlyzs_analyze(&p->fs.info, PAN_ARCH), e->writes_zs, false,
                                                       e->always_passes, PAN_EARLYZS_ZS_TILEBUF_NOT_READ);
   if (r.properties.zs_update_operation != ez.update || r.properties.pixel_kill_operation != ez.kill)
      ZPROBLEM(c, "draw %u: Z/S update %u kill %u, Mesa's table says %u %u", index, r.properties.zs_update_operation,
               r.properties.pixel_kill_operation, ez.update, ez.kill);
   if (r.properties.allow_forward_pixel_to_be_killed &&
       r.properties.pixel_kill_operation == MALI_PIXEL_KILL_FORCE_LATE)
      ZPROBLEM(c, "draw %u: may be killed with a late kill (v6: the driver's check)", index);
   /* the BLENDs after it: the pipeline's own */
   if (memcmp(rsd + pan_size(RENDERER_STATE), (const uint8_t *)p->fs_rsd_cpu + pan_size(RENDERER_STATE),
              p->rt_count * pan_size(BLEND)))
      ZPROBLEM(c, "draw %u's BLENDs are not the pipeline's", index);
}

/* ---- broken variants ---------------------------------------------------------------------------------------- */

typedef void (*zmutate)(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc);

static void *
fbd_ptr(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   return mm_fake_gpu_cpu(f, st->fbd, 256);
}

#define FB_MUT(name, stmt)                                                                                     \
   static void name(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)                        \
   {                                                                                                            \
      void *fbd = fbd_ptr(f, st);                                                                               \
      pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);                                                     \
      stmt;                                                                                                     \
      MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);                     \
   }
FB_MUT(mut_no_ext, fb.has_zs_crc_extension = false)
FB_MUT(mut_z_format, fb.z_internal_format = MALI_Z_INTERNAL_FORMAT_D24)
FB_MUT(mut_z_clear, fb.z_clear = 1.0f)
FB_MUT(mut_s_clear, fb.s_clear = 0)
FB_MUT(mut_z_nowrite, fb.z_write_enable = false)
FB_MUT(mut_s_nowrite, fb.s_write_enable = false)
FB_MUT(mut_zs_never, fb.pre_frame_1 = MALI_PRE_POST_FRAME_SHADER_MODE_NEVER)
FB_MUT(mut_zs_always, fb.pre_frame_1 = MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS)

#define EXT_MUT(name, stmt)                                                                                    \
   static void name(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)                        \
   {                                                                                                            \
      uint8_t *p = (uint8_t *)fbd_ptr(f, st) + ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(ZS_CRC_EXTENSION)); \
      pan_cast_and_unpack(p, ZS_CRC_EXTENSION, ext);                                                            \
      stmt;                                                                                                     \
      MALI_ZS_CRC_EXTENSION_pack((struct mali_zs_crc_extension_packed *)p, &ext);                               \
   }
EXT_MUT(mut_z_base, ext.zs.base += 64)
EXT_MUT(mut_z_pitch, ext.zs.row_stride /= 2)
EXT_MUT(mut_z_wformat, ext.zs.write_format = MALI_ZS_FORMAT_D24S8)
EXT_MUT(mut_s_base, ext.s.base += 4096)
EXT_MUT(mut_s_pitch, ext.s.row_stride *= 4)
EXT_MUT(mut_s_wformat, ext.s.write_format = MALI_S_FORMAT_S8X8)

static void *
state_ptr(struct mm_fake_gpu *f, uint64_t vtc, unsigned index)
{
   struct zchecker c = {.f = f, .quiet = true};
   return mm_fake_gpu_cpu(f, draw_state(&c, vtc, index), pan_size(RENDERER_STATE));
}

#define RSD_MUT(name, stmt)                                                                                    \
   static void name(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)                        \
   {                                                                                                            \
      void *p = state_ptr(f, vtc, 0);                                                                           \
      pan_cast_and_unpack(p, RENDERER_STATE, r);                                                                \
      stmt;                                                                                                     \
      MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &r);                                     \
   }
RSD_MUT(mut_func, r.multisample_misc.depth_function = MALI_FUNC_ALWAYS)
RSD_MUT(mut_func_never, r.multisample_misc.depth_function = MALI_FUNC_NEVER)
RSD_MUT(mut_nowrite, r.multisample_misc.depth_write_mask = false)
RSD_MUT(mut_noclip, r.multisample_misc.fixed_function_far_discard = false)
RSD_MUT(mut_stencil_off, r.stencil_mask_misc.stencil_enable = false)
RSD_MUT(mut_wmask, r.stencil_mask_misc.stencil_mask_front = 0xff)
RSD_MUT(mut_wmask_back, r.stencil_mask_misc.stencil_mask_back = 0)
RSD_MUT(mut_ref, r.stencil_front.reference_value = 0)
RSD_MUT(mut_ref_back, r.stencil_back.reference_value = 3)
RSD_MUT(mut_rmask, r.stencil_front.mask = 0xff)
RSD_MUT(mut_sfunc, r.stencil_back.compare_function = MALI_FUNC_ALWAYS)
RSD_MUT(mut_sop, r.stencil_front.depth_pass = MALI_STENCIL_OP_KEEP)
RSD_MUT(mut_sop_fail, r.stencil_back.stencil_fail = MALI_STENCIL_OP_REPLACE)
RSD_MUT(mut_bias_off, r.stencil_mask_misc.front_facing_depth_bias = false)
RSD_MUT(mut_units, r.depth_units *= 2.0f)
RSD_MUT(mut_factor, r.depth_factor = 0.0f)
RSD_MUT(mut_clamp, r.depth_bias_clamp = 0.0f)
RSD_MUT(mut_late, r.properties.zs_update_operation = MALI_PIXEL_KILL_FORCE_LATE)
RSD_MUT(mut_shader, r.shader.shader += 64)

static void
mut_pipeline_state(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)
{
   /* the draw's own state overwritten with the default one: no depth test, no write */
   void *p = state_ptr(f, vtc, 0);
   pan_cast_and_unpack(p, RENDERER_STATE, r);
   r.multisample_misc.depth_function = MALI_FUNC_ALWAYS;
   r.multisample_misc.depth_write_mask = false;
   r.stencil_mask_misc.stencil_enable = false;
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &r);
}

static void *
zs_dcd(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   void *fbd = fbd_ptr(f, st);
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   return mm_fake_gpu_cpu(f, fb.frame_shader_dcds + pan_size(DRAW), pan_size(DRAW));
}

#define LOAD_MUT(name, stmt)                                                                                   \
   static void name(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)                        \
   {                                                                                                            \
      pan_cast_and_unpack(zs_dcd(f, st), DRAW, d);                                                              \
      void *p = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));                                          \
      pan_cast_and_unpack(p, RENDERER_STATE, r);                                                                \
      stmt;                                                                                                     \
      MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &r);                                     \
   }
LOAD_MUT(mut_load_nowrite, r.multisample_misc.depth_write_mask = false)
LOAD_MUT(mut_load_nostencil, r.stencil_mask_misc.stencil_enable = false)
LOAD_MUT(mut_load_early, r.properties.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY)
LOAD_MUT(mut_load_fpk, r.properties.allow_forward_pixel_to_be_killed = true)
LOAD_MUT(mut_load_keep, r.stencil_front.depth_pass = MALI_STENCIL_OP_KEEP)
LOAD_MUT(mut_load_textures, r.shader.texture_count = 1)
LOAD_MUT(mut_load_shader, r.shader.shader = st->fbd)

static void
mut_load_texture(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)
{
   pan_cast_and_unpack(zs_dcd(f, st), DRAW, d);
   void *t = mm_fake_gpu_cpu(f, d.textures, pan_size(TEXTURE));
   pan_cast_and_unpack(t, TEXTURE, tex);
   tex.height = H / 2;
   MALI_TEXTURE_pack((struct mali_texture_packed *)t, &tex);
}

static void
mut_load_swapped(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)
{
   /* the stencil texture where the depth one belongs */
   pan_cast_and_unpack(zs_dcd(f, st), DRAW, d);
   uint8_t *t = mm_fake_gpu_cpu(f, d.textures, 2 * pan_size(TEXTURE));
   memcpy(t, t + pan_size(TEXTURE), pan_size(TEXTURE));
}

static void
mut_load_area(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc)
{
   pan_cast_and_unpack(zs_dcd(f, st), DRAW, d);
   uint16_t *area = mm_fake_gpu_cpu(f, d.push_uniforms, 8);
   area[3] = 0;
}

struct ztwin {
   const char *name;
   zmutate fn;
};

static const struct ztwin fbd_twins[] = {
   {"no ZS/CRC extension", mut_no_ext},
   {"internal depth format D24", mut_z_format},
   {"depth clear 1.0", mut_z_clear},
   {"stencil clear 0", mut_s_clear},
   {"depth not written back", mut_z_nowrite},
   {"stencil not written back", mut_s_nowrite},
   {"depth writeback 64 bytes on", mut_z_base},
   {"depth writeback at half the pitch", mut_z_pitch},
   {"depth written as D24S8", mut_z_wformat},
   {"stencil writeback a page on", mut_s_base},
   {"stencil writeback at four times the pitch", mut_s_pitch},
   {"stencil written as S8X8", mut_s_wformat},
};

static const struct ztwin rsd_twins[] = {
   {"depth function ALWAYS", mut_func},
   {"depth function NEVER", mut_func_never},
   {"no depth write", mut_nowrite},
   {"no far clip", mut_noclip},
   {"stencil test off", mut_stencil_off},
   {"front stencil write mask 0xff", mut_wmask},
   {"back stencil write mask 0", mut_wmask_back},
   {"front stencil reference 0", mut_ref},
   {"back stencil reference the front's", mut_ref_back},
   {"front stencil read mask 0xff", mut_rmask},
   {"back stencil compare ALWAYS", mut_sfunc},
   {"front stencil pass operation KEEP", mut_sop},
   {"back stencil fail operation REPLACE", mut_sop_fail},
   {"front-facing depth bias off", mut_bias_off},
   {"depth bias units doubled", mut_units},
   {"depth bias slope 0", mut_factor},
   {"depth bias clamp 0", mut_clamp},
   {"Z/S update forced late", mut_late},
   {"another shader", mut_shader},
   {"the default state (no test, no write)", mut_pipeline_state},
};

static const struct ztwin load_twins[] = {
   {"Z/S load never run", mut_zs_never},
   {"Z/S load on every tile", mut_zs_always},
   {"Z/S load without a depth write", mut_load_nowrite},
   {"Z/S load without the stencil replace", mut_load_nostencil},
   {"Z/S load updating early", mut_load_early},
   {"Z/S load that may be killed", mut_load_fpk},
   {"Z/S load keeping the stencil", mut_load_keep},
   {"Z/S load of one texture", mut_load_textures},
   {"Z/S load's shader pointing at data", mut_load_shader},
   {"Z/S load reading half the depth", mut_load_texture},
   {"Z/S load reading stencil as depth", mut_load_swapped},
   {"Z/S load's render area one row", mut_load_area},
};

struct zrun {
   struct zfix *x;
   const struct mm_pass_stats *st;
   uint64_t vtc, frag;
   const struct zexpect *fe;
   const struct rexpect *re; /* draw 0's, or NULL */
};

static unsigned
zrun_check(const struct zrun *r, bool quiet)
{
   struct zchecker c = {.f = r->x->f, .quiet = quiet};
   check_zs_fbd(&c, r->frag, r->st, r->fe);
   if (r->re)
      check_draw_rsd(&c, r->vtc, 0, r->re);
   return c.problems;
}

static void
zrun_twins(const struct zrun *r, const struct ztwin *twins, unsigned n)
{
   struct mm_fake_gpu *f = r->x->f;
   for (unsigned i = 0; i < n; i++) {
      uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
      for (unsigned b = 0; b < f->nr_bos; b++) {
         if (f->live[b]) {
            saved[b] = malloc(f->bos[b].size);
            memcpy(saved[b], f->bos[b].cpu, f->bos[b].size);
         }
      }
      twins[i].fn(f, r->st, r->vtc);
      CHECK(zrun_check(r, true) > 0, "twin \"%s\": the checker did not see it", twins[i].name);
      for (unsigned b = 0; b < f->nr_bos; b++) {
         if (saved[b]) {
            memcpy(f->bos[b].cpu, saved[b], f->bos[b].size);
            free(saved[b]);
         }
      }
      CHECK(zrun_check(r, true) == 0, "twin \"%s\": the chain is not as it was after the restore", twins[i].name);
   }
}

/* Metal's state through mali-metal/tables, as mmd_depth_stencil_new packs it */
static struct mm_draw_zs
zs_state(uint32_t compare, bool write, bool stencil)
{
   struct mmt_depth_stencil_state st;
   /* front: Equal, fail Keep, depth-fail IncrementClamp, pass Replace, read 0x0f, write 0xf0;
    * back: NotEqual, fail Zero, depth-fail Invert, pass DecrementWrap, read 0x3c, write 0x0f */
   const bool ok = mmt_depth_stencil_translate(compare, write, stencil, 2, 0, 3, 2, 0x0f, 0xf0, stencil, 5, 1, 5, 7,
                                               0x3c, 0x0f, 0, 0, 0, false, false, 0, &st);
   CHECK(ok, "the tables refuse the depth/stencil state");
   return (struct mm_draw_zs){
      .set = true,
      .multisample_misc = st.multisample_misc,
      .stencil_mask_misc = st.stencil_mask_misc,
      .stencil_front = st.stencil_front,
      .stencil_back = st.stencil_back,
   };
}

static struct mm_pipeline *
zpipeline(struct zfix *x, uint64_t color, uint64_t depth, uint64_t stencil)
{
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_SOLID, .color_formats = {color}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16}, .solid_color = {1, 0, 0, 1},
      .depth_format = depth, .stencil_format = stencil,
   };
   return mm_pipeline_new(x->dev, &pdesc);
}

static struct mm_draw
zdraw(struct zfix *x, struct mm_pipeline *pipe)
{
   return (struct mm_draw){
      .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
      .vertex_buffers = {x->vbo.gpu}, .vertex_buffer_size = {64},
   };
}

/* Mesa's pandecode over a chain. absent_zs: how many of the extension's two targets (depth, stencil) the pass does
 * not write back (no attachment, or one not stored): Mesa's emitter leaves such a target's record zero, and pandecode prints its write format, 0, as invalid --
 * that many such lines are the emitter's, and anything else it complains of is not. */
static void
decode_ok(struct zfix *x, uint64_t jc, const char *what, const char *must_show, unsigned absent_zs)
{
   char *text = NULL;
   const bool clean = jc && mm_test_decode(x->f, jc, &text);
   unsigned complaints = 0, absent = 0;
   for (const char *t = text; t && (t = strstr(t, "XXX")); t += 3)
      complaints++;
   for (const char *t = text; t && (t = strstr(t, "Write Format: XXX: INVALID")); t += 3)
      absent++;
   CHECK(text && (clean || (absent_zs && complaints == absent)) && absent == absent_zs &&
            !strstr(text, "unknown memory") && !strstr(text, "Incomplete job") && !strstr(text, "overrun"),
         "pandecode of %s (%u complaints, %u of them an absent Z/S target's format, %u expected):\n%s", what,
         complaints, absent, absent_zs, text ? text : "(none)");
   mm_test_dump(what, text);
   if (must_show && text)
      CHECK(strstr(text, must_show), "pandecode of %s does not show \"%s\"", what, must_show);
   free(text);
}

/* Colour + Depth32Float + Stencil8, cleared and stored; four draws: a state, the same again, another, the default */
static void
test_depth_stencil(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline *pipe = zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_D32F, FMT_S8);
   CHECK(pipe, "pipeline with depth and stencil: %s", mm_last_error());
   struct mm_pass_desc pd = {
      .colors = {{.image = x.color, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}},
      .depth = {.image = x.d32, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear_depth = 0.75f},
      .stencil = {.image = x.s8, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear_stencil = 0x5a},
   };
   struct mm_pass *pass = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
   CHECK(pass, "pass with depth and stencil: %s", mm_last_error());
   if (pass) {
      struct mm_draw d = zdraw(&x, pipe);
      d.zs = zs_state(1 /* Less */, true, true);
      d.zs.reference_front = 3;
      d.zs.reference_back = 7;
      d.zs.bias = 1.5f;
      d.zs.slope_scale = 2.0f;
      d.zs.bias_clamp = 0.25f;
      CHECK(mm_pass_draw(pass, &d), "draw 0: %s", mm_last_error());
      CHECK(mm_pass_draw(pass, &d), "draw 1: %s", mm_last_error());
      struct mm_draw d2 = d;
      d2.zs = zs_state(3 /* LessEqual */, false, false);
      CHECK(mm_pass_draw(pass, &d2), "draw 2: %s", mm_last_error());
      struct mm_draw d3 = zdraw(&x, pipe); /* no depth/stencil state: Metal's default */
      CHECK(mm_pass_draw(pass, &d3), "draw 3: %s", mm_last_error());
      uint64_t vtc = 0, frag = 0;
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      CHECK(st.draws == 4 && st.zs_states == 3, "%u draws, %u depth/stencil states (the second draw takes the first's)",
            st.draws, st.zs_states);
      CHECK(st.zs_frame_shader == 0 && st.frame_shader == 0, "a cleared pass has no pre-frame shader");
      decode_ok(&x, vtc, "depth/stencil draws", NULL, 0);
      decode_ok(&x, frag, "depth/stencil fragment job", "ZS CRC Extension", 0);

      const struct zexpect fe = {
         .has_z = true, .has_s = true, .z_internal = MALI_Z_INTERNAL_FORMAT_D32, .z_clear = 0.75f, .s_clear = 0x5a,
         .z_base = x.d32_bo.gpu, .z_pitch = W * 4, .z_write_format = MALI_ZS_FORMAT_D32,
         .s_base = x.s8_bo.gpu, .s_pitch = W, .color = true, .width = W, .height = H,
      };
      const struct rexpect re = {
         .depth_function = MALI_FUNC_LESS, .depth_write = true, .stencil = true, .bias = true,
         .mask_front = 0xf0, .mask_back = 0x0f,
         .front = {.reference_value = 3, .mask = 0x0f, .compare_function = MALI_FUNC_EQUAL,
                   .stencil_fail = MALI_STENCIL_OP_KEEP, .depth_fail = MALI_STENCIL_OP_INCR_SAT,
                   .depth_pass = MALI_STENCIL_OP_REPLACE},
         .back = {.reference_value = 7, .mask = 0x3c, .compare_function = MALI_FUNC_NOT_EQUAL,
                  .stencil_fail = MALI_STENCIL_OP_ZERO, .depth_fail = MALI_STENCIL_OP_INVERT,
                  .depth_pass = MALI_STENCIL_OP_DECR_WRAP},
         .units = 1.5f /* a float depth buffer: the hardware's unit */, .factor = 2.0f, .clamp = 0.25f,
         .writes_zs = true, .pipeline = pipe,
      };
      const struct zrun run = {.x = &x, .st = &st, .vtc = vtc, .frag = frag, .fe = &fe, .re = &re};
      CHECK(zrun_check(&run, false) == 0, "the depth/stencil pass has problems");

      struct zchecker c = {.f = x.f};
      CHECK(draw_state(&c, vtc, 1) == draw_state(&c, vtc, 0), "an equal draw makes its own state");
      CHECK(draw_state(&c, vtc, 2) != draw_state(&c, vtc, 0), "a draw of another state takes the last one's");
      /* draw 2: LessEqual, no write, no stencil, no bias: a test that writes nothing */
      struct rexpect re2 = {
         .depth_function = MALI_FUNC_LEQUAL, .mask_front = 0xff, .mask_back = 0xff, .front = {.mask = 0xff},
         .back = {.mask = 0xff}, .pipeline = pipe,
      };
      check_draw_rsd(&c, vtc, 2, &re2);
      /* draw 3: the default: ALWAYS, no write, no stencil, no bias; nothing to update */
      struct rexpect re3 = {
         .depth_function = MALI_FUNC_ALWAYS, .mask_front = 0xff, .mask_back = 0xff, .front = {.mask = 0xff},
         .back = {.mask = 0xff}, .always_passes = true, .pipeline = pipe,
      };
      check_draw_rsd(&c, vtc, 3, &re3);
      CHECK(c.problems == 0, "draws 2 and 3 have %u problems", c.problems);

      zrun_twins(&run, fbd_twins, ARRAY_SIZE(fbd_twins));
      zrun_twins(&run, rsd_twins, ARRAY_SIZE(rsd_twins));
      mm_pass_destroy(pass);
   }
   mm_pipeline_destroy(pipe);
   zfix_finish(&x);
}

/* A depth-only pass (a shadow map): Depth16Unorm, no colour; the bias in a fixed-point buffer's units */
static void
test_depth_only(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline *pipe = zpipeline(&x, 0, FMT_D16, 0);
   CHECK(pipe, "depth-only pipeline: %s", mm_last_error());
   struct mm_pass_desc pd = {.depth = {.image = x.d16, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear_depth = 1.0f}};
   struct mm_pass *pass = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
   CHECK(pass, "depth-only pass: %s", mm_last_error());
   if (pass) {
      struct mm_draw d = zdraw(&x, pipe);
      d.zs = zs_state(1 /* Less */, true, false);
      d.zs.bias = 1.5f;
      CHECK(mm_pass_draw(pass, &d), "draw: %s", mm_last_error());
      uint64_t vtc = 0, frag = 0;
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      decode_ok(&x, vtc, "depth-only draw", NULL, 0);
      decode_ok(&x, frag, "depth-only fragment job", "ZS CRC Extension", 1);
      const struct zexpect fe = {
         .has_z = true, .z_internal = MALI_Z_INTERNAL_FORMAT_D16, .z_clear = 1.0f, .z_base = x.d16_bo.gpu,
         .z_pitch = W * 2, .z_write_format = MALI_ZS_FORMAT_D16, .width = W, .height = H,
      };
      const struct rexpect re = {
         .depth_function = MALI_FUNC_LESS, .depth_write = true, .bias = true, .mask_front = 0xff, .mask_back = 0xff,
         .front = {.mask = 0xff}, .back = {.mask = 0xff},
         .units = 3.0f /* 1.5 of a fixed-point buffer's units: twice the hardware's */,
         .writes_zs = true, .pipeline = pipe,
      };
      const struct zrun run = {.x = &x, .st = &st, .vtc = vtc, .frag = frag, .fe = &fe, .re = &re};
      CHECK(zrun_check(&run, false) == 0, "the depth-only pass has problems");
      static const struct ztwin twins[] = {
         {"depth-only: no extension", mut_no_ext},        {"depth-only: D24", mut_z_format},
         {"depth-only: no depth writeback", mut_z_nowrite}, {"depth-only: writeback moved", mut_z_base},
         {"depth-only: written as D24S8", mut_z_wformat},  {"depth-only: bias in float units", mut_units},
         {"depth-only: no depth write", mut_nowrite},
      };
      zrun_twins(&run, twins, ARRAY_SIZE(twins));
      mm_pass_destroy(pass);
   }
   mm_pipeline_destroy(pipe);
   zfix_finish(&x);
}

/* A pass of no attachments (MapKit's SnapshotService): sized by renderTargetWidth/Height, one colour slot with no
 * memory and no write, no Z/S extension; the pipeline of no attachments draws into it */
static unsigned
empty_check(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t frag, uint32_t w, uint32_t h, bool quiet)
{
   struct zchecker c = {.f = f, .quiet = quiet};
   const void *job = zat(&c, frag, pan_size(FRAGMENT_JOB), "fragment job");
   const uint8_t *fbd = zat(&c, st->fbd, ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET)) +
                                            pan_size(RENDER_TARGET), "framebuffer descriptor");
   if (!job || !fbd)
      return c.problems + 1;
   pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, payload);
   struct mali_framebuffer_pointer_packed tagp = {.opaque = {(uint32_t)(payload.framebuffer & 0x3f)}};
   pan_unpack(&tagp, FRAMEBUFFER_POINTER, tag);
   if ((payload.framebuffer & ~0x3full) != st->fbd || tag.zs_crc_extension_present || tag.render_target_count != 1)
      ZPROBLEM(&c, "the fragment job's framebuffer 0x%llx (Z/S tag %d, %u targets)",
               (unsigned long long)payload.framebuffer, tag.zs_crc_extension_present, tag.render_target_count);
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   if (fb.width != w || fb.height != h)
      ZPROBLEM(&c, "framebuffer %ux%u, not %ux%u", fb.width, fb.height, w, h);
   if (fb.has_zs_crc_extension || fb.z_write_enable || fb.s_write_enable || fb.render_target_count != 1 ||
       fb.sample_count != 1)
      ZPROBLEM(&c, "Z/S extension %d, writes %d/%d, %u targets, %u samples", fb.has_zs_crc_extension,
               fb.z_write_enable, fb.s_write_enable, fb.render_target_count, fb.sample_count);
   if (fb.pre_frame_0 != MALI_PRE_POST_FRAME_SHADER_MODE_NEVER ||
       fb.pre_frame_1 != MALI_PRE_POST_FRAME_SHADER_MODE_NEVER)
      ZPROBLEM(&c, "a pre-frame shader in a pass of no attachments");
   pan_cast_and_unpack(fbd + ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET)), RENDER_TARGET, rt);
   if (rt.rgb.write_enable || rt.rgb.writeback_buffer.base)
      ZPROBLEM(&c, "colour target 0 written (%d) to 0x%llx", rt.rgb.write_enable,
               (unsigned long long)rt.rgb.writeback_buffer.base);
   return c.problems;
}

static void
empty_mut_write(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   uint8_t *p = (uint8_t *)fbd_ptr(f, st) + ALIGN_POT(pan_size(FRAMEBUFFER), pan_alignment(RENDER_TARGET));
   pan_cast_and_unpack(p, RENDER_TARGET, rt);
   rt.rgb.write_enable = true;
   MALI_RENDER_TARGET_pack((struct mali_render_target_packed *)p, &rt);
}

static void
empty_mut_size(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   void *fbd = fbd_ptr(f, st);
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   fb.width = W / 2;
   MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);
}

static void
test_no_attachments(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline *pipe = zpipeline(&x, 0, 0, 0);
   CHECK(pipe, "a pipeline of no attachments: %s", mm_last_error());
   struct mm_pass_desc pd = {.width = W, .height = H};
   struct mm_pass *pass = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
   CHECK(pass, "a pass of no attachments, %ux%u: %s", W, H, mm_last_error());
   if (pass) {
      struct mm_draw d = zdraw(&x, pipe);
      CHECK(mm_pass_draw(pass, &d), "draw: %s", mm_last_error());
      uint64_t vtc = 0, frag = 0;
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      decode_ok(&x, vtc, "no-attachment draw", NULL, 0);
      decode_ok(&x, frag, "no-attachment fragment job", NULL, 0);
      CHECK(empty_check(x.f, &st, frag, W, H, false) == 0, "the pass of no attachments has problems");
      static const struct {
         const char *name;
         void (*fn)(struct mm_fake_gpu *, const struct mm_pass_stats *);
      } twins[] = {{"no attachments: colour 0 written", empty_mut_write}, {"no attachments: half wide", empty_mut_size}};
      for (unsigned i = 0; i < ARRAY_SIZE(twins); i++) {
         uint8_t saved[256];
         memcpy(saved, fbd_ptr(x.f, &st), sizeof(saved));
         twins[i].fn(x.f, &st);
         CHECK(empty_check(x.f, &st, frag, W, H, true) > 0, "twin \"%s\": the checker did not see it", twins[i].name);
         memcpy(fbd_ptr(x.f, &st), saved, sizeof(saved));
      }
      mm_pass_destroy(pass);
   }
   struct mm_pass_desc nosize = {.width = W};
   CHECK(!mm_pass_begin(x.dev, &nosize) && strstr(mm_last_error(), "no attachments and no size"),
         "a pass of no attachments and no height: %s", mm_last_error());
   mm_pipeline_destroy(pipe);
   zfix_finish(&x);
}

/* MTLLoadActionLoad of depth and stencil: the Z/S pre-frame shader; with a colour load beside it; a memoryless
 * depth buffer (cleared, never stored) */
static void
test_depth_load(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline *pipe = zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_D32F, FMT_S8);
   struct mm_pipeline *pipe_z = zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_D32F, 0);
   CHECK(pipe && pipe_z, "pipelines: %s", mm_last_error());
   for (unsigned k = 0; pipe && pipe_z && k < 3; k++) {
      /* 0: depth and stencil loaded, colour cleared; 1: colour loaded too; 2: memoryless depth, no stencil */
      struct mm_pass_desc pd = {
         .colors = {{.image = x.color, .load = k == 1 ? MM_LOAD_LOAD : MM_LOAD_CLEAR, .store = MM_STORE_STORE}},
         .depth = {.image = k == 2 ? x.d32_memoryless : x.d32, .load = k == 2 ? MM_LOAD_CLEAR : MM_LOAD_LOAD,
                   .store = k == 2 ? MM_STORE_DONT_CARE : MM_STORE_STORE, .clear_depth = 0.5f},
      };
      if (k != 2)
         pd.stencil = (struct mm_pass_zs){.image = x.s8, .load = MM_LOAD_LOAD, .store = MM_STORE_STORE};
      struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
      CHECK(pass, "load pass %u: %s", k, mm_last_error());
      if (!pass)
         break;
      struct mm_draw d = zdraw(&x, k == 2 ? pipe_z : pipe);
      d.zs = zs_state(1, true, k != 2);
      CHECK(mm_pass_draw(pass, &d), "draw: %s", mm_last_error());
      uint64_t vtc = 0, frag = 0;
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      CHECK((st.zs_frame_shader != 0) == (k != 2) && (st.frame_shader != 0) == (k == 1),
            "pass %u: Z/S frame shader 0x%llx, colour 0x%llx", k, (unsigned long long)st.zs_frame_shader,
            (unsigned long long)st.frame_shader);
      CHECK(!st.zs_frame_shader || st.zs_frame_shader != st.frame_shader, "one shader for the colour and the Z/S load");
      decode_ok(&x, frag, "Z/S load fragment job",
                k == 0 ? "Pre Frame 1: Always" : k == 1 ? "Pre Frame 1: Intersect" : "Pre Frame 1: Never",
                k == 2 ? 2 : 0 /* neither written back: the depth is memoryless, there is no stencil */);
      const struct zexpect fe = {
         .has_z = true, .has_s = k != 2, .z_internal = MALI_Z_INTERNAL_FORMAT_D32,
         .z_clear = k == 2 ? 0.5f : 0.0f /* a loaded buffer has no clear */,
         .z_base = k == 2 ? 0 : x.d32_bo.gpu, .z_pitch = W * 4, .z_write_format = MALI_ZS_FORMAT_D32,
         .s_base = k == 2 ? 0 : x.s8_bo.gpu, .s_pitch = W, .color = true, .load_zs = k != 2, .load_color = k == 1, .clean_tiles = k != 1,
         .zs_textures = k == 2 ? 0 : 2, .tex_base = {k == 2 ? 0 : x.d32_bo.gpu, k == 2 ? 0 : x.s8_bo.gpu},
         .width = W, .height = H,
      };
      const struct zrun run = {.x = &x, .st = &st, .vtc = vtc, .frag = frag, .fe = &fe};
      CHECK(zrun_check(&run, false) == 0, "load pass %u has problems", k);
      if (k == 1)
         zrun_twins(&run, load_twins, ARRAY_SIZE(load_twins));
      if (k == 2) {
         static const struct ztwin twins[] = {{"memoryless depth written back", mut_z_base},
                                              {"memoryless depth: write enable", mut_z_nowrite /* flips nothing */}};
         /* the first must fail (a writeback address for a buffer with no memory); the second changes nothing, so
          * it must not: a twin that cannot fail is not a check */
         struct mm_fake_gpu *f = x.f;
         void *fbd = fbd_ptr(f, &st);
         uint8_t saved[256];
         memcpy(saved, fbd, sizeof(saved));
         twins[0].fn(f, &st, vtc);
         CHECK(zrun_check(&run, true) > 0, "twin \"%s\": the checker did not see it", twins[0].name);
         memcpy(fbd, saved, sizeof(saved));
         twins[1].fn(f, &st, vtc);
         CHECK(zrun_check(&run, true) == 0, "a memoryless depth buffer had its write enable on");
         memcpy(fbd, saved, sizeof(saved));
      }
      mm_pass_destroy(pass);
   }
   mm_pipeline_destroy(pipe);
   mm_pipeline_destroy(pipe_z);
   zfix_finish(&x);
}

/* A depth texture as what a fragment function samples (a shadow map read back): its TEXTURE descriptor */
static void
test_depth_sampled(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_TEXTURED, .color_formats = {MM_FMT_BGRA8_UNORM}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
   CHECK(pipe, "pipeline: %s", mm_last_error());
   struct mm_image *imgs[2] = {x.d32, x.d16};
   const enum pipe_format formats[2] = {PIPE_FORMAT_Z32_FLOAT, PIPE_FORMAT_Z16_UNORM};
   const uint64_t bases[2] = {x.d32_bo.gpu, x.d16_bo.gpu};
   for (unsigned k = 0; pipe && k < 2; k++) {
      struct mm_pass_desc pd = {.colors = {{.image = x.color, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
      struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
      CHECK(pass, "pass: %s", mm_last_error());
      if (!pass)
         break;
      struct mm_draw d = zdraw(&x, pipe);
      d.textures[0] = imgs[k];
      d.samplers[0] = x.sampler;
      d.texture_count = d.sampler_count = 1;
      CHECK(mm_pass_draw(pass, &d), "draw sampling depth: %s", mm_last_error());
      uint64_t vtc = 0, frag = 0;
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      decode_ok(&x, vtc, "a draw sampling a depth texture", NULL, 0);
      struct zchecker c = {.f = x.f};
      for (uint64_t va = vtc; va;) {
         const void *job = zat(&c, va, pan_size(JOB_HEADER), "job");
         if (!job)
            break;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, dd);
            const void *tp = zat(&c, dd.textures, pan_size(TEXTURE), "the draw's texture");
            if (tp) {
               pan_cast_and_unpack(tp, TEXTURE, t);
               const uint32_t hw = GENX(pan_format_from_pipe_format)(formats[k])->hw;
               /* the format word: the hardware format with the view's swizzle; its low 12 bits are the swizzle */
               CHECK(t.width == W && t.height == H && t.levels == 1, "depth texture %ux%u, %u levels", t.width,
                     t.height, t.levels);
               CHECK((t.format >> 12) == (hw >> 12), "depth texture %u: format 0x%x, the table's 0x%x", k, t.format,
                     hw);
               const uint64_t *surf = zat(&c, t.surfaces, 16, "the depth texture's surface");
               CHECK(surf && surf[0] == bases[k], "depth texture %u reads 0x%llx, not its memory 0x%llx", k,
                     surf ? (unsigned long long)surf[0] : 0, (unsigned long long)bases[k]);
            }
         }
         va = h.next;
      }
      CHECK(c.problems == 0, "sampling a depth texture: %u problems", c.problems);
      mm_pass_destroy(pass);
   }
   mm_pipeline_destroy(pipe);
   zfix_finish(&x);
}

/* What is refused, by name; and that with the switch off everything about depth refuses as before */
static void
test_depth_refusals(void)
{
   struct zfix x;
   if (!zfix_init(&x))
      return;
   struct mm_pipeline *pipe = zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_D32F, 0);
   struct mm_pipeline *plain = zpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 0);
   CHECK(pipe && plain, "pipelines: %s", mm_last_error());

   CHECK(!mm_image_new(x.dev, 260, W, H, x.d32_bo.gpu, W * 4) && strstr(mm_last_error(), "not supported"),
         "Depth32Float_Stencil8 made an image: %s", mm_last_error());
   CHECK(!mm_image_new(x.dev, 255, W, H, x.d32_bo.gpu, W * 4) && strstr(mm_last_error(), "not supported"),
         "Depth24Unorm_Stencil8 made an image: %s", mm_last_error());
   CHECK(mm_zs_format_kind(250) == 1 && mm_zs_format_kind(252) == 1 && mm_zs_format_kind(253) == 2 &&
            !mm_zs_format_kind(255) && !mm_zs_format_kind(260) && !mm_zs_format_kind(261) && !mm_zs_format_kind(80),
         "the depth/stencil format kinds");
   CHECK(!zpipeline(&x, MM_FMT_BGRA8_UNORM, 260, 260) && strstr(mm_last_error(), "depth attachment format 260"),
         "a Depth32Float_Stencil8 pipeline: %s", mm_last_error());
   CHECK(!zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_S8, 0) && !zpipeline(&x, MM_FMT_BGRA8_UNORM, 0, FMT_D32F),
         "a stencil format as depth, or a depth format as stencil, made a pipeline");
   struct mm_pipeline_desc c1 = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_SOLID, .color_formats = {0, MM_FMT_BGRA8_UNORM}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16}, .solid_color = {1, 0, 0, 1},
   };
   CHECK(!mm_pipeline_new(x.dev, &c1) && strstr(mm_last_error(), "without colour attachment 0"),
         "a pipeline of colour attachment 1 and not 0: %s", mm_last_error());

   struct mm_pass_desc bad = {.colors = {{.image = x.d32, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "as colour attachment"),
         "a depth image as a colour attachment: %s", mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}}, .depth = {.image = x.s8}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "depth attachment of format"),
         "a stencil image as the depth attachment: %s", mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}}, .stencil = {.image = x.d16}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "stencil attachment of format"),
         "a depth image as the stencil attachment: %s", mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}}, .depth = {.image = x.d32_memoryless, .load = MM_LOAD_LOAD}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "memoryless depth attachment cannot be loaded"),
         "a memoryless depth buffer loaded: %s", mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}},
                               .depth = {.image = x.d32_memoryless, .store = MM_STORE_STORE}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "cannot be stored"),
         "a memoryless depth buffer stored: %s", mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}},
                               .depth = {.image = x.d32, .load = MM_LOAD_CLEAR, .clear_depth = 2.0f}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "outside 0..1"), "a depth clear of 2: %s",
         mm_last_error());
   bad = (struct mm_pass_desc){.colors = {{.image = x.color}}, .depth = {.image = x.d32}, .width = 2 * W};
   CHECK(!mm_pass_begin(x.dev, &bad), "a pass wider than its depth buffer");
   bad = (struct mm_pass_desc){.colors = {{0}, {.image = x.color}}, .depth = {.image = x.d32}};
   CHECK(!mm_pass_begin(x.dev, &bad) && strstr(mm_last_error(), "and not 0"),
         "colour attachment 1 without 0 in a depth pass: %s", mm_last_error());

   /* a pipeline's depth/stencil formats are the pass's, both ways */
   struct mm_pass_desc pd = {.colors = {{.image = x.color, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}},
                             .depth = {.image = x.d32, .load = MM_LOAD_CLEAR}};
   struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
   CHECK(pass, "pass: %s", mm_last_error());
   if (pass && pipe && plain) {
      struct mm_draw d = zdraw(&x, plain);
      CHECK(!mm_pass_draw(pass, &d) && strstr(mm_last_error(), "depth or stencil attachment format"),
            "a pipeline without depth drew into a pass with it: %s", mm_last_error());
      d = zdraw(&x, pipe);
      CHECK(mm_pass_draw(pass, &d), "the matching pipeline: %s", mm_last_error());
   }
   struct mm_pass_desc cd = {.colors = {{.image = x.color, .load = MM_LOAD_LOAD, .store = MM_STORE_STORE}}};
   struct mm_pass *cpass = mm_pass_begin(x.dev, &cd);
   CHECK(cpass, "colour pass: %s", mm_last_error());
   if (cpass && pipe) {
      struct mm_draw d = zdraw(&x, pipe);
      CHECK(!mm_pass_draw(cpass, &d) && strstr(mm_last_error(), "depth or stencil attachment format"),
            "a pipeline with depth drew into a pass without it: %s", mm_last_error());
   }
   /* a pass with depth is never merged with another */
   if (pass && cpass) {
      struct mm_pass *again = mm_pass_begin(x.dev, &pd);
      CHECK(again && !mm_pass_same_targets(pass, again), "two passes with depth count as the same targets");
      mm_pass_destroy(again);
   }
   mm_pass_destroy(pass);
   mm_pass_destroy(cpass);

   /* the switch off: every way in refuses, and the colour-only path is what it was */
   unsetenv("MM_DEPTH");
   mm_switches_reread();
   CHECK(!mm_switch_depth(), "the switch reads on without MM_DEPTH");
   CHECK(!mm_image_new(x.dev, FMT_D32F, W, H, x.d32_bo.gpu, W * 4) && strstr(mm_last_error(), "MTLPixelFormat 252"),
         "switch off: a depth image: %s", mm_last_error());
   CHECK(!mm_image_new(x.dev, FMT_S8, W, H, x.s8_bo.gpu, W), "switch off: a stencil image");
   CHECK(!zpipeline(&x, MM_FMT_BGRA8_UNORM, FMT_D32F, 0) && strstr(mm_last_error(), "MM_DEPTH=1"),
         "switch off: a pipeline with depth: %s", mm_last_error());
   CHECK(!zpipeline(&x, 0, FMT_D16, 0), "switch off: a depth-only pipeline");
   CHECK(!mm_pass_begin(x.dev, &pd) && strstr(mm_last_error(), "MM_DEPTH=1"), "switch off: a pass with depth: %s",
         mm_last_error());
   struct mm_pass_desc none = {.depth = {.image = x.d16}};
   CHECK(!mm_pass_begin(x.dev, &none), "switch off: a depth-only pass");
   struct mm_pipeline *off = zpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 0);
   CHECK(off && off->fs_rsd == plain->fs_rsd + 0 * 0 ? true : off != NULL, "switch off: a colour pipeline: %s",
         mm_last_error());
   if (off && plain)
      CHECK(!memcmp(off->fs_rsd_cpu, plain->fs_rsd_cpu, pan_size(RENDERER_STATE) + pan_size(BLEND)),
            "the colour pipeline's state differs with the switch on and off");
   mm_pipeline_destroy(off);
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();

   mm_pipeline_destroy(pipe);
   mm_pipeline_destroy(plain);
   zfix_finish(&x);
}

void
mm_test_depth(void)
{
   const char *before = getenv("MM_DEPTH");
   char *keep = before ? strdup(before) : NULL;
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();
   CHECK(mm_switch_depth(), "MM_DEPTH=1 does not turn the switch on");
   test_depth_stencil();
   test_depth_only();
   test_no_attachments();
   test_depth_load();
   test_depth_sampled();
   test_depth_refusals();
   mm_test_depth_abi();
   if (keep)
      setenv("MM_DEPTH", keep, 1);
   else
      unsetenv("MM_DEPTH");
   free(keep);
   mm_switches_reread();
   CHECK(before || !mm_switch_depth(), "the switch stays on after the depth tests");
}
