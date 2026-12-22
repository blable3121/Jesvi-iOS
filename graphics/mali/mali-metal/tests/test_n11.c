/* SPDX-License-Identifier: MIT */
/*
 * N11: compressed textures. backboardd on mali-metal refused "texture type 2 format 204 828x1702x1" about 36 times
 * entering Settings: MTLPixelFormatASTC_4x4_LDR, Core Animation's full-screen app snapshots (switcher cards, launch
 * and suspend snapshots), which the frontend makes through newTextureWithBytesNoCopy's compressed path (a texture of
 * its own, filled by replaceRegion with packed rows of blocks). mali-metal now takes the 2D ASTC formats (Metal's
 * 186-236: sRGB, LDR, HDR, every block size), sampled as Mesa's v6 tables say (ASTC 2D LDR/HDR, the block size in the
 * surface pointer's low bits), linear, its rows rows of blocks. Each check has a twin that tells the fix from its
 * absence: a region off the block grid, rows too short, a view or copy as another format, a target, are refused.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#define ASTC_4X4_SRGB 186
#define ASTC_4X4 204
#define ASTC_5X4 205
#define ASTC_12X12 218
#define ASTC_8X8_HDR 230

static const void *
n11_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

/* a block's 16 bytes: its index, its row and a salt, so a block in another place or another row reads otherwise */
static void
n11_block(uint8_t out[16], uint32_t bx, uint32_t by, uint8_t salt)
{
   for (unsigned i = 0; i < 16; i++)
      out[i] = (uint8_t)(bx * 7 + by * 13 + i * 29 + salt + (bx >> 8) + (by >> 3));
}

static uint8_t *
n11_blocks(uint32_t nbx, uint32_t nby, uint8_t salt)
{
   uint8_t *b = malloc((size_t)nbx * nby * 16);
   for (uint32_t y = 0; y < nby && b; y++)
      for (uint32_t x = 0; x < nbx; x++)
         n11_block(b + ((size_t)y * nbx + x) * 16, x, y, salt);
   return b;
}

static NmbTexture *
n11_texture(NmbDevice *dev, uint64_t format, uint64_t w, uint64_t h, uint64_t levels)
{
   struct NmbTextureDescriptor td = {.type = 2, .format = format, .width = w, .height = h, .levels = levels,
                                     .samples = 1};
   return mmd_texture_new(dev, &td);
}

/* ---- the snapshot: creation, sizes, upload and read back in blocks ------------------------------------------- */

static void
test_snapshot_upload(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   enum { W = 828, H = 1702, NBX = 207, NBY = 426, ROW = NBX * 16 };
   /* the heap's answer: rows of 207 blocks at the 64-byte pitch (3328), 426 rows, a page-rounded total */
   struct NmbTextureDescriptor td = {.type = 2, .format = ASTC_4X4, .width = W, .height = H, .levels = 1,
                                     .samples = 1};
   uint64_t sa[2] = {0, 0};
   CHECK(mmd_device_heap_texture_size_and_align(dev, &td, sa) && sa[0] == ((3328ull * NBY + 16383) & ~16383ull) &&
            sa[1] == 16384,
         "heap size and align of an 828x1702 ASTC 4x4 texture: %llu, %llu (%s)", (unsigned long long)sa[0],
         (unsigned long long)sa[1], mmd_last_error());
   /* twin: a heap that sized it by pixels (4 bytes a pixel, the RGBA8 answer) asks four times as much */
   struct NmbTextureDescriptor rd = td;
   rd.format = 70;
   uint64_t ra[2] = {0, 0};
   CHECK(mmd_device_heap_texture_size_and_align(dev, &rd, ra) && ra[0] == ((3328ull * H + 16383) & ~16383ull) &&
            sa[0] * 3 < ra[0],
         "twin: RGBA8's answer (%llu) is four times the ASTC one (%llu)", (unsigned long long)ra[0],
         (unsigned long long)sa[0]);

   NmbTexture *t = n11_texture(dev, ASTC_4X4, W, H, 1);
   CHECK(t, "an 828x1702 ASTC 4x4 texture (backboardd's refusal of N10): %s", mmd_last_error());
   if (!t) {
      mmd_device_release(dev);
      return;
   }
   struct NmbTextureDescriptor got;
   mmd_texture_describe(t, &got);
   CHECK(got.format == ASTC_4X4 && got.width == W && got.height == H, "it describes itself as created");

   /* the frontend's newTextureWithBytesNoCopy: the whole texture, packed rows of blocks, its length as it computes it
    * (bytesPerRow x height in pixels: more than the bytes it has, which are only read as far as the blocks go) */
   uint8_t *up = n11_blocks(NBX, NBY, 0x5a), *back = calloc(1, (size_t)ROW * NBY);
   const uint64_t whole[6] = {0, 0, 0, W, H, 1};
   CHECK(up && back && mmd_texture_replace(t, whole, 0, 0, up, ROW, ROW * H, (uint64_t)ROW * NBY),
         "replaceRegion of the whole snapshot in packed block rows: %s", mmd_last_error());
   CHECK(mmd_texture_get_bytes(t, back, ROW, (uint64_t)ROW * NBY, (uint64_t)ROW * NBY, whole, 0, 0) &&
            !memcmp(up, back, (size_t)ROW * NBY),
         "getBytes reads every block back byte for byte");

   /* a region inside: blocks 2..4 of block rows 5..6, read with padded rows */
   const uint64_t inner[6] = {8, 20, 0, 12, 8, 1};
   uint8_t part[2][64];
   memset(part, 0xee, sizeof(part));
   CHECK(mmd_texture_get_bytes(t, part, 64, 128, 128, inner, 0, 0), "getBytes of 12x8 at 8,20: %s", mmd_last_error());
   bool same = true;
   for (unsigned r = 0; r < 2; r++)
      for (unsigned b = 0; b < 3; b++)
         same = same && !memcmp(part[r] + b * 16, up + ((size_t)(5 + r) * NBX + 2 + b) * 16, 16);
   CHECK(same && part[0][48] == 0xee && part[1][63] == 0xee, "the region's six blocks, each in its place");

   /* the bottom edge: 1702 is not a multiple of 4, so a region ending there may end inside a block */
   const uint64_t edge[6] = {824, 1700, 0, 4, 2, 1};
   uint8_t blk[16], one[16];
   n11_block(blk, 300, 9, 0); /* replace one edge block, read it back */
   CHECK(mmd_texture_replace(t, edge, 0, 0, blk, 16, 16, 16) && mmd_texture_get_bytes(t, one, 16, 16, 16, edge, 0, 0) &&
            !memcmp(one, blk, 16),
         "the last block at the bottom-right edge (824,1700 4x2) in and out: %s", mmd_last_error());

   /* twins: off the block grid, short of a block away from the edge, rows shorter than a row of blocks */
   const struct {
      uint64_t region[6], row;
      const char *what, *says;
   } bad[] = {
      {{2, 0, 0, 4, 4, 1}, 16, "x 2 (not on a block)", "whole blocks"},
      {{0, 1, 0, 4, 4, 1}, 16, "y 1 (not on a block)", "whole blocks"},
      {{0, 0, 0, 6, 4, 1}, 32, "6 wide, not to the edge", "whole blocks"},
      {{0, 0, 0, 4, 3, 1}, 16, "3 high, not to the edge", "whole blocks"},
      {{820, 1700, 0, 4, 2, 1}, 16, "4x2 at the bottom edge but not the right one ending on blocks", NULL},
      {{0, 0, 0, 8, 4, 1}, 16, "two blocks a row in 16 bytes", "outside the texture or its bytes"},
      {{828, 0, 0, 4, 4, 1}, 16, "past the right edge", "outside the texture or its bytes"},
   };
   for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      uint8_t junk[64] = {0};
      const bool in = mmd_texture_replace(t, bad[i].region, 0, 0, junk, bad[i].row, 64, 64);
      if (!bad[i].says) {
         /* 820..824 x 1700..1702: whole blocks across, the bottom edge down: allowed (Metal's rule) */
         CHECK(in, "region %s: allowed (%s)", bad[i].what, mmd_last_error());
         continue;
      }
      CHECK(!in && strstr(mmd_last_error(), bad[i].says), "twin: replaceRegion of %s refused by name (%s)",
            bad[i].what, mmd_last_error());
      CHECK(!mmd_texture_get_bytes(t, junk, bad[i].row, 64, 64, bad[i].region, 0, 0) &&
               strstr(mmd_last_error(), bad[i].says),
            "twin: getBytes of %s refused by name (%s)", bad[i].what, mmd_last_error());
   }
   /* the edge block twin wrote nothing outside its own block: the rest reads as uploaded */
   memcpy(up + ((size_t)425 * NBX + 206) * 16, blk, 16);
   memset(up + ((size_t)425 * NBX + 205) * 16, 0, 16); /* the allowed edge region at 820 wrote zeros */
   CHECK(mmd_texture_get_bytes(t, back, ROW, (uint64_t)ROW * NBY, (uint64_t)ROW * NBY, whole, 0, 0) &&
            !memcmp(up, back, (size_t)ROW * NBY),
         "after the twins: only the two edge blocks written changed");

   free(up);
   free(back);
   mmd_texture_release(t);
   mmd_device_release(dev);
}

/* ---- levels, blits, views, refusals --------------------------------------------------------------------------- */

static bool
n11_run(NmbQueue *q, bool (*encode)(NmbEncoder *, void *), void *ctx)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = cb ? mmd_blit_encoder_new(cb) : NULL;
   const bool ok = e && encode(e, ctx) && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) &&
                   mmd_command_buffer_wait(cb, 1000) == 0;
   if (!ok && e && cb)
      mmd_encoder_discard(e);
   if (cb)
      mmd_command_buffer_release(cb);
   return ok;
}

struct n11_blit {
   NmbBuffer *in, *out;
   NmbTexture *a, *b;
};

static bool
n11_blits(NmbEncoder *e, void *p)
{
   const struct n11_blit *c = p;
   /* level 1 of a 40x24 texture: 20x12, 5x3 blocks, rows of 80 bytes in buffer rows of 96 */
   const uint64_t o0[3] = {0, 0, 0}, s1[3] = {20, 12, 1}, sub[3] = {8, 4, 1}, so[3] = {4, 4, 0}, dof[3] = {12, 0, 0};
   return mmd_blit_buffer_to_texture(e, c->in, 0, 96, 0, s1, c->a, 0, 1, o0) &&
          mmd_blit_copy_texture(e, c->a, 0, 1, so, sub, c->b, 0, 0, dof) &&
          mmd_blit_texture_to_buffer(e, c->a, 0, 1, o0, s1, c->out, 0, 96, 0) &&
          mmd_blit_texture_to_buffer(e, c->b, 0, 0, o0, (const uint64_t[3]){20, 4, 1}, c->out, 4096, 96, 0);
}

static void
test_levels_and_blits(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   /* levels on the driver's memory: Mesa's linear layout of 40x24, 20x12, 10x6 */
   NmbTexture *a = n11_texture(dev, ASTC_4X4, 40, 24, 3), *b = n11_texture(dev, ASTC_4X4, 20, 4, 1);
   CHECK(a && b, "an ASTC 4x4 texture of three levels and a 20x4 one: %s", mmd_last_error());
   struct NmbTextureDescriptor md = {.type = 2, .format = ASTC_4X4, .width = 40, .height = 24, .levels = 3,
                                     .samples = 1};
   uint64_t sa[2] = {0, 0};
   CHECK(mmd_device_heap_texture_size_and_align(dev, &md, sa) && sa[0] >= (10 * 6 + 5 * 3 + 3 * 2) * 16,
         "heap size of three levels: %llu (%s)", (unsigned long long)sa[0], mmd_last_error());
   uint8_t in[96 * 3];
   for (unsigned r = 0; r < 3; r++) {
      for (unsigned x = 0; x < 5; x++)
         n11_block(in + r * 96 + x * 16, x, r, 0x21);
      memset(in + r * 96 + 80, 0xcc, 16); /* the buffer row's padding: never copied */
   }
   NmbBuffer *ib = mmd_buffer_new(dev, sizeof(in), 0, in), *ob = mmd_buffer_new(dev, 8192, 0, NULL);
   struct n11_blit c = {ib, ob, a, b};
   CHECK(a && b && n11_run(q, n11_blits, &c), "buffer to level 1, a copy of 2x1 blocks out, both read back: %s",
         mmd_last_error());
   const uint8_t *o = mmd_buffer_contents(ob);
   bool same = true;
   for (unsigned r = 0; r < 3; r++)
      same = same && !memcmp(o + r * 96, in + r * 96, 80);
   CHECK(same, "level 1 reads back its 5x3 blocks");
   /* b's row 0: blocks 3 and 4 from a's (1,1) and (2,1); the rest never written (zero) */
   uint8_t zero[16] = {0};
   CHECK(!memcmp(o + 4096 + 3 * 16, in + 96 + 16, 16) && !memcmp(o + 4096 + 4 * 16, in + 96 + 32, 16) &&
            !memcmp(o + 4096, zero, 16),
         "the texture copy moved whole blocks to block 3 of the other");
   uint8_t lv1[3][80];
   const uint64_t r1[6] = {0, 0, 0, 20, 12, 1};
   CHECK(a && mmd_texture_get_bytes(a, lv1, 80, 240, 240, r1, 1, 0) && !memcmp(lv1[2], in + 192, 80),
         "getBytes of level 1 agrees with the blit");

   /* twins of the blits: off the grid, between formats, rows too short */
   NmbTexture *rgba = n11_texture(dev, 70, 20, 4, 1), *five = n11_texture(dev, ASTC_5X4, 20, 4, 1);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = mmd_blit_encoder_new(cb);
   const uint64_t o0[3] = {0, 0, 0}, s4[3] = {4, 4, 1}, off[3] = {2, 0, 0}, s2[3] = {2, 4, 1};
   CHECK(e && !mmd_blit_copy_texture(e, a, 0, 0, off, s4, b, 0, 0, o0) && strstr(mmd_last_error(), "whole blocks"),
         "twin: a copy from x 2 refused by name (%s)", mmd_last_error());
   CHECK(e && !mmd_blit_buffer_to_texture(e, ib, 0, 96, 0, s2, b, 0, 0, o0) && strstr(mmd_last_error(), "whole blocks"),
         "twin: a buffer copy of 2 pixels across, not to the edge, refused by name (%s)", mmd_last_error());
   CHECK(e && rgba && !mmd_blit_copy_texture(e, rgba, 0, 0, o0, s4, b, 0, 0, o0) &&
            strstr(mmd_last_error(), "own format only"),
         "twin: RGBA8 into ASTC refused by name (%s)", mmd_last_error());
   CHECK(e && five && !mmd_blit_copy_texture(e, five, 0, 0, o0, (const uint64_t[3]){20, 4, 1}, b, 0, 0, o0) &&
            strstr(mmd_last_error(), "own format only"),
         "twin: ASTC 5x4 into ASTC 4x4 refused by name (%s)", mmd_last_error());
   CHECK(e && !mmd_blit_buffer_to_texture(e, ib, 0, 32, 0, (const uint64_t[3]){20, 4, 1}, b, 0, 0, o0),
         "twin: a buffer row of 32 bytes for 5 blocks refused");
   if (e)
      mmd_encoder_discard(e);
   mmd_command_buffer_release(cb);

   /* views: the same format only */
   const uint64_t lv[2] = {1, 2}, sl[2] = {0, 1};
   NmbTexture *v = a ? mmd_texture_new_view(a, ASTC_4X4, 2, lv, sl, false) : NULL;
   CHECK(v, "a view of levels 1-2 as ASTC 4x4: %s", mmd_last_error());
   uint8_t vb[3][80];
   CHECK(v && mmd_texture_get_bytes(v, vb, 80, 240, 240, r1, 0, 0) && !memcmp(vb, lv1, sizeof(vb)),
         "the view's level 0 is the texture's level 1");
   NmbTexture *v2 = a ? mmd_texture_new_view(a, ASTC_4X4_SRGB, 2, lv, sl, false) : NULL;
   CHECK(!v2 && strstr(mmd_last_error(), "its own format only"), "twin: a view as its sRGB twin refused by name (%s)",
         mmd_last_error());
   NmbTexture *v3 = a ? mmd_texture_new_view(a, 123 /* RGBA32Uint: 16 bytes */, 2, lv, sl, false) : NULL;
   CHECK(!v3 && strstr(mmd_last_error(), "its own format only"),
         "twin: a view as a 16-byte uncompressed format refused by name (%s)", mmd_last_error());
   NmbTexture *v4 = rgba ? mmd_texture_new_view(rgba, ASTC_4X4, 2, (const uint64_t[2]){0, 1}, sl, false) : NULL;
   CHECK(!v4 && strstr(mmd_last_error(), "its own format only"),
         "twin: an RGBA8 texture viewed as ASTC refused by name (%s)", mmd_last_error());

   /* refusals by name: no render target, no 1D or 3D, no compressed texture over a buffer's bytes */
   struct NmbTextureDescriptor one_d = {.type = 0, .format = ASTC_4X4, .width = 64, .height = 1, .levels = 1,
                                        .samples = 1};
   CHECK(!mmd_texture_new(dev, &one_d) && strstr(mmd_last_error(), "not supported: a compressed texture"),
         "a 1D ASTC texture refused by name (%s)", mmd_last_error());
   struct NmbTextureDescriptor flat = {.type = 2, .format = ASTC_4X4, .width = 16, .height = 16, .levels = 1,
                                       .samples = 1};
   CHECK(ob && !mmd_texture_new_on_buffer(ob, &flat, 0, 64, false) &&
            strstr(mmd_last_error(), "over a buffer or an IOSurface"),
         "an ASTC texture over a buffer refused by name (%s)", mmd_last_error());
   CHECK(!mmd_device_linear_bytes_per_row(dev, ASTC_4X4, 16) && strstr(mmd_last_error(), "not supported: linear rows"),
         "no linear rows of ASTC over a buffer (%s)", mmd_last_error());
   CHECK(mmd_device_linear_bytes_per_row(dev, 70, 16) == 64, "twin: RGBA8's linear rows still answer");
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = b, .load = 2, .store = 1};
   pass->width = 20;
   pass->height = 4;
   cb = mmd_command_buffer_new(q);
   NmbEncoder *re = b ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(!re && strstr(mmd_last_error(), "not supported: rendering into MTLPixelFormat 204"),
         "rendering into ASTC refused by name (%s)", mmd_last_error());
   if (re) {
      mmd_encoder_end(re);
   }
   pass->colors[0].texture = rgba;
   re = rgba ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(re, "twin: the same pass into RGBA8 opens: %s", mmd_last_error());
   if (re)
      mmd_encoder_discard(re);
   mmd_command_buffer_release(cb);
   free(pass);

   mmd_texture_release(v);
   mmd_texture_release(five);
   mmd_texture_release(rgba);
   mmd_buffer_release(ib);
   mmd_buffer_release(ob);
   mmd_texture_release(b);
   mmd_texture_release(a);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

/* ---- a draw sampling it: the TEXTURE descriptor, its surface, pandecode ---------------------------------------- */

static bool
tiler_texture(struct mm_fake_gpu *f, unsigned from, unsigned i, uint8_t out[64])
{
   for (unsigned s = from; s < f->nr_submits; s++)
      for (uint64_t jc = f->submits[s % MM_FAKE_MAX_SUBMITS].vtc_jc; jc;) {
         const void *job = n11_cpu(f, jc, pan_size(TILER_JOB));
         if (!job)
            return false;
         pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
         if (h.type == MALI_JOB_TYPE_TILER) {
            pan_section_unpack(job, TILER_JOB, DRAW, d);
            const void *w = d.textures ? n11_cpu(f, d.textures + i * pan_size(TEXTURE), pan_size(TEXTURE)) : NULL;
            if (w)
               memcpy(out, w, pan_size(TEXTURE));
            return w != NULL;
         }
         jc = h.next;
      }
   return false;
}

static unsigned
astc_dim(unsigned d)
{
   return d == 4 ? 0 : d == 5 ? 1 : d == 6 ? 2 : d == 8 ? 4 : d == 10 ? 6 : 7; /* v6's ASTC 2D Dimension */
}

static void
test_astc_draw(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tex3_fs_bc, mm_tex3_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tex3_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "the sampling pipeline builds: %s", mmd_last_error());
   /* twin of the target refusal at pipeline level: a pipeline whose colour is ASTC never builds */
   rpd->colors[0].format = ASTC_4X4;
   NmbRenderPipeline *bad = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(!bad, "a pipeline rendering into ASTC 4x4 is refused (%s)", mmd_last_error());
   mmd_render_pipeline_release(bad);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const float pos[16] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(pos), 0, pos);
   const float offset[2] = {0, 0};
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;

   const struct {
      uint64_t format;
      unsigned bw, bh, mali;
      bool srgb;
      const char *name;
   } cases[] = {
      {ASTC_4X4, 4, 4, MALI_ASTC_2D_LDR, false, "ASTC 4x4 LDR (204)"},
      {ASTC_4X4_SRGB, 4, 4, MALI_ASTC_2D_LDR, true, "ASTC 4x4 sRGB (186)"},
      {ASTC_12X12, 12, 12, MALI_ASTC_2D_LDR, false, "ASTC 12x12 LDR (218)"},
      {ASTC_8X8_HDR, 8, 8, MALI_ASTC_2D_HDR, false, "ASTC 8x8 HDR (230)"},
   };
   unsigned tags[4] = {0};
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]) && rp; c++) {
      NmbTexture *t = n11_texture(dev, cases[c].format, 828, 1702, 1);
      CHECK(t, "%s 828x1702: %s", cases[c].name, mmd_last_error());
      if (!t)
         continue;
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_render_encoder_new(cb, pass);
      const unsigned subs = f->nr_submits;
      CHECK(e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, vbo, 0, 0) &&
               mmd_encoder_set_bytes(e, 1, offset, sizeof(offset), 1) && mmd_encoder_set_sampler(e, 2, smp, 0) &&
               mmd_encoder_set_texture(e, 2, t, 3) && mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e) &&
               mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "a draw sampling %s builds and runs: %s", cases[c].name, mmd_last_error());
      uint8_t d[64];
      if (tiler_texture(f, subs, 3, d)) {
         pan_unpack((const struct mali_texture_packed *)d, TEXTURE, tex);
         const unsigned nbx = (828 + cases[c].bw - 1) / cases[c].bw;
         CHECK(((tex.format >> 12) & 0xff) == cases[c].mali && ((tex.format >> 20) & 1) == cases[c].srgb &&
                  tex.width == 828 && tex.height == 1702 && tex.texel_ordering == MALI_TEXTURE_LAYOUT_LINEAR &&
                  tex.dimension == MALI_TEXTURE_DIMENSION_2D,
               "%s: TEXTURE says format %u sRGB %u, %ux%u, linear (format word 0x%x)", cases[c].name,
               (tex.format >> 12) & 0xff, (tex.format >> 20) & 1, tex.width, tex.height, tex.format);
         const void *sp = n11_cpu(f, tex.surfaces, pan_size(SURFACE_WITH_STRIDE));
         CHECK(sp, "%s: its surface is in memory", cases[c].name);
         if (sp) {
            pan_unpack((const struct mali_surface_with_stride_packed *)sp, SURFACE_WITH_STRIDE, surf);
            tags[c] = (unsigned)(surf.pointer & 63);
            const unsigned want = (astc_dim(cases[c].bh) << 3) | astc_dim(cases[c].bw);
            CHECK(tags[c] == want && (unsigned)surf.row_stride == ((nbx * 16 + 63) & ~63u),
                  "%s: the surface pointer carries the %ux%u block (tag %u, want %u), rows of %u blocks (%d bytes)",
                  cases[c].name, cases[c].bw, cases[c].bh, tags[c], want, nbx, (int)surf.row_stride);
         }
      } else {
         CHECK(false, "%s: the draw's texture 3 is readable", cases[c].name);
      }
      char *text = NULL;
      CHECK(subs < f->nr_submits && mm_test_decode(f, f->submits[subs % MM_FAKE_MAX_SUBMITS].vtc_jc, &text) &&
               strstr(text, cases[c].mali == MALI_ASTC_2D_HDR ? "ASTC 2D HDR" : "ASTC 2D LDR"),
            "pandecode decodes the draw sampling %s clean, with its ASTC format:\n%s", cases[c].name,
            text ? text : "");
      mm_test_dump(cases[c].name, text ? text : "");
      free(text);
      mmd_command_buffer_release(cb);
      mmd_texture_release(t);
   }
   /* twin: the block size is what tells them apart -- a descriptor of 4x4's tag for 12x12 would misread every block */
   CHECK(tags[0] != tags[2] && tags[2] != tags[3] && tags[0] == tags[1],
         "twin: the 4x4, 12x12 and 8x8 tags differ (%u, %u, %u); 4x4 and its sRGB twin agree", tags[0], tags[2],
         tags[3]);

   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_buffer_release(vbo);
   mmd_sampler_release(smp);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

void
mm_test_n11(void)
{
   test_snapshot_upload();
   test_levels_and_blits();
   test_astc_draw();
}
