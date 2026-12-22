/*
 * SPDX-License-Identifier: MIT
 *
 * air_metallib_test: the MTLB container's function list, as air_metallib_parse reads it. Three
 * libraries built here byte by byte: one as the compiler writes it (NAME, OFFT, MDSZ per entry),
 * one with no MDSZ field anywhere (each module then runs to the next module's offset, the last to
 * the end of the bitcode section), and one with an entry whose MDSZ is 0 (an entry with no module:
 * left out, the others still read). Before, the last two were refused whole ("function entry
 * without NAME, OFFT or MDSZ"). Plus the refusals that must stay: a module past the section, an
 * entry without a NAME. The modules are stand-ins (the bitcode magic and filler): only the slicing
 * is under test. Run by bifrost-check.sh.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir_air.h"
#include "util/ralloc.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
   printf(__VA_ARGS__); printf("\n"); } } while (0)

struct buf { uint8_t *p; size_t n, cap; };
static void put(struct buf *b, const void *d, size_t n)
{
   if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 64; b->p = realloc(b->p, b->cap); }
   memcpy(b->p + b->n, d, n); b->n += n;
}
static void p16(struct buf *b, uint16_t v) { uint8_t x[2] = {v, v >> 8}; put(b, x, 2); }
static void p32(struct buf *b, uint32_t v) { uint8_t x[4] = {v, v >> 8, v >> 16, v >> 24}; put(b, x, 4); }
static void p64(struct buf *b, uint64_t v) { p32(b, (uint32_t)v); p32(b, (uint32_t)(v >> 32)); }
static void tag(struct buf *b, const char *t, uint16_t len) { put(b, t, 4); p16(b, len); }

/* mode: 0 MDSZ written, 1 no MDSZ, 2 MDSZ 0 and no module bytes, 3 no NAME */
struct fn { const char *name; size_t size; int mode; };

static struct buf
library(const struct fn *fns, unsigned n, uint64_t bc_len_override)
{
   struct buf list = {0}, code = {0}, lib = {0};
   p32(&list, n);
   for (unsigned i = 0; i < n; i++) {
      struct buf e = {0};
      if (fns[i].mode != 3) {
         tag(&e, "NAME", strlen(fns[i].name) + 1); put(&e, fns[i].name, strlen(fns[i].name) + 1);
      }
      tag(&e, "TYPE", 1); put(&e, "\x02", 1);
      tag(&e, "OFFT", 24); p64(&e, 0); p64(&e, 0); p64(&e, code.n);
      if (fns[i].mode == 0 || fns[i].mode == 3) { tag(&e, "MDSZ", 8); p64(&e, fns[i].size); }
      if (fns[i].mode == 2) { tag(&e, "MDSZ", 8); p64(&e, 0); }
      put(&e, "ENDT", 4);
      p32(&list, e.n + 4); put(&list, e.p, e.n); free(e.p);
      if (fns[i].mode != 2) {
         put(&code, "BC\xc0\xde", 4);
         for (size_t k = 4; k < fns[i].size; k++) put(&code, "\x11", 1);
      }
   }
   uint8_t hdr[0x58] = {0};
   memcpy(hdr, "MTLB", 4);
   uint64_t funcs = 0x58, bc = funcs + list.n, total = bc + code.n, ln = list.n,
            bl = bc_len_override ? bc_len_override : code.n;
   memcpy(hdr + 0x10, &total, 8); memcpy(hdr + 0x18, &funcs, 8); memcpy(hdr + 0x20, &ln, 8);
   memcpy(hdr + 0x48, &bc, 8); memcpy(hdr + 0x50, &bl, 8);
   put(&lib, hdr, sizeof(hdr)); put(&lib, list.p, list.n); put(&lib, code.p, code.n);
   free(list.p); free(code.p);
   return lib;
}

static void
expect(const char *what, const struct fn *fns, unsigned n, const char *const *names,
       const size_t *sizes, unsigned want)
{
   void *ctx = ralloc_context(NULL);
   struct buf b = library(fns, n, 0);
   struct air_metallib lib;
   const char *err = NULL;
   bool ok = air_metallib_parse(ctx, b.p, b.n, &lib, &err);
   CHECK(ok, "%s: refused: %s", what, err ? err : "?");
   if (ok) {
      CHECK(lib.num_functions == want, "%s: %u functions, want %u", what, lib.num_functions, want);
      for (unsigned i = 0; i < lib.num_functions && i < want; i++) {
         CHECK(!strcmp(lib.functions[i].name, names[i]), "%s: function %u is %s, want %s", what, i,
               lib.functions[i].name, names[i]);
         CHECK(lib.functions[i].bitcode_size == sizes[i], "%s: %s is %zu bytes, want %zu", what,
               names[i], lib.functions[i].bitcode_size, sizes[i]);
         CHECK(!memcmp(lib.functions[i].bitcode, "BC\xc0\xde", 4), "%s: %s does not start at its module",
               what, names[i]);
      }
   }
   free(b.p);
   ralloc_free(ctx);
}

static void
refuse(const char *what, const struct fn *fns, unsigned n, uint64_t bc_len, const char *want)
{
   void *ctx = ralloc_context(NULL);
   struct buf b = library(fns, n, bc_len);
   struct air_metallib lib;
   const char *err = NULL;
   bool ok = air_metallib_parse(ctx, b.p, b.n, &lib, &err);
   CHECK(!ok && err && strstr(err, want), "%s: want a refusal \"%s\", got %s", what, want,
         ok ? "a library" : err);
   free(b.p);
   ralloc_free(ctx);
}

int
main(void)
{
   static const char *const abc[] = {"a", "b", "c"}, *const ac[] = {"a", "c"};
   static const size_t s3[] = {40, 64, 24}, s2[] = {40, 24};

   const struct fn plain[] = {{"a", 40, 0}, {"b", 64, 0}, {"c", 24, 0}};
   expect("as the compiler writes it", plain, 3, abc, s3, 3);

   const struct fn nosize[] = {{"a", 40, 1}, {"b", 64, 1}, {"c", 24, 1}};
   expect("no MDSZ at all", nosize, 3, abc, s3, 3);

   const struct fn mixed[] = {{"a", 40, 0}, {"b", 64, 1}, {"c", 24, 0}};
   expect("one entry without MDSZ", mixed, 3, abc, s3, 3);

   const struct fn zero[] = {{"a", 40, 0}, {"b", 64, 2}, {"c", 24, 0}};
   expect("an MDSZ of 0", zero, 3, ac, s2, 2);

   refuse("a module past the section", plain, 3, 50, "outside the bitcode section");
   const struct fn noname[] = {{"a", 40, 0}, {"b", 64, 3}};
   refuse("an entry without a NAME", noname, 2, 0, "NAME");

   if (failures) {
      printf("air_metallib_test: %d FAILED\n", failures);
      return 1;
   }
   printf("air_metallib_test: 4 libraries read, 2 refused, all as expected\n");
   return 0;
}
