/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Host sweep tool for AIR -> NIR -> Mali-G72 (Bifrost v6) compilation.
 * Accepts .metallib archives (e.g. QuartzCore default.metallib passed at
 * run time, never committed) or assembled .bc bitcode modules.
 */

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nir_air.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

/* Mali-G72 (Galaxy S9 Exynos 9810): Bifrost arch 6.2, product 1 */
#define MALI_G72_GPU_ID 0x62010000ull

/* How far the current function got, written by the child before each phase and read by the parent when the child
 * dies, so a crash is attributed to the phase it happened in (MAP_SHARED, set up before the first fork). */
enum sweep_phase {
   PHASE_TRANSLATE,  /* air_to_nir */
   PHASE_VALIDATE,   /* nir_validate_shader on the front end's output */
   PHASE_LOWER,      /* air_lower_panfrost_nir + validation */
   PHASE_COMPILE,    /* pan_preprocess_nir .. pan_shader_compile */
   PHASE_COUNT,
};
static const char *const phase_name[PHASE_COUNT] = {"translate", "validate", "lower", "compile"};
static volatile int *sweep_phase;

static void
set_phase(enum sweep_phase p)
{
   if (sweep_phase)
      *sweep_phase = p;
}

enum sweep_rc {
   SWEEP_OK = 0,
   SWEEP_REFUSED = 10,
   SWEEP_SKIP_LIB = 11,
};

static void *
slurp(const char *path, size_t *out_size)
{
   FILE *fp = fopen(path, "rb");
   if (!fp)
      return NULL;
   if (fseek(fp, 0, SEEK_END) != 0) {
      fclose(fp);
      return NULL;
   }
   long len = ftell(fp);
   if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
      fclose(fp);
      return NULL;
   }
   void *buf = malloc((size_t)len);
   if (!buf || fread(buf, 1, (size_t)len, fp) != (size_t)len) {
      free(buf);
      fclose(fp);
      return NULL;
   }
   fclose(fp);
   *out_size = (size_t)len;
   return buf;
}

static bool
lower_pan_sysvals(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   unsigned *fau_off = data;
   unsigned offset;

   switch (intr->intrinsic) {
   case nir_intrinsic_load_viewport_scale:
      offset = 0;
      break;
   case nir_intrinsic_load_viewport_offset:
      offset = 16;
      break;
   case nir_intrinsic_load_ssbo_address:
   case nir_intrinsic_load_num_workgroups:
   case nir_intrinsic_load_raw_vertex_offset_pan:
   case nir_intrinsic_load_noperspective_varyings_pan:
   case nir_intrinsic_load_rt_conversion_pan:
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_instance:
   case nir_intrinsic_load_workgroup_size:
   case nir_intrinsic_get_ssbo_size:
   case nir_intrinsic_load_sample_positions_pan:
   case nir_intrinsic_load_work_dim:
   case nir_intrinsic_load_base_workgroup_id:
      offset = *fau_off;
      *fau_off += 16;
      break;
   default:
      return false;
   }

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *val = nir_load_push_constant(b, intr->def.num_components,
                                         intr->def.bit_size,
                                         nir_imm_int(b, offset));
   nir_def_replace(&intr->def, val);
   return true;
}

static bool
lower_v6_tex_size(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;

   /* Bifrost v6 has no instruction for a texture's size, level count or sample count: a driver passes them as
    * sysvals (gallium's PAN_SYSVAL_TEXTURE_SIZE). Here each becomes its own push constant. */
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->op != nir_texop_txs && tex->op != nir_texop_query_levels && tex->op != nir_texop_texture_samples)
      return false;

   unsigned *fau_off = data;
   unsigned offset = *fau_off;
   *fau_off += 16;

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *val = nir_load_push_constant(b, tex->def.num_components,
                                         tex->def.bit_size,
                                         nir_imm_int(b, offset));
   nir_def_replace(&tex->def, val);
   return true;
}

static int
compile_module(const char *name, const void *bc, size_t size,
               const char *entry, bool validate_only)
{
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_constant_value *fc = NULL;
   unsigned num_fc = air_module_function_constants(ctx, bc, size, &fc);
   struct air_to_nir_options air_opts = {
      .constants = fc,
      .num_constants = num_fc,
   };
   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);

   struct air_shader_info ainfo;
   set_phase(PHASE_TRANSLATE);
   nir_shader *nir = air_to_nir(ctx, bc, size, entry, &air_opts, nir_opts,
                                &ainfo, &err);
   if (!nir) {
      printf("REFUSED %s stage=unknown reason=\"%s\"\n",
             name, err ? err : "unknown");
      ralloc_free(ctx);
      return SWEEP_REFUSED;
   }

   set_phase(PHASE_VALIDATE);
   nir_validate_shader(nir, "after air_to_nir");

   if (nir->info.stage == MESA_SHADER_NONE) {
      printf("SKIP_LIB %s stage=none\n", name);
      ralloc_free(ctx);
      return SWEEP_SKIP_LIB;
   }

   if (nir->info.stage == MESA_SHADER_COMPUTE && nir->info.workgroup_size_variable) {
      /* Fixed workgroup size needed by bifrost_nir's subgroup lowering. */
      nir->info.workgroup_size[0] = 1;
      nir->info.workgroup_size[1] = 1;
      nir->info.workgroup_size[2] = 1;
      nir->info.workgroup_size_variable = false;
   }

   set_phase(PHASE_LOWER);
   air_lower_panfrost_nir(nir);
   air_lower_constant_data_to_ubo(nir, &ainfo);

   nir_validate_shader(nir, "after air_lower_panfrost_nir");
   if (getenv("AIR_SWEEP_PRINT"))
      nir_print_shader(nir, stdout);

   if (validate_only) {
      printf("VALID %s stage=%s\n", name, mesa_shader_stage_name(nir->info.stage));
      ralloc_free(ctx);
      return SWEEP_OK;
   }

   set_phase(PHASE_COMPILE);
   struct pan_compile_inputs inputs = {
      .gpu_id = MALI_G72_GPU_ID,
      .no_idvs = true,
   };

   pan_preprocess_nir(nir, inputs.gpu_id);

   struct pan_varying_layout layout;
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      memset(&layout, 0, sizeof(layout));
      pan_varying_collect_formats(&layout, nir, inputs.gpu_id, false, false);
      pan_build_varying_layout_compact(&layout, nir, inputs.gpu_id);
      inputs.varying_layout = &layout;
   }

   struct pan_shader_info pinfo;
   pan_postprocess_nir(nir, &inputs, &pinfo);
   if (air_nir_compute_reads_stage_in(nir)) {
      printf("REFUSED %s stage=%s reason=\"a kernel's [[stage_in]] (a compute stage input layout, which the dispatch "
             "does not fetch)\"\n", name, mesa_shader_stage_name(nir->info.stage));
      ralloc_free(ctx);
      return SWEEP_REFUSED;
   }

   unsigned fau_off = 32;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_pan_sysvals,
            nir_metadata_control_flow, &fau_off);
   NIR_PASS(_, nir, nir_shader_instructions_pass, lower_v6_tex_size,
            nir_metadata_control_flow, &fau_off);
   inputs.fau.reserved = MAX2(inputs.fau.reserved, (fau_off / 4 + 1) & ~1u);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   pan_shader_compile(nir, &inputs, &binary, &pinfo);

   printf("OK %s stage=%s instrs=%u tuples=%u clauses=%u code_bytes=%u regs=%u\n",
          name, mesa_shader_stage_name(nir->info.stage),
          pinfo.stats.bifrost.instrs, pinfo.stats.bifrost.tuples,
          pinfo.stats.bifrost.clauses, binary.size,
          pinfo.stats.bifrost.registers_used);

   util_dynarray_fini(&binary);
   ralloc_free(ctx);
   return SWEEP_OK;
}

static int
run_isolated(const char *name, const void *bc, size_t size,
             const char *entry, bool validate_only, int *phase_out)
{
   int err[2];
   fflush(NULL);
   if (getenv("AIR_SWEEP_NOFORK")) /* debugging: one function in this process, its whole stderr shown */
      return compile_module(name, bc, size, entry, validate_only);
   if (pipe(err) != 0)
      return compile_module(name, bc, size, entry, validate_only);
   *sweep_phase = PHASE_TRANSLATE;
   pid_t pid = fork();
   if (pid < 0) {
      close(err[0]);
      close(err[1]);
      return compile_module(name, bc, size, entry, validate_only);
   }
   if (pid == 0) {
      close(err[0]);
      dup2(err[1], STDERR_FILENO);
      int r = compile_module(name, bc, size, entry, validate_only);
      fflush(NULL);
      _exit(r);
   }
   close(err[1]);
   /* The child's last line on stderr is the assertion or validation message that killed it. */
   char buf[4096], last[256] = "";
   size_t have = 0;
   ssize_t n;
   while ((n = read(err[0], buf + have, sizeof(buf) - 1 - have)) > 0) {
      have += (size_t)n;
      buf[have] = 0;
      char *nl;
      while ((nl = strchr(buf, '\n'))) {
         *nl = 0;
         if (buf[0])
            snprintf(last, sizeof(last), "%s", buf);
         memmove(buf, nl + 1, have - (size_t)(nl + 1 - buf) + 1);
         have -= (size_t)(nl + 1 - buf);
      }
      if (have == sizeof(buf) - 1)
         have = 0;
   }
   if (have && buf[0])
      snprintf(last, sizeof(last), "%s", buf);
   close(err[0]);
   int status = 0;
   if (waitpid(pid, &status, 0) < 0)
      return 2;
   *phase_out = *sweep_phase;
   if (WIFEXITED(status))
      return WEXITSTATUS(status);
   if (WIFSIGNALED(status)) {
      for (char *q = last; *q; q++)
         if (*q == '"')
            *q = '\'';
      printf("ASSERT %s phase=%s signal=%d (%s) msg=\"%s\"\n", name, phase_name[*sweep_phase],
             WTERMSIG(status), strsignal(WTERMSIG(status)), last);
      return 3;
   }
   return 2;
}

struct stats {
   unsigned ok, refused, skipped, asserted;
   unsigned died_in[PHASE_COUNT];
};

static void
tally(struct stats *st, int rc, int phase)
{
   if (rc == SWEEP_OK)
      st->ok++;
   else if (rc == SWEEP_REFUSED)
      st->refused++;
   else if (rc == SWEEP_SKIP_LIB)
      st->skipped++;
   else {
      st->asserted++;
      if (phase >= 0 && phase < PHASE_COUNT)
         st->died_in[phase]++;
   }
}

int
main(int argc, char **argv)
{
   bool validate_only = false;
   bool strict = false;
   const char *only_func = NULL;
   int first_path = -1;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--validate-only")) {
         validate_only = true;
      } else if (!strcmp(argv[i], "--strict")) {
         strict = true;
      } else if (!strcmp(argv[i], "--func") && i + 1 < argc) {
         only_func = argv[++i];
      } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
         printf("usage: %s [--validate-only] [--strict] [--func NAME] FILE.{bc,metallib}...\n",
                argv[0]);
         return 0;
      } else {
         first_path = i;
         break;
      }
   }

   if (first_path < 0) {
      fprintf(stderr, "air_bifrost_sweep: missing input .bc or .metallib path\n");
      return 2;
   }

   sweep_phase = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sweep_phase == MAP_FAILED) {
      fprintf(stderr, "air_bifrost_sweep: mmap: %s\n", strerror(errno));
      return 2;
   }
   glsl_type_singleton_init_or_ref();
   const struct pan_model *m = pan_get_model(MALI_G72_GPU_ID, 0);
   if (!m || pan_arch(MALI_G72_GPU_ID) != 6) {
      fprintf(stderr, "air_bifrost_sweep: Mali-G72 model lookup failed\n");
      return 2;
   }

   struct stats st = { 0 };
   for (int a = first_path; a < argc; a++) {
      const char *path = argv[a];
      size_t size = 0;
      void *raw = slurp(path, &size);
      if (!raw) {
         fprintf(stderr, "air_bifrost_sweep: %s: %s\n", path, strerror(errno));
         free(raw);
         return 2;
      }

      static const uint8_t fat[4] = {0xca, 0xfe, 0xba, 0xbe};
      if (size >= 4 && (memcmp(raw, "MTLB", 4) == 0 || memcmp(raw, fat, 4) == 0)) {
         void *mctx = ralloc_context(NULL);
         struct air_metallib ml;
         const char *merr = NULL;
         if (!air_metallib_parse(mctx, raw, size, &ml, &merr)) {
            fprintf(stderr, "air_bifrost_sweep: %s: %s\n",
                    path, merr ? merr : "metallib parse failed");
            ralloc_free(mctx);
            free(raw);
            return 2;
         }
         for (unsigned i = 0; i < ml.num_functions; i++) {
            const struct air_metallib_function *f = &ml.functions[i];
            if (only_func && (!f->name || strcmp(f->name, only_func) != 0))
               continue;
            const char *fname = f->name ? f->name : "?";
            int phase = -1;
            int rc = run_isolated(fname, f->bitcode, f->bitcode_size, NULL, validate_only, &phase);
            tally(&st, rc, phase);
         }
         ralloc_free(mctx);
      } else {
         int phase = -1;
         int rc = run_isolated(path, raw, size, only_func, validate_only, &phase);
         tally(&st, rc, phase);
      }
      free(raw);
   }

   /* translated: air_to_nir gave a shader; validated: it passed nir_validate_shader before and after the panfrost
    * lowering; compiled: Bifrost code came out. A crash is counted in the phase it happened in. */
   unsigned total = st.ok + st.refused + st.asserted;
   unsigned translated = total - st.refused - st.died_in[PHASE_TRANSLATE];
   unsigned validated = translated - st.died_in[PHASE_VALIDATE] - st.died_in[PHASE_LOWER];
   printf("SWEEP_SUMMARY ok=%u refused=%u skipped_lib=%u asserted=%u gpu=%s\n",
          st.ok, st.refused, st.skipped, st.asserted, m->name);
   printf("SWEEP_PHASES functions=%u translated=%u validated=%u compiled=%u (died in translate=%u validate=%u "
          "lower=%u compile=%u)\n", total, translated, validated, st.ok, st.died_in[PHASE_TRANSLATE],
          st.died_in[PHASE_VALIDATE], st.died_in[PHASE_LOWER], st.died_in[PHASE_COMPILE]);

   glsl_type_singleton_decref();
   if (strict && (st.refused > 0 || st.asserted > 0))
      return 1;
   return 0;
}
