/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Host tests for Metal function constant specialisation (by-index, by-name,
 * scalar & vector types, required/optional defaults, dead branch folding,
 * stable BLAKE3 cache key hash, and Mali-G72 Bifrost v6 compilation).
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir_air.h"

#include "compiler/nir/nir.h"
#include "panfrost/compiler/pan_compiler.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define MALI_G72_GPU_ID 0x62210001ull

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

static struct air_function_constant_value
make_val(uint32_t index, const char *name, uint32_t type, const void *data, size_t len)
{
   struct air_function_constant_value v = {
      .index = index,
      .name = name,
      .type = type,
   };
   assert(len <= sizeof(v.bytes));
   memcpy(v.bytes, data, len);
   return v;
}

static bool
nir_reads_ubo(nir_shader *nir, unsigned ubo_idx)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_load_ubo &&
                nir_src_is_const(intr->src[0]) &&
                nir_src_as_uint(intr->src[0]) == ubo_idx)
               return true;
         }
      }
   }
   return false;
}

static void
compile_bifrost(nir_shader *nir, struct util_dynarray *bin)
{
   air_lower_panfrost_nir(nir);
   nir_validate_shader(nir, "after air_lower_panfrost_nir");
   struct pan_compile_inputs inputs = {
      .gpu_id = MALI_G72_GPU_ID,
      .no_idvs = true,
   };
   struct pan_shader_info pinfo;
   pan_preprocess_nir(nir, inputs.gpu_id);
   pan_postprocess_nir(nir, &inputs, &pinfo);
   pan_shader_compile(nir, &inputs, bin, &pinfo);
   assert(bin->size > 0);
}

int
main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s fc_specialize_fs.bc\n", argv[0]);
      return 2;
   }

   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   size_t size = 0;
   void *bc = slurp(argv[1], &size);

   /* 1. Enumerate all 16 constants via air_module_function_constant_info. */
   struct air_function_constant_info *info_list = NULL;
   const char *err = NULL;
   unsigned ninfo = air_module_function_constant_info(ctx, bc, size, &info_list, &err);
   assert(err == NULL);
   assert(ninfo == 16);
   assert(strcmp(info_list[0].name, "fc_bool") == 0 && info_list[0].index == 0 && info_list[0].type == 53 && !info_list[0].required);
   assert(strcmp(info_list[1].name, "fc_int") == 0 && info_list[1].index == 1 && info_list[1].type == 29 && info_list[1].required);
   assert(strcmp(info_list[9].name, "fc_vec4") == 0 && info_list[9].index == 9 && info_list[9].type == 6 && info_list[9].required);
   assert(strcmp(info_list[15].name, "fc_ulvec2") == 0 && info_list[15].index == 15 && info_list[15].type == 86 && !info_list[15].required);

   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);

   /* 2. Unset required constant fails with a clear message. */
   struct air_shader_info sinfo;
   int32_t i_val = 7;
   struct air_function_constant_value partial[] = {
      make_val(1, NULL, 29, &i_val, sizeof(i_val)),
   };
   nir_shader *fail_nir = air_to_nir_specialized(ctx, bc, size, NULL, NULL, nir_opts,
                                                 &sinfo, partial, 1, &err);
   assert(fail_nir == NULL);
   assert(err != NULL && strstr(err, "fc_float") != NULL);

   uint8_t h_fail[32];
   assert(!air_function_constants_hash(ctx, bc, size, NULL, partial, 1, h_fail, &err));
   assert(err != NULL && strstr(err, "fc_float") != NULL);

   /* 3. Type mismatch fails with a clear message. */
   float f_val = 1.5f;
   float fv4[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
   struct air_function_constant_value bad_type[] = {
      make_val(1, NULL, 3 /* MTLDataTypeFloat, expected Int */, &f_val, sizeof(f_val)),
      make_val(3, NULL, 3, &f_val, sizeof(f_val)),
      make_val(9, NULL, 6, fv4, sizeof(fv4)),
   };
   fail_nir = air_to_nir_specialized(ctx, bc, size, NULL, NULL, nir_opts,
                                     &sinfo, bad_type, 3, &err);
   assert(fail_nir == NULL);
   assert(err != NULL && strstr(err, "fc_int") != NULL);

   /* 4. Optional constants omitted -> defaults to 0 / false; dead branch removed. */
   struct air_function_constant_value req_only[] = {
      make_val(1, NULL, 29, &i_val, sizeof(i_val)),
      make_val(3, NULL, 3, &f_val, sizeof(f_val)),
      make_val(9, NULL, 6, fv4, sizeof(fv4)),
   };
   nir_shader *nir_def0 = air_to_nir_specialized(ctx, bc, size, NULL, NULL, nir_opts,
                                                 &sinfo, req_only, 3, &err);
   assert(nir_def0 != NULL && err == NULL);
   nir_validate_shader(nir_def0, "req_only");
   /* fc_bool defaulted to false: then_blk (ubo 0) pruned, else_blk (ubo 1) kept;
    * fc_float == 1.5 <= 2.0: f_gt (ubo 2) pruned. */
   assert(!nir_reads_ubo(nir_def0, 0));
   assert(nir_reads_ubo(nir_def0, 1));
   assert(!nir_reads_ubo(nir_def0, 2));

   struct util_dynarray bin_def0;
   util_dynarray_init(&bin_def0, ctx);
   compile_bifrost(nir_def0, &bin_def0);

   /* 5. All scalar & vector types by index; fc_bool = 42 (truthy non-1) prunes ubo 1. */
   uint8_t b_true = 42;
   uint32_t u_val = 11;
   uint16_t h_val = 0x3c00; /* 1.0h */
   int16_t s_val = -5;
   uint16_t us_val = 9;
   int8_t c_val = -3;
   uint8_t uc_val = 4;
   int32_t iv4[4] = { 1, 2, 3, 13 };
   uint32_t uv3[3] = { 5, 6, 17 };
   uint16_t hv2[2] = { 0x3c00, 0x4000 }; /* 1.0h, 2.0h */
   uint8_t bv4[4] = { 0, 1, 9, 0 };
   int64_t l_val = 21;
   uint64_t ulv2[2] = { 10, 23 };

   struct air_function_constant_value by_index[] = {
      make_val(0, NULL, 53, &b_true, sizeof(b_true)),
      make_val(1, NULL, 29, &i_val, sizeof(i_val)),
      make_val(2, NULL, 33, &u_val, sizeof(u_val)),
      make_val(3, NULL, 3, &f_val, sizeof(f_val)),
      make_val(4, NULL, 16, &h_val, sizeof(h_val)),
      make_val(5, NULL, 37, &s_val, sizeof(s_val)),
      make_val(6, NULL, 41, &us_val, sizeof(us_val)),
      make_val(7, NULL, 45, &c_val, sizeof(c_val)),
      make_val(8, NULL, 49, &uc_val, sizeof(uc_val)),
      make_val(9, NULL, 6, fv4, sizeof(fv4)),
      make_val(10, NULL, 32, iv4, sizeof(iv4)),
      make_val(11, NULL, 35, uv3, sizeof(uv3)),
      make_val(12, NULL, 17, hv2, sizeof(hv2)),
      make_val(13, NULL, 56, bv4, sizeof(bv4)),
      make_val(14, NULL, 81, &l_val, sizeof(l_val)),
      make_val(15, NULL, 86, ulv2, sizeof(ulv2)),
   };

   nir_shader *nir_idx = air_to_nir_specialized(ctx, bc, size, NULL, NULL, nir_opts,
                                                &sinfo, by_index, ARRAY_SIZE(by_index), &err);
   assert(nir_idx != NULL && err == NULL);
   nir_validate_shader(nir_idx, "by_index");
   assert(nir_reads_ubo(nir_idx, 0));
   assert(!nir_reads_ubo(nir_idx, 1));

   struct util_dynarray bin_idx;
   util_dynarray_init(&bin_idx, ctx);
   compile_bifrost(nir_idx, &bin_idx);

   uint8_t h_idx[32];
   assert(air_function_constants_hash(ctx, bc, size, NULL, by_index, ARRAY_SIZE(by_index), h_idx, &err));

   /* 6. Same values supplied by NAME (with intentionally mismatched index=999,
    *    reversed order, and an extra unused constant) -> identical hash & identical binary! */
   uint8_t b_one = 1;
   uint8_t bv4_norm[4] = { 0, 1, 1, 0 };
   uint32_t unused_val = 12345;
   struct air_function_constant_value by_name[] = {
      make_val(888, "nonexistent_extra", 33, &unused_val, sizeof(unused_val)),
      make_val(999, "fc_ulvec2", 86, ulv2, sizeof(ulv2)),
      make_val(999, "fc_long", 81, &l_val, sizeof(l_val)),
      make_val(999, "fc_bvec4", 56, bv4_norm, sizeof(bv4_norm)),
      make_val(999, "fc_hvec2", 17, hv2, sizeof(hv2)),
      make_val(999, "fc_uvec3", 35, uv3, sizeof(uv3)),
      make_val(999, "fc_ivec4", 32, iv4, sizeof(iv4)),
      make_val(999, "fc_vec4", 6, fv4, sizeof(fv4)),
      make_val(999, "fc_uchar", 49, &uc_val, sizeof(uc_val)),
      make_val(999, "fc_char", 45, &c_val, sizeof(c_val)),
      make_val(999, "fc_ushort", 41, &us_val, sizeof(us_val)),
      make_val(999, "fc_short", 37, &s_val, sizeof(s_val)),
      make_val(999, "fc_half", 16, &h_val, sizeof(h_val)),
      make_val(999, "fc_float", 3, &f_val, sizeof(f_val)),
      make_val(999, "fc_uint", 33, &u_val, sizeof(u_val)),
      make_val(999, "fc_int", 29, &i_val, sizeof(i_val)),
      make_val(999, "fc_bool", 53, &b_one, sizeof(b_one)),
   };

   uint8_t h_name[32];
   assert(air_function_constants_hash(ctx, bc, size, "fc_specialize_fs",
                                      by_name, ARRAY_SIZE(by_name), h_name, &err));
   assert(memcmp(h_idx, h_name, 32) == 0);

   nir_shader *nir_name = air_to_nir_specialized(ctx, bc, size, "fc_specialize_fs", NULL, nir_opts,
                                                 &sinfo, by_name, ARRAY_SIZE(by_name), &err);
   assert(nir_name != NULL && err == NULL);
   struct util_dynarray bin_name;
   util_dynarray_init(&bin_name, ctx);
   compile_bifrost(nir_name, &bin_name);
   assert(bin_idx.size == bin_name.size);
   assert(memcmp(bin_idx.data, bin_name.data, bin_idx.size) == 0);

   /* 7. Different value -> different hash & different Bifrost binary!
    *    Also flip fc_float = 3.5 > 2.0 so ubo 2's branch becomes live. */
   int32_t i_val2 = 99;
   float f_val2 = 3.5f;
   float fv4_2[4] = { 9.0f, 8.0f, 7.0f, 6.0f };
   struct air_function_constant_value diff_vals[ARRAY_SIZE(by_index)];
   memcpy(diff_vals, by_index, sizeof(by_index));
   diff_vals[1] = make_val(1, NULL, 29, &i_val2, sizeof(i_val2));
   diff_vals[3] = make_val(3, NULL, 3, &f_val2, sizeof(f_val2));
   diff_vals[9] = make_val(9, NULL, 6, fv4_2, sizeof(fv4_2));

   uint8_t h_diff[32];
   assert(air_function_constants_hash(ctx, bc, size, NULL, diff_vals, ARRAY_SIZE(diff_vals), h_diff, &err));
   assert(memcmp(h_idx, h_diff, 32) != 0);

   nir_shader *nir_diff = air_to_nir_specialized(ctx, bc, size, NULL, NULL, nir_opts,
                                                 &sinfo, diff_vals, ARRAY_SIZE(diff_vals), &err);
   assert(nir_diff != NULL && err == NULL);
   assert(nir_reads_ubo(nir_diff, 2));
   struct util_dynarray bin_diff;
   util_dynarray_init(&bin_diff, ctx);
   compile_bifrost(nir_diff, &bin_diff);
   assert(bin_idx.size != bin_diff.size || memcmp(bin_idx.data, bin_diff.data, bin_idx.size) != 0);

   printf("air_fc_test: all checks passed (bin_def0=%u B, bin_idx==bin_name=%u B, bin_diff=%u B)\n",
          bin_def0.size, bin_idx.size, bin_diff.size);

   free(bc);
   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return 0;
}
