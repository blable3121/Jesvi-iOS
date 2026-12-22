/*
 * Copyright © 2026 The Scion authors
 * SPDX-License-Identifier: MIT
 */

#include "air_private.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "util/mesa-blake3.h"

/* Metal MTLDataType scalar/vector mapping (Apple Metal headers / NativeBridgeMetalFrontend). */
struct fc_type_desc {
   const char *air_name;
   uint32_t mtl_type;
   uint32_t scalar_bytes;
   uint32_t lanes;
   bool is_bool;
};

static const struct fc_type_desc fc_types[] = {
   { "float",   3,  4, 1, false }, { "float2",  4,  4, 2, false },
   { "float3",  5,  4, 3, false }, { "float4",  6,  4, 4, false },
   { "half",    16, 2, 1, false }, { "half2",   17, 2, 2, false },
   { "half3",   18, 2, 3, false }, { "half4",   19, 2, 4, false },
   { "int",     29, 4, 1, false }, { "int2",    30, 4, 2, false },
   { "int3",    31, 4, 3, false }, { "int4",    32, 4, 4, false },
   { "uint",    33, 4, 1, false }, { "uint2",   34, 4, 2, false },
   { "uint3",   35, 4, 3, false }, { "uint4",   36, 4, 4, false },
   { "short",   37, 2, 1, false }, { "short2",  38, 2, 2, false },
   { "short3",  39, 2, 3, false }, { "short4",  40, 2, 4, false },
   { "ushort",  41, 2, 1, false }, { "ushort2", 42, 2, 2, false },
   { "ushort3", 43, 2, 3, false }, { "ushort4", 44, 2, 4, false },
   { "char",    45, 1, 1, false }, { "char2",   46, 1, 2, false },
   { "char3",   47, 1, 3, false }, { "char4",   48, 1, 4, false },
   { "uchar",   49, 1, 1, false }, { "uchar2",  50, 1, 2, false },
   { "uchar3",  51, 1, 3, false }, { "uchar4",  52, 1, 4, false },
   { "bool",    53, 1, 1, true  }, { "bool2",   54, 1, 2, true  },
   { "bool3",   55, 1, 3, true  }, { "bool4",   56, 1, 4, true  },
   { "long",    81, 8, 1, false }, { "long2",   82, 8, 2, false },
   { "long3",   83, 8, 3, false }, { "long4",   84, 8, 4, false },
   { "ulong",   85, 8, 1, false }, { "ulong2",  86, 8, 2, false },
   { "ulong3",  87, 8, 3, false }, { "ulong4",  88, 8, 4, false },
   { "bfloat",  121, 2, 1, false }, { "bfloat2", 122, 2, 2, false },
   { "bfloat3", 123, 2, 3, false }, { "bfloat4", 124, 2, 4, false },
};

static const struct fc_type_desc *
fc_desc_by_name(const char *name)
{
   if (!name)
      return NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(fc_types); i++) {
      if (!strcmp(fc_types[i].air_name, name))
         return &fc_types[i];
   }
   return NULL;
}

static const struct fc_type_desc *
fc_desc_by_mtl(uint32_t type)
{
   for (unsigned i = 0; i < ARRAY_SIZE(fc_types); i++) {
      if (fc_types[i].mtl_type == type)
         return &fc_types[i];
   }
   return NULL;
}

static const struct air_named_md *
fc_named_md(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_named_md; i++) {
      if (!strcmp(m->named_md[i].name, name))
         return &m->named_md[i];
   }
   return NULL;
}

static const char *
fc_md_str(const struct air_md *node, unsigned i)
{
   if (!node || i >= node->num_ops || !node->ops[i] ||
       node->ops[i]->kind != AIR_MD_STRING)
      return NULL;
   return air_md_string(node->ops[i]);
}

static bool
fc_md_int(const struct air_md *node, unsigned i, uint64_t *out)
{
   if (!node || i >= node->num_ops || !node->ops[i] ||
       node->ops[i]->kind != AIR_MD_VALUE)
      return false;
   return air_const_uint(node->ops[i]->value, out);
}

static bool
parse_fc_node(const struct air_md *node, struct air_fc_resolved *out)
{
   if (!node || node->kind != AIR_MD_NODE)
      return false;
   memset(out, 0, sizeof(*out));
   const char *type_str = NULL;
   const char *name_str = NULL;
   for (unsigned k = 0; k < node->num_ops; k++) {
      const char *str = fc_md_str(node, k);
      if (str) {
         if (!type_str)
            type_str = str;
         else
            name_str = str;
         continue;
      }
      uint64_t idx;
      if (fc_md_int(node, k, &idx)) {
         out->index = (uint32_t)idx;
         uint64_t req = 0;
         out->required = fc_md_int(node, k + 1, &req) && req != 0;
         out->name = name_str;
         const struct fc_type_desc *desc = fc_desc_by_name(type_str);
         out->type = desc ? desc->mtl_type : 0;
         return true;
      }
   }
   return false;
}

static unsigned
parse_module_fcs(void *mem_ctx, const struct air_module *m,
                 struct air_fc_resolved **out)
{
   const struct air_named_md *n = fc_named_md(m, "air.function_constants");
   *out = NULL;
   if (!n || !n->num_ops)
      return 0;
   struct air_fc_resolved *arr = rzalloc_array(mem_ctx, struct air_fc_resolved, n->num_ops);
   unsigned num = 0;
   for (unsigned i = 0; i < n->num_ops; i++) {
      struct air_fc_resolved item;
      if (parse_fc_node(n->ops[i], &item)) {
         if (item.name)
            item.name = ralloc_strdup(mem_ctx, item.name);
         arr[num++] = item;
      }
   }
   *out = arr;
   return num;
}

static bool
resolve_fc_values(void *err_ctx, struct air_fc_resolved *decls, unsigned num_decls,
                  const struct air_to_nir_options *options, char *err_buf, size_t err_size)
{
   if (options && options->num_fc_values && !options->fc_values) {
      snprintf(err_buf, err_size,
               "interface: NULL function constant array with count %u",
               options->num_fc_values);
      return false;
   }

   if (options && options->num_fc_values) {
      for (unsigned k = 0; k < options->num_fc_values; k++) {
         const struct air_function_constant_value *v = &options->fc_values[k];
         const struct fc_type_desc *vdesc = fc_desc_by_mtl(v->type);
         if (!vdesc) {
            snprintf(err_buf, err_size,
                     "interface: unsupported function constant MTLDataType %u", v->type);
            return false;
         }
         struct air_fc_resolved *dst = NULL;
         for (unsigned j = 0; j < num_decls; j++) {
            if (v->name) {
               if (decls[j].name && !strcmp(decls[j].name, v->name)) {
                  dst = &decls[j];
                  break;
               }
            } else if (decls[j].index == v->index) {
               dst = &decls[j];
               break;
            }
         }
         if (!dst)
            continue; /* Metal ignores values for constants not declared by this function */

         if (dst->type && dst->type != v->type) {
            snprintf(err_buf, err_size,
                     "interface: function constant '%s' (index %u) expects MTLDataType %u, got %u",
                     dst->name ? dst->name : "(unnamed)", dst->index, dst->type, v->type);
            return false;
         }
         if (!dst->type)
            dst->type = v->type;

         unsigned nbytes = vdesc->scalar_bytes * vdesc->lanes;
         memset(dst->bytes, 0, sizeof(dst->bytes));
         memcpy(dst->bytes, v->bytes, MIN2(nbytes, sizeof(dst->bytes)));
         if (vdesc->is_bool) {
            for (unsigned b = 0; b < vdesc->lanes; b++)
               dst->bytes[b] = dst->bytes[b] ? 1 : 0;
         }
         dst->supplied = true;
      }
   } else if (options && options->constants) {
      for (unsigned k = 0; k < options->num_constants; k++) {
         const struct air_constant_value *v = &options->constants[k];
         for (unsigned j = 0; j < num_decls; j++) {
            if (decls[j].index == v->index) {
               memset(decls[j].bytes, 0, sizeof(decls[j].bytes));
               memcpy(decls[j].bytes, &v->bits, sizeof(v->bits));
               decls[j].supplied = v->supplied;
               break;
            }
         }
      }
   }

   if (options && options->require_function_constants) {
      for (unsigned j = 0; j < num_decls; j++) {
         if (decls[j].required && !decls[j].supplied) {
            snprintf(err_buf, err_size,
                     "interface: required function constant '%s' (index %u) was not supplied",
                     decls[j].name ? decls[j].name : "(unnamed)", decls[j].index);
            return false;
         }
      }
   }
   (void)err_ctx;
   return true;
}

bool
air_fc_resolve(struct air_ctx *c)
{
   c->num_fc_resolved = parse_module_fcs(c->mem_ctx, c->m, &c->fc_resolved);
   char err[256] = {0};
   if (!resolve_fc_values(c->mem_ctx, c->fc_resolved, c->num_fc_resolved,
                          c->options, err, sizeof(err))) {
      air_error(c, "%s", err);
      return false;
   }
   return true;
}

bool
air_fc_resolve_linked(struct air_ctx *c, const struct air_module *m, const struct air_stitch_function *f,
                      struct air_fc_resolved **out, unsigned *num)
{
   const struct air_to_nir_options o = {
      .fc_values = f->fc_values,
      .num_fc_values = f->num_fc_values,
      .require_function_constants = true,
   };
   char err[256] = {0};
   *num = parse_module_fcs(c->mem_ctx, m, out);
   if (!resolve_fc_values(c->mem_ctx, *out, *num, &o, err, sizeof(err))) {
      air_error(c, "%s (the linked function %s)", err, f->name);
      return false;
   }
   return true;
}

bool
air_fc_is_defined(const struct air_ctx *c, unsigned index)
{
   for (unsigned i = 0; i < c->num_fc_resolved; i++) {
      if (c->fc_resolved[i].index == index)
         return c->fc_resolved[i].supplied;
   }
   for (unsigned i = 0; c->options && i < c->options->num_constants; i++) {
      if (c->options->constants[i].index == index)
         return c->options->constants[i].supplied;
   }
   return false;
}

nir_def *
air_fc_load(struct air_ctx *c, struct air_ptr ptr, unsigned comps,
            unsigned bits, bool as_bool)
{
   const struct air_fc_resolved *r = NULL;
   for (unsigned i = 0; i < c->num_fc_resolved; i++) {
      if (c->fc_resolved[i].index == ptr.binding) {
         r = &c->fc_resolved[i];
         break;
      }
   }

   uint8_t fallback[32] = {0};
   const uint8_t *src_bytes = NULL;
   bool supplied = false;
   const char *fcname = NULL;
   bool required = false;

   if (r) {
      src_bytes = r->bytes;
      supplied = r->supplied;
      fcname = r->name;
      required = r->required;
   } else if (c->options && c->options->constants) {
      for (unsigned i = 0; i < c->options->num_constants; i++) {
         if (c->options->constants[i].index == ptr.binding) {
            memcpy(fallback, &c->options->constants[i].bits, sizeof(uint64_t));
            src_bytes = fallback;
            supplied = c->options->constants[i].supplied;
            break;
         }
      }
   }

   if (!src_bytes)
      return air_error(c, "interface: function constant %u has no value", ptr.binding), NULL;

   if (!supplied && !(c->options && c->options->require_function_constants)) {
      air_note(c, "the function constant %s (index %u, %s) is read and no pipeline "
                  "supplied a value, so it was taken as zero",
               fcname ? fcname : "(unnamed)", ptr.binding,
               required ? "i1 true, which Metal obliges a pipeline to supply"
                        : "i1 false, so absent is legal");
   }

   unsigned out_bits = as_bool ? 8 : bits;
   unsigned elem_bytes = out_bits / 8;
   if (elem_bytes == 0 || comps * elem_bytes > sizeof(fallback)) {
      return air_error(c, "interface: a function constant load of %u x %u bits exceeds %zu bytes",
                       comps, out_bits, sizeof(fallback)), NULL;
   }

   uint64_t byte_off = 0;
   if (ptr.offset) {
      if (!nir_src_is_const(nir_src_for_ssa(ptr.offset))) {
         if (comps != 1 || !r || !r->type) {
            return air_error(c, "interface: dynamic offset into function constant %u", ptr.binding), NULL;
         }
         const struct fc_type_desc *desc = fc_desc_by_mtl(r->type);
         if (!desc || desc->scalar_bytes != elem_bytes || desc->lanes == 0)
            return air_error(c, "interface: dynamic offset into function constant %u", ptr.binding), NULL;
         nir_const_value cv[NIR_MAX_VEC_COMPONENTS] = {0};
         for (unsigned i = 0; i < desc->lanes; i++) {
            uint64_t v = 0;
            memcpy(&v, src_bytes + i * elem_bytes, elem_bytes);
            cv[i].u64 = v;
         }
         nir_def *vec = nir_build_imm(&c->b, desc->lanes, out_bits, cv);
         nir_def *idx = nir_udiv_imm(&c->b, ptr.offset, elem_bytes);
         return nir_vector_extract(&c->b, vec, idx);
      }
      byte_off = nir_src_as_uint(nir_src_for_ssa(ptr.offset));
   }

   if (byte_off + (uint64_t)comps * elem_bytes > sizeof(fallback)) {
      return air_error(c, "interface: function constant %u offset %" PRIu64 " out of range",
                       ptr.binding, byte_off), NULL;
   }

   nir_const_value cv[NIR_MAX_VEC_COMPONENTS] = {0};
   for (unsigned i = 0; i < comps; i++) {
      uint64_t v = 0;
      memcpy(&v, src_bytes + byte_off + i * elem_bytes, elem_bytes);
      cv[i].u64 = v;
   }
   return nir_build_imm(&c->b, comps, out_bits, cv);
}

unsigned
air_module_function_constants(void *mem_ctx, const void *bitcode, size_t size,
                              struct air_constant_value **out)
{
   void *ctx = ralloc_context(mem_ctx);
   const char *err = NULL;
   struct air_module *m = air_module_read(ctx, bitcode, size, &err);
   if (out)
      *out = NULL;
   if (!m || !out) {
      ralloc_free(ctx);
      return 0;
   }
   struct air_fc_resolved *decls = NULL;
   unsigned num = parse_module_fcs(ctx, m, &decls);
   if (num) {
      *out = rzalloc_array(mem_ctx, struct air_constant_value, num);
      for (unsigned i = 0; i < num; i++)
         (*out)[i].index = decls[i].index;
   }
   ralloc_free(ctx);
   return num;
}

unsigned
air_module_function_constant_info(void *mem_ctx, const void *bitcode, size_t size,
                                   struct air_function_constant_info **out,
                                   const char **error)
{
   if (out)
      *out = NULL;
   if (error)
      *error = NULL;
   void *ctx = ralloc_context(mem_ctx);
   const char *err = NULL;
   struct air_module *m = air_module_read(ctx, bitcode, size, &err);
   if (!m) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "reader: %s", err ? err : "unreadable");
      ralloc_free(ctx);
      return 0;
   }
   struct air_fc_resolved *decls = NULL;
   unsigned num = parse_module_fcs(ctx, m, &decls);
   if (num && out) {
      *out = rzalloc_array(mem_ctx, struct air_function_constant_info, num);
      for (unsigned i = 0; i < num; i++) {
         (*out)[i].name = decls[i].name ? ralloc_strdup(mem_ctx, decls[i].name) : NULL;
         (*out)[i].index = decls[i].index;
         (*out)[i].type = decls[i].type;
         (*out)[i].required = decls[i].required;
      }
   }
   ralloc_free(ctx);
   return num;
}

nir_shader *
air_to_nir_specialized(void *mem_ctx, const void *bitcode, size_t size,
                       const char *entry_point,
                       const struct air_to_nir_options *options,
                       const nir_shader_compiler_options *nir_options,
                       struct air_shader_info *info,
                       const struct air_function_constant_value *values,
                       unsigned count,
                       const char **error)
{
   struct air_to_nir_options opts = options ? *options : (struct air_to_nir_options){0};
   opts.fc_values = values;
   opts.num_fc_values = count;
   opts.require_function_constants = true;
   return air_to_nir(mem_ctx, bitcode, size, entry_point, &opts, nir_options, info, error);
}

static int
cmp_fc_by_index(const void *a, const void *b)
{
   const struct air_fc_resolved *fa = a;
   const struct air_fc_resolved *fb = b;
   if (fa->index < fb->index)
      return -1;
   if (fa->index > fb->index)
      return 1;
   return 0;
}

static const char *
resolve_entry_name(const struct air_module *m, const char *entry_point, char *err, size_t esize)
{
   static const char *const stage_md[] = {
      "air.vertex", "air.fragment", "air.kernel", "air.visible",
   };
   const struct air_md *entry = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(stage_md); i++) {
      const struct air_named_md *n = fc_named_md(m, stage_md[i]);
      if (n && n->num_ops >= 1 && n->ops[0] && n->ops[0]->kind == AIR_MD_NODE) {
         entry = n->ops[0];
         break;
      }
   }
   if (!entry) {
      snprintf(err, esize, "stage: no entry point metadata");
      return NULL;
   }
   if (!entry->num_ops || !entry->ops[0] || entry->ops[0]->kind != AIR_MD_VALUE ||
       !entry->ops[0]->value || entry->ops[0]->value->kind != AIR_VALUE_FUNCTION) {
      snprintf(err, esize, "stage: entry point metadata without a function");
      return NULL;
   }
   const struct air_function *fn = (const struct air_function *)entry->ops[0]->value;
   const char *name = fn->base.name ? fn->base.name : "";
   if (entry_point && strcmp(entry_point, name) != 0) {
      snprintf(err, esize, "stage: this module's entry point is %s", fn->base.name);
      return NULL;
   }
   return name;
}

bool
air_function_constants_hash(void *mem_ctx, const void *bitcode, size_t size,
                            const char *entry_point,
                            const struct air_function_constant_value *values,
                            unsigned count,
                            uint8_t out_hash[32],
                            const char **error)
{
   if (error)
      *error = NULL;
   if (!bitcode || !size || !out_hash) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "interface: invalid arguments to air_function_constants_hash");
      return false;
   }

   void *ctx = ralloc_context(mem_ctx);
   const char *read_err = NULL;
   struct air_module *m = air_module_read(ctx, bitcode, size, &read_err);
   if (!m) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "reader: %s", read_err ? read_err : "unreadable");
      ralloc_free(ctx);
      return false;
   }

   char err[256] = {0};
   const char *resolved_entry = resolve_entry_name(m, entry_point, err, sizeof(err));
   if (!resolved_entry) {
      if (error)
         *error = ralloc_strdup(mem_ctx, err);
      ralloc_free(ctx);
      return false;
   }

   struct air_fc_resolved *decls = NULL;
   unsigned num = parse_module_fcs(ctx, m, &decls);
   struct air_to_nir_options opts = {
      .fc_values = values,
      .num_fc_values = count,
      .require_function_constants = true,
   };
   if (!resolve_fc_values(ctx, decls, num, &opts, err, sizeof(err))) {
      if (error)
         *error = ralloc_strdup(mem_ctx, err);
      ralloc_free(ctx);
      return false;
   }

   if (num > 1)
      qsort(decls, num, sizeof(*decls), cmp_fc_by_index);

   struct mesa_blake3 b;
   _mesa_blake3_init(&b);
   _mesa_blake3_update(&b, "air-fc-v1", 9);
   uint64_t bc_len = size;
   _mesa_blake3_update(&b, &bc_len, sizeof(bc_len));
   _mesa_blake3_update(&b, bitcode, size);
   _mesa_blake3_update(&b, resolved_entry, strlen(resolved_entry) + 1);
   _mesa_blake3_update(&b, &num, sizeof(num));
   for (unsigned i = 0; i < num; i++) {
      const struct fc_type_desc *desc = fc_desc_by_mtl(decls[i].type);
      uint32_t nbytes = desc ? desc->scalar_bytes * desc->lanes : 0;
      uint8_t sup = decls[i].supplied ? 1 : 0;
      _mesa_blake3_update(&b, &decls[i].index, sizeof(decls[i].index));
      _mesa_blake3_update(&b, &decls[i].type, sizeof(decls[i].type));
      _mesa_blake3_update(&b, &sup, sizeof(sup));
      _mesa_blake3_update(&b, &nbytes, sizeof(nbytes));
      if (nbytes)
         _mesa_blake3_update(&b, decls[i].bytes, MIN2(nbytes, sizeof(decls[i].bytes)));
   }
   _mesa_blake3_final(&b, out_hash);
   ralloc_free(ctx);
   return true;
}
