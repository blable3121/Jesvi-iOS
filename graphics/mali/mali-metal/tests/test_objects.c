/* SPDX-License-Identifier: MIT */
/*
 * The Metal ABI end to end on the fake GPU, as the frontend calls it: device, buffer, texture upload, sampler,
 * library, pipeline (with a vertex buffer at Metal index 30, as Metal code often has it), queue, command buffer,
 * render encoder, draw, commit, completion on another thread; the submission decoded by pandecode. Then the
 * refusals the per-process fallback depends on, and the generated table that holds the whole ABI.
 */
#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h> /* mkdtemp on macOS too */
#include <stdint.h>

#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

struct done {
   pthread_t thread;
   int calls;
};

static void
on_done(void *ctx)
{
   struct done *d = ctx;
   d->thread = pthread_self();
   d->calls++;
}

/* The frame, on a backend: "fake" (memory: the device's fake GPU) or the phone's panfrost backend over the stand-in
 * kernel of tests/test_drm.c (memory: the kernel's). */
void
mm_test_frame(const char *loader, struct mm_fake_gpu *(*memory)(NmbDevice *))
{
   NmbDevice *dev = mmd_device_open(loader, NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   char name[64];
   CHECK(mmd_device_name(dev, name, sizeof(name)) && strstr(name, PAN_ARCH >= 9 ? "G77" : "G72"), "name %s", name);
   CHECK(mmd_device_linear_bytes_per_row(dev, 80, 100) == 448, "linear row of 100 BGRA8 pixels");

   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   CHECK(vbo && memcmp(mmd_buffer_contents(vbo), v, sizeof(v)) == 0 && mmd_buffer_gpu_address(vbo) &&
            mmd_buffer_length(vbo) == sizeof(v),
         "vertex buffer: %s", mmd_last_error());

   /* The render target over caller memory, as an IOSurface arrives: a no-copy buffer and a texture on it. */
   void *surface;
   CHECK(posix_memalign(&surface, 16384, 256 * 4 * 128) == 0, "surface memory");
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(dev, surface, 256 * 4 * 128, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 256, .height = 128, .levels = 1, .samples = 1};
   NmbTexture *on = sbuf ? mmd_texture_new_on_buffer(sbuf, &td, 0, 1024, true) : NULL;
   CHECK(on, "a texture on a no-copy buffer: %s", mmd_last_error());
   mmd_texture_release(on);
   /* newTextureWithDescriptor:iosurface:plane: as the frontend passes it: the surface's pages and the plane's place */
   const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = 1024};
   NmbTexture *target = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   CHECK(target, "target over an IOSurface: %s", mmd_last_error());
   const struct NmbSurfacePlane yuv = {.bytes_per_row = 256, .planar = true, .has_ycbcr = true, .pixel_format = 0x34323076};
   /* N12: a plane of a planar surface as a one-plane format (Core Animation's R8 luma) builds over the plane's bytes;
    * the plane as a two-plane YCbCr format (one texture of both planes) is refused by name */
   struct NmbTextureDescriptor luma = td;
   luma.format = 10; /* R8Unorm */
   NmbTexture *lt = sbuf ? mmd_texture_new_iosurface(sbuf, &luma, &yuv) : NULL;
   CHECK(lt, "an R8 texture over plane 0 of a '420v' surface: %s", mmd_last_error());
   mmd_texture_release(lt);
   struct NmbTextureDescriptor ycc = luma;
   ycc.format = 500; /* YCBCR8_420_2P */
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &ycc, &yuv) && strstr(mmd_last_error(), "two-plane YCbCr"),
         "a two-plane YCbCr texture over the planes refused by name: %s", mmd_last_error());
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &yuv), "twin: BGRA8 over the 256-byte rows of the plane refused");
   const struct NmbSurfacePlane narrow = {.bytes_per_row = 512};
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &narrow), "rows narrower than the texture refused");
   const struct NmbSurfacePlane past = {.offset = 4096, .bytes_per_row = 1024};
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &past), "a plane past the surface's pages refused");

   /* The table's other uncompressed formats: RGBA16Float (backboardd's memoryless colour 1) and R32Float (colour 2)
    * round-trip through replace/getBytes at their own sizes; a compressed format is refused by name. */
   static const uint64_t fmts[2][2] = {{115, 8}, {55, 4}};
   for (unsigned k = 0; k < 2; k++) {
      struct NmbTextureDescriptor fd = {.type = 2, .format = fmts[k][0], .width = 7, .height = 3, .levels = 1, .samples = 1};
      NmbTexture *ft = mmd_texture_new(dev, &fd);
      uint8_t in[7 * 3 * 8], out[7 * 3 * 8] = {0};
      for (unsigned i = 0; i < sizeof(in); i++)
         in[i] = (uint8_t)(i * 37 + k);
      const uint64_t rg[6] = {0, 0, 0, 7, 3, 1};
      const uint64_t row = 7 * fmts[k][1];
      CHECK(ft && mmd_texture_replace(ft, rg, 0, 0, in, row, 0, row * 3) &&
               mmd_texture_get_bytes(ft, out, row, 0, row * 3, rg, 0, 0) && !memcmp(in, out, row * 3),
            "format %llu: %s", (unsigned long long)fmts[k][0], mmd_last_error());
      mmd_texture_release(ft);
   }
   struct NmbTextureDescriptor bc = {.type = 2, .format = 130 /* BC1_RGBA */, .width = 8, .height = 8, .levels = 1, .samples = 1};
   CHECK(!mmd_texture_new(dev, &bc) && strstr(mmd_last_error(), "not supported"), "BC1 refused (compressed: later)");

   struct NmbTextureDescriptor tt = {.type = 2, .format = 70, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *tex = mmd_texture_new(dev, &tt);
   CHECK(tex, "texture: %s", mmd_last_error());
   uint32_t *px = malloc(64 * 64 * 4), *back = calloc(64 * 64, 4);
   for (unsigned i = 0; i < 64 * 64; i++)
      px[i] = 0xff000000u | (i * 2654435761u >> 8);
   const uint64_t region[6] = {0, 0, 0, 64, 64, 1};
   CHECK(tex && mmd_texture_replace(tex, region, 0, 0, px, 256, 0, 64 * 64 * 4), "replace: %s", mmd_last_error());
   CHECK(tex && mmd_texture_get_bytes(tex, back, 256, 0, 64 * 64 * 4, region, 0, 0) &&
            memcmp(px, back, 64 * 64 * 4) == 0,
         "texture bytes round trip");
   struct NmbTextureDescriptor got;
   if (tex) {
      mmd_texture_describe(tex, &got);
      CHECK(got.width == 64 && got.height == 64 && got.format == 70, "describe");
   }
   const uint64_t outside[6] = {60, 0, 0, 8, 1, 1};
   CHECK(tex && !mmd_texture_replace(tex, outside, 0, 0, px, 256, 0, 64 * 64 * 4), "a region past the edge refused");

   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   CHECK(smp, "sampler: %s", mmd_last_error());

   NmbLibrary *builtin = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   CHECK(builtin && mmd_library_function_count(builtin) == 3, "built-in library: %s", mmd_last_error());
   mmd_library_release(builtin);
   /* The frame's shaders are Metal's: two bare AIR modules (shaders/mm_tri_*.ll) through the AIR front end. */
   NmbLibrary *lib = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   char fname[32] = "";
   CHECK(lib && lib2 && mmd_library_function_count(lib) == 1 &&
            mmd_library_function_name(lib, 0, fname, sizeof(fname)) == 9 && !strcmp(fname, "mm_tri_vs"),
         "AIR libraries: %s (%s)", mmd_last_error(), fname);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tri_vs") : NULL;
   NmbFunction *fs = lib2 ? mmd_function_new(lib2, "mm_tri_fs") : NULL;
   CHECK(vs && fs && mmd_function_type(vs) == 1 && mmd_function_type(fs) == 2, "functions: %s", mmd_last_error());
   CHECK(lib && !mmd_function_new(lib, "main0"), "an unknown function refused");

   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = mmd_render_pipeline_new(dev, rpd);
   CHECK(rp, "pipeline: %s", mmd_last_error());
   /* CoreAnimation's premultiplied over blends in the fixed-function unit; MIN and a blend colour need a blend
    * shader on v6, which the pipeline makes (M3; test_n5.c's test_blend_shaders reads the records). */
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf, .blending = 1, .source_rgb = 1,
                                                .destination_rgb = 5, .source_alpha = 1, .destination_alpha = 5};
   const struct NmbPipelineOptions reflect = {.flags = 3}, miss = {.flags = 4};
   NmbRenderPipeline *blended = mmd_render_pipeline_new_with_options(dev, rpd, &reflect);
   /* FailOnBinaryArchiveMiss with no archive listed: Metal (and metal2vulkan) ignore it and build; with archives, a
    * lookup in the shader cache (built-in functions are never compiled AIR: always found). test_n71.c: AIR misses. */
   NmbRenderPipeline *nomiss = mmd_render_pipeline_new_with_options(dev, rpd, &miss);
   CHECK(nomiss, "FailOnBinaryArchiveMiss without archives builds, as Metal: %s", mmd_last_error());
   mmd_render_pipeline_release(nomiss);
   CHECK(blended, "premultiplied over: %s", mmd_last_error());
   mmd_render_pipeline_release(blended);
   rpd->colors[0].rgb_operation = 3; /* MTLBlendOperationMin */
   NmbRenderPipeline *bs = mmd_render_pipeline_new(dev, rpd);
   CHECK(bs, "MIN builds, with a blend shader: %s", mmd_last_error());
   mmd_render_pipeline_release(bs);
   rpd->colors[0].rgb_operation = 0;
   rpd->colors[0].destination_rgb = 12; /* MTLBlendFactorOneMinusBlendColor */
   bs = mmd_render_pipeline_new(dev, rpd);
   CHECK(bs, "a blend colour builds, with a blend shader: %s", mmd_last_error());
   mmd_render_pipeline_release(bs);
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};

   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
   pass->width = 256;
   pass->height = 128;
   NmbEncoder *enc = mmd_render_encoder_new(cb, pass);
   CHECK(enc, "encoder: %s", mmd_last_error());
   if (enc) {
      const double vp[6] = {0, 0, 256, 128, 0, 1};
      CHECK(mmd_render_set_pipeline(enc, rp), "set pipeline");
      CHECK(mmd_encoder_set_buffer(enc, 1, vbo, 0, 30), "set vertex buffer 30");
      CHECK(mmd_encoder_set_texture(enc, 2, tex, 0), "set texture");
      CHECK(mmd_encoder_set_sampler(enc, 2, smp, 0), "set sampler");
      CHECK(mmd_render_set_viewport(enc, vp), "viewport");
      CHECK(mmd_render_draw(enc, 4, 0, 4, 0, 0), "a draw of no instance: accepted, nothing drawn (instanced draws: test_n8.c)");
      CHECK(!mmd_encoder_set_buffer(enc, 0, vbo, 0, 0), "compute-stage buffers refused in a render encoder");
      CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "draw: %s", mmd_last_error());
      CHECK(mmd_encoder_end(enc), "end: %s", mmd_last_error());
   }
   struct done done = {0};
   CHECK(mmd_command_buffer_on_completed(cb, on_done, &done), "handler");
   CHECK(mmd_command_buffer_commit(cb), "commit: %s", mmd_last_error());
   CHECK(!mmd_command_buffer_commit(cb), "a second commit refused");
   CHECK(mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4, "completed (status %llu)",
         (unsigned long long)mmd_command_buffer_status(cb));
   struct mm_fake_gpu *f = memory(dev);
   CHECK(f && f->nr_submits == 1 && f->submits[0].vtc_jc && f->submits[0].frag_jc, "one submission of both chains");
   char *text = NULL;
   if (f && f->nr_submits == 1) {
      CHECK(mm_test_decode(f, f->submits[0].vtc_jc, &text), "pandecode of the frame's vertex/tiler chain:\n%s", text);
      free(text);
      CHECK(mm_test_decode(f, f->submits[0].frag_jc, &text), "pandecode of the frame's fragment chain:\n%s", text);
      free(text);
   }

   /* The passes' descriptors live as long as the command buffer: decoded first, then it goes. */
   mmd_command_buffer_release(cb); /* joins the completion thread */
   CHECK(done.calls == 1 && !pthread_equal(done.thread, pthread_self()), "the handler ran once, on another thread");

   /* The refusals the fallback relies on: each NULL/false with a reason that says so. */
   NmbCommandBuffer *cb2 = mmd_command_buffer_new(q);
   pass->colors[0].load = 1; /* MTLLoadActionLoad (M2): encoded, the pre-frame shader reads the target back */
   NmbEncoder *le = mmd_render_encoder_new(cb2, pass);
   CHECK(le, "load: %s", mmd_last_error());
   mmd_encoder_discard(le);
   /* backboardd's drawable pass (M2): colour 0 loaded and stored, colours 1 (RGBA16Float) and 2 (R32Float)
    * memoryless (MTLStorageModeMemoryless: options bits 4..7 = 3) -- cleared or don't-care, never stored, never
    * replaced or read back. */
   {
      struct NmbTextureDescriptor md = {.type = 2, .format = 115, .width = 256, .height = 128, .levels = 1, .samples = 1,
                                        .options = 3 << 4};
      NmbTexture *m1 = mmd_texture_new(dev, &md);
      md.format = 55;
      NmbTexture *m2 = mmd_texture_new(dev, &md);
      CHECK(m1 && m2, "memoryless textures: %s", mmd_last_error());
      uint8_t b[8] = {0};
      const uint64_t one[6] = {0, 0, 0, 1, 1, 1};
      CHECK(m1 && !mmd_texture_replace(m1, one, 0, 0, b, 8, 0, 8) && strstr(mmd_last_error(), "memoryless"),
            "replaceRegion of a memoryless texture refused: %s", mmd_last_error());
      CHECK(m1 && !mmd_texture_get_bytes(m1, b, 8, 0, 8, one, 0, 0) && strstr(mmd_last_error(), "memoryless"),
            "getBytes of a memoryless texture refused");
      pass->colors[1] = (struct NmbPassAttachment){.texture = m1, .load = 2, .store = 0};
      pass->colors[2] = (struct NmbPassAttachment){.texture = m2, .load = 0, .store = 0};
      NmbEncoder *me = m1 && m2 ? mmd_render_encoder_new(cb2, pass) : NULL;
      CHECK(me, "three attachments, two memoryless: %s", mmd_last_error());
      mmd_encoder_discard(me);
      pass->colors[1].store = 1;
      CHECK(m1 && m2 && !mmd_render_encoder_new(cb2, pass) && strstr(mmd_last_error(), "memoryless"),
            "a memoryless attachment stored refused: %s", mmd_last_error());
      pass->colors[1].store = 0;
      pass->colors[1].load = 1;
      CHECK(m1 && m2 && !mmd_render_encoder_new(cb2, pass) && strstr(mmd_last_error(), "memoryless"),
            "a memoryless attachment loaded refused: %s", mmd_last_error());
      memset(&pass->colors[1], 0, 2 * sizeof(pass->colors[1]));
      /* a pipeline for the three formats; a fifth colour attachment refused by name */
      rpd->colors[1] = (struct NmbColorAttachment){.format = 115, .write_mask = 0xf};
      rpd->colors[2] = (struct NmbColorAttachment){.format = 55, .write_mask = 0xf};
      NmbRenderPipeline *p3 = mmd_render_pipeline_new(dev, rpd);
      CHECK(p3, "a pipeline of three colour formats: %s", mmd_last_error());
      mmd_render_pipeline_release(p3);
      rpd->colors[4] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "4"), "colour attachment 4 refused: %s",
            mmd_last_error());
      memset(&rpd->colors[1], 0, 4 * sizeof(rpd->colors[1]));
      mmd_texture_release(m1);
      mmd_texture_release(m2);
   }
   /* Levels and views (M2, the glass backdrop): a 5-level 120x60 texture, a level's bytes in and out, a pass into a
    * level, views of levels; the view holds its texture; levels past the texture, a view of another size, a slice
    * refused. */
   {
      struct NmbTextureDescriptor ld = {.type = 2, .format = 80, .width = 120, .height = 60, .levels = 5, .samples = 1};
      NmbTexture *lt = mmd_texture_new(dev, &ld);
      struct NmbTextureDescriptor got = {0};
      if (lt)
         mmd_texture_describe(lt, &got);
      CHECK(lt && got.levels == 5 && got.width == 120, "a 5-level texture: %s", mmd_last_error());
      ld.levels = 8; /* 120x60: 7 at most */
      CHECK(!mmd_texture_new(dev, &ld) && strstr(mmd_last_error(), "8 levels"), "8 levels of 120x60 refused: %s",
            mmd_last_error());
      const uint64_t r2[6] = {0, 0, 0, 30, 15, 1}, r2big[6] = {0, 0, 0, 31, 15, 1};
      uint32_t lb[30 * 15];
      CHECK(lt && mmd_texture_replace(lt, r2, 2, 0, px, 30 * 4, 0, sizeof(lb)) &&
               mmd_texture_get_bytes(lt, lb, 30 * 4, 0, sizeof(lb), r2, 2, 0) && !memcmp(lb, px, sizeof(lb)),
            "level 2's bytes round trip: %s", mmd_last_error());
      CHECK(lt && !mmd_texture_replace(lt, r2big, 2, 0, px, 31 * 4, 0, 31 * 15 * 4), "a region past level 2 refused");
      CHECK(lt && !mmd_texture_replace(lt, r2, 5, 0, px, 30 * 4, 0, sizeof(lb)), "level 5 of 5 refused");
      /* a view of levels 2..3 reads level 2 as its level 0 */
      const uint64_t lv[2] = {2, 2}, sl[2] = {0, 1};
      NmbTexture *v = lt ? mmd_texture_new_view(lt, 81 /* BGRA8Unorm_sRGB */, 2, lv, sl, false) : NULL;
      struct NmbTextureDescriptor vd = {0};
      if (v)
         mmd_texture_describe(v, &vd);
      memset(lb, 0, sizeof(lb));
      CHECK(v && vd.levels == 2 && vd.width == 30 && vd.height == 15 && vd.format == 81 &&
               mmd_texture_get_bytes(v, lb, 30 * 4, 0, sizeof(lb), r2, 0, 0) && !memcmp(lb, px, sizeof(lb)),
            "a view of levels 2..3: %llux%llu, %llu levels, its level 0 is level 2: %s", (unsigned long long)vd.width,
            (unsigned long long)vd.height, (unsigned long long)vd.levels, mmd_last_error());
      const uint64_t lv_bad[2] = {4, 2}, sl_bad[2] = {1, 1};
      CHECK(lt && !mmd_texture_new_view(lt, 80, 2, lv_bad, sl, false) && strstr(mmd_last_error(), "levels 4+2"),
            "a view past the levels refused: %s", mmd_last_error());
      CHECK(lt && !mmd_texture_new_view(lt, 115, 2, lv, sl, false) && strstr(mmd_last_error(), "same size"),
            "a view as a format of another size refused: %s", mmd_last_error());
      CHECK(lt && !mmd_texture_new_view(lt, 80, 2, lv, sl_bad, false) && strstr(mmd_last_error(), "slices"),
            "a view of slice 1 refused: %s", mmd_last_error());
      /* a pass into level 3 (15x7); level 5 refused */
      struct NmbRenderPassDescriptor *lp = calloc(1, sizeof(*lp));
      lp->colors[0] = (struct NmbPassAttachment){.texture = lt, .level = 3, .load = 2, .store = 1};
      NmbEncoder *le3 = lt ? mmd_render_encoder_new(cb2, lp) : NULL;
      CHECK(le3, "a pass into level 3: %s", mmd_last_error());
      mmd_encoder_discard(le3);
      lp->colors[0].level = 5;
      CHECK(lt && !mmd_render_encoder_new(cb2, lp) && strstr(mmd_last_error(), "a level it has"),
            "a pass into level 5 of 5 refused: %s", mmd_last_error());
      free(lp);
      /* the texture released first: the view still reads it (under ASan, a use after free would show here) */
      mmd_texture_release(lt);
      memset(lb, 0, sizeof(lb));
      CHECK(v && mmd_texture_get_bytes(v, lb, 30 * 4, 0, sizeof(lb), r2, 0, 0) && !memcmp(lb, px, sizeof(lb)),
            "the view outlives its texture's release");
      mmd_texture_release(v);
   }
   /* setPurgeableState: answers the state before (non-volatile at first); a query (keep current) changes nothing; the
    * bytes stay. A fence: held, updated, waited on (the passes run one after another). */
   {
      NmbBuffer *pb = mmd_buffer_new(dev, 64, 0, NULL);
      CHECK(pb && mmd_buffer_set_purgeable_state(pb, 1) == 2 && mmd_buffer_set_purgeable_state(pb, 3) == 2 &&
               mmd_buffer_set_purgeable_state(pb, 1) == 3 && mmd_buffer_set_purgeable_state(pb, 4) == 3 &&
               mmd_buffer_set_purgeable_state(pb, 2) == 4 && mmd_buffer_set_purgeable_state(pb, 9) == 0,
            "a buffer's purgeable states");
      CHECK(tex && mmd_texture_set_purgeable_state(tex, 3) == 2 && mmd_texture_set_purgeable_state(tex, 2) == 3,
            "a texture's purgeable states");
      mmd_buffer_release(pb);
      NmbFence *fe = mmd_fence_new(dev);
      NmbEncoder *fenc = mmd_render_encoder_new(cb2, pass);
      CHECK(fe && fenc && mmd_encoder_update_fence(fenc, fe, 2) && mmd_encoder_wait_fence(fenc, fe, 1) &&
               !mmd_encoder_wait_fence(fenc, NULL, 1),
            "a fence updated and waited on: %s", mmd_last_error());
      mmd_encoder_discard(fenc);
      mmd_fence_release(fe);
   }
   NmbEncoder *ce = mmd_compute_encoder_new(cb2);
   CHECK(ce && !mmd_render_draw(ce, 3, 0, 3, 1, 0) && strstr(mmd_last_error(), "a draw in a compute encoder"),
         "a compute encoder draws nothing: %s", mmd_last_error());
   mmd_encoder_discard(ce);
   CHECK(!mmd_library_new(dev, "MTLB", 4, false) && strstr(mmd_last_error(), "metallib"), "a cut metallib refused: %s",
         mmd_last_error());
   CHECK(mmd_command_buffer_uses_buffer(cb2, vbo) == -1, "an unknown dependency is -1 (the caller waits)");
   mmd_command_buffer_release(cb2);
   CHECK(!mmd_device_open("libvulkan.so", NULL) && strstr(mmd_last_error(), "not supported"), "an unknown backend");

   free(pass);
   free(rpd);
   free(px);
   free(back);
   mmd_queue_release(q);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_sampler_release(smp);
   mmd_texture_release(tex);
   mmd_texture_release(target);
   mmd_buffer_release(sbuf);
   mmd_buffer_release(vbo);
   CHECK(f && f->bytes_live > 0, "the device's own buffers remain until it goes");
   mmd_device_release(dev);
   free(surface);
}

static void
test_abi_table(void)
{
   unsigned implemented = 0, bad = 0;
   for (unsigned i = 0; i < mmd_abi_count; i++) {
      bad += !mmd_abi[i].fn || strncmp(mmd_abi[i].name, "nmb_", 4) != 0;
      for (unsigned j = 0; j < i; j++)
         bad += strcmp(mmd_abi[i].name, mmd_abi[j].name) == 0;
      implemented += mmd_abi[i].implemented;
   }
   CHECK(bad == 0, "%u malformed or repeated ABI entries", bad);
   printf("mali-metal: the ABI has %u calls: %u implemented (M2's set), %u refuse with \"not supported\"\n",
          mmd_abi_count, implemented, mmd_abi_count - implemented);
   CHECK(mmd_abi_count >= 100 && implemented >= 40, "%u calls, %u implemented", mmd_abi_count, implemented);
}

static struct {
   unsigned calls;
   char call[64], reason[256];
} refusal;

static void
on_refusal(const char *call, const char *reason)
{
   refusal.calls++;
   snprintf(refusal.call, sizeof(refusal.call), "%s", call ? call : "(encoder)");
   snprintf(refusal.reason, sizeof(refusal.reason), "%s", reason);
}

/* The hook the frontend's dispatch installs: a refusal (a generated stub, an implemented call's MMD_REFUSE, the
 * encoder's "not supported") reaches it with the call; a failure that is not a refusal does not. */
static void
test_refusal_hook(void)
{
   mm_set_refusal_hook(on_refusal);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev && refusal.calls == 0, "a device opened without a refusal");
   CHECK(!mmd_device_open("vulkan", NULL) && refusal.calls == 1 && !strcmp(refusal.call, "device_open") &&
            strstr(refusal.reason, "not supported"),
         "device_open's refusal: %u %s %s", refusal.calls, refusal.call, refusal.reason);
   /* a call src/objects.c does not define: its generated stub */
   for (unsigned i = 0; i < mmd_abi_count; i++) {
      if (!mmd_abi[i].implemented && !strcmp(mmd_abi[i].name, "nmb_function_constant_air")) {
         const void *(*fn)(size_t *) = (void *)mmd_abi[i].fn;
         size_t n = 1;
         CHECK(!fn(&n) && refusal.calls == 2 && !strcmp(refusal.call, "function_constant_air"),
               "a stub's refusal: %u %s", refusal.calls, refusal.call);
      }
   }
   CHECK(refusal.calls == 2, "the stub of nmb_function_constant_air was found and refused");
   mm_set_error("mali-metal: out of memory");
   CHECK(refusal.calls == 2, "a failure that is not a refusal does not reach the hook");
   mm_set_refusal_hook(NULL);
   mmd_device_release(dev);
}

/* A pipeline of the frame's two AIR functions on a device with a cache directory; returns whether it was made. */
static bool
air_pipeline(const char *cache, unsigned *compiled, unsigned *hits, unsigned *stores)
{
   NmbDevice *dev = mmd_device_open("fake", cache);
   if (!dev)
      return false;
   NmbLibrary *lib = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tri_vs") : NULL;
   NmbFunction *fs = lib2 ? mmd_function_new(lib2, "mm_tri_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   mm_objects_shader_stats(dev, compiled, hits, stores);
   free(rpd);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_device_release(dev);
   return rp != NULL;
}

/* The disk cache beside the frontend's: written on the first compile, read back (and verified) after, a damaged
 * entry is a miss that is rewritten, and no temporary file is left behind. */
static void
test_air_cache(void)
{
   char dir[] = "/tmp/mm-cache-XXXXXX";
   CHECK(mkdtemp(dir), "a cache directory");
   unsigned c, h, st;
   CHECK(air_pipeline(dir, &c, &h, &st) && c == 2 && h == 0 && st == 2, "first run: %u compiled, %u hits, %u stored",
         c, h, st);
   CHECK(air_pipeline(dir, &c, &h, &st) && c == 0 && h == 2 && st == 0, "second run: %u compiled, %u hits, %u stored",
         c, h, st);
   char sub[64], path[600];
   snprintf(sub, sizeof(sub), "%s/mali-metal", dir);
   DIR *d = opendir(sub);
   unsigned entries = 0, tmp = 0;
   /* one byte of every entry's end flipped (two functions, and the interface of each): each is a miss, made and stored again */
   for (struct dirent *e; d && (e = readdir(d));) {
      if (e->d_name[0] == '.')
         continue;
      entries++;
      tmp += strstr(e->d_name, ".tmp") != NULL;
      snprintf(path, sizeof(path), "%s/%s", sub, e->d_name);
      FILE *f = fopen(path, "r+b");
      CHECK(f, "an entry to damage");
      if (f) {
         fseek(f, -1, SEEK_END);
         int byte = fgetc(f);
         fseek(f, -1, SEEK_END);
         fputc(byte ^ 0x40, f);
         fclose(f);
      }
   }
   if (d)
      closedir(d);
   CHECK(entries == 4 && tmp == 0, "%u entries, %u temporary files", entries, tmp);
   CHECK(air_pipeline(dir, &c, &h, &st) && c == 2 && h == 0 && st == 2,
         "damaged entries: %u compiled, %u hits, %u stored", c, h, st);
   CHECK(air_pipeline(dir, &c, &h, &st) && c == 0 && h == 2, "and rewritten: %u compiled, %u hits", c, h);
   CHECK(air_pipeline(NULL, &c, &h, &st) && c == 2 && h == 0 && st == 0, "no cache directory: compiled, not stored");
   char cmd[128];
   snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
   CHECK(system(cmd) == 0, "cleanup");
}

/* M2: what backboardd's composite passes draw with. Constant buffers (in place, by setBytes:, and at an offset off
 * 16 bytes, copied), cull mode and winding, indexed draws (a list, and a strip that restarts), and their refusals;
 * the submission decoded by pandecode. */
static void
test_m2_draws(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   const uint16_t list[] = {0, 1, 2, 2, 1, 3};
   const uint16_t strip[] = {7, 7, 0, 1, 2, 0xffff, 1, 2, 3}; /* drawn from offset 4: 0, 1, 2, restart, 1, 2, 3 */
   NmbBuffer *ibo = mmd_buffer_new(dev, sizeof(list), 0, list);
   NmbBuffer *ibo2 = mmd_buffer_new(dev, sizeof(strip), 0, strip);
   const float tint[8] = {0, 0, 0, 0, 1, 0.5f, 0.25f, 1}; /* the tint at offset 16 */
   NmbBuffer *ubo = mmd_buffer_new(dev, sizeof(tint), 0, tint);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbTexture *tex = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbLibrary *lib = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *lib2 = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_tint_vs") : NULL;
   NmbFunction *fs = lib2 ? mmd_function_new(lib2, "mm_tint_fs") : NULL;
   CHECK(vbo && ibo && ibo2 && ubo && target && tex && smp && vs && fs, "M2 objects: %s", mmd_last_error());
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(rp, "a pipeline of functions that read constant buffers: %s", mmd_last_error());

   NmbQueue *q = mmd_queue_new(dev);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   NmbEncoder *enc = rp ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(enc, "encoder: %s", mmd_last_error());
   if (enc) {
      const float offset[2] = {0.25f, -0.25f};
      CHECK(mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
               mmd_encoder_set_texture(enc, 2, tex, 0) && mmd_encoder_set_sampler(enc, 2, smp, 0),
            "bindings: %s", mmd_last_error());
      CHECK(!mmd_render_draw(enc, 4, 0, 4, 1, 0) && strstr(mmd_last_error(), "constant buffer 1"),
            "a draw without the vertex function's constant buffer: %s", mmd_last_error());
      CHECK(mmd_encoder_set_bytes(enc, 1, offset, sizeof(offset), 1), "setVertexBytes: %s", mmd_last_error());
      CHECK(!mmd_render_draw(enc, 4, 0, 4, 1, 0) && strstr(mmd_last_error(), "constant buffer 0"),
            "nor the fragment function's: %s", mmd_last_error());
      CHECK(mmd_encoder_set_buffer(enc, 2, ubo, 16, 0), "setFragmentBuffer: %s", mmd_last_error());
      CHECK(mmd_render_set_raster(enc, 2, 1, 0), "cull back faces, counter-clockwise front: %s", mmd_last_error());
      CHECK(!mmd_render_set_raster(enc, 0, 0, 1) && strstr(mmd_last_error(), "not supported"), "lines fill refused");
      CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "a plain strip: %s", mmd_last_error());
      CHECK(mmd_render_draw_indexed(enc, 3, 6, 0, ibo, 0, 1, 0, 0), "an indexed list: %s", mmd_last_error());
      CHECK(mmd_encoder_set_buffer_offset(enc, 2, 4, 0), "an offset off 16 bytes: %s", mmd_last_error());
      CHECK(mmd_render_draw_indexed(enc, 4, 7, 0, ibo2, 4, 1, 0, 0), "an indexed strip that restarts: %s",
            mmd_last_error());
      CHECK(!mmd_render_draw_indexed(enc, 3, 6, 0, ibo, 2, 1, 0, 0) && strstr(mmd_last_error(), "do not fit"),
            "indices past the buffer refused: %s", mmd_last_error());
      if (PAN_ARCH < 9) /* v9 leaves the indices to the GPU, which reads nothing past a vertex buffer's ends */
         CHECK(!mmd_render_draw_indexed(enc, 3, 3, 0, ibo, 0, 1, -1, 0) && strstr(mmd_last_error(), "base vertex"),
               "a base vertex below vertex 0 refused: %s", mmd_last_error());
      CHECK(!mmd_render_draw_indexed(enc, 3, 3, 2, ibo, 0, 1, 0, 0), "an unknown index type refused");
      CHECK(!mmd_encoder_set_bytes(enc, 2, tint, 8192, 0) && strstr(mmd_last_error(), "4 KiB"), "setBytes past 4 KiB");
      CHECK(mmd_encoder_end(enc), "end: %s", mmd_last_error());
   }
   CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0, "commit: %s", mmd_last_error());
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   char *text = NULL;
   if (f && f->nr_submits == 1) {
      const bool ok = mm_test_decode(f, f->submits[0].vtc_jc, &text);
      CHECK(ok, "pandecode of the M2 draws:\n%s", text);
      unsigned ubos = 0, indexed = 0, culled = 0;
      /* v9: a table's first entry (the uniform buffers) with something in it, for each stage that has one */
      for (const char *t = text; t && (t = strstr(t, PAN_ARCH >= 9 ? "Entry 0 @" : "Uniform buffers: 0x")); t++) {
         const char *address = PAN_ARCH >= 9 ? strstr(t, "Address: ") : NULL;
         ubos += !address || strncmp(address, "Address: 0x0\n", 13) != 0;
      }
      for (const char *t = text; t && (t = strstr(t, "Index type: UINT16")); t++)
         indexed++;
      for (const char *t = text; t && (t = strstr(t, "Cull back face: true")); t++)
         culled++;
      /* v9 shows the vertex function's twice: its position half and its varyings half */
      const unsigned want = PAN_ARCH >= 9 ? 9 : 6;
      CHECK(ubos == want && indexed == 2 && culled == 3, "decoded: %u UBO tables (%u), %u indexed draws (2), %u culled (3)",
            ubos, want, indexed, culled);
      CHECK(text && strstr(text, PAN_ARCH >= 9 ? "Primitive restart: true" : "Primitive restart: Implicit") && strstr(text, "Front face CCW: true"),
            "the strip restarts, the front is counter-clockwise");
      free(text);
   }
   CHECK(f && f->nr_submits == 1, "one submission");
   mmd_command_buffer_release(cb);
   free(pass);
   free(rpd);
   mmd_queue_release(q);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_library_release(lib2);
   mmd_sampler_release(smp);
   mmd_texture_release(tex);
   mmd_texture_release(target);
   mmd_buffer_release(ubo);
   mmd_buffer_release(ibo2);
   mmd_buffer_release(ibo);
   mmd_buffer_release(vbo);
   mmd_device_release(dev);
}

/* The test shaders as Homebrew's llvm-as 23 writes them (mk-mmtest.sh on the Mac mini): the AIR reader takes LLVM 21's
 * GUIDLIST module record (N1b on the phone stopped at "unsupported module record 20"), and they compile as the host's. */
static void
test_llvm23_modules(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   static const struct {
      const unsigned char *bc;
      size_t size;
      const char *name;
      uint64_t type;
   } mods[] = {
      {mm_tri_vs_llvm23_bc, sizeof(mm_tri_vs_llvm23_bc), "mm_tri_vs", 1},
      {mm_tri_fs_llvm23_bc, sizeof(mm_tri_fs_llvm23_bc), "mm_tri_fs", 2},
      {mm_tint_vs_llvm23_bc, sizeof(mm_tint_vs_llvm23_bc), "mm_tint_vs", 1},
      {mm_tint_fs_llvm23_bc, sizeof(mm_tint_fs_llvm23_bc), "mm_tint_fs", 2},
   };
   NmbLibrary *lib[4];
   NmbFunction *fn[4];
   for (unsigned i = 0; i < 4; i++) {
      lib[i] = mmd_library_new(dev, mods[i].bc, mods[i].size, true);
      fn[i] = lib[i] ? mmd_function_new(lib[i], mods[i].name) : NULL;
      CHECK(fn[i] && mmd_function_type(fn[i]) == mods[i].type, "LLVM 23's %s: %s", mods[i].name,
            fn[i] ? "ok" : mmd_last_error());
   }
   for (unsigned p = 0; p < 2; p++) {
      struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
      rpd->vertex = fn[2 * p];
      rpd->fragment = fn[2 * p + 1];
      rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
      rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
      rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
      NmbRenderPipeline *rp = fn[2 * p] && fn[2 * p + 1] ? mmd_render_pipeline_new(dev, rpd) : NULL;
      CHECK(rp, "a pipeline of LLVM 23's %s + %s: %s", mods[2 * p].name, mods[2 * p + 1].name, mmd_last_error());
      mmd_render_pipeline_release(rp);
      free(rpd);
   }
   for (unsigned i = 0; i < 4; i++) {
      mmd_function_release(fn[i]);
      mmd_library_release(lib[i]);
   }
   mmd_device_release(dev);
}

/* newFunctionWithName:constantValues: and newFunctionWithDescriptor: through the ABI, as the frontend calls them. */
static void
test_specialized_functions(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   NmbLibrary *lib = dev ? mmd_library_new(dev, mm_fc_fs_bc, mm_fc_fs_bc_size, true) : NULL;
   CHECK(lib, "library: %s", mmd_last_error());
   if (!lib) {
      mmd_device_release(dev);
      return;
   }
   const uint8_t no = 0;
   const int32_t one = 1;
   const struct NmbConstant c[2] = {{.type = 53, .index = 0, .bytes = &no, .length = 1},
                                    {.type = 29, .name = "pick", .bytes = &one, .length = 4}};
   NmbFunction *f = mmd_function_new_specialized(lib, "mm_fc_fs", c, 2);
   CHECK(f && mmd_function_type(f) == 2, "specialized: %s", mmd_last_error());
   mmd_function_release(f);
   f = mmd_function_new_with_descriptor(lib, "mm_fc_fs", "label", 1, c, 2, true);
   CHECK(f, "with a descriptor (compile to binary): %s", mmd_last_error());
   mmd_function_release(f);
   CHECK(!mmd_function_new_with_descriptor(lib, "mm_fc_fs", NULL, 4, c, 2, true) &&
            strstr(mmd_last_error(), "not supported: function options"), "other options refused");
   CHECK(!mmd_function_new_specialized(lib, "mm_fc_fs", c, 1) && strstr(mmd_last_error(), "not supported"),
         "a required constant missing refused: %s", mmd_last_error());
   const struct NmbConstant big = {.type = 3, .index = 1, .bytes = &one, .length = 64};
   CHECK(!mmd_function_new_specialized(lib, "mm_fc_fs", &big, 1), "a 64-byte value refused");
   mmd_library_release(lib);
   mmd_device_release(dev);
}

/* Scheduling, order and events (the frontend's commit registers a scheduled handler every time): a queue runs its
 * command buffers in commit order, scheduled before completed; a command buffer waiting on a shared event holds the
 * queue until the CPU sets it; listeners run on their own thread, at once when the value is already there. */
static int order[16];
static int nr_order;
static pthread_mutex_t order_lock = PTHREAD_MUTEX_INITIALIZER;
static void
note(void *ctx)
{
   pthread_mutex_lock(&order_lock);
   if (nr_order < 16)
      order[nr_order++] = (int)(intptr_t)ctx;
   pthread_mutex_unlock(&order_lock);
}
static uint64_t heard;
static pthread_t heard_on;
static void
listen(void *ctx, uint64_t value)
{
   (void)ctx;
   pthread_mutex_lock(&order_lock);
   heard_on = pthread_self();
   __atomic_store_n(&heard, value, __ATOMIC_SEQ_CST); /* after heard_on: the test reads heard_on once heard is set */
   pthread_mutex_unlock(&order_lock);
}

static void
test_sync(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   NmbQueue *q = dev ? mmd_queue_new(dev) : NULL;
   NmbEvent *ev = q ? mmd_event_new(dev, true) : NULL;
   CHECK(ev, "a shared event: %s", mmd_last_error());
   if (!ev)
      return;
   nr_order = 0;
   NmbCommandBuffer *a = mmd_command_buffer_new(q), *b = mmd_command_buffer_new(q);
   /* a waits for 5 and signals 7; b only completes */
   CHECK(mmd_command_buffer_wait_event(a, ev, 5) && mmd_command_buffer_signal_event(a, ev, 7), "event ops");
   CHECK(mmd_command_buffer_on_scheduled(a, note, (void *)1) && mmd_command_buffer_on_completed(a, note, (void *)2) &&
            mmd_command_buffer_on_scheduled(b, note, (void *)3) && mmd_command_buffer_on_completed(b, note, (void *)4),
         "handlers: %s", mmd_last_error());
   CHECK(mmd_command_buffer_commit(a) && mmd_command_buffer_commit(b), "commits");
   CHECK(!mmd_command_buffer_on_scheduled(a, note, NULL), "a scheduled handler after commit refused");
   CHECK(mmd_command_buffer_wait_scheduled(a), "a scheduled");
   struct timespec ms20 = {0, 20000000};
   nanosleep(&ms20, NULL);
   CHECK(mmd_command_buffer_status(a) == 3 && mmd_command_buffer_status(b) == 2,
         "a holds the queue on the event: status %llu, %llu", (unsigned long long)mmd_command_buffer_status(a),
         (unsigned long long)mmd_command_buffer_status(b));
   CHECK(!mmd_shared_event_wait(ev, 7, 10), "not reached within 10 ms");
   CHECK(mmd_shared_event_notify(ev, 6, listen, NULL), "listener");
   CHECK(mmd_shared_event_set_value(ev, 5), "set 5");
   CHECK(mmd_command_buffer_wait(b, 0) == 0 && mmd_command_buffer_status(a) == 4 && mmd_command_buffer_status(b) == 4,
         "both complete");
   CHECK(mmd_shared_event_wait(ev, 7, 1000) && mmd_shared_event_value(ev) == 7, "a signalled 7");
   for (int i = 0; i < 100 && !__atomic_load_n(&heard, __ATOMIC_SEQ_CST); i++)
      nanosleep(&ms20, NULL);
   CHECK(__atomic_load_n(&heard, __ATOMIC_SEQ_CST) == 7 && !pthread_equal(heard_on, pthread_self()), "the listener heard %llu on its own thread",
         (unsigned long long)__atomic_load_n(&heard, __ATOMIC_SEQ_CST));
   __atomic_store_n(&heard, 0, __ATOMIC_SEQ_CST);
   CHECK(mmd_shared_event_notify(ev, 3, listen, NULL), "a listener for a value already reached");
   for (int i = 0; i < 100 && !__atomic_load_n(&heard, __ATOMIC_SEQ_CST); i++)
      nanosleep(&ms20, NULL);
   CHECK(__atomic_load_n(&heard, __ATOMIC_SEQ_CST) == 7, "heard at once: %llu", (unsigned long long)__atomic_load_n(&heard, __ATOMIC_SEQ_CST));
   CHECK(mmd_command_buffer_gpu_time(b, true) >= mmd_command_buffer_gpu_time(b, false) &&
            mmd_command_buffer_gpu_time(b, false) > 0, "GPU times");
   mmd_command_buffer_release(a);
   mmd_command_buffer_release(b);
   pthread_mutex_lock(&order_lock);
   /* every completed handler runs on the completion thread (P1's fix), so b may be scheduled before a's completed
    * handler runs; each kind stays in commit order and each command buffer's scheduled comes before its completed */
   int at[5] = {0};
   for (int i = 0; i < nr_order && i < 4; i++)
      if (order[i] >= 1 && order[i] <= 4)
         at[order[i]] = i + 1;
   CHECK(nr_order == 4 && at[1] && at[2] && at[3] && at[4] && at[1] < at[2] && at[3] < at[4] && at[1] < at[3] &&
            at[2] < at[4],
         "scheduled a before completed a and before scheduled b, completed a before completed b: %d %d %d %d", order[0],
         order[1], order[2], order[3]);
   pthread_mutex_unlock(&order_lock);
   mmd_event_release(ev);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

/* P1: pure-GPU command buffers chain their passes and pipeline across command buffers on the queue without waiting for
 * GPU completion in waitUntilScheduled: both cb0 (3 passes) and cb1 (2 passes) reach Scheduled while the GPU's wait hook
 * is held, and complete in order once unblocked. */
static struct {
   const struct mm_gpu_ops *real;
   void *real_impl;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   bool hold, in_wait;
   uint64_t submits, waits;
} chain_hold;

static bool
ch_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   pthread_mutex_lock(&chain_hold.lock);
   chain_hold.submits++;
   pthread_mutex_unlock(&chain_hold.lock);
   return chain_hold.real->submit(chain_hold.real_impl, vtc_jc, frag_jc, seqno);
}

static int
ch_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   pthread_mutex_lock(&chain_hold.lock);
   chain_hold.in_wait = true;
   chain_hold.waits++;
   while (chain_hold.hold)
      pthread_cond_wait(&chain_hold.cond, &chain_hold.lock);
   pthread_mutex_unlock(&chain_hold.lock);
   return chain_hold.real->wait(chain_hold.real_impl, seqno, timeout_ns);
}

static void
test_chained_scheduling(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   NmbQueue *q = dev ? mmd_queue_new(dev) : NULL;
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = dev ? mmd_texture_new(dev, &td) : NULL;
   CHECK(q && target, "chained scheduling objects: %s", mmd_last_error());
   if (!q || !target)
      return;

   struct mm_gpu *gpu = mm_objects_gpu(dev);
   struct mm_gpu_ops ops = *gpu->ops;
   memset(&chain_hold, 0, sizeof(chain_hold));
   pthread_mutex_init(&chain_hold.lock, NULL);
   pthread_cond_init(&chain_hold.cond, NULL);
   chain_hold.real = gpu->ops;
   chain_hold.real_impl = gpu->impl;
   chain_hold.hold = true;
   ops.submit = ch_submit;
   ops.wait = ch_wait;
   gpu->ops = &ops;

   nr_order = 0;
   NmbCommandBuffer *cb0 = mmd_command_buffer_new(q);
   NmbCommandBuffer *cb1 = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor rp = {.width = 32, .height = 32};
   rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   for (unsigned p = 0; p < 3; p++)
      CHECK(mmd_encoder_end(mmd_render_encoder_new(cb0, &rp)), "cb0 pass %u", p);
   for (unsigned p = 0; p < 2; p++)
      CHECK(mmd_encoder_end(mmd_render_encoder_new(cb1, &rp)), "cb1 pass %u", p);
   CHECK(mmd_command_buffer_on_scheduled(cb0, note, (void *)1) && mmd_command_buffer_on_completed(cb0, note, (void *)2) &&
            mmd_command_buffer_on_scheduled(cb1, note, (void *)3) && mmd_command_buffer_on_completed(cb1, note, (void *)4),
         "handlers");
   CHECK(mmd_command_buffer_commit(cb0) && mmd_command_buffer_commit(cb1), "commits");
   CHECK(mmd_command_buffer_wait_scheduled(cb0) && mmd_command_buffer_wait_scheduled(cb1),
         "both reach Scheduled without blocking on GPU completion");

   pthread_mutex_lock(&chain_hold.lock);
   const uint64_t subs = chain_hold.submits;
   pthread_mutex_unlock(&chain_hold.lock);
   CHECK(subs == 5 && mmd_command_buffer_status(cb0) == 3 && mmd_command_buffer_status(cb1) == 3,
         "all 5 passes queued ahead of completion while GPU held (%llu submits, status %llu, %llu)",
         (unsigned long long)subs, (unsigned long long)mmd_command_buffer_status(cb0),
         (unsigned long long)mmd_command_buffer_status(cb1));

   pthread_mutex_lock(&chain_hold.lock);
   chain_hold.hold = false;
   pthread_cond_broadcast(&chain_hold.cond);
   pthread_mutex_unlock(&chain_hold.lock);

   CHECK(mmd_command_buffer_wait(cb0, 1000) == 0 && mmd_command_buffer_wait(cb1, 1000) == 0, "both complete");
   mmd_command_buffer_release(cb0);
   mmd_command_buffer_release(cb1);
   CHECK(chain_hold.waits == 2, "one completion wait per CB (%llu)", (unsigned long long)chain_hold.waits);
   pthread_mutex_lock(&order_lock);
   CHECK(nr_order == 4 && order[0] == 1 && order[1] == 3 && order[2] == 2 && order[3] == 4,
         "pipelined order: scheduled0, scheduled1, completed0, completed1: %d %d %d %d",
         order[0], order[1], order[2], order[3]);
   pthread_mutex_unlock(&order_lock);

   gpu->ops = chain_hold.real;
   pthread_mutex_destroy(&chain_hold.lock);
   pthread_cond_destroy(&chain_hold.cond);
   mmd_texture_release(target);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

void
mm_test_objects(void)
{
   mm_test_frame("fake", mm_objects_fake_gpu);
   test_abi_table();
   test_refusal_hook();
   test_air_cache();
   test_m2_draws();
   test_llvm23_modules();
   test_specialized_functions();
   test_sync();
   test_chained_scheduling();
}
