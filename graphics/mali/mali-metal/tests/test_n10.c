/* SPDX-License-Identifier: MIT */
/*
 * N10: the vertex job that never completed. Every frame of backboardd's first launch on mali-metal (N9, N10) hung in
 * job 4 of its first pass -- the vertex job of draw 2, the first draw whose vertex function reads stage_in
 * attributes (QuartzCore's fixed_vert_lph_spc, specialised: attributes 0, 1 and 3 of a four-attribute vertex
 * descriptor). Its renderer state said 3 attributes, the count of those it reads, while its LD_ATTR of attribute 3
 * uses the index Metal gave it: past the count. The count is the last index read + 1 now, as PanVK patches it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"

static const void *
n10_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

/* the first vertex job past submission FROM: its renderer state and its attribute records */
static bool
vertex_job(struct mm_fake_gpu *f, unsigned from, uint64_t *rsd, uint64_t *attrs)
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s % MM_FAKE_MAX_SUBMITS].vtc_jc; jc;) {
         const void *job = n10_cpu(f, jc, pan_size(COMPUTE_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_VERTEX) {
            pan_section_unpack(job, COMPUTE_JOB, DRAW, d);
            *rsd = d.state;
            *attrs = d.attributes;
            return true;
         }
         jc = h.next;
      }
   return false;
}

static NmbRenderPipeline *
hole_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, unsigned attributes, unsigned unset)
{
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   /* position at 0, a float2 nobody reads at 8, uv at 8 too (attribute 2): a stride of 16; slot UNSET (if below
    * ATTRIBUTES) left as the frontend leaves a hole, all zero (MTLVertexFormatInvalid) */
   for (unsigned i = 0; i < attributes; i++)
      if (i != unset)
         rpd->attributes[i] = (struct NmbVertexAttribute){29, i ? 8 : 0, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   free(rpd);
   return rp;
}

/* One draw with RP; the vertex job's attribute count and records 0..2 (format >> 12, offset, buffer index). */
static bool
hole_draw(NmbDevice *dev, struct mm_fake_gpu *f, NmbRenderPipeline *rp, unsigned *count, unsigned fmt[3],
          unsigned off[3])
{
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0}, tint[4] = {1, 1, 1, 1};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbCommandBuffer *cb = rp ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const unsigned subs = f->nr_submits;
   bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
             mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) &&
             mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0);
   ok = ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
        mmd_command_buffer_wait(cb, 1000) == 0;
   CHECK(ok, "the draw: %s", mmd_last_error());

   uint64_t rsd = 0, attrs = 0;
   bool found = ok && vertex_job(f, subs, &rsd, &attrs);
   const void *r = found ? n10_cpu(f, rsd, pan_size(RENDERER_STATE)) : NULL;
   if (r) {
      pan_unpack((const struct mali_renderer_state_packed *)r, RENDERER_STATE, s);
      *count = s.shader.attribute_count;
   }
   for (unsigned i = 0; found && i < 3; i++) {
      const void *w = n10_cpu(f, attrs + i * pan_size(ATTRIBUTE), pan_size(ATTRIBUTE));
      if (!w) {
         found = false;
         break;
      }
      pan_unpack((const struct mali_attribute_packed *)w, ATTRIBUTE, a);
      fmt[i] = a.format >> 12;
      off[i] = a.offset | a.buffer_index << 24;
   }
   char *text = NULL;
   CHECK(found && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text),
         "the vertex job, its records, and pandecode accepts the chain:\n%s", text ? text : "");
   free(text);

   if (cb)
      mmd_command_buffer_release(cb);
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   return found && r;
}

static void
test_attribute_holes(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_ahole_vs_bc, mm_ahole_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_ahole_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(vs && fs, "mm_ahole_vs (attributes 0 and 2) and mm_tint_fs: %s", mmd_last_error());
   const unsigned zero = MALI_CONSTANT; /* the draw's MALI_PACK_FMT(CONSTANT, 0000, L), its format part */
   unsigned count, fmt[3], off[3];

   /* Three attributes: every record a format, attribute 2 uv at 8 in buffer 0, and the renderer state's count the
    * last index read + 1 (it reads 2 attributes, 0 and 2). */
   NmbRenderPipeline *rp = hole_pipeline(dev, vs, fs, 3, ~0u);
   CHECK(rp, "three attributes: the pipeline builds: %s", mmd_last_error());
   if (rp && hole_draw(dev, f, rp, &count, fmt, off))
      CHECK(count == 3 && fmt[0] != zero && fmt[2] != zero && off[2] == 8,
            "count 3 (%u), records 0 and 2 real (%#x %#x), uv at 8 in buffer 0 (%#x)", count, fmt[0], fmt[2], off[2]);
   mmd_render_pipeline_release(rp);

   /* N11: a descriptor of two attributes for a function that reads attribute 2 is not refused (it was: "reads
    * attribute 2, the vertex descriptor gives 2", and Core Animation aborted on the failed pipeline); Metal reads
    * zeros there, so record 2 is the constant-zero record, inside the count. */
   NmbRenderPipeline *short_rp = hole_pipeline(dev, vs, fs, 2, ~0u);
   CHECK(short_rp, "two attributes for a function that reads attribute 2: the pipeline builds (%s)",
         short_rp ? "" : mmd_last_error());
   if (short_rp && hole_draw(dev, f, short_rp, &count, fmt, off))
      CHECK(count == 3 && fmt[0] != zero && fmt[2] == zero,
            "count 3 (%u), record 0 real (%#x), record 2 constant zero (%#x, want %#x)", count, fmt[0], fmt[2], zero);
   mmd_render_pipeline_release(short_rp);

   /* N11: the phone's abort, "not supported: vertex attribute 1 (format 0, buffer 0)": the frontend passes the
    * descriptor up to its last set slot, a hole in between all zero. Slot 1 unset and slot 2 set: it builds, record
    * 1 is constant zero, record 2 still uv at 8 (twin: the unset slot is not mistaken for the set one after it). */
   NmbRenderPipeline *mid_rp = hole_pipeline(dev, vs, fs, 3, 1);
   CHECK(mid_rp, "attribute 1 unset (format 0) between 0 and 2: the pipeline builds (%s)",
         mid_rp ? "" : mmd_last_error());
   if (mid_rp && hole_draw(dev, f, mid_rp, &count, fmt, off))
      CHECK(count == 3 && fmt[0] != zero && fmt[1] == zero && fmt[2] != zero && off[2] == 8,
            "count 3 (%u), records 0 real (%#x), 1 constant zero (%#x), 2 real (%#x) at 8 (%#x)", count, fmt[0],
            fmt[1], fmt[2], off[2]);
   mmd_render_pipeline_release(mid_rp);

   /* the twin of the skip: a set slot of an unknown format is still refused, by name */
   struct NmbRenderPipelineDescriptor *bad = calloc(1, sizeof(*bad));
   bad->vertex = vs;
   bad->fragment = fs;
   bad->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   bad->vertex_inputs = 1;
   bad->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   bad->attributes[1] = (struct NmbVertexAttribute){9999, 8, 0};
   bad->attributes[2] = (struct NmbVertexAttribute){29, 8, 0};
   bad->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *bad_rp = vs && fs ? mmd_render_pipeline_new(dev, bad) : NULL;
   CHECK(!bad_rp && strstr(mmd_last_error(), "vertex attribute 1 (format 9999"),
         "a set slot of format 9999: refused by name (%s)", bad_rp ? "built" : mmd_last_error());
   mmd_render_pipeline_release(bad_rp);
   free(bad);

   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}


/* N10.2: a pass of more than 128 ranges (backboardd's, at the first touch after the display slept) synced the whole of
 * every imported buffer of the process -- N10.1's SIGSEGV over one its owner had unmapped. The list grows now: 200
 * draws of 200 vertex buffers name each one, and no "all". Twin: ranges that overlap or touch are one. */
/* the first job of TYPE past submission FROM, as the CPU sees it */
static const void *
find_job(struct mm_fake_gpu *f, unsigned from, enum mali_job_type type)
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s % MM_FAKE_MAX_SUBMITS].vtc_jc; jc;) {
         const void *job = n10_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == type)
            return job;
         jc = h.next;
      }
   return NULL;
}

struct point_draw {
   bool drawn;
   unsigned mode, size_format; /* PRIMITIVE.draw_mode, .point_size_array_format */
   uint64_t size_array;       /* PRIMITIVE_SIZE as the size array's address */
   float fixed;               /* ... as the fixed size */
   uint64_t psiz_buffer;      /* the vertex job's R16F varying record's buffer address (0: none) */
};

/* One draw of 4 vertices as PRIMITIVE through RP; the tiler job's primitive and size, and where the vertex function's
 * point size goes. */
static struct point_draw
point_draw(NmbDevice *dev, struct mm_fake_gpu *f, NmbRenderPipeline *rp, unsigned primitive)
{
   struct point_draw r = {0};
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float tint[4] = {1, 1, 1, 1};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbCommandBuffer *cb = rp ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   const unsigned subs = f->nr_submits;
   bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
             mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0);
   r.drawn = ok && mmd_render_draw(e, primitive, 0, 4, 1, 0);
   CHECK(r.drawn, "a draw of primitive %u: %s", primitive, mmd_last_error());
   ok = r.drawn && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
   const void *tiler = ok ? find_job(f, subs, MALI_JOB_TYPE_TILER) : NULL;
   const void *vertex = ok ? find_job(f, subs, MALI_JOB_TYPE_VERTEX) : NULL;
   if (tiler && vertex) {
      pan_section_unpack(tiler, TILER_JOB, PRIMITIVE, pr);
      pan_section_unpack(tiler, TILER_JOB, PRIMITIVE_SIZE, ps);
      r.mode = pr.draw_mode;
      r.size_format = pr.point_size_array_format;
      r.size_array = ps.size_array;
      r.fixed = ps.fixed_sized;
      pan_section_unpack(vertex, COMPUTE_JOB, DRAW, d);
      /* the vertex function's records: position, point size (if written), uv */
      for (unsigned i = 0; i < 3; i++) {
         const void *w = n10_cpu(f, d.varyings + i * pan_size(ATTRIBUTE), pan_size(ATTRIBUTE));
         if (!w)
            break;
         pan_unpack((const struct mali_attribute_packed *)w, ATTRIBUTE, a);
         if ((a.format >> 12) != MALI_R16F)
            continue;
         const void *b = n10_cpu(f, d.varying_buffers + a.buffer_index * pan_size(ATTRIBUTE_BUFFER),
                                 pan_size(ATTRIBUTE_BUFFER));
         if (b) {
            pan_unpack((const struct mali_attribute_buffer_packed *)b, ATTRIBUTE_BUFFER, ab);
            CHECK(ab.stride == 2 && ab.size >= 8, "the point size buffer: 2 bytes a vertex (%llu), 4 vertices (%llu)",
                  (unsigned long long)ab.stride, (unsigned long long)ab.size);
            r.psiz_buffer = ab.pointer;
         }
      }
   }
   char *text = NULL;
   CHECK(!ok || (subs < f->nr_submits && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text)),
         "pandecode accepts the chain:\n%s", text ? text : "");
   free(text);
   if (cb)
      mmd_command_buffer_release(cb);
   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   return r;
}

static NmbRenderPipeline *
point_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs)
{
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
   return rp;
}

/* N11: point draws (refused before: "primitive 0 (M0: lines and triangles)", 1 of the phone's refusals). Metal's
 * point size is the vertex function's [[point_size]]: an fp16 varying buffer the tiler reads as its size array, as
 * Gallium's v6 path does; without one, a point is one pixel. */
static void
test_points(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *pl = mmd_library_new(dev, mm_psiz_vs_bc, mm_psiz_vs_bc_size, true);
   NmbLibrary *tl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *pvs = pl ? mmd_function_new(pl, "mm_psiz_vs") : NULL;
   NmbFunction *tvs = tl ? mmd_function_new(tl, "mm_tri_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(pvs && tvs && fs, "mm_psiz_vs, mm_tri_vs, mm_tint_fs: %s", mmd_last_error());
   NmbRenderPipeline *prp = point_pipeline(dev, pvs, fs), *trp = point_pipeline(dev, tvs, fs);
   CHECK(prp && trp, "the pipelines: %s", mmd_last_error());

   if (prp) {
      /* points with a point size: draw mode points, the size array the vertex function's fp16 point sizes */
      struct point_draw a = point_draw(dev, f, prp, MM_PRIM_POINT);
      CHECK(a.drawn && a.mode == MALI_DRAW_MODE_POINTS && a.size_format == MALI_POINT_SIZE_ARRAY_FORMAT_FP16 &&
               a.psiz_buffer && a.size_array == a.psiz_buffer,
            "points: mode %u (want %u), size array format %u (want fp16 %u), size array %#llx = the point size "
            "buffer %#llx",
            a.mode, MALI_DRAW_MODE_POINTS, a.size_format, MALI_POINT_SIZE_ARRAY_FORMAT_FP16,
            (unsigned long long)a.size_array, (unsigned long long)a.psiz_buffer);
      /* twin: triangles through the same pipeline keep the fixed one-pixel line width, no size array */
      struct point_draw b = point_draw(dev, f, prp, MM_PRIM_TRIANGLE_STRIP);
      CHECK(b.drawn && b.mode == MALI_DRAW_MODE_TRIANGLE_STRIP && b.size_format == 0 && b.fixed == 1.0f,
            "a triangle strip of the same pipeline: mode %u, no size array (%u), fixed size 1 (%g)", b.mode,
            b.size_format, b.fixed);
   }
   if (trp) {
      /* twin: points from a function without [[point_size]] are one pixel, and it gets no point size buffer */
      struct point_draw c = point_draw(dev, f, trp, MM_PRIM_POINT);
      CHECK(c.drawn && c.mode == MALI_DRAW_MODE_POINTS && c.size_format == 0 && c.fixed == 1.0f && !c.psiz_buffer,
            "points without point_size: mode %u, no size array (%u), fixed size 1 (%g), no buffer (%#llx)", c.mode,
            c.size_format, c.fixed, (unsigned long long)c.psiz_buffer);
   }

   mmd_render_pipeline_release(prp);
   mmd_render_pipeline_release(trp);
   mmd_function_release(pvs);
   mmd_function_release(tvs);
   mmd_function_release(fs);
   mmd_library_release(pl);
   mmd_library_release(tl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* N11: a refusal does not spin. Core Animation asks again for what it failed to get (N10.2: 40 s of backboardd at 100 %
 * CPU around 63 refusals). A pipeline refused for its vertex descriptor is refused before any compile, so asking 50
 * times costs no compile; the twin: a pipeline that builds does compile (the counter counts). */
static void
test_refusal_no_spin(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_ahole_vs_bc, mm_ahole_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_ahole_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   struct NmbRenderPipelineDescriptor *bad = calloc(1, sizeof(*bad));
   bad->vertex = vs;
   bad->fragment = fs;
   bad->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   bad->vertex_inputs = 1;
   bad->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   bad->attributes[1] = (struct NmbVertexAttribute){9999, 8, 0};
   bad->attributes[2] = (struct NmbVertexAttribute){29, 8, 0};
   bad->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   unsigned c0 = 0, c1 = 0, c2 = 0, h, st;
   mm_objects_shader_stats(dev, &c0, &h, &st);
   unsigned refused = 0;
   for (unsigned i = 0; vs && fs && i < 50; i++) {
      NmbRenderPipeline *rp = mmd_render_pipeline_new(dev, bad);
      refused += !rp;
      mmd_render_pipeline_release(rp);
   }
   mm_objects_shader_stats(dev, &c1, &h, &st);
   CHECK(refused == 50 && c1 == c0, "50 asks of a refused pipeline: 50 refusals (%u), no compile (%u)", refused,
         c1 - c0);
   NmbRenderPipeline *good = hole_pipeline(dev, vs, fs, 3, ~0u);
   mm_objects_shader_stats(dev, &c2, &h, &st);
   CHECK(good && c2 > c1, "twin: a pipeline that builds compiles (%u)", c2 - c1);
   mmd_render_pipeline_release(good);
   free(bad);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* N11: a steady stream of frames makes no kernel buffer for its passes. Each pass's descriptor buffers come from the
 * device's cache, filled by the command buffers before it as they complete (N10.2 on the phone: every pass created and
 * closed its own, 1807 creates of 366 us per 10 s). Twins: with the cache's limit at 0 every frame creates again; a pass
 * whose GPU work is not known done (a discarded encoder; a command buffer that faulted) gives nothing to the cache. */
static void
test_bo_cache(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *tl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = tl ? mmd_function_new(tl, "mm_tri_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   NmbRenderPipeline *rp = point_pipeline(dev, vs, fs);
   CHECK(rp, "the pipeline: %s", mmd_last_error());
   struct mm_bo_cache_stats s[6];
   mm_objects_bo_cache_stats(dev, &s[0]);
   for (unsigned fr = 0; rp && fr < 5; fr++) {
      point_draw(dev, f, rp, MM_PRIM_TRIANGLE_STRIP);
      mm_objects_bo_cache_stats(dev, &s[fr + 1]);
   }
   CHECK(rp && s[1].creates > s[0].creates && s[5].creates == s[1].creates && s[5].reuses >= s[1].reuses + 4 &&
            s[5].count > 0,
         "frame 1 creates its pass buffers (%llu), frames 2-5 none (%llu), reusing (%llu); %u kept",
         (unsigned long long)(s[1].creates - s[0].creates), (unsigned long long)(s[5].creates - s[1].creates),
         (unsigned long long)(s[5].reuses - s[1].reuses), s[5].count);

   /* twin: a discarded encoder's pass gives its buffers back to the kernel, not to the cache */
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   struct mm_bo_cache_stats d0, d1;
   mm_objects_bo_cache_stats(dev, &d0);
   if (e)
      mmd_encoder_discard(e);
   mm_objects_bo_cache_stats(dev, &d1);
   CHECK(e && d1.count <= d0.count, "a discarded pass gives the cache nothing (%u, then %u)", d0.count, d1.count);
   if (cb)
      mmd_command_buffer_release(cb);

   /* twin: the cache's limit at 0 keeps nothing, and every frame creates its buffers again */
   mm_objects_bo_cache_limit(dev, 0);
   struct mm_bo_cache_stats z[3];
   mm_objects_bo_cache_stats(dev, &z[0]);
   for (unsigned fr = 0; rp && fr < 2; fr++) {
      point_draw(dev, f, rp, MM_PRIM_TRIANGLE_STRIP);
      mm_objects_bo_cache_stats(dev, &z[fr + 1]);
   }
   CHECK(z[0].count == 0 && z[1].creates > z[0].creates && z[2].creates > z[1].creates && z[2].count == 0,
         "limit 0: nothing kept (%u), each frame creates (%llu, %llu)", z[0].count,
         (unsigned long long)(z[1].creates - z[0].creates), (unsigned long long)(z[2].creates - z[1].creates));

   free(pass);
   mmd_queue_release(q);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(tl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

static void
test_many_uses(void)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_gpu *g = &f->gpu;
   struct mm_device *dev = mm_device_new(g);
   CHECK(dev, "device: %s", mm_last_error());
   if (!dev) {
      mm_fake_gpu_destroy(f);
      return;
   }
   enum { N = 200 };
   struct mm_bo target = {0}, *vb = calloc(N, sizeof(*vb));
   bool ok = g->ops->bo_new(g->impl, 64 * 64 * 4, false, "target", &target);
   for (unsigned i = 0; ok && i < N; i++)
      ok = g->ops->bo_new(g->impl, 4096, false, "vb", &vb[i]);
   struct mm_image *rt = ok ? mm_image_new(dev, MM_FMT_BGRA8_UNORM, 64, 64, target.gpu, 64 * 4) : NULL;
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV,
      .fs = MM_FS_SOLID,
      .color_formats = {MM_FMT_BGRA8_UNORM},
      .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}},
      .buffer_stride = {16},
   };
   struct mm_pipeline *pipe = rt ? mm_pipeline_new(dev, &pdesc) : NULL;
   CHECK(pipe, "the pipeline: %s", mm_last_error());
   struct mm_pass_desc pd = {.colors = {{.image = rt, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE}}};
   struct mm_pass *pass = pipe ? mm_pass_begin(dev, &pd) : NULL;
   unsigned drawn = 0;
   for (unsigned i = 0; pass && i < N; i++) {
      struct mm_draw d = {.pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4, /* the binding */
                          .vertex_buffers = {vb[i].gpu}, .vertex_buffer_size = {64}};
      drawn += mm_pass_draw(pass, &d);
   }
   CHECK(drawn == N, "%u of %u draws: %s", drawn, N, mm_last_error());
   const struct mm_range *ur = NULL;
   bool all = true;
   const unsigned nu = pass ? mm_pass_uses(pass, &ur, &all) : 0;
   unsigned covered = 0;
   for (unsigned i = 0; i < N; i++)
      for (unsigned j = 0; j < nu; j++)
         if (ur[j].gpu <= vb[i].gpu && vb[i].gpu + 64 <= ur[j].gpu + ur[j].size && !ur[j].written) {
            covered++;
            break;
         }
   bool target_written = false;
   for (unsigned j = 0; j < nu; j++)
      target_written |= ur[j].gpu <= target.gpu && target.gpu < ur[j].gpu + ur[j].size && ur[j].written;
   CHECK(!all && nu > 128 && covered == N && target_written,
         "the pass names its own ranges: %u of them (more than 128), all %u vertex buffers read (%u), the target "
         "written (%d), not every imported buffer (%d)",
         nu, N, covered, target_written, all);
   mm_pass_destroy(pass);

   /* twin: the same buffer at overlapping and touching ranges, and a separate one: two ranges */
   pass = pipe ? mm_pass_begin(dev, &pd) : NULL;
   const uint64_t at[3][2] = {{vb[0].gpu, 128}, {vb[0].gpu + 64, 128}, {vb[0].gpu + 192, 64}};
   for (unsigned i = 0; pass && i < 3; i++) {
      struct mm_draw d = {.pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = (uint32_t)at[i][1] / 16,
                          .vertex_buffers = {at[i][0]}, .vertex_buffer_size = {(uint32_t)at[i][1]}};
      mm_pass_draw(pass, &d);
   }
   const unsigned n2 = pass ? mm_pass_uses(pass, &ur, &all) : 0;
   bool merged = false;
   for (unsigned j = 0; j < n2; j++)
      merged |= ur[j].gpu == vb[0].gpu && ur[j].size == 256 && !ur[j].written;
   CHECK(n2 == 2 && merged && !all, "twin: overlapping and touching ranges are one (%u ranges, [+0, +256) %d)", n2,
         merged);
   mm_pass_destroy(pass);

   mm_pipeline_destroy(pipe);
   mm_image_destroy(rt);
   for (unsigned i = 0; i < N; i++)
      if (vb[i].gpu)
         g->ops->bo_free(g->impl, &vb[i]);
   free(vb);
   if (target.gpu)
      g->ops->bo_free(g->impl, &target);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

void
mm_test_n10(void)
{
   test_attribute_holes();
   test_many_uses();
   test_points();
   test_refusal_no_spin();
   test_bo_cache();
}
