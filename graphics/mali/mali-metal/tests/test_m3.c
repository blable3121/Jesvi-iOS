/* SPDX-License-Identifier: MIT */
/*
 * M3's calls through the ABI on the fake GPU: the device queries the frontend installs at device open (none may
 * refuse: a refusal there marks every process at its first launch), samplers through mali-metal/tables compared word
 * for word with PanVK v6's packing of the same state, empty scissors, the texture table's sixteen slots.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "genxml/gen_macros.h"
#include "lib/pan_encoder.h"

#include "mm_test.h"
#include "mmd_abi.h"
#include "mmt_tables.h"

static struct {
   unsigned calls;
   char call[64], reason[256];
} m3_refusal;

static void
m3_on_refusal(const char *call, const char *reason)
{
   m3_refusal.calls++;
   snprintf(m3_refusal.call, sizeof(m3_refusal.call), "%s", call ? call : "(encoder)");
   snprintf(m3_refusal.reason, sizeof(m3_refusal.reason), "%s", reason);
}

static unsigned m3_logs;
static char m3_log[512];

static void
m3_on_log(const char *line)
{
   m3_logs++;
   snprintf(m3_log, sizeof(m3_log), "%s", line);
}

/* ---- device queries: as the frontend's installAnswers() and askAnswer() call them ---------------------------------- */

typedef const char *(*selector_fn)(size_t, uint32_t *);

/* The frontend's loop over the selectors: each count or flag asked once with no argument, each one with an argument
 * asked with a few. Returns the number of selectors that did not answer (0: the device opens without a refusal). */
static unsigned
install_answers(NmbDevice *dev, selector_fn list, unsigned *count)
{
   unsigned missing = 0;
   *count = 0;
   uint32_t kind = 99;
   for (size_t i = 0; list(i, &kind); i++, (*count)++) {
      const char *name = list(i, &kind);
      uint64_t v = 0;
      if (kind > 3) {
         missing++;
         continue;
      }
      if (kind <= 1) {
         if (!mmd_device_answer(dev, name, 0, &v))
            missing++;
         else if (kind == 1 && v > 1)
            missing++; /* a flag is 0 or 1 */
         continue;
      }
      static const uint64_t args[] = {0, 1, 4, 80, 1003, 3002, 5001};
      for (unsigned a = 0; a < sizeof(args) / sizeof(args[0]); a++) {
         /* minimumLinearTextureAlignmentForPixelFormat: of no linear format is a failure, not a refusal */
         if (!mmd_device_answer(dev, name, args[a], &v) && strncmp(name, "minimumLinear", 13) != 0)
            missing++;
      }
   }
   return missing;
}

/* A twin of the selector list: the real one with a name mali-metal has no answer for. */
static const char *
twin_list(size_t i, uint32_t *kind)
{
   if (i == 3) {
      *kind = 0;
      return "maxTextureWidth3D";
   }
   return mmd_device_answer_selector(i, kind);
}

static uint64_t
answer(NmbDevice *dev, const char *sel, uint64_t arg)
{
   uint64_t v = ~0ull;
   CHECK(mmd_device_answer(dev, sel, arg, &v), "%s(%llu): %s", sel, (unsigned long long)arg, mmd_last_error());
   return v;
}

static void
test_device_queries(void)
{
   m3_refusal.calls = 0;
   mm_set_refusal_hook(m3_on_refusal);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev) {
      mm_set_refusal_hook(NULL);
      return;
   }
   unsigned n = 0;
   const unsigned missing = install_answers(dev, mmd_device_answer_selector, &n);
   CHECK(missing == 0 && n >= 70, "the frontend's installAnswers: %u selectors, %u without an answer", n, missing);
   CHECK(m3_refusal.calls == 0, "no device query refuses (%u: %s %s)", m3_refusal.calls, m3_refusal.call,
         m3_refusal.reason);
   unsigned twin_n = 0;
   CHECK(install_answers(dev, twin_list, &twin_n) == 1, "twin: a selector without an answer is seen");
   CHECK(m3_refusal.calls == 0, "an unknown selector fails without a refusal (the frontend skips it)");

   /* the values the OS reads at setup: truthful for this driver */
   CHECK(answer(dev, "maxColorAttachments", 0) == MM_MAX_COLORS, "maxColorAttachments");
   CHECK(answer(dev, "maxFragmentTextures", 0) == MM_MAX_TEXTURES, "maxFragmentTextures");
   CHECK(answer(dev, "maxVertexTextures", 0) == MM_MAX_TEXTURES, "maxVertexTextures");
   CHECK(answer(dev, "maxVertexSamplers", 0) == MM_MAX_TEXTURES, "maxVertexSamplers");
   CHECK(answer(dev, "maxTextureWidth2D", 0) == 16384, "maxTextureWidth2D");
   CHECK(answer(dev, "gpuCoreCount", 0) == 18, "18 cores");
   CHECK(answer(dev, "isFramebufferReadSupported", 0) == 1, "framebuffer fetch");
   CHECK(answer(dev, "supportsTileShaders", 0) == 0 && answer(dev, "supportsExtendedXR10Formats", 0) == 0,
         "no tile shaders, no XR10");
   CHECK(answer(dev, "isDepth24Stencil8PixelFormatSupported", 0) == 0, "no depth24 stencil8");
   CHECK(answer(dev, "supportsFamily:", 1003) == 1 && answer(dev, "supportsFamily:", 1002) == 1 &&
            answer(dev, "supportsFamily:", 3002) == 1 && answer(dev, "supportsFamily:", 1004) == 0 &&
            answer(dev, "supportsFamily:", 5001) == 0,
         "the target families Apple1-3, Common1-2 and no other");
   CHECK(answer(dev, "supportsTextureSampleCount:", 1) == 1 && answer(dev, "supportsTextureSampleCount:", 4) == 0,
         "one sample");
   {
      const char *was = getenv("MM_MSAA");
      char *keep = was ? strdup(was) : NULL;
      setenv("MM_MSAA", "1", 1);
      mm_switches_reread();
      CHECK(answer(dev, "supportsTextureSampleCount:", 1) == 1 && answer(dev, "supportsTextureSampleCount:", 4) == 1 &&
               answer(dev, "supportsTextureSampleCount:", 2) == 0 && answer(dev, "supportsTextureSampleCount:", 8) == 0,
            "MM_MSAA=1: 1 and 4 samples, not 2 or 8");
      if (keep)
         setenv("MM_MSAA", keep, 1);
      else
         unsetenv("MM_MSAA");
      free(keep);
      mm_switches_reread();
      CHECK(answer(dev, "supportsTextureSampleCount:", 4) == 0, "MM_MSAA off again: one sample");
   }
   CHECK(answer(dev, "supportsPrimitiveType:", 3) == 1 && answer(dev, "supportsPrimitiveType:", 9) == 0,
         "triangles, no primitive type 9");
   CHECK(answer(dev, "minimumLinearTextureAlignmentForPixelFormat:", 80) == 64, "BGRA8's linear alignment");
   uint64_t v;
   CHECK(!mmd_device_answer(dev, "minimumLinearTextureAlignmentForPixelFormat:", 0, &v) && m3_refusal.calls == 0,
         "no linear texture of format 0: a failure, not a refusal");

   char text[1024];
   CHECK(mmd_device_vendor_name(dev, text, sizeof(text)) == 3 && !strcmp(text, "ARM"), "vendor %s", text);
   const size_t len = mmd_device_family_waivers(dev, text, sizeof(text));
   CHECK(len > 0 && strstr(text, "Apple3: ") && strstr(text, "depth and stencil"), "waivers: %s", text);
   CHECK(mmd_device_family_waivers(dev, text, 8) == len && strlen(text) == 7, "waivers cut to the caller's size");
   uint64_t tg[3] = {0};
   CHECK(mmd_device_max_threads_per_threadgroup(dev, tg) && tg[0] == 256 && tg[2] == 256, "threads per group");
   uint64_t w[10];
   memset(w, 0xff, sizeof(w));
   CHECK(mmd_device_work_stats(dev, w) && w[0] == 0 && w[4] == 0 && w[5] == 0, "work stats of a new device");
   struct NmbShaderCacheStats cs;
   CHECK(mmd_device_shader_cache_stats(dev, &cs) && cs.hits == 0 && cs.rejected == 0, "shader cache stats");
   CHECK(mmd_device_work_counts_text(dev, text, sizeof(text)) && strstr(text, "pipelines 0"), "counts: %s", text);
   CHECK(mmd_last_warning(text, sizeof(text)) == 0 && !text[0] && mmd_take_message(text, sizeof(text)) == 0,
         "no runtime messages");
   /* a pipeline the driver refuses is counted as made and failed */
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   CHECK(!mmd_render_pipeline_new(dev, rpd), "a pipeline without functions refused");
   CHECK(mmd_device_work_stats(dev, w) && w[0] == 1 && w[4] == 1, "counted: %llu made, %llu failed",
         (unsigned long long)w[0], (unsigned long long)w[4]);
   free(rpd);
   mm_set_refusal_hook(NULL);
   mmd_device_release(dev);
}

/* ---- samplers: mali-metal/tables against PanVK v6 ------------------------------------------------------------------ */

/* PanVK v6's packing of the VkSamplerCreateInfo that says what a Metal sampler says (panvk_vX_sampler.c,
 * panvk_sampler_fill_desc, transcribed): mipmapped samplers only (Vulkan has no "not mipmapped"). One field differs by
 * design: Clamp integer array indices, which Gallium's panfrost (and the tables) keep at its default (true) and PanVK
 * clears; it acts on array textures only, which this driver does not make. The comparison takes it from ours. */
struct vk_like {
   bool min_linear, mag_linear, mip_linear, unnormalized, compare_enable;
   unsigned compare_op, wrap_s, wrap_t, wrap_r; /* VkCompareOp; mali wrap modes */
   float min_lod, max_lod;
   float border[4];
};

static void
panvk_sampler(const struct vk_like *i, uint32_t out[8])
{
   struct mali_sampler_packed p;
   pan_pack(&p, SAMPLER, cfg) {
      cfg.magnify_nearest = !i->mag_linear;
      cfg.minify_nearest = !i->min_linear;
      cfg.mipmap_mode = i->mip_linear ? MALI_MIPMAP_MODE_TRILINEAR : MALI_MIPMAP_MODE_NEAREST;
      cfg.normalized_coordinates = !i->unnormalized;
      cfg.clamp_integer_array_indices = false;
      if (!i->min_linear && !i->mag_linear)
         cfg.round_to_nearest_even = false;
      cfg.lod_bias = 0;
      cfg.minimum_lod = i->min_lod;
      cfg.maximum_lod = i->max_lod;
      /* 0 here: VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE (Metal's default) */
      cfg.wrap_mode_s = i->wrap_s ? i->wrap_s : MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_t = i->wrap_t ? i->wrap_t : MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_r = i->unnormalized || !i->wrap_r ? MALI_WRAP_MODE_CLAMP_TO_EDGE : i->wrap_r;
      cfg.seamless_cube_map = true;
      cfg.compare_function = i->compare_enable ? pan_flip_compare_func((enum mali_func)i->compare_op) : MALI_FUNC_NEVER;
      cfg.border_color_r = fui(i->border[0]);
      cfg.border_color_g = fui(i->border[1]);
      cfg.border_color_b = fui(i->border[2]);
      cfg.border_color_a = fui(i->border[3]);
   }
   memcpy(out, &p, 32);
}

static unsigned
sampler_diff(const uint32_t *ours, const uint32_t *panvk)
{
   unsigned d = 0;
   for (unsigned w = 0; w < 8; w++) {
      const uint32_t mask = w == 0 ? ~(1u << 26) : ~0u; /* word 0 bit 26: Clamp integer array indices */
      if ((ours[w] & mask) != (panvk[w] & mask) && getenv("MM_TEST_VERBOSE"))
         fprintf(stderr, "sampler word %u: 0x%08x, PanVK 0x%08x\n", w, ours[w], panvk[w]);
      d += (ours[w] & mask) != (panvk[w] & mask);
   }
   return d;
}

struct sampler_case {
   const char *name;
   struct NmbSamplerDescriptor m; /* Metal's */
   struct vk_like v;              /* the same, as Vulkan says it */
};

static void
test_samplers(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   const struct sampler_case cases[] = {
      {"trilinear, lod 0..4.5", {.min_filter = 1, .mag_filter = 1, .mip_filter = 2, .normalized = 1, .lod_max = 4.5f},
       {.min_linear = 1, .mag_linear = 1, .mip_linear = 1, .max_lod = 4.5f}},
      {"nearest levels, lod 1..1000, repeat",
       {.min_filter = 0, .mag_filter = 1, .mip_filter = 1, .s_address = 2, .t_address = 3, .r_address = 2,
        .normalized = 1, .lod_min = 1, .lod_max = 1000},
       {.mag_linear = 1, .wrap_s = MALI_WRAP_MODE_REPEAT, .wrap_t = MALI_WRAP_MODE_MIRRORED_REPEAT,
        .wrap_r = MALI_WRAP_MODE_REPEAT, .min_lod = 1, .max_lod = 1000}},
      {"compare less-equal, opaque white border",
       {.min_filter = 1, .mag_filter = 1, .mip_filter = 1, .s_address = 5, .t_address = 5, .border_color = 2,
        .compare = 3, .normalized = 1, .lod_max = 15},
       {.min_linear = 1, .mag_linear = 1, .compare_enable = 1, .compare_op = 3, .wrap_s = MALI_WRAP_MODE_CLAMP_TO_BORDER,
        .wrap_t = MALI_WRAP_MODE_CLAMP_TO_BORDER, .max_lod = 15, .border = {1, 1, 1, 1}}},
      {"clamp to zero, compare greater",
       {.min_filter = 0, .mag_filter = 0, .mip_filter = 1, .s_address = 4, .t_address = 4, .r_address = 4,
        .border_color = 2, .compare = 4, .normalized = 1},
       {.compare_enable = 1, .compare_op = 4, .wrap_s = MALI_WRAP_MODE_CLAMP_TO_BORDER,
        .wrap_t = MALI_WRAP_MODE_CLAMP_TO_BORDER, .wrap_r = MALI_WRAP_MODE_CLAMP_TO_BORDER}},
   };
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      NmbSampler *s = mmd_sampler_new(dev, &cases[c].m);
      CHECK(s, "sampler \"%s\": %s", cases[c].name, mmd_last_error());
      if (!s)
         continue;
      const uint32_t *ours = mm_sampler_words(*(struct mm_sampler **)s);
      uint32_t ref[8];
      panvk_sampler(&cases[c].v, ref);
      const unsigned d = sampler_diff(ours, ref);
      CHECK(d == 0, "sampler \"%s\": %u words differ from PanVK's packing", cases[c].name, d);
      /* twins: PanVK's packing of a different state must be seen */
      struct vk_like t = cases[c].v;
      t.min_lod += 0.5f;
      panvk_sampler(&t, ref);
      CHECK(sampler_diff(ours, ref) > 0, "twin \"%s\": another minimum LOD is seen", cases[c].name);
      t = cases[c].v;
      t.compare_enable = !t.compare_enable;
      t.compare_op = t.compare_op ? t.compare_op : 1;
      panvk_sampler(&t, ref);
      CHECK(sampler_diff(ours, ref) > 0, "twin \"%s\": compare on or off is seen", cases[c].name);
      t = cases[c].v;
      t.mip_linear = !t.mip_linear;
      panvk_sampler(&t, ref);
      CHECK(sampler_diff(ours, ref) > 0, "twin \"%s\": the mip filter is seen", cases[c].name);
      mmd_sampler_release(s);
   }
   /* not mipmapped: level 0 only, the words M0's sampler packs (Gallium's form) */
   const struct NmbSamplerDescriptor plain = {.min_filter = 1, .mag_filter = 0, .s_address = 2, .normalized = 1,
                                              .lod_max = 1000};
   NmbSampler *s = mmd_sampler_new(dev, &plain);
   struct mm_sampler *m0 = mm_sampler_new(NULL, 1, 0, 2, 0);
   CHECK(s && m0 && !memcmp(mm_sampler_words(*(struct mm_sampler **)s), mm_sampler_words(m0), 32),
         "a sampler that is not mipmapped packs as M0's: %s", mmd_last_error());
   mm_sampler_destroy(m0);
   mmd_sampler_release(s);
   /* pixel coordinates */
   const struct NmbSamplerDescriptor pixels = {.min_filter = 0, .mag_filter = 0, .normalized = 0};
   s = mmd_sampler_new(dev, &pixels);
   CHECK(s && !(mm_sampler_words(*(struct mm_sampler **)s)[0] & (1u << 25)), "pixel coordinates: %s",
         mmd_last_error());
   mmd_sampler_release(s);
   /* anisotropy is lowered to 1 on this G72 revision: the descriptor is the isotropic one */
   struct NmbSamplerDescriptor aniso = cases[0].m;
   aniso.max_anisotropy = 8;
   s = mmd_sampler_new(dev, &aniso);
   uint32_t ref[8];
   panvk_sampler(&cases[0].v, ref);
   CHECK(s && sampler_diff(mm_sampler_words(*(struct mm_sampler **)s), ref) == 0, "anisotropy 8 samples isotropically");
   mmd_sampler_release(s);
   /* what the tables cannot say refuses by name */
   m3_refusal.calls = 0;
   mm_set_refusal_hook(m3_on_refusal);
   const struct NmbSamplerDescriptor bad = {.min_filter = 3, .mag_filter = 1, .normalized = 1};
   CHECK(!mmd_sampler_new(dev, &bad) && m3_refusal.calls == 1 && !strcmp(m3_refusal.call, "sampler_new"),
         "a min filter of 3 refuses by name: %s", mmd_last_error());
   mm_set_refusal_hook(NULL);
   mmd_device_release(dev);
}

/* ---- empty scissors and the texture table -------------------------------------------------------------------------- */

static void
test_scissor_and_slots(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbTexture *tex = mmd_texture_new(dev, &td);
   NmbLibrary *lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL;
   NmbFunction *fs = lib ? mmd_function_new(lib, "mm_fs_solid") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(vbo && target && tex && rp, "objects: %s", mmd_last_error());
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   mm_set_refusal_hook(m3_on_refusal);
   struct NmbDepthStencilDescriptor dsd = {.compare = 7, .write = 0}, dsl = {.compare = 1, .write = 1};
   dsd.front = dsd.back = (struct NmbStencil){7, 0, 0, 0, 0xff, 0xff};
   dsl.front = (struct NmbStencil){3, 0, 1, 2, 0xff, 0x0f};
   dsl.back = dsd.front;
   NmbDepthStencil *ds_default = mmd_depth_stencil_new(dev, &dsd), *ds_less = mmd_depth_stencil_new(dev, &dsl);
   CHECK(ds_default && ds_less, "depth/stencil states (none, and Less with a stencil replace): %s", mmd_last_error());
   struct NmbDepthStencilDescriptor bad = dsl;
   bad.front.pass = 8;
   m3_refusal.calls = 0;
   CHECK(!mmd_depth_stencil_new(dev, &bad) && m3_refusal.calls == 1 && !strcmp(m3_refusal.call, "depth_stencil_new"),
         "a stencil operation outside Metal's refuses by name (%s)", m3_refusal.call);
   {
      /* a layered pass refuses, and says that the layers are why */
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      const uint64_t layers = pass->array_length;
      pass->array_length = 2;
      m3_refusal.calls = 0;
      CHECK(!mmd_render_encoder_new(cb, pass) && m3_refusal.calls == 1 && strstr(mmd_last_error(), ": more than one layer"),
            "a pass of 2 layers refuses, saying so: %s", mmd_last_error());
      pass->array_length = layers;
      mmd_command_buffer_release(cb);
   }
   for (unsigned round = 0; round < 3 && rp; round++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      /* round 1: a pass with a visibility result buffer (MapKit's SnapshotService) opens and draws, the mode Disabled */
      pass->visibility = round == 1 ? vbo : NULL;
      NmbEncoder *enc = mmd_render_encoder_new(cb, pass);
      const uint64_t empty[4] = {8, 8, 0, 16}, real[4] = {0, 0, 32, 32};
      CHECK(enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0),
            "encoder: %s", mmd_last_error());
      CHECK(mmd_render_set_scissor(enc, empty), "an empty scissor is taken: %s", mmd_last_error());
      CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "a draw inside an empty scissor: %s", mmd_last_error());
      if (round == 2) {
         /* state that acts only on a depth/stencil attachment or a constant blend factor: taken, the draw unchanged */
         const float bc[4] = {0.25f, 0.5f, 0.75f, 1};
         CHECK(mmd_render_set_depth_stencil(enc, ds_less) && mmd_render_set_stencil_reference(enc, 0x80, 1) &&
                  mmd_render_set_depth_bias(enc, 1, 2, 0) && mmd_render_set_blend_color(enc, bc) &&
                  mmd_render_set_line_width(enc, 1) && mmd_render_set_visibility_mode(enc, 0, 0) &&
                  mmd_render_set_depth_stencil(enc, NULL) && mmd_render_set_depth_stencil(enc, ds_default),
               "depth/stencil, stencil reference, depth bias, blend colour, line width 1, visibility off: %s",
               mmd_last_error());
         m3_refusal.calls = 0;
         CHECK(!mmd_render_set_line_width(enc, 2) && m3_refusal.calls == 1 && !strcmp(m3_refusal.call, "render_set_line_width"),
               "line width 2 refuses by name (%s)", m3_refusal.call);
         CHECK(!mmd_render_set_visibility_mode(enc, 1, 0) && m3_refusal.calls == 2 &&
                  !strcmp(m3_refusal.call, "render_set_visibility_mode"),
               "visibility Boolean refuses by name (%s)", m3_refusal.call);
      }
      if (round >= 1) {
         CHECK(mmd_render_set_scissor(enc, real), "a scissor again: %s", mmd_last_error());
         CHECK(mmd_render_draw(enc, 4, 0, 4, 1, 0), "a draw: %s", mmd_last_error());
      }
      CHECK(mmd_encoder_set_texture(enc, 2, tex, 15) && mmd_encoder_set_sampler(enc, 2, NULL, 15),
            "texture and sampler slot 15: %s", mmd_last_error());
      CHECK(!mmd_encoder_set_texture(enc, 2, tex, 16) && strstr(mmd_last_error(), "not supported"),
            "slot 16 refuses by name");
      CHECK(mmd_encoder_end(enc) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "commit: %s", mmd_last_error());
      const unsigned k = f ? f->nr_submits : 0;
      CHECK(k == round + 1 && (round == 0 ? f->submits[k - 1].vtc_jc == 0 : f->submits[k - 1].vtc_jc != 0),
            "round %u: the empty scissor's draw is skipped, the next one drawn", round);
      if (round >= 1 && k == round + 1) {
         char *text = NULL;
         CHECK(mm_test_decode(f, f->submits[round].vtc_jc, &text), "pandecode, round %u:\n%s", round, text);
         free(text);
      }
      mmd_command_buffer_release(cb);
   }
   free(pass);
   free(rpd);
   mmd_depth_stencil_release(ds_default);
   mmd_depth_stencil_release(ds_less);
   mm_set_refusal_hook(NULL);
   mmd_queue_release(q);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_texture_release(tex);
   mmd_texture_release(target);
   mmd_buffer_release(vbo);
   mmd_device_release(dev);
}


/* ---- blits: CPU operations at their place between the passes ---------------------------------------------------- */

static const struct mm_gpu_ops *blit_orig_ops;
static struct mm_gpu_ops blit_ops;
static const uint8_t *blit_watch;
static uint8_t blit_seen[8][2];
static unsigned blit_submits, blit_syncs_of_watch;
static uint64_t blit_watch_gpu;

static bool
blit_submit(void *impl, uint64_t vtc, uint64_t frag, uint64_t *seqno)
{
   if (blit_submits < 8) { /* what the passes' submissions see of the destination buffer */
      blit_seen[blit_submits][0] = blit_watch[0];
      blit_seen[blit_submits][1] = blit_watch[32];
   }
   blit_submits++;
   return blit_orig_ops->submit(impl, vtc, frag, seqno);
}

static void
blit_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   (void)impl;
   for (unsigned i = 0; i < n && ranges; i++)
      if (ranges[i].gpu == blit_watch_gpu)
         blit_syncs_of_watch++;
}

/* The CPU reference: level l + 1 of an 8-bit level as the mean of 2x2 (gamma: averaged as stored, the twin of sRGB) */
static uint8_t
ref_srgb_encode(double l)
{
   const double c = l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1 / 2.4) - 0.055;
   const double v = c * 255 + 0.5;
   return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)v;
}

static double
ref_srgb_decode(uint8_t v)
{
   const double c = v / 255.0;
   return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static void
ref_mip(const uint8_t *src, unsigned sw, unsigned sh, uint8_t *dst, unsigned ch, bool srgb)
{
   const unsigned dw = sw > 1 ? sw / 2 : 1, dh = sh > 1 ? sh / 2 : 1;
   for (unsigned y = 0; y < dh; y++)
      for (unsigned x = 0; x < dw; x++)
         for (unsigned c = 0; c < ch; c++) {
            const unsigned x0 = 2 * x < sw ? 2 * x : sw - 1, x1 = 2 * x + 1 < sw ? 2 * x + 1 : x0;
            const unsigned y0 = 2 * y < sh ? 2 * y : sh - 1, y1 = 2 * y + 1 < sh ? 2 * y + 1 : y0;
            const uint8_t v[4] = {src[(y0 * sw + x0) * ch + c], src[(y0 * sw + x1) * ch + c],
                                  src[(y1 * sw + x0) * ch + c], src[(y1 * sw + x1) * ch + c]};
            if (srgb && !(ch == 4 && c == 3))
               dst[(y * dw + x) * ch + c] = ref_srgb_encode(
                  (ref_srgb_decode(v[0]) + ref_srgb_decode(v[1]) + ref_srgb_decode(v[2]) + ref_srgb_decode(v[3])) / 4);
            else
               dst[(y * dw + x) * ch + c] = (uint8_t)((v[0] + v[1] + v[2] + v[3] + 2) / 4);
         }
}

static bool
run_cb(NmbCommandBuffer *cb)
{
   return mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4;
}

static void
test_blits(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   mm_set_refusal_hook(m3_on_refusal);
   blit_orig_ops = f->gpu.ops;
   blit_ops = *f->gpu.ops;
   blit_ops.submit = blit_submit;
   blit_ops.sync = blit_sync;
   f->gpu.ops = &blit_ops;
   f->gpu.sync_by_caller = true;
   NmbQueue *q = mmd_queue_new(dev);

   /* 1. buffers, and the place of a blit among the passes */
   uint8_t pattern[256];
   for (unsigned i = 0; i < 256; i++)
      pattern[i] = (uint8_t)(i * 7 + 3);
   NmbBuffer *src = mmd_buffer_new(dev, 256, 0, pattern), *dst = mmd_buffer_new(dev, 256, 0, NULL);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   pass->width = pass->height = 64;
   blit_watch = mmd_buffer_contents(dst);
   blit_submits = 0;
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *b1 = mmd_blit_encoder_new(cb);
   CHECK(b1 && mmd_blit_fill_buffer(b1, dst, 0, 16, 0xaa) && mmd_encoder_end(b1), "blit encoder, fill: %s",
         mmd_last_error());
   NmbEncoder *r = mmd_render_encoder_new(cb, pass);
   CHECK(r && mmd_encoder_end(r), "a clear pass between the blits: %s", mmd_last_error());
   NmbEncoder *b2 = mmd_blit_encoder_new(cb);
   CHECK(b2 && mmd_blit_copy_buffer(b2, src, 16, dst, 32, 32) && mmd_blit_fill_buffer(b2, dst, 0, 8, 0x11) &&
            mmd_blit_copy_buffer(b2, dst, 32, dst, 40, 8) && mmd_encoder_end(b2),
         "copies and a fill: %s", mmd_last_error());
   CHECK(run_cb(cb), "the command buffer completes: %s", mmd_last_error());
   CHECK(blit_submits == 1 && blit_seen[0][0] == 0xaa && blit_seen[0][1] == 0,
         "the pass's submission sees the first encoder's fill and not the second's copy (%u submits, %02x %02x)",
         blit_submits, blit_seen[0][0], blit_seen[0][1]);
   uint8_t want[256] = {0};
   memset(want, 0xaa, 16);
   memcpy(want + 32, pattern + 16, 32);
   memset(want, 0x11, 8);
   memmove(want + 40, want + 32, 8);
   CHECK(!memcmp(mmd_buffer_contents(dst), want, 256), "the buffer after fill, copy, fill, overlapping copy in order");
   uint8_t twin[256] = {0}; /* the twin: the second encoder's operations in the other order */
   memset(twin, 0xaa, 16);
   memset(twin, 0x11, 8);
   memmove(twin + 40, twin + 32, 8);
   memcpy(twin + 32, pattern + 16, 32);
   CHECK(memcmp(twin, want, 256) != 0 && memcmp(mmd_buffer_contents(dst), twin, 256) != 0,
         "twin: the copies out of order differ and are detected");
   mmd_command_buffer_release(cb);

   /* 2. textures: an upload with padded rows, mipmaps, a read back of each level, a copy into another texture */
   struct NmbTextureDescriptor md = {.type = 2, .format = 70, .width = 13, .height = 9, .levels = 4, .samples = 1};
   NmbTexture *mip = mmd_texture_new(dev, &md);
   struct NmbTextureDescriptor cd = {.type = 2, .format = 70, .width = 16, .height = 16, .levels = 1, .samples = 1};
   NmbTexture *copy = mmd_texture_new(dev, &cd);
   enum { ROW = 13 * 4 + 12 };
   uint8_t up[ROW * 9];
   for (unsigned i = 0; i < sizeof(up); i++)
      up[i] = (uint8_t)(i * 31 + (i >> 3));
   NmbBuffer *upload = mmd_buffer_new(dev, sizeof(up), 0, up), *back = mmd_buffer_new(dev, 4096, 0, NULL);
   CHECK(mip && copy && upload && back, "textures and buffers: %s", mmd_last_error());
   cb = mmd_command_buffer_new(q);
   NmbEncoder *b = mmd_blit_encoder_new(cb);
   const uint64_t o0[3] = {0, 0, 0}, s0[3] = {13, 9, 1}, so[3] = {2, 3, 0}, sz[3] = {4, 2, 1}, dofs[3] = {5, 6, 0};
   CHECK(b && mmd_blit_buffer_to_texture(b, upload, 0, ROW, 0, s0, mip, 0, 0, o0) && mmd_blit_generate_mipmaps(b, mip) &&
            mmd_blit_copy_texture(b, mip, 0, 0, so, sz, copy, 0, 0, dofs), "upload, mipmaps, copy: %s", mmd_last_error());
   uint64_t at = 0;
   unsigned w = 13, h = 9;
   for (unsigned l = 0; l < 4; l++) {
      const uint64_t lsz[3] = {w, h, 1};
      CHECK(mmd_blit_texture_to_buffer(b, mip, 0, l, o0, lsz, back, at, w * 4 + 4, 0), "read back level %u: %s", l,
            mmd_last_error());
      at += (w * 4 + 4) * h;
      w = w > 1 ? w / 2 : 1;
      h = h > 1 ? h / 2 : 1;
   }
   CHECK(mmd_encoder_end(b) && run_cb(cb), "texture blits complete: %s", mmd_last_error());
   uint8_t lv[4][13 * 9 * 4];
   for (unsigned y = 0; y < 9; y++)
      memcpy(lv[0] + y * 13 * 4, up + y * ROW, 13 * 4);
   w = 13;
   h = 9;
   for (unsigned l = 0; l + 1 < 4; l++) {
      ref_mip(lv[l], w, h, lv[l + 1], 4, false);
      w = w > 1 ? w / 2 : 1;
      h = h > 1 ? h / 2 : 1;
   }
   const uint8_t *got = mmd_buffer_contents(back);
   at = 0;
   w = 13;
   h = 9;
   for (unsigned l = 0; l < 4; l++) {
      unsigned bad = 0;
      for (unsigned y = 0; y < h; y++)
         bad += memcmp(got + at + y * (w * 4 + 4), lv[l] + y * w * 4, w * 4) != 0;
      CHECK(bad == 0, "level %u (%ux%u) equals the CPU reference's 2x2 means (%u rows differ)", l, w, h, bad);
      at += (w * 4 + 4) * h;
      w = w > 1 ? w / 2 : 1;
      h = h > 1 ? h / 2 : 1;
   }
   uint8_t cp[16 * 16 * 4];
   const uint64_t all[6] = {0, 0, 0, 16, 16, 1};
   CHECK(mmd_texture_get_bytes(copy, cp, 64, 0, sizeof(cp), all, 0, 0), "get bytes: %s", mmd_last_error());
   unsigned bad = 0;
   for (unsigned y = 0; y < 16; y++)
      for (unsigned x = 0; x < 16; x++) {
         const bool in = x >= 5 && x < 9 && y >= 6 && y < 8;
         for (unsigned c = 0; c < 4; c++)
            bad += cp[(y * 16 + x) * 4 + c] != (in ? up[(y - 6 + 3) * ROW + (x - 5 + 2) * 4 + c] : 0);
      }
   CHECK(bad == 0, "copyFromTexture: the 4x2 region at (5,6), the rest untouched (%u bytes differ)", bad);
   mmd_command_buffer_release(cb);

   /* 3. sRGB: averaged in linear light (the twin: averaged as stored gives 128, not 188) */
   struct NmbTextureDescriptor sd = {.type = 2, .format = 71, .width = 2, .height = 2, .levels = 2, .samples = 1};
   NmbTexture *srgb = mmd_texture_new(dev, &sd);
   const uint8_t px[16] = {0, 0, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0, 255, 255, 255, 255};
   const uint64_t reg[6] = {0, 0, 0, 2, 2, 1};
   CHECK(srgb && mmd_texture_replace(srgb, reg, 0, 0, px, 8, 0, sizeof(px)), "sRGB texture: %s", mmd_last_error());
   cb = mmd_command_buffer_new(q);
   b = mmd_blit_encoder_new(cb);
   CHECK(b && mmd_blit_generate_mipmaps(b, srgb) && mmd_encoder_end(b) && run_cb(cb), "sRGB mipmaps: %s",
         mmd_last_error());
   uint8_t one[4];
   const uint64_t reg1[6] = {0, 0, 0, 1, 1, 1};
   CHECK(mmd_texture_get_bytes(srgb, one, 4, 0, 4, reg1, 1, 0) && one[0] == 188 && one[1] == 188 && one[2] == 188 &&
            one[3] == 128, "sRGB level 1: colour 188 (linear mean), alpha 128: %u %u %u %u", one[0], one[1], one[2],
         one[3]);
   mmd_command_buffer_release(cb);

   /* 4. refusals by name, and failures that are not refusals */
   /* (RGBA16Float and every other filterable format generate since N7.1: test_n71.c; an integer format cannot be
    * filtered, so Metal cannot mipmap it either) */
   struct NmbTextureDescriptor hd = {.type = 2, .format = 73 /* RGBA8Uint */, .width = 8, .height = 8, .levels = 2,
                                     .samples = 1};
   NmbTexture *half = mmd_texture_new(dev, &hd);
   cb = mmd_command_buffer_new(q);
   b = mmd_blit_encoder_new(cb);
   m3_refusal.calls = 0;
   CHECK(half && !mmd_blit_generate_mipmaps(b, half) && m3_refusal.calls == 1 &&
            !strcmp(m3_refusal.call, "blit_generate_mipmaps") && strstr(m3_refusal.reason, "not supported"),
         "mipmaps of RGBA8Uint refuse by name (%s: %s)", m3_refusal.call, m3_refusal.reason);
   const uint64_t z1[3] = {0, 0, 1}, big[3] = {17, 1, 1};
   CHECK(!mmd_blit_copy_texture(b, mip, 0, 0, z1, sz, copy, 0, 0, o0) && !strcmp(m3_refusal.call, "blit_copy_texture") &&
            strstr(m3_refusal.reason, "not supported"), "a copy at z 1 refuses by name (%s)", m3_refusal.reason);
   const unsigned before = m3_refusal.calls;
   CHECK(!mmd_blit_copy_texture(b, copy, 0, 0, o0, big, copy, 0, 0, o0) && !strstr(mmd_last_error(), "not supported") &&
            m3_refusal.calls == before, "a region outside the texture fails without the refusal mark (%s)",
         mmd_last_error());
   CHECK(!mmd_blit_fill_buffer(b, dst, 200, 300, 0), "a fill past the buffer fails");
   CHECK(!mmd_blit_fill_buffer(NULL, dst, 0, 1, 0), "a blit with no encoder fails");
   mmd_encoder_end(b);
   CHECK(run_cb(cb), "an empty blit encoder commits");
   mmd_command_buffer_release(cb);

   /* 5. imported memory: cleaned and invalidated around a blit into it, as around a pass */
   void *mem = NULL;
   if (posix_memalign(&mem, 16384, 16384) == 0) {
      memset(mem, 0, 16384);
      NmbBuffer *nc = mmd_buffer_new_no_copy(dev, mem, 16384, 0);
      blit_watch_gpu = nc ? mmd_buffer_gpu_address(nc) : 0;
      blit_syncs_of_watch = 0;
      cb = mmd_command_buffer_new(q);
      b = mmd_blit_encoder_new(cb);
      CHECK(nc && b && mmd_blit_copy_buffer(b, src, 0, nc, 100, 50) && mmd_encoder_end(b) && run_cb(cb),
            "a copy into a no-copy buffer: %s", mmd_last_error());
      CHECK(!memcmp((uint8_t *)mem + 100, pattern, 50) && blit_syncs_of_watch >= 2,
            "the bytes are in the caller's memory, synced before and after (%u)", blit_syncs_of_watch);
      mmd_command_buffer_release(cb);
      mmd_buffer_release(nc);
      free(mem);
   }
   f->gpu.ops = blit_orig_ops;
   f->gpu.sync_by_caller = false;
   mm_set_refusal_hook(NULL);
   mmd_texture_release(half);
   mmd_texture_release(srgb);
   mmd_texture_release(mip);
   mmd_texture_release(copy);
   mmd_texture_release(target);
   mmd_buffer_release(upload);
   mmd_buffer_release(back);
   mmd_buffer_release(src);
   mmd_buffer_release(dst);
   free(pass);
   mmd_queue_release(q);
   mmd_device_release(dev);
}


/* ---- heaps as budgets, binary archives without binaries, linear textures --------------------------------------- */

static void
test_heaps_archives_linear(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   mm_set_refusal_hook(m3_on_refusal);
   m3_refusal.calls = 0;
   uint64_t sa[2] = {0};
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   struct NmbTextureDescriptor mtd = {.type = 2, .format = 80, .width = 100, .height = 60, .levels = 7, .samples = 1};
   CHECK(mmd_device_heap_buffer_size_and_align(dev, 1000, 0, sa) && sa[0] == 16384 && sa[1] == 16384,
         "a 1000-byte buffer takes a page of a heap (%llu, %llu)", (unsigned long long)sa[0], (unsigned long long)sa[1]);
   CHECK(mmd_device_heap_texture_size_and_align(dev, &td, sa) && sa[0] == 16384, "64x64 BGRA8: 16 KiB (%llu)",
         (unsigned long long)sa[0]);
   CHECK(mmd_device_heap_texture_size_and_align(dev, &mtd, sa) &&
            sa[0] == ((mm_image_size(80, 100, 60, 7) + 16383) & ~16383ull) && sa[0] >= 100 * 4 * 60,
         "a mipmapped texture: its levels' layout, page rounded (%llu)", (unsigned long long)sa[0]);

   /* an automatic heap of 64 KiB */
   NmbHeap *h = mmd_heap_new(dev, 0, 65536, 0);
   CHECK(h && mmd_heap_size(h) == 65536 && mmd_heap_used_size(h) == 0, "an automatic heap");
   NmbBuffer *b1 = mmd_heap_new_buffer(h, 1000, 0, UINT64_MAX), *b2 = mmd_heap_new_buffer(h, 20000, 0, UINT64_MAX);
   CHECK(b1 && b2 && mmd_heap_used_size(h) == 16384 + 32768 && mmd_buffer_heap_offset(b1) == 0 &&
            mmd_buffer_heap_offset(b2) == 16384 && mmd_buffer_length(b2) == 20000,
         "two buffers placed one after the other (used %llu)", (unsigned long long)mmd_heap_used_size(h));
   CHECK(!mmd_heap_new_buffer(h, 20000, 0, UINT64_MAX) && !strstr(mmd_last_error(), "not supported"),
         "a buffer past the heap's size fails, without the refusal mark");
   CHECK(!mmd_buffer_is_aliasable(b1) && mmd_buffer_make_aliasable(b1) && mmd_buffer_is_aliasable(b1) &&
            mmd_heap_used_size(h) == 32768 && mmd_heap_max_available_size(h, 256) == 32768,
         "makeAliasable gives the buffer's bytes back (used %llu)", (unsigned long long)mmd_heap_used_size(h));
   NmbTexture *ht = mmd_heap_new_texture(h, &td, UINT64_MAX);
   CHECK(ht && mmd_heap_used_size(h) == 49152 && mmd_texture_heap_offset(ht) == 32768 && !mmd_texture_is_aliasable(ht),
         "a texture from the heap (used %llu)", (unsigned long long)mmd_heap_used_size(h));
   memset(mmd_buffer_contents(b2), 0x5a, 20000); /* each resource has its own memory */
   CHECK(mmd_heap_set_purgeable_state(h, 3) == 2 && mmd_heap_set_purgeable_state(h, 1) == 3, "a heap's purgeable state");
   mmd_heap_release(h); /* the frontend lets go first: its resources keep it */
   CHECK(((uint8_t *)mmd_buffer_contents(b2))[19999] == 0x5a, "a resource outlives its heap's release");
   mmd_texture_release(ht);
   mmd_buffer_release(b1);
   mmd_buffer_release(b2);

   /* N11: a full automatic heap. The phone's backboardd met it 12 times in 40 s ("heap texture refused: ... do not
    * fit a heap of 11534336 (11534336 used)"), each logged as a refusal: it is Metal's answer (nil, the caller makes
    * the resource elsewhere), so the error carries the frontend's OutOfMemory(Heap) mark, the refusal hook is not
    * called, and only the first of each heap is logged. Space given back (release, makeAliasable) is reused. */
   {
      NmbHeap *fh = mmd_heap_new(dev, 0, 65536, 0);
      NmbTexture *t4[4] = {0};
      for (unsigned i = 0; fh && i < 4; i++)
         t4[i] = mmd_heap_new_texture(fh, &td, UINT64_MAX);
      CHECK(fh && t4[3] && mmd_heap_used_size(fh) == 65536 && mmd_heap_max_available_size(fh, 256) == 0,
            "four 16 KiB textures fill a 64 KiB heap (used %llu)", fh ? (unsigned long long)mmd_heap_used_size(fh) : 0);
      m3_logs = 0;
      mm_set_log_hook(m3_on_log);
      const unsigned refusals = m3_refusal.calls;
      NmbTexture *x = fh ? mmd_heap_new_texture(fh, &td, UINT64_MAX) : NULL;
      CHECK(!x && strstr(mmd_last_error(), "OutOfMemory(Heap)") && m3_refusal.calls == refusals && m3_logs == 1 &&
               strstr(m3_log, "is full"),
            "a fifth: nil, OutOfMemory(Heap) (%s), no refusal (%u), logged once (%u: %s)", mmd_last_error(),
            m3_refusal.calls - refusals, m3_logs, m3_log);
      NmbTexture *y = fh ? mmd_heap_new_texture(fh, &td, UINT64_MAX) : NULL;
      CHECK(!y && m3_logs == 1, "a sixth: nil, not logged again (%u)", m3_logs);
      mm_set_log_hook(NULL);
      mmd_texture_release(t4[1]); /* released: its bytes come back */
      CHECK(mmd_heap_used_size(fh) == 49152 && mmd_heap_max_available_size(fh, 256) == 16384,
            "a released texture gives its 16 KiB back (used %llu)", (unsigned long long)mmd_heap_used_size(fh));
      t4[1] = mmd_heap_new_texture(fh, &td, UINT64_MAX);
      CHECK(t4[1] && mmd_heap_used_size(fh) == 65536, "and a new one fits again");
      mmd_texture_make_aliasable(t4[2]);
      mmd_texture_make_aliasable(t4[2]); /* twice: given back once */
      CHECK(mmd_heap_used_size(fh) == 49152, "makeAliasable gives 16 KiB back once (used %llu)",
            (unsigned long long)mmd_heap_used_size(fh));
      mmd_texture_release(t4[2]); /* an aliasable texture's release gives nothing back again */
      CHECK(mmd_heap_used_size(fh) == 49152, "nor does its release (used %llu)", (unsigned long long)mmd_heap_used_size(fh));
      /* every size sizeAndAlign answers within maxAvailableSize fits: the answers agree */
      uint64_t fsa[2];
      CHECK(mmd_device_heap_texture_size_and_align(dev, &td, fsa) && fsa[0] <= mmd_heap_max_available_size(fh, fsa[1]),
            "sizeAndAlign within maxAvailableSize");
      t4[2] = mmd_heap_new_texture(fh, &td, UINT64_MAX);
      CHECK(t4[2], "so the texture fits: %s", mmd_last_error());
      for (unsigned i = 0; i < 4; i++)
         mmd_texture_release(t4[i]);
      CHECK(fh && mmd_heap_used_size(fh) == 0, "all released: the heap is empty (used %llu)",
            fh ? (unsigned long long)mmd_heap_used_size(fh) : 0);
      mmd_heap_release(fh);
   }

   /* a placement heap: offsets as given, aliases allowed (each its own memory: aliases' contents are undefined) */
   NmbHeap *p = mmd_heap_new(dev, 1, 65536, 0);
   NmbBuffer *pb = p ? mmd_heap_new_buffer(p, 4096, 0, 16384) : NULL;
   NmbTexture *pt = p ? mmd_heap_new_texture(p, &td, 16384) : NULL;
   CHECK(pb && pt && mmd_buffer_heap_offset(pb) == 16384 && mmd_texture_heap_offset(pt) == 16384,
         "a placement heap: a buffer and a texture at the offset they asked for");
   CHECK(p && !mmd_heap_new_buffer(p, 4096, 0, UINT64_MAX), "a placement heap without an offset fails");
   CHECK(p && !mmd_heap_new_buffer(p, 4096, 0, 65536) && !strstr(mmd_last_error(), "OutOfMemory"),
         "an offset at the heap's end fails, a caller's error, not a full heap (%s)", mmd_last_error());
   mmd_buffer_release(pb);
   mmd_texture_release(pt);
   mmd_heap_release(p);
   m3_refusal.calls = 0;
   CHECK(!mmd_heap_new(dev, 2, 4096, 0) && m3_refusal.calls == 1 && !strcmp(m3_refusal.call, "heap_new"),
         "a heap type past placement refuses by name");

   /* binary archives */
   char path[256];
   snprintf(path, sizeof(path), "%s/mm-archive-%d.bin", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
   NmbBinaryArchive *a = mmd_binary_archive_new(dev, NULL);
   NmbLibrary *lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL, *fs = lib ? mmd_function_new(lib, "mm_fs_solid") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   CHECK(a && mmd_binary_archive_add_render(a, rpd) && mmd_binary_archive_serialize(a, path), "an archive: add, serialize: %s",
         mmd_last_error());
   size_t n = 0;
   FILE *f = fopen(path, "r");
   char line[256] = {0};
   if (f) {
      n = fread(line, 1, sizeof(line) - 1, f);
      fclose(f);
   }
   CHECK(n && strstr(line, "1 render and 0 compute"), "the archive's file says what was added: %s", line);
   NmbBinaryArchive *a2 = mmd_binary_archive_new(dev, path);
   CHECK(a2, "an archive from that file: %s", mmd_last_error());
   unlink(path);
   const unsigned before = m3_refusal.calls;
   CHECK(!mmd_binary_archive_new(dev, path) && m3_refusal.calls == before, "a missing file fails, not a refusal");
   NmbBinaryArchive *const archives[1] = {a};
   const struct NmbPipelineOptions with = {.flags = 0, .archives = archives, .archive_count = 1};
   NmbRenderPipeline *rp = mmd_render_pipeline_new_with_options(dev, rpd, &with);
   CHECK(rp, "a pipeline with an archive named (no fail-on-miss) is made: %s", mmd_last_error());
   mmd_render_pipeline_release(rp);
   mmd_binary_archive_release(a);
   mmd_binary_archive_release(a2);
   free(rpd);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);

   /* linear textures over a buffer: the same bytes, the row pitch given */
   NmbBuffer *lb = mmd_buffer_new(dev, 64 * 320 + 128, 0, NULL);
   uint8_t *lbytes = mmd_buffer_contents(lb);
   for (unsigned i = 0; i < 64 * 320 + 128; i++)
      lbytes[i] = (uint8_t)(i * 13);
   struct NmbTextureDescriptor ld = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *lt = mmd_texture_new_linear(lb, &ld, 128, 320, 0);
   uint8_t px[64 * 4 * 64];
   const uint64_t all[6] = {0, 0, 0, 64, 64, 1};
   CHECK(lt && mmd_texture_get_bytes(lt, px, 256, 0, sizeof(px), all, 0, 0), "a linear texture: %s", mmd_last_error());
   unsigned bad = 0;
   for (unsigned y = 0; lt && y < 64; y++)
      bad += memcmp(px + y * 256, lbytes + 128 + y * 320, 256) != 0;
   CHECK(lt && bad == 0, "its rows are the buffer's, 320 bytes apart from offset 128 (%u rows differ)", bad);
   CHECK(!mmd_texture_new_linear(lb, &ld, 32, 320, 0) && !strstr(mmd_last_error(), "not supported"),
         "an offset off the 64-byte alignment fails, without the refusal mark");
   mmd_texture_release(lt);
   mmd_buffer_release(lb);
   mm_set_refusal_hook(NULL);
   mmd_device_release(dev);
}

void
mm_test_m3(void)
{
   test_device_queries();
   test_samplers();
   test_scissor_and_slots();
   test_blits();
   test_heaps_archives_linear();
}
