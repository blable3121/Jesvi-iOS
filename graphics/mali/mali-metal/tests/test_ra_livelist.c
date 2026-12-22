/* SPDX-License-Identifier: MIT */
/*
 * The Bifrost register allocator's interference pass (tools/ios27/mesa-ios/mesa26-bifrost-ra-livelist.patch). Mesa
 * 26.2.6's bi_mark_interference walked every node of the shader for every value an instruction writes, to find the
 * live ones: QuartzCore's Liquid Glass fragment shaders have ~40k nodes and ~40k writes, 1.6e9 steps, about 1.2 s of
 * a glass pipeline's compile on the Mac mini and the bulk of the first-open Control Centre freeze on phone 2
 * (ccfreeze-1217). The patch keeps the live nodes as a list. The checks, against the linked compiler:
 *   - a straight-line shader of N values with K of them live at every point (v[i] = v[i-1] + v[i-K]), allocated by
 *     bi_register_allocate and then run on a register file, gives every value the SSA program gives: no two values
 *     live at once share a register (a missed interference shows up as a wrong sum);
 *   - the same run with one register of the allocation moved onto a live value's register is caught, so the check
 *     can see a wrong allocation;
 *   - the allocation grows linearly: 8x the values takes under 16x the time; the walk over every node is quadratic
 *     (25.6x on the Mac mini, 34 ms -> 880 ms; the list 8.7x) -- a ratio, so the bound holds on a slow host.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bi_builder.h"
#include "bi_test.h"
#include "compiler.h"
#include "mm_test.h"

#define RA_K 40 /* live values at every point: under the 64 registers, so nothing spills */

static double
ra_now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

static bi_context *
ra_shader(void *mem, unsigned n)
{
   bi_builder *b = bit_builder(mem);
   b->shader->arch = 6;
   /* bi_register_allocate computes dominance, which clears every block's frontier set (bit_block leaves it unset) */
   bi_foreach_block(b->shader, blk)
      _mesa_set_init(&blk->dom_frontier, blk, _mesa_hash_pointer, _mesa_key_pointer_equal);
   bi_index *v = ralloc_array(mem, bi_index, n);
   for (unsigned i = 0; i < n; ++i) {
      if (i < RA_K)
         v[i] = bi_mov_i32(b, bi_imm_u32(0x9e3779b9u * (i + 1)));
      else
         v[i] = bi_iadd_u32(b, v[i - 1], v[i - RA_K], false);
   }
   /* a store of the last value: the allocator removes what nothing with a side effect reads */
   bi_store_i32(b, v[n - 1], v[0], v[1], BI_SEG_NONE, 0);
   return b->shader;
}

static bool
ra_read(const bi_index *s, const uint32_t *regs, const uint32_t *ssa, uint32_t *out)
{
   if (s->type == BI_INDEX_CONSTANT)
      *out = s->value;
   else if (s->type == BI_INDEX_REGISTER && s->value < 64)
      *out = regs[s->value];
   else if (s->type == BI_INDEX_NORMAL && ssa)
      *out = ssa[s->value];
   else
      return false;
   return true;
}

/* Runs the shader; with ssa != NULL on SSA values (before allocation), else on the register file. Every result in
 * order into res; the number of instructions, or -1 on an instruction or operand this runner does not know. */
static int
ra_run(bi_context *ctx, uint32_t *ssa, uint32_t *res, unsigned max)
{
   uint32_t regs[64] = {0};
   unsigned k = 0;
   bi_foreach_instr_global(ctx, I) {
      uint32_t a = 0, c = 0, r;
      if (I->op == BI_OPCODE_MOV_I32) {
         if (!ra_read(&I->src[0], regs, ssa, &a))
            return -1;
         r = a;
      } else if (I->op == BI_OPCODE_IADD_U32) {
         if (!ra_read(&I->src[0], regs, ssa, &a) || !ra_read(&I->src[1], regs, ssa, &c))
            return -1;
         r = a + c;
      } else if (I->op == BI_OPCODE_STORE_I32) {
         if (!ra_read(&I->src[0], regs, ssa, &r))
            return -1;
         if (k < max)
            res[k] = r;
         k++;
         continue;
      } else {
         return -1;
      }
      if (ssa && I->dest[0].type == BI_INDEX_NORMAL)
         ssa[I->dest[0].value] = r;
      else if (!ssa && I->dest[0].type == BI_INDEX_REGISTER && I->dest[0].value < 64)
         regs[I->dest[0].value] = r;
      else
         return -1;
      if (k < max)
         res[k] = r;
      k++;
   }
   return k;
}

/* Allocates a shader of n values; true when the allocated program computes what the SSA one does. *secs: the
 * allocation's time. With twin, one write of the allocation is moved onto another live value's register first. */
static bool
ra_case(unsigned n, bool twin, double *secs)
{
   void *mem = ralloc_context(NULL);
   bi_context *ctx = ra_shader(mem, n);
   uint32_t *ssa = rzalloc_array(mem, uint32_t, ctx->ssa_alloc + 1);
   uint32_t *want = rzalloc_array(mem, uint32_t, n + 1), *got = rzalloc_array(mem, uint32_t, n + 1);
   int nw = ra_run(ctx, ssa, want, n + 1);

   double t0 = ra_now();
   bi_register_allocate(ctx);
   *secs = ra_now() - t0;

   if (twin) {
      /* the write half way down goes to the register of the value it reads K back (still live: it is read again
       * by the next instruction's neighbour), clobbering it */
      unsigned k = 0;
      bi_foreach_instr_global(ctx, I) {
         if (k++ == n / 2 && I->op == BI_OPCODE_IADD_U32 && I->src[1].type == BI_INDEX_REGISTER) {
            bi_index s0 = I->src[0];
            I->dest[0] = s0.type == BI_INDEX_REGISTER && s0.value != I->dest[0].value ? s0 : I->src[1];
            break;
         }
      }
   }
   int ng = ra_run(ctx, NULL, got, n + 1);
   bool same = nw == (int)n + 1 && ng == nw && !memcmp(want, got, (n + 1) * sizeof(uint32_t));
   if (getenv("MM_RA_DEBUG")) {
      unsigned d = 0;
      while (d <= n && want[d] == got[d])
         d++;
      fprintf(stderr, "ra: n %u ran %d before, %d after; first difference at %u; work regs %u\n", n, nw, ng, d,
              ctx->info.work_reg_count);
      unsigned k = 0;
      bi_foreach_instr_global(ctx, I) {
         if (k++ >= 3)
            break;
         bi_print_instr(I, stderr);
      }
   }
   ralloc_free(mem);
   return same;
}

void
mm_test_ra_livelist(void)
{
   double t_small = 0, t_big = 0, t_twin = 0;
   bool small = ra_case(4000, false, &t_small);
   CHECK(small, "4000 values, %u live: the allocated program differs from the SSA one", RA_K);
   bool big = ra_case(32000, false, &t_big);
   CHECK(big, "32000 values, %u live: the allocated program differs from the SSA one", RA_K);
   bool twin = ra_case(8000, true, &t_twin);
   CHECK(!twin, "a write moved onto a live value's register was not seen by the check");
   double ratio = t_big / (t_small > 1e-6 ? t_small : 1e-6);
   CHECK(ratio < 16.0, "8x the values took %.1fx the time (%.0f ms -> %.0f ms): the interference pass walks every node",
         ratio, t_small * 1e3, t_big * 1e3);
   printf("mali-metal: ra livelist: 4000 and 32000 values (%u live) allocated right; twin caught; %.0f ms -> %.0f ms "
          "(%.1fx for 8x)\n",
          RA_K, t_small * 1e3, t_big * 1e3, ratio);
}
