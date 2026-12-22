/* SPDX-License-Identifier: MIT */
/*
 * What the desk found reading the present path for N8 (backboardd's first frames on mali-metal), with twins:
 *
 *   - Core Animation's server commits a frame with commitAndWaitUntilSubmitted (the frontend: a commit, then a wait
 *     until scheduled) and then names the frame's surface in its swap; the kernel's present waits for the chains in
 *     its queue when the swap came (docs/ios27/PRESENT.md). mali-metal said "scheduled" before it submitted anything,
 *     so a swap could name a surface none of whose passes the kernel had. Scheduled now comes once the last pass is
 *     submitted, and earlier only before an event wait (the CPU may set the event once it is scheduled: test_sync);
 *   - instanced draws: QuartzCore's path_blit, buffer_image_blit and image_rect_blit vertex functions read
 *     [[instance_id]] (N7.1 built 11 path_blit pipelines), and mali-metal refused every draw of more than one
 *     instance or a base instance. As PanVK's and Gallium's v6 draws: the vertex job shades range x instances, each
 *     instance a padded vertex count apart (instance_size), per-vertex buffers repeat with that period (1D_MODULUS),
 *     and the base instance is FAU word 7, which the front end adds to [[instance_id]];
 *   - 3D textures: QuartzCore's colour cubes (fixed_frag_*_cp*, 24 of N7.1's pipelines, sample a texture3d), refused
 *     at creation ("texture type 7"); now PanVK's linear 3D image, filled z slice by z slice, and an empty texture3d
 *     slot reads a 3D null texture;
 *   - the extended-range formats: N8.2's backboardd built pipelines whose colour 0 is 550, the private
 *     RGB10A8_2P_XR10 Core Animation renders XR layers into, and mali-metal refused them ("unknown MTLPixelFormat");
 *     the bridge holds 550-555 in a format it has. mali-metal holds all six as RGBA16Float (SWEET_MTL2_DEXR's choice
 *     for 552-555): a pipeline's colour format, a texture's memory and the views of it; the CPU's access to such a
 *     texture refuses by name, its bytes being RGBA16Float's;
 *   - the format audit against what the bridge accepts: ARGB8 (84, 85) and the RGBX family (300-325), private formats
 *     metal2vulkan holds as RGBA with a rotated or x-channel view, are formats v6 has (A8R8G8B8, R8G8B8X8, ...); mali-metal
 *     refused them as unknown;
 *   - a pipeline's colour format, by the same standard: Core Animation builds pipelines for formats before any texture
 *     of them exists (N8.2's 550 came right after its five probe textures), and the bridge makes one for every
 *     two-plane YCbCr format (rendering the converted colour, its pass refused where it cannot) and the bfloat ones;
 *     mali-metal makes them too, with a stand-in target (RGBA16Float for YCbCr, float32 for bfloat); a YCbCr texture
 *     stays refused by name, so no pass renders into one. FigMetalTransfer's R10Unorm_PACKED / RG10Unorm_PACKED (588/589)
 *     pipelines likewise (stand-ins R16Unorm / RG16Unorm), with their textures refused.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"
#include "lib/pan_encoder.h"

static struct mm_fake_gpu *sched_gpu;
static unsigned sched_submits[4], nr_sched;

static void
on_sched(void *ctx)
{
   (void)ctx;
   if (nr_sched < 4)
      sched_submits[nr_sched] = sched_gpu->nr_submits, __atomic_store_n(&nr_sched, nr_sched + 1, __ATOMIC_RELEASE);
}

static bool
clear_pass(NmbCommandBuffer *cb, NmbTexture *target)
{
   struct NmbRenderPassDescriptor pass = {0};
   pass.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass.width = pass.height = 64;
   NmbEncoder *e = mmd_render_encoder_new(cb, &pass);
   return e && mmd_encoder_end(e);
}

static void
test_scheduled_after_submit(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   sched_gpu = mm_objects_fake_gpu(dev);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   NmbEvent *ev = mmd_event_new(dev, true);
   /* 0: a frame of three passes, as commitAndWaitUntilSubmitted commits it; 1, the twin: a wait for an event between
    * pass 0 and pass 1, which the CPU sets only once the command buffer is scheduled */
   for (unsigned run = 0; run < 2 && t && ev; run++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      nr_sched = 0;
      const unsigned before = sched_gpu->nr_submits;
      bool ok = clear_pass(cb, t) && (!run || mmd_command_buffer_wait_event(cb, ev, 1)) && clear_pass(cb, t) &&
                clear_pass(cb, t) && mmd_command_buffer_on_scheduled(cb, on_sched, NULL) &&
                mmd_command_buffer_commit(cb) && mmd_command_buffer_wait_scheduled(cb);
      CHECK(ok, "%s: committed and scheduled: %s", run ? "twin" : "frame", mmd_last_error());
      /* the handler runs on the completion thread just after the waiter is woken */
      for (int i = 0; i < 200 && ok && !__atomic_load_n(&nr_sched, __ATOMIC_ACQUIRE); i++)
         nanosleep(&(struct timespec){0, 5000000}, NULL);
      if (!run)
         CHECK(nr_sched == 1 && sched_submits[0] == before + 3,
               "scheduled once all 3 passes were in the kernel's queue (%u of them; before M4: 0)",
               nr_sched ? sched_submits[0] - before : 0);
      else {
         CHECK(nr_sched == 1 && sched_submits[0] == before + 1,
               "twin: scheduled before the event wait, after pass 0 (%u submitted), so the CPU can set the event",
               nr_sched ? sched_submits[0] - before : 0);
         CHECK(mmd_shared_event_set_value(ev, 1), "the CPU sets the event");
      }
      CHECK(mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4 &&
               sched_gpu->nr_submits == before + 3,
            "%s: completes, 3 passes submitted", run ? "twin" : "frame");
      mmd_command_buffer_release(cb);
   }
   mmd_event_release(ev);
   mmd_texture_release(t);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

static int sig_b_scheduled;

static void
on_sig_b_scheduled(void *ctx)
{
   (void)ctx;
   __atomic_store_n(&sig_b_scheduled, 1, __ATOMIC_RELEASE);
}

/* P8: frame A ends with an event signal and nothing else to do on the CPU; frame B follows. With A's GPU work still
 * running (the fake GPU held), B is scheduled at once, and A's event is set only once A is done. Twin
 * (MM_QM_SIGNALS_SYNCED: P7's, A run synced): B's commitAndWaitUntilSubmitted waits for A's GPU work. */
static void
test_signals_after(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   NmbEvent *ev = mmd_event_new(dev, true);
   for (unsigned twin = 0; twin < 2 && t && ev && q; twin++) {
      if (twin)
         mm_queue_mutation |= MM_QM_SIGNALS_SYNCED;
      __atomic_store_n(&sig_b_scheduled, 0, __ATOMIC_RELEASE);
      const uint64_t value = 1 + twin;
      mm_fake_gpu_hold(f, true);
      NmbCommandBuffer *a = mmd_command_buffer_new(q), *b = mmd_command_buffer_new(q);
      bool ok = a && b && clear_pass(a, t) && mmd_command_buffer_signal_event(a, ev, value) &&
                mmd_command_buffer_commit(a) && clear_pass(b, t) &&
                mmd_command_buffer_on_scheduled(b, on_sig_b_scheduled, NULL) && mmd_command_buffer_commit(b);
      CHECK(ok, "signals after: committed: %s", mmd_last_error());
      int sched = 0;
      for (int i = 0; i < 40 && ok && !(sched = __atomic_load_n(&sig_b_scheduled, __ATOMIC_ACQUIRE)); i++)
         nanosleep(&(struct timespec){0, 5000000}, NULL);
      const uint64_t held_value = mmd_shared_event_value(ev);
      mm_fake_gpu_hold(f, false);
      const bool done = ok && mmd_command_buffer_wait(a, 1000) == 0 && mmd_command_buffer_wait(b, 1000) == 0 &&
                        mmd_command_buffer_status(a) == 4 && mmd_command_buffer_status(b) == 4;
      const uint64_t after = mmd_shared_event_value(ev);
      mm_queue_mutation &= ~(unsigned)MM_QM_SIGNALS_SYNCED;
      printf("mali-metal: signals after the passes%s: with A on the GPU, B scheduled %s, the event %llu; after: %llu\n",
             twin ? " (twin: A synced)" : "", sched ? "yes" : "no (200 ms)", (unsigned long long)held_value,
             (unsigned long long)after);
      if (!twin)
         CHECK(sched && held_value == value - 1 && done && after == value,
               "P8: B scheduled while A runs, A's event set once A is done (%d, %llu, %llu)", sched,
               (unsigned long long)held_value, (unsigned long long)after);
      else
         CHECK(!sched && held_value == value - 1 && done && after == value,
               "P8 twin: B waits for A's GPU work to be scheduled (%d)", sched);
      if (a)
         mmd_command_buffer_release(a);
      if (b)
         mmd_command_buffer_release(b);
   }
   mm_fake_gpu_hold(f, false);
   if (ev)
      mmd_event_release(ev);
   if (t)
      mmd_texture_release(t);
   if (q)
      mmd_queue_release(q);
   mmd_device_release(dev);
}

/* ---- instanced draws ---------------------------------------------------------------------------------------------- */

static const void *
n8_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

struct n8_jobs {
   const void *vertex, *tiler;
};

/* the first vertex and tiler jobs past submission FROM */
static bool
n8_jobs(struct mm_fake_gpu *f, unsigned from, struct n8_jobs *j)
{
   j->vertex = j->tiler = NULL;
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s % MM_FAKE_MAX_SUBMITS].vtc_jc; jc;) {
         const void *job = n8_cpu(f, jc, pan_size(COMPUTE_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER && !n8_cpu(f, jc, pan_size(TILER_JOB)))
            return false;
         if (h.type == MALI_JOB_TYPE_VERTEX && !j->vertex)
            j->vertex = job;
         else if (h.type == MALI_JOB_TYPE_TILER && !j->tiler)
            j->tiler = job;
         if (j->vertex && j->tiler)
            return true;
         jc = h.next;
      }
   return false;
}

/* one draw of PRIMITIVE through RP: plain (indexed false) or of IB's three 16-bit indices. The command buffer
 * comes back in *CBP: its chains live until the caller releases it. */
static bool
n8_draw(NmbDevice *dev, NmbQueue *q, NmbTexture *target, NmbRenderPipeline *rp, bool indexed, NmbBuffer *ib,
        NmbBuffer *vbo, uint32_t instances, uint32_t base_instance, unsigned *subs, NmbCommandBuffer **cbp)
{
   (void)dev;
   struct NmbRenderPassDescriptor pass = {0};
   pass.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass.width = pass.height = 64;
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = mmd_render_encoder_new(cb, &pass);
   const float offset[2] = {0, 0}, tint[4] = {1, 1, 1, 1};
   *subs = mm_objects_fake_gpu(dev)->nr_submits;
   bool ok = e && mmd_render_set_pipeline(e, rp) &&
             (!vbo || (mmd_encoder_set_buffer(e, 1, vbo, 0, 0) && mmd_encoder_set_bytes(e, 1, offset, 8, 1) &&
                       mmd_encoder_set_bytes(e, 2, tint, sizeof(tint), 0))) &&
             (indexed ? mmd_render_draw_indexed(e, 3, 3, 0 /* UInt16 */, ib, 0, instances, 2, base_instance)
                      : mmd_render_draw(e, 3, 5, 3, instances, base_instance)) &&
             mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
   *cbp = cb;
   return ok;
}

static void
test_instanced(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbLibrary *tvl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *tfl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   NmbFunction *tvs = tvl ? mmd_function_new(tvl, "mm_tint_vs") : NULL;
   NmbFunction *tfs = tfl ? mmd_function_new(tfl, "mm_tint_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   rpd->vertex = tvs;
   rpd->fragment = tfs;
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *trp = tvs && tfs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp && trp, "pipelines of mm_vid_vs ([[instance_id]]) and mm_tint_vs (a vertex buffer): %s", mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const uint16_t idx[3] = {7, 9, 8};
   NmbBuffer *ib = mmd_buffer_new(dev, sizeof(idx), 0, idx);
   float pos[64];
   for (unsigned i = 0; i < 64; i++)
      pos[i] = (float)(i % 4) / 4;
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   NmbQueue *q = mmd_queue_new(dev);

   /* 0: 4 instances from 2, plain; 1: indexed, 2 instances from 1; 2, the twin: one instance, as before */
   const struct {
      bool indexed;
      uint32_t instances, base, range, first;
   } runs[3] = {{false, 4, 2, 3, 5}, {true, 2, 1, 3, 7 + 2}, {false, 1, 0, 3, 5}};
   for (unsigned r = 0; r < 3 && rp; r++) {
      unsigned subs = 0;
      NmbCommandBuffer *cb = NULL;
      CHECK(n8_draw(dev, q, target, rp, runs[r].indexed, ib, NULL, runs[r].instances, runs[r].base, &subs, &cb),
            "run %u: %u instance(s) from %u%s (before: \"not supported: instanced draws\"): %s", r, runs[r].instances,
            runs[r].base, runs[r].indexed ? ", indexed" : "", mmd_last_error());
      struct n8_jobs j;
      if (!n8_jobs(f, subs, &j)) {
         CHECK(false, "run %u: the vertex and tiler jobs", r);
         mmd_command_buffer_release(cb);
         continue;
      }
      const unsigned padded = runs[r].instances > 1 ? pan_padded_vertex_count(runs[r].range) : runs[r].range;
      struct mali_invocation_packed want;
      pan_pack_work_groups_compute(&want, 1, runs[r].range, runs[r].instances, 1, 1, 1, true, false);
      pan_section_unpack(j.vertex, COMPUTE_JOB, DRAW, vd);
      pan_section_unpack(j.tiler, TILER_JOB, DRAW, td2);
      CHECK(!memcmp(pan_section_ptr(j.vertex, COMPUTE_JOB, INVOCATION), &want, pan_size(INVOCATION)) &&
               !memcmp(pan_section_ptr(j.tiler, TILER_JOB, INVOCATION), &want, pan_size(INVOCATION)),
            "run %u: both jobs shade %u vertices x %u instances (pan_pack_work_groups_compute's invocation)", r,
            runs[r].range, runs[r].instances);
      CHECK(vd.instance_size == (runs[r].instances > 1 ? padded : 1) && td2.instance_size == vd.instance_size &&
               vd.offset_start == runs[r].first && td2.offset_start == runs[r].first,
            "run %u: instance size %u (want %u, the padded count), offset %lld", r, vd.instance_size,
            runs[r].instances > 1 ? padded : 1, (long long)vd.offset_start);
      const uint32_t *w = vd.push_uniforms ? n8_cpu(f, vd.push_uniforms, 32) : NULL;
      CHECK(w && w[7] == runs[r].base && w[3] == runs[r].first,
            "run %u: FAU word 7, the base instance the front end adds to [[instance_id]], is %u (%u)", r,
            runs[r].base, w ? w[7] : 0);
      /* the positions: one 16-byte record a vertex of every instance */
      const struct mali_attribute_buffer_packed *vb =
         td2.varying_buffers ? n8_cpu(f, td2.varying_buffers, 2 * pan_size(ATTRIBUTE_BUFFER)) : NULL;
      bool sized = false;
      for (unsigned b = 0; vb && b < 2; b++) {
         pan_unpack(&vb[b], ATTRIBUTE_BUFFER, ab);
         sized |= ab.pointer == td2.position && ab.size >= 16 * (runs[r].first + padded * runs[r].instances);
      }
      CHECK(sized, "run %u: the position buffer holds %u instances of %u vertices", r, runs[r].instances, padded);
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "run %u: pandecode:\n%s", r,
            text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }

   /* a vertex buffer: per vertex, repeating every padded count when instanced (1D_MODULUS), plain otherwise */
   for (unsigned r = 0; r < 2 && trp; r++) {
      const uint32_t instances = r ? 1 : 3;
      unsigned subs = 0;
      NmbCommandBuffer *cb = NULL;
      CHECK(n8_draw(dev, q, target, trp, false, NULL, vbo, instances, 0, &subs, &cb), "stage_in, %u instance(s): %s",
            instances, mmd_last_error());
      struct n8_jobs j;
      if (!n8_jobs(f, subs, &j)) {
         CHECK(false, "stage_in, %u instance(s): the vertex and tiler jobs", instances);
         mmd_command_buffer_release(cb);
         continue;
      }
      pan_section_unpack(j.vertex, COMPUTE_JOB, DRAW, vd);
      const struct mali_attribute_buffer_packed *ab0 =
         vd.attribute_buffers ? n8_cpu(f, vd.attribute_buffers, pan_size(ATTRIBUTE_BUFFER)) : NULL;
      if (!ab0) {
         CHECK(false, "the vertex job's attribute buffers");
         mmd_command_buffer_release(cb);
         continue;
      }
      pan_unpack(ab0, ATTRIBUTE_BUFFER, a);
      if (!r)
         CHECK(a.type == MALI_ATTRIBUTE_TYPE_1D_MODULUS && a.divisor == pan_padded_vertex_count(3) && a.stride == 16,
               "3 instances: buffer 0 repeats every %u vertices (type %u, divisor %u)", pan_padded_vertex_count(3),
               a.type, a.divisor);
      else
         CHECK(a.type == MALI_ATTRIBUTE_TYPE_1D && a.stride == 16, "twin, one instance: buffer 0 is plain 1D (%u)",
               a.type);
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "stage_in: pandecode:\n%s",
            text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }

   /* no instance: Metal draws nothing */
   unsigned subs = 0;
   struct n8_jobs j;
   NmbCommandBuffer *cb = NULL;
   CHECK(rp && n8_draw(dev, q, target, rp, false, NULL, NULL, 0, 0, &subs, &cb) && !n8_jobs(f, subs, &j),
         "0 instances: no vertex job: %s", mmd_last_error());
   mmd_command_buffer_release(cb);

   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_buffer_release(ib);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_render_pipeline_release(trp);
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_function_release(tvs);
   mmd_function_release(tfs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_library_release(tvl);
   mmd_library_release(tfl);
   mmd_device_release(dev);
}

/* QuartzCore's colour cubes: fixed_frag_lph_cph and _cpf (24 of N7.1's backboardd pipelines, fc_has_color_cube0/1
 * set) sample a texture3d, and mali-metal refused every 3D texture ("texture type 7"). As PanVK's linear
 * VK_IMAGE_TYPE_3D image: Mesa's layout, each level's z slices surface_stride_B apart, a 3D view of every slice; filled
 * by replaceRegion or a blit, z slices bytes_per_image apart in the caller's bytes; an empty texture3d slot reads a
 * 1x1x1 3D null image, so the descriptor's dimension is the sample instruction's. */
static void
test_texture_3d(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   enum { W = 4, H = 3, D = 5 };
   struct NmbTextureDescriptor td = {.type = 7, .format = 70 /* RGBA8Unorm */, .width = W, .height = H, .depth = D,
                                     .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   struct NmbTextureDescriptor got = {0};
   if (t)
      mmd_texture_describe(t, &got);
   CHECK(t && got.type == 7 && got.depth == D, "a %ux%ux%u RGBA8 3D texture (before: \"texture type 7\"): %s", W, H, D,
         mmd_last_error());
   struct NmbTextureDescriptor big = td;
   big.depth = 2049;
   CHECK(!mmd_texture_new(dev, &big) && strstr(mmd_last_error(), "not supported: texture type 7"),
         "twin: 2049 deep, past Metal's 3D limit: refused by name");
   NmbBuffer *onb = mmd_buffer_new(dev, 4096, 0, NULL);
   CHECK(onb && !mmd_texture_new_on_buffer(onb, &td, 0, 64, false) && strstr(mmd_last_error(), "texture type 7"),
         "twin: a 3D texture over a buffer's bytes stays refused (Mesa's layout only)");

   /* replaceRegion of every texel, z slices 80 bytes apart in the caller's bytes; read back 96 apart */
   uint8_t in[D * 80], out[D * 96];
   memset(in, 0, sizeof(in));
   for (unsigned z = 0; z < D; z++)
      for (unsigned y = 0; y < H; y++)
         for (unsigned x = 0; x < W; x++)
            memcpy(in + z * 80 + y * 20 + x * 4, (uint8_t[4]){(uint8_t)x, (uint8_t)y, (uint8_t)z, 0x5a}, 4);
   const uint64_t all[6] = {0, 0, 0, W, H, D};
   bool same = t && mmd_texture_replace(t, all, 0, 0, in, 20, 80, sizeof(in)) &&
               mmd_texture_get_bytes(t, out, 24, 96, sizeof(out), all, 0, 0);
   for (unsigned z = 0; same && z < D; z++)
      for (unsigned y = 0; y < H; y++)
         same = same && !memcmp(out + z * 96 + y * 24, in + z * 80 + y * 20, W * 4);
   CHECK(same, "replaceRegion and getBytes of every z slice, bytes_per_image apart: %s", mmd_last_error());
   const uint64_t past[6] = {0, 0, 3, W, H, 3};
   CHECK(t && !mmd_texture_replace(t, past, 0, 0, in, 20, 80, sizeof(in)), "twin: z 3, 3 deep, past 5 slices: refused");
   CHECK(t && !mmd_texture_replace(t, all, 0, 0, in, 20, 40, sizeof(in)),
         "twin: bytes_per_image 40, less than 3 rows of 20: refused");

   /* a blit of z slices 1..2 from a buffer, and back out to another */
   uint8_t z12[2 * 64];
   for (unsigned i = 0; i < sizeof(z12); i++)
      z12[i] = (uint8_t)(0x80 + i);
   NmbBuffer *src = mmd_buffer_new(dev, sizeof(z12), 0, z12), *dst = mmd_buffer_new(dev, D * 48, 0, NULL);
   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = mmd_blit_encoder_new(cb);
   const uint64_t o12[3] = {0, 0, 1}, s12[3] = {W, H, 2}, o0[3] = {0, 0, 0}, sall[3] = {W, H, D};
   bool blit = t && src && dst && e && mmd_blit_buffer_to_texture(e, src, 0, 16, 64, s12, t, 0, 0, o12) &&
               mmd_blit_texture_to_buffer(e, t, 0, 0, o0, sall, dst, 0, 16, 48) && mmd_encoder_end(e) &&
               mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
   const uint8_t *back = dst ? mmd_buffer_contents(dst) : NULL;
   for (unsigned z = 0; blit && back && z < D; z++)
      for (unsigned y = 0; y < H; y++)
         blit = blit && !memcmp(back + z * 48 + y * 16, z == 1 || z == 2 ? z12 + (z - 1) * 64 + y * 16 : in + z * 80 + y * 20,
                                16);
   CHECK(blit && back, "a buffer blit into z 1..2 (64 bytes an image), the whole texture back out (48): %s",
         mmd_last_error());
   mmd_command_buffer_release(cb);
   struct NmbTextureDescriptor td2 = td;
   td2.type = 2;
   td2.depth = 1;
   NmbTexture *flat = mmd_texture_new(dev, &td2);
   cb = mmd_command_buffer_new(q);
   e = mmd_blit_encoder_new(cb);
   CHECK(flat && e && !mmd_blit_buffer_to_texture(e, src, 0, 16, 64, s12, flat, 0, 0, o12) &&
            strstr(mmd_last_error(), "z 1, depth 2"),
         "twin: z slices of a 2D texture: refused by name");
   if (e)
      mmd_encoder_end(e);
   mmd_command_buffer_release(cb);
   cb = mmd_command_buffer_new(q);
   e = mmd_blit_encoder_new(cb);
   CHECK(t && e && !mmd_blit_generate_mipmaps(e, t), "twin: a 3D texture's mipmaps stay refused (slice 0 only)");
   if (e)
      mmd_encoder_end(e);
   mmd_command_buffer_release(cb);

   /* a draw sampling texture3d 1: the bound texture's descriptor is 3D, an empty slot 1 the 3D null image's */
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tex3d_fs_bc, mm_tex3d_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tex3d_fs") : NULL;
   CHECK(vs && fs, "mm_tex3d_fs (a texture3d at texture 1): %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "the pipeline builds: %s", mmd_last_error());
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &ttd);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0};
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   for (unsigned run = 0; run < 2 && rp; run++) {
      cb = mmd_command_buffer_new(q);
      e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      const bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                      mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_sampler(e, 2, smp, 0) &&
                      (run || mmd_encoder_set_texture(e, 2, t, 1));
      CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "%s: a draw sampling texture3d 1, %s: %s", run ? "twin" : "draw", run ? "unbound" : "bound",
            mmd_last_error());
      struct n8_jobs j;
      const struct mali_texture_packed *tex = NULL;
      if (n8_jobs(f, subs, &j)) {
         pan_section_unpack(j.tiler, TILER_JOB, DRAW, dd);
         tex = dd.textures ? n8_cpu(f, dd.textures, 2 * pan_size(TEXTURE)) : NULL;
      }
      if (!tex) {
         CHECK(false, "%s: the draw's texture table", run ? "twin" : "draw");
         mmd_command_buffer_release(cb);
         continue;
      }
      pan_unpack(&tex[0], TEXTURE, t0);
      pan_unpack(&tex[1], TEXTURE, t1);
      CHECK(t0.dimension == MALI_TEXTURE_DIMENSION_2D && t0.width == 1, "%s: empty slot 0 is the 2D null texture (%u)",
            run ? "twin" : "draw", t0.dimension);
      if (!run) {
         CHECK(t1.dimension == MALI_TEXTURE_DIMENSION_3D && t1.width == W && t1.height == H && t1.depth == D,
               "slot 1 is the bound %ux%ux%u texture, 3D (dimension %u, %ux%ux%u)", W, H, D, t1.dimension, t1.width,
               t1.height, t1.depth);
         /* what the GPU reads: texel (1, 2, 3) three surface strides and two rows in, as replaceRegion put it */
         const void *sws = t1.surfaces ? n8_cpu(f, t1.surfaces, pan_size(SURFACE_WITH_STRIDE)) : NULL;
         bool texel = false;
         if (sws) {
            pan_unpack((const struct mali_surface_with_stride_packed *)sws, SURFACE_WITH_STRIDE, sf);
            const uint8_t *px = n8_cpu(f, sf.pointer + 3 * (uint64_t)sf.surface_stride + 2 * (uint64_t)sf.row_stride + 4, 4);
            texel = sf.surface_stride >= sf.row_stride * H && px && px[0] == 1 && px[1] == 2 && px[2] == 3 &&
                    px[3] == 0x5a;
         }
         CHECK(texel, "the GPU's texel (1, 2, 3): z slices one surface stride apart in the bound memory");
      }
      else
         CHECK(t1.dimension == MALI_TEXTURE_DIMENSION_3D && t1.width == 1 && t1.height == 1 && t1.depth == 1,
               "twin: slot 1 unbound reads the 1x1x1 3D null texture (before: the 2D one; dimension %u)",
               t1.dimension);
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "%s: pandecode:\n%s",
            run ? "twin" : "draw", text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }
   /* a 3D texture is no colour attachment here */
   pass->colors[0].texture = t;
   cb = mmd_command_buffer_new(q);
   CHECK(t && !mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "a 3D texture as colour attachment"),
         "twin: a 3D texture as a colour attachment: refused by name");
   mmd_command_buffer_release(cb);

   free(pass);
   free(rpd);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_sampler_release(smp);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   mmd_texture_release(flat);
   mmd_queue_release(q);
   mmd_buffer_release(src);
   mmd_buffer_release(dst);
   mmd_buffer_release(onb);
   mmd_texture_release(t);
   mmd_device_release(dev);
}

/* ---- extended-range formats held as RGBA16Float ------------------------------------------------------------------ */

static char n8_refused_call[64];

static void
n8_on_refusal(const char *call, const char *reason)
{
   (void)reason;
   snprintf(n8_refused_call, sizeof(n8_refused_call), "%s", call ? call : "(encoder)");
}

/* the render target a clear pass into TARGET packs */
static bool
n8_target(NmbDevice *dev, NmbQueue *q, NmbTexture *target, struct MALI_RGB_RENDER_TARGET *rt)
{
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   const unsigned subs = f->nr_submits;
   bool ok = clear_pass(cb, target) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
             f->nr_submits > subs;
   const void *job = ok ? n8_cpu(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].frag_jc, pan_size(FRAGMENT_JOB)) : NULL;
   const uint8_t *fbd = NULL;
   if (job) {
      pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, p);
      fbd = n8_cpu(f, p.framebuffer & ~63ull, pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET));
   }
   if (fbd) {
      pan_cast_and_unpack(fbd + pan_size(FRAMEBUFFER), RGB_RENDER_TARGET, t);
      *rt = t;
   }
   mmd_command_buffer_release(cb);
   return fbd;
}

static void
test_held_xr(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 115, .write_mask = 0xf};
   NmbRenderPipeline *f16 = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(f16, "a pipeline into RGBA16Float: %s", mmd_last_error());
   struct NmbTextureDescriptor ftd = {.type = 2, .format = 115, .width = 64, .height = 64, .depth = 1, .levels = 1,
                                      .samples = 1};
   NmbTexture *ft = mmd_texture_new(dev, &ftd);
   struct MALI_RGB_RENDER_TARGET want = {0}, got = {0};
   CHECK(ft && n8_target(dev, q, ft, &want), "a pass into an RGBA16Float texture: %s", mmd_last_error());

   /* every held format: the pipeline, the texture and a draw into it are RGBA16Float's */
   static const uint64_t held[] = {550, 551, 552, 553, 554, 555};
   for (unsigned i = 0; i < sizeof(held) / sizeof(held[0]); i++) {
      rpd->colors[0].format = held[i];
      NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
      CHECK(rp, "a pipeline whose colour 0 is %llu builds (N8.2: 550 refused, unknown MTLPixelFormat): %s",
            (unsigned long long)held[i], mmd_last_error());
      struct NmbTextureDescriptor td = ftd;
      td.format = held[i];
      td.levels = 2;
      td.usage = 5; /* ShaderRead | RenderTarget */
      NmbTexture *t = mmd_texture_new(dev, &td);
      struct NmbTextureDescriptor d = {0};
      if (t)
         mmd_texture_describe(t, &d);
      CHECK(t && d.format == held[i], "a texture of %llu is made and keeps its format (%llu): %s",
            (unsigned long long)held[i], (unsigned long long)d.format, mmd_last_error());
      memset(&got, 0xa5, sizeof(got));
      CHECK(t && n8_target(dev, q, t, &got) && got.internal_format == want.internal_format &&
               got.writeback_format == want.writeback_format && got.swizzle == want.swizzle,
            "a pass into %llu writes RGBA16Float (internal %u, writeback %u; RGBA16Float: %u, %u)",
            (unsigned long long)held[i], got.internal_format, got.writeback_format, want.internal_format,
            want.writeback_format);
      if (t && rp) {
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         struct NmbRenderPassDescriptor pass = {0};
         pass.colors[0] = (struct NmbPassAttachment){.texture = t, .load = 2, .store = 1};
         pass.width = pass.height = 64;
         NmbEncoder *e = mmd_render_encoder_new(cb, &pass);
         CHECK(e && mmd_render_set_pipeline(e, rp) && mmd_render_draw(e, 3, 0, 3, 1, 0) && mmd_encoder_end(e) &&
                  mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
               "a draw through the %llu pipeline into the %llu texture: %s", (unsigned long long)held[i],
               (unsigned long long)held[i], mmd_last_error());
         mmd_command_buffer_release(cb);
         /* a held texture's mipmaps are RGBA16Float's */
         cb = mmd_command_buffer_new(q);
         e = mmd_blit_encoder_new(cb);
         CHECK(e && mmd_blit_generate_mipmaps(e, t) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
                  mmd_command_buffer_wait(cb, 1000) == 0,
               "mipmaps of a %llu texture: %s", (unsigned long long)held[i], mmd_last_error());
         mmd_command_buffer_release(cb);
      }
      mmd_texture_release(t);
      mmd_render_pipeline_release(rp);
   }

   /* the views: held on both sides is RGBA16Float memory either way, and DEXR's view of an RGBA16Float texture as
    * XR; a held texture as anything else, or a texture that is not RGBA16Float as XR, refused */
   struct NmbTextureDescriptor xtd = ftd;
   xtd.format = 550;
   NmbTexture *xt = mmd_texture_new(dev, &xtd);
   struct NmbTextureDescriptor btd = ftd;
   btd.format = 105; /* RG32Float: 8 bytes, not RGBA16Float */
   NmbTexture *bt = mmd_texture_new(dev, &btd);
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   const struct {
      NmbTexture *of;
      uint64_t as;
      bool ok;
      const char *what;
   } views[] = {
      {xt, 115, true, "550 as RGBA16Float"},  {xt, 554, true, "550 as BGR10_XR"},
      {ft, 552, true, "RGBA16Float as 552"},  {ft, 551, true, "RGBA16Float as 551"},
      {xt, 105, false, "twin: 550 as RG32Float"}, {xt, 113, false, "twin: 550 as RGBA16Uint"},
      {bt, 554, false, "twin: RG32Float as 554"},
   };
   for (unsigned i = 0; i < sizeof(views) / sizeof(views[0]); i++) {
      NmbTexture *v = views[i].of ? mmd_texture_new_view(views[i].of, views[i].as, 2, lv, sl, false) : NULL;
      struct NmbTextureDescriptor d = {0};
      if (v)
         mmd_texture_describe(v, &d);
      CHECK(views[i].of && !v == !views[i].ok && (!v || d.format == views[i].as), "a view of %s: %s (%s)",
            views[i].what, views[i].ok ? "made" : "refused", v ? "made" : mmd_last_error());
      if (v && views[i].as != 105 && views[i].as != 113) {
         memset(&got, 0xa5, sizeof(got));
         CHECK(n8_target(dev, q, v, &got) && got.internal_format == want.internal_format &&
                  got.writeback_format == want.writeback_format,
               "a pass into the view of %s writes RGBA16Float", views[i].what);
      }
      mmd_texture_release(v);
   }

   /* the CPU's access and buffer blits: refused by name (RGBA16Float's bytes are not Metal's XR bytes); a
    * texture-to-texture copy moves RGBA16Float to RGBA16Float */
   mm_set_refusal_hook(n8_on_refusal);
   uint8_t bytes[64 * 8] = {0};
   const uint64_t region[6] = {0, 0, 0, 8, 1, 1}, origin[3] = {0, 0, 0}, size[3] = {8, 1, 1};
   CHECK(xt && !mmd_texture_replace(xt, region, 0, 0, bytes, 64, 0, sizeof(bytes)) &&
            strstr(mmd_last_error(), "held as RGBA16Float") && !strcmp(n8_refused_call, "texture_replace"),
         "twin: replaceRegion of a 550 texture refused by name (%s: %s)", n8_refused_call, mmd_last_error());
   CHECK(xt && !mmd_texture_get_bytes(xt, bytes, 64, 0, sizeof(bytes), region, 0, 0) &&
            strstr(mmd_last_error(), "held as RGBA16Float") && !strcmp(n8_refused_call, "texture_get_bytes"),
         "twin: getBytes of a 550 texture refused by name (%s: %s)", n8_refused_call, mmd_last_error());
   CHECK(ft && mmd_texture_replace(ft, region, 0, 0, bytes, 64, 0, sizeof(bytes)),
         "replaceRegion of the RGBA16Float texture: %s", mmd_last_error());
   NmbBuffer *buf = mmd_buffer_new(dev, sizeof(bytes), 0, bytes);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = mmd_blit_encoder_new(cb);
   CHECK(e && !mmd_blit_buffer_to_texture(e, buf, 0, 64, 0, size, xt, 0, 0, origin) &&
            strstr(mmd_last_error(), "held as RGBA16Float"),
         "twin: a buffer into a 550 texture refused by name (%s)", mmd_last_error());
   CHECK(e && !mmd_blit_texture_to_buffer(e, xt, 0, 0, origin, size, buf, 0, 64, 0) &&
            strstr(mmd_last_error(), "held as RGBA16Float"),
         "twin: a 550 texture into a buffer refused by name (%s)", mmd_last_error());
   CHECK(e && mmd_blit_copy_texture(e, ft, 0, 0, origin, size, xt, 0, 0, origin) &&
            mmd_blit_copy_texture(e, xt, 0, 0, origin, size, ft, 0, 0, origin) && mmd_encoder_end(e) &&
            mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
         "texture copies between RGBA16Float and 550: %s", mmd_last_error());
   mmd_command_buffer_release(cb);

   /* a heap's texture of a held format: sized and made as RGBA16Float (backboardd's heaps, N8.2: one of 80) */
   NmbHeap *heap = mmd_heap_new(dev, 0, 1 << 20, 0);
   uint64_t sa[2] = {0}, fsa[2] = {0};
   NmbTexture *ht = heap && mmd_device_heap_texture_size_and_align(dev, &xtd, sa) &&
                          mmd_device_heap_texture_size_and_align(dev, &ftd, fsa) && sa[0] == fsa[0]
                       ? mmd_heap_new_texture(heap, &xtd, UINT64_MAX)
                       : NULL;
   CHECK(ht, "a heap's 550 texture, RGBA16Float's size (%llu, %llu): %s", (unsigned long long)sa[0],
         (unsigned long long)fsa[0], mmd_last_error());
   mmd_texture_release(ht);
   mmd_heap_release(heap);

   /* twins: a format nobody holds stays refused by name */
   rpd->colors[0].format = 549;
   NmbRenderPipeline *bad = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(!bad && strstr(mmd_last_error(), "colour format 549"), "twin: colour format 549 refused (%s)",
         mmd_last_error());
   mmd_render_pipeline_release(bad);
   mm_set_refusal_hook(NULL);

   mmd_buffer_release(buf);
   mmd_texture_release(bt);
   mmd_texture_release(xt);
   mmd_texture_release(ft);
   mmd_render_pipeline_release(f16);
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

/* the private formats v6 has: textures, a cleared pass into each, and a blended draw through a pipeline of each float
 * one (mm_np_fs writes floats) */
static void
test_private_formats(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbQueue *q = mmd_queue_new(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   static const struct {
      uint64_t format;
      bool floats;
   } fmts[] = {{84, true},  {85, true},  {300, true},  {301, true},  {302, false}, {303, false}, {304, false},
               {313, false}, {314, false}, {315, true}, {323, false}, {324, false}, {325, true}};
   for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
      const unsigned long long fm = (unsigned long long)fmts[i].format;
      struct NmbTextureDescriptor td = {.type = 2, .format = fmts[i].format, .width = 16, .height = 16, .depth = 1,
                                        .levels = 1, .samples = 1, .usage = 5};
      NmbTexture *t = mmd_texture_new(dev, &td);
      CHECK(t, "a texture of format %llu (before: unknown MTLPixelFormat): %s", fm, mmd_last_error());
      const bool renders = fmts[i].format != 302; /* RGBX8Snorm: v6 renders no snorm 8-bit target, as RGBA8Snorm */
      if (t && renders) {
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         struct NmbRenderPassDescriptor pass = {0};
         pass.colors[0] = (struct NmbPassAttachment){.texture = t, .load = 2, .store = 1};
         pass.width = pass.height = 16;
         NmbRenderPipeline *rp = NULL;
         if (fmts[i].floats) {
            rpd->colors[0] = (struct NmbColorAttachment){.format = fmts[i].format, .write_mask = 0xf, .blending = 1,
                                                          .source_rgb = 4, .destination_rgb = 5, .source_alpha = 1,
                                                          .destination_alpha = 5};
            rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
            CHECK(rp, "a blending pipeline into %llu: %s", fm, mmd_last_error());
         }
         const unsigned subs = f->nr_submits;
         NmbEncoder *e = mmd_render_encoder_new(cb, &pass);
         CHECK(e && (!rp || (mmd_render_set_pipeline(e, rp) && mmd_render_draw(e, 3, 0, 3, 1, 0))) &&
                  mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
               "a pass into %llu%s: %s", fm, rp ? " with a blended draw" : "", mmd_last_error());
         char *vtext = NULL, *ftext = NULL;
         if (f->nr_submits > subs)
            CHECK((!rp || mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &vtext)) &&
                     mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].frag_jc, &ftext),
                  "%llu: pandecode:\n%s%s", fm, vtext ? vtext : "", ftext ? ftext : "");
         free(vtext);
         free(ftext);
         mmd_command_buffer_release(cb);
         mmd_render_pipeline_release(rp);
      }
      mmd_texture_release(t);
   }
   /* twin: a private format v6 has none of (A1BGR5, metal2vulkan's candidates both missing on this GPU) stays refused */
   struct NmbTextureDescriptor td = {.type = 2, .format = 41, .width = 16, .height = 16, .depth = 1, .levels = 1,
                                     .samples = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   CHECK(!t && strstr(mmd_last_error(), "not supported"), "twin: A1BGR5Unorm refused by name (%s)", mmd_last_error());
   mmd_texture_release(t);
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

static void
test_pipeline_formats(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   /* every colour format the bridge makes a float pipeline for, by Metal's numbers: the uncompressed float/unorm
    * targets, the private ARGB8/RGBX ones, the held XR ones, the two-plane YCbCr ones and bfloat */
   static const uint16_t accepted[] = {
      1,   10,  11,  12,  20,  22,  25,  26,  30,  31,  32,  40,  42,  43,  55,  60,  62,  65,  66,  70,  71,  72,
      80,  81,  84,  85,  90,  92,  94,  105, 110, 112, 115, 116, 125, 300, 301, 302, 315, 325, 500, 502, 503, 505,
      506, 507, 508, 509, 510, 520, 522, 523, 525, 526, 527, 528, 529, 530, 540, 541, 542, 543, 544, 545, 546, 547,
      548, 550, 551, 552, 553, 554, 555, 564, 565, 566, 567, 568, 569, 570, 571, 572, 573, 574, 575, 576, 577, 578,
      579, 580, 581, 582, 583, 584, 585, 588, 589, 591, 592, 593, 594, 595, 596, 597, 598, 599, 600, 601, 602, 608, 609, 610,
      611, 612, 613, 615, 616, 617, 618, 619, 620};
   unsigned made = 0;
   for (unsigned i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
      rpd->colors[0] = (struct NmbColorAttachment){.format = accepted[i], .write_mask = 0xf, .blending = 1,
                                                    .source_rgb = 4, .destination_rgb = 5, .source_alpha = 1,
                                                    .destination_alpha = 5};
      NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
      CHECK(rp, "a pipeline whose colour 0 is %u (the bridge makes one): %s", accepted[i], mmd_last_error());
      made += rp != NULL;
      mmd_render_pipeline_release(rp);
   }
   CHECK(made == sizeof(accepted) / sizeof(accepted[0]), "%u of %zu pipelines made", made,
         sizeof(accepted) / sizeof(accepted[0]));
   /* twins: formats the bridge makes no colour target of (or this GPU has none of) stay refused by name */
   static const uint16_t refused[] = {41 /* A1BGR5 */, 93 /* RGB9E5 */, 160 /* PVRTC */, 180 /* ETC2 */,
                                      252 /* Depth32Float */, 501 /* one-plane 4:2:2 */, 556 /* RGBA16Float_XR */,
                                      603 /* R12Unorm_X4 */, 624 /* RGB10A8_2P */, 699 /* nothing */};
   for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      rpd->colors[0] = (struct NmbColorAttachment){.format = refused[i], .write_mask = 0xf};
      NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
      CHECK(!rp && strstr(mmd_last_error(), "not supported: colour format"), "twin: colour format %u refused (%s)",
            refused[i], mmd_last_error());
      mmd_render_pipeline_release(rp);
   }
   /* no pass renders into a YCbCr target: a YCbCr texture is refused by name where it is made (bind its planes) */
   struct NmbTextureDescriptor yd = {.type = 2, .format = 500, .width = 64, .height = 64, .depth = 1, .levels = 1,
                                     .samples = 1, .usage = 5};
   NmbTexture *yt = mmd_texture_new(dev, &yd);
   CHECK(!yt && strstr(mmd_last_error(), "not supported"), "twin: a YCbCr texture refused by name (%s)",
         mmd_last_error());
   mmd_texture_release(yt);
   /* nor into R10Unorm_PACKED / RG10Unorm_PACKED (588/589): their pipelines exist (FigMetalTransfer makes them before
    * any pass), their textures do not */
   for (uint64_t pf = 588; pf <= 589; pf++) {
      yd.format = pf;
      yt = mmd_texture_new(dev, &yd);
      CHECK(!yt && strstr(mmd_last_error(), "not supported"), "twin: a texture of %llu refused by name (%s)",
            (unsigned long long)pf, mmd_last_error());
      mmd_texture_release(yt);
   }
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

void
mm_test_n8(void)
{
   test_scheduled_after_submit();
   test_signals_after();
   test_instanced();
   test_texture_3d();
   test_held_xr();
   test_private_formats();
   test_pipeline_formats();
}
