/* SPDX-License-Identifier: MIT */
/*
 * The Bifrost compiler's loop-block search (tools/ios27/mesa-ios/mesa26-bifrost-loop-blocks.patch). The register
 * allocator asks bi_find_loop_blocks for every loop header on every spilling round; Mesa 26.2.6 answered with a fixed
 * point swept over every block num_blocks - 1 times, and Core Animation's uber-shaders (hundreds of blocks, tens of
 * loops) then spent 90 % of a compile there: whole seconds of backboardd's render thread a new pipeline (the lock and
 * unlock stalls of phone 2, 14 December: lockhang-1214). The patch walks back over predecessors from the header instead.
 * The checks, against the linked compiler:
 *   - the same blocks as Mesa's own fixed point (kept below as the reference) for every block as the header, on random
 *     control flow graphs with loops, nested loops, self loops, unreachable blocks and back edges to blocks that do
 *     not dominate their source;
 *   - a broken twin of the search (the dominance test left out) differs from the reference on the same graphs, so the
 *     comparison can see a wrong answer;
 *   - a graph of 3000 blocks and 40 loop headers answered for every header within a bound the sweep cannot meet
 *     (the sweep: about 40 x 3000 x 3000 successor visits; the walk: about 40 x 3000).
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "compiler.h"
#include "mm_test.h"

/* Mesa 26.2.6's bi_find_loop_blocks (MIT, src/panfrost/compiler/bifrost/bifrost_compile.c), the reference. */
static void
ref_loop_blocks(const bi_context *ctx, bi_block *header, BITSET_WORD *out)
{
   BITSET_WORD *dominators = BITSET_RZALLOC(NULL, ctx->num_blocks);
   bi_foreach_block(ctx, b) {
      if (bi_block_dominates(header, b))
         BITSET_SET(dominators, b->index);
   }
   BITSET_CLEAR_COUNT(out, 0, ctx->num_blocks);
   for (uint32_t iter = 0; iter < ctx->num_blocks - 1; ++iter) {
      bi_foreach_block(ctx, block) {
         bi_foreach_successor(block, succ) {
            if ((succ == header || BITSET_TEST(out, succ->index)) && BITSET_TEST(dominators, block->index)) {
               BITSET_SET(out, block->index);
               break;
            }
         }
      }
   }
   BITSET_SET(out, header->index);
   ralloc_free(dominators);
}

/* The twin: the patched walk without its dominance test (every block that reaches the header). */
static void
broken_loop_blocks(const bi_context *ctx, bi_block *header, BITSET_WORD *out)
{
   BITSET_CLEAR_COUNT(out, 0, ctx->num_blocks);
   bi_block **stack = ralloc_array(NULL, bi_block *, ctx->num_blocks + 1);
   unsigned n = 0;
   stack[n++] = header;
   while (n) {
      bi_block *blk = stack[--n];
      bi_foreach_predecessor(blk, pred) {
         bi_block *p = *pred;
         if (!BITSET_TEST(out, p->index)) {
            BITSET_SET(out, p->index);
            stack[n++] = p;
         }
      }
   }
   BITSET_SET(out, header->index);
   ralloc_free(stack);
}

static uint64_t lb_rng;

static unsigned
lb_rand(unsigned n)
{
   lb_rng = lb_rng * 6364136223846793005ULL + 1442695040888963407ULL;
   return (unsigned)(lb_rng >> 33) % n;
}

static bi_context *
lb_context(unsigned nblocks)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   list_inithead(&ctx->blocks);
   for (unsigned i = 0; i < nblocks; i++) {
      bi_block *blk = rzalloc(ctx, bi_block);
      list_inithead(&blk->instructions);
      util_dynarray_init(&blk->predecessors, blk);
      _mesa_set_init(&blk->dom_frontier, blk, _mesa_hash_pointer, _mesa_key_pointer_equal);
      blk->index = i;
      list_addtail(&blk->link, &ctx->blocks);
   }
   ctx->num_blocks = nblocks;
   return ctx;
}

static bi_block *
lb_block(bi_context *ctx, unsigned i)
{
   unsigned k = 0;
   bi_foreach_block(ctx, b) {
      if (k++ == i)
         return b;
   }
   return NULL;
}

/* A random graph: block i falls through to i + 1 (now and then not, which leaves the next block unreachable when
 * nothing else jumps to it), and has a second edge now and then, forward or back (a back edge to a block that may not
 * dominate it, or to itself). Edges forward keep the indices a reverse post-order, as bi_calc_dominance expects. */
static bi_context *
lb_random(unsigned nblocks)
{
   bi_context *ctx = lb_context(nblocks);
   bi_block **b = ralloc_array(ctx, bi_block *, nblocks);
   unsigned i = 0;
   bi_foreach_block(ctx, blk)
      b[i++] = blk;
   for (i = 0; i + 1 < nblocks; i++) {
      if (lb_rand(10) != 0 || i == 0)
         bi_block_add_successor(b[i], b[i + 1]);
      unsigned r = lb_rand(10);
      if (r < 3)
         bi_block_add_successor(b[i], b[i + 1 + lb_rand(nblocks - i - 1)]);
      else if (r < 6)
         bi_block_add_successor(b[i], b[lb_rand(i + 1)]);
   }
   return ctx;
}

/* Every header: the linked search against fn (the reference or the twin); the number of headers they differ on. */
static unsigned
lb_differ(bi_context *ctx, void (*fn)(const bi_context *, bi_block *, BITSET_WORD *))
{
   BITSET_WORD *a = BITSET_RZALLOC(ctx, ctx->num_blocks), *r = BITSET_RZALLOC(ctx, ctx->num_blocks);
   unsigned differ = 0;
   bi_foreach_block(ctx, h) {
      memset(a, 0xa5, BITSET_WORDS(ctx->num_blocks) * sizeof(BITSET_WORD)); /* the search clears the blocks' bits itself */
      bi_find_loop_blocks(ctx, h, a);
      fn(ctx, h, r);
      for (unsigned k = 0; k < ctx->num_blocks; k++) {
         if (BITSET_TEST(a, k) != BITSET_TEST(r, k)) {
            differ++;
            break;
         }
      }
   }
   return differ;
}

static double
lb_now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

void
mm_test_loop_blocks(void)
{
   unsigned graphs = 0, headers = 0, twin_caught = 0;
   lb_rng = 0x6c6f6f70626c6b73ULL;
   for (unsigned g = 0; g < 300; g++) {
      bi_context *ctx = lb_random(2 + lb_rand(g < 200 ? 24 : 120));
      bi_calc_dominance(ctx);
      unsigned d = lb_differ(ctx, ref_loop_blocks);
      CHECK(d == 0, "graph %u (%u blocks): the loop blocks of %u headers differ from Mesa's fixed point", g,
            ctx->num_blocks, d);
      twin_caught += lb_differ(ctx, broken_loop_blocks) != 0;
      graphs++;
      headers += ctx->num_blocks;
      ralloc_free(ctx);
   }
   CHECK(twin_caught >= 30, "the twin without the dominance test differed on only %u of %u graphs", twin_caught, graphs);

   /* 3000 blocks: 40 loops of 75 blocks one after the other, each with an inner loop, the header of each answered. */
   const unsigned n = 3000, len = 75;
   bi_context *ctx = lb_context(n);
   bi_block **b = ralloc_array(ctx, bi_block *, n);
   unsigned i = 0;
   bi_foreach_block(ctx, blk)
      b[i++] = blk;
   for (i = 0; i + 1 < n; i++)
      bi_block_add_successor(b[i], b[i + 1]);
   for (unsigned l = 0; l < n / len; l++) {
      bi_block_add_successor(b[l * len + len - 2], b[l * len]);          /* the loop's back edge */
      bi_block_add_successor(b[l * len + 30], b[l * len + 10]);          /* an inner loop */
   }
   bi_calc_dominance(ctx);
   BITSET_WORD *out = BITSET_RZALLOC(ctx, n);
   double t0 = lb_now();
   unsigned members = 0;
   for (unsigned l = 0; l < n / len; l++) {
      bi_find_loop_blocks(ctx, b[l * len], out);
      unsigned c = 0;
      for (unsigned k = 0; k < n; k++)
         c += BITSET_TEST(out, k) ? 1 : 0;
      members += c;
      CHECK(c == len - 1, "loop %u: %u blocks, not %u", l, c, len - 1);
   }
   double dt = lb_now() - t0;
   CHECK(dt < 0.25, "40 loop headers of a 3000-block graph took %.2f s (the sweep's cost; the walk's is milliseconds)", dt);
   ralloc_free(ctx);
   printf("mali-metal: loop blocks: %u graphs, %u headers as Mesa's fixed point; twin caught on %u; 40 headers of 3000 "
          "blocks in %.1f ms (%u members)\n",
          graphs, headers, twin_caught, dt * 1e3, members);
}
