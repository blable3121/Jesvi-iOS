/* SPDX-License-Identifier: MIT */
/*
 * A draw's depth/stencil state, read. The front end hands it over in the four words mali-metal/tables made of
 * Metal's descriptor (mmt_depth.c), which are v6's MULTISAMPLE_MISC, STENCIL_MASK_MISC and STENCIL records. Valhall
 * has no such records, so this file and mmt_depth.c are built with -DPAN_ARCH=6 for either chip (the Makefile), and
 * the encoder sees only numbers (struct mm_zs_resolved).
 */
#include <string.h>

#include "mali_metal.h"
#include "genxml/gen_macros.h"

#if PAN_ARCH != 6
#error "zs.c reads v6's records: build it with -DPAN_ARCH=6"
#endif

#include "zs.h"

/* what v9.xml calls the same (src/valhall.c checks them there) */
static_assert(MALI_FUNC_NEVER == 0 && MALI_FUNC_LESS == 1 && MALI_FUNC_EQUAL == 2 && MALI_FUNC_LEQUAL == 3 &&
              MALI_FUNC_GREATER == 4 && MALI_FUNC_NOT_EQUAL == 5 && MALI_FUNC_GEQUAL == 6 && MALI_FUNC_ALWAYS == 7, "");
static_assert(MALI_STENCIL_OP_KEEP == 0 && MALI_STENCIL_OP_REPLACE == 1 && MALI_STENCIL_OP_ZERO == 2 &&
              MALI_STENCIL_OP_INVERT == 3 && MALI_STENCIL_OP_INCR_WRAP == 4 && MALI_STENCIL_OP_DECR_WRAP == 5 &&
              MALI_STENCIL_OP_INCR_SAT == 6 && MALI_STENCIL_OP_DECR_SAT == 7, "");

static bool
mm_stencil_side_writes(const struct mm_zs_side *s)
{
   return s->write_mask && (s->stencil_fail != MALI_STENCIL_OP_KEEP || s->depth_fail != MALI_STENCIL_OP_KEEP ||
                            s->depth_pass != MALI_STENCIL_OP_KEEP);
}

static struct mm_zs_side
mm_zs_side(uint32_t word, uint8_t write_mask, uint8_t reference)
{
   struct mali_stencil_packed packed = {.opaque = {word}};
   pan_unpack(&packed, STENCIL, s);
   return (struct mm_zs_side){
      .compare = s.compare_function,
      .stencil_fail = s.stencil_fail,
      .depth_fail = s.depth_fail,
      .depth_pass = s.depth_pass,
      .read_mask = s.mask,
      .write_mask = write_mask,
      .reference = reference,
   };
}

void
mm_zs_resolve(const struct mm_draw_zs *zs, bool has_z, bool has_s, struct mm_zs_resolved *r)
{
   *r = (struct mm_zs_resolved){.depth_function = MALI_FUNC_ALWAYS, .always_passes = true};
   r->front = r->back = (struct mm_zs_side){.compare = MALI_FUNC_ALWAYS, .read_mask = 0xFF, .write_mask = 0xFF};
   if (!zs || !zs->set)
      return;
   struct mali_multisample_misc_packed msp = {.opaque = {zs->multisample_misc}};
   struct mali_stencil_mask_misc_packed smp = {.opaque = {zs->stencil_mask_misc}};
   pan_unpack(&msp, MULTISAMPLE_MISC, ms);
   pan_unpack(&smp, STENCIL_MASK_MISC, sm);
   if (has_z) {
      r->depth_function = ms.depth_function;
      r->depth_write = ms.depth_write_mask;
      r->bias = zs->bias != 0.0f || zs->slope_scale != 0.0f;
   }
   if (has_s && sm.stencil_enable) {
      r->stencil = true;
      r->front = mm_zs_side(zs->stencil_front, sm.stencil_mask_front, zs->reference_front);
      r->back = mm_zs_side(zs->stencil_back, sm.stencil_mask_back, zs->reference_back);
      r->writes_s = mm_stencil_side_writes(&r->front) || mm_stencil_side_writes(&r->back);
   }
   r->always_passes = r->depth_function == MALI_FUNC_ALWAYS &&
                      (!r->stencil || (r->front.compare == MALI_FUNC_ALWAYS && r->back.compare == MALI_FUNC_ALWAYS));
}
