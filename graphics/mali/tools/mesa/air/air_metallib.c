/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * The MTLB container of a .metallib: a header, a function list of tagged
 * fields, and one LLVM module per function. Worked out against the files of
 * iOS 16.5 (docs/metal.md, section 9.1; tools/metallib.py is the same in
 * Python).
 */

#include "nir_air.h"

#include <string.h>

#include "util/ralloc.h"

static uint64_t
rd64(const uint8_t *p)
{
   uint64_t v = 0;
   for (int i = 7; i >= 0; i--)
      v = v << 8 | p[i];
   return v;
}

static uint32_t
rd32(const uint8_t *p)
{
   return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t
rd16(const uint8_t *p)
{
   return p[0] | p[1] << 8;
}

static uint32_t
rd32be(const uint8_t *p)
{
   return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static bool metallib_parse_one(void *mem_ctx, const void *data, size_t size, struct air_metallib *lib,
                               const char **error);

/* Whether a function's module is LLVM bitcode (the wrapper 0x0B17C0DE or a bare 'BC' 0xC0DE). */
static bool
is_bitcode(const struct air_metallib_function *f)
{
   static const uint8_t wrapper[4] = {0xde, 0xc0, 0x17, 0x0b}, bare[4] = {'B', 'C', 0xc0, 0xde};
   return f->bitcode_size >= 4 &&
          (!memcmp(f->bitcode, wrapper, 4) || !memcmp(f->bitcode, bare, 4));
}

/* A universal ("fat") metallib, as the system's libraries since iOS 26 ship: a Mach-O fat header (big-endian
 * 0xCAFEBABE, 32-bit fat_arch records of cputype, cpusubtype, offset, size, align) over MTLB slices, one of AIR
 * bitcode and others of a GPU's own binaries. The slice whose functions are bitcode is the one taken. */
bool
air_metallib_parse(void *mem_ctx, const void *data, size_t size, struct air_metallib *lib,
                   const char **error)
{
   memset(lib, 0, sizeof(*lib));
   *error = NULL;
   if (!data && size > 0) {
      *error = "null metallib buffer";
      return false;
   }
   const uint8_t *b = data;
   if (size >= 8 && rd32be(b) == 0xcafebabeu) {
      uint32_t n = rd32be(b + 4);
      if (n == 0 || n > 16 || 8 + (uint64_t)n * 20 > size) {
         memset(lib, 0, sizeof(*lib));
         *error = "fat metallib header runs past the file";
         return false;
      }
      const char *last = "fat metallib without an AIR bitcode slice";
      for (uint32_t i = 0; i < n; i++) {
         const uint8_t *a = b + 8 + i * 20;
         uint64_t off = rd32be(a + 8), len = rd32be(a + 12);
         const char *e = NULL;
         if (off > size || len > size - off || !metallib_parse_one(mem_ctx, b + off, len, lib, &e)) {
            last = e ? e : "fat metallib slice runs past the file";
            continue;
         }
         if (lib->num_functions && is_bitcode(&lib->functions[0])) {
            *error = NULL;
            return true;
         }
      }
      memset(lib, 0, sizeof(*lib));
      *error = last;
      return false;
   }
   return metallib_parse_one(mem_ctx, data, size, lib, error);
}

static bool
metallib_parse_one(void *mem_ctx, const void *data, size_t size, struct air_metallib *lib,
                   const char **error)
{
   const uint8_t *b = data;
   memset(lib, 0, sizeof(*lib));
   *error = NULL;

   if (size < 0x58 || memcmp(b, "MTLB", 4) != 0) {
      *error = "not an MTLB container";
      return false;
   }
   lib->version_major = rd16(b + 4);
   lib->version_minor = rd16(b + 6);
   uint64_t total = rd64(b + 0x10);
   uint64_t funcs = rd64(b + 0x18);
   uint64_t bc_off = rd64(b + 0x48);
   uint64_t bc_len = rd64(b + 0x50);
   if (total > size || funcs > size || size - funcs < 4 ||
       bc_off > size || bc_len > size - bc_off) {
      *error = "MTLB header points past the file";
      return false;
   }

   const uint8_t *p = b + funcs;
   uint32_t count = rd32(p);
   p += 4;
   if (count > (size - (size_t)funcs - 4) / 4) {
      *error = "MTLB function count exceeds file size";
      return false;
   }
   lib->functions = rzalloc_array(mem_ctx, struct air_metallib_function, count ? count : 1);
   /* An entry's module is OFFT's third word into the bitcode section, MDSZ long. Not every
    * library has both: an entry with no OFFT, or an MDSZ of 0, has no module here (it is
    * left out, not fatal to the whole library); a library written without MDSZ gives each
    * module the room up to the next module's offset, or to the end of the section. Taken
    * from UniXNU NativeMetal's mtlb_parser.cpp (BSD-2-Clause-Patent, cd6ba94), where a
    * library with one such entry used to be refused here entire. */
   uint64_t *offs = ralloc_array(lib->functions, uint64_t, count ? count : 1);
   uint64_t *sizes = ralloc_array(lib->functions, uint64_t, count ? count : 1);
   bool *sized = ralloc_array(lib->functions, bool, count ? count : 1);
   for (uint32_t i = 0; i < count; i++) {
      if ((size_t)(b + size - p) < 4) {
         *error = "function list runs past the file";
         return false;
      }
      uint32_t len = rd32(p);
      if (len < 4 || (size_t)(b + size - p) < len) {
         *error = "function entry runs past the file";
         return false;
      }
      const uint8_t *q = p + 4, *end = p + len;
      struct air_metallib_function *f = &lib->functions[lib->num_functions];
      memset(f, 0, sizeof(*f));
      f->type = -1;
      uint64_t module_off = 0, module_size = 0;
      bool have_off = false, have_size = false;
      while (q + 6 <= end && memcmp(q, "ENDT", 4) != 0) {
         uint16_t vlen = rd16(q + 4);
         const uint8_t *v = q + 6;
         if (v + vlen > end) {
            *error = "function field runs past its entry";
            return false;
         }
         if (!memcmp(q, "NAME", 4)) {
            f->name = ralloc_strndup(mem_ctx, (const char *)v, vlen);
         } else if (!memcmp(q, "TYPE", 4) && vlen >= 1) {
            f->type = v[0];
         } else if (!memcmp(q, "OFFT", 4) && vlen >= 24) {
            module_off = rd64(v + 16);
            have_off = true;
         } else if (!memcmp(q, "MDSZ", 4) && vlen >= 8) {
            module_size = rd64(v);
            have_size = true;
         }
         q = v + vlen;
      }
      p = end;
      if (!f->name) {
         *error = "function entry without a NAME";
         return false;
      }
      if (!have_off || (have_size && !module_size))
         continue;   /* no module in this library */
      if (module_off >= bc_len || (have_size && module_size > bc_len - module_off)) {
         *error = "function module outside the bitcode section";
         return false;
      }
      offs[lib->num_functions] = module_off;
      sizes[lib->num_functions] = module_size;
      sized[lib->num_functions] = have_size;
      lib->num_functions++;
   }
   for (unsigned i = 0; i < lib->num_functions; i++) {
      if (!sized[i]) {
         uint64_t next = bc_len;
         for (unsigned j = 0; j < lib->num_functions; j++)
            if (offs[j] > offs[i] && offs[j] < next)
               next = offs[j];
         sizes[i] = next - offs[i];
      }
      lib->functions[i].bitcode = b + bc_off + offs[i];
      lib->functions[i].bitcode_size = sizes[i];
   }
   return true;
}

const char *
air_metallib_type_name(int type)
{
   /* the container's TYPE tag; 4 is what the 135 stitchable functions of
    * PortraitFilters carry, whose metadata says air.visible
    */
   switch (type) {
   case 0: return "vertex";
   case 1: return "fragment";
   case 2: return "kernel";
   case 3: return "unqualified";
   case 4: return "visible";
   case 5: return "extern";
   case 6: return "intersection";
   default: return "unknown";
   }
}
