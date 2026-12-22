/* SPDX-License-Identifier: MIT */
/*
 * The encoder's job chains on the fake GPU, checked three ways:
 *   1. Mesa's pandecode decodes every chain without a complaint (in a child: a wild pointer may crash it);
 *   2. structure: the chain's links and dependencies, every descriptor pointer inside a live buffer, and the
 *      descriptors unpacked and compared with what the pass asked for (size, target, pitch, clear, tiler context,
 *      vertex buffers, shaders);
 *   3. mutation twins: the same checks over deliberately broken copies must fail, so a check that cannot fail
 *      does not pass for one that holds.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"
#include "mmt_tables.h"
#include "genxml/decode.h"
#include "pan_samples.h"
#include "lib/pan_format.h"
#include "lib/pan_shader.h"
#include "lib/pan_encoder.h"
#include "lib/pan_earlyzs.h"
#include "lib/pan_blend.h"

#define W 256
#define H 128

/* ---- structural checks ---------------------------------------------------------------------------------------- */

struct checker {
   struct mm_fake_gpu *f;
   bool quiet; /* a mutation twin: problems are expected, not printed */
   unsigned problems;
};

#define PROBLEM(c, ...)                                                                                        \
   do {                                                                                                         \
      (c)->problems++;                                                                                          \
      if (!(c)->quiet) {                                                                                        \
         fprintf(stderr, "  chain: ");                                                                          \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

static const void *
at(struct checker *c, uint64_t va, uint64_t size, const char *what)
{
   const void *p = va ? mm_fake_gpu_cpu(c->f, va, size) : NULL;
   if (!p)
      PROBLEM(c, "%s at 0x%llx (+%llu) is outside every buffer", what, (unsigned long long)va,
              (unsigned long long)size);
   return p;
}

static void
in_code(struct checker *c, uint64_t va, const char *what)
{
   const struct mm_bo *bo = mm_fake_gpu_find(c->f, va & ~0xfull, 16);
   if (!bo || !bo->exec)
      PROBLEM(c, "%s at 0x%llx is not in an executable buffer", what, (unsigned long long)va);
}

struct expect {
   uint64_t target, vbo, vbo_size, texture;
   uint32_t row_pitch, stride;
   uint32_t clear_word; /* RT_CLEAR.color_0 */
   uint32_t first;      /* the draw's first vertex */
   bool draws;
   bool load;           /* MTLLoadActionLoad of colour 0: a pre-frame shader reading the target */
};

/* The colour load's pre-frame DRAW: Mesa's load shader in code, one texture (the target itself), a nearest sampler,
 * an opaque BLEND into target 0, the whole render area in its push uniforms, clean tiles not written back. */
static void
check_preload(struct checker *c, uint64_t dcds, const struct mm_pass_stats *st, const struct expect *e)
{
   const void *dp = at(c, dcds, 3 * pan_size(DRAW), "frame shader DCDs");
   if (!dp)
      return;
   pan_cast_and_unpack(dp, DRAW, d);
   const uint8_t *rsd = at(c, d.state, pan_size(RENDERER_STATE) + pan_size(BLEND), "the load's renderer state");
   if (rsd) {
      pan_cast_and_unpack(rsd, RENDERER_STATE, r);
      in_code(c, r.shader.shader, "the load's shader");
      if ((r.shader.shader & ~0xfull) != st->frame_shader)
         PROBLEM(c, "the load's shader 0x%llx is not the pass's 0x%llx", (unsigned long long)r.shader.shader,
                 (unsigned long long)st->frame_shader);
      if (r.shader.texture_count != 1 || r.shader.sampler_count != 1)
         PROBLEM(c, "the load reads %u textures, %u samplers", r.shader.texture_count, r.shader.sampler_count);
      if (r.properties.zs_update_operation != MALI_PIXEL_KILL_FORCE_EARLY)
         PROBLEM(c, "the load's Z/S update is not forced early (it skips ATEST)");
      pan_cast_and_unpack(rsd + pan_size(RENDERER_STATE), BLEND, bl);
      if (bl.internal.mode != MALI_BLEND_MODE_OPAQUE || bl.internal.fixed_function.rt != 0 ||
          bl.equation.color_mask != 0xf ||
          bl.internal.fixed_function.conversion.register_format != MALI_REGISTER_FILE_FORMAT_F32)
         PROBLEM(c, "the load's BLEND: mode %u, rt %u, mask 0x%x, register format %u", bl.internal.mode,
                 bl.internal.fixed_function.rt, bl.equation.color_mask,
                 bl.internal.fixed_function.conversion.register_format);
   }
   const void *t = at(c, d.textures, pan_size(TEXTURE), "the load's texture");
   if (t) {
      pan_cast_and_unpack(t, TEXTURE, tex);
      const uint64_t *surf = at(c, tex.surfaces, 16, "the load's texture surfaces");
      if (tex.width != W || tex.height != H || (surf && surf[0] != e->target))
         PROBLEM(c, "the load reads a %ux%u texture at 0x%llx, not the %ux%u target at 0x%llx", tex.width, tex.height,
                 surf ? (unsigned long long)surf[0] : 0ull, W, H, (unsigned long long)e->target);
   }
   const void *sp = at(c, d.samplers, pan_size(SAMPLER), "the load's sampler");
   if (sp) {
      pan_cast_and_unpack(sp, SAMPLER, smp);
      if (!smp.minify_nearest || !smp.magnify_nearest || smp.normalized_coordinates)
         PROBLEM(c, "the load's sampler filters or normalizes");
   }
   const uint16_t *area = at(c, d.push_uniforms, 8, "the load's push uniforms");
   if (area && (area[0] || area[1] || area[2] != W - 1 || area[3] != H - 1))
      PROBLEM(c, "the load's render area %u,%u..%u,%u", area[0], area[1], area[2], area[3]);
   at(c, d.thread_storage, pan_size(LOCAL_STORAGE), "the load's local storage");
   const void *vp = at(c, d.viewport, pan_size(VIEWPORT), "the load's viewport");
   if (vp) {
      pan_cast_and_unpack(vp, VIEWPORT, v);
      if (v.scissor_minimum_x || v.scissor_minimum_y || v.scissor_maximum_x < W - 1 || v.scissor_maximum_y < H - 1)
         PROBLEM(c, "the load's scissor %u,%u..%u,%u", v.scissor_minimum_x, v.scissor_minimum_y,
                 v.scissor_maximum_x, v.scissor_maximum_y);
   }
   if (!d.clean_fragment_write)
      PROBLEM(c, "the load's DRAW writes clean tiles back");
}

static void
check_draw(struct checker *c, const void *job, const char *what, bool vertex, const struct expect *e)
{
   const unsigned off = vertex ? pan_section_offset(COMPUTE_JOB, DRAW) : pan_section_offset(TILER_JOB, DRAW);
   struct MALI_DRAW d;
   MALI_DRAW_unpack((const struct mali_draw_packed *)((const uint8_t *)job + off), &d);

   const void *rsd = at(c, d.state, pan_size(RENDERER_STATE), "renderer state");
   if (rsd) {
      pan_cast_and_unpack(rsd, RENDERER_STATE, r);
      in_code(c, r.shader.shader, vertex ? "vertex shader" : "fragment shader");
   }
   at(c, d.thread_storage, pan_size(LOCAL_STORAGE), "local storage");
   at(c, d.varyings, pan_size(ATTRIBUTE), "varyings");
   at(c, d.varying_buffers, pan_size(ATTRIBUTE_BUFFER), "varying buffers");
   if (d.offset_start != e->first)
      PROBLEM(c, "%s job starts at vertex %lld, the draw at %u", what, (long long)d.offset_start, e->first);
   if (vertex) {
      /* The vertex job writes positions through its varying records; position and viewport are the tiler's. */
      if (d.position || d.viewport)
         PROBLEM(c, "the vertex job has a position buffer or viewport");
      at(c, d.push_uniforms, 32, "push uniforms (viewport transform)");
      const void *ab = at(c, d.attribute_buffers, 2 * pan_size(ATTRIBUTE_BUFFER), "attribute buffers");
      const void *a = at(c, d.attributes, 2 * pan_size(ATTRIBUTE), "attributes");
      if (ab && a) {
         pan_cast_and_unpack(ab, ATTRIBUTE_BUFFER, b0);
         pan_cast_and_unpack(a, ATTRIBUTE, a0);
         pan_cast_and_unpack((const uint8_t *)a + pan_size(ATTRIBUTE), ATTRIBUTE, a1);
         if (b0.pointer + a0.offset != e->vbo)
            PROBLEM(c, "attribute 0 reads 0x%llx, the vertex buffer is at 0x%llx",
                    (unsigned long long)(b0.pointer + a0.offset), (unsigned long long)e->vbo);
         if (b0.pointer + a1.offset != e->vbo + 8)
            PROBLEM(c, "attribute 1 reads 0x%llx, not the vertex buffer + 8", (unsigned long long)(b0.pointer + a1.offset));
         if (b0.stride != e->stride)
            PROBLEM(c, "vertex stride %llu, not %u", (unsigned long long)b0.stride, e->stride);
         if (b0.pointer + b0.size > e->vbo + e->vbo_size || !at(c, b0.pointer, b0.size, "vertex buffer"))
            PROBLEM(c, "the vertex buffer record runs past the buffer");
         pan_cast_and_unpack((const uint8_t *)ab + pan_size(ATTRIBUTE_BUFFER), ATTRIBUTE_BUFFER, b1);
         if (b1.pointer || b1.size)
            PROBLEM(c, "no empty attribute buffer after the last one");
      }
   } else {
      at(c, d.position, 16 * 4, "position buffer");
      at(c, d.viewport, pan_size(VIEWPORT), "viewport");
      const void *t = at(c, d.textures, pan_size(TEXTURE), "texture table");
      at(c, d.samplers, pan_size(SAMPLER), "sampler table");
      if (t) {
         pan_cast_and_unpack(t, TEXTURE, tex);
         if (tex.width != 64 || tex.height != 64)
            PROBLEM(c, "the texture is %ux%u, not 64x64", tex.width, tex.height);
         const uint64_t *surf = at(c, tex.surfaces, 16, "texture surfaces");
         if (surf && surf[0] != e->texture)
            PROBLEM(c, "the texture's surface is 0x%llx, the texture is at 0x%llx", (unsigned long long)surf[0],
                    (unsigned long long)e->texture);
      }
   }
}

/* The vertex/tiler chain: vertex then tiler jobs, each tiler job depending on its vertex job, indices 1.., next
 * links inside buffers, the tiler context the pass's. Returns the number of jobs. */
static unsigned
check_vtc(struct checker *c, uint64_t jc, const struct mm_pass_stats *st, const struct expect *e)
{
   unsigned n = 0;
   uint32_t last_vertex = 0;
   for (uint64_t va = jc; va; n++) {
      const void *job = at(c, va, pan_size(JOB_HEADER), "job");
      if (!job || n > 64)
         break;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.index != n + 1)
         PROBLEM(c, "job %u has index %u", n, h.index);
      if (h.type == MALI_JOB_TYPE_VERTEX) {
         if (!at(c, va, pan_size(COMPUTE_JOB), "vertex job"))
            break;
         last_vertex = h.index;
         check_draw(c, job, "vertex", true, e);
      } else if (h.type == MALI_JOB_TYPE_TILER) {
         if (!at(c, va, pan_size(TILER_JOB), "tiler job"))
            break;
         if (!last_vertex || h.dependency_1 != last_vertex)
            PROBLEM(c, "tiler job %u depends on %u, not on its vertex job %u", h.index, h.dependency_1, last_vertex);
         pan_section_unpack(job, TILER_JOB, TILER, tp);
         if (tp.address != st->tiler_ctx)
            PROBLEM(c, "tiler job %u's tiler context is 0x%llx, the pass's is 0x%llx", h.index,
                    (unsigned long long)tp.address, (unsigned long long)st->tiler_ctx);
         pan_section_unpack(job, TILER_JOB, PRIMITIVE, prim);
         if (prim.draw_mode != MALI_DRAW_MODE_TRIANGLE_STRIP || prim.index_count != 4)
            PROBLEM(c, "tiler job %u draws mode %u, %llu vertices", h.index, prim.draw_mode,
                    (unsigned long long)prim.index_count);
         check_draw(c, job, "tiler", false, e);
      } else {
         PROBLEM(c, "job %u is of type %u in the vertex/tiler chain", n, h.type);
      }
      va = h.next;
   }

   const void *tc = at(c, st->tiler_ctx, pan_size(TILER_CONTEXT), "tiler context");
   if (tc) {
      pan_cast_and_unpack(tc, TILER_CONTEXT, t);
      if (t.fb_width != W || t.fb_height != H)
         PROBLEM(c, "tiler context for %ux%u", t.fb_width, t.fb_height);
      if (t.hierarchy_mask != st->tiler_hierarchy_mask || !t.hierarchy_mask)
         PROBLEM(c, "hierarchy mask 0x%x", t.hierarchy_mask);
      const void *hp = at(c, t.heap, pan_size(TILER_HEAP), "tiler heap descriptor");
      if (hp) {
         pan_cast_and_unpack(hp, TILER_HEAP, heap);
         if (!at(c, heap.base, heap.size, "tiler heap") || heap.top != heap.base + heap.size)
            PROBLEM(c, "tiler heap 0x%llx..0x%llx", (unsigned long long)heap.base, (unsigned long long)heap.top);
      }
   }
   return n;
}

/* The fragment chain: one fragment job over the whole target, its framebuffer descriptor and render target. */
static void
check_frag(struct checker *c, uint64_t jc, const struct mm_pass_stats *st, const struct expect *e)
{
   const void *job = at(c, jc, pan_size(FRAGMENT_JOB), "fragment job");
   if (!job)
      return;
   pan_section_unpack(job, FRAGMENT_JOB, HEADER, h);
   if (h.type != MALI_JOB_TYPE_FRAGMENT || h.next || h.index != 1)
      PROBLEM(c, "fragment job: type %u, index %u, next 0x%llx", h.type, h.index, (unsigned long long)h.next);
   pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, p);
   if ((p.framebuffer & ~63ull) != st->fbd)
      PROBLEM(c, "fragment job's framebuffer 0x%llx, the pass's is 0x%llx", (unsigned long long)p.framebuffer,
              (unsigned long long)st->fbd);
   if (p.bound_min_x || p.bound_min_y || p.bound_max_x != (W - 1) >> MALI_TILE_SHIFT ||
       p.bound_max_y != (H - 1) >> MALI_TILE_SHIFT)
      PROBLEM(c, "fragment bounds %u,%u..%u,%u", p.bound_min_x, p.bound_min_y, p.bound_max_x, p.bound_max_y);

   const uint8_t *fbd = at(c, p.framebuffer & ~63ull, pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET), "framebuffer");
   if (!fbd)
      return;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   if (fb.width != W || fb.height != H || fb.bound_max_x != W - 1 || fb.bound_max_y != H - 1)
      PROBLEM(c, "framebuffer %ux%u, bounds to %u,%u", fb.width, fb.height, fb.bound_max_x, fb.bound_max_y);
   if (fb.render_target_count != 1 || fb.sample_count != 1 || fb.has_zs_crc_extension)
      PROBLEM(c, "framebuffer: %u targets, %u samples, zs/crc %d", fb.render_target_count, fb.sample_count,
              fb.has_zs_crc_extension);
   if (fb.sample_locations != st->sample_positions + pan_sample_positions_offset(MALI_SAMPLE_PATTERN_SINGLE_SAMPLED))
      PROBLEM(c, "sample locations 0x%llx", (unsigned long long)fb.sample_locations);
   if (!fb.effective_tile_size || fb.effective_tile_size != st->tile_size)
      PROBLEM(c, "tile size %u (the pass chose %u)", fb.effective_tile_size, st->tile_size);
   if (fb.pre_frame_0 != (e->load ? MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT : MALI_PRE_POST_FRAME_SHADER_MODE_NEVER) ||
       fb.pre_frame_1 != MALI_PRE_POST_FRAME_SHADER_MODE_NEVER || fb.post_frame != MALI_PRE_POST_FRAME_SHADER_MODE_NEVER)
      PROBLEM(c, "frame shaders %u/%u/%u where the pass %s", fb.pre_frame_0, fb.pre_frame_1, fb.post_frame,
              e->load ? "loads colour 0 (intersect/never/never)" : "loads nothing");
   at(c, fb.frame_shader_dcds ? fb.frame_shader_dcds : st->fbd, 1, "frame shader DCDs");
   if (e->load)
      check_preload(c, fb.frame_shader_dcds, st, e);

   pan_cast_and_unpack(fbd + pan_size(FRAMEBUFFER), RGB_RENDER_TARGET, rt);
   if (!rt.write_enable || rt.writeback_buffer.base != e->target || rt.writeback_buffer.row_stride != e->row_pitch ||
       rt.writeback_block_format != MALI_BLOCK_FORMAT_LINEAR)
      PROBLEM(c, "render target: write %d to 0x%llx, %llu a row, block format %u", rt.write_enable,
              (unsigned long long)rt.writeback_buffer.base, (unsigned long long)rt.writeback_buffer.row_stride,
              rt.writeback_block_format);
   if (rt.clear.color_0 != e->clear_word)
      PROBLEM(c, "clear word 0x%llx, not 0x%x", (unsigned long long)rt.clear.color_0, e->clear_word);
   if (!at(c, rt.writeback_buffer.base, (uint64_t)e->row_pitch * H, "render target memory"))
      return;
}

/* A mutation twin: break one thing, expect the checker (and pandecode where it reads the broken thing) to see it,
 * restore. */
typedef void (*mutate_fn)(struct mm_fake_gpu *, const struct mm_pass_stats *, uint64_t vtc, uint64_t frag);

static void
mut_tiler_dependency(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
   void *t = mm_fake_gpu_cpu(f, h.next, pan_size(TILER_JOB));
   pan_section_unpack(t, TILER_JOB, HEADER, th);
   th.dependency_1 = 0;
   MALI_JOB_HEADER_pack(pan_section_ptr(t, TILER_JOB, HEADER), &th);
}

static void
mut_attribute_buffers(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, DRAW, d);
   d.attribute_buffers = 0x1000; /* below every buffer the allocator hands out */
   MALI_DRAW_pack(pan_section_ptr(v, COMPUTE_JOB, DRAW), &d);
}

static void
mut_fb_width(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *fbd = mm_fake_gpu_cpu(f, st->fbd, pan_size(FRAMEBUFFER));
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   fb.width = W / 2;
   MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);
}

static void
mut_rt_base(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *rtp = mm_fake_gpu_cpu(f, st->fbd + pan_size(FRAMEBUFFER), pan_size(RENDER_TARGET));
   pan_cast_and_unpack(rtp, RGB_RENDER_TARGET, rt);
   rt.writeback_buffer.base += 4096;
   MALI_RGB_RENDER_TARGET_pack((struct mali_rgb_render_target_packed *)rtp, &rt);
}

static void
mut_vertex_shader(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, DRAW, d);
   void *rsd = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
   pan_cast_and_unpack(rsd, RENDERER_STATE, r);
   r.shader.shader = st->fbd; /* a descriptor, not code */
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)rsd, &r);
}

struct twin {
   const char *name;
   mutate_fn fn;
   bool decode_sees_it; /* pandecode follows the broken pointer (it does not judge values) */
};

static const struct twin twins[] = {
   {"tiler job without its dependency", mut_tiler_dependency, false},
   {"attribute buffers outside memory", mut_attribute_buffers, true},
   {"framebuffer half as wide", mut_fb_width, false},
   {"render target moved", mut_rt_base, false},
   {"vertex shader pointing at data", mut_vertex_shader, false},
};

/* ---- PanVK's emission as the reference (N1d) ------------------------------------------------------------------ */

/* N1d's triangle was binned and never written: the fragment RSD's depth function was NEVER (a zero field). The draw's
 * descriptors are compared here word by word with what PanVK v6 packs for the same state -- Metal's defaults: no
 * depth/stencil attachment or test, one sample, no culling, depth clip on, viewport [0,1] -- built from the same
 * Mesa helpers and the same shader (panvk_draw_prepare_fs_rsd, panvk_vX_blend.c's emit_blend_desc,
 * panvk_emit_tiler_primitive, panvk_emit_tiler_dcd). Pointers are taken from ours: they are where things are, not how. */
static void
words_differ(struct checker *c, const char *what, const void *ours, const void *ref, unsigned bytes)
{
   const uint32_t *a = ours, *b = ref;
   for (unsigned i = 0; i < bytes / 4; i++) {
      if (a[i] != b[i])
         PROBLEM(c, "%s word %u: 0x%08x, PanVK packs 0x%08x", what, i, a[i], b[i]);
   }
}

static void
check_panvk(struct checker *c, uint64_t vtc, const struct mm_pipeline *p, unsigned vertex_count, unsigned w, unsigned h)
{
   const void *job = NULL;
   for (uint64_t va = vtc; va;) {
      const void *j = at(c, va, pan_size(JOB_HEADER), "job");
      if (!j)
         return;
      pan_section_unpack(j, COMPUTE_JOB, HEADER, hd);
      if (hd.type == MALI_JOB_TYPE_TILER) {
         job = at(c, va, pan_size(TILER_JOB), "tiler job");
         break;
      }
      va = hd.next;
   }
   if (!job)
      return;
   pan_section_unpack(job, TILER_JOB, DRAW, d);
   const struct pan_shader_info *fi = &p->fs.info;

   /* the RSD */
   const uint8_t *rsd = at(c, d.state, pan_size(RENDERER_STATE) + p->rt_count * pan_size(BLEND), "fragment RSD");
   if (!rsd)
      return;
   uint8_t rt_written = 0, rt_bound = 0;
   bool dest_read = false;
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      if (p->rt_formats[rt] == PIPE_FORMAT_NONE)
         continue;
      rt_bound |= 1u << rt;
      if ((fi->outputs_written >> (FRAG_RESULT_DATA0 + rt)) & 1 && p->blend[rt].color_mask)
         rt_written |= 1u << rt;
      dest_read |= p->blend[rt].load_destination;
   }
   struct mali_renderer_state_packed ref;
   pan_pack(&ref, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(fi, p->fs.code, &cfg);
      cfg.properties.allow_forward_pixel_to_kill =
         fi->fs.can_fpk && !(rt_bound & ~rt_written) && !fi->fs.outputs_read && !dest_read;
      const struct pan_earlyzs_state ez = pan_earlyzs_get(pan_earlyzs_analyze(fi, PAN_ARCH), false, false, true,
                                                          PAN_EARLYZS_ZS_TILEBUF_NOT_READ);
      cfg.properties.allow_forward_pixel_to_be_killed = !fi->writes_global && ez.kill != MALI_PIXEL_KILL_FORCE_LATE;
      cfg.properties.pixel_kill_operation = ez.kill;
      cfg.properties.zs_update_operation = ez.update;
      cfg.multisample_misc.multisample_enable = false;
      cfg.multisample_misc.sample_mask = 0xFFFF;
      cfg.multisample_misc.depth_function = MALI_FUNC_ALWAYS;
      cfg.multisample_misc.depth_write_mask = false;
      cfg.multisample_misc.fixed_function_near_discard = true;
      cfg.multisample_misc.fixed_function_far_discard = true;
      cfg.multisample_misc.fixed_function_depth_range_fixed = true;
      cfg.multisample_misc.shader_depth_range_fixed = true;
      cfg.stencil_mask_misc.stencil_enable = false;
      cfg.stencil_mask_misc.alpha_to_coverage = false;
      cfg.stencil_mask_misc.alpha_test_compare_function = MALI_FUNC_ALWAYS;
      cfg.stencil_mask_misc.stencil_mask_front = 0xFF; /* MTLStencilDescriptor's default masks */
      cfg.stencil_mask_misc.stencil_mask_back = 0xFF;
      cfg.stencil_front.mask = 0xFF;
      cfg.stencil_back.mask = 0xFF;
   }
   words_differ(c, "fragment RSD", rsd, &ref, pan_size(RENDERER_STATE));

   /* the blend records: emit_blend_desc without a blend shader, not dithered */
   for (unsigned rt = 0; rt < p->rt_count; rt++) {
      struct mali_blend_packed rb;
      const struct mm_blend_state *b = &p->blend[rt];
      const enum pipe_format fmt = p->rt_formats[rt];
      pan_pack(&rb, BLEND, cfg) {
         if (!(rt_written & (1u << rt))) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
            continue;
         }
         struct mali_blend_equation_packed eqp;
         memcpy(&eqp, &b->equation, sizeof(eqp));
         pan_unpack(&eqp, BLEND_EQUATION, eq);
         cfg.srgb = util_format_is_srgb(fmt);
         cfg.load_destination = b->load_destination;
         cfg.round_to_fb_precision = true;
         cfg.internal.mode = b->opaque ? MALI_BLEND_MODE_OPAQUE : MALI_BLEND_MODE_FIXED_FUNCTION;
         cfg.equation = eq;
         cfg.internal.fixed_function.num_comps = 4;
         cfg.internal.fixed_function.conversion.memory_format = GENX(pan_dithered_format_from_pipe_format)(fmt, false);
         cfg.internal.fixed_function.rt = rt;
         cfg.internal.fixed_function.conversion.register_format = pan_blend_type_from_nir(fi->bifrost.blend[rt].type);
         if (!b->opaque) {
            cfg.internal.fixed_function.alpha_zero_nop = b->alpha_zero_nop;
            cfg.internal.fixed_function.alpha_one_store = b->alpha_one_store;
         }
      }
      char what[32];
      snprintf(what, sizeof(what), "blend %u", rt);
      words_differ(c, what, rsd + pan_size(RENDERER_STATE) + rt * pan_size(BLEND), &rb, pan_size(BLEND));
   }

   /* the primitive and the draw */
   pan_section_unpack(job, TILER_JOB, PRIMITIVE, prim);
   struct mali_primitive_packed rp;
   pan_pack(&rp, PRIMITIVE, cfg) {
      cfg.draw_mode = prim.draw_mode;
      cfg.first_provoking_vertex = true;
      cfg.job_task_split = 6;
      cfg.index_type = MALI_INDEX_TYPE_NONE;
      cfg.index_count = vertex_count;
      cfg.low_depth_cull = cfg.high_depth_cull = true;
      cfg.secondary_shader = false;
   }
   words_differ(c, "primitive", pan_section_ptr((void *)job, TILER_JOB, PRIMITIVE), &rp, pan_size(PRIMITIVE));
   struct mali_draw_packed rd;
   pan_pack(&rd, DRAW, cfg) {
      cfg.front_face_ccw = d.front_face_ccw; /* the winding is checked by the pixels; the y flip is ours */
      cfg.cull_front_face = cfg.cull_back_face = false;
      cfg.position = d.position;
      cfg.state = d.state;
      cfg.attributes = d.attributes;
      cfg.attribute_buffers = d.attribute_buffers;
      cfg.viewport = d.viewport;
      cfg.varyings = d.varyings;
      cfg.varying_buffers = d.varying_buffers;
      cfg.thread_storage = d.thread_storage;
      cfg.offset_start = d.offset_start;
      cfg.instance_size = 1;
      const unsigned per_prim = prim.draw_mode == MALI_DRAW_MODE_TRIANGLES || prim.draw_mode == MALI_DRAW_MODE_TRIANGLE_STRIP ? 3 : 2;
      cfg.instance_primitive_size = pan_padded_vertex_count(DIV_ROUND_UP(vertex_count, per_prim));
      cfg.uniform_buffers = d.uniform_buffers;
      cfg.push_uniforms = d.push_uniforms;
      cfg.textures = d.textures;
      cfg.samplers = d.samplers;
   }
   words_differ(c, "tiler draw", pan_section_ptr((void *)job, TILER_JOB, DRAW), &rd, pan_size(DRAW));

   /* the viewport: the whole target, depth [0, 1] */
   const void *vp = at(c, d.viewport, pan_size(VIEWPORT), "viewport");
   struct mali_viewport_packed rv;
   pan_pack(&rv, VIEWPORT, cfg) {
      cfg.scissor_minimum_x = 0;
      cfg.scissor_minimum_y = 0;
      cfg.scissor_maximum_x = w - 1;
      cfg.scissor_maximum_y = h - 1;
      cfg.minimum_z = 0;
      cfg.maximum_z = 1;
   }
   if (vp)
      words_differ(c, "viewport", vp, &rv, pan_size(VIEWPORT));
}

static void
mut_depth_never(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
   void *t = mm_fake_gpu_cpu(f, h.next, pan_size(TILER_JOB));
   pan_section_unpack(t, TILER_JOB, DRAW, d);
   void *rsd = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
   pan_cast_and_unpack(rsd, RENDERER_STATE, r);
   r.multisample_misc.depth_function = MALI_FUNC_NEVER; /* N1d's */
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)rsd, &r);
}

static void
mut_overdraw_alpha0(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
   void *t = mm_fake_gpu_cpu(f, h.next, pan_size(TILER_JOB));
   pan_section_unpack(t, TILER_JOB, DRAW, d);
   void *rsd = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
   pan_cast_and_unpack(rsd, RENDERER_STATE, r);
   r.multisample_misc.overdraw_alpha0 = true; /* an opaque target's alpha-0 pixels dropped */
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)rsd, &r);
}

static void
mut_viewport_z(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *v = mm_fake_gpu_cpu(f, vtc, pan_size(COMPUTE_JOB));
   pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
   void *t = mm_fake_gpu_cpu(f, h.next, pan_size(TILER_JOB));
   pan_section_unpack(t, TILER_JOB, DRAW, d);
   void *vp = mm_fake_gpu_cpu(f, d.viewport, pan_size(VIEWPORT));
   pan_cast_and_unpack(vp, VIEWPORT, cfg);
   cfg.minimum_z = 0.5f; /* z = 0 clipped */
   MALI_VIEWPORT_pack((struct mali_viewport_packed *)vp, &cfg);
}

static const struct twin panvk_twins[] = {
   {"depth function NEVER (N1d)", mut_depth_never, false},
   {"overdraw alpha0 on an opaque target", mut_overdraw_alpha0, false},
   {"viewport depth range excluding z 0", mut_viewport_z, false},
};

/* ---- the passes ----------------------------------------------------------------------------------------------- */

struct fixture {
   struct mm_fake_gpu *f;
   struct mm_device *dev;
   struct mm_bo target, vbo, tex;
   struct mm_image *rt, *texture;
   struct mm_sampler *sampler;
};

static bool
fixture_init(struct fixture *x)
{
   memset(x, 0, sizeof(*x));
   x->f = mm_fake_gpu_new();
   struct mm_gpu *g = &x->f->gpu;
   x->dev = mm_device_new(g);
   CHECK(x->dev, "device: %s", mm_last_error());
   if (!x->dev)
      return false;
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "target", &x->target), "target");
   CHECK(g->ops->bo_new(g->impl, 4096, false, "vertices", &x->vbo), "vbo");
   CHECK(g->ops->bo_new(g->impl, 64 * 4 * 64, false, "texture", &x->tex), "texture");
   x->rt = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W, H, x->target.gpu, W * 4);
   x->texture = mm_image_new(x->dev, MM_FMT_RGBA8_UNORM, 64, 64, x->tex.gpu, 64 * 4);
   x->sampler = mm_sampler_new(x->dev, 1, 1, 0, 0);
   CHECK(x->rt && x->texture && x->sampler, "images/sampler: %s", mm_last_error());
   /* A strip over the whole target: (pos.xy, uv) per vertex. */
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   memcpy(x->vbo.cpu, v, sizeof(v));
   return x->rt && x->texture && x->sampler;
}

static void
fixture_finish(struct fixture *x)
{
   mm_sampler_destroy(x->sampler);
   mm_image_destroy(x->rt);
   mm_image_destroy(x->texture);
   mm_device_destroy(x->dev);
   mm_fake_gpu_destroy(x->f);
}

/* What the GPU's tiler does to a pass's heap descriptor, done by hand (the fake GPU runs no jobs): the bottom moved up
 * by USED bytes. The raw word the driver reads is checked against genxml's field. */
static bool
heap_mark_pass(struct fixture *x, uint64_t used, bool gpu_done)
{
   struct mm_pass_desc pd = {.colors = {{.image = x->rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear = {0, 0, 0, 1}}}};
   struct mm_pass *pass = mm_pass_begin(x->dev, &pd);
   if (!pass)
      return false;
   uint64_t vtc = 0, frag = 0;
   bool ok = mm_pass_end(pass, &vtc, &frag);
   pan_unpack((const struct mali_tiler_heap_packed *)pass->tiler_heap_desc.cpu, TILER_HEAP, h);
   uint64_t raw = 0;
   memcpy(&raw, (const char *)pass->tiler_heap_desc.cpu + 16, 8);
   ok = ok && h.bottom == x->dev->tiler_heap.gpu && raw == h.bottom && h.base == h.bottom &&
        h.top == h.base + x->dev->tiler_heap.size;
   const uint64_t bottom = x->dev->tiler_heap.gpu + used;
   memcpy((char *)pass->tiler_heap_desc.cpu + 16, &bottom, 8);
   mm_pass_destroy_done(pass, gpu_done);
   return ok;
}

/* The property of the twin: after passes that used 200, 96 and 40 KiB the high-water mark is 200 KiB */
static bool
heap_mark_keeps_most(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return false;
   bool ok = heap_mark_pass(&x, 200u << 10, true) && heap_mark_pass(&x, 96u << 10, true) &&
             heap_mark_pass(&x, 40u << 10, true);
   struct mm_heap_stats hs;
   mm_device_heap_stats(x.dev, &hs);
   ok = ok && hs.high_water == (200u << 10) && hs.last_used == (40u << 10) && hs.measured == 3;
   fixture_finish(&x);
   return ok;
}

static void
test_heap_mark(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_heap_stats hs;
   char line[256] = "";
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.measured == 0 && hs.high_water == 0 && !mm_device_heap_line(x.dev, line, sizeof(line)),
         "no pass read yet: no high-water mark, no line");
   CHECK(heap_mark_pass(&x, 0, true), "a pass whose bottom did not move: %s", mm_last_error());
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.measured == 0, "is not counted (a clear runs no tiler)");
   CHECK(heap_mark_pass(&x, 80u << 10, false), "a pass that did not complete: %s", mm_last_error());
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.measured == 0, "is not believed (%llu)", (unsigned long long)hs.measured);
   CHECK(heap_mark_pass(&x, 80u << 10, true) && heap_mark_pass(&x, 202u << 10, true) && heap_mark_pass(&x, 33u << 10, true),
         "three completed passes: %s", mm_last_error());
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.high_water == (202u << 10) && hs.last_used == (33u << 10) && hs.measured == 3,
         "the high-water mark is the most of them (%llu bytes, last %llu, %llu read)",
         (unsigned long long)hs.high_water, (unsigned long long)hs.last_used, (unsigned long long)hs.measured);
   CHECK(mm_device_heap_line(x.dev, line, sizeof(line)) &&
            !strcmp(line, "mali-metal: tiler heap: high-water 202 KiB of 16 MiB (the last pass 33 KiB; 3 passes read; "
                          "made 1 times, given back 0)"),
         "the line: \"%s\"", line);
   /* a bottom outside the heap is not believed */
   CHECK(heap_mark_pass(&x, (uint64_t)x.dev->tiler_heap.size + 4096, true), "a pass with a bottom past the heap's top");
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.high_water == (202u << 10) && hs.measured == 3, "is not counted");
   CHECK(heap_mark_pass(&x, x.dev->tiler_heap.size, true), "a pass that filled the heap");
   mm_device_heap_stats(x.dev, &hs);
   CHECK(hs.high_water == x.dev->tiler_heap.size && hs.measured == 4, "is: the mark is the whole heap");
   fixture_finish(&x);

   CHECK(heap_mark_keeps_most(), "200, 96, 40 KiB: the mark is 200 KiB");
   mm_heap_mark_mutation = 1;
   CHECK(!heap_mark_keeps_most(), "twin: with the last pass's use kept, the mark is not the most");
   mm_heap_mark_mutation = 0;
   CHECK(heap_mark_keeps_most(), "and without the twin it is again");
}

static void
test_clear(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear = {0.25f, 0.5f, 0.75f, 1}}}};
   struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
   CHECK(pass, "begin: %s", mm_last_error());
   uint64_t vtc = 1, frag = 0;
   CHECK(pass && mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
   CHECK(vtc == 0 && frag, "a clear is a fragment chain only (vtc 0x%llx frag 0x%llx)", (unsigned long long)vtc,
         (unsigned long long)frag);
   struct mm_pass_stats st;
   mm_pass_get_stats(pass, &st);
   CHECK(st.draws == 0 && st.jobs == 1, "clear: %u draws, %u jobs", st.draws, st.jobs);

   char *text = NULL;
   CHECK(mm_test_decode(x.f, frag, &text), "pandecode of the clear:\n%s", text);
   mm_test_dump("clear", text);
   CHECK(strstr(text, "Fragment Job") || strstr(text, "FRAGMENT"), "no fragment job decoded");
   /* N1c: without clean tile writes the GPU writes back only the tiles a primitive touched -- a clear, none */
   CHECK(strstr(text, "Clean Tile Write Enable: true"), "a clear without clean tile writes writes nothing back");
   free(text);

   /* Clear (r,g,b,a) = (.25,.5,.75,1): the tile buffer holds RGBA, R in the low byte, whatever the target's order
    * (the BGRA swizzle is the writeback's). */
   struct expect e = {.target = x.target.gpu, .row_pitch = W * 4, .clear_word = 0xffbf8040};
   struct checker c = {.f = x.f};
   check_frag(&c, frag, &st, &e);
   CHECK(c.problems == 0, "the clear's fragment chain has %u problems", c.problems);

   mm_pass_destroy(pass);
   fixture_finish(&x);
}

static void
test_textured_draw(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV,
      .fs = MM_FS_TEXTURED,
      .color_formats = {MM_FMT_BGRA8_UNORM},
      .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}},
      .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
   CHECK(pipe, "pipeline: %s", mm_last_error());
   if (!pipe) {
      fixture_finish(&x);
      return;
   }
   CHECK(mm_pipeline_vs_size(pipe) && mm_pipeline_fs_size(pipe), "empty shaders");

   struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear = {0, 0, 0, 1}}}};
   struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
   struct mm_draw d = {
      .pipeline = pipe,
      .primitive = MM_PRIM_TRIANGLE_STRIP,
      .vertex_count = 4,
      .vertex_buffers = {x.vbo.gpu},
      .vertex_buffer_size = {64},
      .textures = {x.texture},
      .samplers = {x.sampler},
      .texture_count = 1,
      .sampler_count = 1,
   };
   CHECK(pass && mm_pass_draw(pass, &d), "draw: %s", mm_last_error());
   uint64_t vtc = 0, frag = 0;
   CHECK(pass && mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
   CHECK(vtc && frag, "a draw makes both chains");
   CHECK(!mm_pass_draw(pass, &d), "a draw after the end is refused");
   struct mm_pass_stats st;
   mm_pass_get_stats(pass, &st);
   CHECK(st.draws == 1 && st.jobs == 3, "draw pass: %u draws, %u jobs", st.draws, st.jobs);

   char *text = NULL;
   CHECK(mm_test_decode(x.f, vtc, &text), "pandecode of the vertex/tiler chain:\n%s", text);
   mm_test_dump("vertex/tiler", text);
   CHECK(strstr(text, "Vertex") && strstr(text, "Tiler"), "vertex and tiler jobs not both decoded");
   free(text);
   CHECK(mm_test_decode(x.f, frag, &text), "pandecode of the fragment chain:\n%s", text);
   mm_test_dump("fragment", text);
   free(text);

   struct expect e = {
      .target = x.target.gpu, .row_pitch = W * 4, .clear_word = 0xff000000, .vbo = x.vbo.gpu,
      .vbo_size = x.vbo.size, .texture = x.tex.gpu, .stride = 16, .draws = true,
   };
   struct checker c = {.f = x.f};
   unsigned jobs = check_vtc(&c, vtc, &st, &e);
   check_frag(&c, frag, &st, &e);
   CHECK(jobs == 2 && c.problems == 0, "the draw's chains: %u jobs, %u problems", jobs, c.problems);

   /* The twins. */
   for (unsigned i = 0; i < ARRAY_SIZE(twins); i++) {
      uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (x.f->live[b]) {
            saved[b] = malloc(x.f->bos[b].size);
            memcpy(saved[b], x.f->bos[b].cpu, x.f->bos[b].size);
         }
      }
      twins[i].fn(x.f, &st, vtc, frag);
      struct checker t = {.f = x.f, .quiet = true};
      check_vtc(&t, vtc, &st, &e);
      check_frag(&t, frag, &st, &e);
      CHECK(t.problems > 0, "twin \"%s\": the checks did not see it", twins[i].name);
      if (twins[i].decode_sees_it) {
         bool clean = mm_test_decode(x.f, vtc, &text);
         CHECK(!clean, "twin \"%s\": pandecode did not see it", twins[i].name);
         free(text);
      }
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (saved[b]) {
            memcpy(x.f->bos[b].cpu, saved[b], x.f->bos[b].size);
            free(saved[b]);
         }
      }
   }
   struct checker again = {.f = x.f};
   check_vtc(&again, vtc, &st, &e);
   check_frag(&again, frag, &st, &e);
   CHECK(again.problems == 0, "restored chains: %u problems", again.problems);

   /* PanVK's emission for the same draw, word by word, and its twins */
   struct checker pk = {.f = x.f};
   check_panvk(&pk, vtc, pipe, 4, W, H);
   CHECK(pk.problems == 0, "the draw differs from PanVK's emission in %u words", pk.problems);
   for (unsigned i = 0; i < ARRAY_SIZE(panvk_twins); i++) {
      uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (x.f->live[b]) {
            saved[b] = malloc(x.f->bos[b].size);
            memcpy(saved[b], x.f->bos[b].cpu, x.f->bos[b].size);
         }
      }
      panvk_twins[i].fn(x.f, &st, vtc, frag);
      struct checker t = {.f = x.f, .quiet = true};
      check_panvk(&t, vtc, pipe, 4, W, H);
      CHECK(t.problems > 0, "twin \"%s\": the PanVK comparison did not see it", panvk_twins[i].name);
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (saved[b]) {
            memcpy(x.f->bos[b].cpu, saved[b], x.f->bos[b].size);
            free(saved[b]);
         }
      }
   }

   /* setVertexBytes: (CoreAnimation's quads): no GPU address, the bytes; the pass copies them into its own memory and
    * the attribute buffer points there. */
   {
      struct mm_pass *p3 = mm_pass_begin(x.dev, &pd);
      struct mm_draw vb = d;
      uint8_t bytes[64];
      memcpy(bytes, x.vbo.cpu, sizeof(bytes));
      vb.vertex_buffers[0] = 0;
      vb.vertex_bytes[0] = bytes;
      uint64_t vtc3 = 0, frag3 = 0;
      bool ok = p3 && mm_pass_draw(p3, &vb) && mm_pass_end(p3, &vtc3, &frag3);
      CHECK(ok, "a draw from vertex bytes: %s", mm_last_error());
      if (ok) {
         memset(bytes, 0, sizeof(bytes)); /* copied at the draw, not read later */
         void *v = mm_fake_gpu_cpu(x.f, vtc3, pan_size(COMPUTE_JOB));
         pan_section_unpack(v, COMPUTE_JOB, DRAW, dr);
         void *ab = mm_fake_gpu_cpu(x.f, dr.attribute_buffers, pan_size(ATTRIBUTE_BUFFER));
         pan_unpack((struct mali_attribute_buffer_packed *)ab, ATTRIBUTE_BUFFER, b0);
         const void *copy = mm_fake_gpu_cpu(x.f, b0.pointer, 64);
         CHECK(b0.pointer && b0.pointer != x.vbo.gpu && b0.size >= 64 && copy && !memcmp(copy, x.vbo.cpu, 64),
               "vertex bytes: attribute buffer 0x%llx (%u bytes) holds a copy of the vertices",
               (unsigned long long)b0.pointer, (unsigned)b0.size);
         char *t3 = NULL;
         CHECK(mm_test_decode(x.f, vtc3, &t3), "vertex bytes: the chain decodes clean:\n%s", t3 ? t3 : "");
         free(t3);
      }
      if (p3)
         mm_pass_destroy(p3);
   }

   /* Refusals the encoder owes the fallback: a primitive type past Metal's, unbound vertex buffers, a missing
    * texture (points draw since N11: test_n10's test_points). */
   struct mm_pass *p2 = mm_pass_begin(x.dev, &pd);
   struct mm_draw bad = d;
   bad.primitive = 7;
   CHECK(!mm_pass_draw(p2, &bad), "primitive 7 refused");
   bad = d;
   bad.vertex_buffers[0] = 0;
   CHECK(!mm_pass_draw(p2, &bad), "an unbound vertex buffer refused");
   bad = d;
   bad.texture_count = 0;
   CHECK(!mm_pass_draw(p2, &bad), "a missing texture refused");
   mm_pass_destroy(p2);

   mm_pass_destroy(pass);
   mm_pipeline_destroy(pipe);
   fixture_finish(&x);
}

/* Metal's premultiplied "over" (CoreAnimation's layers: one, one minus source alpha) through mali-metal/tables onto
 * the fixed-function unit: the fragment RSD's BLEND says FIXED_FUNCTION, reads the destination, carries the table's
 * equation; blending off with a partial write mask keeps the channels it must. */
static void
test_blended_draw(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mmt_pixel_format_info fi;
   struct mmt_blend_result over, masked;
   CHECK(mmt_pixel_format(MM_FMT_BGRA8_UNORM, &fi) && fi.blendable_hw, "BGRA8 blendable");
   CHECK(mmt_blend_translate(true, MMT_MTL_BLEND_OPERATION_ADD, MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA, MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE, MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_COLOR_WRITE_MASK_ALL, true, false, &over) &&
            !over.needs_shader && !over.opaque && over.load_destination,
         "premultiplied over: fixed function, reads the destination");
   CHECK(mmt_blend_translate(false, 0, 1, 0, 0, 1, 0, MMT_MTL_COLOR_WRITE_MASK_RED | MMT_MTL_COLOR_WRITE_MASK_ALPHA,
                             true, false, &masked) && !masked.needs_shader && masked.mali_color_mask == 0x9,
         "a write mask of red and alpha: Mali mask 0x%x", masked.mali_color_mask);
   const struct mmt_blend_result *cases[2] = {&over, &masked};
   for (unsigned k = 0; k < 2; k++) {
      const struct mmt_blend_result *br = cases[k];
      struct mm_pipeline_desc pdesc = {
         .vs = MM_VS_POS_UV,
         .fs = MM_FS_TEXTURED,
         .color_formats = {MM_FMT_BGRA8_UNORM},
         .attribute_count = 2,
         .attributes = {{29, 0, 0}, {29, 8, 0}},
         .buffer_stride = {16},
         .blend = {{.set = true, .equation = br->equation_word, .color_mask = br->mali_color_mask,
                   .opaque = br->opaque, .load_destination = br->load_destination,
                   .alpha_zero_nop = br->alpha_zero_nop, .alpha_one_store = br->alpha_one_store}},
      };
      struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
      CHECK(pipe, "blended pipeline: %s", mm_last_error());
      if (!pipe)
         break;
      struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
      struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
      struct mm_draw d = {
         .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
         .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
         .textures = {x.texture}, .samplers = {x.sampler}, .texture_count = 1, .sampler_count = 1,
      };
      uint64_t vtc = 0, frag = 0;
      CHECK(pass && mm_pass_draw(pass, &d), "blended draw: %s", mm_last_error());
      CHECK(pass && mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      char *text = NULL;
      CHECK(vtc && mm_test_decode(x.f, vtc, &text), "pandecode of the blended draw:\n%s", text);
      mm_test_dump("blended vertex/tiler", text);
      free(text);
      /* the tiler job's draw: its renderer state is the fragment shader's, the BLEND record right after it */
      void *v = vtc ? mm_fake_gpu_cpu(x.f, vtc, pan_size(COMPUTE_JOB)) : NULL;
      if (v) {
         pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
         void *t = mm_fake_gpu_cpu(x.f, h.next, pan_size(TILER_JOB));
         pan_section_unpack(t, TILER_JOB, DRAW, td);
         const uint8_t *rsd = mm_fake_gpu_cpu(x.f, td.state, pan_size(RENDERER_STATE) + pan_size(BLEND));
         CHECK(rsd, "the fragment RSD and BLEND");
         if (rsd) {
            pan_cast_and_unpack(rsd + pan_size(RENDERER_STATE), BLEND, bl);
            pan_cast_and_unpack(rsd, RENDERER_STATE, r);
            uint32_t word;
            memcpy(&word, rsd + pan_size(RENDERER_STATE) + 4, 4);
            const bool want_ff = !br->opaque;
            CHECK(bl.enable && word == br->equation_word &&
                     bl.internal.mode == (want_ff ? MALI_BLEND_MODE_FIXED_FUNCTION : MALI_BLEND_MODE_OPAQUE) &&
                     bl.load_destination == br->load_destination && bl.equation.color_mask == br->mali_color_mask,
                  "case %u: BLEND enable %d, mode %u, load %d, mask 0x%x, equation 0x%08x (want 0x%08x)", k,
                  bl.enable, bl.internal.mode, bl.load_destination, bl.equation.color_mask, word,
                  br->equation_word);
            CHECK(!r.properties.allow_forward_pixel_to_kill,
                  "case %u: forward pixel kill must be off when the destination is read or channels kept", k);
            /* the mutation: an opaque BLEND where Metal blends is what the check above must catch */
            if (want_ff) {
               struct mali_blend_packed mutated;
               pan_pack(&mutated, BLEND, m) {
                  m = bl;
                  m.internal.mode = MALI_BLEND_MODE_OPAQUE;
               }
               pan_cast_and_unpack(&mutated, BLEND, mb);
               CHECK(mb.internal.mode != MALI_BLEND_MODE_FIXED_FUNCTION, "the opaque twin differs");
            }
         }
      }
      mm_pass_destroy(pass);
      mm_pipeline_destroy(pipe);
   }
   fixture_finish(&x);
}

/* Function constants and constant data (M2): mm_fc_fs specialized (swap = false by index, pick = 1 by name) reads its
 * table at a run-time index, so the table stays constant data: a uniform buffer of its own past the function's, bound
 * to the table's bytes. A required constant left out, or a value of the wrong type, is refused by name. */
static void
test_function_constants(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_air_library *vl = mm_air_library_new(mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   struct mm_air_library *fl = mm_air_library_new(mm_fc_fs_bc, mm_fc_fs_bc_size, true);
   CHECK(vl && fl, "AIR libraries: %s", mm_last_error());
   struct mm_air_function *vs = vl ? mm_air_function_new(vl, "mm_tri_vs") : NULL;
   struct mm_function_constant fc[2] = {{.index = 0, .type = 53 /* MTLDataTypeBool */}, {.name = "pick", .type = 29}};
   const int32_t one = 1;
   memcpy(fc[1].bytes, &one, 4);
   struct mm_air_function *fs = fl ? mm_air_function_specialize(fl, "mm_fc_fs", fc, 2) : NULL;
   CHECK(vs && fs && mm_air_function_constant_count(fs) == 2, "specialized: %s", mm_last_error());
   CHECK(fl && !mm_air_function_specialize(fl, "mm_fc_fs", fc, 1) && strstr(mm_last_error(), "not supported"),
         "a required constant left out refused: %s", mm_last_error());
   struct mm_function_constant wrong[2] = {fc[0], fc[1]};
   wrong[1].type = 3; /* MTLDataTypeFloat for an int */
   CHECK(fl && !mm_air_function_specialize(fl, "mm_fc_fs", wrong, 2), "a value of the wrong type refused");
   if (!vs || !fs)
      goto out;

   struct mm_pipeline_desc pdesc = {
      .vs_air = vs, .fs_air = fs, .color_formats = {MM_FMT_BGRA8_UNORM},
      .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
   CHECK(pipe, "specialized pipeline: %s", mm_last_error());
   if (!pipe)
      goto out;
   struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
   struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
   const int32_t k = 0;
   struct mm_draw d = {
      .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
      .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
      .textures = {x.texture}, .samplers = {x.sampler}, .texture_count = 1, .sampler_count = 1,
   };
   d.buffers[1][0] = (struct mm_buffer_binding){.cpu = &k, .size = 4};
   uint64_t vtc = 0, frag = 0;
   CHECK(pass && mm_pass_draw(pass, &d) && mm_pass_end(pass, &vtc, &frag), "draw: %s", mm_last_error());
   char *text = NULL;
   CHECK(vtc && mm_test_decode(x.f, vtc, &text), "pandecode of the specialized draw:\n%s", text);
   mm_test_dump("specialized vertex/tiler", text);
   free(text);
   /* the tiler job's uniform buffers: 0 the setBytes, then the table */
   static const float lut[16] = {0, 0, 0, 0, 1, 1, 1, 1, 0.5f, 0.5f, 0.5f, 0.5f, 2, 2, 2, 2};
   void *v = vtc ? mm_fake_gpu_cpu(x.f, vtc, pan_size(COMPUTE_JOB)) : NULL;
   bool table = false, bytes = false;
   unsigned n = pipe->fs.info.ubo_count;
   if (v) {
      pan_section_unpack(v, COMPUTE_JOB, HEADER, h);
      void *t = mm_fake_gpu_cpu(x.f, h.next, pan_size(TILER_JOB));
      pan_section_unpack(t, TILER_JOB, DRAW, td);
      const struct mali_uniform_buffer_packed *u =
         td.uniform_buffers ? mm_fake_gpu_cpu(x.f, td.uniform_buffers, n * pan_size(UNIFORM_BUFFER)) : NULL;
      for (unsigned i = 0; u && i < n; i++) {
         pan_unpack(&u[i], UNIFORM_BUFFER, ub);
         const void *data = mm_fake_gpu_cpu(x.f, ub.pointer, ub.entries * 16);
         if ((int)i == pipe->fs.const_ubo)
            table = data && ub.entries == 4 && !memcmp(data, lut, sizeof(lut));
         if (i == 0)
            bytes = data && ub.entries == 1 && !memcmp(data, &k, 4);
      }
   }
   CHECK(pipe->fs.const_ubo >= 1 && pipe->fs.const_size == sizeof(lut) && table && bytes,
         "constant data: uniform buffer %d of %u, %u bytes, table %s, setBytes %s", pipe->fs.const_ubo, n,
         pipe->fs.const_size, table ? "bound" : "WRONG", bytes ? "bound" : "WRONG");
   /* the twin: the same specialization twice is one cache key (no second compile when a cache is set) and a different
    * value is another pipeline that still compiles */
   fc[1].bytes[0] = 2;
   struct mm_air_function *fs2 = mm_air_function_specialize(fl, "mm_fc_fs", fc, 2);
   pdesc.fs_air = fs2;
   struct mm_pipeline *pipe2 = fs2 ? mm_pipeline_new(x.dev, &pdesc) : NULL;
   CHECK(pipe2, "pick = 2: %s", mm_last_error());
   mm_pipeline_destroy(pipe2);
   mm_air_function_destroy(fs2);
   mm_pass_destroy(pass);
   mm_pipeline_destroy(pipe);
out:
   mm_air_function_destroy(vs);
   mm_air_function_destroy(fs);
   mm_air_library_destroy(vl);
   mm_air_library_destroy(fl);
   fixture_finish(&x);
}

/* A varying under a function-constant predicate (QuartzCore's fixed_vert/fixed_frag pairs, N3 of 13 December:
 * backboardd aborted on "fixed_frag_lph_cph reads texcoord0A_lin, which fixed_vert_lph_spc does not write"): a
 * specialized function's interface is the one its values give, so with uv_on = 1 the vertex function writes uv and the
 * pipeline links; with uv_on = 0 neither has it and it links too. */
static void
test_fc_varyings(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_air_library *vl = mm_air_library_new(mm_fcvary_vs_bc, mm_fcvary_vs_bc_size, true);
   struct mm_air_library *fl = mm_air_library_new(mm_fcvary_fs_bc, mm_fcvary_fs_bc_size, true);
   CHECK(vl && fl, "AIR libraries: %s", mm_last_error());
   for (unsigned on = 0; vl && fl && on < 2; on++) {
      struct mm_function_constant fc = {.index = 0, .type = 53 /* MTLDataTypeBool */, .bytes = {(uint8_t)on}};
      struct mm_air_function *vs = mm_air_function_specialize(vl, "mm_fcvary_vs", &fc, 1);
      struct mm_air_function *fs = mm_air_function_specialize(fl, "mm_fcvary_fs", &fc, 1);
      CHECK(vs && fs, "uv_on = %u specialized: %s", on, mm_last_error());
      struct mm_pipeline_desc pdesc = {
         .vs_air = vs, .fs_air = fs, .color_formats = {MM_FMT_BGRA8_UNORM},
         .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
      };
      struct mm_pipeline *pipe = vs && fs ? mm_pipeline_new(x.dev, &pdesc) : NULL;
      CHECK(pipe, "uv_on = %u: the pipeline links: %s", on, pipe ? "" : mm_last_error());
      mm_pipeline_destroy(pipe);
      mm_air_function_destroy(vs);
      mm_air_function_destroy(fs);
   }
   mm_air_library_destroy(vl);
   mm_air_library_destroy(fl);
   fixture_finish(&x);
}

/* Load twins: the frame shader's DCD broken in the ways that would load the wrong thing or nothing. */
static uint64_t
preload_dcds(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   void *fbd = mm_fake_gpu_cpu(f, st->fbd, pan_size(FRAMEBUFFER));
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   return fb.frame_shader_dcds;
}

static void
mut_preload_never(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *fbd = mm_fake_gpu_cpu(f, st->fbd, pan_size(FRAMEBUFFER));
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   fb.pre_frame_0 = MALI_PRE_POST_FRAME_SHADER_MODE_NEVER;
   MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);
}

static void
mut_preload_texture(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *dp = mm_fake_gpu_cpu(f, preload_dcds(f, st), pan_size(DRAW));
   pan_cast_and_unpack(dp, DRAW, d);
   void *t = mm_fake_gpu_cpu(f, d.textures, pan_size(TEXTURE));
   pan_cast_and_unpack(t, TEXTURE, tex);
   tex.width = W / 2;
   MALI_TEXTURE_pack((struct mali_texture_packed *)t, &tex);
}

static void
mut_preload_area(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *dp = mm_fake_gpu_cpu(f, preload_dcds(f, st), pan_size(DRAW));
   pan_cast_and_unpack(dp, DRAW, d);
   uint16_t *area = mm_fake_gpu_cpu(f, d.push_uniforms, 8);
   area[2] = 0; /* a render area of one column: the load's in-bounds test fails everywhere else */
}

static void
mut_preload_shader(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *dp = mm_fake_gpu_cpu(f, preload_dcds(f, st), pan_size(DRAW));
   pan_cast_and_unpack(dp, DRAW, d);
   void *rsd = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
   pan_cast_and_unpack(rsd, RENDERER_STATE, r);
   r.shader.shader = st->fbd;
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)rsd, &r);
}

static const struct twin load_twins[] = {
   {"colour load never run", mut_preload_never, false},
   {"colour load reads half the target", mut_preload_texture, false},
   {"colour load's render area one column", mut_preload_area, false},
   {"colour load's shader pointing at data", mut_preload_shader, false},
};

/* MTLLoadActionLoad (M2): the pass keeps colour 0's contents under its draws. The pre-frame shader is Mesa's load
 * (pan_get_fb_shader), compiled once a device for each kind of load; the pass without a draw still encodes it (the
 * GPU runs it on no tile: INTERSECT). */
static void
test_load(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_TEXTURED, .color_formats = {MM_FMT_BGRA8_UNORM}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
   CHECK(pipe, "pipeline: %s", mm_last_error());
   for (unsigned k = 0; pipe && k < 2; k++) {
      struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_LOAD, .store = MM_STORE_STORE}}};
      struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
      CHECK(pass, "load pass %u: %s", k, mm_last_error());
      if (!pass)
         break;
      struct mm_draw d = {
         .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
         .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
         .textures = {x.texture}, .samplers = {x.sampler}, .texture_count = 1, .sampler_count = 1,
      };
      uint64_t vtc = 0, frag = 0;
      CHECK(k == 1 || mm_pass_draw(pass, &d), "draw over the load: %s", mm_last_error());
      CHECK(mm_pass_end(pass, &vtc, &frag), "end: %s", mm_last_error());
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      CHECK(st.frame_shader && st.frame_shaders_compiled == 1,
            "pass %u: frame shader 0x%llx, %u compiled (the second pass reuses the first's)", k,
            (unsigned long long)st.frame_shader, st.frame_shaders_compiled);

      char *text = NULL;
      CHECK(frag && mm_test_decode(x.f, frag, &text), "pandecode of the load's fragment chain:\n%s", text);
      mm_test_dump(k ? "load, no draw" : "load under a draw", text);
      CHECK(strstr(text, "Pre Frame 0: Intersect"), "pandecode shows no colour load (Pre Frame 0)");
      CHECK(strstr(text, "Clean Tile Write Enable: false"), "a load writes back clean tiles");
      free(text);

      struct expect e = {.target = x.target.gpu, .row_pitch = W * 4, .load = true};
      struct checker c = {.f = x.f};
      check_frag(&c, frag, &st, &e);
      CHECK(c.problems == 0, "the load's fragment chain has %u problems", c.problems);

      for (unsigned i = 0; k == 0 && i < ARRAY_SIZE(load_twins); i++) {
         uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
         for (unsigned b = 0; b < x.f->nr_bos; b++) {
            if (x.f->live[b]) {
               saved[b] = malloc(x.f->bos[b].size);
               memcpy(saved[b], x.f->bos[b].cpu, x.f->bos[b].size);
            }
         }
         load_twins[i].fn(x.f, &st, vtc, frag);
         struct checker tc = {.f = x.f, .quiet = true};
         check_frag(&tc, frag, &st, &e);
         CHECK(tc.problems > 0, "twin \"%s\": the checker did not see it", load_twins[i].name);
         for (unsigned b = 0; b < x.f->nr_bos; b++) {
            if (saved[b]) {
               memcpy(x.f->bos[b].cpu, saved[b], x.f->bos[b].size);
               free(saved[b]);
            }
         }
      }
      mm_pass_destroy(pass);
   }
   mm_pipeline_destroy(pipe);
   fixture_finish(&x);
}

/* ---- several colour targets, memoryless ones, framebuffer fetch (M2: backboardd's drawable passes) ----------- */

/* The drawable passes e5/e12/e14 of backboardd: colour 0 the BGRA8 IOSurface, loaded and stored; colour 1 RGBA16F,
 * memoryless, written by the *S1* pipelines and read back by *_IsrcM1 through [[color(1)]]; colour 2 R32F, memoryless,
 * never written. 16 bytes a pixel: 16x16 tiles. */
#define MRT_PIXEL_FORMATS {MM_FMT_BGRA8_UNORM, 115 /* RGBA16Float */, 55 /* R32Float */}

struct mrt_draws {
   uint64_t rsd[2]; /* the two tiler jobs' renderer states: the MRT draw, the fetch draw */
   uint64_t fs_code[2];
   uint32_t fs_size[2];
};

static unsigned
mrt_tiler_rsds(struct mm_fake_gpu *f, uint64_t vtc, uint64_t *rsd, unsigned max)
{
   unsigned n = 0;
   for (uint64_t va = vtc; va && n < max;) {
      void *job = mm_fake_gpu_cpu(f, va, pan_size(JOB_HEADER));
      if (!job)
         break;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER) {
         pan_section_unpack(job, TILER_JOB, DRAW, d);
         rsd[n++] = d.state;
      }
      va = h.next;
   }
   return n;
}

static void
check_mrt(struct checker *c, uint64_t vtc, const struct mm_pass_stats *st, const struct mrt_draws *e,
          uint32_t fetch_word)
{
   const uint8_t *fbd = at(c, st->fbd, pan_size(FRAMEBUFFER) + 3 * pan_size(RENDER_TARGET), "framebuffer + 3 targets");
   if (!fbd)
      return;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   if (fb.render_target_count != 3)
      PROBLEM(c, "framebuffer of %u targets, the pass has 3", fb.render_target_count);
   if (fb.effective_tile_size != 16 * 16 || st->tile_size != 16 * 16)
      PROBLEM(c, "tile size %u (pass %u) for 16 bytes a pixel, not 16x16", fb.effective_tile_size, st->tile_size);
   /* colour 0 loaded and colour 1 cleared: Mesa's frame shader writes both, every tile (the clear is not only where
    * primitives land) */
   if (fb.pre_frame_0 != MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS)
      PROBLEM(c, "colour 0 is loaded and colour 1 cleared but pre-frame 0 is %u, not ALWAYS", fb.pre_frame_0);
   unsigned last_off = 0;
   for (unsigned rt = 0; rt < 3; rt++) {
      pan_cast_and_unpack(fbd + pan_size(FRAMEBUFFER) + rt * pan_size(RENDER_TARGET), RGB_RENDER_TARGET, r);
      if (rt == 0 && (!r.write_enable || !r.writeback_buffer.base))
         PROBLEM(c, "colour 0 (stored) is not written back");
      if (rt > 0 && (r.write_enable || r.writeback_buffer.base))
         PROBLEM(c, "memoryless colour %u written back to 0x%llx", rt, (unsigned long long)r.writeback_buffer.base);
      if (rt > 0 && r.internal_buffer_offset <= last_off)
         PROBLEM(c, "colour %u's tile buffer offset %u does not follow colour %u's", rt, r.internal_buffer_offset, rt - 1);
      last_off = r.internal_buffer_offset;
   }
   if (fb.render_target_count == 3) {
      /* colour 1 cleared to (0.5, 0.25, 0, 1) as RGBA16F: halves 0x3800 0x3400 0 0x3c00 */
      pan_cast_and_unpack(fbd + pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET), RGB_RENDER_TARGET, r1);
      if (r1.clear.color_0 != 0x34003800u || r1.clear.color_1 != 0x3c000000u)
         PROBLEM(c, "colour 1's clear words 0x%x 0x%x, not RGBA16F (0.5,0.25,0,1)", (unsigned)r1.clear.color_0,
                 (unsigned)r1.clear.color_1);
   }

   for (unsigned d = 0; d < 2; d++) {
      const uint8_t *rsd = at(c, e->rsd[d], pan_size(RENDERER_STATE) + 3 * pan_size(BLEND), "RSD + 3 blends");
      if (!rsd)
         continue;
      pan_cast_and_unpack(rsd, RENDERER_STATE, r);
      if (r.shader.shader != e->fs_code[d])
         PROBLEM(c, "draw %u's fragment shader 0x%llx, the pipeline's is 0x%llx", d,
                 (unsigned long long)r.shader.shader, (unsigned long long)e->fs_code[d]);
      /* Bifrost has no reads-the-tile-buffer bit (Midgard's): LD_TILE waits for the tile itself, and what the RSD
       * must say is that a pixel reading the one under it is not killed by the next one (no forward pixel kill). */
      if (r.properties.allow_forward_pixel_to_kill != (d == 0))
         PROBLEM(c, "draw %u: forward pixel kill %d (%s)", d, r.properties.allow_forward_pixel_to_kill,
                 d ? "it reads the tile buffer" : "it writes every target it has whole");
      for (unsigned rt = 0; rt < 3; rt++) {
         pan_cast_and_unpack(rsd + pan_size(RENDERER_STATE) + rt * pan_size(BLEND), BLEND, b);
         /* written: colour 0 by both, colour 1 by the MRT draw; colour 2 by neither */
         const bool written = rt == 0 || (rt == 1 && d == 0);
         if (written && (b.internal.mode == MALI_BLEND_MODE_OFF || !b.enable ||
                         b.internal.fixed_function.rt != rt))
            PROBLEM(c, "draw %u: colour %u is written but its blend is mode %u, enable %d, rt %u", d, rt,
                    b.internal.mode, b.enable, b.internal.fixed_function.rt);
         if (!written && b.internal.mode != MALI_BLEND_MODE_OFF)
            PROBLEM(c, "draw %u: colour %u is not written but its blend is mode %u", d, rt, b.internal.mode);
      }
   }
   /* The fetch draw's LD_TILE takes its conversion as an immediate in the code: colour 1's internal descriptor. A
    * clause constant is packed shifted right by 4 (bi_pack_constants: the low nibble rides in the FAU index), so its
    * bits 4..31 are looked for at every bit offset. */
   const uint8_t *code = at(c, e->fs_code[1], e->fs_size[1], "fetch shader code");
   const uint64_t want = fetch_word >> 4, mask = (1ull << 28) - 1;
   bool found = false;
   for (uint64_t bit = 0; code && !found && bit + 28 <= (uint64_t)e->fs_size[1] * 8; bit++) {
      uint64_t w = 0;
      for (unsigned k = 0; k < 5 && (bit >> 3) + k < e->fs_size[1]; k++)
         w |= (uint64_t)code[(bit >> 3) + k] << (8 * k);
      found = ((w >> (bit & 7)) & mask) == want;
   }
   if (code && !found)
      PROBLEM(c, "the fetch shader has no immediate 0x%08x (colour 1's RGBA16F conversion)", fetch_word);
}

static void
mut_mrt_count(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *fbd = mm_fake_gpu_cpu(f, st->fbd, pan_size(FRAMEBUFFER));
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   fb.render_target_count = 1;
   MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);
}

static void
mut_mrt_writeback(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   void *rtp = mm_fake_gpu_cpu(f, st->fbd + pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET), pan_size(RENDER_TARGET));
   pan_cast_and_unpack(rtp, RGB_RENDER_TARGET, rt);
   rt.write_enable = true;
   rt.writeback_buffer.base = st->fbd; /* a memoryless target has nowhere to go */
   MALI_RGB_RENDER_TARGET_pack((struct mali_rgb_render_target_packed *)rtp, &rt);
}

static void
mut_mrt_fetch_flag(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   uint64_t rsd[2] = {0};
   if (mrt_tiler_rsds(f, vtc, rsd, 2) < 2)
      return;
   void *p = mm_fake_gpu_cpu(f, rsd[1], pan_size(RENDERER_STATE));
   pan_cast_and_unpack(p, RENDERER_STATE, r);
   r.properties.allow_forward_pixel_to_kill = true;
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &r);
}

static void
mut_mrt_blend_off(struct mm_fake_gpu *f, const struct mm_pass_stats *st, uint64_t vtc, uint64_t frag)
{
   uint64_t rsd[2] = {0};
   if (mrt_tiler_rsds(f, vtc, rsd, 2) < 1)
      return;
   struct mali_blend_packed *b =
      mm_fake_gpu_cpu(f, rsd[0] + pan_size(RENDERER_STATE) + pan_size(BLEND), pan_size(BLEND));
   pan_pack(b, BLEND, cfg) {
      cfg.enable = false;
      cfg.internal.mode = MALI_BLEND_MODE_OFF;
   }
}

static const struct twin mrt_twins[] = {
   {"one target in the framebuffer", mut_mrt_count, false},
   {"memoryless colour 1 written back", mut_mrt_writeback, false},
   {"fetch draw killable by the next pixel", mut_mrt_fetch_flag, false},
   {"colour 1's blend off in the draw that writes it", mut_mrt_blend_off, false},
};

static void
test_mrt(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   const uint64_t fmts[3] = MRT_PIXEL_FORMATS;
   struct mm_image *m16 = mm_image_new(x.dev, fmts[1], W, H, 0, W * 8);
   struct mm_image *m32 = mm_image_new(x.dev, fmts[2], W, H, 0, W * 4);
   CHECK(m16 && m32 && m16->memoryless && m32->memoryless, "memoryless images: %s", mm_last_error());
   struct mm_air_library *vl = mm_air_library_new(mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   struct mm_air_library *ml = mm_air_library_new(mm_mrt_fs_bc, mm_mrt_fs_bc_size, true);
   struct mm_air_library *fl = mm_air_library_new(mm_fetch_fs_bc, mm_fetch_fs_bc_size, true);
   struct mm_air_function *vs = vl ? mm_air_function_new(vl, "mm_tri_vs") : NULL;
   struct mm_air_function *mfs = ml ? mm_air_function_new(ml, "mm_mrt_fs") : NULL;
   struct mm_air_function *ffs = fl ? mm_air_function_new(fl, "mm_fetch_fs") : NULL;
   CHECK(vs && mfs && ffs, "AIR functions: %s", mm_last_error());
   struct mm_pipeline *mp = NULL, *fp = NULL;
   struct mm_pass *pass = NULL;
   if (!m16 || !m32 || !vs || !mfs || !ffs)
      goto out;

   struct mm_pipeline_desc pdesc = {
      .vs_air = vs, .fs_air = mfs, .color_formats = MRT_PIXEL_FORMATS,
      .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   mp = mm_pipeline_new(x.dev, &pdesc);
   CHECK(mp, "MRT pipeline: %s", mm_last_error());
   pdesc.fs_air = ffs;
   fp = mm_pipeline_new(x.dev, &pdesc);
   CHECK(fp && fp->fs.info.fs.outputs_read, "fetch pipeline: %s", fp ? "reads no output" : mm_last_error());
   /* a fetch of an attachment the pipeline does not have: refused by name */
   struct mm_pipeline_desc one = pdesc;
   memset(one.color_formats, 0, sizeof(one.color_formats));
   one.color_formats[0] = MM_FMT_BGRA8_UNORM;
   struct mm_pipeline *bad = mm_pipeline_new(x.dev, &one);
   CHECK(!bad && strstr(mm_last_error(), "[[color(1)]]"), "a fetch of a missing colour 1 refused: %s",
         bad ? "accepted" : mm_last_error());
   mm_pipeline_destroy(bad);
   if (!mp || !fp)
      goto out;

   /* memoryless attachments neither load nor store */
   struct mm_pass_desc pd = {.colors = {
      {.image = x.rt, .load = MM_LOAD_LOAD, .store = MM_STORE_STORE},
      {.image = m16, .load = MM_LOAD_LOAD, .store = MM_STORE_DONT_CARE},
      {.image = m32, .load = MM_LOAD_DONT_CARE, .store = MM_STORE_DONT_CARE},
   }};
   pass = mm_pass_begin(x.dev, &pd);
   CHECK(!pass && strstr(mm_last_error(), "memoryless"), "a memoryless load refused: %s", mm_last_error());
   mm_pass_destroy(pass);
   pd.colors[1].load = MM_LOAD_CLEAR;
   pd.colors[1].store = MM_STORE_STORE;
   pass = mm_pass_begin(x.dev, &pd);
   CHECK(!pass && strstr(mm_last_error(), "memoryless"), "a memoryless store refused: %s", mm_last_error());
   mm_pass_destroy(pass);
   pd.colors[1].store = MM_STORE_DONT_CARE;
   pd.colors[1].clear[0] = 0.5f;
   pd.colors[1].clear[1] = 0.25f;
   pd.colors[1].clear[3] = 1;
   pass = mm_pass_begin(x.dev, &pd);
   CHECK(pass, "the drawable's pass: %s", mm_last_error());
   if (!pass)
      goto out;

   struct mm_draw d = {
      .pipeline = mp, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
      .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
   };
   CHECK(mm_pass_draw(pass, &d), "MRT draw: %s", mm_last_error());
   d.pipeline = fp;
   CHECK(mm_pass_draw(pass, &d), "fetch draw: %s", mm_last_error());
   /* sampling a memoryless texture: refused (a pipeline that samples, with the pass's formats) */
   struct mm_pipeline_desc sdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_TEXTURED, .color_formats = MRT_PIXEL_FORMATS,
      .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *sp = mm_pipeline_new(x.dev, &sdesc);
   struct mm_draw s = d;
   s.pipeline = sp;
   s.textures[0] = m16;
   s.samplers[0] = x.sampler;
   s.texture_count = s.sampler_count = 1;
   CHECK(sp && !mm_pass_draw(pass, &s) && strstr(mm_last_error(), "memoryless"), "a memoryless texture sampled: %s",
         sp ? mm_last_error() : "no pipeline");
   mm_pipeline_destroy(sp);
   /* a pipeline built for one target in a pass of three: the formats differ, refused */
   struct mm_pipeline_desc tri = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_TEXTURED, .color_formats = {MM_FMT_BGRA8_UNORM, MM_FMT_RGBA8_UNORM},
      .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *tp = mm_pipeline_new(x.dev, &tri);
   struct mm_draw t = d;
   t.pipeline = tp;
   t.textures[0] = x.texture;
   t.samplers[0] = x.sampler;
   t.texture_count = t.sampler_count = 1;
   CHECK(tp && !mm_pass_draw(pass, &t), "a pipeline whose colour 1 is RGBA8 in a pass whose colour 1 is RGBA16F: %s",
         tp ? "accepted" : mm_last_error());
   mm_pipeline_destroy(tp);

   uint64_t vtc = 0, frag = 0;
   CHECK(mm_pass_end(pass, &vtc, &frag) && vtc && frag, "end: %s", mm_last_error());
   struct mm_pass_stats st;
   mm_pass_get_stats(pass, &st);
   CHECK(st.draws == 2, "%u draws", st.draws);
   char *text = NULL;
   CHECK(mm_test_decode(x.f, vtc, &text), "pandecode of the drawable's vertex/tiler chain:\n%s", text);
   mm_test_dump("mrt vertex/tiler", text);
   free(text);
   CHECK(mm_test_decode(x.f, frag, &text), "pandecode of the drawable's fragment chain:\n%s", text);
   mm_test_dump("mrt fragment", text);
   CHECK(text && strstr(text, "Render Target Count: 3"), "pandecode shows no three targets");
   free(text);

   struct mrt_draws e = {
      .fs_code = {mp->fs.code, fp->fs.code}, .fs_size = {mp->fs.code_size, fp->fs.code_size},
   };
   CHECK(mrt_tiler_rsds(x.f, vtc, e.rsd, 2) == 2, "two tiler jobs");
   const uint32_t word = (uint32_t)(GENX(pan_blend_get_internal_desc)(PIPE_FORMAT_R16G16B16A16_FLOAT, 1, 32, false) >> 32);
   struct checker c = {.f = x.f};
   check_mrt(&c, vtc, &st, &e, word);
   CHECK(c.problems == 0, "the drawable's pass has %u problems", c.problems);

   for (unsigned i = 0; i < ARRAY_SIZE(mrt_twins); i++) {
      uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (x.f->live[b]) {
            saved[b] = malloc(x.f->bos[b].size);
            memcpy(saved[b], x.f->bos[b].cpu, x.f->bos[b].size);
         }
      }
      mrt_twins[i].fn(x.f, &st, vtc, frag);
      struct checker tc = {.f = x.f, .quiet = true};
      check_mrt(&tc, vtc, &st, &e, word);
      CHECK(tc.problems > 0, "twin \"%s\": the checker did not see it", mrt_twins[i].name);
      for (unsigned b = 0; b < x.f->nr_bos; b++) {
         if (saved[b]) {
            memcpy(x.f->bos[b].cpu, saved[b], x.f->bos[b].size);
            free(saved[b]);
         }
      }
   }
   /* the twin of the immediate: another target's conversion is not in the code */
   const uint32_t other = (uint32_t)(GENX(pan_blend_get_internal_desc)(PIPE_FORMAT_R32_FLOAT, 2, 32, false) >> 32);
   struct checker oc = {.f = x.f, .quiet = true};
   check_mrt(&oc, vtc, &st, &e, other);
   CHECK(other == word || oc.problems > 0, "the immediate check cannot fail (0x%08x)", other);

out:
   mm_pass_destroy(pass);
   mm_pipeline_destroy(mp);
   mm_pipeline_destroy(fp);
   mm_air_function_destroy(vs);
   mm_air_function_destroy(mfs);
   mm_air_function_destroy(ffs);
   mm_air_library_destroy(vl);
   mm_air_library_destroy(ml);
   mm_air_library_destroy(fl);
   mm_image_destroy(m16);
   mm_image_destroy(m32);
   fixture_finish(&x);
}


/* Levels (the glass backdrop's 480x464 BGRA8 target of 5 levels): Mesa's linear layout of them, a pass rendering into
 * one level (the RENDER_TARGET writes back at that level's place and row pitch), and a view of some levels sampled (the
 * TEXTURE starts at the view's first level: its size, its level count, its first surface). */
static void
test_levels(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_gpu *g = &x.f->gpu;
   const uint32_t LW = 480, LH = 464;
   const uint64_t size = mm_image_size(MM_FMT_BGRA8_UNORM, LW, LH, 5);
   CHECK(size > LW * LH * 4 && size < LW * LH * 4 * 3 / 2, "5 levels of 480x464 BGRA8: %llu bytes",
         (unsigned long long)size);
   CHECK(!mm_image_size(MM_FMT_BGRA8_UNORM, LW, LH, 10) && strstr(mm_last_error(), "10 levels"),
         "10 levels of 480x464 refused (9 at most): %s", mm_last_error());
   struct mm_bo bo;
   CHECK(g->ops->bo_new(g->impl, (size + 4095) & ~4095ull, false, "levels", &bo), "levels bo");
   struct mm_image *img = mm_image_new_levels(x.dev, MM_FMT_BGRA8_UNORM, LW, LH, 5, bo.gpu, 0);
   CHECK(img && mm_image_levels(img) == 5, "a 5-level image: %s", mm_last_error());
   if (!img) {
      fixture_finish(&x);
      return;
   }
   uint64_t prev_end = 0;
   for (unsigned l = 0; l < 5; l++) {
      uint32_t w, h, pitch;
      uint64_t off;
      mm_image_level(img, l, &w, &h, &off, &pitch);
      CHECK(w == MAX2(LW >> l, 1) && h == MAX2(LH >> l, 1) && off % 64 == 0 && off >= prev_end && pitch >= w * 4 &&
               pitch % 64 == 0 && off + (uint64_t)pitch * h <= size,
            "level %u: %ux%u at %llu, %u bytes a row", l, w, h, (unsigned long long)off, pitch);
      prev_end = off + (uint64_t)pitch * h;
   }

   /* a pass into level 2 */
   struct mm_image *l2 = mm_image_new_view(img, 0, 2, 2);
   uint32_t w2, h2, pitch2;
   uint64_t off2;
   mm_image_level(img, 2, &w2, &h2, &off2, &pitch2);
   CHECK(l2 && mm_image_levels(l2) == 1 && mm_image_gpu(l2) == bo.gpu + off2 && mm_image_row_pitch(l2) == pitch2,
         "the view of level 2: %s", mm_last_error());
   struct mm_pass_desc pd = {
      .colors[0] = {.image = l2, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear = {0, 0, 0, 1}},
   };
   struct mm_pass *pass = l2 ? mm_pass_begin(x.dev, &pd) : NULL;
   uint64_t vtc = 0, frag = 0;
   CHECK(pass && mm_pass_end(pass, &vtc, &frag), "a pass into level 2: %s", mm_last_error());
   if (pass) {
      struct mm_pass_stats st;
      mm_pass_get_stats(pass, &st);
      void *fbd = mm_fake_gpu_cpu(x.f, st.fbd, pan_size(FRAMEBUFFER));
      pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fp);
      void *rtp = mm_fake_gpu_cpu(x.f, st.fbd + pan_size(FRAMEBUFFER), pan_size(RENDER_TARGET));
      pan_cast_and_unpack(rtp, RGB_RENDER_TARGET, rt);
      CHECK(fp.width == w2 && fp.height == h2 && rt.writeback_buffer.base == bo.gpu + off2 &&
               rt.writeback_buffer.row_stride == pitch2,
            "level 2's pass: %ux%u, writes back at 0x%llx (want 0x%llx), %u bytes a row (want %u)", fp.width, fp.height,
            (unsigned long long)rt.writeback_buffer.base, (unsigned long long)(bo.gpu + off2),
            (unsigned)rt.writeback_buffer.row_stride, pitch2);
      char *text = NULL;
      CHECK(mm_test_decode(x.f, frag, &text), "level 2's pass decodes clean:\n%s", text ? text : "");
      free(text);
      /* the twin: the level-0 view's pass writes back elsewhere */
      CHECK(rt.writeback_buffer.base != bo.gpu, "level 2 is not level 0");
      /* what the pass names for the cache maintenance of imported memory: the image, written */
      const struct mm_range *ur;
      bool all;
      const unsigned nu = mm_pass_uses(pass, &ur, &all);
      CHECK(nu == 1 && !all && ur[0].gpu == bo.gpu && ur[0].size == size && ur[0].written,
            "level 2's pass uses the image, written (%u ranges)", nu);
      mm_pass_destroy(pass);
   }

   /* a view of levels 1..4, sampled */
   struct mm_image *v14 = mm_image_new_view(img, 0, 1, 4);
   CHECK(v14 && mm_image_levels(v14) == 4, "the view of levels 1..4: %s", mm_last_error());
   if (v14) {
      pan_unpack(&v14->texture, TEXTURE, t);
      uint64_t off1;
      uint32_t pitch1;
      mm_image_level(img, 1, NULL, NULL, &off1, &pitch1);
      const void *surf = mm_fake_gpu_cpu(x.f, t.surfaces, pan_size(SURFACE_WITH_STRIDE));
      bool first_ok = false;
      if (surf) {
         pan_unpack((const struct mali_surface_with_stride_packed *)surf, SURFACE_WITH_STRIDE, s0);
         first_ok = s0.pointer == bo.gpu + off1 && s0.row_stride == (int)pitch1;
      }
      CHECK(t.width == LW / 2 && t.height == LH / 2 && t.levels == 4 && first_ok,
            "levels 1..4's TEXTURE: %ux%u, %u levels, its first surface level 1's", t.width, t.height, t.levels);
   }
   /* a draw sampling the view of levels 1..4 into a level-2 pass: the image read and written, the vertex buffer read */
   if (v14 && l2) {
      struct mm_pipeline_desc pdesc = {
         .vs = MM_VS_POS_UV,
         .fs = MM_FS_TEXTURED,
         .color_formats = {MM_FMT_BGRA8_UNORM},
         .attribute_count = 2,
         .attributes = {{29, 0, 0}, {29, 8, 0}},
         .buffer_stride = {16},
      };
      struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
      struct mm_pass *p2 = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
      struct mm_draw d = {
         .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4, /* 4 x 16 bytes: the binding */
         .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
         .textures = {v14}, .samplers = {x.sampler}, .texture_count = 1, .sampler_count = 1,
      };
      CHECK(p2 && mm_pass_draw(p2, &d), "a draw of the view: %s", mm_last_error());
      if (p2) {
         const struct mm_range *ur;
         bool all;
         const unsigned nu = mm_pass_uses(p2, &ur, &all);
         bool vbo_read = false;
         for (unsigned i = 0; i < nu; i++)
            vbo_read |= ur[i].gpu == x.vbo.gpu && ur[i].size == 64 && !ur[i].written;
         CHECK(nu == 2 && ur[0].gpu == bo.gpu && ur[0].written && vbo_read,
               "the draw's pass: the image (written, sampled once), the vertex buffer read (%u ranges)", nu);
         mm_pass_destroy(p2);
      }
      mm_pipeline_destroy(pipe);
   }
   CHECK(!mm_image_new_view(img, 0, 4, 5), "a view past the levels refused");
   CHECK(!mm_image_new_view(img, 115 /* RGBA16Float: 8 bytes */, 0, 0), "a view as a format of another size refused");
   mm_image_destroy(v14);
   mm_image_destroy(l2);
   mm_image_destroy(img);
   g->ops->bo_free(g->impl, &bo);
   fixture_finish(&x);
}

/* ---- scratch for shaders that spill (panvk_per_arch(cmd_close_batch)) ------------------------------------------- */

/* The thread storage a pass's vertex and tiler jobs point at (a v6 framebuffer has none): PanVK's GENX(pan_emit_tls) of the largest spill of the
 * pass's shaders with scratch for every thread the cores run, or of nothing when no shader spills. The spills are
 * set by hand on the pipelines (the test's shaders spill nothing). */
static unsigned
scratch_pass(struct fixture *x, struct mm_pipeline *a, struct mm_pipeline *b, struct checker *c, bool twin)
{
   struct mm_pass_desc pd = {.colors = {{.image = x->rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
   struct mm_pass *pass = mm_pass_begin(x->dev, &pd);
   struct mm_draw d = {
      .primitive = MM_PRIM_TRIANGLE_STRIP,
      .vertex_count = 4,
      .vertex_buffers = {x->vbo.gpu},
      .vertex_buffer_size = {64},
      .textures = {x->texture},
      .samplers = {x->sampler},
      .texture_count = 1,
      .sampler_count = 1,
   };
   d.pipeline = a;
   CHECK(pass && mm_pass_draw(pass, &d), "scratch: draw a: %s", mm_last_error());
   if (b) {
      d.pipeline = b;
      CHECK(pass && mm_pass_draw(pass, &d), "scratch: draw b: %s", mm_last_error());
   }
   uint64_t vtc = 0, frag = 0;
   CHECK(pass && mm_pass_end(pass, &vtc, &frag), "scratch: end: %s", mm_last_error());
   if (!pass || !vtc || !frag) {
      mm_pass_destroy(pass);
      return 0;
   }
   const unsigned spill = MAX2(MAX2(a->vs.info.tls_size, a->fs.info.tls_size),
                               b ? MAX2(b->vs.info.tls_size, b->fs.info.tls_size) : 0);
   /* mm_wls_props for the fake GPU: what a Bifrost v6 part has at most */
   const struct pan_kmod_dev_props props = {
      .gpu_id = x->f->gpu.gpu_id,
      .shader_present = x->f->gpu.shader_present ? x->f->gpu.shader_present : 0xffffffffull,
      .max_threads_per_core = x->f->gpu.max_threads_per_core ? x->f->gpu.max_threads_per_core : 384,
      .max_tasks_per_core = MAX2(x->f->gpu.max_tasks_per_core, 1),
      .max_threads_per_wg = x->f->gpu.max_threads_per_wg ? x->f->gpu.max_threads_per_wg
                            : (x->f->gpu.max_threads_per_core ? x->f->gpu.max_threads_per_core : 384),
   };
   struct pan_tls_info tls = {0};
   uint64_t scratch = 0;
   if (spill) {
      tls.tls.size = spill;
      tls.tls.ptr = scratch = pass->scratch;
      const unsigned size =
         pan_get_total_stack_size(spill, pan_query_thread_tls_alloc(&props), pan_query_core_id_range(&props));
      if (!scratch)
         PROBLEM(c, "the pass's shaders spill %u bytes a thread, and the pass has no scratch", spill);
      else
         at(c, scratch, size, "scratch for every thread");
   }
   struct mali_local_storage_packed want;
   GENX(pan_emit_tls)(&tls, &want);
   if (twin) /* the twin: the descriptor as it was before scratch, which must differ from ours when a shader spills */
      memset(&want, 0, sizeof(want)), GENX(pan_emit_tls)(&(struct pan_tls_info){0}, &want);
   const void *tsd = at(c, pass->tls.gpu, pan_size(LOCAL_STORAGE), "thread storage");
   if (tsd)
      words_differ(c, "thread storage", tsd, &want, pan_size(LOCAL_STORAGE));
   unsigned jobs = 0;
   for (uint64_t va = vtc; va;) {
      const void *j = at(c, va, pan_size(JOB_HEADER), "job");
      if (!j)
         break;
      pan_section_unpack(j, COMPUTE_JOB, HEADER, hd);
      if (hd.type == MALI_JOB_TYPE_VERTEX) {
         pan_section_unpack(j, COMPUTE_JOB, DRAW, dr);
         if (dr.thread_storage != pass->tls.gpu)
            PROBLEM(c, "a vertex job's thread storage is 0x%llx, not the pass's", (unsigned long long)dr.thread_storage);
         jobs++;
      } else if (hd.type == MALI_JOB_TYPE_TILER) {
         pan_section_unpack(j, TILER_JOB, DRAW, dr);
         if (dr.thread_storage != pass->tls.gpu)
            PROBLEM(c, "a tiler job's thread storage is 0x%llx, not the pass's", (unsigned long long)dr.thread_storage);
         jobs++;
      }
      va = hd.next;
   }
   if (jobs != (b ? 4u : 2u))
      PROBLEM(c, "%u vertex and tiler jobs, not %u", jobs, b ? 4u : 2u);
   mm_pass_destroy(pass);
   return spill;
}

/* Vertex-stage textures and samplers (stage 1 in Metal / stage 0 in the encoder): MapKit's SnapshotService samples a
 * texture from its vertex shader. Tests an AIR vertex shader that samples texture(0) + sampler(0) end to end through
 * the Metal ABI, verifies COMPUTE_JOB.DRAW carries non-zero texture and sampler tables with the texture's BO address
 * and passes pandecode, and checks the twin where an unbound vertex texture is refused. */
static void
test_vertex_textures(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_vtex_vs_bc, mm_vtex_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vtex_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(vs && fs, "mm_vtex_vs / mm_tint_fs: %s", mmd_last_error());

   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   free(rpd);
   CHECK(rp != NULL, "vertex texture pipeline: %s", mmd_last_error());

   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *rt = mmd_texture_new(dev, &td);
   td.width = td.height = 16;
   NmbTexture *vtex = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const float verts[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(verts), 0, verts);
   const float tint[4] = {1, 1, 1, 1};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = rt, .load = 2, .store = 1};
   pass->width = pass->height = 32;
   NmbCommandBuffer *cb = rp ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const unsigned subs = f->nr_submits;
   bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
             mmd_encoder_set_texture(e, 1, vtex, 0) && mmd_encoder_set_sampler(e, 1, smp, 0) &&
             mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0) &&
             mmd_render_draw(e, MM_PRIM_TRIANGLE_STRIP, 0, 4, 1, 0) &&
             mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
             mmd_command_buffer_wait(cb, 1000) == 0;
   CHECK(ok, "vertex texture draw failed: %s", mmd_last_error());

   uint64_t vs_tex = 0, vs_smp = 0;
   unsigned rs_tex = 0, rs_smp = 0;
   if (ok && subs < f->nr_submits) {
      for (uint64_t va = f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc; va;) {
         const void *job = mm_fake_gpu_cpu(f, va, pan_size(TILER_JOB));
         if (!job)
            break;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_VERTEX) {
            pan_section_unpack(job, COMPUTE_JOB, DRAW, dr);
            vs_tex = dr.textures;
            vs_smp = dr.samplers;
            const void *st = mm_fake_gpu_cpu(f, dr.state, pan_size(RENDERER_STATE));
            if (st) {
               pan_cast_and_unpack(st, RENDERER_STATE, r);
               rs_tex = r.shader.texture_count;
               rs_smp = r.shader.sampler_count;
            }
            break;
         }
         va = h.next;
      }
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text),
            "pandecode vertex texture chain:\n%s", text ? text : "");
      free(text);
   }
   CHECK(vs_tex != 0 && vs_smp != 0 && rs_tex >= 1 && rs_smp >= 1,
         "vertex COMPUTE_JOB.DRAW textures=%#llx samplers=%#llx rsd counts=%u/%u",
         (unsigned long long)vs_tex, (unsigned long long)vs_smp, rs_tex, rs_smp);

   /* Twin: drawing through mm_pass_draw without binding the vertex texture is refused by name. */
   struct fixture x;
   if (fixture_init(&x)) {
      struct mm_pipeline_desc pdesc = {
         .vs = MM_VS_POS_UV, .fs = MM_FS_TEXTURED, .color_formats = {MM_FMT_BGRA8_UNORM},
         .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
      };
      struct mm_pipeline *p = mm_pipeline_new(x.dev, &pdesc);
      if (p) {
         p->vs.info.texture_count = 1;
         p->vs.info.sampler_count = 1;
         struct mm_draw d = {
            .pipeline = p, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
            .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
            .textures = {x.texture}, .samplers = {x.sampler}, .texture_count = 1, .sampler_count = 1,
         };
         struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
         struct mm_pass *mp = mm_pass_begin(x.dev, &pd);
         const bool drew = mp && mm_pass_draw(mp, &d);
         CHECK(!drew && strstr(mm_last_error(), "the vertex function samples 1 textures"),
               "missing vertex texture should fail: %s", drew ? "drawn" : mm_last_error());
         mm_pass_destroy(mp);
         p->vs.info.texture_count = p->vs.info.sampler_count = 0;
         mm_pipeline_destroy(p);
      }
      fixture_finish(&x);
   }

   if (cb)
      mmd_command_buffer_release(cb);
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_sampler_release(smp);
   mmd_texture_release(vtex);
   mmd_texture_release(rt);
   if (rp)
      mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

static void
test_scratch(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV,
      .fs = MM_FS_TEXTURED,
      .color_formats = {MM_FMT_BGRA8_UNORM},
      .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}},
      .buffer_stride = {16},
   };
   struct mm_pipeline *plain = mm_pipeline_new(x.dev, &pdesc);
   struct mm_pipeline *spills = mm_pipeline_new(x.dev, &pdesc);
   CHECK(plain && spills, "scratch: pipelines: %s", mm_last_error());
   if (!plain || !spills) {
      fixture_finish(&x);
      return;
   }
   CHECK(!plain->vs.info.tls_size && !plain->fs.info.tls_size, "the test's shaders spill");
   spills->vs.info.tls_size = 48;
   spills->fs.info.tls_size = 80;

   struct checker c = {.f = x.f};
   CHECK(scratch_pass(&x, plain, NULL, &c, false) == 0 && c.problems == 0,
         "a pass without spills: %u problems", c.problems);
   c.problems = 0;
   CHECK(scratch_pass(&x, plain, spills, &c, false) == 80 && c.problems == 0,
         "a pass whose second draw spills 48 and 80 bytes: %u problems", c.problems);
   c.problems = 0;
   CHECK(scratch_pass(&x, spills, plain, &c, false) == 80 && c.problems == 0,
         "a pass whose first draw spills: %u problems", c.problems);
   /* twin: scratch left out (the descriptor as before) is seen */
   struct checker t = {.f = x.f, .quiet = true};
   scratch_pass(&x, plain, spills, &t, true);
   CHECK(t.problems >= 2, "twin: the thread storage without scratch passed (%u problems)", t.problems);

   mm_pipeline_destroy(spills);
   mm_pipeline_destroy(plain);
   fixture_finish(&x);
}

/* Item 4: a pass referencing >128 distinct buffers/ranges defers quadratic linear scans to a single O(N log N)
 * sort+merge in mm_pass_end; mutation twin: overlapping/adjacent subranges collapse cleanly without duplicates. */
static void
test_many_pass_ranges(void)
{
   struct fixture x;
   if (!fixture_init(&x))
      return;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_SOLID, .color_formats = {MM_FMT_BGRA8_UNORM},
      .blend = {{.set = true, .opaque = true, .color_mask = 0xf}}, .solid_color = {1, 0, 0, 1},
      .attribute_count = 2, .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = mm_pipeline_new(x.dev, &pdesc);
   struct mm_pass_desc pd = {.colors = {{.image = x.rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
   struct mm_pass *pass = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
   CHECK(pipe && pass, "many ranges setup");

   struct mm_gpu *g = &x.f->gpu;
   struct mm_bo bufs[160];
   unsigned made = 0;
   for (unsigned i = 0; i < 160; i++) {
      if (!g->ops->bo_new(g->impl, 4096, false, "vb", &bufs[i]))
         break;
      made++;
      /* P6: a draw names the vertices it reads; 16 x 16 bytes, the whole binding */
      struct mm_draw d = {.pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 16,
                          .vertex_buffers = {bufs[i].gpu}, .vertex_buffer_size = {256}};
      CHECK(mm_pass_draw(pass, &d), "draw range %u", i);
      if (i % 4 == 0) {
         /* Mutation twin: overlapping & bridging slice `[gpu + 128, gpu + 512)` must merge cleanly into [gpu, gpu+512). */
         struct mm_draw ov = {.pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 24,
                              .vertex_buffers = {bufs[i].gpu + 128}, .vertex_buffer_size = {384}};
         CHECK(mm_pass_draw(pass, &ov), "overlap range %u", i);
      }
   }
   uint64_t vtc = 0, frag = 0;
   CHECK(made == 160 && mm_pass_end(pass, &vtc, &frag), "many ranges ended cleanly");
   const struct mm_range *ur = NULL;
   bool all = true;
   const unsigned nu = mm_pass_uses(pass, &ur, &all);
   bool sorted = true, merged_ok = true;
   for (unsigned i = 1; i < nu; i++) {
      if (ur[i].gpu <= ur[i - 1].gpu + ur[i - 1].size)
         sorted = false;
   }
   for (unsigned i = 0; i < 160; i += 4) {
      bool found = false;
      for (unsigned j = 0; j < nu; j++)
         if (ur[j].gpu == bufs[i].gpu && ur[j].size == 512)
            found = true;
      merged_ok &= found;
   }
   CHECK(!all && nu == 161 && sorted && merged_ok,
         "160 distinct VBOs + overlaps merged into 161 sorted ranges (%u, sorted=%d, merged=%d)",
         nu, sorted, merged_ok);

   for (unsigned i = 0; i < made; i++)
      g->ops->bo_free(g->impl, &bufs[i]);
   mm_pass_destroy(pass);
   mm_pipeline_destroy(pipe);
   fixture_finish(&x);
}


/* P3: the pass cache hands a buffer to one pass at a time. A buffer put back twice is kept once; a buffer a live pass
 * owns is never handed out again. The twin (mm_cache_mutation) turns the checks off: the same buffer then goes to two
 * passes, which is what the checks are for. */
static unsigned
cache_ownership_case(bool twin)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_gpu *g = &f->gpu;
   struct mm_device *dev = mm_device_new(g);
   CHECK(dev, "device: %s", mm_last_error());
   if (!dev) {
      mm_fake_gpu_destroy(f);
      return 0;
   }
   mm_cache_mutation = twin;
   unsigned handed_twice = 0;
   struct mm_bo a = {0}, b = {0}, copy;
   CHECK(g->ops->bo_new(g->impl, 65536, false, "mm-pass", &a), "bo");
   copy = a;
   mm_device_bo_cache_put_test(dev, &a);
   mm_device_bo_cache_put_test(dev, &copy); /* the same buffer again: a double put */
   struct mm_bo t1 = {0}, t2 = {0};
   const bool got1 = mm_device_bo_cache_take_test(dev, 65536, &t1);
   const bool got2 = mm_device_bo_cache_take_test(dev, 65536, &t2);
   handed_twice += got1 && got2 && t1.gpu == t2.gpu;
   /* a buffer a live pass owns (t1, taken above) put in by mistake while it is owned, then taken: refused */
   if (got1) {
      struct mm_bo again = t1;
      mm_device_bo_cache_put_test(dev, &again);
      struct mm_bo t3 = {0};
      const bool got3 = mm_device_bo_cache_take_test(dev, 65536, &t3);
      handed_twice += got3 && t3.gpu == t1.gpu;
   }
   uint64_t owned = 0, put = 0;
   mm_device_bo_cache_refusals(dev, &owned, &put);
   if (!twin)
      CHECK(got1 && !got2 && put == 1 && owned == 1 && !handed_twice,
            "P3: a buffer put back twice is kept once (%llu refused) and one a pass owns is not handed out again "
            "(%llu refused, %u handed twice)", (unsigned long long)put, (unsigned long long)owned, handed_twice);
   (void)b;
   mm_device_bo_cache_disown_test(dev, t1.gpu);
   if (got1)
      g->ops->bo_free(g->impl, &t1); /* ours: the cache holds no copy (the checks) or one (the twin's: freed with it) */
   mm_cache_mutation = 0;
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
   return handed_twice;
}

static void
test_cache_ownership(void)
{
   cache_ownership_case(false);
   const unsigned twin = cache_ownership_case(true);
   CHECK(twin > 0, "P3 twin: without the checks one buffer is handed to two passes (%u times)", twin);
}

void
mm_test_encoder(void)
{
   test_cache_ownership();
   test_clear();
   test_textured_draw();
   test_blended_draw();
   test_function_constants();
   test_fc_varyings();
   test_load();
   test_mrt();
   test_levels();
   test_scratch();
   test_vertex_textures();
   test_many_pass_ranges();
   test_heap_mark();
}
