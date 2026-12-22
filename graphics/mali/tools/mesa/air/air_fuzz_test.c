/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Deterministic ASan/UBSan fuzz & malformed-input robustness test for
 * air_metallib_parse(), air_module_read(), air_module_stage(),
 * air_module_function_constants(), and air_to_nir().
 */

#undef NDEBUG
#include <assert.h>
#include <dirent.h>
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

struct seed {
   char *name;
   uint8_t *data;
   size_t size;
};

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;

static uint64_t
rng_next(void)
{
   uint64_t x = rng_state;
   x ^= x << 13;
   x ^= x >> 7;
   x ^= x << 17;
   rng_state = x;
   return x;
}

static uint32_t
rng_u32(uint32_t bound)
{
   return bound ? (uint32_t)(rng_next() % bound) : 0;
}

static int
cmp_seed(const void *a, const void *b)
{
   const struct seed *sa = a;
   const struct seed *sb = b;
   return strcmp(sa->name, sb->name);
}

static uint8_t *
slurp(const char *path, size_t *out_size)
{
   FILE *fp = fopen(path, "rb");
   assert(fp != NULL);
   assert(fseek(fp, 0, SEEK_END) == 0);
   long len = ftell(fp);
   assert(len >= 0);
   rewind(fp);
   uint8_t *buf = malloc(len ? (size_t)len : 1);
   assert(buf != NULL);
   if (len > 0)
      assert(fread(buf, 1, (size_t)len, fp) == (size_t)len);
   fclose(fp);
   *out_size = (size_t)len;
   return buf;
}

static void
load_seeds(const char *dir_path, struct seed **out, unsigned *out_count)
{
   DIR *d = opendir(dir_path);
   assert(d != NULL);
   struct seed *list = NULL;
   unsigned count = 0, cap = 0;

   struct dirent *ent;
   while ((ent = readdir(d)) != NULL) {
      size_t nlen = strlen(ent->d_name);
      if (nlen < 4 || strcmp(ent->d_name + nlen - 3, ".bc") != 0)
         continue;
      char path[4096];
      snprintf(path, sizeof(path), "%s/%s", dir_path, ent->d_name);
      if (count == cap) {
         cap = cap ? cap * 2 : 64;
         list = realloc(list, cap * sizeof(*list));
         assert(list != NULL);
      }
      list[count].name = strdup(ent->d_name);
      list[count].data = slurp(path, &list[count].size);
      count++;
   }
   closedir(d);
   qsort(list, count, sizeof(*list), cmp_seed);
   *out = list;
   *out_count = count;
}

static void
wr64le(uint8_t *p, uint64_t v)
{
   for (unsigned i = 0; i < 8; i++)
      p[i] = (uint8_t)(v >> (8 * i));
}

static void
wr32le(uint8_t *p, uint32_t v)
{
   for (unsigned i = 0; i < 4; i++)
      p[i] = (uint8_t)(v >> (8 * i));
}

static void
wr16le(uint8_t *p, uint16_t v)
{
   p[0] = (uint8_t)v;
   p[1] = (uint8_t)(v >> 8);
}

/* Construct a minimal valid v2 single-member MTLB blob wrapping seed 0. */
static uint8_t *
build_test_metallib(const struct seed *s, size_t *out_size)
{
   const char *fn_name = "fuzz_fn";
   const char *str = "\x7f" "TAG\x00" "NAME\x00";
   (void)str;
   /* Function entry list: 4B size + tagged fields: NAME + OFF + MDSZ + ENDT */
   uint8_t fn_ent[128];
   unsigned fn_pos = 4;
   memcpy(fn_ent + fn_pos, "NAME", 4);
   fn_pos += 4;
   wr16le(fn_ent + fn_pos, (uint16_t)(strlen(fn_name) + 1));
   fn_pos += 2;
   memcpy(fn_ent + fn_pos, fn_name, strlen(fn_name) + 1);
   fn_pos += (unsigned)(strlen(fn_name) + 1);
   memcpy(fn_ent + fn_pos, "OFF\x00", 4);
   fn_pos += 4;
   wr16le(fn_ent + fn_pos, 24);
   fn_pos += 2;
   wr64le(fn_ent + fn_pos, 0);
   fn_pos += 8;
   wr64le(fn_ent + fn_pos, 0);
   fn_pos += 8;
   wr64le(fn_ent + fn_pos, 0);
   fn_pos += 8;
   memcpy(fn_ent + fn_pos, "MDSZ", 4);
   fn_pos += 4;
   wr16le(fn_ent + fn_pos, 8);
   fn_pos += 2;
   wr64le(fn_ent + fn_pos, (uint64_t)s->size);
   fn_pos += 8;
   memcpy(fn_ent + fn_pos, "ENDT", 4);
   fn_pos += 4;
   wr32le(fn_ent, fn_pos - 4);

   uint32_t fn_list_len = 4 + fn_pos;
   uint64_t hdr_size = 88;
   uint64_t fn_list_off = hdr_size;
   uint64_t pub_md_off = fn_list_off + fn_list_len;
   uint64_t pub_md_len = 4 + 4; /* 4B tag list size + ENDT */
   uint64_t priv_md_off = pub_md_off + pub_md_len;
   uint64_t priv_md_len = 4 + 4;
   uint64_t bitcode_off = priv_md_off + priv_md_len;
   uint64_t total = bitcode_off + s->size;

   uint8_t *buf = calloc(1, (size_t)total);
   assert(buf != NULL);
   memcpy(buf, "MTLB", 4);
   wr16le(buf + 4, 2);
   wr16le(buf + 6, 7);
   wr16le(buf + 8, 2);
   wr16le(buf + 10, 0x8000 | 128);
   wr64le(buf + 16, total);
   wr64le(buf + 24, fn_list_off);
   wr64le(buf + 32, fn_list_len);
   wr64le(buf + 40, pub_md_off);
   wr64le(buf + 48, pub_md_len);
   wr64le(buf + 56, priv_md_off);
   wr64le(buf + 64, priv_md_len);
   wr64le(buf + 72, bitcode_off);
   wr64le(buf + 80, (uint64_t)s->size);

   wr32le(buf + fn_list_off, 1);
   memcpy(buf + fn_list_off + 4, fn_ent, fn_pos);
   wr32le(buf + pub_md_off, 4);
   memcpy(buf + pub_md_off + 4, "ENDT", 4);
   wr32le(buf + priv_md_off, 4);
   memcpy(buf + priv_md_off + 4, "ENDT", 4);
   memcpy(buf + bitcode_off, s->data, s->size);

   *out_size = (size_t)total;
   return buf;
}

static void
exercise_bitcode(const void *data, size_t size, const nir_shader_compiler_options *nir_opts,
                 bool expect_ok)
{
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   const char *calls = NULL;

   int stage = air_module_stage(ctx, data, size, &calls, &err);
   if (stage < -1 && !expect_ok) {
      assert(err != NULL && err[0] != '\0');
   }

   struct air_constant_value *fc = NULL;
   (void)air_module_function_constants(ctx, data, size, &fc);
   (void)fc;

   struct air_shader_info info;
   err = NULL;
   nir_shader *nir = air_to_nir(ctx, data, size, NULL, NULL, nir_opts, &info, &err);
   if (!nir) {
      assert(err != NULL && err[0] != '\0');
   } else {
      assert(err == NULL);
      nir_validate_shader(nir, "fuzz");
      if (nir->info.stage != MESA_SHADER_NONE)
         air_lower_panfrost_nir(nir);
   }

   ralloc_free(ctx);
}

static void
exercise_metallib(const void *data, size_t size, const nir_shader_compiler_options *nir_opts)
{
   void *ctx = ralloc_context(NULL);
   struct air_metallib lib;
   const char *err = NULL;

   if (!air_metallib_parse(ctx, data, size, &lib, &err)) {
      assert(err != NULL && err[0] != '\0');
      ralloc_free(ctx);
      return;
   }
   assert(err == NULL);
   for (unsigned i = 0; i < lib.num_functions && i < 4; i++) {
      exercise_bitcode(lib.functions[i].bitcode, lib.functions[i].bitcode_size, nir_opts, false);
   }
   ralloc_free(ctx);
}

static size_t
mutate_buf(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_len)
{
   size_t len = src_len < max_len ? src_len : max_len;
   if (len == 0)
      return 0;
   memcpy(dst, src, len);

   unsigned mode = rng_u32(6);
   if (mode == 0) {
      /* Single or few bit flips */
      unsigned n = 1 + rng_u32(4);
      for (unsigned i = 0; i < n; i++)
         dst[rng_u32((uint32_t)len)] ^= (uint8_t)(1u << rng_u32(8));
   } else if (mode == 1) {
      /* Overwrite random byte range with extreme values (0x00, 0x7f, 0x80, 0xff) */
      static const uint8_t vals[4] = { 0x00, 0x7f, 0x80, 0xff };
      size_t off = rng_u32((uint32_t)len);
      size_t span = 1 + rng_u32(16);
      uint8_t v = vals[rng_u32(4)];
      for (size_t i = 0; i < span && off + i < len; i++)
         dst[off + i] = v;
   } else if (mode == 2) {
      /* Truncate to arbitrary prefix */
      len = rng_u32((uint32_t)len);
   } else if (mode == 3) {
      /* Random 32-bit word overwrite */
      if (len >= 4) {
         size_t off = rng_u32((uint32_t)(len - 3));
         uint32_t v = (uint32_t)rng_next();
         memcpy(dst + off, &v, 4);
      }
   } else if (mode == 4) {
      /* Swap two small chunks */
      if (len >= 8) {
         size_t a = rng_u32((uint32_t)(len - 4));
         size_t b = rng_u32((uint32_t)(len - 4));
         uint8_t tmp[4];
         memcpy(tmp, dst + a, 4);
         memcpy(dst + a, dst + b, 4);
         memcpy(dst + b, tmp, 4);
      }
   } else {
      /* Random 64-bit corruption + random bitflips */
      if (len >= 8) {
         size_t off = rng_u32((uint32_t)(len - 7));
         uint64_t v = rng_next();
         memcpy(dst + off, &v, 8);
      }
      dst[rng_u32((uint32_t)len)] ^= (uint8_t)rng_next();
   }
   return len;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s <bc-dir> [num-iters]\n", argv[0]);
      return 2;
   }

   unsigned iters = argc >= 3 ? (unsigned)strtoul(argv[2], NULL, 0) : 3000;
   glsl_type_singleton_init_or_ref();
   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false);

   struct seed *seeds = NULL;
   unsigned num_seeds = 0;
   load_seeds(argv[1], &seeds, &num_seeds);
   assert(num_seeds > 0);

   /* 1. Degenerate / edge-case inputs */
   exercise_bitcode(NULL, 0, nir_opts, false);
   exercise_bitcode("", 0, nir_opts, false);
   exercise_metallib(NULL, 0, nir_opts);
   exercise_metallib("", 0, nir_opts);

   uint8_t small[64];
   memset(small, 0, sizeof(small));
   exercise_bitcode(small, 4, nir_opts, false);
   exercise_metallib(small, 4, nir_opts);
   memset(small, 0xff, sizeof(small));
   exercise_bitcode(small, sizeof(small), nir_opts, false);
   exercise_metallib(small, sizeof(small), nir_opts);

   const uint8_t bc_wrap[20] = {
      0xde, 0xc0, 0x17, 0x0b, 0, 0, 0, 0,
      0xff, 0xff, 0xff, 0xff, 0x10, 0, 0, 0,
      0, 0, 0, 0,
   };
   exercise_bitcode(bc_wrap, sizeof(bc_wrap), nir_opts, false);

   /* Crafted MTLB with integer overflow in funcs+4 / massive function count */
   uint8_t bad_mtlb[0x60];
   memset(bad_mtlb, 0, sizeof(bad_mtlb));
   memcpy(bad_mtlb, "MTLB", 4);
   wr64le(bad_mtlb + 0x10, sizeof(bad_mtlb));
   wr64le(bad_mtlb + 0x18, UINT64_MAX - 2);
   exercise_metallib(bad_mtlb, sizeof(bad_mtlb), nir_opts);
   wr64le(bad_mtlb + 0x18, 0x58);
   wr32le(bad_mtlb + 0x58, 0x7fffffffu);
   exercise_metallib(bad_mtlb, sizeof(bad_mtlb), nir_opts);

   /* Crafted bitcode with a top-level record (UNABBREV_RECORD at depth 0) */
   const uint8_t top_rec[12] = { 'B', 'C', 0xc0, 0xde, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
   exercise_bitcode(top_rec, sizeof(top_rec), nir_opts, false);

   /* 2. Synthetic metallib sanity + mutations */
   size_t mtlb_size = 0;
   uint8_t *mtlb = build_test_metallib(&seeds[0], &mtlb_size);
   exercise_metallib(mtlb, mtlb_size, nir_opts);

   uint8_t *scratch = malloc(65536);
   assert(scratch != NULL);

   /* Exhaustive prefix truncation on first bitcode & metallib */
   size_t trunc_lim = seeds[0].size < 256 ? seeds[0].size : 256;
   for (size_t n = 0; n < trunc_lim; n++)
      exercise_bitcode(seeds[0].data, n, nir_opts, false);
   size_t mtlb_trunc = mtlb_size < 160 ? mtlb_size : 160;
   for (size_t n = 0; n < mtlb_trunc; n++)
      exercise_metallib(mtlb, n, nir_opts);

   /* 3. Mutated bitcode & metallib fuzz cases */
   unsigned bc_iters = iters * 4 / 5;
   unsigned mtlb_iters = iters - bc_iters;
   for (unsigned i = 0; i < bc_iters; i++) {
      const struct seed *s = &seeds[i % num_seeds];
      size_t mlen = mutate_buf(s->data, s->size, scratch, 65536);
      exercise_bitcode(scratch, mlen, nir_opts, false);
   }
   for (unsigned i = 0; i < mtlb_iters; i++) {
      size_t mlen = mutate_buf(mtlb, mtlb_size, scratch, 65536);
      exercise_metallib(scratch, mlen, nir_opts);
   }

   /* Pure random noise cases */
   for (unsigned i = 0; i < 200; i++) {
      size_t n = 1 + rng_u32(512);
      for (size_t k = 0; k < n; k++)
         scratch[k] = (uint8_t)rng_next();
      exercise_bitcode(scratch, n, nir_opts, false);
      exercise_metallib(scratch, n, nir_opts);
   }

   printf("air_fuzz_test: %u mutated cases (%u bc, %u metallib) + %zu truncations + 200 noise passed cleanly\n",
          iters, bc_iters, mtlb_iters, trunc_lim + mtlb_trunc);

   free(scratch);
   free(mtlb);
   for (unsigned i = 0; i < num_seeds; i++) {
      free(seeds[i].name);
      free(seeds[i].data);
   }
   free(seeds);
   glsl_type_singleton_decref();
   return 0;
}
