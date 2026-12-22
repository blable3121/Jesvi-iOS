/* SPDX-License-Identifier: MIT */
/*
 * Metal's [[position]] in a fragment function: the pixel's centre, (x + 0.5, y + 0.5). The translator marks it so
 * (pixel_center_integer false) and leaves the value a load_frag_coord; Bifrost's postprocess turns that into the
 * pixel's integer coordinate and expects the half to have been added before it (mm_air_lower_position). Core
 * Animation's path coverage shaders take a row's coverage from pos.y, and without the half the keyboard's monochrome
 * glyphs (the emoji keyboard's category strip) are added into the wrong rows: smeared sideways into streaks.
 * The checks run the passes the driver runs on a shader that writes its position to its colour, with the pixel's
 * coordinate then fixed at (3, 7) and the rest folded to constants:
 *   - with mm_air_lower_position the colour is (3.5, 7.5);
 *   - the twin without it gives (3, 7), so the check can see the missing half;
 *   - a shader that asks for the integer centre (pixel_center_integer) is left as it is: (3, 7).
 */
#include <math.h>

#include "mm_private.h"
#include "mm_test.h"

#include "compiler/nir/nir_builder.h"
#include "pan_nir.h"
#include "lib/pan_shader.h"

static bool
pos_fix_pixel(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *v;
   if (intr->intrinsic == nir_intrinsic_load_pixel_coord)
      v = nir_u2u16(b, nir_imm_ivec2(b, 3, 7));
   else if (intr->intrinsic == nir_intrinsic_load_frag_coord_z)
      v = nir_imm_float(b, 0.25f);
   else if (intr->intrinsic == nir_intrinsic_load_frag_coord_w)
      v = nir_imm_float(b, 1.0f);
   else
      return false;
   nir_def_replace(&intr->def, v);
   return true;
}

/* The colour a shader that returns its position writes at the pixel (3, 7), through the driver's passes; false where
 * it did not fold to a constant. */
static bool
pos_colour(bool lower, bool center_integer, float out[4])
{
   nir_builder bld = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                    pan_get_nir_shader_compiler_options(6, MESA_SHADER_FRAGMENT, false),
                                                    "mm_position");
   nir_builder *b = &bld;
   nir_shader *nir = b->shader;
   nir->info.fs.origin_upper_left = true;
   nir->info.fs.pixel_center_integer = center_integer;
   nir_variable *pos = nir_variable_create(nir, nir_var_system_value, glsl_vec4_type(), "position");
   pos->data.location = SYSTEM_VALUE_FRAG_COORD;
   pos->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
   BITSET_SET(nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
   nir_variable *colour = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "colour");
   colour->data.location = FRAG_RESULT_DATA0;
   nir_store_var(b, colour, nir_load_var(b, pos), 0xf);

   NIR_PASS(_, nir, nir_lower_system_values);
   if (lower)
      mm_air_lower_position(nir);
   NIR_PASS(_, nir, pan_nir_lower_sample_pos);
   NIR_PASS(_, nir, nir_lower_frag_coord_to_pixel_coord);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, pos_fix_pixel, nir_metadata_control_flow, NULL);
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
   } while (progress);

   bool found = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_deref || !nir_src_is_const(intr->src[1]))
               continue;
            for (unsigned c = 0; c < 4; c++)
               out[c] = (float)nir_src_comp_as_float(intr->src[1], c);
            found = true;
         }
      }
   }
   ralloc_free(nir);
   return found;
}

void
mm_test_position(void)
{
   glsl_type_singleton_init_or_ref();
   float c[4] = {0};
   CHECK(pos_colour(true, false, c) && c[0] == 3.5f && c[1] == 7.5f && c[2] == 0.25f && c[3] == 1.0f,
         "[[position]] at the pixel (3, 7) read (%g, %g, %g, %g), not (3.5, 7.5, 0.25, 1)\n", c[0], c[1], c[2], c[3]);
   float t[4] = {0};
   CHECK(pos_colour(false, false, t) && t[0] == 3.0f && t[1] == 7.0f,
         "the twin without mm_air_lower_position read (%g, %g): the check cannot see the missing half\n", t[0], t[1]);
   float i[4] = {0};
   CHECK(pos_colour(true, true, i) && i[0] == 3.0f && i[1] == 7.0f,
         "a shader asking for the integer centre read (%g, %g), not (3, 7)\n", i[0], i[1]);
   glsl_type_singleton_decref();
}
