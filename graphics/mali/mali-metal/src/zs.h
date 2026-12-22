/* SPDX-License-Identifier: MIT */
/*
 * MM_DEPTH: what a draw's depth/stencil state does in a pass with (has_z) a depth and (has_s) a stencil attachment, as
 * PanVK's panvk_draw_prepare_fs_rsd reads Vulkan's: the depth test and write only with a depth attachment, the stencil
 * test only with a stencil attachment. Metal's default (zs NULL or not set): no test, no write. Plain numbers: enum
 * mali_func and enum mali_stencil_op, which both chips have with the same values.
 */
#ifndef MM_ZS_H
#define MM_ZS_H

#include <stdbool.h>
#include <stdint.h>

struct mm_draw_zs;
struct mm_zs_side {
   uint8_t compare, stencil_fail, depth_fail, depth_pass, read_mask, write_mask, reference;
};
struct mm_zs_resolved {
   uint8_t depth_function;
   bool depth_write, stencil, writes_s, always_passes, bias;
   struct mm_zs_side front, back;
};
void mm_zs_resolve(const struct mm_draw_zs *zs, bool has_z, bool has_s, struct mm_zs_resolved *r);

#endif
