/* SPDX-License-Identifier: MIT */
/*
 * Table 5: Metal rasteriser and draw state -> Mali-G72 tiler job and VIEWPORT descriptor.
 *
 * Conventions:
 *  - Metal NDC is Y-up while Mali framebuffer Y=0 is top-left (same as linear/IOSurface memory),
 *    so VS viewport sysval scale.y is negative (-height/2), matching encoder.c.
 *  - Both Metal's MTLViewport/MTLScissorRect and Mali's VIEWPORT scissor box use top-left origin,
 *    so scissor Y is NOT inverted by framebuffer_height.
 *  - Because Metal NDC->framebuffer flips Y, Metal's framebuffer-space winding matches Vulkan's
 *    top-left framebuffer winding directly (front_face_ccw = (winding == CounterClockwise)).
 */
#include "mmt_internal.h"

#include <math.h>
#include <string.h>

bool
mmt_draw_mode(uint32_t mtl_primitive, uint32_t *mali_draw_mode)
{
   switch (mtl_primitive) {
   case MMT_MTL_PRIMITIVE_TYPE_POINT: *mali_draw_mode = MALI_DRAW_MODE_POINTS; return true;
   case MMT_MTL_PRIMITIVE_TYPE_LINE: *mali_draw_mode = MALI_DRAW_MODE_LINES; return true;
   case MMT_MTL_PRIMITIVE_TYPE_LINE_STRIP: *mali_draw_mode = MALI_DRAW_MODE_LINE_STRIP; return true;
   case MMT_MTL_PRIMITIVE_TYPE_TRIANGLE: *mali_draw_mode = MALI_DRAW_MODE_TRIANGLES; return true;
   case MMT_MTL_PRIMITIVE_TYPE_TRIANGLE_STRIP:
      *mali_draw_mode = MALI_DRAW_MODE_TRIANGLE_STRIP;
      return true;
   default: return false;
   }
}

bool
mmt_index_type(uint32_t mtl_index_type, uint32_t *mali_index_type)
{
   switch (mtl_index_type) {
   case MMT_MTL_INDEX_TYPE_UINT16: *mali_index_type = MALI_INDEX_TYPE_UINT16; return true;
   case MMT_MTL_INDEX_TYPE_UINT32: *mali_index_type = MALI_INDEX_TYPE_UINT32; return true;
   default: return false;
   }
}

bool
mmt_draw_state_translate(uint32_t cull_mode, uint32_t winding, uint32_t fill_mode,
                         bool is_polygon, struct mmt_draw_state *out)
{
   memset(out, 0, sizeof(*out));
   if (cull_mode > MMT_MTL_CULL_MODE_BACK ||
       winding > MMT_MTL_WINDING_COUNTER_CLOCKWISE ||
       fill_mode > MMT_MTL_TRIANGLE_FILL_MODE_LINES)
      return false;

   out->front_face_ccw = (winding == MMT_MTL_WINDING_COUNTER_CLOCKWISE);
   out->cull_front = is_polygon && (cull_mode == MMT_MTL_CULL_MODE_FRONT);
   out->cull_back = is_polygon && (cull_mode == MMT_MTL_CULL_MODE_BACK);
   out->fill_lines = (fill_mode == MMT_MTL_TRIANGLE_FILL_MODE_LINES);
   out->fill_unsupported = out->fill_lines;
   if (out->fill_unsupported)
      out->reason = "Bifrost v6 has no wireframe polygon fill mode";
   return true;
}

static int64_t
mmt_clamp64(int64_t v, int64_t lo, int64_t hi)
{
   return v < lo ? lo : (v > hi ? hi : v);
}

bool
mmt_viewport_translate(double x, double y, double width, double height, double znear, double zfar,
                       bool has_scissor, uint32_t scissor_x, uint32_t scissor_y,
                       uint32_t scissor_width, uint32_t scissor_height,
                       uint32_t framebuffer_width, uint32_t framebuffer_height,
                       struct mmt_viewport *out)
{
   memset(out, 0, sizeof(*out));
   if (width <= 0.0 || height <= 0.0 ||
       isnan(x) || isnan(y) || isnan(width) || isnan(height) ||
       isnan(znear) || isnan(zfar))
      return false;

   out->scale[0] = (float)(0.5 * width);
   out->scale[1] = (float)(-0.5 * height);
   out->scale[2] = (float)(zfar - znear);
   out->scale[3] = 0.0f;

   out->offset[0] = (float)(x + 0.5 * width);
   out->offset[1] = (float)(y + 0.5 * height);
   out->offset[2] = (float)znear;
   out->offset[3] = 0.0f;

   out->min_z = fminf((float)znear, (float)zfar);
   out->max_z = fmaxf((float)znear, (float)zfar);

   int64_t minx = (int64_t)x;
   int64_t miny = (int64_t)y;
   int64_t maxx = (int64_t)(x + width);
   int64_t maxy = (int64_t)(y + height);

   minx = mmt_clamp64(minx, 0, (int64_t)framebuffer_width);
   miny = mmt_clamp64(miny, 0, (int64_t)framebuffer_height);
   maxx = mmt_clamp64(maxx, 0, (int64_t)framebuffer_width);
   maxy = mmt_clamp64(maxy, 0, (int64_t)framebuffer_height);

   if (has_scissor) {
      int64_t sx0 = (int64_t)scissor_x;
      int64_t sy0 = (int64_t)scissor_y;
      int64_t sx1 = sx0 + (int64_t)scissor_width;
      int64_t sy1 = sy0 + (int64_t)scissor_height;
      if (sx0 > minx) minx = sx0;
      if (sy0 > miny) miny = sy0;
      if (sx1 < maxx) maxx = sx1;
      if (sy1 < maxy) maxy = sy1;
   }

   if (minx >= maxx || miny >= maxy) {
      out->empty = true;
      minx = miny = maxx = maxy = 0;
   } else {
      maxx = mmt_clamp64(maxx - 1, 0, 65535);
      maxy = mmt_clamp64(maxy - 1, 0, 65535);
      minx = mmt_clamp64(minx, 0, 65535);
      miny = mmt_clamp64(miny, 0, 65535);
   }

   out->scissor_min_x = (uint32_t)minx;
   out->scissor_min_y = (uint32_t)miny;
   out->scissor_max_x = (uint32_t)maxx;
   out->scissor_max_y = (uint32_t)maxy;

   struct mali_viewport_packed packed;
   pan_pack(&packed, VIEWPORT, cfg) {
      cfg.minimum_x = -INFINITY;
      cfg.minimum_y = -INFINITY;
      cfg.maximum_x = +INFINITY;
      cfg.maximum_y = +INFINITY;
      cfg.minimum_z = out->min_z;
      cfg.maximum_z = out->max_z;
      cfg.scissor_minimum_x = out->scissor_min_x;
      cfg.scissor_minimum_y = out->scissor_min_y;
      cfg.scissor_maximum_x = out->scissor_max_x;
      cfg.scissor_maximum_y = out->scissor_max_y;
   }
   memcpy(out->viewport_desc, packed.opaque, sizeof(out->viewport_desc));
   return true;
}
