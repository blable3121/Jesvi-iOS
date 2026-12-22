/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 */

#include "nir_air.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

static unsigned
air_glsl_type_size(const struct glsl_type *type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

static bool
widen_half_image_store(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_image_store)
      return false;

   /* Bifrost's pan_nir_lower_image() asserts 32-bit image store source data
    * and relies on conversion descriptors to narrow in ST_CVT hardware.
    */
   nir_alu_type orig = nir_intrinsic_src_type(intr);
   if (nir_alu_type_get_type_size(orig) == 32)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_alu_type base = nir_alu_type_get_base_type(orig);
   nir_def *val = nir_convert_to_bit_size(b, intr->src[3].ssa, base, 32);
   nir_src_rewrite(&intr->src[3], val);
   nir_intrinsic_set_src_type(intr, (nir_alu_type)(base | 32));
   return true;
}

void
air_lower_panfrost_nir(nir_shader *nir)
{
   nir_lower_constant_to_temp(nir);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_system_values);

   if (nir->info.stage == MESA_SHADER_COMPUTE) {
      nir_lower_compute_system_values_options cs_opts = {
         .shuffle_local_ids_for_quad_derivatives = true,
      };
      NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_opts);
   }

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      nir_assign_io_var_locations(nir, nir_var_shader_out);
   } else if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir_assign_io_var_locations(nir, nir_var_shader_in);
      nir_assign_io_var_locations(nir, nir_var_shader_out);
   }

   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            air_glsl_type_size, nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, widen_half_image_store,
            nir_metadata_control_flow, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

struct constant_to_ubo_state {
   unsigned ubo_idx;
   uint32_t range;
   bool lowered;
};

static bool
lower_constant_to_ubo(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_constant)
      return false;

   struct constant_to_ubo_state *state = data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
   nir_def *val = nir_load_ubo(b, intr->def.num_components, intr->def.bit_size,
                               nir_imm_int(b, state->ubo_idx), off,
                               .align_mul = nir_intrinsic_align_mul(intr),
                               .align_offset = nir_intrinsic_align_offset(intr),
                               .range_base = 0,
                               .range = state->range);
   nir_def_replace(&intr->def, val);
   state->lowered = true;
   return true;
}

int
air_lower_constant_data_to_ubo(nir_shader *nir, struct air_shader_info *info)
{
   if (!nir || !nir->constant_data || nir->constant_data_size == 0) {
      if (info)
         info->constant_data_ubo = -1;
      return -1;
   }

   struct constant_to_ubo_state state = {
      .ubo_idx = nir->info.num_ubos,
      .range = nir->constant_data_size,
      .lowered = false,
   };
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_constant_to_ubo,
            nir_metadata_control_flow, &state);
   if (!state.lowered) {
      if (info)
         info->constant_data_ubo = -1;
      return -1;
   }

   nir->info.num_ubos = state.ubo_idx + 1;
   if (info) {
      /* The blob the UBO is read from is nir's as it is now: a pass between air_to_nir and here (Panfrost's
       * preprocessing, nir_opt_large_constants) may have rewritten it, at the same size or another. Always a copy,
       * owned where the one air_to_nir made was (else beside nir), so it outlives nir as nir_air.h promises. */
      void *owner = info->constant_data ? ralloc_parent(info->constant_data) : ralloc_parent(nir);
      info->constant_data = ralloc_memdup(owner, nir->constant_data, nir->constant_data_size);
      info->constant_data_size = nir->constant_data_size;
      info->constant_data_ubo = (int)state.ubo_idx;
   }
   return (int)state.ubo_idx;
}

bool
air_nir_compute_reads_stage_in(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_COMPUTE)
      return false;
   NIR_PASS(_, nir, nir_opt_dce);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
            if (op == nir_intrinsic_load_input || op == nir_intrinsic_load_interpolated_input)
               return true;
         }
      }
   }
   return false;
}
