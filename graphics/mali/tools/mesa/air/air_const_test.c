/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Host unit test for AIR shader constant_data (nir->constant_data) lowering
 * to a dedicated Panfrost UBO binding and metadata reporting.
 */

#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir_air.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "panfrost/compiler/pan_compiler.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define MALI_G72_GPU_ID 0x62010000ull

static uint8_t *
slurp(const char *path, size_t *out_size)
{
   FILE *fp = fopen(path, "rb");
   assert(fp != NULL);
   assert(fseek(fp, 0, SEEK_END) == 0);
   long len = ftell(fp);
   assert(len > 0);
   rewind(fp);
   uint8_t *buf = malloc((size_t)len);
   assert(buf != NULL);
   assert(fread(buf, 1, (size_t)len, fp) == (size_t)len);
   fclose(fp);
   *out_size = (size_t)len;
   return buf;
}

static unsigned
count_intrinsic(nir_shader *nir, nir_intrinsic_op op, int ubo_filter, bool *saw_dynamic_off)
{
   unsigned count = 0;
   if (saw_dynamic_off)
      *saw_dynamic_off = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != op)
               continue;
            if (ubo_filter >= 0) {
               if (!nir_src_is_const(intr->src[0]) ||
                   nir_src_as_uint(intr->src[0]) != (unsigned)ubo_filter)
                  continue;
            }
            if (op == nir_intrinsic_load_ubo && saw_dynamic_off && !nir_src_is_const(intr->src[1]))
               *saw_dynamic_off = true;
            count++;
         }
      }
   }
   return count;
}

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <const_table_dyn_fs.bc> <tri_hcolor_fs.bc>\n", argv[0]);
      return 2;
   }

   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);

   /* 1. Dynamic constant lookup table shader. */
   size_t bc_size = 0;
   uint8_t *bc = slurp(argv[1], &bc_size);
   const char *err = NULL;
   struct air_shader_info info;
   nir_shader *nir = air_to_nir(ctx, bc, bc_size, NULL, NULL, nir_opts, &info, &err);
   assert(nir != NULL && err == NULL);

   /* Expected payload: 4 x float4 (64 B) followed by 4 x float (16 B) = 80 B. */
   assert(info.constant_data != NULL);
   assert(info.constant_data_size == nir->constant_data_size);
   assert(info.constant_data_size == 80);
   assert(info.constant_data_ubo == -1);
   assert(memcmp(info.constant_data, nir->constant_data, info.constant_data_size) == 0);

   static const float expected_floats[20] = {
      1.0f, 2.0f, 3.0f, 4.0f,
      5.0f, 6.0f, 7.0f, 8.0f,
      2.5f, 3.5f, 4.5f, 5.5f,
      9.0f, 10.0f, 11.0f, 12.0f,
      1.25f, 2.5f, 3.75f, 5.0f,
   };
   assert(memcmp(info.constant_data, expected_floats, sizeof(expected_floats)) == 0);

   /* Before lowering: load_constant is present and remains after air_lower_panfrost_nir. */
   assert(count_intrinsic(nir, nir_intrinsic_load_constant, -1, NULL) == 2);
   air_lower_panfrost_nir(nir);
   assert(count_intrinsic(nir, nir_intrinsic_load_constant, -1, NULL) == 2);
   assert(nir->info.num_ubos == 1);

   /* Lower constant_data to UBO: gets binding 1 and updates info.constant_data_ubo. */
   int ubo = air_lower_constant_data_to_ubo(nir, &info);
   assert(ubo == 1);
   assert(info.constant_data_ubo == 1);
   /* a copy of nir's blob as lowering found it, never nir's own (nir is freed below) */
   assert(info.constant_data != nir->constant_data);
   assert(memcmp(info.constant_data, nir->constant_data, info.constant_data_size) == 0);
   assert(nir->info.num_ubos == 2);
   assert(count_intrinsic(nir, nir_intrinsic_load_constant, -1, NULL) == 0);
   bool dyn_off = false;
   assert(count_intrinsic(nir, nir_intrinsic_load_ubo, ubo, &dyn_off) == 2);
   assert(dyn_off);
   nir_validate_shader(nir, "const_table_dyn_fs");

   /* Compile through Mesa 26.2.6 Mali-G72 Bifrost v6 backend. */
   struct pan_compile_inputs inputs = {
      .gpu_id = MALI_G72_GPU_ID,
      .no_idvs = true,
   };
   pan_preprocess_nir(nir, inputs.gpu_id);
   struct pan_shader_info pinfo;
   pan_postprocess_nir(nir, &inputs, &pinfo);
   struct util_dynarray binary;
   util_dynarray_init(&binary, ctx);
   pan_shader_compile(nir, &inputs, &binary, &pinfo);
   assert(binary.size > 0);
   unsigned code_bytes = binary.size;

   /* Driver may free nir after compiling while keeping info.constant_data under ctx. */
   ralloc_free(nir);
   assert(memcmp(info.constant_data, expected_floats, sizeof(expected_floats)) == 0);

   /* 2. Shader without constant data: returns -1 and keeps constant_data_ubo == -1. */
   size_t nc_size = 0;
   uint8_t *nc_bc = slurp(argv[2], &nc_size);
   struct air_shader_info nc_info;
   nir_shader *nc_nir = air_to_nir(ctx, nc_bc, nc_size, NULL, NULL, nir_opts, &nc_info, &err);
   assert(nc_nir != NULL && err == NULL);
   assert(nc_info.constant_data == NULL);
   assert(nc_info.constant_data_size == 0);
   assert(nc_info.constant_data_ubo == -1);
   unsigned before_ubos = nc_nir->info.num_ubos;
   air_lower_panfrost_nir(nc_nir);
   assert(air_lower_constant_data_to_ubo(nc_nir, &nc_info) == -1);
   assert(nc_info.constant_data_ubo == -1);
   assert(nc_nir->info.num_ubos == before_ubos);
   assert(air_lower_constant_data_to_ubo(NULL, &nc_info) == -1);

   printf("air_const_test: all checks passed (const_bytes=%u ubo=%d code_bytes=%u)\n",
          info.constant_data_size, info.constant_data_ubo, code_bytes);

   free(bc);
   free(nc_bc);
   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return 0;
}
