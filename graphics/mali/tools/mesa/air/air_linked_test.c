/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * A pipeline's linked functions: linked_fs calls tint.MTL_VISIBLE_FN_REF, the declaration clang leaves for a call of
 * a [[visible]] function it does not see. Without the function linked the call is refused by name; with linked_tint
 * linked it is tint's body that runs -- a 16-bit multiply by the half4 at byte 8 of the constant buffer the caller
 * passed on -- and not a refusal, a stub or the caller's value handed back.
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

/* 16-bit multiplies, and loads of the constant buffer at byte 8 */
static void
count(nir_shader *nir, unsigned *fmul16, unsigned *load8)
{
   *fmul16 = *load8 = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_alu) {
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               if (alu->op == nir_op_fmul && alu->def.bit_size == 16)
                  (*fmul16)++;
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (intr->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(intr->src[1]) &&
                   nir_src_as_uint(intr->src[1]) == 8)
                  (*load8)++;
            }
         }
      }
   }
}

int
main(int argc, char **argv)
{
   if (argc != 4) {
      fprintf(stderr, "usage: %s linked_fs.bc linked_tint.bc linked_fc_fs.bc\n", argv[0]);
      return 2;
   }
   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   size_t size = 0, tsize = 0;
   void *bc = slurp(argv[1], &size);
   void *tint = slurp(argv[2], &tsize);
   const nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);
   struct air_shader_info info;
   const char *err = NULL;
   int fails = 0;

   struct air_to_nir_options o = {0};
   nir_shader *nir = air_to_nir(ctx, bc, size, "linked_fs", &o, opts, &info, &err);
   if (nir || !err || !strstr(err, "tint, which is not one of the pipeline's 0 linked functions")) {
      printf("air_linked_test: FAIL without the function: %s\n", nir ? "translated" : err ? err : "?");
      fails++;
   }

   const struct air_stitch_function other = {.name = "shade", .bitcode = tint, .size = tsize};
   o.linked_functions = &other;
   o.num_linked_functions = 1;
   err = NULL;
   nir = air_to_nir(ctx, bc, size, "linked_fs", &o, opts, &info, &err);
   if (nir || !err || !strstr(err, "not one of the pipeline's 1 linked functions")) {
      printf("air_linked_test: FAIL with another function linked: %s\n", nir ? "translated" : err ? err : "?");
      fails++;
   }

   const struct air_stitch_function fn = {.name = "tint", .bitcode = tint, .size = tsize};
   o.linked_functions = &fn;
   err = NULL;
   nir = air_to_nir(ctx, bc, size, "linked_fs", &o, opts, &info, &err);
   if (!nir) {
      printf("air_linked_test: FAIL with tint linked: %s\n", err ? err : "?");
      return 1;
   }
   unsigned fmul16, load8;
   count(nir, &fmul16, &load8);
   if (!fmul16 || !load8) {
      printf("air_linked_test: FAIL with tint linked: %u 16-bit multiplies, %u loads at byte 8 (tint's body is not "
             "there)\n", fmul16, load8);
      fails++;
   }

   /* linked_fc_fs: the call on a path the constant custom decides, nothing linked: translated with custom false (the
    * call is dead once specialised, as Metal links what specialisation leaves), refused with it true */
   size_t fsize = 0;
   void *fcbc = slurp(argv[3], &fsize);
   struct air_to_nir_options none = {0};
   for (unsigned on = 0; on < 2; on++) {
      struct air_function_constant_value v = {.index = 0, .type = 53 /* MTLDataTypeBool */, .bytes = {(uint8_t)on}};
      err = NULL;
      nir = air_to_nir_specialized(ctx, fcbc, fsize, "linked_fc_fs", &none, opts, &info, &v, 1, &err);
      bool marker = false;
      if (nir) nir_foreach_function_impl(impl, nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type == nir_instr_type_intrinsic &&
                   nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_debug_break)
                  marker = true;
            }
         }
      }
      if (!on && (!nir || marker)) {
         printf("air_linked_test: FAIL custom = 0, nothing linked: %s\n", nir ? "the marker is left" : err ? err : "?");
         fails++;
      }
      if (on && (nir || !err || !strstr(err, "tint, which is not one of the pipeline's 0 linked functions"))) {
         printf("air_linked_test: FAIL custom = 1, nothing linked: %s\n", nir ? "translated" : err ? err : "?");
         fails++;
      }
   }
   free(fcbc);

   if (fails)
      return 1;
   printf("air_linked_test: all checks passed (a linked visible function, refused unlinked, its body inlined; an "
          "unlinked call on a path the constants leave dead translated, on a live one refused)\n");
   ralloc_free(ctx);
   return 0;
}
