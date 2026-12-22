/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/* The air.atomic.* functions (air_intrinsics.c names the family and calls in here). */

#include "air_private.h"

#include <string.h>

/* air.atomic.{global,local}.cmpxchg.weak.i32(ptr object, ptr expected, i32 desired,
 *                                            i32 success_order, i32 failure_order, i32 scope, i1 volatile)
 *
 * The result is the object's OLD VALUE and not a boolean, whatever Metal's
 * atomic_compare_exchange_weak_explicit returns: every call site feeds it to
 * `icmp ne i32 %expected, %result` and then loads *expected again, the retry loop
 * that HLSL's InterlockedCompareExchange compiles to (Resident Evil 4). `expected`
 * is written on failure only; the store here is unconditional, because on success
 * it writes the value already there.
 *
 * The three steps (load *expected, swap, store the old value back) follow UniXNU's
 * NativeMetal at 89b22a0 (air_to_nir.cpp, BSD-2-Clause-Patent, NOTICE). air_cas_test.c
 * runs them.
 */
static bool
cmpxchg_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n,
           struct air_ptr p, nir_def *off)
{
   const char *where = n->part[1];
   if (in->num_operands < 6)
      return air_error(c, "intrinsic: air.atomic.%s.cmpxchg of %u arguments", where,
                       in->num_operands - 1);

   for (unsigned i = 4; i <= 5; i++) {
      uint64_t order;
      if (!air_const_uint(in->operands[i], &order))
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg with a memory order that is "
                             "not a constant", where);
      if (order != 0)
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg with memory_order %u; only "
                             "relaxed (0) is translated", where, (unsigned)order);
   }

   nir_def *desired = air_get_ssa(c, in->operands[3]);
   if (!desired)
      return false;
   if (desired->bit_size != 32 || desired->num_components != 1 || !in->base.type ||
       air_nir_bit_size(c, in->base.type) != 32 || air_nir_components(in->base.type) != 1)
      return air_error(c, "intrinsic: air.atomic.%s.cmpxchg of something that is not an i32", where);

   struct air_val *ev = air_get(c, in->operands[2]);
   if (!ev)
      return false;
   if (ev->kind != AIR_VAL_PTR)
      return air_error(c, "intrinsic: air.atomic.%s.cmpxchg whose `expected` is not a pointer", where);
   nir_def *expected = air_load_ptr(c, ev->ptr, in->base.type, 0);
   if (!expected)
      return false;

   nir_def *old;
   if (p.class == AIR_PTR_SHARED)
      old = nir_shared_atomic_swap(&c->b, 32, off, expected, desired,
                                   .atomic_op = nir_atomic_op_cmpxchg);
   else if (p.class == AIR_PTR_SSBO)
      old = nir_ssbo_atomic_swap(&c->b, 32, nir_imm_int(&c->b, p.binding), off, expected, desired,
                                 .atomic_op = nir_atomic_op_cmpxchg);
   else
      return air_error(c, "intrinsic: an atomic on a pointer that is not a buffer");

   if (!air_store_through(c, in->operands[2], old, in->base.type))
      return false;
   air_set(c, &in->base, air_val_ssa(c, old));
   return true;
}

bool
air_atomic_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n)
{
   /* air.atomic.{global,local}.<op>[.<sign>].<type>(ptr, value?, order,
    * scope, volatile)
    */
   if (n->num < 3)
      return air_error(c, "intrinsic: an atomic without a name");
   const char *where = n->part[1];
   const char *op = n->part[2];
   bool is_signed = n->num >= 5 ? !strcmp(n->part[3], "s") : true;

   struct air_val *pv = air_get(c, in->operands[1]);
   if (!pv)
      return false;
   if (pv->kind != AIR_VAL_PTR)
      return air_error(c, "intrinsic: an atomic on something that is not a pointer");
   struct air_ptr p = pv->ptr;

   bool shared = !strcmp(where, "local");
   if (shared != (p.class == AIR_PTR_SHARED))
      return air_error(c, "intrinsic: air.atomic.%s on %s memory", where,
                       p.class == AIR_PTR_SHARED ? "threadgroup" : "device");

   nir_def *off = p.offset ? p.offset : nir_imm_int(&c->b, 0);

   /* before the memory order is read: a compare-exchange has two, elsewhere in its arguments */
   if (!strcmp(op, "cmpxchg"))
      return cmpxchg_op(c, in, n, p, off);

   /* The memory order, which this lowering is right for exactly one value of.
    * That argument is Metal's memory_order, and every atomic in the corpus
    * passes 0 -- memory_order_relaxed. A relaxed load or store of an aligned
    * 32-bit word is a plain load or store, which is what happens below, and a
    * relaxed read-modify-write needs no barrier either. A stronger order would
    * need one that is not emitted, so rather than ignore the argument and be
    * quietly wrong on a shader that asks for more, refuse it by name. Read
    * through air_const_uint because a zero arrives as CST_CODE_NULL about as
    * often as as an integer.
    */
   unsigned iorder = !strcmp(op, "load") ? 2 : 3;
   uint64_t order;
   if (in->num_operands <= iorder ||
       !air_const_uint(in->operands[iorder], &order))
      return air_error(c, "intrinsic: air.atomic.%s.%s with a memory order that is "
                          "not a constant", where, op);
   if (order != 0)
      return air_error(c, "intrinsic: air.atomic.%s.%s with memory_order %u; only "
                          "relaxed (0) is translated, and a stronger one needs a "
                          "barrier this does not emit", where, op, (unsigned)order);

   if (!strcmp(op, "load")) {
      nir_def *r = air_load_ptr(c, p, in->base.type, 0);
      if (!r)
         return false;
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }
   if (!strcmp(op, "store")) {
      nir_def *v = air_get_ssa(c, in->operands[2]);
      return v && air_store_ptr(c, p, v, 0);
   }

   nir_atomic_op aop;
   if (!strcmp(op, "add")) aop = nir_atomic_op_iadd;
   else if (!strcmp(op, "min")) aop = is_signed ? nir_atomic_op_imin : nir_atomic_op_umin;
   else if (!strcmp(op, "max")) aop = is_signed ? nir_atomic_op_imax : nir_atomic_op_umax;
   else if (!strcmp(op, "and")) aop = nir_atomic_op_iand;
   else if (!strcmp(op, "or")) aop = nir_atomic_op_ior;
   else if (!strcmp(op, "xor")) aop = nir_atomic_op_ixor;
   else if (!strcmp(op, "xchg")) aop = nir_atomic_op_xchg;
   else return air_error(c, "intrinsic: atomic %s", op);

   nir_def *v = air_get_ssa(c, in->operands[2]);
   if (!v)
      return false;
   nir_def *r;
   if (shared) {
      r = nir_shared_atomic(&c->b, v->bit_size, off, v, .atomic_op = aop);
   } else if (p.class == AIR_PTR_SSBO) {
      r = nir_ssbo_atomic(&c->b, v->bit_size, nir_imm_int(&c->b, p.binding), off, v,
                          .atomic_op = aop);
   } else {
      return air_error(c, "intrinsic: an atomic on a pointer that is not a buffer");
   }
   if (in->base.type && in->base.type->kind != AIR_TYPE_VOID)
      air_set(c, &in->base, air_val_ssa(c, r));
   return true;
}
