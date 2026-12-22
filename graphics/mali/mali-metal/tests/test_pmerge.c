/* SPDX-License-Identifier: MIT */
/*
 * Pass merging (MM_PASS_MERGE): Core Animation ends and begins its passes on the drawable many times a frame (the app
 * open zoom on phone 2, 11 December: 18 passes a frame, the drawable's split four times by small offscreen passes),
 * and each split makes the GPU write the whole drawable back and read it in again. A render encoder begun on the
 * attachments of a pass this command buffer ended, loading them, continues that pass when nothing recorded since needs
 * the earlier pass first. The checks, on the fake GPU (the passes counted at the submit, each decoded by pandecode):
 *   - drawable, offscreen, drawable: two passes when merging (the offscreen one first), three when off or counted;
 *   - two encoders on the drawable back to back: one pass;
 *   - no merge when the pass between samples the drawable, renders into a texture the first pass sampled, when an
 *     event op was recorded after the first pass, or when the later encoder clears;
 *   - the merged pass's draws are all there (the device's draw count) and the pass counted once.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

struct pm_ctx {
   NmbDevice *dev;
   NmbRenderPipeline *rp;
   NmbBuffer *index, *verts;
   NmbTexture *main, *off, *tex, *tex2;
   NmbSampler *sampler;
   NmbEvent *ev;
};

static NmbRenderPipeline *
pm_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf, .blending = 1, .source_rgb = 1,
                                              .destination_rgb = 5, .source_alpha = 1, .destination_alpha = 5};
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){29 /* float2 */, 0, 0};
   d->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   d->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

/* one encoder: TARGET loaded (load 1) or cleared (2), stored; DRAWS tinted quads sampling SAMPLED */
static bool
pm_encoder(const struct pm_ctx *c, NmbCommandBuffer *cb, NmbTexture *target, unsigned load, unsigned draws,
           NmbTexture *sampled)
{
   const unsigned w = target == c->main ? 128 : 32, h = target == c->main ? 96 : 32;
   struct NmbRenderPassDescriptor rp = {.width = w, .height = h};
   rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = load, .store = 1};
   NmbEncoder *e = mmd_render_encoder_new(cb, &rp);
   const double vp[6] = {0, 0, (double)w, (double)h, 0, 1};
   const float ublk[8] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
   bool ok = e && mmd_render_set_viewport(e, vp);
   for (unsigned i = 0; ok && i < draws; i++)
      ok = mmd_render_set_pipeline(e, c->rp) && mmd_encoder_set_buffer(e, 1, c->verts, 64ull * i, 0) &&
           mmd_encoder_set_bytes(e, 1, ublk, sizeof(ublk), 1) && mmd_encoder_set_bytes(e, 2, ublk, sizeof(ublk), 0) &&
           mmd_encoder_set_texture(e, 2, sampled, 0) && mmd_encoder_set_sampler(e, 2, c->sampler, 0) &&
           mmd_render_draw_indexed(e, 3 /* triangle */, 6, 0 /* uint16 */, c->index, 0, 1, 0, 0);
   if (!ok) {
      if (e)
         mmd_encoder_discard(e);
      return false;
   }
   return mmd_encoder_end(e);
}

enum { PM_ABC, PM_BACK_TO_BACK, PM_READS_MAIN, PM_WRITES_READ, PM_EVENT, PM_CLEAR };
static const char *const pm_names[] = {"drawable, offscreen, drawable", "drawable twice", "the pass between samples the "
                                       "drawable", "the pass between renders into what the first sampled",
                                       "an event signal after the first", "the later encoder clears"};

/* the frame of shape WHAT with merging MODE: the passes submitted, the draws the device counted, decoded clean? */
static bool
pm_frame(const struct pm_ctx *c, unsigned what, int mode, unsigned *passes, uint64_t *draws, uint64_t *dpasses)
{
   mm_pass_merge = mode;
   NmbQueue *q = mmd_queue_new(c->dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(c->dev);
   const unsigned subs = f ? f->nr_submits : 0;
   struct mm_draw_stats s0, s1;
   mm_objects_draw_stats(c->dev, &s0);
   bool ok = cb && f;
   NmbTexture *first_reads = what == PM_WRITES_READ ? c->tex2 : c->tex;
   ok = ok && pm_encoder(c, cb, c->main, 2, 2, first_reads);
   if (ok && what == PM_EVENT)
      ok = mmd_command_buffer_signal_event(cb, c->ev, 1);
   if (ok && what != PM_BACK_TO_BACK) {
      if (what == PM_WRITES_READ)
         ok = pm_encoder(c, cb, c->tex2, 2, 1, c->tex);
      else
         ok = pm_encoder(c, cb, c->off, 2, 1, what == PM_READS_MAIN ? c->main : c->tex);
   }
   ok = ok && pm_encoder(c, cb, c->main, what == PM_CLEAR ? 2 : 1, 3, c->tex);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   CHECK(ok, "pass merge (%s, mode %d): the frame ran: %s", pm_names[what], mode, mmd_last_error());
   mm_objects_draw_stats(c->dev, &s1);
   *draws = s1.draws - s0.draws;
   *dpasses = s1.passes - s0.passes;
   *passes = ok ? f->nr_submits - subs : 0;
   bool clean = ok;
   for (unsigned i = subs; ok && i < f->nr_submits; i++) {
      const struct mm_fake_submit *sub = &f->submits[i % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      const bool v = !sub->vtc_jc || mm_test_decode(f, sub->vtc_jc, &text);
      free(text);
      text = NULL;
      const bool g = !sub->frag_jc || mm_test_decode(f, sub->frag_jc, &text);
      CHECK(v && g, "pass merge (%s, mode %d): submit %u decodes clean:\n%s", pm_names[what], mode, i - subs,
            text ? text : "");
      free(text);
      clean = clean && v && g;
   }
   if (cb)
      mmd_command_buffer_release(cb);
   if (q)
      mmd_queue_release(q);
   mm_pass_merge = 0;
   return clean;
}

void
mm_test_pmerge(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "pass merge device: %s", mmd_last_error());
   if (!dev)
      return;
   struct pm_ctx c = {.dev = dev};
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
   c.index = mmd_buffer_new(dev, sizeof(quad), 0, quad);
   c.verts = mmd_buffer_new(dev, 4096, 0, NULL);
   if (c.verts) {
      float *v = mmd_buffer_contents(c.verts);
      for (unsigned i = 0; i < 8; i++) {
         const float x = -1 + i * 0.25f, y = -1 + i * 0.25f;
         const float qd[16] = {x, y, 0, 0, x + 0.25f, y, 1, 0, x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 1, 1};
         memcpy(v + 16 * i, qd, sizeof(qd));
      }
   }
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 128, .height = 96, .levels = 1, .samples = 1,
                                     .usage = 5};
   c.main = mmd_texture_new(dev, &td);
   td.width = td.height = 32;
   c.off = mmd_texture_new(dev, &td);
   c.tex2 = mmd_texture_new(dev, &td);
   td.usage = 1;
   c.tex = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   c.sampler = mmd_sampler_new(dev, &sd);
   c.ev = mmd_event_new(dev, false);
   c.rp = vs && fs ? pm_pipeline(dev, vs, fs) : NULL;
   CHECK(c.index && c.verts && c.main && c.off && c.tex && c.tex2 && c.sampler && c.ev && c.rp,
         "pass merge: the frame's objects: %s", mmd_last_error());
   if (c.index && c.verts && c.main && c.off && c.tex && c.tex2 && c.sampler && c.ev && c.rp) {
      /* the passes submitted, off / counted only / merging; each shape's encoders and draws */
      static const unsigned encoders[] = {3, 2, 3, 3, 3, 3}, merged_passes[] = {2, 1, 3, 3, 3, 3};
      for (unsigned what = PM_ABC; what <= PM_CLEAR; what++) {
         const unsigned ndraws = what == PM_BACK_TO_BACK ? 5 : 6;
         for (int mode = 0; mode <= 2; mode++) {
            unsigned passes = 0;
            uint64_t draws = 0, dpasses = 0;
            const bool clean = pm_frame(&c, what, mode, &passes, &draws, &dpasses);
            const unsigned want = mode == 2 ? merged_passes[what] : encoders[what];
            CHECK(clean && passes == want && dpasses == want && draws == ndraws,
                  "pass merge (%s, mode %d): %u passes submitted, %llu counted (want %u), %llu draws (want %u), "
                  "decoded clean %d", pm_names[what], mode, passes, (unsigned long long)dpasses, want,
                  (unsigned long long)draws, ndraws, clean);
         }
      }
      /* a merged-away pass's buffers go back to the pass cache: warm, merging frames create no pass buffers */
      unsigned passes = 0;
      uint64_t draws = 0, dpasses = 0;
      (void)pm_frame(&c, PM_ABC, 2, &passes, &draws, &dpasses);
      struct mm_bo_cache_stats b0 = {0}, b1 = {0};
      mm_objects_bo_cache_stats(dev, &b0);
      for (unsigned i = 0; i < 8; i++)
         (void)pm_frame(&c, PM_ABC, 2, &passes, &draws, &dpasses);
      mm_objects_bo_cache_stats(dev, &b1);
      CHECK(b1.creates == b0.creates && passes == 2, "pass merge: 8 warm merging frames created %llu pass buffers "
            "(want 0; the merged-away pass's buffers must go back to the cache), %u passes",
            (unsigned long long)(b1.creates - b0.creates), passes);
      printf("mali-metal: pass merge: drawable/offscreen/drawable 3 -> 2 passes, drawable twice 2 -> 1; kept apart "
             "when the pass between samples the drawable or writes what the first read, after an event op, and for a "
             "clear\n");
   }
   if (c.ev)
      mmd_event_release(c.ev);
   mmd_render_pipeline_release(c.rp);
   mmd_sampler_release(c.sampler);
   mmd_texture_release(c.tex);
   mmd_texture_release(c.tex2);
   mmd_texture_release(c.off);
   mmd_texture_release(c.main);
   mmd_buffer_release(c.verts);
   mmd_buffer_release(c.index);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}
