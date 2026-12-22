/* SPDX-License-Identifier: MIT */
/*
 * 2D array textures (MTLTextureType2DArray, 3): Spotlight makes a 360x360 RGBA16Float one of private storage on a heap,
 * read and written, and mali-metal refused it ("texture type 3 format 115"). As Mesa's image of array_size layers, each
 * a whole chain of levels one array stride apart: replaceRegion and getBytes address a layer by Metal's slice, a render
 * pass's colour attachment of slice s writes a 2D view of layer s (pan_fb_store_iview takes the view's layer), a whole
 * view is the array again. Refused by name: an array over a buffer, a compressed array, more than 2048 layers, slice
 * past the last.
 * Broken-variant twins: the slice checker given "every slice at slice 0" (a layer offset dropped), and the render
 * target checker given slice 0's base for slice 1.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"

#define AS 8 /* a small square of Spotlight's 360x360 */
#define AL 3 /* layers */

#define APROBLEM(quiet, n, ...)                                                                                \
   do {                                                                                                         \
      (n)++;                                                                                                    \
      if (!(quiet)) {                                                                                           \
         fprintf(stderr, "  array: ");                                                                          \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

/* slice s's texels as replaceRegion put them: RGBA16 halves (x, y, s, 0x5a00 + s) as raw bits */
static void
array_bytes(unsigned slice, uint16_t *out)
{
   for (unsigned y = 0; y < AS; y++)
      for (unsigned x = 0; x < AS; x++) {
         uint16_t *p = out + (y * AS + x) * 4;
         p[0] = (uint16_t)x;
         p[1] = (uint16_t)y;
         p[2] = (uint16_t)slice;
         p[3] = (uint16_t)(0x5a00 + slice);
      }
}

static uint64_t slice_same(uint64_t s) { return s; }
static uint64_t slice_zero(uint64_t s) { (void)s; return 0; }

static unsigned
array_slice_check(NmbTexture *t, uint64_t (*read_slice)(uint64_t), bool quiet)
{
   unsigned n = 0;
   const uint64_t all[6] = {0, 0, 0, AS, AS, 1};
   for (uint64_t s = 0; s < AL; s++) {
      uint16_t want[AS * AS * 4], got[AS * AS * 4];
      array_bytes((unsigned)s, want);
      memset(got, 0, sizeof(got));
      if (!mmd_texture_get_bytes(t, got, AS * 8, 0, sizeof(got), all, 0, read_slice(s)) ||
          memcmp(got, want, sizeof(got)))
         APROBLEM(quiet, n, "getBytes of slice %llu is not what replaceRegion put there: %s", (unsigned long long)s,
                  mmd_last_error());
   }
   return n;
}

/* the colour writeback base of the last pass's fragment job */
static bool
array_rt_base(struct mm_fake_gpu *f, uint64_t *base, unsigned *stride)
{
   const void *job = mm_fake_gpu_cpu(f, f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS].frag_jc,
                                     pan_size(FRAGMENT_JOB));
   if (!job)
      return false;
   pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, payload);
   const uint8_t *fbd = mm_fake_gpu_cpu(f, payload.framebuffer & ~0x3full, 1024);
   if (!fbd)
      return false;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   unsigned off = pan_size(FRAMEBUFFER);
   if (fb.has_zs_crc_extension)
      off = ALIGN_POT(off, pan_alignment(ZS_CRC_EXTENSION)) + pan_size(ZS_CRC_EXTENSION);
   off = ALIGN_POT(off, pan_alignment(RENDER_TARGET));
   pan_cast_and_unpack(fbd + off, RENDER_TARGET, rt);
   *base = rt.rgb.writeback_buffer.base;
   *stride = rt.rgb.writeback_buffer.row_stride;
   return true;
}

/* slice s's target is slice 0's plus s array strides, its row stride a 2D level's */
static unsigned
array_rt_check(const uint64_t base[AL], const unsigned stride[AL], uint64_t layer_stride, bool quiet)
{
   unsigned n = 0;
   for (unsigned s = 0; s < AL; s++) {
      if (base[s] != base[0] + s * layer_stride)
         APROBLEM(quiet, n, "slice %u's target at 0x%llx, not slice 0's 0x%llx + %u x 0x%llx", s,
                  (unsigned long long)base[s], (unsigned long long)base[0], s, (unsigned long long)layer_stride);
      if (stride[s] != stride[0] || stride[s] < AS * 8)
         APROBLEM(quiet, n, "slice %u's row stride %u", s, stride[s]);
   }
   return n;
}

/* A heap's textures made on one thread and let go of on another, as Core Animation's are: with counts that are not atomic
 * the heap was freed under the next texture made from it (a crash here under the address sanitizer), or stayed "full". */
#define HEAP_ROUNDS 4000
struct heap_race {
   NmbHeap *heap;
   struct NmbTextureDescriptor desc;
   unsigned made;
};

static void *
heap_race_thread(void *arg)
{
   struct heap_race *h = arg;
   for (unsigned i = 0; i < HEAP_ROUNDS; i++) {
      NmbTexture *t = mmd_heap_new_texture(h->heap, &h->desc, UINT64_MAX);
      h->made += t != NULL;
      mmd_texture_release(t);
   }
   return NULL;
}

static void
heap_race_check(NmbDevice *dev, const struct NmbTextureDescriptor *like)
{
   struct heap_race h[4];
   pthread_t th[4];
   uint64_t sa[2] = {0};
   struct NmbTextureDescriptor d = *like;
   d.type = 2;
   d.array_length = 1;
   d.options = 2 << 4;
   NmbHeap *heap = mmd_device_heap_texture_size_and_align(dev, &d, sa) ? mmd_heap_new(dev, 0, 4 * sa[0], 2 << 4) : NULL;
   CHECK(heap, "a heap for four: %s", mmd_last_error());
   if (!heap)
      return;
   for (unsigned i = 0; i < 4; i++) {
      h[i] = (struct heap_race){heap, d, 0};
      pthread_create(&th[i], NULL, heap_race_thread, &h[i]);
   }
   for (unsigned i = 0; i < 4; i++)
      pthread_join(th[i], NULL);
   CHECK(h[0].made + h[1].made + h[2].made + h[3].made == 4 * HEAP_ROUNDS, "room for four, and one of four threads was refused");
   CHECK(mmd_heap_used_size(heap) == 0, "%llu bytes of an empty heap used", (unsigned long long)mmd_heap_used_size(heap));
   mmd_heap_release(heap);
}

void
mm_test_array(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);

   /* Spotlight's: texture type 3 format 115, read and write, private */
   struct NmbTextureDescriptor td = {.type = 3, .format = 115 /* RGBA16Float */, .width = AS, .height = AS,
                                     .depth = 1, .levels = 1, .samples = 1, .array_length = AL, .usage = 0x3};
   NmbTexture *t = mmd_texture_new(dev, &td);
   struct NmbTextureDescriptor got = {0};
   if (t)
      mmd_texture_describe(t, &got);
   CHECK(t && got.type == 3 && got.width == AS && got.height == AS && got.array_length == AL && got.format == 115,
         "an 8x8x3 RGBA16Float 2D array (before: \"texture type 3 format 115\"): %s", mmd_last_error());
   CHECK(mm_image_size_array(115, 360, 360, 1, 1) && mm_image_size_array(115, 360, 360, 4, 1) >=
            4 * (uint64_t)360 * 360 * 8, "Spotlight's 360x360 size: %llu bytes for 4 layers",
         (unsigned long long)mm_image_size_array(115, 360, 360, 4, 1));
   /* as Spotlight makes it: private, on a heap */
   struct NmbTextureDescriptor tp = td;
   tp.width = tp.height = 360;
   tp.options = 2 << 4; /* MTLResourceStorageModePrivate */
   uint64_t sa[2] = {0};
   NmbHeap *heap = mmd_device_heap_texture_size_and_align(dev, &tp, sa) ? mmd_heap_new(dev, 0, sa[0], 2 << 4) : NULL;
   NmbTexture *tpriv = heap ? mmd_heap_new_texture(heap, &tp, UINT64_MAX) : NULL;
   CHECK(sa[0] >= 360ull * 360 * 8 * AL && tpriv, "a private 360x360x3 RGBA16Float array on a heap (%llu bytes): %s",
         (unsigned long long)sa[0], mmd_last_error());
   mmd_texture_release(tpriv);
   mmd_heap_release(heap);
   heap_race_check(dev, &td);
   struct NmbTextureDescriptor tl = td;
   tl.levels = 4;
   NmbTexture *tlev = mmd_texture_new(dev, &tl);
   CHECK(tlev, "a 2D array of 4 levels: %s", mmd_last_error());
   struct NmbTextureDescriptor bad = td;
   bad.array_length = 2049;
   CHECK(!mmd_texture_new(dev, &bad) && strstr(mmd_last_error(), "a 2D array texture"),
         "2049 layers: refused by name: %s", mmd_last_error());
   bad = td;
   bad.format = 170; /* ASTC 4x4 */
   CHECK(!mmd_texture_new(dev, &bad), "a compressed array: refused: %s", mmd_last_error());
   NmbBuffer *onb = mmd_buffer_new(dev, 4096, 0, NULL);
   CHECK(onb && !mmd_texture_new_on_buffer(onb, &td, 0, AS * 8, false),
         "an array over a buffer's bytes: refused (Mesa's layout only): %s", mmd_last_error());
   bad = td;
   bad.type = 2;
   CHECK(!mmd_texture_new(dev, &bad), "a 2D texture of array length 3: refused: %s", mmd_last_error());

   /* replaceRegion of each slice; getBytes of each back */
   const uint64_t all[6] = {0, 0, 0, AS, AS, 1};
   bool put = t != NULL;
   for (unsigned s = 0; put && s < AL; s++) {
      uint16_t in[AS * AS * 4];
      array_bytes(s, in);
      put = mmd_texture_replace(t, all, 0, s, in, AS * 8, 0, sizeof(in));
   }
   CHECK(put, "replaceRegion of slices 0..2: %s", mmd_last_error());
   CHECK(t && array_slice_check(t, slice_same, false) == 0, "getBytes of each slice");
   CHECK(t && array_slice_check(t, slice_zero, true) > 0,
         "twin \"every slice at slice 0\": the slice checker did not see it");
   uint16_t scratch[AS * AS * 4];
   CHECK(t && !mmd_texture_replace(t, all, 0, AL, scratch, AS * 8, 0, sizeof(scratch)),
         "slice 3 of 3: refused: %s", mmd_last_error());
   if (tlev) {
      const uint64_t l2[6] = {0, 0, 0, 2, 2, 1};
      const uint16_t in[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
      uint16_t back[16] = {0}, other[16] = {0};
      CHECK(mmd_texture_replace(tlev, l2, 2, 2, in, 16, 0, sizeof(in)) &&
               mmd_texture_get_bytes(tlev, back, 16, 0, sizeof(back), l2, 2, 2) && !memcmp(back, in, sizeof(in)) &&
               mmd_texture_get_bytes(tlev, other, 16, 0, sizeof(other), l2, 2, 1) && memcmp(other, in, sizeof(in)),
            "level 2 of slice 2 of a 4-level array, and slice 1's level 2 not it: %s", mmd_last_error());
   }

   /* a whole view is the array again */
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, AL};
   NmbTexture *wv = t ? mmd_texture_new_view(t, 115, 3, lv, sl, true) : NULL;
   struct NmbTextureDescriptor vd = {0};
   if (wv)
      mmd_texture_describe(wv, &vd);
   CHECK(wv && vd.type == 3 && vd.array_length == AL, "a whole view of the array: %s", mmd_last_error());
   CHECK(wv && array_slice_check(wv, slice_same, false) == 0, "the whole view's slices are the array's");

   /* a pass into each slice: the target moves one array stride a slice */
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->width = pass->height = AS;
   uint64_t base[AL] = {0};
   unsigned stride[AL] = {0};
   bool passes = t != NULL;
   for (unsigned s = 0; passes && s < AL; s++) {
      pass->colors[0] = (struct NmbPassAttachment){.texture = t, .slice = s, .load = 2, .store = 1};
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      passes = e && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
               array_rt_base(f, &base[s], &stride[s]);
      mmd_command_buffer_release(cb);
   }
   CHECK(passes, "a cleared pass into each slice: %s", mmd_last_error());
   /* one level a layer: a layer is its level's rows, and the image holds all three */
   const uint64_t layer_stride = (uint64_t)stride[0] * AS;
   CHECK(mm_image_size_array(115, AS, AS, AL, 1) >= AL * layer_stride, "the image's %llu bytes hold %u layers of %llu",
         (unsigned long long)mm_image_size_array(115, AS, AS, AL, 1), AL, (unsigned long long)layer_stride);
   CHECK(passes && array_rt_check(base, stride, layer_stride, false) == 0, "each slice's target, one stride on");
   uint64_t flat[AL];
   for (unsigned s = 0; s < AL; s++)
      flat[s] = base[0];
   CHECK(passes && array_rt_check(flat, stride, layer_stride, true) > 0,
         "twin \"every slice's target slice 0's\": the target checker did not see it");
   pass->colors[0] = (struct NmbPassAttachment){.texture = t, .slice = AL, .load = 2, .store = 1};
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   CHECK(t && !mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "colour attachment 0"),
         "slice 3 of 3 as a colour attachment: refused by name: %s", mmd_last_error());
   mmd_command_buffer_release(cb);
   if (tlev) {
      /* level 1, slice 2 of the 4-level array */
      pass->colors[0] = (struct NmbPassAttachment){.texture = tlev, .slice = 2, .level = 1, .load = 2, .store = 1};
      pass->width = pass->height = AS / 2;
      cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      CHECK(e && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "a pass into level 1 of slice 2: %s", mmd_last_error());
      mmd_command_buffer_release(cb);
   }

   free(pass);
   mmd_queue_release(q);
   mmd_buffer_release(onb);
   mmd_texture_release(wv);
   mmd_texture_release(tlev);
   mmd_texture_release(t);
   mmd_device_release(dev);
}
