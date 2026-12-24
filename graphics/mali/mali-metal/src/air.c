/* SPDX-License-Identifier: MIT */
/*
 * Metal shaders: a library's AIR (the LLVM bitcode inside a .metallib, or bare) through the AIR front end
 * (tools/mesa/air: air_to_nir, air_lower_panfrost_nir) into the same Panfrost pipeline the built-in shaders take
 * (src/shaders.c: pan_preprocess_nir, the varying layout, pan_postprocess_nir, the viewport sysvals,
 * pan_shader_compile, pan_shader_prepare_rsd). What comes out is the same struct mm_shader.
 *
 * Linking is by name, as Metal links: a fragment input takes the slot of the vertex output whose AIR name
 * (air.vertex_output / air.fragment_input, "generated(...)" or user(...)) it carries, whatever order the two
 * functions declare them in. A vertex attribute's NIR base is its Metal [[attribute(n)]] index, so the encoder's
 * ATTRIBUTE record n is the vertex descriptor's attribute n.
 *
 * Compiled shaders are cached on disk, under the cache directory the frontend gives nmb_device_open (beside
 * metal2vulkan's own cache), in <cache>/mali-metal/<key>.bin: the key a BLAKE3 hash of everything the binary depends
 * on (the cache version, this compiler's struct sizes, the GPU id, the stage, the bitcode, the entry point, the
 * function constants and, for a fragment function, the vertex function's varying layout and names); the entry a
 * header, the pan_shader_info, the varying layout and the code, with a BLAKE3 hash of the payload that is checked on
 * every load (an entry that does not match is a miss, and is rewritten). Writes go to a temporary file renamed into
 * place, so a reader never sees half an entry.
 *
 * A function's interface (its varyings, resources and own samplers) is kept there too, under a key of its bitcode and
 * its constant values: reading it out of the bitcode takes three passes over the module, 57 ms for each of the hundred
 * variants Core Animation makes of its fixed_frag, on the thread that opens an app.
 *
 * Beside that directory, which starts empty, there is one file of entries made ahead (shaders.pack in the driver's own
 * bundle, or MM_PACK=FILE; tools/ios27/metal2/pack-shaders.py makes it): the same bytes, sorted by key, mapped once.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1 /* dladdr */
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "mm_private.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "compiler/bifrost/bifrost_compile.h"
#include "compiler/pan_nir.h"
#include "lib/pan_blend.h"
#include "lib/pan_shader.h"
#include "nir_air.h"
#include "util/half_float.h"
#include "util/hash_table.h"
#include "util/mesa-blake3.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

/* Bump when what a cache entry holds, or how a binary is made from AIR, changes (a new Mesa pin or patch too). */
#define MM_CACHE_VERSION 11 /* 2: pan_shader_info.ubo_mask is the constant buffers read (M2); 3: constant data;
                            * 4: a fragment function's key holds its targets' formats (framebuffer fetch);
                            * 5: noperspective from the linked fragment function; 6: render functions' device
                            * buffers (the trailer's table and buffer words); 7: fragment functions reserve FAU
                            * words 0-3 (the blend colour); 8: texture size queries through the driver's table
                            * (the trailer's texture word);
                             9: a day's builds left undefined values undefined (air_to_nir.c, fold_scratch);
                            * 11: pan_shader_info.sampler_count is the samplers read, not the textures */
static const char mm_cache_magic[8] = "mmshade1";

struct mm_air_library {
   void *ctx;
   struct mm_device *dev; /* whose cache holds the functions' interfaces, or NULL: none (mm_air_library_set_device) */
   unsigned count;
   const char **names;
   const void **bitcode;
   size_t *size;
};

struct mm_air_function {
   void *ctx;
   const void *bitcode;
   size_t size;
   const char *entry;
   const char *link_name; /* what a shader calls it by, linked (mm_air_function_set_link_name) */
   mesa_shader_stage stage;
   struct air_shader_info info; /* the interface: stage, varyings, attributes, resources */
   struct air_constant_value *constants;
   unsigned num_constants;
   /* specialized (nmb_function_new_specialized): the values, and the hash of (bitcode, entry, values) for the key */
   struct air_function_constant_value *fc_values;
   unsigned num_fc_values;
   bool specialized;
   bool visible; /* MM_VISIBLE: a visible function, held only (stage MESA_SHADER_NONE, no interface) */
   bool reads_position; /* a fragment function that reads its [[position]] (mm_air_lower_position) */
   uint8_t fc_hash[32];
};

/* P5: what a function can read of each constant buffer, by Metal index: its `air.buffer_size` (a `constant T &`), 0
 * where Apple's metadata gives none (a pointer the function indexes, an argument buffer's member) or two resources
 * disagree. A draw that must copy a constant buffer (bound at an offset off 16 bytes) copies that much, not the rest
 * of the buffer: Core Animation binds a 48-byte block deep in a megabyte of uniforms, and the copy of up to 64 KiB
 * from the buffer's own memory was N12.1's render thread (spindump, 10 Dec). *unsized: bit n, constant buffer n has
 * no size of its own (P7: the NIR's extents below give one). Without the mutation's knock-out. */
static void
mm_air_constant_sizes_raw(const struct mm_air_function *fn, uint32_t sizes[MM_MAX_BUFFERS], uint32_t *unsized)
{
   uint32_t seen = 0, constant = 0;
   memset(sizes, 0, MM_MAX_BUFFERS * sizeof(*sizes));
   for (unsigned i = 0; fn && i < fn->info.num_resources; i++) {
      const struct air_resource *r = &fn->info.resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      if (r->index >= MM_MAX_BUFFERS)
         continue;
      const uint32_t size = r->kind == AIR_RESOURCE_CONSTANT_BUFFER ? r->size : 0;
      if (r->kind == AIR_RESOURCE_CONSTANT_BUFFER)
         constant |= 1u << r->index;
      if ((seen >> r->index) & 1) {
         if (sizes[r->index] != size)
            sizes[r->index] = 0;
         continue;
      }
      seen |= 1u << r->index;
      sizes[r->index] = size;
   }
   uint32_t none = 0;
   for (unsigned i = 0; i < MM_MAX_BUFFERS; i++)
      if (!sizes[i])
         none |= 1u << i;
   if (unsized)
      *unsized = constant & none;
}

static void
mm_air_constant_sizes(const struct mm_air_function *fn, uint32_t sizes[MM_MAX_BUFFERS])
{
   mm_air_constant_sizes_raw(fn, sizes, NULL);
   if (mm_ubo_mutation == 1)
      memset(sizes, 0, MM_MAX_BUFFERS * sizeof(*sizes));
}

/* P7: what the function's loads reach of each constant buffer, out of the NIR the Bifrost compiler is handed.
 * Phone 1's P5 spindump (10 Dec): 9 of the 10 constant copies of an idle frame were still "unbounded" -- Core
 * Animation's uniforms reached through a pointer (`constant T *`), which has no air.buffer_size -- each copying 64
 * KiB out of a write-combined buffer: the memcpy was 82-94 % of the render thread at idle. Every load_ubo with a
 * constant offset (or a known range) bounds its buffer; one at a run-time offset with no range leaves the buffer
 * unknown, and its copy as it was. Kept in the cache entry beside the binary (mm_ubo_ext, below), so a pipeline
 * from the cache has it without the NIR; MM_CACHE_VERSION, the key and every entry without it are unchanged. */
struct mm_ubo_ext {
   uint32_t read[MM_MAX_BUFFERS]; /* bytes from the binding's offset that the function's loads reach */
   uint32_t known;                /* bit n: read[n] holds (no load of buffer n at an offset unknown here) */
   char magic[8];
};
static const char mm_ubo_ext_magic[8] = {'m', 'm', 'u', 'b', 'o', 'e', 'x', '1'};

/* How long NIR's table of samplers has to be: to the last one it reads. The compiler gives the number of textures for it,
 * and a function with samplers of its own has more: RenderBox's uber_fragment reads four textures through seventeen. A
 * read through a sampler past the table gives zeros, which was every blur of that function's. */
static unsigned
mm_nir_sampler_count(const nir_shader *nir, const struct air_shader_info *info)
{
   unsigned used = 0, all = 0;
   for (unsigned i = 0; i < info->num_resources; i++)
      if (info->resources[i].kind == AIR_RESOURCE_SAMPLER)
         all = MAX2(all, info->resources[i].index + 1);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            const nir_tex_instr *tex = nir_instr_as_tex(instr);
            /* (Valhall's index has its table's number on top: mm_lower_res_indices) */
            used = MAX2(used, (tex->sampler_index & BITFIELD_MASK(24)) + 1);
            if (nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0 ||
                nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle) >= 0)
               used = MAX2(used, all);
         }
      }
   }
   return MIN2(used, MM_MAX_SAMPLERS);
}

static void
mm_nir_ubo_extents(nir_shader *nir, struct mm_ubo_ext *ext)
{
   uint32_t dynamic = 0;
   memset(ext, 0, sizeof(*ext));
   memcpy(ext->magic, mm_ubo_ext_magic, sizeof(ext->magic));
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo)
               continue;
            if (!nir_src_is_const(intr->src[0])) {
               dynamic = ~0u;
               continue;
            }
            const uint64_t i = nir_src_as_uint(intr->src[0]);
            if (i >= MM_MAX_BUFFERS)
               continue;
            const uint64_t bytes = (uint64_t)intr->def.num_components * DIV_ROUND_UP(intr->def.bit_size, 8);
            uint64_t end;
            if (nir_src_is_const(intr->src[1]))
               end = nir_src_as_uint(intr->src[1]) + bytes;
            else if (nir_intrinsic_range(intr) != ~0u)
               end = (uint64_t)nir_intrinsic_range_base(intr) + nir_intrinsic_range(intr);
            else {
               dynamic |= 1u << i;
               continue;
            }
            ext->read[i] = (uint32_t)MAX2((uint64_t)ext->read[i], MIN2(end, (uint64_t)1 << 16));
         }
      }
   }
   ext->known = BITFIELD_MASK(MM_MAX_BUFFERS) & ~dynamic; /* a buffer no load reads: known, 0 bytes */
}

/* P7: bit n, constant buffer n is read (ubo_mask) and has no air.buffer_size: what the extents are for */
static uint32_t
mm_ubo_ext_wanted(const struct mm_air_function *fn, uint32_t ubo_mask)
{
   uint32_t sizes[MM_MAX_BUFFERS], unsized = 0;
   mm_air_constant_sizes_raw(fn, sizes, &unsized);
   return unsized & ubo_mask;
}

/* P7: the extents at the end of a cached binary's code (before its constant data and trailer), if it has them */
static bool
mm_ubo_ext_find(const struct util_dynarray *binary, uint32_t code_size, struct mm_ubo_ext *ext)
{
   if (code_size < sizeof(*ext) + 4 || code_size > binary->size)
      return false;
   memcpy(ext, (const uint8_t *)binary->data + code_size - sizeof(*ext), sizeof(*ext));
   return !memcmp(ext->magic, mm_ubo_ext_magic, sizeof(ext->magic)) && !(ext->known >> MM_MAX_BUFFERS);
}

/* P8: what a vertex function reaches of each `device` buffer, a vertex at a time. Phone 2's P7 "sync why" (10 Dec):
 * one 4379 KiB plain buffer -- Core Animation's no-copy vertex/index/uniform memory -- still cleaned whole before every
 * submit, idle or not, though no binding was unbounded any more: QuartzCore's fixed_vert_lph_spc reads its vertices
 * out of a `device` buffer by [[vertex_id]] (N5), and a device binding was synced whole, from its offset to the
 * buffer's end. Every access whose offset is k x vertex_id + c (c known, or bounded) bounds its buffer to
 * [kmin x first + cmin, kmax x last + end) for the vertices a draw shades; one at any other offset leaves the buffer
 * unknown and synced whole, as before. Kept beside the binary like mm_ubo_ext (before it: a build that knows only the
 * UBO extents finds them where it looks, and uploads these as code it never reaches). */
struct mm_dev_ext {
   uint32_t kmin[MM_MAX_BUFFERS], kmax[MM_MAX_BUFFERS]; /* bytes per vertex id of the accesses' offsets */
   uint32_t cmin[MM_MAX_BUFFERS], end[MM_MAX_BUFFERS];  /* the least constant part, the furthest byte past k x vid */
   uint32_t known;                                      /* bit n: buffer n bounded so */
   char magic[8];
};
static const char mm_dev_ext_magic[8] = {'m', 'm', 'd', 'e', 'v', 'e', 'x', '1'};

/* s = k x vertex_id + [cmin, cmax], each below 2^30 (an offset is 32 bits: no wrap at any vertex a draw can name) */
static bool
mm_dev_linear(nir_shader *nir, struct hash_table *ht, nir_scalar s, unsigned depth, uint64_t *k, uint64_t *cmin,
              uint64_t *cmax)
{
   const uint64_t cap = 1ull << 30;
   if (depth > 24)
      return false;
   if (nir_scalar_is_const(s)) {
      const uint64_t v = nir_scalar_as_uint(s);
      if (v >= cap)
         return false;
      *k = 0, *cmin = *cmax = v;
      return true;
   }
   if (nir_scalar_is_intrinsic(s) && nir_scalar_intrinsic_op(s) == nir_intrinsic_load_vertex_id) {
      *k = 1, *cmin = *cmax = 0;
      return true;
   }
   if (nir_scalar_is_alu(s)) {
      const nir_op op = nir_scalar_alu_op(s);
      uint64_t k0, l0, h0, k1, l1, h1;
      switch (op) {
      case nir_op_mov:
      case nir_op_u2u32:
      case nir_op_u2u64:
      case nir_op_i2i32:
      case nir_op_i2i64:
         return mm_dev_linear(nir, ht, nir_scalar_chase_alu_src(s, 0), depth + 1, k, cmin, cmax);
      case nir_op_iadd:
         if (!mm_dev_linear(nir, ht, nir_scalar_chase_alu_src(s, 0), depth + 1, &k0, &l0, &h0) ||
             !mm_dev_linear(nir, ht, nir_scalar_chase_alu_src(s, 1), depth + 1, &k1, &l1, &h1) ||
             k0 + k1 >= cap || h0 + h1 >= cap)
            return false;
         *k = k0 + k1, *cmin = l0 + l1, *cmax = h0 + h1;
         return true;
      case nir_op_imul:
      case nir_op_ishl:
         if (!mm_dev_linear(nir, ht, nir_scalar_chase_alu_src(s, 0), depth + 1, &k0, &l0, &h0) ||
             !mm_dev_linear(nir, ht, nir_scalar_chase_alu_src(s, 1), depth + 1, &k1, &l1, &h1))
            break;
         if (op == nir_op_ishl) {
            if (k1 || l1 != h1 || l1 >= 30)
               break;
            k1 = 0, l1 = h1 = 1ull << l1;
         } else if (k0 == 0 && l0 == h0) { /* the constant first: swap */
            uint64_t t;
            t = k0, k0 = k1, k1 = t;
            t = l0, l0 = l1, l1 = t;
            t = h0, h0 = h1, h1 = t;
         }
         if (k1 || l1 != h1 || (l1 && (k0 >= cap / l1 || h0 >= cap / l1)))
            break;
         *k = k0 * l1, *cmin = l0 * l1, *cmax = h0 * l1;
         return true;
      default:
         break;
      }
   }
   /* anything else: a term of its own, bounded by NIR's range analysis or not at all */
   if (s.def->bit_size > 32)
      return false;
   const uint32_t ub = nir_unsigned_upper_bound(nir, ht, s);
   if (ub >= cap)
      return false;
   *k = 0, *cmin = 0, *cmax = ub;
   return true;
}

static void
mm_nir_dev_extents(nir_shader *nir, struct mm_dev_ext *ext)
{
   uint32_t dynamic = 0, seen = 0;
   memset(ext, 0, sizeof(*ext));
   memcpy(ext->magic, mm_dev_ext_magic, sizeof(ext->magic));
   struct hash_table *ht = _mesa_pointer_hash_table_create(NULL);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            nir_src *index, *offset;
            unsigned bytes;
            switch (intr->intrinsic) {
            case nir_intrinsic_load_ssbo:
               index = &intr->src[0], offset = &intr->src[1];
               bytes = intr->def.num_components * DIV_ROUND_UP(intr->def.bit_size, 8);
               break;
            case nir_intrinsic_store_ssbo:
               index = &intr->src[1], offset = &intr->src[2];
               bytes = nir_src_num_components(intr->src[0]) * DIV_ROUND_UP(nir_src_bit_size(intr->src[0]), 8);
               break;
            case nir_intrinsic_ssbo_atomic:
            case nir_intrinsic_ssbo_atomic_swap:
               index = &intr->src[0], offset = &intr->src[1];
               bytes = DIV_ROUND_UP(intr->def.bit_size, 8);
               break;
            case nir_intrinsic_get_ssbo_size:
               continue; /* reads no memory */
            default:
               if (strstr(nir_intrinsic_infos[intr->intrinsic].name, "ssbo"))
                  dynamic = ~0u; /* an SSBO access of a kind not read here: nothing bounded */
               continue;
            }
            if (!nir_src_is_const(*index) || nir_src_as_uint(*index) >= MM_MAX_BUFFERS) {
               dynamic = ~0u;
               continue;
            }
            const unsigned i = nir_src_as_uint(*index);
            uint64_t k, lo, hi;
            if (nir_src_num_components(*offset) != 1 ||
                !mm_dev_linear(nir, ht, nir_get_scalar(offset->ssa, 0), 0, &k, &lo, &hi)) {
               dynamic |= 1u << i;
               continue;
            }
            const uint32_t end = (uint32_t)(hi + bytes);
            if (!(seen & (1u << i))) {
               ext->kmin[i] = ext->kmax[i] = (uint32_t)k;
               ext->cmin[i] = (uint32_t)lo;
               ext->end[i] = end;
               seen |= 1u << i;
            } else {
               ext->kmin[i] = MIN2(ext->kmin[i], (uint32_t)k);
               ext->kmax[i] = MAX2(ext->kmax[i], (uint32_t)k);
               ext->cmin[i] = MIN2(ext->cmin[i], (uint32_t)lo);
               ext->end[i] = MAX2(ext->end[i], end);
            }
         }
      }
   }
   _mesa_hash_table_destroy(ht, NULL);
   ext->known = BITFIELD_MASK(MM_MAX_BUFFERS) & ~dynamic;
}

/* P8: the device extents at the end of a cached binary's code, if it has them */
static bool
mm_dev_ext_find(const struct util_dynarray *binary, uint32_t code_size, struct mm_dev_ext *ext)
{
   if (code_size < sizeof(*ext) + 4 || code_size > binary->size)
      return false;
   memcpy(ext, (const uint8_t *)binary->data + code_size - sizeof(*ext), sizeof(*ext));
   return !memcmp(ext->magic, mm_dev_ext_magic, sizeof(ext->magic)) && !(ext->known >> MM_MAX_BUFFERS);
}

/* The code's size in a cached binary (past it: the extents, the constant data, the trailer), each extent found */
static uint32_t
mm_entry_code(const struct util_dynarray *binary, struct mm_ubo_ext *ubo, bool *has_ubo, struct mm_dev_ext *dev,
              bool *has_dev)
{
   uint32_t csize = 0;
   *has_ubo = *has_dev = false;
   if (binary->size < 20)
      return 0;
   memcpy(&csize, (const uint8_t *)binary->data + binary->size - 8, 4);
   if (csize > binary->size - 20)
      return 0;
   uint32_t code = binary->size - 20 - csize;
   if ((*has_ubo = mm_ubo_ext_find(binary, code, ubo)))
      code -= sizeof(*ubo);
   if ((*has_dev = mm_dev_ext_find(binary, code, dev)))
      code -= sizeof(*dev);
   return code;
}

/* ---- samplers -------------------------------------------------------------------------------------------- */

unsigned
mm_air_function_bindings(const struct mm_air_function *fn, struct mm_air_binding *out, unsigned max)
{
   unsigned n = 0;
   for (unsigned i = 0; fn && i < fn->info.num_resources && n < max; i++) {
      const struct air_resource *r = &fn->info.resources[i];
      struct mm_air_binding b = {.index = r->index, .size = r->size, .air_kind = r->kind, .type_name = r->type_name};
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         b.kind = 0;
         break;
      case AIR_RESOURCE_TEXTURE:
         b.kind = 1;
         b.one_d = r->type_name && strstr(r->type_name, "texture1d");
         break;
      case AIR_RESOURCE_SAMPLER:
         if (r->inline_sampler)
            continue; /* the function's own (constexpr) sampler */
         b.kind = 2;
         break;
      default:
         continue;
      }
      out[n++] = b;
   }
   return n;
}

/* A `constexpr sampler` is a module global holding a state word (air_decode_sampler_state); the translator gives it
 * the sampler index past the API's. Its fields into MTLSamplerDescriptor's values, as air_metal.c's
 * sampler_state_from_air: the word's compare_func is NOT MTLCompareFunction's order (its default, 8, is never). */
bool
mm_air_function_samplers(const struct mm_air_function *fn, uint32_t *api, uint32_t *own,
                         struct mm_own_sampler states[MM_MAX_SAMPLERS])
{
   static const uint32_t address[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = 4,   /* MTLSamplerAddressModeClampToZero */
      [AIR_SAMPLER_CLAMP_TO_EDGE] = 0,   /* ClampToEdge */
      [AIR_SAMPLER_REPEAT] = 2,          /* Repeat */
      [AIR_SAMPLER_MIRRORED_REPEAT] = 3, /* MirrorRepeat */
      [AIR_SAMPLER_CLAMP_TO_BORDER] = 5, /* ClampToBorderColor */
   };
   static const uint32_t compare[] = {0, 1, 3, 4, 6, 2, 5, 7, 0}; /* none, less, ..., always, never */
   *api = *own = 0;
   for (unsigned i = 0; fn && i < fn->info.num_resources; i++) {
      const struct air_resource *r = &fn->info.resources[i];
      if (r->kind != AIR_RESOURCE_SAMPLER)
         continue;
      if (r->index >= (r->inline_sampler ? MM_MAX_SAMPLERS : MM_MAX_TEXTURES)) {
         mm_set_error("mali-metal: not supported: sampler %u of %s (0..%u)", r->index, fn->entry,
                      (r->inline_sampler ? MM_MAX_SAMPLERS : MM_MAX_TEXTURES) - 1);
         return false;
      }
      if (!r->inline_sampler) {
         *api |= 1u << r->index;
         continue;
      }
      const struct air_sampler_state *a = &r->sampler;
      bool ok = a->mag_filter <= AIR_SAMPLER_LINEAR && a->min_filter <= AIR_SAMPLER_LINEAR &&
                a->mip_filter <= AIR_SAMPLER_MIP_LINEAR && a->compare_func < ARRAY_SIZE(compare) &&
                a->border_color <= 2;
      for (unsigned c = 0; c < 3; c++)
         ok = ok && a->address[c] < ARRAY_SIZE(address);
      if (!ok) {
         mm_set_error("mali-metal: not supported: %s's own sampler %u (filters %u/%u/%u, address %u/%u/%u, compare %u, "
                      "border %u)", fn->entry, r->index, a->min_filter, a->mag_filter, a->mip_filter, a->address[0],
                      a->address[1], a->address[2], a->compare_func, a->border_color);
         return false;
      }
      *own |= 1u << r->index;
      states[r->index] = (struct mm_own_sampler){
         .min_filter = a->min_filter, .mag_filter = a->mag_filter, .mip_filter = a->mip_filter,
         .address = {address[a->address[0]], address[a->address[1]], address[a->address[2]]},
         .compare = compare[a->compare_func], .max_anisotropy = a->max_anisotropy ? a->max_anisotropy : 1,
         .border_color = a->border_color, .lod_min = _mesa_half_to_float(a->lod_min),
         .lod_max = _mesa_half_to_float(a->lod_max), .normalized = !a->pixel_coord,
      };
   }
   return true;
}

static const nir_shader_compiler_options *
mm_air_nir_options(mesa_shader_stage stage)
{
   return pan_get_nir_shader_compiler_options(PAN_ARCH, stage == MESA_SHADER_NONE ? MESA_SHADER_FRAGMENT : stage, false);
}

/* ---- libraries and functions ------------------------------------------------------------------------------- */

struct mm_air_library *
mm_air_library_new(const void *bytes, size_t size, bool bare_air)
{
   if (!bytes || !size) {
      mm_set_error("mali-metal: an empty library");
      return NULL;
   }
   void *ctx = ralloc_context(NULL);
   struct mm_air_library *l = rzalloc(ctx, struct mm_air_library);
   l->ctx = ctx;
   void *copy = ralloc_memdup(ctx, bytes, size);
   if (bare_air) {
      /* One module: its entry point is its name. */
      struct air_shader_info info;
      const char *err = NULL;
      struct air_to_nir_options opts = {.interface_only = true, .interface_inline_samplers = true};
      if (!air_to_nir(ctx, copy, size, NULL, &opts, mm_air_nir_options(MESA_SHADER_FRAGMENT), &info, &err)) {
         /* MM_VISIBLE: a module of one visible function is a library of that function (mm_air_function_new) */
         const char *serr = NULL;
         memset(&info, 0, sizeof(info));
         if (mm_switch_visible() && air_module_stage(ctx, copy, size, NULL, &serr) == MESA_SHADER_NONE)
            info.entry_point = air_module_entry_point(ctx, copy, size);
         if (!info.entry_point) {
            mm_set_error("mali-metal: not supported: AIR module: %s", err ? err : "unreadable");
            ralloc_free(ctx);
            return NULL;
         }
      }
      l->count = 1;
      l->names = ralloc_array(ctx, const char *, 1);
      l->bitcode = ralloc_array(ctx, const void *, 1);
      l->size = ralloc_array(ctx, size_t, 1);
      l->names[0] = ralloc_strdup(ctx, info.entry_point);
      l->bitcode[0] = copy;
      l->size[0] = size;
      return l;
   }
   struct air_metallib lib;
   const char *err = NULL;
   if (!air_metallib_parse(ctx, copy, size, &lib, &err)) {
      mm_set_error("mali-metal: not supported: metallib: %s", err ? err : "unreadable");
      ralloc_free(ctx);
      return NULL;
   }
   l->count = lib.num_functions;
   l->names = ralloc_array(ctx, const char *, lib.num_functions);
   l->bitcode = ralloc_array(ctx, const void *, lib.num_functions);
   l->size = ralloc_array(ctx, size_t, lib.num_functions);
   for (unsigned i = 0; i < lib.num_functions; i++) {
      l->names[i] = lib.functions[i].name;
      l->bitcode[i] = lib.functions[i].bitcode;
      l->size[i] = lib.functions[i].bitcode_size;
   }
   return l;
}

void
mm_air_library_destroy(struct mm_air_library *l)
{
   if (l)
      ralloc_free(l->ctx);
}

unsigned
mm_air_library_count(const struct mm_air_library *l)
{
   return l->count;
}

const char *
mm_air_library_name(const struct mm_air_library *l, unsigned i)
{
   return i < l->count ? l->names[i] : NULL;
}

/* Metal's [[position]] in a fragment function is the pixel's centre, (x + 0.5, y + 0.5) at sample rate off: the
 * translator says so (pixel_center_integer false), and Bifrost's postprocess turns load_frag_coord into the pixel's
 * integer coordinate, expecting the centre to have been added already (PanVK runs nir_lower_wpos_center for that).
 * Without it a fragment function reads a position half a pixel up and left of the centre: Core Animation's path
 * coverage (path_rect_frag, path_cubic_frag) takes a row's coverage as the overlap of [y, y + 1] with the edge's span
 * from y = pos.y, and adds its glyphs into the wrong rows, smeared sideways. */
bool
mm_air_lower_position(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_FRAGMENT || nir->info.fs.pixel_center_integer)
      return false;
   bool progress = false;
   NIR_PASS(progress, nir, nir_lower_wpos_center);
   return progress;
}

/* Clip distance planes written by the vertex function become fragment inputs: any lane with distance < 0.0f demotes
 * the fragment so the rasterized primitive is clipped cleanly without hardware clip-plane registers on Bifrost v6. */
bool
mm_air_lower_clip_distance(nir_shader *nir, const struct pan_varying_layout *vs_layout)
{
   if (nir->info.stage != MESA_SHADER_FRAGMENT || !vs_layout)
      return false;
   const gl_varying_slot slots[2] = {VARYING_SLOT_CLIP_DIST0, VARYING_SLOT_CLIP_DIST1};
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *kill = NULL;
   for (unsigned s = 0; s < ARRAY_SIZE(slots); s++) {
      const struct pan_varying_slot *vs = pan_varying_layout_find_slot(vs_layout, slots[s]);
      if (!vs || !vs->ncomps)
         continue;
      nir_variable *var =
         nir_variable_create(nir, nir_var_shader_in, glsl_vector_type(GLSL_TYPE_FLOAT, vs->ncomps),
                             s ? "clip_distance_1" : "clip_distance");
      var->data.location = slots[s];
      var->data.interpolation = INTERP_MODE_SMOOTH;
      var->data.driver_location = nir->num_inputs++;
      nir_def *v = nir_load_var(&b, var);
      for (unsigned c = 0; c < vs->ncomps; c++) {
         nir_def *neg = nir_flt_imm(&b, nir_channel(&b, v, c), 0.0f);
         kill = kill ? nir_ior(&b, kill, neg) : neg;
      }
   }
   if (!kill)
      return false;
   nir_demote_if(&b, kill);
   nir_progress(true, impl, nir_metadata_control_flow);
   return true;
}

/* The bytes kept under a key, in the pack or the cache's directory (the disk cache, below). *owned: to be freed. */
static const void *mm_entry_read(const struct mm_device *dev, const blake3_hash key, size_t *size, void **owned);
static bool mm_entry_write(const struct mm_device *dev, const blake3_hash key, const struct iovec *parts, int count);

/* ---- a function's interface, kept ---------------------------------------------------------------------------- */

/* Bump when what the translator says of an interface, or how it is kept, changes. */
#define MM_IFACE_VERSION 1
static const char mm_iface_magic[8] = "mmiface1";

/* What follows it: the constants, the resources, the varyings, the attributes, and their strings. A pointer to a string
 * is kept as its place in the strings plus one, 0 for NULL. */
struct mm_iface_header {
   char magic[8];
   uint32_t version, size; /* of all that follows the header */
   blake3_hash key;
   blake3_hash sum; /* of what follows the header */
   struct air_shader_info info; /* its pointers NULL */
   uint32_t num_constants, strings;
   uint8_t fc_hash[32];
   bool reads_position;
};

static void
mm_iface_key(const struct mm_air_function *f, blake3_hash key)
{
   const uint32_t sizes[] = {MM_IFACE_VERSION, sizeof(struct mm_iface_header), sizeof(struct air_constant_value),
                             sizeof(struct air_resource), sizeof(struct air_varying),
                             sizeof(struct air_vertex_attribute), PAN_ARCH, f->specialized, f->num_fc_values};
   struct mesa_blake3 b;
   _mesa_blake3_init(&b);
   _mesa_blake3_update(&b, "mali-metal interface", 20);
   _mesa_blake3_update(&b, sizes, sizeof(sizes));
   _mesa_blake3_update(&b, f->entry, strlen(f->entry) + 1);
   for (unsigned i = 0; i < f->num_fc_values; i++) {
      const struct air_function_constant_value *v = &f->fc_values[i];
      const uint32_t w[3] = {v->index, v->type, v->name != NULL};
      _mesa_blake3_update(&b, w, sizeof(w));
      if (v->name)
         _mesa_blake3_update(&b, v->name, strlen(v->name) + 1);
      _mesa_blake3_update(&b, v->bytes, sizeof(v->bytes));
   }
   _mesa_blake3_update(&b, f->bitcode, f->size);
   _mesa_blake3_final(&b, key);
}

static const char *
mm_iface_keep(struct util_dynarray *strings, const char *s)
{
   if (!s)
      return NULL;
   const uintptr_t at = strings->size + 1;
   util_dynarray_append_array(strings, char, s, strlen(s) + 1);
   return (const char *)at;
}

/* A kept string's place back into a pointer; false: outside the strings (which end in a zero). */
static bool
mm_iface_string(const char **s, const char *strings, uint32_t size)
{
   const uintptr_t at = (uintptr_t)*s;
   if (at > size)
      return false;
   *s = at ? strings + at - 1 : NULL;
   return true;
}

static bool
mm_iface_load(struct mm_device *dev, struct mm_air_function *f, const blake3_hash key)
{
   size_t size;
   void *owned;
   const uint8_t *entry = mm_entry_read(dev, key, &size, &owned);
   struct mm_iface_header h;
   bool ok = entry && size > sizeof(h);
   if (ok) {
      memcpy(&h, entry, sizeof(h));
      ok = !memcmp(h.magic, mm_iface_magic, sizeof(h.magic)) && h.version == MM_IFACE_VERSION &&
           h.size == size - sizeof(h) && !memcmp(h.key, key, sizeof(blake3_hash));
   }
   if (ok) {
      blake3_hash sum;
      _mesa_blake3_compute(entry + sizeof(h), h.size, sum);
      const uint64_t need = (uint64_t)h.num_constants * sizeof(struct air_constant_value) +
                            (uint64_t)h.info.num_resources * sizeof(struct air_resource) +
                            (uint64_t)h.info.num_varyings * sizeof(struct air_varying) +
                            (uint64_t)h.info.num_vertex_attributes * sizeof(struct air_vertex_attribute) + h.strings;
      ok = need == h.size && !memcmp(sum, h.sum, sizeof(sum)) && (!h.strings || !entry[size - 1]);
   }
   if (ok) {
      /* one copy, aligned as malloc's: the tables are each a multiple of their own alignment, widest first */
      uint8_t *at = ralloc_size(f->ctx, h.size + 1);
      memcpy(at, entry + sizeof(h), h.size);
      const char *strings = (const char *)at + h.size - h.strings;
      f->info = h.info;
      f->constants = (struct air_constant_value *)at;
      f->num_constants = h.num_constants;
      at += h.num_constants * sizeof(struct air_constant_value);
      f->info.resources = (struct air_resource *)at;
      at += h.info.num_resources * sizeof(struct air_resource);
      f->info.varyings = (struct air_varying *)at;
      at += h.info.num_varyings * sizeof(struct air_varying);
      f->info.vertex_attributes = (struct air_vertex_attribute *)at;
      for (unsigned i = 0; i < h.info.num_resources; i++)
         ok = ok && mm_iface_string(&f->info.resources[i].name, strings, h.strings) &&
              mm_iface_string(&f->info.resources[i].type_name, strings, h.strings);
      for (unsigned i = 0; i < h.info.num_varyings; i++)
         ok = ok && mm_iface_string(&f->info.varyings[i].name, strings, h.strings);
      for (unsigned i = 0; i < h.info.num_vertex_attributes; i++)
         ok = ok && mm_iface_string(&f->info.vertex_attributes[i].name, strings, h.strings) &&
              mm_iface_string(&f->info.vertex_attributes[i].type_name, strings, h.strings) &&
              mm_iface_string(&f->info.vertex_attributes[i].function_constant, strings, h.strings);
      f->info.entry_point = f->entry;
      f->stage = h.info.stage;
      f->reads_position = h.reads_position;
      memcpy(f->fc_hash, h.fc_hash, sizeof(f->fc_hash));
      if (!ok) {
         memset(&f->info, 0, sizeof(f->info));
         f->constants = NULL;
         f->num_constants = 0;
      }
   }
   free(owned);
   return ok;
}

static void
mm_iface_store(struct mm_device *dev, const struct mm_air_function *f, const blake3_hash key)
{
   struct util_dynarray strings;
   util_dynarray_init(&strings, NULL);
   void *ctx = ralloc_context(NULL);
   const size_t nr = f->info.num_resources, nv = f->info.num_varyings, na = f->info.num_vertex_attributes;
   struct air_resource *r = ralloc_memdup(ctx, f->info.resources, nr * sizeof(*r));
   struct air_varying *v = ralloc_memdup(ctx, f->info.varyings, nv * sizeof(*v));
   struct air_vertex_attribute *a = ralloc_memdup(ctx, f->info.vertex_attributes, na * sizeof(*a));
   for (unsigned i = 0; i < nr; i++) {
      r[i].name = mm_iface_keep(&strings, r[i].name);
      r[i].type_name = mm_iface_keep(&strings, r[i].type_name);
   }
   for (unsigned i = 0; i < nv; i++)
      v[i].name = mm_iface_keep(&strings, v[i].name);
   for (unsigned i = 0; i < na; i++) {
      a[i].name = mm_iface_keep(&strings, a[i].name);
      a[i].type_name = mm_iface_keep(&strings, a[i].type_name);
      a[i].function_constant = mm_iface_keep(&strings, a[i].function_constant);
   }
   struct mm_iface_header h;
   memset(&h, 0, sizeof(h));
   memcpy(h.magic, mm_iface_magic, sizeof(h.magic));
   h.version = MM_IFACE_VERSION;
   memcpy(h.key, key, sizeof(blake3_hash));
   h.info = f->info;
   h.info.entry_point = NULL;
   h.info.resources = NULL;
   h.info.varyings = NULL;
   h.info.vertex_attributes = NULL;
   h.info.notes = NULL; /* for the translator's own reports */
   h.info.num_notes = 0;
   h.info.constant_data = NULL;
   h.info.constant_data_size = 0;
   h.num_constants = f->num_constants;
   h.strings = strings.size;
   memcpy(h.fc_hash, f->fc_hash, sizeof(h.fc_hash));
   h.reads_position = f->reads_position;
   const struct iovec part[] = {
      {&h, sizeof(h)},
      {f->constants, f->num_constants * sizeof(*f->constants)},
      {r, nr * sizeof(*r)},
      {v, nv * sizeof(*v)},
      {a, na * sizeof(*a)},
      {strings.data, strings.size},
   };
   struct mesa_blake3 b;
   _mesa_blake3_init(&b);
   for (unsigned i = 1; i < ARRAY_SIZE(part); i++) {
      if (part[i].iov_len)
         _mesa_blake3_update(&b, part[i].iov_base, part[i].iov_len);
      h.size += part[i].iov_len;
   }
   _mesa_blake3_final(&b, h.sum);
   mm_entry_write(dev, key, part, ARRAY_SIZE(part));
   util_dynarray_fini(&strings);
   ralloc_free(ctx);
}

void
mm_air_library_set_device(struct mm_air_library *l, struct mm_device *dev)
{
   l->dev = dev;
}

/* The function `name`, with these constant values (`specialized`) or with none given. */
static struct mm_air_function *
mm_air_function_make(const struct mm_air_library *l, const char *name, const struct mm_function_constant *values,
                     unsigned count, bool specialized)
{
   unsigned i = 0;
   while (i < l->count && (!name || strcmp(l->names[i], name)))
      i++;
   if (i == l->count) {
      mm_set_error("mali-metal: no function \"%s\" in the library", name ? name : "(null)");
      return NULL;
   }
   void *ctx = ralloc_context(NULL);
   struct mm_air_function *f = rzalloc(ctx, struct mm_air_function);
   f->ctx = ctx;
   f->bitcode = ralloc_memdup(ctx, l->bitcode[i], l->size[i]); /* a function outlives its library */
   f->size = l->size[i];
   f->entry = ralloc_strdup(ctx, l->names[i]);
   if (specialized) {
      f->fc_values = rzalloc_array(ctx, struct air_function_constant_value, count ? count : 1);
      for (unsigned n = 0; n < count; n++) {
         f->fc_values[n].index = values[n].index;
         f->fc_values[n].name = values[n].name ? ralloc_strdup(ctx, values[n].name) : NULL;
         f->fc_values[n].type = values[n].type;
         memcpy(f->fc_values[n].bytes, values[n].bytes, sizeof(f->fc_values[n].bytes));
      }
      f->num_fc_values = count;
      f->specialized = true;
   }
   blake3_hash key;
   const bool kept = l->dev && mm_device_keeps(l->dev);
   if (kept) {
      mm_iface_key(f, key);
      if (mm_iface_load(l->dev, f, key))
         return f;
   }

   const char *err = NULL;
   struct air_to_nir_options opts = {.interface_only = true, .interface_inline_samplers = true};
   nir_shader *iface =
      air_to_nir(ctx, f->bitcode, f->size, f->entry, &opts, mm_air_nir_options(MESA_SHADER_FRAGMENT), &f->info, &err);
   if (!iface) {
      /* MM_VISIBLE: a visible function ([[visible]], [[stitchable]]: no stage, no interface) is one to hold, as
       * Metal's MTLFunctionTypeVisible is: what a library hands out and a stitched library names. No pipeline is
       * made of one (each refuses by the stage); a stitched kernel is a module of its own, which holds their code. */
      const char *serr = NULL;
      if (mm_switch_visible() && air_module_stage(ctx, f->bitcode, f->size, NULL, &serr) == MESA_SHADER_NONE) {
         memset(&f->info, 0, sizeof(f->info));
         f->info.stage = MESA_SHADER_NONE;
         f->visible = true;
      } else {
         mm_set_error("mali-metal: not supported: function %s: %s", f->entry, err ? err : "unreadable");
         ralloc_free(ctx);
         return NULL;
      }
   }
   f->stage = f->info.stage;
   if (!f->visible) {
      f->reads_position =
         f->stage == MESA_SHADER_FRAGMENT && BITSET_TEST(iface->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
      /* Function constants: the module's own list, each at zero until nmb_function_new_specialized (M2) gives values. */
      f->num_constants = air_module_function_constants(ctx, f->bitcode, f->size, &f->constants);
   }
   if (specialized) {
      /* air_function_constants_hash checks what Metal checks: every required constant set, each value's type */
      bool ok = air_function_constants_hash(ctx, f->bitcode, f->size, f->entry, f->fc_values, count, f->fc_hash, &err);
      /* The interface is the one these values give: a varying, a target or a resource under a predicate is there or
       * not by them (the one above is read with every constant at zero), and a pipeline links by it. */
      struct air_shader_info info;
      if (ok && !f->visible) {
         ok = air_to_nir_specialized(ctx, f->bitcode, f->size, f->entry, &opts,
                                     mm_air_nir_options(MESA_SHADER_FRAGMENT), &info, f->fc_values, count,
                                     &err) != NULL;
         if (ok)
            f->info = info;
      }
      if (!ok) {
         mm_set_error("mali-metal: not supported: function %s with %u constant values: %s", f->entry, count,
                      err ? err : "refused");
         mm_air_function_destroy(f);
         return NULL;
      }
   }
   if (kept && !f->visible)
      mm_iface_store(l->dev, f, key);
   return f;
}

struct mm_air_function *
mm_air_function_new(const struct mm_air_library *l, const char *name)
{
   return mm_air_function_make(l, name, NULL, 0, false);
}

struct mm_air_function *
mm_air_function_specialize(const struct mm_air_library *l, const char *name, const struct mm_function_constant *values,
                           unsigned count)
{
   return mm_air_function_make(l, name, values, count, true);
}

unsigned
mm_air_function_constant_count(const struct mm_air_function *f)
{
   return f->num_constants;
}

void
mm_air_function_destroy(struct mm_air_function *f)
{
   if (f)
      ralloc_free(f->ctx);
}

void
mm_air_function_set_link_name(struct mm_air_function *f, const char *name)
{
   f->link_name = name && *name && strcmp(name, f->entry) ? ralloc_strdup(f->ctx, name) : NULL;
}

const char *
mm_air_function_name(const struct mm_air_function *f)
{
   return f && f->entry ? f->entry : "?";
}

uint64_t
mm_air_function_type(const struct mm_air_function *f)
{
   switch (f->stage) {
   case MESA_SHADER_VERTEX:
      return 1; /* MTLFunctionTypeVertex */
   case MESA_SHADER_FRAGMENT:
      return 2;
   case MESA_SHADER_COMPUTE:
      return 3; /* MTLFunctionTypeKernel */
   default:
      return f->visible ? 5 /* MTLFunctionTypeVisible */ : 0;
   }
}

/* ---- the disk cache ---------------------------------------------------------------------------------------- */

struct mm_cache_header {
   char magic[8];
   uint32_t version, info_size, layout_size, code_size;
   blake3_hash key;
   blake3_hash sum; /* of what follows the header */
};

void
mm_device_set_cache(struct mm_device *dev, const char *dir)
{
   dev->cache[0] = 0;
   if (!dir || !*dir)
      return;
   char path[sizeof(dev->cache)];
   if (snprintf(path, sizeof(path), "%s/mali-metal", dir) >= (int)sizeof(path))
      return;
   if (mkdir(path, 0755) != 0 && errno != EEXIST)
      return;
   memcpy(dev->cache, path, sizeof(path));
}

/* The entries made ahead: "mmpack01", their count, then for each its key, place and size, sorted by key, then the
 * entries, each the bytes a file of the directory would have. */
struct mm_pack_entry {
   blake3_hash key;
   uint64_t at, size;
};
struct mm_pack_header {
   char magic[8];
   uint64_t count;
   struct mm_pack_entry entries[];
};
static const char mm_pack_magic[8] = "mmpack01";
static const struct mm_pack_header *mm_pack;
static size_t mm_pack_size;

static void
mm_pack_open(void)
{
   char path[1024];
   const char *named = getenv("MM_PACK");
   Dl_info me;
   if (named && *named) {
      if (snprintf(path, sizeof(path), "%s", named) >= (int)sizeof(path))
         return;
   } else {
      if (!dladdr((const void *)mm_pack_open, &me) || !me.dli_fname)
         return;
      const char *slash = strrchr(me.dli_fname, '/');
      if (!slash || snprintf(path, sizeof(path), "%.*s/shaders.pack", (int)(slash - me.dli_fname), me.dli_fname) >=
                       (int)sizeof(path))
         return;
   }
   const int fd = open(path, O_RDONLY | O_CLOEXEC);
   if (fd < 0) {
      if (errno != ENOENT)
         mm_log("mali-metal: no programs made ahead: %s: %s", path, strerror(errno));
      return;
   }
   struct stat st;
   if (fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(struct mm_pack_header)) {
      const struct mm_pack_header *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (p != MAP_FAILED) {
         if (!memcmp(p->magic, mm_pack_magic, sizeof(p->magic)) &&
             p->count <= (st.st_size - sizeof(*p)) / sizeof(p->entries[0])) {
            mm_pack = p;
            mm_pack_size = st.st_size;
            if (getenv("MM_JOURNAL"))
               mm_log("mali-metal: %llu programs made ahead in %s", (unsigned long long)p->count, path);
         } else {
            mm_log("mali-metal: %s is not a pack of programs", path);
            munmap((void *)p, st.st_size);
         }
      } else {
         mm_log("mali-metal: no programs made ahead: %s: %s", path, strerror(errno));
      }
   }
   close(fd);
}

static const void *
mm_pack_find(const blake3_hash key, size_t *size)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;
   pthread_once(&once, mm_pack_open);
   uint64_t low = 0, high = mm_pack ? mm_pack->count : 0;
   while (low < high) {
      const uint64_t mid = low + (high - low) / 2;
      const struct mm_pack_entry *e = &mm_pack->entries[mid];
      const int order = memcmp(key, e->key, sizeof(blake3_hash));
      if (!order) {
         if (e->at > mm_pack_size || e->size > mm_pack_size - e->at)
            return NULL;
         *size = e->size;
         return (const uint8_t *)mm_pack + e->at;
      }
      if (order < 0)
         high = mid;
      else
         low = mid + 1;
   }
   return NULL;
}

bool
mm_device_keeps(const struct mm_device *dev)
{
   size_t size;
   static const blake3_hash none;
   mm_pack_find(none, &size); /* the pack opened */
   return dev->cache[0] || mm_pack;
}

static void
mm_cache_path(const struct mm_device *dev, const blake3_hash key, char *out, size_t size)
{
   char hex[BLAKE3_HEX_LEN];
   _mesa_blake3_format(hex, key);
   snprintf(out, size, "%s/%s.bin", dev->cache, hex);
}

/* The directory's first: an entry is written there when the pack's is of another version. */
static const void *
mm_entry_read(const struct mm_device *dev, const blake3_hash key, size_t *size, void **owned)
{
   *owned = NULL;
   if (dev->cache[0]) {
      char path[600];
      mm_cache_path(dev, key, path, sizeof(path));
      const int fd = open(path, O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
         struct stat st;
         void *bytes = NULL;
         if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (64 << 20) && (bytes = malloc(st.st_size)) &&
             read(fd, bytes, st.st_size) == st.st_size) {
            close(fd);
            *size = st.st_size;
            return *owned = bytes;
         }
         free(bytes);
         close(fd);
      }
   }
   return mm_pack_find(key, size);
}

static bool
mm_entry_write(const struct mm_device *dev, const blake3_hash key, const struct iovec *parts, int count)
{
   if (!dev->cache[0])
      return false;
   char path[600], tmp[640];
   mm_cache_path(dev, key, path, sizeof(path));
   /* the process's and this store's: two threads storing one key (pipelines are made on several) write two files */
   static unsigned stores;
   snprintf(tmp, sizeof(tmp), "%s.%d.%u.tmp", path, (int)getpid(), __atomic_add_fetch(&stores, 1, __ATOMIC_RELAXED));
   FILE *f = fopen(tmp, "wb");
   if (!f)
      return false;
   bool ok = true;
   for (int i = 0; ok && i < count; i++)
      ok = !parts[i].iov_len || fwrite(parts[i].iov_base, parts[i].iov_len, 1, f) == 1;
   ok = fclose(f) == 0 && ok;
   ok = ok && rename(tmp, path) == 0;
   if (!ok)
      unlink(tmp);
   return ok;
}

static bool
mm_cache_load(struct mm_device *dev, const blake3_hash key, struct pan_shader_info *info,
              struct pan_varying_layout *layout, struct util_dynarray *code)
{
   size_t size;
   void *owned;
   const uint8_t *entry = mm_entry_read(dev, key, &size, &owned);
   const size_t fixed = sizeof(struct mm_cache_header) + sizeof(*info) + sizeof(*layout);
   struct mm_cache_header h;
   bool ok = entry && size > fixed;
   if (ok) {
      memcpy(&h, entry, sizeof(h));
      ok = !memcmp(h.magic, mm_cache_magic, sizeof(h.magic)) && h.version == MM_CACHE_VERSION &&
           h.info_size == sizeof(*info) && h.layout_size == sizeof(*layout) && h.code_size == size - fixed &&
           !memcmp(h.key, key, sizeof(blake3_hash));
   }
   if (ok) {
      blake3_hash sum;
      _mesa_blake3_compute(entry + sizeof(h), size - sizeof(h), sum);
      ok = !memcmp(sum, h.sum, sizeof(sum));
   }
   if (ok) {
      memcpy(info, entry + sizeof(h), sizeof(*info));
      memcpy(layout, entry + sizeof(h) + sizeof(*info), sizeof(*layout));
      util_dynarray_append_array(code, uint8_t, entry + fixed, h.code_size);
      dev->cache_hits++;
   } else {
      memset(info, 0, sizeof(*info));
      memset(layout, 0, sizeof(*layout));
   }
   free(owned);
   return ok;
}

static void
mm_cache_store(struct mm_device *dev, const blake3_hash key, const struct pan_shader_info *info,
               const struct pan_varying_layout *layout, const struct util_dynarray *code)
{
   struct mm_cache_header h = {
      .version = MM_CACHE_VERSION,
      .info_size = sizeof(*info),
      .layout_size = sizeof(*layout),
      .code_size = code->size,
   };
   memcpy(h.magic, mm_cache_magic, sizeof(h.magic));
   memcpy(h.key, key, sizeof(blake3_hash));
   struct mesa_blake3 b;
   _mesa_blake3_init(&b);
   _mesa_blake3_update(&b, info, sizeof(*info));
   _mesa_blake3_update(&b, layout, sizeof(*layout));
   _mesa_blake3_update(&b, code->data, code->size);
   _mesa_blake3_final(&b, h.sum);
   const struct iovec part[] = {
      {&h, sizeof(h)}, {(void *)info, sizeof(*info)}, {(void *)layout, sizeof(*layout)}, {code->data, code->size}};
   if (mm_entry_write(dev, key, part, ARRAY_SIZE(part)))
      dev->cache_stores++;
}

/* ---- compiling ------------------------------------------------------------------------------------------- */

static uint64_t
mm_now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

/* A function the cache did not have, and what its compile took: a program waits for it, a frame may */
static void
mm_built(const char *entry, uint64_t began)
{
   const uint64_t ms = mm_now_ms() - began;
   if (ms >= 5)
      mm_log("mali-metal: built %s in %llu ms", entry, (unsigned long long)ms);
}

static bool
lower_viewport(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   unsigned offset;
   if (intr->intrinsic == nir_intrinsic_load_viewport_scale)
      offset = 0;
   else if (intr->intrinsic == nir_intrinsic_load_viewport_offset)
      offset = 16;
   else if (intr->intrinsic == nir_intrinsic_load_raw_vertex_offset_pan)
      offset = 12; /* [[vertex_id]] on v6: the hardware's id from the job's offset_start, plus offset_start */
   else if (intr->intrinsic == nir_intrinsic_load_base_instance)
      offset = 28; /* [[instance_id]] and [[base_instance]]: Metal's instance id counts from the base instance */
   else
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_load_push_constant(b, intr->def.num_components, intr->def.bit_size,
                                                      nir_imm_int(b, offset)));
   return true;
}

/* Framebuffer fetch (Metal's `[[color(n)]]`): Bifrost reads the tile buffer with LD_TILE, converting from target n's
 * format by the descriptor load_rt_conversion_pan asks for. The pipeline knows its targets' formats, so the
 * descriptor is an immediate, as Gallium's RT_CONVERSION sysval holds it (pan_blend_get_internal_desc's high word).
 * A fetch of a target the pipeline does not have is refused by name rather than read as format NONE. */
struct mm_rt_conv {
   const enum pipe_format *rt_formats;
   int missing; /* the target asked for that the pipeline lacks, -1: none */
};

static bool
lower_rt_conversion(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct mm_rt_conv *conv = data;
   if (intr->intrinsic != nir_intrinsic_load_rt_conversion_pan)
      return false;
   const unsigned rt = nir_intrinsic_base(intr);
   const unsigned size = nir_alu_type_get_type_size(nir_intrinsic_src_type(intr));
   if (rt >= MM_MAX_COLORS || !conv->rt_formats || conv->rt_formats[rt] == PIPE_FORMAT_NONE) {
      conv->missing = (int)rt;
      return false;
   }
   b->cursor = nir_before_instr(&intr->instr);
   const uint32_t word = (uint32_t)(GENX(pan_blend_get_internal_desc)(conv->rt_formats[rt], rt, size, false) >> 32);
   nir_def_replace(&intr->def, nir_imm_int(b, (int)word));
   return true;
}

/* Metal's SIMD-group functions (simd_sum, simd_ballot, simd_shuffle, quad_*...) as NIR has them. */
static bool
mm_simd_group_intrinsic(nir_intrinsic_op op)
{
   switch (op) {
   case nir_intrinsic_load_subgroup_size:
   case nir_intrinsic_load_subgroup_invocation:
   case nir_intrinsic_load_subgroup_id:
   case nir_intrinsic_load_num_subgroups:
   case nir_intrinsic_ballot:
   case nir_intrinsic_ballot_relaxed:
   case nir_intrinsic_vote_all:
   case nir_intrinsic_vote_any:
   case nir_intrinsic_vote_feq:
   case nir_intrinsic_vote_ieq:
   case nir_intrinsic_elect:
   case nir_intrinsic_read_invocation:
   case nir_intrinsic_read_first_invocation:
   case nir_intrinsic_shuffle:
   case nir_intrinsic_shuffle_up:
   case nir_intrinsic_shuffle_down:
   case nir_intrinsic_shuffle_xor:
   case nir_intrinsic_reduce:
   case nir_intrinsic_inclusive_scan:
   case nir_intrinsic_exclusive_scan:
   case nir_intrinsic_quad_broadcast:
   case nir_intrinsic_quad_swap_horizontal:
   case nir_intrinsic_quad_swap_vertical:
   case nir_intrinsic_quad_swap_diagonal:
      return true;
   default:
      return false;
   }
}

/* What this path does not bind yet, found before the Bifrost compiler asserts on it: refused instead. Constant
 * buffers are bound (the encoder's uniform buffer table, by Metal buffer index): *ubo_mask is the ones read. */
static const char *
mm_air_unsupported(nir_shader *nir, uint32_t *ubo_mask)
{
   *ubo_mask = 0;
   /* MM_VISIBLE: a kernel's stores to and loads from 2D textures are attribute images the dispatch binds
    * (mm_pass_dispatch); every other image operation, and an image in a vertex or fragment function, refuses */
   const bool images = nir->info.stage == MESA_SHADER_COMPUTE && mm_switch_visible();
   if (nir->info.num_images && !images)
      return "texture writes and read-write textures (v6 has them as attribute images, which the encoder does not "
             "bind)";
   if (nir->info.num_ssbos)
      return "device buffers left after their lowering to the driver's table";
   if (nir->info.num_ubos > MM_MAX_BUFFERS)
      return "a constant buffer past Metal's 31";
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (mm_simd_group_intrinsic(intr->intrinsic))
                  return "SIMD-group functions (Bifrost's groups are 4 threads, and a kernel written for Apple's 32 "
                         "sizes its arrays by that)";
               if (nir_intrinsic_infos[intr->intrinsic].name &&
                   strstr(nir_intrinsic_infos[intr->intrinsic].name, "image")) {
                  if (!images)
                     return nir->info.stage == MESA_SHADER_COMPUTE
                               ? "texture writes and read-write textures (v6 has them as attribute images, which the "
                                 "encoder does not bind; MM_VISIBLE=1 turns a kernel's on)"
                               : "texture writes and read-write textures (v6 has them as attribute images, which the "
                                 "encoder does not bind)";
                  if (intr->intrinsic != nir_intrinsic_image_store && intr->intrinsic != nir_intrinsic_image_load) {
                     /* named, so the next refusal says which */
                     static char what[160];
                     snprintf(what, sizeof(what), "an operation on a written texture other than a write, a read or a "
                              "size query: %s (MM_VISIBLE: writes, reads, sizes)",
                              nir_intrinsic_infos[intr->intrinsic].name);
                     return what;
                  }
                  if (nir_intrinsic_image_dim(intr) != GLSL_SAMPLER_DIM_2D || nir_intrinsic_image_array(intr))
                     return "a write to a texture that is not a texture2d (MM_VISIBLE: texture2d)";
                  if (!nir_src_is_const(intr->src[0]) || nir_src_as_uint(intr->src[0]) >= MM_MAX_TEXTURES)
                     return "a written texture chosen at run time";
               }
               if (intr->intrinsic == nir_intrinsic_load_constant)
                  return "constant data left after its lowering to a uniform buffer";
               if (intr->intrinsic == nir_intrinsic_load_ubo) {
                  if (!nir_src_is_const(intr->src[0]))
                     return "a constant buffer chosen at run time";
                  *ubo_mask |= BITFIELD_BIT(nir_src_as_uint(intr->src[0]));
               }
            }
            if (instr->type == nir_instr_type_tex) {
               nir_tex_instr *tex = nir_instr_as_tex(instr);
               /* mm_lower_tex_queries lowers them all; one left is a bug, not a feature */
               if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels ||
                   tex->op == nir_texop_texture_samples)
                  return "a texture size query left after its lowering to the driver's table";
            }
         }
      }
   }
   return NULL;
}

/* The vertex outputs the fragment function reads [[center_no_perspective]] (or any no_perspective qualifier), as
 * bits from VARYING_SLOT_VAR0 of the vertex function's slots: what Bifrost's pan_nir_lower_noperspective_vs asks for
 * with load_noperspective_varyings_pan, and what PanVK inlines from the linked fragment shader (panvk_vX_shader.c,
 * nir_inline_sysval). Metal's qualifiers are the fragment function's, linked by name. */
static uint32_t
mm_noperspective_mask(const struct mm_air_function *vs_fn, const struct mm_air_function *fs_fn)
{
   uint32_t mask = 0;
   if (!fs_fn)
      return 0;
   for (unsigned i = 0; i < fs_fn->info.num_varyings; i++) {
      const struct air_varying *f = &fs_fn->info.varyings[i];
      if (!f->no_perspective || f->flat || !f->name)
         continue;
      for (unsigned j = 0; j < vs_fn->info.num_varyings; j++) {
         const struct air_varying *v = &vs_fn->info.varyings[j];
         if (v->name && !strcmp(v->name, f->name) && v->slot >= VARYING_SLOT_VAR0 && v->slot < VARYING_SLOT_VAR0 + 32)
            mask |= BITFIELD_BIT(v->slot - VARYING_SLOT_VAR0);
      }
   }
   return mask;
}

/* What Metal gives a kernel at dispatch time, from the driver's table (MM_KT_*): the threadgroup size and the grid,
 * which Bifrost has only as the job's INVOCATION fields, and each `device` buffer's address and length. nir_lower_ssbo
 * has made every device access a global one at load_ssbo_address(index) + offset. */
struct mm_kernel_lower {
   int table;
   uint32_t buffers;
   bool dynamic_index;
};

static bool
lower_kernel_table(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct mm_kernel_lower *st = data;
   unsigned offset, comps, bits;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_workgroup_size:
      offset = MM_KT_GROUP_SIZE, comps = 3, bits = 32;
      break;
   case nir_intrinsic_load_num_workgroups:
      offset = MM_KT_GROUPS, comps = 3, bits = 32;
      break;
   case nir_intrinsic_load_ssbo_address:
   case nir_intrinsic_get_ssbo_size: {
      if (!nir_src_is_const(intr->src[0])) {
         st->dynamic_index = true;
         return false;
      }
      const unsigned index = nir_src_as_uint(intr->src[0]);
      if (index >= MM_MAX_BUFFERS) {
         st->dynamic_index = true;
         return false;
      }
      st->buffers |= BITFIELD_BIT(index);
      const bool address = intr->intrinsic == nir_intrinsic_load_ssbo_address;
      offset = MM_KT_BUFFERS + 16 * index + (address ? 0 : 8), comps = 1, bits = address ? 64 : 32;
      if (address && !(nir_src_is_const(intr->src[1]) && nir_src_as_uint(intr->src[1]) == 0)) {
         st->dynamic_index = true; /* nir_lower_ssbo without native offsets gives 0 */
         return false;
      }
      break;
   }
   default:
      return false;
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *v = nir_load_ubo(b, comps, bits, nir_imm_int(b, st->table), nir_imm_int(b, offset), .align_mul = 16,
                             .align_offset = offset % 16, .range_base = 0, .range = MM_KT_BYTES);
   if (intr->def.num_components != comps || intr->def.bit_size != bits) {
      if (intr->def.bit_size != bits)
         v = nir_u2uN(b, v, intr->def.bit_size);
      v = nir_trim_vector(b, v, intr->def.num_components);
   }
   nir_def_replace(&intr->def, v);
   return true;
}

/* MTLPipelineOptionFailOnBinaryArchiveMiss with archives listed (objects.c): this thread's creation may use what the
 * shader cache holds and nothing else; a function it would have to compile is a miss (a failure, not a refusal),
 * which the caller answers as Metal does: nil and an error, after which CoreAnimation makes the pipeline again
 * without the option (N7.1's journal: each miss followed by the plain creation). */
static _Thread_local bool mm_cache_only, mm_cache_missed;

void
mm_set_cache_only(bool on)
{
   mm_cache_only = on;
   mm_cache_missed = false;
}

bool
mm_cache_only_missed(void)
{
   return mm_cache_missed;
}

static bool
mm_cache_only_miss(const struct mm_air_function *fn)
{
   if (!mm_cache_only)
      return false;
   mm_cache_missed = true;
   mm_set_error("mali-metal: a binary archive miss: function %s is not in the shader cache", fn->entry);
   return true;
}

/* Texture size queries (Metal's get_width/get_height/get_depth/get_array_size/get_num_mip_levels/get_num_samples:
 * NIR's txs, query_levels, texture_samples). Bifrost v6 has no instruction for them: PanVK's v6 path reads the
 * fields out of the TEXTURE descriptor in memory (panvk_vX_nir_lower_descriptors.c, load_tex_size/load_tex_levels),
 * Gallium's pushes them as PAN_SYSVAL_TEXTURE_SIZE. Here they are words of the driver's table (MM_KT_TEXTURES), which
 * the encoder fills for the textures it binds: width, height, depth or layer count, level count. A query at a level
 * shifts the size as the hardware's would (at least 1). The sample count is 1 (MSAA targets refuse). */
struct mm_tex_query_lower {
   int table;          /* the table's uniform buffer, assigned on the first query */
   uint32_t textures;  /* bit n: texture n queried */
   bool dynamic_index; /* a texture chosen at run time */
};

/* The same queries of a written texture (a kernel's image_size, image_levels, image_samples: get_width... of an
 * access::write or read_write texture, MM_VISIBLE): the image's index is its Metal texture index, and the dispatch fills
 * that texture's entry as a sampled one's */
static bool
lower_image_query(nir_builder *b, nir_intrinsic_instr *intr, struct mm_tex_query_lower *st)
{
   if (intr->intrinsic != nir_intrinsic_image_size && intr->intrinsic != nir_intrinsic_image_levels &&
       intr->intrinsic != nir_intrinsic_image_samples)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   if (intr->intrinsic == nir_intrinsic_image_samples) {
      nir_def_replace(&intr->def, nir_imm_intN_t(b, 1, intr->def.bit_size));
      return true;
   }
   if (!nir_src_is_const(intr->src[0]) || nir_src_as_uint(intr->src[0]) >= MM_MAX_TEXTURES) {
      st->dynamic_index = true;
      return false;
   }
   const unsigned index = nir_src_as_uint(intr->src[0]);
   st->textures |= BITFIELD_BIT(index);
   nir_def *e = nir_load_ubo(b, 4, 32, nir_imm_int(b, st->table), nir_imm_int(b, MM_KT_TEXTURES + 16 * index),
                             .align_mul = 16, .align_offset = 0, .range_base = 0, .range = MM_KT_BYTES);
   nir_def *res;
   if (intr->intrinsic == nir_intrinsic_image_levels) {
      res = nir_channel(b, e, 3);
   } else {
      const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
      const unsigned dims = dim == GLSL_SAMPLER_DIM_1D ? 1 : dim == GLSL_SAMPLER_DIM_3D ? 3 : 2;
      nir_def *lod = intr->src[1].ssa;
      nir_def *c[4];
      unsigned n = 0;
      for (unsigned i = 0; i < dims; i++)
         c[n++] = nir_umax(b, nir_ushr(b, nir_channel(b, e, i), nir_u2u32(b, lod)), nir_imm_int(b, 1));
      if (nir_intrinsic_image_array(intr))
         c[n++] = nir_channel(b, e, 2); /* the layer count: not shifted by the level */
      res = nir_vec(b, c, MIN2(n, intr->def.num_components));
      if (res->num_components < intr->def.num_components)
         res = nir_pad_vector_imm_int(b, res, 0, intr->def.num_components);
   }
   if (res->bit_size != intr->def.bit_size)
      res = nir_u2uN(b, res, intr->def.bit_size);
   nir_def_replace(&intr->def, res);
   return true;
}

static bool
lower_tex_query(nir_builder *b, nir_instr *instr, void *data)
{
   struct mm_tex_query_lower *st = data;
   if (instr->type == nir_instr_type_intrinsic)
      return lower_image_query(b, nir_instr_as_intrinsic(instr), st);
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->op != nir_texop_txs && tex->op != nir_texop_query_levels && tex->op != nir_texop_texture_samples)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   if (tex->op == nir_texop_texture_samples) {
      nir_def_replace(&tex->def, nir_imm_intN_t(b, 1, tex->def.bit_size));
      return true;
   }
   if (nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 || tex->texture_index >= MM_MAX_TEXTURES) {
      st->dynamic_index = true;
      return false;
   }
   st->textures |= BITFIELD_BIT(tex->texture_index);
   const unsigned offset = MM_KT_TEXTURES + 16 * tex->texture_index;
   nir_def *e = nir_load_ubo(b, 4, 32, nir_imm_int(b, st->table), nir_imm_int(b, offset), .align_mul = 16,
                             .align_offset = 0, .range_base = 0, .range = MM_KT_BYTES);
   nir_def *res;
   if (tex->op == nir_texop_query_levels) {
      res = nir_channel(b, e, 3);
   } else {
      const unsigned dims = glsl_get_sampler_dim_coordinate_components(tex->sampler_dim);
      nir_def *lod = nir_steal_tex_src(tex, nir_tex_src_lod);
      nir_def *c[4];
      unsigned n = 0;
      for (unsigned i = 0; i < dims && i < 3; i++) {
         nir_def *v = nir_channel(b, e, i);
         if (lod)
            v = nir_umax(b, nir_ushr(b, v, nir_u2u32(b, lod)), nir_imm_int(b, 1));
         c[n++] = v;
      }
      if (tex->is_array)
         c[n++] = nir_channel(b, e, 2); /* the layer count: not shifted by the level */
      res = nir_vec(b, c, MIN2(n, tex->def.num_components));
      if (res->num_components < tex->def.num_components)
         res = nir_pad_vector_imm_int(b, res, 0, tex->def.num_components);
   }
   if (res->bit_size != tex->def.bit_size)
      res = nir_u2uN(b, res, tex->def.bit_size);
   nir_def_replace(&tex->def, res);
   return true;
}

/* sRGB textures a kernel writes (N7a, 13 December: AegirPoster's kernel writes an RGBA8Unorm_sRGB texture, which the
 * dispatch refused). Metal encodes a write to an sRGB texture and decodes a read. A written texture is a v6 attribute
 * image, converted by the attribute's format; neither Gallium's panfrost nor PanVK offers an sRGB storage image (Vulkan
 * has none), so no driver tells what v6 does with the format's sRGB bit in a store. The encoder binds the texture as its
 * linear twin (RGBA8Unorm for RGBA8Unorm_sRGB) and sets its bit in the table's word MM_KT_SRGB; the kernel converts
 * by that bit, with Mesa's curves (nir_format_linear_to_srgb, nir_format_srgb_to_linear), as Metal does. The bit is
 * read at run time, so one binary serves a texture of either kind. */
unsigned mm_srgb_mutation; /* tests: 1 tests the next texture's bit (a broken lowering) */

static bool
lower_srgb_image(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const int table = *(const int *)data;
   const bool store = intr->intrinsic == nir_intrinsic_image_store;
   if ((!store && intr->intrinsic != nir_intrinsic_image_load) || !nir_src_is_const(intr->src[0]) ||
       nir_src_as_uint(intr->src[0]) >= MM_MAX_TEXTURES)
      return false;
   const nir_alu_type t = store ? nir_intrinsic_src_type(intr) : nir_intrinsic_dest_type(intr);
   nir_def *v = store ? intr->src[3].ssa : &intr->def;
   if (nir_alu_type_get_base_type(t) != nir_type_float || v->num_components < 3)
      return false;
   const unsigned bit = (unsigned)nir_src_as_uint(intr->src[0]) + (mm_srgb_mutation == 1);
   b->cursor = store ? nir_before_instr(&intr->instr) : nir_after_instr(&intr->instr);
   nir_def *mask = nir_load_ubo(b, 1, 32, nir_imm_int(b, table), nir_imm_int(b, MM_KT_SRGB), .align_mul = 16,
                                .align_offset = 0, .range_base = 0, .range = MM_KT_BYTES);
   nir_def *on = nir_i2b(b, nir_iand_imm(b, mask, 1u << bit));
   nir_def *v32 = nir_f2f32(b, v);
   nir_def *rgb = nir_trim_vector(b, v32, 3);
   rgb = store ? nir_format_linear_to_srgb(b, rgb) : nir_format_srgb_to_linear(b, rgb);
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < v->num_components; i++)
      c[i] = i < 3 ? nir_channel(b, rgb, i) : nir_channel(b, v32, i);
   nir_def *conv = nir_f2fN(b, nir_vec(b, c, v->num_components), v->bit_size);
   nir_def *res = nir_bcsel(b, on, conv, v);
   if (store)
      nir_src_rewrite(&intr->src[3], res);
   else
      nir_def_rewrite_uses_after(&intr->def, res);
   return true;
}

bool
mm_lower_srgb_images(nir_shader *nir, int table)
{
   bool progress = false;
   NIR_PASS(progress, nir, nir_shader_intrinsics_pass, lower_srgb_image, nir_metadata_control_flow, &table);
   return progress;
}

/* Runs the lowering above with `*table` the driver table's uniform buffer, or, when there is none yet (-1), the next
 * one past the shader's; false and the reason in mm_set_error when a query cannot be lowered. */
static bool
mm_lower_tex_queries(nir_shader *nir, const char *entry, int *table, uint32_t *textures)
{
   struct mm_tex_query_lower q = {.table = *table >= 0 ? *table : (int)nir->info.num_ubos};
   bool progress = false;
   NIR_PASS(progress, nir, nir_shader_instructions_pass, lower_tex_query, nir_metadata_control_flow, &q);
   if (q.dynamic_index) {
      mm_set_error("mali-metal: not supported: function %s: a texture size query of a texture chosen at run time",
                   entry);
      return false;
   }
   *textures = q.textures;
   if (q.textures && *table < 0) {
      *table = q.table;
      nir->info.num_ubos = q.table + 1;
   }
   (void)progress;
   return true;
}

/* Texture slots that are expressions of function constants (air_to_nir.c, location_index) were all read as slot 0
 * once, and the kernels kept from then are wrong: a kernel of a module with such expressions gets a key of its own.
 * Every other key stays what it was: the image brings a pack of binaries made beforehand. */
static void
mm_key_slots(struct mesa_blake3 *b, const void *bitcode, size_t size)
{
   static const char name[] = "implicit_attr_int_expr";
   const char *at = bitcode, *end = at + size;

   while ((size_t)(end - at) >= sizeof(name) - 1 && (at = memchr(at, name[0], (size_t)(end - at) - (sizeof(name) - 2)))) {
      if (!memcmp(at, name, sizeof(name) - 1)) {
         _mesa_blake3_update(b, "slots", 5);
         return;
      }
      at++;
   }
}

bool
mm_compile_air(struct mm_device *dev, const struct mm_air_function *fn, const struct mm_air_function *vs_fn,
               const struct pan_varying_layout *vs_layout, struct pan_varying_layout *vs_layout_out,
               const enum pipe_format *rt_formats, struct mm_shader *out)
{
   return mm_compile_air_linked(dev, fn, vs_fn, vs_layout, vs_layout_out, rt_formats, NULL, 0, out);
}

bool
mm_compile_air_linked(struct mm_device *dev, const struct mm_air_function *fn, const struct mm_air_function *vs_fn,
                      const struct pan_varying_layout *vs_layout, struct pan_varying_layout *vs_layout_out,
                      const enum pipe_format *rt_formats, const struct mm_air_function *const *linked,
                      unsigned num_linked, struct mm_shader *out)
{
   const uint64_t gpu_id = dev->gpu->gpu_id;
   const mesa_shader_stage stage = fn->stage;
   /* a vertex function's linked function is its fragment function (or none): its no_perspective inputs */
   const uint32_t noperspective = stage == MESA_SHADER_VERTEX ? mm_noperspective_mask(fn, vs_fn) : 0;
   if (stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT) {
      mm_set_error("mali-metal: not supported: %s functions in a render pipeline (%s)",
                   stage == MESA_SHADER_COMPUTE ? "kernel" : "library", fn->entry);
      return false;
   }
   if (stage == MESA_SHADER_FRAGMENT && (!vs_fn || !vs_layout)) {
      mm_set_error("mali-metal: a fragment function is compiled against its vertex function");
      return false;
   }

   /* The key: everything the binary depends on. */
   blake3_hash key;
   struct mesa_blake3 b;
   const uint32_t sizes[3] = {MM_CACHE_VERSION, sizeof(struct pan_shader_info), sizeof(struct pan_varying_layout)};
   _mesa_blake3_init(&b);
   _mesa_blake3_update(&b, "mali-metal air", 14);
   _mesa_blake3_update(&b, sizes, sizeof(sizes));
   _mesa_blake3_update(&b, &gpu_id, sizeof(gpu_id));
   _mesa_blake3_update(&b, &stage, sizeof(stage));
   _mesa_blake3_update(&b, fn->entry, strlen(fn->entry) + 1);
   _mesa_blake3_update(&b, fn->bitcode, fn->size);
   if (fn->specialized) {
      _mesa_blake3_update(&b, "specialized", 11);
      _mesa_blake3_update(&b, fn->fc_hash, sizeof(fn->fc_hash));
   } else {
      for (unsigned i = 0; i < fn->num_constants; i++) {
         _mesa_blake3_update(&b, &fn->constants[i].index, sizeof(fn->constants[i].index));
         _mesa_blake3_update(&b, &fn->constants[i].bits, sizeof(fn->constants[i].bits));
      }
   }
   if (stage == MESA_SHADER_VERTEX)
      _mesa_blake3_update(&b, &noperspective, sizeof(noperspective));
   /* the linked functions, by name and body: a call of one is its body, inlined */
   for (unsigned i = 0; i < num_linked; i++) {
      _mesa_blake3_update(&b, "linked", 6);
      const char *as = linked[i]->link_name ? linked[i]->link_name : linked[i]->entry;
      _mesa_blake3_update(&b, as, strlen(as) + 1);
      _mesa_blake3_update(&b, linked[i]->bitcode, linked[i]->size);
      if (linked[i]->specialized)
         _mesa_blake3_update(&b, linked[i]->fc_hash, sizeof(linked[i]->fc_hash));
   }
   if (stage == MESA_SHADER_FRAGMENT) {
      /* the targets' formats: a framebuffer fetch converts from them in the binary */
      enum pipe_format formats[MM_MAX_COLORS] = {0};
      if (rt_formats)
         memcpy(formats, rt_formats, sizeof(formats));
      _mesa_blake3_update(&b, formats, sizeof(formats));
      _mesa_blake3_update(&b, vs_layout, sizeof(*vs_layout));
      /* a function that reads [[position]]: its binary has the half pixel of mm_air_lower_position, one without
       * it is not to be loaded */
      if (fn->reads_position)
         _mesa_blake3_update(&b, "position at the pixel centre", 28);
      for (unsigned i = 0; i < vs_fn->info.num_varyings; i++) {
         const struct air_varying *v = &vs_fn->info.varyings[i];
         _mesa_blake3_update(&b, v->name ? v->name : "", v->name ? strlen(v->name) + 1 : 1);
         _mesa_blake3_update(&b, &v->slot, sizeof(v->slot));
      }
   }
   _mesa_blake3_final(&b, key);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   struct pan_varying_layout layout;
   memset(out, 0, sizeof(*out));
   memset(&layout, 0, sizeof(layout));

   bool hit = mm_cache_load(dev, key, &out->info, &layout, &binary);
   if (hit && !mm_cache_only) {
      /* P7: an entry from before the extents (P6 and earlier) of a function that reads a constant buffer through a
       * pointer: compiled again, once, and stored with them, or every draw of it copies 64 KiB a buffer. P8: the same
       * for a vertex function's device buffers (from before P8), or every draw of it syncs the rest of the buffer. */
      struct mm_ubo_ext uext;
      struct mm_dev_ext dext;
      bool has_ubo, has_dev;
      const uint32_t code = mm_entry_code(&binary, &uext, &has_ubo, &dext, &has_dev);
      uint32_t buffers = 0;
      if (binary.size >= 20)
         memcpy(&buffers, (const uint8_t *)binary.data + binary.size - 16, 4);
      const bool want_ubo = mm_ubo_mutation != 2 && mm_ubo_ext_wanted(fn, out->info.ubo_mask);
      const bool want_dev = mm_dev_mutation != 2 && stage == MESA_SHADER_VERTEX && buffers;
      if (!code || (want_ubo && !has_ubo) || (want_dev && !has_dev)) {
         util_dynarray_clear(&binary);
         memset(&out->info, 0, sizeof(out->info));
         memset(&layout, 0, sizeof(layout));
         dev->cache_hits--;
         dev->cache_upgrades++;
         hit = false;
      }
   }
   if (!hit && getenv("MM_JOURNAL")) {
      /* what the key is made of, to be held against the same function's in mm-pipelines' output */
      blake3_hash body, layout_in;
      _mesa_blake3_compute(fn->bitcode, fn->size, body);
      _mesa_blake3_compute(vs_layout, vs_layout ? sizeof(*vs_layout) : 0, layout_in);
      mm_log("mali-metal: miss %s key %02x%02x%02x%02x body %zu %02x%02x fc %u %02x%02x sizes %u %u gpu %llx np %x layout "
             "%02x%02x%02x pos %u linked %u upgrade %d",
             fn->entry, key[0], key[1], key[2], key[3], fn->size, body[0], body[1], fn->specialized, fn->fc_hash[0],
             fn->fc_hash[1], sizes[1], sizes[2], (unsigned long long)gpu_id, (unsigned)noperspective, layout_in[0],
             layout_in[1], layout_in[2], fn->reads_position, num_linked, (int)dev->cache_upgrades);
   }
   if (!hit) {
      if (mm_cache_only_miss(fn))
         goto fail;
      const uint64_t began = mm_now_ms();
      void *ctx = ralloc_context(NULL);
      const char *err = NULL;
      /* fold_through_scratch: Bifrost's postprocess turns scratch back into values anyway; doing it inside the
       * function-constant folding lets a flag that went through a stack struct fold its branches before panfrost
       * optimises the dead ones (QuartzCore's fixed_frag: about 1.9 s a pipeline to about 1.1 s on an x86 host) */
      struct air_to_nir_options opts = {.fold_through_scratch = true};
      struct air_stitch_function *lf = num_linked ? rzalloc_array(ctx, struct air_stitch_function, num_linked) : NULL;
      for (unsigned i = 0; i < num_linked; i++)
         lf[i] = (struct air_stitch_function){.name = linked[i]->entry, .bitcode = linked[i]->bitcode,
                                              .size = linked[i]->size, .as = linked[i]->link_name,
                                              .fc_values = linked[i]->fc_values,
                                              .num_fc_values = linked[i]->num_fc_values};
      opts.linked_functions = lf;
      opts.num_linked_functions = num_linked;
      struct air_shader_info info;
      nir_shader *nir;
      if (fn->specialized) {
         nir = air_to_nir_specialized(ctx, fn->bitcode, fn->size, fn->entry, &opts, mm_air_nir_options(stage), &info,
                                      fn->fc_values, fn->num_fc_values, &err);
      } else {
         opts.constants = fn->constants;
         opts.num_constants = fn->num_constants;
         nir = air_to_nir(ctx, fn->bitcode, fn->size, fn->entry, &opts, mm_air_nir_options(stage), &info, &err);
      }
      if (!nir) {
         mm_set_error("mali-metal: not supported: function %s: %s", fn->entry, err ? err : "untranslatable");
         goto fail_ctx;
      }

      if (stage == MESA_SHADER_VERTEX) {
         /* NIR base = Metal attribute index: the encoder's ATTRIBUTE record n is the vertex descriptor's n. */
         nir_foreach_shader_in_variable(var, nir)
            var->data.driver_location = var->data.location - VERT_ATTRIB_GENERIC0;
      } else {
         /* Fragment inputs take the slots of the vertex outputs of the same name. */
         unsigned from[64], to[64], n = 0;
         for (unsigned i = 0; i < info.num_varyings && n < 64; i++) {
            const struct air_varying *v = &info.varyings[i];
            unsigned j = 0;
            while (j < vs_fn->info.num_varyings &&
                   (!v->name || !vs_fn->info.varyings[j].name || strcmp(v->name, vs_fn->info.varyings[j].name)))
               j++;
            if (j == vs_fn->info.num_varyings) {
               mm_set_error("mali-metal: the fragment function %s reads %s, which the vertex function %s does not "
                            "write",
                            fn->entry, v->name ? v->name : "(unnamed)", vs_fn->entry);
               goto fail_ctx;
            }
            from[n] = v->slot;
            to[n++] = vs_fn->info.varyings[j].slot;
         }
         nir_foreach_shader_in_variable(var, nir) {
            for (unsigned i = 0; i < n; i++) {
               if (var->data.location == (int)from[i]) {
                  var->data.location = to[i];
                  break;
               }
            }
         }
      }

      if (stage == MESA_SHADER_FRAGMENT)
         mm_air_lower_clip_distance(nir, vs_layout);
      air_lower_panfrost_nir(nir);
      if (stage == MESA_SHADER_FRAGMENT)
         mm_air_lower_position(nir);
      /* Constant data (a module's constant arrays): one more uniform buffer, past the function's own, which the
       * encoder binds to the blob kept with the binary. */
      const int const_ubo = air_lower_constant_data_to_ubo(nir, &info);
      /* `device` buffers (N5's fixed_vert_lph_spc reads one per vertex): global memory at an address the driver's
       * table gives, one more uniform buffer past the constant data's, as a kernel's (lower_kernel_table). */
      struct mm_kernel_lower kl = {.table = -1};
      struct mm_dev_ext dext;
      const bool with_dev = mm_dev_mutation != 2 && stage == MESA_SHADER_VERTEX && nir->info.num_ssbos;
      if (with_dev)
         mm_nir_dev_extents(nir, &dext); /* P8: out of the accesses as the translator made them */
      if (nir->info.num_ssbos) {
         kl.table = (int)nir->info.num_ubos;
         NIR_PASS(_, nir, nir_lower_ssbo, NULL);
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_kernel_table, nir_metadata_control_flow, &kl);
         if (kl.dynamic_index) {
            mm_set_error("mali-metal: not supported: function %s: a device buffer chosen at run time", fn->entry);
            goto fail_ctx;
         }
         if (kl.buffers)
            nir->info.num_ubos = kl.table + 1;
         else
            kl.table = -1; /* declared, never read (QuartzCore's fixed_frag_lph_cph): no table */
         nir->info.num_ssbos = 0;
      }
      uint32_t tex_sizes = 0;
      if (!mm_lower_tex_queries(nir, fn->entry, &kl.table, &tex_sizes))
         goto fail_ctx;
      uint32_t ubo_mask;
      const char *unsupported = mm_air_unsupported(nir, &ubo_mask);
      if (unsupported) {
         mm_set_error("mali-metal: not supported: function %s: %s", fn->entry, unsupported);
         goto fail_ctx;
      }

      struct pan_compile_inputs inputs = {
         .gpu_id = gpu_id,
         .no_idvs = PAN_ARCH < 9, /* as the built-in shaders: a VERTEX job and a TILER job */
      };
      pan_preprocess_nir(nir, gpu_id);
#if PAN_ARCH >= 9
      mm_lower_res_indices(nir);
#endif
      if (stage == MESA_SHADER_VERTEX) {
         pan_varying_collect_formats(&layout, nir, gpu_id, false, false);
         pan_build_varying_layout_compact(&layout, nir, gpu_id);
         inputs.varying_layout = &layout;
         inputs.fau.reserved = MM_VS_FAU_WORDS;
      } else {
         inputs.varying_layout = vs_layout;
         inputs.fau.reserved = MM_FS_FAU_WORDS;
      }
      pan_postprocess_nir(nir, &inputs, &out->info);
      if (stage == MESA_SHADER_VERTEX) {
         /* Bifrost asks every vertex shader that writes position.w which outputs are noperspective (it has no such
          * interpolation: it multiplies them by w here and divides in the fragment shader); a sysval left in the
          * shader is an intrinsic the back end cannot emit (N5's replay: "Unhandled intrinsic
          * load_noperspective_varyings_pan"). The pipeline knows: inline it, as PanVK does. */
         NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_noperspective_varyings_pan, noperspective);
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_viewport, nir_metadata_control_flow, NULL);
      }
      if (stage == MESA_SHADER_FRAGMENT) {
         struct mm_rt_conv conv = {.rt_formats = rt_formats, .missing = -1};
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_rt_conversion, nir_metadata_control_flow, &conv);
         if (conv.missing >= 0) {
            mm_set_error("mali-metal: not supported: function %s reads colour attachment %d ([[color(%d)]]), which "
                         "the pipeline does not have", fn->entry, conv.missing, conv.missing);
            goto fail_ctx;
         }
      }
      /* P7: the constant buffers' extents, from the NIR as the compiler takes it (offsets folded) */
      struct mm_ubo_ext ext;
      const bool with_ext = mm_ubo_mutation != 2 && mm_ubo_ext_wanted(fn, ubo_mask);
      if (with_ext)
         mm_nir_ubo_extents(nir, &ext);
      const unsigned samplers = mm_nir_sampler_count(nir, &info);
      pan_shader_compile(nir, &inputs, &binary, &out->info);
      out->info.sampler_count = MAX2(out->info.sampler_count, samplers);
      out->info.ubo_mask = ubo_mask; /* the compiler's is every UBO when it pushes none: the encoder binds these */
      if (binary.size == 0) {
         mm_set_error("mali-metal: the Bifrost compiler gave no code for %s", fn->entry);
         goto fail_ctx;
      }
      /* The binary's trailer, cached with it: the constant data, its size and its uniform buffer (-1: none). */
      const uint32_t csize = const_ubo >= 0 ? info.constant_data_size : 0;
      const int32_t cubo = csize ? const_ubo : -1;
      /* P8: the device extents, past the code, before the UBO extents (where P7's build looks for those) */
      if (with_dev && kl.buffers)
         util_dynarray_append_array(&binary, uint8_t, &dext, sizeof(dext));
      /* P7: the extents, past the code (a build before them uploads them as code it never reaches) */
      if (with_ext)
         util_dynarray_append_array(&binary, uint8_t, &ext, sizeof(ext));
      if (csize)
         util_dynarray_append_array(&binary, uint8_t, info.constant_data, csize);
      util_dynarray_append(&binary, kl.table);
      util_dynarray_append(&binary, kl.buffers);
      util_dynarray_append(&binary, tex_sizes);
      util_dynarray_append(&binary, csize);
      util_dynarray_append(&binary, cubo);
      ralloc_free(ctx);
      mm_cache_store(dev, key, &out->info, &layout, &binary);
      dev->air_compiles++;
      mm_built(fn->entry, began);
      goto compiled;
   fail_ctx:
      ralloc_free(ctx);
      goto fail;
   }
compiled:
   if (stage == MESA_SHADER_VERTEX && vs_layout_out)
      *vs_layout_out = layout;
   /* The trailer: the driver's table's uniform buffer (-1: none), the device buffers, the textures whose sizes are
    * queried, the constant data's size and its uniform buffer (-1: none). */
   uint32_t csize, buffers, tex_sizes;
   int32_t cubo, table;
   if (binary.size < 20)
      goto fail;
   memcpy(&table, (const uint8_t *)binary.data + binary.size - 20, 4);
   memcpy(&buffers, (const uint8_t *)binary.data + binary.size - 16, 4);
   memcpy(&tex_sizes, (const uint8_t *)binary.data + binary.size - 12, 4);
   memcpy(&csize, (const uint8_t *)binary.data + binary.size - 8, 4);
   memcpy(&cubo, (const uint8_t *)binary.data + binary.size - 4, 4);
   if (csize > binary.size - 20 || (csize && (cubo < 0 || cubo >= (int32_t)out->info.ubo_count)) ||
       table < -1 || table >= (int32_t)out->info.ubo_count || (table < 0) != !(buffers | tex_sizes) ||
       (tex_sizes >> MM_MAX_TEXTURES)) {
      mm_set_error("mali-metal: the binary of %s has a broken trailer", fn->entry);
      goto fail;
   }
   out->table_ubo = table;
   out->device_buffers = buffers;
   out->texture_sizes = tex_sizes;
   mm_air_constant_sizes(fn, out->ubo_read);
   struct mm_ubo_ext ext;
   struct mm_dev_ext dext;
   bool has_ubo, has_dev;
   uint32_t code_size = mm_entry_code(&binary, &ext, &has_ubo, &dext, &has_dev);
   if (has_ubo) {
      /* P7: a constant buffer with no air.buffer_size is cut to what the loads reach (16 bytes at least) */
      if (mm_ubo_mutation != 2) {
         u_foreach_bit(i, mm_ubo_ext_wanted(fn, out->info.ubo_mask) & ext.known)
            out->ubo_read[i] = MAX2(ext.read[i], 16u);
      }
   }
   if (has_dev && stage == MESA_SHADER_VERTEX && mm_dev_mutation != 2) {
      /* P8: a vertex function's device buffers, bounded by the vertices a draw shades (mm_pass_draw) */
      out->dev_known = dext.known & buffers;
      memcpy(out->dev_kmin, dext.kmin, sizeof(dext.kmin));
      memcpy(out->dev_kmax, dext.kmax, sizeof(dext.kmax));
      memcpy(out->dev_cmin, dext.cmin, sizeof(dext.cmin));
      memcpy(out->dev_end, dext.end, sizeof(dext.end));
   }
   out->const_ubo = csize ? cubo : -1;
   out->const_size = csize;
   if (csize) {
      struct pan_ptr cd = pan_pool_alloc_aligned(&dev->state.base, ALIGN_POT(csize, 16), 16);
      if (!cd.cpu)
         goto fail;
      memset(cd.cpu, 0, ALIGN_POT(csize, 16));
      memcpy(cd.cpu, (const uint8_t *)binary.data + code_size, csize);
      out->const_data = cd.gpu;
   }
   if (!(out->code = mm_code_upload(dev, binary.data, code_size)))
      goto fail;
   out->code_size = code_size;
   util_dynarray_fini(&binary);
   if (stage == MESA_SHADER_VERTEX) {
      /* The renderer state's attribute count bounds the index an LD_ATTR may use. The records keep Metal's holes (NIR
       * base = attribute index, above), but pan_shader_update_info counts the attributes read: QuartzCore's
       * fixed_vert_lph_spc reads 0, 1 and 3, so the count said 3 and the load of attribute 3 was past it -- N10's
       * hung vertex job (job 4 of every frame, never completed). The last index read + 1, PanVK's patch of the
       * same count (panvk_vX_shader.c: "We leave holes in the attribute locations"). After the cache, as the
       * count is not part of the binary. */
      out->info.attribute_count =
         util_last_bit64((out->info.attributes_read & VERT_BIT_GENERIC_ALL) >> VERT_ATTRIB_GENERIC0);
   }
   return mm_shader_state(dev, out);
fail:
   util_dynarray_fini(&binary);
   return false;
}

/* ---- kernels (M3) ------------------------------------------------------------------------------------------ */

#define MM_KERNEL_TRAILER 6 /* words: table ubo, device buffers, static bytes, threadgroup argument (0/1), its base,
                             * the textures whose sizes are queried */

bool
mm_compile_air_kernel(struct mm_device *dev, const struct mm_air_function *fn, struct mm_kernel *out)
{
   const uint64_t gpu_id = dev->gpu->gpu_id;
   memset(out, 0, sizeof(*out));
   out->dev = dev;
   if (fn->stage != MESA_SHADER_COMPUTE) {
      mm_set_error("mali-metal: %s is not a kernel function", fn->entry);
      return false;
   }

   blake3_hash key;
   struct mesa_blake3 b;
   const uint32_t sizes[4] = {MM_CACHE_VERSION, sizeof(struct pan_shader_info), MM_KT_BYTES, MM_KERNEL_TRAILER};
   const mesa_shader_stage stage = MESA_SHADER_COMPUTE;
   _mesa_blake3_init(&b);
   _mesa_blake3_update(&b, "mali-metal air kernel", 21);
   _mesa_blake3_update(&b, sizes, sizeof(sizes));
   _mesa_blake3_update(&b, &gpu_id, sizeof(gpu_id));
   _mesa_blake3_update(&b, &stage, sizeof(stage));
   _mesa_blake3_update(&b, fn->entry, strlen(fn->entry) + 1);
   _mesa_blake3_update(&b, fn->bitcode, fn->size);
   mm_key_slots(&b, fn->bitcode, fn->size);
   if (fn->specialized) {
      _mesa_blake3_update(&b, "specialized", 11);
      _mesa_blake3_update(&b, fn->fc_hash, sizeof(fn->fc_hash));
   } else {
      for (unsigned i = 0; i < fn->num_constants; i++) {
         _mesa_blake3_update(&b, &fn->constants[i].index, sizeof(fn->constants[i].index));
         _mesa_blake3_update(&b, &fn->constants[i].bits, sizeof(fn->constants[i].bits));
      }
   }
   _mesa_blake3_final(&b, key);

   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   struct pan_varying_layout layout;
   memset(&layout, 0, sizeof(layout));

   if (!mm_cache_load(dev, key, &out->cs.info, &layout, &binary)) {
      if (mm_cache_only_miss(fn))
         goto fail;
      const uint64_t began = mm_now_ms();
      void *ctx = ralloc_context(NULL);
      const char *err = NULL;
      /* fold_through_scratch: Bifrost's postprocess turns scratch back into values anyway; doing it inside the
       * function-constant folding lets a flag that went through a stack struct fold its branches before panfrost
       * optimises the dead ones (QuartzCore's fixed_frag: about 1.9 s a pipeline to about 1.1 s on an x86 host) */
      struct air_to_nir_options opts = {.fold_through_scratch = true};
      struct air_shader_info info;
      nir_shader *nir;
      if (fn->specialized) {
         nir = air_to_nir_specialized(ctx, fn->bitcode, fn->size, fn->entry, &opts, mm_air_nir_options(stage), &info,
                                      fn->fc_values, fn->num_fc_values, &err);
      } else {
         opts.constants = fn->constants;
         opts.num_constants = fn->num_constants;
         nir = air_to_nir(ctx, fn->bitcode, fn->size, fn->entry, &opts, mm_air_nir_options(stage), &info, &err);
      }
      if (!nir) {
         mm_set_error("mali-metal: not supported: function %s: %s", fn->entry, err ? err : "untranslatable");
         goto fail_ctx;
      }
      /* Metal sizes the threadgroup at dispatch: the binary reads the size from the table, not from the shader. */
      nir->info.workgroup_size_variable = true;
      nir->info.shared_size = info.threadgroup_bytes;
      air_lower_panfrost_nir(nir);
      const int const_ubo = air_lower_constant_data_to_ubo(nir, &info);
      if (nir->info.num_images && !mm_switch_visible()) {
         mm_set_error("mali-metal: not supported: function %s: texture writes and read-write textures (v6 has them "
                      "as attribute images, which the encoder does not bind; MM_VISIBLE=1 turns them on)", fn->entry);
         goto fail_ctx;
      }
      struct mm_kernel_lower kl = {.table = (int)nir->info.num_ubos};
      NIR_PASS(_, nir, nir_lower_ssbo, NULL);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_kernel_table, nir_metadata_control_flow, &kl);
      if (kl.dynamic_index) {
         mm_set_error("mali-metal: not supported: function %s: a device buffer chosen at run time", fn->entry);
         goto fail_ctx;
      }
      nir->info.num_ubos = kl.table + 1;
      nir->info.num_ssbos = 0;
      uint32_t tex_sizes = 0;
      if (!mm_lower_tex_queries(nir, fn->entry, &kl.table, &tex_sizes))
         goto fail_ctx;
      if (nir->info.num_images)
         mm_lower_srgb_images(nir, kl.table);
      uint32_t ubo_mask;
      const char *unsupported = mm_air_unsupported(nir, &ubo_mask);
      if (unsupported) {
         mm_set_error("mali-metal: not supported: function %s: %s", fn->entry, unsupported);
         goto fail_ctx;
      }
      struct pan_compile_inputs inputs = {.gpu_id = gpu_id};
      pan_preprocess_nir(nir, gpu_id);
#if PAN_ARCH >= 9
      mm_lower_res_indices(nir);
#endif
      pan_postprocess_nir(nir, &inputs, &out->cs.info);
      if (air_nir_compute_reads_stage_in(nir)) {
         mm_set_error("mali-metal: not supported: function %s: a kernel's [[stage_in]] (a compute stage input layout, "
                      "which the dispatch does not fetch)", fn->entry);
         goto fail_ctx;
      }
#if PAN_ARCH >= 9
      const bool merging = valhall_can_merge_workgroups(nir);
#endif
      const unsigned samplers = mm_nir_sampler_count(nir, &info);
      pan_shader_compile(nir, &inputs, &binary, &out->cs.info);
      out->cs.info.sampler_count = MAX2(out->cs.info.sampler_count, samplers);
      out->cs.info.ubo_mask = ubo_mask;
#if PAN_ARCH >= 9
      out->cs.info.cs.allow_merging_workgroups = merging;
#endif
      if (binary.size == 0) {
         mm_set_error("mali-metal: the Bifrost compiler gave no code for %s", fn->entry);
         goto fail_ctx;
      }
      const uint32_t csize = const_ubo >= 0 ? info.constant_data_size : 0;
      const int32_t cubo = csize ? const_ubo : -1;
      if (csize)
         util_dynarray_append_array(&binary, uint8_t, info.constant_data, csize);
      const uint32_t trailer[MM_KERNEL_TRAILER] = {(uint32_t)kl.table, kl.buffers, info.threadgroup_bytes,
                                                   info.has_threadgroup_arg, info.threadgroup_arg_base,
                                                   tex_sizes};
      util_dynarray_append_array(&binary, uint32_t, trailer, MM_KERNEL_TRAILER);
      util_dynarray_append(&binary, csize);
      util_dynarray_append(&binary, cubo);
      ralloc_free(ctx);
      mm_cache_store(dev, key, &out->cs.info, &layout, &binary);
      dev->air_compiles++;
      mm_built(fn->entry, began);
      goto compiled;
   fail_ctx:
      ralloc_free(ctx);
      goto fail;
   }
compiled:;
   /* a binary the cache kept from a process with MM_VISIBLE on is refused as its compile is here */
   if (out->cs.info.images_used && !mm_switch_visible()) {
      mm_set_error("mali-metal: not supported: function %s: texture writes and read-write textures (v6 has them as "
                   "attribute images, which the encoder does not bind; MM_VISIBLE=1 turns them on)", fn->entry);
      goto fail;
   }
   uint32_t csize;
   int32_t cubo;
   const uint32_t tail = 8 + 4 * MM_KERNEL_TRAILER;
   if (binary.size < tail)
      goto broken;
   memcpy(&csize, (const uint8_t *)binary.data + binary.size - 8, 4);
   memcpy(&cubo, (const uint8_t *)binary.data + binary.size - 4, 4);
   uint32_t trailer[MM_KERNEL_TRAILER];
   memcpy(trailer, (const uint8_t *)binary.data + binary.size - tail, sizeof(trailer));
   if (csize > binary.size - tail || (csize && (cubo < 0 || cubo >= (int32_t)out->cs.info.ubo_count)) ||
       trailer[0] >= out->cs.info.ubo_count || trailer[3] > 1 || (trailer[5] >> MM_MAX_TEXTURES))
      goto broken;
   out->table_ubo = (int)trailer[0];
   out->device_buffers = trailer[1];
   out->static_wls = trailer[2];
   out->tg_arg = trailer[3];
   out->tg_arg_base = trailer[4];
   out->texture_sizes = trailer[5];
   mm_air_constant_sizes(fn, out->cs.ubo_read);
   const uint32_t code_size = binary.size - tail - csize;
   out->cs.const_ubo = csize ? cubo : -1;
   out->cs.table_ubo = -1; /* the kernel's own (out->table_ubo) is filled at dispatch */
   out->cs.const_size = csize;
   if (csize) {
      struct pan_ptr cd = pan_pool_alloc_aligned(&dev->state.base, ALIGN_POT(csize, 16), 16);
      if (!cd.cpu)
         goto fail;
      memset(cd.cpu, 0, ALIGN_POT(csize, 16));
      memcpy(cd.cpu, (const uint8_t *)binary.data + code_size, csize);
      out->cs.const_data = cd.gpu;
   }
   out->cs.code = mm_code_upload(dev, binary.data, code_size);
   if (!out->cs.code)
      goto fail;
   out->cs.code_size = code_size;
   util_dynarray_fini(&binary);
   if (!mm_shader_state(dev, &out->cs))
      return false;
#if PAN_ARCH < 9
   /* panvk_shader_upload's RSD of a compute shader */
   struct pan_ptr rsd = pan_pool_alloc_desc(&dev->state.base, RENDERER_STATE);
   if (!rsd.cpu)
      return false;
   memcpy(rsd.cpu, &out->cs.rsd, pan_size(RENDERER_STATE));
   out->rsd = rsd.gpu;
#endif
   return true;
broken:
   mm_set_error("mali-metal: the binary of %s has a broken trailer", fn->entry);
fail:
   util_dynarray_fini(&binary);
   return false;
}
