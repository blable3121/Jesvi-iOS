/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 *
 * Host test of air.atomic.{global,local}.cmpxchg.weak.i32: the translated kernels are RUN, not
 * only compiled. A compare-exchange has three ways to be wrong that compile all the same: its two
 * values swapped, `expected` not written back, and the result a success flag instead of the old
 * value. tools/air/cas_device_cs.ll fails one exchange and passes the next, which shows each.
 *
 * run() executes the straight-line NIR of one thread: constants, moves and loads, stores and swaps
 * of 32-bit words. Anything else stops the test rather than being skipped. What it cannot show is
 * atomicity between threads, which is the GPU's.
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

#define WORDS 8

struct memory {
   uint32_t ssbo[2][WORDS], shared[WORDS], scratch[WORDS];
};

static uint32_t *
word(uint32_t *base, uint32_t offset)
{
   assert(offset % 4 == 0 && offset / 4 < WORDS);
   return &base[offset / 4];
}

static uint32_t
swap(uint32_t *at, uint32_t compare, uint32_t value)
{
   uint32_t old = *at;
   if (old == compare)
      *at = value;
   return old;
}

/* returns the number of compare-exchanges executed */
static unsigned
run(nir_shader *nir, struct memory *m)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);
   uint32_t *v = calloc(impl->ssa_alloc, sizeof(*v));
   assert(v);
   unsigned swaps = 0;

#define SRC(i) v[intr->src[i].ssa->index]
   nir_foreach_block(block, impl) {
      assert(block == nir_start_block(impl) || exec_list_is_empty(&block->instr_list));
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_load_const) {
            nir_load_const_instr *k = nir_instr_as_load_const(instr);
            assert(k->def.num_components == 1);
            v[k->def.index] = nir_const_value_as_uint(k->value[0], k->def.bit_size);
            continue;
         }
         if (instr->type != nir_instr_type_intrinsic) {
            fprintf(stderr, "air_cas_test: an instruction this test does not run\n");
            abort();
         }
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         assert(intr->num_components <= 1);
         switch (intr->intrinsic) {
         case nir_intrinsic_nop:
            break;
         case nir_intrinsic_load_scratch:
            v[intr->def.index] = *word(m->scratch, SRC(0));
            break;
         case nir_intrinsic_store_scratch:
            *word(m->scratch, SRC(1)) = SRC(0);
            break;
         case nir_intrinsic_load_shared:
            v[intr->def.index] = *word(m->shared, SRC(0) + nir_intrinsic_base(intr));
            break;
         case nir_intrinsic_store_shared:
            *word(m->shared, SRC(1) + nir_intrinsic_base(intr)) = SRC(0);
            break;
         case nir_intrinsic_store_ssbo:
            assert(SRC(1) < 2);
            *word(m->ssbo[SRC(1)], SRC(2)) = SRC(0);
            break;
         case nir_intrinsic_ssbo_atomic_swap:
            assert(nir_intrinsic_atomic_op(intr) == nir_atomic_op_cmpxchg && SRC(0) < 2);
            v[intr->def.index] = swap(word(m->ssbo[SRC(0)], SRC(1)), SRC(2), SRC(3));
            swaps++;
            break;
         case nir_intrinsic_shared_atomic_swap:
            assert(nir_intrinsic_atomic_op(intr) == nir_atomic_op_cmpxchg);
            v[intr->def.index] = swap(word(m->shared, SRC(0) + nir_intrinsic_base(intr)), SRC(1), SRC(2));
            swaps++;
            break;
         default:
            fprintf(stderr, "air_cas_test: %s, which this test does not run\n",
                    nir_intrinsic_infos[intr->intrinsic].name);
            abort();
         }
      }
   }
#undef SRC
   free(v);
   return swaps;
}

static nir_shader *
translate(void *ctx, const char *path, const char **err)
{
   FILE *fp = fopen(path, "rb");
   assert(fp && fseek(fp, 0, SEEK_END) == 0);
   long len = ftell(fp);
   assert(len > 0);
   rewind(fp);
   uint8_t *bc = ralloc_size(ctx, len);
   assert(bc && fread(bc, 1, len, fp) == (size_t)len);
   fclose(fp);
   struct air_shader_info info;
   *err = NULL;
   return air_to_nir(ctx, bc, len, NULL, NULL,
                     pan_get_nir_shader_compiler_options(6, MESA_SHADER_COMPUTE, false), &info, err);
}

static int
check(const char *what, const uint32_t *got, const uint32_t *want, unsigned n)
{
   if (!memcmp(got, want, n * sizeof(*got)))
      return 0;
   for (unsigned i = 0; i < n; i++)
      if (got[i] != want[i])
         fprintf(stderr, "air_cas_test: %s[%u] is %u, want %u\n", what, i, got[i], want[i]);
   return 1;
}

int
main(int argc, char **argv)
{
   if (argc != 4) {
      fprintf(stderr, "usage: %s cas_device_cs.bc cas_threadgroup_cs.bc cas_ordered_cs.bc\n", argv[0]);
      return 2;
   }
   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   const char *err;
   int bad = 0;

   /* the first exchange expects 5 and finds 7: old value 7, `expected` now 7; the second passes */
   static const uint32_t want[4] = {7, 7, 7, 7}, nine = 9;
   nir_shader *nir = translate(ctx, argv[1], &err);
   if (!nir) {
      fprintf(stderr, "air_cas_test: device: %s\n", err);
      return 1;
   }
   struct memory m = {.ssbo[0][0] = 7};
   assert(run(nir, &m) == 2);
   bad |= check("device out", m.ssbo[1], want, 4);
   bad |= check("device atomic", m.ssbo[0], &nine, 1);

   nir = translate(ctx, argv[2], &err);
   if (!nir) {
      fprintf(stderr, "air_cas_test: threadgroup: %s\n", err);
      return 1;
   }
   memset(&m, 0, sizeof(m));
   assert(run(nir, &m) == 2);
   bad |= check("threadgroup out", m.ssbo[1], want, 4);
   bad |= check("threadgroup atomic", &m.ssbo[1][4], &nine, 1);

   nir = translate(ctx, argv[3], &err);
   if (nir || !err || !strstr(err, "cmpxchg with memory_order 5")) {
      fprintf(stderr, "air_cas_test: an ordered exchange was not refused by name: %s\n", err ? err : "(translated)");
      bad = 1;
   }

   ralloc_free(ctx);
   glsl_type_singleton_decref();
   if (!bad)
      printf("air_cas_test: 4 exchanges run (device, threadgroup), an ordered one refused\n");
   return bad;
}
