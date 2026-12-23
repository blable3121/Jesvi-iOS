/* SPDX-License-Identifier: MIT */
/*
 * What a pass has to wait for, on a kernel that runs passes beside each other (HakiosMali: struct hakios_mali_pass).
 *
 * A pass is a chain of vertices and tiling (or compute) and a chain of pixels, and each can be told to begin only once
 * every pass up to a number is over. What it must wait for is the newest pass before it that touches the same memory
 * where one of the two writes, and that is asked for each chain by itself: a blur's pixels read what the pass before
 * drew, but its four vertices do not, so they are done by the time the pixels may begin.
 *
 * The passes share one tiler heap. A pass's vertices and lists of polygons are in it until its pixels are done, so each
 * pass takes one half of it, in turn, and its tiler waits for the pass before the last. One that might need more than a
 * half (mm_pass_heap_need) takes it all.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"

#define KEPT 64 /* the newest passes, by number: older ones are waited for, whatever they touched */

struct order_pass {
   struct mm_range *ranges; /* the written ones first */
   unsigned nr, nr_written, cap;
   bool all;                /* it may touch anything */
   uint64_t halves;         /* of the tiler heap, by bit */
};

struct mm_order {
   struct order_pass passes[KEPT];
   uint64_t last;    /* the newest pass's number */
   uint64_t half[2]; /* the newest pass that tiled into each half */
   bool one_by_one;  /* MM_BESIDE=0: each pass waits for all before it, to tell a wrong order from another fault */
};

unsigned mm_order_mutation;

struct mm_order *
mm_order_new(void)
{
   struct mm_order *o = calloc(1, sizeof(*o));
   if (o)
      o->one_by_one = mm_env_uint("MM_BESIDE", 1, 1) == 0;
   return o;
}

void
mm_order_free(struct mm_order *o)
{
   for (unsigned i = 0; o && i < KEPT; i++)
      free(o->passes[i].ranges);
   free(o);
}

static bool
touches(const struct mm_range *r, const struct mm_range *with, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      if (r->gpu < with[i].gpu + with[i].size && with[i].gpu < r->gpu + r->size)
         return true;
   return false;
}

/* The chains (by bit) of a pass that uses RANGES which have to wait for P */
static unsigned
must_wait(const struct order_pass *p, const struct mm_range *ranges, unsigned n, unsigned asked)
{
   unsigned found = 0;
   if (p->all)
      return asked;
   for (unsigned i = 0; i < n && (asked & ~found); i++) {
      const struct mm_range *r = &ranges[i];
      if ((r->chains & asked & ~found) &&
          touches(r, p->ranges, r->written && mm_order_mutation != 1 ? p->nr : p->nr_written))
         found |= r->chains & asked;
   }
   return found;
}

/*
 * The next pass: PASS (NULL: one nothing is known of), which uses RANGES (ALL: and maybe more). Passes up to DONE are
 * over. AFTER is what each chain waits for, and the pass's tiler has its part of the heap. mm_order_given says that it
 * was given.
 */
bool
mm_order_next(struct mm_order *o, struct mm_pass *pass, const struct mm_range *ranges, unsigned n, bool all, uint64_t done,
              uint64_t after[MM_CHAINS])
{
   const uint64_t number = o->last + 1, oldest = number > KEPT ? number - KEPT : 0;
   struct order_pass *me = &o->passes[number % KEPT];

   if (me->cap < n) {
      struct mm_range *more = realloc(me->ranges, 2 * n * sizeof(*more));
      if (!more) {
         mm_set_error("mali-metal: out of memory for a pass's %u ranges", n);
         return false;
      }
      me->ranges = more;
      me->cap = 2 * n;
   }
   me->nr = 0;
   for (unsigned i = 0; i < n; i++)
      if (ranges[i].written)
         me->ranges[me->nr++] = ranges[i];
   me->nr_written = me->nr;
   for (unsigned i = 0; i < n; i++)
      if (!ranges[i].written)
         me->ranges[me->nr++] = ranges[i];
   me->all = all || !pass || o->one_by_one || (mm_off & MM_OFF_BESIDE);
   me->halves = 0;

   unsigned asked = BITFIELD_MASK(MM_CHAINS);
   for (unsigned c = 0; c < MM_CHAINS; c++)
      after[c] = me->all ? o->last : oldest;
   for (uint64_t m = o->last; !me->all && asked && m > done && m > oldest; m--) {
      const unsigned found = must_wait(&o->passes[m % KEPT], me->ranges, me->nr, asked);
      u_foreach_bit(c, found)
         after[c] = m;
      asked &= ~found;
   }

   const uint64_t need = pass ? mm_pass_heap_need(pass) : 0;
   if (need) {
      const uint64_t whole = mm_pass_heap_size(pass);
      const unsigned half = o->half[1] < o->half[0];
      me->halves = need > whole / 2 || (mm_off & MM_OFF_HALVES) ? 3 : 1u << half;
      if (me->halves == 3)
         mm_pass_heap_take(pass, 0, whole);
      else
         mm_pass_heap_take(pass, half * (whole / 2), whole / 2);
      for (unsigned h = 0; h < 2 && mm_order_mutation != 2; h++)
         if (me->halves & (1u << h))
            after[MM_CHAIN_VERTEX] = MAX2(after[MM_CHAIN_VERTEX], o->half[h]);
   }
   return true;
}

void
mm_order_given(struct mm_order *o, uint64_t number)
{
   const struct order_pass *me = &o->passes[(o->last + 1) % KEPT];
   for (unsigned h = 0; h < 2; h++)
      if (me->halves & (1u << h))
         o->half[h] = number;
   o->last = number;
}

/* The passes after NUMBER were not given after all. */
void
mm_order_back(struct mm_order *o, uint64_t number)
{
   for (unsigned h = 0; h < 2; h++)
      o->half[h] = MIN2(o->half[h], number);
   o->last = number;
}
