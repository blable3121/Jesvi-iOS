/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Host test: arguments and outputs under [[function_constant]] predicates
 * (tools/air/fc_iface_fs.ll), specialised as a pipeline does it, with the
 * constant left out and with it supplied. The predicates are bytes an
 * air.static_init stores -- one through a phi after a branch on
 * air.is_function_constant_defined, as QuartzCore's GL uber shaders decide
 * theirs -- and what is checked is which inputs and outputs the shader has.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir_air.h"

#include "compiler/nir/nir.h"
#include "panfrost/compiler/pan_compiler.h"
#include "util/ralloc.h"

static void *
slurp(const char *path, size_t *out_size)
{
   FILE *fp = fopen(path, "rb");
   assert(fp);
   assert(fseek(fp, 0, SEEK_END) == 0);
   long len = ftell(fp);
   assert(len > 0);
   assert(fseek(fp, 0, SEEK_SET) == 0);
   void *buf = malloc((size_t)len);
   assert(buf && fread(buf, 1, (size_t)len, fp) == (size_t)len);
   fclose(fp);
   *out_size = (size_t)len;
   return buf;
}

/* the interface variable names, "in:" or "out:" before each, space-separated */
static void
names(nir_shader *nir, char *buf, size_t len)
{
   buf[0] = 0;
   nir_foreach_variable_with_modes(var, nir, nir_var_shader_in | nir_var_shader_out) {
      size_t n = strlen(buf);
      snprintf(buf + n, len - n, "%s:%s ", var->data.mode == nir_var_shader_in ? "in" : "out",
               var->name ? var->name : "?");
   }
}

static int fails;

/* the render target a framebuffer fetch reads (load_output with fb_fetch_output), or -1 */
static int
fetched_target(nir_shader *nir)
{
   int rt = -1;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_output)
               continue;
            nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
            if (sem.fb_fetch_output)
               rt = (int)sem.location - FRAG_RESULT_DATA0;
         }
      }
   }
   return rt;
}

static void
expect_rt(const char *what, int have, int want)
{
   if (have != want) {
      printf("air_fcif_test: FAIL %s: fetches render target %d, expected %d\n", what, have, want);
      fails++;
   }
}

static void
expect(const char *what, const char *have, const char *want)
{
   if (strcmp(have, want)) {
      printf("air_fcif_test: FAIL %s: interface \"%s\", expected \"%s\"\n", what, have, want);
      fails++;
   }
}

int
main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s fc_iface_fs.bc\n", argv[0]);
      return 2;
   }
   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   size_t size = 0;
   void *bc = slurp(argv[1], &size);
   const nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);
   struct air_shader_info info;
   const char *err = NULL;
   char have[512];

   /* cfg not supplied: is_function_constant_defined is false, the value 0 */
   nir_shader *nir = air_to_nir_specialized(ctx, bc, size, NULL, NULL, opts, &info, NULL, 0, &err);
   if (!nir) {
      printf("air_fcif_test: FAIL without cfg: %s\n", err ? err : "?");
      return 1;
   }
   names(nir, have, sizeof(have));
   expect("without cfg", have, "out:base out:copy ");

   /* cfg = 3: pred0 (bit 0) holds, pred1 (bit 0 clear) does not, pred2 (defined, bit 1) holds */
   struct air_function_constant_value v = { .index = 0, .type = 33 /* MTLDataTypeUInt */ };
   const uint32_t three = 3;
   memcpy(v.bytes, &three, sizeof(three));
   nir = air_to_nir_specialized(ctx, bc, size, NULL, NULL, opts, &info, &v, 1, &err);
   if (!nir) {
      printf("air_fcif_test: FAIL with cfg=3: %s\n", err ? err : "?");
      return 1;
   }
   names(nir, have, sizeof(have));
   expect("with cfg=3", have, "out:base out:tinted out:given in:tint ");
   /* dest's [[color(expr)]] index is (cfg >> 1) & 1 */
   expect_rt("with cfg=3", fetched_target(nir), 1);

   const uint32_t one = 1;
   memcpy(v.bytes, &one, sizeof(one));
   nir = air_to_nir_specialized(ctx, bc, size, NULL, NULL, opts, &info, &v, 1, &err);
   if (!nir) {
      printf("air_fcif_test: FAIL with cfg=1: %s\n", err ? err : "?");
      return 1;
   }
   expect_rt("with cfg=1", fetched_target(nir), 0);

   if (fails)
      return 1;
   printf("air_fcif_test: all checks passed (function-constant interface, absent and supplied; computed render-target index)\n");
   ralloc_free(ctx);
   return 0;
}
