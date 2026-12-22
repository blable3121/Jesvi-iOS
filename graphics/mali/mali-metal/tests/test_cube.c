/* SPDX-License-Identifier: MIT */
/*
 * Cube textures (MTLTextureTypeCube, 5): MapKit's snapshot service makes an 8x8 RGBA8 one, and mali-metal refused it
 * ("texture type 5 format 70 8x8x1"). As Mesa's linear cube image: six array layers, the faces +X -X +Y -Y +Z -Z,
 * each a whole chain of levels one array stride apart; replaceRegion and getBytes address a face by Metal's slice; a
 * draw sampling a texturecube binds a CUBE descriptor whose six surfaces are the faces, and an empty texturecube slot
 * reads a 1x1 cube null texture. Refused by name: a cube over a buffer, non-square faces, a cube as a colour
 * attachment, slice 6, a blit of another face, its mipmaps generated.
 * Broken-variant twins: the face checker over a damaged copy (the faces' surfaces swapped, the stride halved, the
 * dimension 2D) must report a problem; and the slice checker given the 2D answer (every slice at face 0).
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#define S 8 /* MapKit's: 8x8 faces */

static const void *
cube_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

/* the first tiler job past submission FROM */
static const void *
cube_tiler(struct mm_fake_gpu *f, unsigned from)
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s % MM_FAKE_MAX_SUBMITS].vtc_jc; jc;) {
         const void *job = cube_cpu(f, jc, pan_size(COMPUTE_JOB));
         if (!job)
            return NULL;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER)
            return cube_cpu(f, jc, pan_size(TILER_JOB));
         jc = h.next;
      }
   return NULL;
}

/* face f's texels as replaceRegion put them: (x, y, f, 0xc0 + f) */
static void
cube_face_bytes(unsigned face, unsigned size, uint8_t *out)
{
   for (unsigned y = 0; y < size; y++)
      for (unsigned x = 0; x < size; x++)
         memcpy(out + (y * size + x) * 4, (uint8_t[4]){(uint8_t)x, (uint8_t)y, (uint8_t)face, (uint8_t)(0xc0 + face)},
                4);
}

#define CPROBLEM(quiet, n, ...)                                                                                \
   do {                                                                                                         \
      (n)++;                                                                                                    \
      if (!(quiet)) {                                                                                           \
         fprintf(stderr, "  cube: ");                                                                           \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

/* What the GPU reads through a cube's TEXTURE descriptor: a CUBE of size x size, one level, and six surfaces, face f's
 * at the bytes replaceRegion put into slice f (its texel (3, 5) checked) */
struct cube_view {
   unsigned dimension, width, height, levels;
   uint64_t surface[6];
   uint32_t row_stride[6];
};

static unsigned
cube_check(struct mm_fake_gpu *f, const struct cube_view *v, unsigned size, bool quiet)
{
   unsigned n = 0;
   if (v->dimension != MALI_TEXTURE_DIMENSION_CUBE)
      CPROBLEM(quiet, n, "dimension %u, not the cube's", v->dimension);
   if (v->width != size || v->height != size || v->levels != 1)
      CPROBLEM(quiet, n, "%ux%u, %u levels", v->width, v->height, v->levels);
   for (unsigned face = 0; face < 6; face++) {
      const uint8_t *px = cube_cpu(f, v->surface[face] + 5 * (uint64_t)v->row_stride[face] + 3 * 4, 4);
      if (!px || px[0] != 3 || px[1] != 5 || px[2] != face || px[3] != 0xc0 + face)
         CPROBLEM(quiet, n, "face %u's surface at 0x%llx reads %02x%02x%02x%02x at (3, 5)", face,
                  (unsigned long long)v->surface[face], px ? px[0] : 0, px ? px[1] : 0, px ? px[2] : 0,
                  px ? px[3] : 0);
   }
   return n;
}

static bool
cube_view_read(struct mm_fake_gpu *f, const struct mali_texture_packed *tex, struct cube_view *v)
{
   memset(v, 0, sizeof(*v));
   pan_unpack(tex, TEXTURE, t);
   v->dimension = t.dimension;
   v->width = t.width;
   v->height = t.height;
   v->levels = t.levels;
   /* v6's payload of a cube (pan_emit_iview_texture_payload): for each level, its six faces */
   const uint8_t *sws = t.surfaces ? cube_cpu(f, t.surfaces, 6 * pan_size(SURFACE_WITH_STRIDE)) : NULL;
   if (!sws)
      return false;
   for (unsigned face = 0; face < 6; face++) {
      pan_unpack((const struct mali_surface_with_stride_packed *)(sws + face * pan_size(SURFACE_WITH_STRIDE)),
                 SURFACE_WITH_STRIDE, sf);
      v->surface[face] = sf.pointer;
      v->row_stride[face] = sf.row_stride;
   }
   return true;
}

static void cv_swap(struct cube_view *v) { uint64_t s = v->surface[1]; v->surface[1] = v->surface[2]; v->surface[2] = s; }
static void cv_half(struct cube_view *v) { for (unsigned i = 1; i < 6; i++) v->surface[i] = v->surface[0] + (v->surface[i] - v->surface[0]) / 2; }
static void cv_flat(struct cube_view *v) { v->dimension = MALI_TEXTURE_DIMENSION_2D; }
static void cv_one(struct cube_view *v) { for (unsigned i = 1; i < 6; i++) v->surface[i] = v->surface[0]; }

/* Each slice read back by getBytes is the face replaceRegion put there; READ_SLICE maps the asked slice to the one read
 * (the identity; the twin: always 0, a texture that ignored the slice as a 2D one does) */
static unsigned
slice_check(NmbTexture *t, uint64_t (*read_slice)(uint64_t), bool quiet)
{
   unsigned n = 0;
   const uint64_t all[6] = {0, 0, 0, S, S, 1};
   for (uint64_t face = 0; face < 6; face++) {
      uint8_t want[S * S * 4], got[S * S * 4];
      cube_face_bytes((unsigned)face, S, want);
      memset(got, 0, sizeof(got));
      if (!mmd_texture_get_bytes(t, got, S * 4, 0, sizeof(got), all, 0, read_slice(face)) ||
          memcmp(got, want, sizeof(got)))
         CPROBLEM(quiet, n, "getBytes of slice %llu is not face %llu: %s", (unsigned long long)face,
                  (unsigned long long)face, mmd_last_error());
   }
   return n;
}

static uint64_t slice_same(uint64_t s) { return s; }
static uint64_t slice_zero(uint64_t s) { (void)s; return 0; }

void
mm_test_cube(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);

   /* MapKit's: texture type 5 format 70 8x8x1, 1 levels, 1 samples */
   struct NmbTextureDescriptor td = {.type = 5, .format = 70 /* RGBA8Unorm */, .width = S, .height = S, .depth = 1,
                                     .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
   NmbTexture *t = mmd_texture_new(dev, &td);
   struct NmbTextureDescriptor got = {0};
   if (t)
      mmd_texture_describe(t, &got);
   CHECK(t && got.type == 5 && got.width == S && got.height == S && got.array_length == 1,
         "an 8x8 RGBA8 cube texture (before: \"texture type 5 format 70 8x8x1\"): %s", mmd_last_error());
   /* levels, as a 2D texture of the face's size has: 8, 4, 2, 1 */
   struct NmbTextureDescriptor tl = td;
   tl.levels = 4;
   NmbTexture *tlev = mmd_texture_new(dev, &tl);
   CHECK(tlev, "a cube of 4 levels: %s", mmd_last_error());
   tl.levels = 5;
   CHECK(!mmd_texture_new(dev, &tl) && strstr(mmd_last_error(), "texture type 5"),
         "a cube of 5 levels, past an 8x8 face's 4: refused by name: %s", mmd_last_error());
   /* BGRA8 and RGBA16Float, other formats a 2D texture takes */
   struct NmbTextureDescriptor tf = td;
   tf.format = 80;
   NmbTexture *tbgra = mmd_texture_new(dev, &tf);
   tf.format = 115;
   NmbTexture *thalf = mmd_texture_new(dev, &tf);
   CHECK(tbgra && thalf, "BGRA8 and RGBA16Float cubes: %s", mmd_last_error());
   struct NmbTextureDescriptor bad = td;
   bad.height = S / 2;
   CHECK(!mmd_texture_new(dev, &bad) && strstr(mmd_last_error(), "a cube texture"),
         "an 8x4 cube: refused by name: %s", mmd_last_error());
   NmbBuffer *onb = mmd_buffer_new(dev, 4096, 0, NULL);
   CHECK(onb && !mmd_texture_new_on_buffer(onb, &td, 0, 64, false) && strstr(mmd_last_error(), "a cube texture"),
         "a cube over a buffer's bytes: refused by name (Mesa's layout only): %s", mmd_last_error());

   /* replaceRegion of each face by its slice; getBytes of each back */
   const uint64_t all[6] = {0, 0, 0, S, S, 1};
   bool put = t != NULL;
   for (unsigned face = 0; put && face < 6; face++) {
      uint8_t in[S * S * 4];
      cube_face_bytes(face, S, in);
      put = mmd_texture_replace(t, all, 0, face, in, S * 4, 0, sizeof(in));
   }
   CHECK(put, "replaceRegion of faces 0..5: %s", mmd_last_error());
   CHECK(t && slice_check(t, slice_same, false) == 0, "getBytes of each face");
   CHECK(t && slice_check(t, slice_zero, true) > 0, "twin \"every slice at face 0\": the slice checker did not see it");
   uint8_t scratch[S * S * 4];
   CHECK(t && !mmd_texture_replace(t, all, 0, 6, scratch, S * 4, 0, sizeof(scratch)) &&
            strstr(mmd_last_error(), "outside the texture"),
         "slice 6 of a cube: refused: %s", mmd_last_error());
   /* a face of level 2 (2x2) of the 4-level cube, read back */
   if (tlev) {
      const uint64_t l2[6] = {0, 0, 0, 2, 2, 1};
      const uint8_t in[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
      uint8_t back[16] = {0}, other[16] = {0};
      CHECK(mmd_texture_replace(tlev, l2, 2, 4, in, 8, 0, sizeof(in)) &&
               mmd_texture_get_bytes(tlev, back, 8, 0, sizeof(back), l2, 2, 4) && !memcmp(back, in, sizeof(in)) &&
               mmd_texture_get_bytes(tlev, other, 8, 0, sizeof(other), l2, 2, 3) && memcmp(other, in, sizeof(in)),
            "level 2 of face 4 of a 4-level cube, and face 3's level 2 not it: %s", mmd_last_error());
   }

   /* blits: any of the six faces, a seventh refused by name; mipmaps refused */
   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = mmd_blit_encoder_new(cb);
   NmbBuffer *dst = mmd_buffer_new(dev, S * S * 4, 0, NULL);
   const uint64_t o0[3] = {0, 0, 0}, sz[3] = {S, S, 1};
   CHECK(e && !mmd_blit_texture_to_buffer(e, t, 6, 0, o0, sz, dst, 0, S * 4, 0) &&
            strstr(mmd_last_error(), "a blit of slice 6"),
         "a blit of face 6: refused by name: %s", mmd_last_error());
   CHECK(e && !mmd_blit_generate_mipmaps(e, tlev) && strstr(mmd_last_error(), "of type 5"),
         "a cube's mipmaps: refused by name: %s", mmd_last_error());
   if (e)
      mmd_encoder_end(e);
   mmd_command_buffer_release(cb);
   cb = mmd_command_buffer_new(q);
   e = mmd_blit_encoder_new(cb);
   NmbBuffer *dst4 = mmd_buffer_new(dev, S * S * 4, 0, NULL);
   bool blit = e && t && dst4 && mmd_blit_texture_to_buffer(e, t, 0, 0, o0, sz, dst, 0, S * 4, 0) &&
               mmd_blit_texture_to_buffer(e, t, 4, 0, o0, sz, dst4, 0, S * 4, 0) && mmd_encoder_end(e) &&
               mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
   uint8_t face0[S * S * 4], face4[S * S * 4];
   cube_face_bytes(0, S, face0);
   cube_face_bytes(4, S, face4);
   CHECK(blit && !memcmp(mmd_buffer_contents(dst), face0, sizeof(face0)) &&
            !memcmp(mmd_buffer_contents(dst4), face4, sizeof(face4)) && memcmp(face0, face4, sizeof(face0)),
         "blits of faces 0 and 4 out to buffers: %s", mmd_last_error());
   mmd_buffer_release(dst4);
   mmd_command_buffer_release(cb);

   /* a draw sampling texturecube 1: the bound texture's descriptor is a CUBE over the six faces; unbound, the cube
    * null texture */
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_cube_fs_bc, mm_cube_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_cube_fs") : NULL;
   CHECK(vs && fs, "mm_cube_fs (a texturecube at texture 1): %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline sampling a texturecube builds: %s", mmd_last_error());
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
   for (unsigned run = 0; run < 2 && rp && t; run++) {
      cb = mmd_command_buffer_new(q);
      e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      const bool ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
                      mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_sampler(e, 2, smp, 0) &&
                      (run || mmd_encoder_set_texture(e, 2, t, 1));
      CHECK(ok && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "%s: a draw sampling texturecube 1, %s: %s", run ? "unbound" : "draw", run ? "unbound" : "bound",
            mmd_last_error());
      const void *tiler = cube_tiler(f, subs);
      const struct mali_texture_packed *tex = NULL;
      if (tiler) {
         pan_section_unpack(tiler, TILER_JOB, DRAW, dd);
         tex = dd.textures ? cube_cpu(f, dd.textures, 2 * pan_size(TEXTURE)) : NULL;
      }
      CHECK(tex, "the draw's texture table");
      if (tex) {
         pan_unpack(&tex[0], TEXTURE, t0);
         pan_unpack(&tex[1], TEXTURE, t1);
         CHECK(t0.dimension == MALI_TEXTURE_DIMENSION_2D && t0.width == 1, "empty slot 0 is the 2D null texture (%u)",
               t0.dimension);
         if (!run) {
            struct cube_view v;
            CHECK(cube_view_read(f, &tex[1], &v), "slot 1's six surfaces");
            CHECK(cube_check(f, &v, S, false) == 0, "slot 1 is the bound cube, its six faces as replaceRegion put them");
            static const struct {
               const char *name;
               void (*fn)(struct cube_view *);
            } twins[] = {
               {"faces 1 and 2 swapped", cv_swap},
               {"the face stride halved", cv_half},
               {"a 2D descriptor", cv_flat},
               {"every face face 0", cv_one},
            };
            for (unsigned i = 0; i < ARRAY_SIZE(twins); i++) {
               struct cube_view b = v;
               twins[i].fn(&b);
               CHECK(cube_check(f, &b, S, true) > 0, "twin \"%s\": the face checker did not see it", twins[i].name);
            }
         } else {
            CHECK(t1.dimension == MALI_TEXTURE_DIMENSION_CUBE && t1.width == 1 && t1.height == 1,
                  "unbound: slot 1 reads the 1x1 cube null texture (dimension %u, %ux%u)", t1.dimension, t1.width,
                  t1.height);
         }
      }
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text), "%s: pandecode:\n%s",
            run ? "unbound" : "draw", text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
   }
   /* a face as a colour attachment (mmtest pictures draws into one); there is no seventh */
   pass->colors[0].texture = t;
   pass->colors[0].slice = 6;
   cb = mmd_command_buffer_new(q);
   CHECK(t && !mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "level/slice/plane 0/6/0"),
         "a cube's slice 6 as a colour attachment: refused by name: %s", mmd_last_error());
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
   mmd_buffer_release(dst);
   mmd_buffer_release(onb);
   mmd_texture_release(target);
   mmd_queue_release(q);
   mmd_texture_release(tbgra);
   mmd_texture_release(thalf);
   mmd_texture_release(tlev);
   mmd_texture_release(t);
   mmd_device_release(dev);
}
