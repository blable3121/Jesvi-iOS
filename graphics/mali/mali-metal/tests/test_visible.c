/* SPDX-License-Identifier: MIT */
/*
 * MM_VISIBLE on the fake GPU: what Core Image asks of a Metal driver. A visible function ([[visible]],
 * [[stitchable]]) is a function one holds; a stitched function graph is one module -- a kernel whose entry calls
 * functions of the module (one returning a bool, one returning a struct that holds a texture, a sampler and a pointer
 * into the constant buffer) and writes a texture. The fixtures are hand-written AIR (shaders/mm_stitch_cs.ll,
 * shaders/mm_visible_fn.ll, shaders/mm_texw_cs.ll). A written texture is a Bifrost v6 attribute image: the records
 * the dispatch packs are compared with what Gallium's panfrost packs for a shader image (pan_cmdstream.c,
 * emit_image_attribs and emit_image_bufs), with twins that break them. The switch off, everything refuses as before.
 * The fake GPU runs nothing: what the kernels write is the phone's test.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#include "lib/pan_encoder.h"
#include "lib/pan_format.h"
#include "lib/pan_props.h"
#include "lib/pan_texture.h"
#include "util/format/u_format.h"
#include "compiler/nir/nir_builder.h"

static struct {
   unsigned calls;
   char call[64], reason[320];
} vf_refusal;

static void
vf_on_refusal(const char *call, const char *reason)
{
   vf_refusal.calls++;
   snprintf(vf_refusal.call, sizeof(vf_refusal.call), "%s", call ? call : "(encoder)");
   snprintf(vf_refusal.reason, sizeof(vf_refusal.reason), "%s", reason);
}

static const void *
vf_cpu(struct mm_fake_gpu *f, uint64_t gpu, uint64_t size)
{
   const struct mm_bo *bo = mm_fake_gpu_find(f, gpu, size);
   return bo ? (const char *)bo->cpu + (gpu - bo->gpu) : NULL;
}

static void
vf_switch(bool on)
{
   if (on)
      setenv("MM_VISIBLE", "1", 1);
   else
      unsetenv("MM_VISIBLE");
   mm_switches_reread();
}

static struct mm_kernel *
vf_kernel(struct mm_device *dev, const uint8_t *bc, size_t size, const char *name)
{
   struct mm_air_library *lib = mm_air_library_new(bc, size, true);
   struct mm_air_function *fn = lib ? mm_air_function_new(lib, name) : NULL;
   struct mm_kernel *k = fn ? mm_kernel_new(dev, fn) : NULL;
   mm_air_function_destroy(fn);
   mm_air_library_destroy(lib);
   return k;
}

/* Gallium's records for image `i` of a compute shader: a 2D linear image's level 0 (emit_image_attribs,
 * emit_image_bufs with PAN_ARCH 6). */
static void
gallium_image(const struct mm_image *img, unsigned i, struct mali_attribute_packed *attr,
              struct mali_attribute_buffer_packed bufs[2])
{
   const enum pipe_format format = img->view.format;
   pan_pack(attr, ATTRIBUTE, cfg) {
      cfg.buffer_index = i * 2;
      cfg.offset_enable = false;
      cfg.format = GENX(pan_format_from_pipe_format)(format)->hw;
   }
   pan_pack(&bufs[0], ATTRIBUTE_BUFFER, cfg) {
      cfg.type = MALI_ATTRIBUTE_TYPE_3D_LINEAR;
      cfg.pointer = img->plane.base + img->plane.layout.slices[0].offset_B;
      cfg.stride = util_format_get_blocksize(format);
      cfg.size = pan_image_mip_level_size(&img->image, 0, 0);
   }
   pan_cast_and_pack(&bufs[1], ATTRIBUTE_BUFFER_CONTINUATION_3D, cfg) {
      cfg.s_dimension = img->image.props.extent_px.width;
      cfg.t_dimension = img->image.props.extent_px.height;
      cfg.r_dimension = 1;
      cfg.row_stride = img->plane.layout.slices[0].tiled_or_linear.row_stride_B;
   }
}

/* the driver table's sRGB word (MM_KT_SRGB) of the last dispatch vf_dispatch_matches made */
static uint32_t vf_srgb_word;

/* One dispatch of `k` over an 8x8 grid in a pass of its own; true when the job's attribute records for image 0 are
 * Gallium's for `out`, word for word, and one empty record ends the buffers. */
static bool
vf_dispatch_matches(struct mm_fake_gpu *f, struct mm_device *dev, const struct mm_dispatch *d,
                    const struct mm_image *out, bool decode)
{
   struct mm_pass *pass = mm_compute_begin(dev);
   bool ok = pass && mm_pass_dispatch(pass, d);
   uint64_t vtc = 0, frag = 1;
   struct mm_dispatch_report r;
   ok = ok && mm_pass_end(pass, &vtc, &frag) && vtc && mm_pass_dispatch_report(pass, 0, &r);
   const void *job = ok ? vf_cpu(f, r.job, pan_size(COMPUTE_JOB)) : NULL;
   if (job) {
      pan_section_unpack(job, COMPUTE_JOB, DRAW, draw);
      const struct mali_attribute_packed *attr = vf_cpu(f, draw.attributes, pan_size(ATTRIBUTE));
      const struct mali_attribute_buffer_packed *bufs =
         vf_cpu(f, draw.attribute_buffers, 3 * pan_size(ATTRIBUTE_BUFFER));
      struct mali_attribute_packed want_attr;
      struct mali_attribute_buffer_packed want_bufs[2], zero;
      memset(&zero, 0, sizeof(zero));
      gallium_image(out, 0, &want_attr, want_bufs);
      vf_srgb_word = ~0u;
      const struct mali_uniform_buffer_packed *ubos =
         draw.uniform_buffers ? vf_cpu(f, draw.uniform_buffers, (d->kernel->table_ubo + 1) * pan_size(UNIFORM_BUFFER))
                              : NULL;
      if (ubos) {
         pan_unpack(&ubos[d->kernel->table_ubo], UNIFORM_BUFFER, u);
         const uint32_t *t = vf_cpu(f, u.pointer, MM_KT_BYTES);
         if (t)
            vf_srgb_word = t[MM_KT_SRGB / 4];
      }
      ok = draw.attributes && draw.attribute_buffers && attr && bufs && !memcmp(attr, &want_attr, sizeof(want_attr)) &&
           !memcmp(bufs, want_bufs, sizeof(want_bufs)) && !memcmp(&bufs[2], &zero, sizeof(zero));
      if (ok && decode) {
         char *text = NULL;
         ok = mm_test_decode(f, vtc, &text) && text && strstr(text, "Compute");
         if (text && getenv("MM_TEST_DUMP"))
            mm_test_dump("visible", text);
         free(text);
      }
      if (ok) { /* the pass names the written texture's memory as written (cache maintenance of imported memory) */
         const struct mm_range *uses;
         bool all, written = false;
         const unsigned nu = mm_pass_uses(pass, &uses, &all);
         for (unsigned i = 0; i < nu; i++)
            written |= uses[i].written && uses[i].gpu <= out->plane.base &&
                       out->plane.base < uses[i].gpu + uses[i].size;
         ok = written;
      }
   } else {
      ok = false;
   }
   mm_pass_destroy(pass);
   return ok;
}

/* The kernel's side of an sRGB written texture: a write of linear 0.5 in a texture whose bit is set in the table's sRGB
 * word stores Metal's encoding of it (0.7353569, Mesa's curve), alpha kept; a texture whose bit is clear stores 0.5. The
 * table's word stands in as a constant and NIR folds the shader to what it stores. */
static bool
srgb_store(unsigned texture, uint32_t mask, float out[4])
{
   static const nir_shader_compiler_options opts = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &opts, "srgb");
   nir_def *v = nir_imm_vec4(&b, 0.5f, 0.5f, 0.5f, 0.5f);
   nir_image_store(&b, nir_imm_int(&b, texture), nir_imm_ivec4(&b, 1, 2, 0, 0), nir_imm_int(&b, 0), v, nir_imm_int(&b, 0),
                   .image_dim = GLSL_SAMPLER_DIM_2D, .src_type = nir_type_float32);
   nir_def *ld = nir_image_load(&b, 4, 32, nir_imm_int(&b, texture), nir_imm_ivec4(&b, 1, 2, 0, 0), nir_imm_int(&b, 0),
                                nir_imm_int(&b, 0), .image_dim = GLSL_SAMPLER_DIM_2D, .dest_type = nir_type_float32);
   nir_store_global(&b, ld, nir_imm_int64(&b, 0x1000), .align_mul = 16);
   nir_shader *nir = b.shader;
   bool ok = mm_lower_srgb_images(nir, 3);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   unsigned table_loads = 0;
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_load_ubo && nir_src_as_uint(intr->src[0]) == 3 &&
             nir_src_as_uint(intr->src[1]) == MM_KT_SRGB) {
            b.cursor = nir_before_instr(instr);
            nir_def_replace(&intr->def, nir_imm_int(&b, (int)mask));
            table_loads++;
         }
      }
   }
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_dce);
   } while (progress);
   ok = ok && table_loads == 2;
   bool stored = false, load_kept = false;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_image_store && nir_src_is_const(intr->src[3])) {
            for (unsigned c = 0; c < 4; c++)
               out[c] = nir_src_comp_as_float(intr->src[3], c);
            stored = true;
         }
         /* the load: what the kernel reads goes through the decode when the bit is set, as it is */
         if (intr->intrinsic == nir_intrinsic_store_global)
            load_kept = (nir_def_instr(intr->src[0].ssa)->type == nir_instr_type_intrinsic) == !((mask >> texture) & 1);
      }
   }
   ralloc_free(nir);
   return ok && stored && load_kept;
}

static void
test_srgb_lowering(void)
{
   float v[4] = {0};
   CHECK(srgb_store(0, 0x1, v) && fabsf(v[0] - 0.7353569f) < 1e-4f && fabsf(v[2] - 0.7353569f) < 1e-4f &&
            v[3] == 0.5f,
         "a write of 0.5 to an sRGB texture (bit 0 set) stores its encoding, alpha kept: %f %f %f %f", v[0], v[1], v[2],
         v[3]);
   CHECK(srgb_store(0, 0x2, v) && v[0] == 0.5f && v[3] == 0.5f,
         "a write to texture 0, only texture 1's bit set: stored as given (%f)", v[0]);
   CHECK(srgb_store(2, 0x4, v) && fabsf(v[1] - 0.7353569f) < 1e-4f, "texture 2, its bit set: encoded (%f)", v[1]);
   mm_srgb_mutation = 1;
   CHECK(!srgb_store(0, 0x1, v) || fabsf(v[0] - 0.7353569f) >= 1e-4f,
         "twin: a lowering that tests another texture's bit stores 0.5 unencoded, and is detected (%f)", v[0]);
   mm_srgb_mutation = 0;
}

static void
test_visible_driver(void)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = mm_device_new(&f->gpu);
   struct mm_gpu *g = &f->gpu;

   /* the switch off: as before */
   vf_switch(false);
   CHECK(!mm_air_library_new(mm_visible_fn_bc, mm_visible_fn_bc_size, true) && strstr(mm_last_error(), "air.visible"),
         "off: a module of a visible function is refused by name: %s", mm_last_error());
   CHECK(!vf_kernel(dev, mm_stitch_cs_bc, mm_stitch_cs_bc_size, "mm_stitch_cs") &&
            strstr(mm_last_error(), "texture writes") && strstr(mm_last_error(), "MM_VISIBLE"),
         "off: the stitched kernel is refused for its texture write, the switch named: %s", mm_last_error());

   vf_switch(true);
   CHECK(mm_switch_visible(), "MM_VISIBLE=1 is read");
   struct mm_air_library *vlib = mm_air_library_new(mm_visible_fn_bc, mm_visible_fn_bc_size, true);
   CHECK(vlib && mm_air_library_count(vlib) == 1 && !strcmp(mm_air_library_name(vlib, 0), "mm_visible_fn"),
         "on: a module of a visible function is a library that names it: %s", mm_last_error());
   struct mm_air_function *vfn = vlib ? mm_air_function_new(vlib, "mm_visible_fn") : NULL;
   CHECK(vfn && mm_air_function_type(vfn) == 5 && !strcmp(mm_air_function_name(vfn), "mm_visible_fn"),
         "on: a visible function is held, MTLFunctionTypeVisible: %s", mm_last_error());
   struct mm_kernel nk;
   CHECK(vfn && !mm_compile_air_kernel(dev, vfn, &nk) && strstr(mm_last_error(), "not a kernel"),
         "on: no kernel is made of a visible function: %s", mm_last_error());
   /* a module that is neither a stage's nor visible stays refused, the switch on */
   static const uint8_t junk[16] = {'B', 'C', 0xc0, 0xde};
   struct mm_air_library *jl = mm_air_library_new(junk, sizeof(junk), true);
   CHECK(!jl, "on: bytes that are no module are no library");
   mm_air_library_destroy(jl);

   struct mm_kernel *k = vf_kernel(dev, mm_stitch_cs_bc, mm_stitch_cs_bc_size, "mm_stitch_cs");
   CHECK(k, "on: the stitched kernel compiles (calls kept in the module, a bool and a struct of pointers returned, a "
            "texture write): %s", mm_last_error());
   struct mm_kernel *ku = vf_kernel(dev, mm_texw_cs_bc, mm_texw_cs_bc_size, "mm_texw_cs");
   CHECK(ku, "on: a kernel that writes a uint texture compiles: %s", mm_last_error());
   if (!k || !ku)
      goto out;
   struct mm_kernel_props kp;
   mm_kernel_get_props(k, &kp);
   CHECK(kp.images == 0x1 && kp.textures == 2 && kp.samplers == 2 && kp.constant_buffers == 0x1 && !kp.device_buffers,
         "the stitched kernel: texture 0 written, texture 1 sampled (tables of 2, as panfrost sizes them), constant buffer 0 "
         "(images 0x%x, %u textures, %u samplers, constant 0x%x)", kp.images, kp.textures, kp.samplers, kp.constant_buffers);
   CHECK(k->cs.info.attribute_count == 1 && k->cs.info.images_used == 1, "the binary reads one attribute: image 0");

   struct mm_bo mem, cbuf;
   CHECK(g->ops->bo_new(g->impl, 65536, false, "tex", &mem) && g->ops->bo_new(g->impl, 4096, false, "c", &cbuf),
         "memory");
   struct mm_image *out = mm_image_new(dev, 70 /* RGBA8Unorm */, 8, 8, mem.gpu, 32);
   struct mm_image *in = mm_image_new(dev, 70, 8, 8, mem.gpu + 4096, 32);
   struct mm_image *outf = mm_image_new(dev, 115 /* RGBA16Float */, 16, 4, mem.gpu + 8192, 128);
   struct mm_image *srgb = mm_image_new(dev, 71 /* RGBA8Unorm_sRGB */, 8, 8, mem.gpu + 16384, 32);
   struct mm_image *srgb_twin = mm_image_new(dev, 70, 8, 8, mem.gpu + 16384, 32);
   struct mm_image *ml = mm_image_new(dev, 70, 8, 8, 0, 0);
   struct mm_sampler *smp = mm_sampler_new(dev, 1, 1, 0, 0);
   CHECK(out && in && outf && srgb && srgb_twin && ml && smp, "images and a sampler: %s", mm_last_error());
   if (!out || !in || !outf || !srgb || !srgb_twin || !ml || !smp)
      goto images;

   struct mm_dispatch d = {.kernel = k, .groups = {2, 2, 1}, .group_size = {4, 4, 1}, .written = 0x3};
   d.buffers[0] = (struct mm_buffer_binding){.gpu = cbuf.gpu, .cpu = cbuf.cpu, .size = 32};
   d.textures[0] = out;
   d.textures[1] = in;
   d.samplers[0] = d.samplers[1] = smp;
   d.texture_count = d.sampler_count = MM_MAX_TEXTURES;
   CHECK(vf_dispatch_matches(f, dev, &d, out, true),
         "the dispatch's attribute records are Gallium's for an 8x8 RGBA8Unorm image, pandecode clean: %s",
         mm_last_error());
   struct mm_dispatch df = d;
   df.textures[0] = outf;
   CHECK(vf_dispatch_matches(f, dev, &df, outf, true), "the same for a 16x4 RGBA16Float image: %s", mm_last_error());
   CHECK(!vf_dispatch_matches(f, dev, &df, out, false), "twin: another image's records are not this one's");
   mm_image_mutation = 1;
   CHECK(!vf_dispatch_matches(f, dev, &d, out, false), "twin: a record without its size is detected");
   mm_image_mutation = 2;
   CHECK(!vf_dispatch_matches(f, dev, &d, out, false), "twin: a job without its attribute tables is detected");
   mm_image_mutation = 0;
   CHECK(vf_dispatch_matches(f, dev, &d, out, false), "the twins off, the records match again");

   struct mm_pass *pass = mm_compute_begin(dev);
   struct mm_dispatch bad = d;
   bad.written = 0x2;
   CHECK(!mm_pass_dispatch(pass, &bad) && strstr(mm_last_error(), "writes texture 0") &&
            strstr(mm_last_error(), "does not bind"),
         "a written texture the caller did not bind (the null image) is refused: %s", mm_last_error());
   bad = d;
   bad.textures[0] = ml;
   CHECK(!mm_pass_dispatch(pass, &bad) && strstr(mm_last_error(), "memoryless"),
         "a memoryless texture is not written: %s", mm_last_error());
   /* an sRGB texture (N7a's AegirPoster: RGBA8Unorm_sRGB): bound as its linear twin, its bit in the table's sRGB word,
    * the kernel converting by it (test_srgb_lowering) */
   CHECK(vf_dispatch_matches(f, dev, &d, out, false) && vf_srgb_word == 0,
         "a linear texture: no bit in the table's sRGB word (0x%x)", vf_srgb_word);
   struct mm_dispatch ds = d;
   ds.textures[0] = srgb;
   CHECK(vf_dispatch_matches(f, dev, &ds, srgb_twin, true) && vf_srgb_word == 0x1,
         "an sRGB texture written: Gallium's records for an RGBA8Unorm image of its memory, bit 0 of the table's sRGB "
         "word (0x%x): %s", vf_srgb_word, mm_last_error());
   mm_image_mutation = 3;
   CHECK(!mm_pass_dispatch(pass, &ds) && strstr(mm_last_error(), "linear colour format"),
         "twin: without the linear twin an sRGB texture is refused, as before 14 December: %s", mm_last_error());
   mm_image_mutation = 0;
   /* the switch turned off under a kernel that was made with it on: the dispatch refuses, and so does a second
    * compile of the same function (what a disk cache would hand back) */
   vf_switch(false);
   CHECK(!mm_pass_dispatch(pass, &d) && strstr(mm_last_error(), "MM_VISIBLE"),
         "off: a dispatch of a kernel that writes a texture is refused: %s", mm_last_error());
   CHECK(!vf_kernel(dev, mm_stitch_cs_bc, mm_stitch_cs_bc_size, "mm_stitch_cs") &&
            strstr(mm_last_error(), "texture writes"),
         "off: the same function does not compile again: %s", mm_last_error());
   vf_switch(true);
   mm_pass_destroy(pass);

images:
   mm_sampler_destroy(smp);
   mm_image_destroy(out);
   mm_image_destroy(in);
   mm_image_destroy(outf);
   mm_image_destroy(srgb);
   mm_image_destroy(srgb_twin);
   mm_image_destroy(ml);
   g->ops->bo_free(g->impl, &mem);
   g->ops->bo_free(g->impl, &cbuf);
out:
   mm_kernel_destroy(k);
   mm_kernel_destroy(ku);
   mm_air_function_destroy(vfn);
   mm_air_library_destroy(vlib);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

static NmbComputePipeline *
vf_pipeline(NmbDevice *dev, const uint8_t *bc, size_t size, const char *name)
{
   NmbLibrary *l = mmd_library_new(dev, bc, size, true);
   NmbFunction *fn = l ? mmd_function_new(l, name) : NULL;
   NmbComputePipeline *cp = fn ? mmd_compute_pipeline_new(dev, fn) : NULL;
   mmd_function_release(fn);
   mmd_library_release(l);
   return cp;
}

static void
test_visible_abi(void)
{
   vf_switch(false);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   mm_set_refusal_hook(vf_on_refusal);
   vf_refusal.calls = 0;

   CHECK(!mmd_library_new(dev, mm_visible_fn_bc, mm_visible_fn_bc_size, true) && vf_refusal.calls == 1 &&
            strstr(vf_refusal.reason, "air.visible"),
         "off: a library of a visible function is refused by name: %s", vf_refusal.reason);
   CHECK(!vf_pipeline(dev, mm_stitch_cs_bc, mm_stitch_cs_bc_size, "mm_stitch_cs") && vf_refusal.calls == 2 &&
            !strcmp(vf_refusal.call, "compute_pipeline_new") && strstr(vf_refusal.reason, "texture writes"),
         "off: the stitched kernel's pipeline is refused by name: %s", vf_refusal.reason);

   vf_switch(true);
   NmbLibrary *vl = mmd_library_new(dev, mm_visible_fn_bc, mm_visible_fn_bc_size, true);
   CHECK(vl && mmd_library_function_count(vl) == 1, "on: a library of one visible function lists it: %s",
         mmd_last_error());
   NmbFunction *vf = vl ? mmd_function_new(vl, "mm_visible_fn") : NULL;
   CHECK(vf && mmd_function_type(vf) == 5 && vf_refusal.calls == 2,
         "on: the visible function is made, functionType 5: %s", mmd_last_error());
   CHECK(vf && !mmd_compute_pipeline_new(dev, vf) && vf_refusal.calls == 3 && strstr(vf_refusal.reason, "not a kernel"),
         "on: a compute pipeline of a visible function is refused by name: %s", vf_refusal.reason);
   NmbLibrary *fl = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tri_fs") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vf;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   const unsigned before_rp = vf_refusal.calls;
   CHECK(vf && fs && !mmd_render_pipeline_new(dev, rpd) && vf_refusal.calls == before_rp + 1 &&
            strstr(vf_refusal.reason, "library functions in a render pipeline"),
         "on: a render pipeline whose vertex function is a visible function is refused by name: %s",
         vf_refusal.reason);
   free(rpd);

   NmbComputePipeline *cp = vf_pipeline(dev, mm_stitch_cs_bc, mm_stitch_cs_bc_size, "mm_stitch_cs");
   CHECK(cp, "on: the stitched kernel's pipeline: %s", mmd_last_error());
   NmbQueue *q = mmd_queue_new(dev);
   NmbBuffer *u = mmd_buffer_new(dev, 64, 0, NULL);
   struct NmbTextureDescriptor td = {.type = 2, .format = 70, .width = 8, .height = 8, .levels = 1, .samples = 1,
                                     .usage = 3 /* ShaderRead | ShaderWrite */};
   NmbTexture *out = mmd_texture_new(dev, &td), *in = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   const uint64_t t88[3] = {8, 8, 1}, l44[3] = {4, 4, 1};
   if (cp && q && u && out && in && smp) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_compute_encoder_new(cb);
      const unsigned before = vf_refusal.calls;
      CHECK(e && mmd_compute_set_pipeline(e, cp) && mmd_encoder_set_buffer(e, 0, u, 0, 0) &&
               mmd_encoder_set_texture(e, 0, in, 1) && mmd_encoder_set_sampler(e, 0, smp, 0) &&
               !mmd_compute_dispatch(e, t88, l44, true) && vf_refusal.calls == before &&
               strstr(mmd_last_error(), "writes texture 0"),
            "a dispatch whose written texture is not bound fails by name (the caller's error, no refusal): %s",
            mmd_last_error());
      CHECK(mmd_encoder_set_texture(e, 0, out, 0) && mmd_compute_dispatch(e, t88, l44, true) && mmd_encoder_end(e),
            "the stitched kernel over 8x8, its texture bound: %s", mmd_last_error());
      const unsigned subs = f->nr_submits;
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
               mmd_command_buffer_status(cb) == 4,
            "the command buffer completes: %s", mmd_last_error());
      for (unsigned i = subs; i < f->nr_submits; i++) {
         char *text = NULL;
         CHECK(f->submits[i].vtc_jc && mm_test_decode(f, f->submits[i].vtc_jc, &text),
               "submission %u: pandecode clean:\n%s", i, text ? text : "");
         free(text);
      }
      CHECK(f->nr_submits == subs + 1, "one compute pass, one submission");
      mmd_command_buffer_release(cb);
   }
   mmd_sampler_release(smp);
   mmd_texture_release(out);
   mmd_texture_release(in);
   mmd_buffer_release(u);
   mmd_queue_release(q);
   mmd_compute_pipeline_release(cp);
   mmd_function_release(fs);
   mmd_library_release(fl);
   mmd_function_release(vf);
   mmd_library_release(vl);
   mm_set_refusal_hook(NULL);
   mmd_device_release(dev);
}

/* A written texture's size (get_width/get_height of an access::write texture: NIR's image_size), as AegirPoster's
 * compute_convert_xrsrgb_to_p3 asks it: the same driver-table entry a sampled texture's size query reads
 * (MM_KT_TEXTURES), filled by the dispatch for the texture bound there. Twin: another image's entry is not this one's. */
static bool
vf_size_entry(struct mm_fake_gpu *f, struct mm_device *dev, const struct mm_dispatch *d, uint32_t entry[4])
{
   struct mm_pass *pass = mm_compute_begin(dev);
   uint64_t vtc = 0, frag = 1;
   struct mm_dispatch_report r;
   bool ok = pass && mm_pass_dispatch(pass, d) && mm_pass_end(pass, &vtc, &frag) && mm_pass_dispatch_report(pass, 0, &r);
   const uint32_t *table = ok && r.table ? vf_cpu(f, r.table, MM_KT_BYTES) : NULL;
   if (table)
      memcpy(entry, table + MM_KT_TEXTURES / 4, 16);
   mm_pass_destroy(pass);
   return table != NULL;
}

static void
test_visible_sizes(void)
{
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = mm_device_new(&f->gpu);
   struct mm_gpu *g = &f->gpu;
   vf_switch(true);
   struct mm_kernel *k = vf_kernel(dev, mm_texsz_cs_bc, mm_texsz_cs_bc_size, "mm_texsz_cs");
   CHECK(k && k->texture_sizes == 0x1 && k->table_ubo >= 0,
         "a kernel asking its written texture's width and height compiles, texture 0's size from the driver's table "
         "(before: \"an operation on a written texture other than a write or a read\"): %s", mm_last_error());
   struct mm_bo mem;
   CHECK(g->ops->bo_new(g->impl, 65536, false, "tex", &mem), "memory");
   struct mm_image *out = mm_image_new(dev, 123 /* RGBA32Uint */, 8, 4, mem.gpu, 128);
   struct mm_image *other = mm_image_new(dev, 123, 16, 2, mem.gpu + 8192, 256);
   CHECK(out && other, "two RGBA32Uint images: %s", mm_last_error());
   if (k && out && other) {
      struct mm_dispatch d = {.kernel = k, .groups = {2, 1, 1}, .group_size = {4, 4, 1}, .written = 0x1};
      d.textures[0] = out;
      d.texture_count = MM_MAX_TEXTURES;
      uint32_t e[4] = {0}, o[4] = {0};
      CHECK(vf_size_entry(f, dev, &d, e) && e[0] == 8 && e[1] == 4 && e[3] == 1,
            "the dispatch fills texture 0's entry: %ux%u, %u levels: %s", e[0], e[1], e[3], mm_last_error());
      struct mm_dispatch d2 = d;
      d2.textures[0] = other;
      CHECK(vf_size_entry(f, dev, &d2, o) && o[0] == 16 && o[1] == 2, "and another image's: %ux%u", o[0], o[1]);
      CHECK(memcmp(e, o, sizeof(e)), "twin: another image's entry is not this one's");
      struct mm_pass *pass = mm_compute_begin(dev);
      struct mm_dispatch bad = d;
      bad.textures[0] = NULL;
      CHECK(pass && !mm_pass_dispatch(pass, &bad), "texture 0 unbound: refused: %s", mm_last_error());
      mm_pass_destroy(pass);
   }
   /* the switch off: refused for its texture write, as before */
   vf_switch(false);
   CHECK(!vf_kernel(dev, mm_texsz_cs_bc, mm_texsz_cs_bc_size, "mm_texsz_cs") && strstr(mm_last_error(), "MM_VISIBLE"),
         "off: refused, the switch named: %s", mm_last_error());
   vf_switch(true);
   mm_image_destroy(out);
   mm_image_destroy(other);
   g->ops->bo_free(g->impl, &mem);
   mm_kernel_destroy(k);
   mm_device_destroy(dev);
   mm_fake_gpu_destroy(f);
}

/* A linked function the shader calls by a name that is not its own (MTLFunctionDescriptor.specializedName), with a
 * function constant and a static initializer of its own and a local struct of a texture and points filled in a loop;
 * and the shader hands it to a function of its module, which calls its argument. RenderBox's custom effects are all of
 * these (iOS 27's icons: every one was refused, and the icons came out without the layers they draw). */
static void
test_visible_linked_as(void)
{
   vf_switch(true);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "linked as: device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_fnarg_fs_bc, mm_fnarg_fs_bc_size, true);
   NmbLibrary *xl = mmd_library_new(dev, mm_custom_fn_bc, mm_custom_fn_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_fnarg_fs") : NULL;
   const uint32_t seven = 7, zero = 0;
   const struct NmbConstant k7 = {.index = 1, .type = 33 /* MTLDataTypeUInt */, .bytes = &seven, .length = 4};
   const struct NmbConstant k0 = {.index = 1, .type = 33, .bytes = &zero, .length = 4};
   NmbFunction *own = xl ? mmd_function_new_with_descriptor(xl, "mm_custom_fn", NULL, 0, &k0, 1, true) : NULL;
   NmbFunction *as0 = xl ? mmd_function_new_with_descriptor(xl, "mm_custom_fn", "custom_fn", 0, &k0, 1, true) : NULL;
   NmbFunction *as7 = xl ? mmd_function_new_with_descriptor(xl, "mm_custom_fn", "custom_fn", 0, &k7, 1, true) : NULL;
   NmbFunction *bare = xl ? mmd_function_new_with_descriptor(xl, "mm_custom_fn", "custom_fn", 0, NULL, 0, false) : NULL;
   CHECK(vs && fs && own && as0 && as7 && bare, "linked as: the functions: %s", mmd_last_error());
   if (vs && fs && own && as0 && as7 && bare) {
      struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
      rpd->vertex = vs;
      rpd->fragment = fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
      rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
      rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
      NmbFunction *linked[1] = {own};
      rpd->fragment_linked.functions = linked;
      rpd->fragment_linked.function_count = 1;
      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "custom_fn, which is not one"),
            "linked as: under its own name: refused, the name called said: %s", mmd_last_error());
      linked[0] = bare;
      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "'variant'"),
            "linked as: without its required constant: refused, the constant named: %s", mmd_last_error());
      unsigned long size[2] = {0, 0};
      for (unsigned i = 0; i < 2; i++) {
         linked[0] = i ? as7 : as0;
         NmbRenderPipeline *rp = mmd_render_pipeline_new(dev, rpd);
         CHECK(rp, "linked as: custom_fn with variant %u: the pipeline compiles: %s", i ? 7 : 0, mmd_last_error());
         size[i] = rp ? mm_test_fragment_code_size(rp) : 0;
         mmd_render_pipeline_release(rp);
      }
      /* variant 7 samples at a point of the buffer, 0 at one made of the varying: not one binary for both */
      CHECK(size[0] && size[1] && size[0] != size[1], "linked as: the constant is the function's own: %lu and %lu bytes",
            size[0], size[1]);
      free(rpd);
   }
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_function_release(own);
   mmd_function_release(as0);
   mmd_function_release(as7);
   mmd_function_release(bare);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_library_release(xl);
   mmd_device_release(dev);
}

/* A render pipeline's linked functions: mm_linked_fs calls mm_visible_fn by name, and the pipeline whose
 * fragmentLinkedFunctions hold it compiles with its body inlined; without it, with a fragment function in its place,
 * or with the switch off, the pipeline is refused by name. */
static void
test_visible_linked(void)
{
   vf_switch(true);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "linked: device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_linked_fs_bc, mm_linked_fs_bc_size, true);
   NmbLibrary *xl = mmd_library_new(dev, mm_visible_fn_bc, mm_visible_fn_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_linked_fs") : NULL;
   NmbFunction *vf = xl ? mmd_function_new(xl, "mm_visible_fn") : NULL;
   CHECK(vs && fs && vf, "linked: the functions: %s", mmd_last_error());
   if (vs && fs && vf) {
      struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
      rpd->vertex = vs;
      rpd->fragment = fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
      rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
      rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};

      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "mm_visible_fn") &&
               strstr(mmd_last_error(), "0 linked functions"),
            "linked: none linked: refused, the function named: %s", mmd_last_error());

      NmbFunction *const own[1] = {fs};
      rpd->fragment_linked.functions = own;
      rpd->fragment_linked.function_count = 1;
      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "not a visible function"),
            "linked: a fragment function linked: refused: %s", mmd_last_error());

      NmbFunction *const linked[1] = {vf};
      rpd->fragment_linked.functions = linked;
      NmbRenderPipeline *rp = mmd_render_pipeline_new(dev, rpd);
      CHECK(rp, "linked: mm_visible_fn linked: the pipeline compiles: %s", mmd_last_error());
      mmd_render_pipeline_release(rp);

      rpd->fragment_linked.functions = NULL;
      rpd->fragment_linked.function_count = 0;
      rpd->fragment_linked.private_functions = linked;
      rpd->fragment_linked.private_function_count = 1;
      rp = mmd_render_pipeline_new(dev, rpd);
      CHECK(rp, "linked: as a private function: the pipeline compiles: %s", mmd_last_error());
      mmd_render_pipeline_release(rp);

      vf_switch(false);
      CHECK(!mmd_render_pipeline_new(dev, rpd) && strstr(mmd_last_error(), "MM_VISIBLE"),
            "linked: off: refused, the switch named: %s", mmd_last_error());
      vf_switch(true);
      free(rpd);
   }
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_function_release(vf);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_library_release(xl);
   mmd_device_release(dev);
}

/* A tile shader (an imageblock argument): the function is held -- cameracaptured asks for VCPRender at launch and
 * makes nothing of it unless the camera runs -- and the pipeline is refused by name. */
static void
test_visible_tile(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "tile: device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbLibrary *lib = mmd_library_new(dev, mm_tile_cs_bc, mm_tile_cs_bc_size, true);
   NmbFunction *fn = lib ? mmd_function_new(lib, "mm_tile_cs") : NULL;
   CHECK(fn, "tile: the tile shader is a function: %s", mmd_last_error());
   NmbComputePipeline *cp = fn ? mmd_compute_pipeline_new(dev, fn) : NULL;
   CHECK(fn && !cp && strstr(mmd_last_error(), "imageblock"), "tile: its pipeline is refused by name: %s",
         mmd_last_error());
   mmd_compute_pipeline_release(cp);
   mmd_function_release(fn);
   mmd_library_release(lib);
   mmd_device_release(dev);
}

void
mm_test_visible(void)
{
   const char *was = getenv("MM_VISIBLE");
   char keep[16] = "";
   if (was)
      snprintf(keep, sizeof(keep), "%s", was);
   test_visible_driver();
   test_srgb_lowering();
   test_visible_sizes();
   test_visible_abi();
   test_visible_linked();
   test_visible_linked_as();
   test_visible_tile();
   if (was)
      setenv("MM_VISIBLE", keep, 1);
   else
      unsetenv("MM_VISIBLE");
   mm_switches_reread();
}
