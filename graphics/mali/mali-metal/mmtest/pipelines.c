/* SPDX-License-Identifier: MIT */
/*
 * mm-pipelines: a process's render pipelines made again through mali-metal, on the fake GPU, with the shaders of the
 * library they were made from (QuartzCore's default.metallib, read where it lies; nothing of it is kept or printed
 * but function names and counts).
 *
 *   mm-pipelines LIBRARY[:LIBRARY...]|@LIBRARIES [pipelines.log]
 *
 * LIBRARY is a .metallib, a bare AIR module (.bc/.air), or "builtin" for mali-metal's built-in functions; several are
 * joined by ':' or listed in a file (@LIBRARIES, one a line), and a function is made from the first that has it (the
 * journal does not say which library it came from: QuartzCore's, RenderBox's, SiriUICore's, a video processor's).
 * MM_PIPELINES_KERNELS=1 (or =FILE, the libraries to take) also makes every kernel of the libraries as a compute
 * pipeline (make_kernels below), and the journal's K lines are compute pipelines made again with their constants.
 * pipelines.log is the frontend's pipeline
 * journal (SWEET_MTL2_LOG_PIPELINES=1 in mtl2-env; NativeBridgeMetalFrontend.mm, journalRenderPipeline): one "R" line
 * per render pipeline creation with both functions, their constant values, the colour attachments with their
 * blending, the depth and stencil formats, the sample count, the topology and the vertex descriptor. Every distinct
 * line is made once, through nmb_function_new_specialized and nmb_render_pipeline_new as the frontend calls them,
 * and the result is counted: built, or refused with its reason. Without a journal, every function of the library is
 * made on its own (nmb_function_new): what a pipeline needs first.
 *
 * MM_PIPELINES_DRAW=1 also draws with every pipeline it builds (draw_pipeline below): a pass, the functions' bindings,
 * one triangle, committed on the fake GPU and its job chains through pandecode -- the draw-time half of a frame.
 *
 * MM_PIPELINES_FRAME=1 also replays a first frame with them (frame_* below): every built pipeline in ONE command buffer
 * of the shape backboardd's frames have (docs/ios27/GPU-PASSES.md §1): offscreen passes into private targets of each
 * pipeline's colour formats, a 5-level target drawn level by level from views of the level before, and the drawable --
 * 828x1702 BGRA8 over an IOSurface, its extra colours memoryless -- loaded, drawn and stored last; each function's
 * textures are the targets of earlier passes where it samples a 2D one. The command buffer is committed as Core
 * Animation's server commits a frame (commitAndWaitUntilSubmitted: scheduled once the last pass is in the kernel's
 * queue), waited for, and every chain goes through pandecode. Any refusal or unclean chain fails the run.
 *
 * MM_PIPELINES_LIST=1 lists each function's type (1 vertex, 2 fragment, 3 kernel; 0 refused) and name.
 *
 * MM_PIPELINES_TIMES=1 prints every journal line's compile time ("time: <ms> for <functions>"), not only those over a
 * second: two Mesa builds compared over one journal (mesa26-bifrost-loop-blocks: 491 s -> 53 s over phone 2's).
 *
 * MM_PIPELINES_CACHE=DIR gives the device DIR as its shader cache, as the frontend gives a process its cache directory
 * (/var/local/m2v-cache/u<uid> on the phone): the binaries land in DIR/mali-metal/<key>.bin, named by their content
 * alone (the G72's gpu_id, the function's bitcode, its constant values, the targets, the linked layout), so a cache
 * made here from a phone's journal is the one that phone's first launch would have written -- with the same Mesa pin
 * and patches, and the same MM_CACHE_VERSION. The last line says how many were written and found.
 *
 * Exit status: 0 when every pipeline (or function) was made, 1 when some were not, 2 on a usage or input error.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mali_metal.h"
#include "mmd_abi.h"
#include "../tests/mm_test.h"
#include "isolate.h"

enum mm_isolate_result mm_compute_pipeline_isolated(NmbDevice *dev, NmbFunction *fn, char *why, size_t size);

#define MAX_REASONS 64

static struct {
   char text[160];
   unsigned count;
   char example[96];
} reasons[MAX_REASONS];
static unsigned nr_reasons;

static void
count_reason(const char *why, const char *example)
{
   char text[160];
   /* the reason without the function's name, so one cause is one line (the first 150 characters) */
   why = why && *why ? why : "(no reason)";
   const char *fn = strstr(why, "function ");
   const char *colon = fn ? strstr(fn, ": ") : NULL;
   if (fn && colon && !memchr(fn + 9, ' ', (size_t)(colon - fn - 9)))
      snprintf(text, sizeof(text), "%.*sfunction ...%.130s", (int)(fn - why), why, colon);
   else
      snprintf(text, sizeof(text), "%.150s", why);
   for (unsigned i = 0; i < nr_reasons; i++) {
      if (!strcmp(reasons[i].text, text)) {
         reasons[i].count++;
         return;
      }
   }
   if (nr_reasons == MAX_REASONS) {
      reasons[MAX_REASONS - 1].count++;
      return;
   }
   snprintf(reasons[nr_reasons].text, sizeof(reasons[0].text), "%s", text);
   snprintf(reasons[nr_reasons].example, sizeof(reasons[0].example), "%s", example);
   reasons[nr_reasons++].count = 1;
}

static double
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   const long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   char *buf = n > 0 ? malloc((size_t)n + 1) : NULL;
   if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
      free(buf);
      buf = NULL;
   }
   fclose(f);
   if (buf) {
      buf[n] = 0;
      *size = (size_t)n;
   }
   return buf;
}

/* ---- the journal's R line ------------------------------------------------------------------------------------- */

#define MAX_CONSTANTS 512

struct fn_spec {
   char name[160];
   struct NmbConstant c[MAX_CONSTANTS];
   char cname[MAX_CONSTANTS][96];
   uint8_t bytes[MAX_CONSTANTS][64];
   unsigned count;
};

/* "NAME k1:type:hex k2:type:hex ..." (a constant by index is "#N:type:hex"); NAME "-": no function */
static bool
parse_function(char *seg, struct fn_spec *fs)
{
   char *save = NULL, *tok = strtok_r(seg, " ", &save);
   if (!tok)
      return false;
   snprintf(fs->name, sizeof(fs->name), "%s", tok);
   fs->count = 0;
   while ((tok = strtok_r(NULL, " ", &save))) {
      char *type = strrchr(tok, ':');
      if (!type || type == tok)
         return false;
      *type = 0;
      char *hex = type + 1;
      type = strrchr(tok, ':');
      if (!type)
         return false;
      *type++ = 0;
      if (fs->count == MAX_CONSTANTS)
         return false;
      const unsigned i = fs->count++;
      struct NmbConstant *c = &fs->c[i];
      memset(c, 0, sizeof(*c));
      c->type = strtoull(type, NULL, 10);
      if (tok[0] == '#') {
         c->index = strtoull(tok + 1, NULL, 10);
      } else {
         snprintf(fs->cname[i], sizeof(fs->cname[i]), "%s", tok);
         c->name = fs->cname[i];
      }
      const size_t n = strlen(hex) / 2;
      if (n > sizeof(fs->bytes[i]))
         return false;
      for (size_t b = 0; b < n; b++) {
         unsigned v;
         if (sscanf(hex + 2 * b, "%2x", &v) != 1)
            return false;
         fs->bytes[i][b] = (uint8_t)v;
      }
      c->bytes = fs->bytes[i];
      c->length = n;
   }
   return true;
}

struct r_line {
   struct NmbRenderPipelineDescriptor d;
   struct fn_spec v, f;
   struct fn_spec linked[4]; /* the functions linked with a stage ("| l NAME->AS constants", a vertex function's "| m") */
   bool vertex_linked[4];
   unsigned nr_linked;
   int journal_ok;
   char label[96];
};

static uint64_t
field(const char *line, const char *key)
{
   const char *p = strstr(line, key);
   return p ? strtoull(p + strlen(key), NULL, 10) : 0;
}

/* One R line into a descriptor and its two functions. The line is edited in place. */
static bool
parse_r(char *line, struct r_line *r)
{
   memset(r, 0, sizeof(*r));
   char *segs[8];
   unsigned n = 0;
   for (char *p = line; n < 8;) {
      segs[n++] = p;
      char *bar = strstr(p, " | ");
      if (!bar)
         break;
      *bar = 0;
      p = bar + 3;
   }
   if (n < 3 || strncmp(segs[1], "v ", 2) || strncmp(segs[2], "f ", 2))
      return false;
   char *head = segs[0];
   r->journal_ok = (int)field(head, " ok=");
   r->d.samples = field(head, " samples=");
   r->d.topology = field(head, " topo=");
   r->d.depth_format = field(head, " ds=");
   const char *slash = strstr(head, " ds=");
   slash = slash ? strchr(slash, '/') : NULL;
   r->d.stencil_format = slash ? strtoull(slash + 1, NULL, 10) : 0;
   r->d.rasterization = 1;
   const char *label = strstr(head, " label=");
   if (label)
      sscanf(label + 7, "%95s", r->label);
   for (char *p = label ? strstr(label, " c") : NULL; p; p = strstr(p + 1, " c")) {
      unsigned i;
      unsigned long long v[9];
      if (sscanf(p, " c%u=%llu:%llu:%llu:%llu:%llu:%llu:%llu:%llu:%llu", &i, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                 &v[6], &v[7], &v[8]) == 10 && i < 8)
         r->d.colors[i] = (struct NmbColorAttachment){v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]};
   }
   for (char *p = label ? strstr(label, " a") : NULL; p; p = strstr(p + 1, " a")) {
      unsigned i;
      unsigned long long v[6];
      if (sscanf(p, " a%u=%llu:%llu:%llu:%llu:%llu:%llu", &i, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 7 && i < 31 &&
          v[2] < 31) {
         r->d.attributes[i] = (struct NmbVertexAttribute){v[0], v[1], v[2]};
         r->d.layouts[v[2]] = (struct NmbVertexLayout){v[3], v[4], v[5]};
         r->d.vertex_inputs = 1;
      }
   }
   for (unsigned i = 3; i < n; i++) {
      if ((segs[i][0] != 'l' && segs[i][0] != 'm') || segs[i][1] != ' ')
         continue;
      if (r->nr_linked == 4)
         return false;
      r->vertex_linked[r->nr_linked] = segs[i][0] == 'm';
      if (!parse_function(segs[i] + 2, &r->linked[r->nr_linked++]))
         return false;
   }
   return parse_function(segs[1] + 2, &r->v) && parse_function(segs[2] + 2, &r->f);
}

/* The journal's S lines: "name=BASE->ALIAS" -- a function the process specialized (newFunctionWithName:
 * constantValues:) under a name of its own (QuartzCore's VfxXh is fixed_vert_lph_spc with its constants; the R lines
 * carry the constants and name the alias). The alias is what an R line says; the library has BASE. */
/* Grown as the journal needs: a fixed table of 256 dropped every alias after the 256th, so each pipeline naming one was
 * refused here ("a render pipeline without a vertex and a fragment function") and never reached the warm cache --
 * Core Animation's Liquid Glass surfaces alone specialize several hundred (Control Centre's ~16 glass pipelines were
 * among the dropped ones: ccfreeze-1217, the first open compiled them on the phone's render thread, ~1 s each). */
struct alias {
   char alias[96], base[96];
};
static struct alias *aliases;
static unsigned nr_aliases, cap_aliases;

static void
read_aliases(const char *text)
{
   for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
      if (strncmp(p, "S ", 2))
         continue;
      const char *name = strstr(p, " name=");
      const char *eol = strchr(p, '\n');
      if (!name || (eol && name > eol))
         continue;
      char base[96], alias[96];
      if (sscanf(name + 6, "%95[^- \n]->%95[^ \n]", base, alias) != 2)
         continue;
      bool known = false;
      for (unsigned i = 0; i < nr_aliases && !known; i++)
         known = !strcmp(aliases[i].alias, alias);
      if (known)
         continue;
      if (nr_aliases == cap_aliases) {
         const unsigned cap = cap_aliases ? 2 * cap_aliases : 256;
         struct alias *grown = realloc(aliases, cap * sizeof(*aliases));
         if (!grown) {
            fprintf(stderr, "mm-pipelines: out of memory for %u specialized names\n", cap);
            exit(2);
         }
         aliases = grown;
         cap_aliases = cap;
      }
      snprintf(aliases[nr_aliases].alias, sizeof(aliases[0].alias), "%s", alias);
      snprintf(aliases[nr_aliases].base, sizeof(aliases[0].base), "%s", base);
      nr_aliases++;
   }
}

static const char *
base_name(const char *name)
{
   for (unsigned i = 0; i < nr_aliases; i++)
      if (!strcmp(aliases[i].alias, name))
         return aliases[i].base;
   return name;
}

/* ---- the libraries ------------------------------------------------------------------------------------------ */

/* The journal does not say which library a function came from (Metal's newDefaultLibrary, a framework's
 * default.metallib, a bundle's), and the key of a binary is the function's bitcode and constants, not its library.
 * So mm-pipelines is given every library a journal's processes could have named -- QuartzCore's first, then RenderBox's,
 * SiriUICore's, the video processors', MPS's ... (mk-mali-metal-cache.sh MM_CACHE_ROOT: every .metallib of the root) --
 * and a function is made from the first library that has it. With QuartzCore's alone, SpringBoard's RenderBox and Siri
 * pipelines and cameracaptured's were refused on the host ("no function ... in the library") and every fresh root
 * compiled them on the phone at its first boot. */
struct library {
   char *path;
   NmbLibrary *lib;
   void *bytes;
   char **names; /* sorted */
   uint32_t count;
};
static struct library *libs;
static unsigned nr_libs;
static unsigned long resolved_elsewhere; /* functions made from a library other than the first */
static unsigned long twins; /* pipelines made once more of another library's functions of the same names */

static int
cmp_name(const void *a, const void *b)
{
   return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool
library_has(const struct library *l, const char *name)
{
   return l->count && bsearch(&name, l->names, l->count, sizeof(*l->names), cmp_name);
}

/* "builtin", a .metallib, or bare AIR bitcode (a .bc or .air file: one function, its name the module's entry) */
static bool
open_library(NmbDevice *dev, char *path, struct library *l)
{
   memset(l, 0, sizeof(*l));
   l->path = path;
   if (!strcmp(path, "builtin")) {
      l->lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   } else {
      size_t size = 0, n = strlen(path);
      if (!(l->bytes = read_file(path, &size))) {
         fprintf(stderr, "mm-pipelines: cannot read %s\n", path);
         return false;
      }
      const bool air = (n > 3 && !strcmp(path + n - 3, ".bc")) || (n > 4 && !strcmp(path + n - 4, ".air"));
      l->lib = mmd_library_new(dev, l->bytes, size, air);
   }
   if (!l->lib) {
      fprintf(stderr, "mm-pipelines: the library %s: %s\n", path, mmd_last_error());
      free(l->bytes);
      l->bytes = NULL;
      return false;
   }
   l->count = mmd_library_function_count(l->lib);
   l->names = calloc(l->count ? l->count : 1, sizeof(*l->names));
   for (uint32_t i = 0; i < l->count; i++) {
      char name[256];
      mmd_library_function_name(l->lib, i, name, sizeof(name));
      l->names[i] = strdup(name);
   }
   qsort(l->names, l->count, sizeof(*l->names), cmp_name);
   return true;
}

static void
close_library(struct library *l)
{
   for (uint32_t i = 0; i < l->count; i++)
      free(l->names[i]);
   free(l->names);
   mmd_library_release(l->lib);
   free(l->bytes);
   free(l->path);
}

/* LIBRARY: one path, several joined by ':', or @FILE (one path a line). A library that cannot be read or parsed is
 * named and skipped when there are others (a root holds a few hundred; one Apple ships in a format the front end
 * cannot read must not stop the rest); the first one must open. */
static bool
open_libraries(NmbDevice *dev, const char *arg)
{
   char *list = NULL;
   if (arg[0] == '@') {
      size_t n;
      if (!(list = read_file(arg + 1, &n))) {
         fprintf(stderr, "mm-pipelines: cannot read %s\n", arg + 1);
         return false;
      }
   } else {
      list = strdup(arg);
   }
   const char *sep = arg[0] == '@' ? "\n" : ":";
   unsigned skipped = 0;
   for (char *save = NULL, *p = strtok_r(list, sep, &save); p; p = strtok_r(NULL, sep, &save)) {
      if (!*p || *p == '#')
         continue;
      libs = realloc(libs, (nr_libs + 1) * sizeof(*libs));
      char *path = strdup(p);
      if (open_library(dev, path, &libs[nr_libs])) {
         nr_libs++;
         continue;
      }
      free(path);
      if (!nr_libs) {
         free(list);
         return false;
      }
      skipped++;
   }
   free(list);
   if (!nr_libs) {
      fprintf(stderr, "mm-pipelines: no library\n");
      return false;
   }
   if (nr_libs > 1 || skipped) {
      unsigned long fns = 0;
      for (unsigned i = 0; i < nr_libs; i++)
         fns += libs[i].count;
      printf("mm-pipelines: %u libraries (%lu functions), %u not readable\n", nr_libs, fns, skipped);
   }
   return true;
}

/* One name stands in several libraries at times (uber_fragment is PencilKit's and RenderBox's), and the journal does
 * not say whose it was: the pipelines are made of every library's that has it, one library at a time (`from`). */
static const struct library *from;

static const char *
library_name_of(const struct fn_spec *fs, char *own, size_t size)
{
   snprintf(own, size, "%s", fs->name);
   char *as = strstr(own, "->");
   if (as) {
      *as = 0;
      return own;
   }
   return base_name(fs->name);
}

static bool
from_has(const struct library *l, const struct fn_spec *fs)
{
   char own[sizeof(fs->name)];
   return !strcmp(fs->name, "-") || library_has(l, library_name_of(fs, own, sizeof(own)));
}

static NmbFunction *
make_function(const struct fn_spec *fs)
{
   if (!strcmp(fs->name, "-"))
      return NULL;
   /* a linked function's "NAME->AS": AS is what the shaders call it by, and one AS stands for many functions */
   char own[sizeof(fs->name)];
   snprintf(own, sizeof(own), "%s", fs->name);
   char *as = strstr(own, "->");
   if (as) {
      *as = 0;
      as += 2;
   }
   const char *name = as ? own : base_name(fs->name);
   NmbLibrary *lib = libs[0].lib; /* none has it: the first library's refusal says so */
   if (from && library_has(from, name)) {
      resolved_elsewhere += from != libs;
      return mmd_function_new_with_descriptor(from->lib, name, as, 0, fs->c, fs->count, fs->count != 0);
   }
   for (unsigned i = 0; i < nr_libs; i++) {
      if (library_has(&libs[i], name)) {
         lib = libs[i].lib;
         resolved_elsewhere += i > 0;
         break;
      }
   }
   return mmd_function_new_with_descriptor(lib, name, as, 0, fs->c, fs->count, fs->count != 0);
}

/* ---- texture shapes (the console's "native-metal: texture" lines) ---------------------------------------------- */

static struct {
   unsigned lines, made, failed, mipmapped, mip_refused;
} tex;

static void
replay_texture(NmbDevice *dev, NmbQueue *q, const char *line)
{
   const char *t = strstr(line, "native-metal: texture ");
   char how[16];
   unsigned long fmt, usage, storage, type, w, h, mips;
   if (!t || sscanf(t, "native-metal: texture %15s fmt %lu", how, &fmt) != 2)
      return;
   const char *u = strstr(t, " usage ");
   if (!u || sscanf(u, " usage %lx storage %lu type %lu %lux%lu mips %lu", &usage, &storage, &type, &w, &h, &mips) != 6)
      return;
   if (strstr(t, "(held as RGBA16Float)"))
      fmt = 115; /* SWEET_MTL2_DEXR's extended-range formats, held as the frontend holds them */
   tex.lines++;
   const struct NmbTextureDescriptor d = {.type = type, .format = fmt, .width = w, .height = h, .depth = 1,
                                          .levels = mips, .samples = 1, .array_length = 1, .usage = usage,
                                          .options = storage << 4};
   /* the frontend's three ways: "device" (the driver's memory), "heap" (a heap's, as Core Animation's automatic heap
    * places it) and "memory" (over a buffer's bytes: an IOSurface or a buffer, one level, the linear row pitch) */
   NmbHeap *heap = NULL;
   NmbBuffer *buffer = NULL;
   NmbTexture *texture = NULL;
   if (!strcmp(how, "heap")) {
      uint64_t sa[2];
      if (mmd_device_heap_texture_size_and_align(dev, &d, sa) && (heap = mmd_heap_new(dev, 0, sa[0], storage << 4)))
         texture = mmd_heap_new_texture(heap, &d, UINT64_MAX);
   } else if (!strcmp(how, "memory")) {
      const uint64_t pitch = mmd_device_linear_bytes_per_row(dev, fmt, w);
      if (pitch && (buffer = mmd_buffer_new(dev, pitch * h, storage << 4, NULL)))
         texture = mmd_texture_new_on_buffer(buffer, &d, 0, pitch, true);
   } else {
      texture = mmd_texture_new(dev, &d);
   }
   char example[96];
   snprintf(example, sizeof(example), "texture %s fmt %lu storage %lu type %lu %lux%lu mips %lu", how, fmt, storage,
            type, w, h, mips);
   if (!texture) {
      tex.failed++;
      count_reason(mmd_last_error(), example);
      mmd_buffer_release(buffer);
      mmd_heap_release(heap);
      return;
   }
   tex.made++;
   if (mips > 1 && storage != 3 /* memoryless: nothing to generate into */) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = cb ? mmd_blit_encoder_new(cb) : NULL;
      const bool ok = e && mmd_blit_generate_mipmaps(e, texture);
      if (!ok) {
         tex.mip_refused++;
         count_reason(mmd_last_error(), example);
      }
      if (e)
         mmd_encoder_end(e);
      if (cb && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0 && ok)
         tex.mipmapped++;
      mmd_command_buffer_release(cb);
   }
   mmd_texture_release(texture);
   mmd_buffer_release(buffer);
   mmd_heap_release(heap);
}

/* ---- draws (MM_PIPELINES_DRAW=1) ------------------------------------------------------------------------------ */

/* Each built pipeline drawn once, as a frame would: a pass into targets of its colour formats (loaded, so framebuffer
 * fetch has something to read), a buffer at every buffer index its two functions and its vertex descriptor name, a
 * texture at every texture index (1D where the function samples a 1D texture), a sampler at every API sampler index,
 * one triangle. The command buffer is committed and waited for, and every job chain it submitted goes through
 * pandecode. What this finds is what the phone would refuse or the GPU would fault on at the first frame that draws
 * with the pipeline: the draw-time half of a frame, for every pipeline the journal names. Buffers are zeros (the
 * vertices degenerate), so nothing is rendered; what is checked is the encoding. */
static struct {
   unsigned tried, drawn, refused, failed, undecodable, chains;
   NmbBuffer *buffer;
   NmbTexture *tex2d, *tex1d;
   NmbSampler *sampler;
} drw;

#define DRAW_W 64
#define DRAW_H 64
#define DRAW_BUFFER (256 * 1024)

static void
draw_count_error(const char *example)
{
   const char *why = mmd_last_error();
   if (strstr(why, "not supported"))
      drw.refused++;
   else
      drw.failed++;
   count_reason(why, example);
}

static void
draw_bind(NmbEncoder *e, uint32_t stage, const NmbFunction *fn, bool *ok)
{
   struct mm_air_binding b[96];
   const unsigned n = mm_air_function_bindings(mm_function_air(fn), b, 96);
   if (getenv("MM_PIPELINES_BINDINGS")) {
      for (unsigned i = 0; i < n; i++)
         fprintf(stderr, "mm-pipelines: stage %u binding kind %u (AIR %u) index %u size %u %s\n", stage, b[i].kind,
                 b[i].air_kind, b[i].index, b[i].size, b[i].type_name ? b[i].type_name : "");
   }
   for (unsigned i = 0; i < n && *ok; i++) {
      if (b[i].kind == 0 && b[i].size > DRAW_BUFFER) {
         fprintf(stderr, "mm-pipelines: buffer %u of %u bytes is past the draws' %u\n", b[i].index, b[i].size,
                 DRAW_BUFFER);
         continue;
      }
      *ok = b[i].kind == 0   ? mmd_encoder_set_buffer(e, stage, drw.buffer, 0, b[i].index)
            : b[i].kind == 1 ? mmd_encoder_set_texture(e, stage, b[i].one_d ? drw.tex1d : drw.tex2d, b[i].index)
                             : mmd_encoder_set_sampler(e, stage, drw.sampler, b[i].index);
   }
}

static void
draw_pipeline(NmbDevice *dev, NmbQueue *q, NmbRenderPipeline *rp, const struct NmbRenderPipelineDescriptor *d,
              const char *example)
{
   drw.tried++;
   if (getenv("MM_PIPELINES_BINDINGS"))
      fprintf(stderr, "mm-pipelines: draw %s\n", example);
   if (!drw.buffer) {
      const struct NmbTextureDescriptor t2 = {.type = 2, .format = 70, .width = 16, .height = 16, .depth = 1,
                                              .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
      const struct NmbTextureDescriptor t1 = {.type = 0, .format = 55, .width = 256, .height = 1, .depth = 1,
                                              .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
      const struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .max_anisotropy = 1,
                                              .lod_max = 1000.0f};
      drw.buffer = mmd_buffer_new(dev, DRAW_BUFFER, 0, NULL);
      drw.tex2d = mmd_texture_new(dev, &t2);
      drw.tex1d = mmd_texture_new(dev, &t1);
      drw.sampler = mmd_sampler_new(dev, &sd);
   }
   struct NmbRenderPassDescriptor pass = {.width = DRAW_W, .height = DRAW_H, .array_length = 1, .samples = 1};
   NmbTexture *targets[8] = {NULL};
   bool ok = drw.buffer && drw.tex2d && drw.tex1d && drw.sampler;
   for (unsigned i = 0; i < 8 && ok; i++) {
      if (!d->colors[i].format)
         continue;
      const struct NmbTextureDescriptor td = {.type = 2, .format = d->colors[i].format, .width = DRAW_W,
                                              .height = DRAW_H, .depth = 1, .levels = 1, .samples = 1,
                                              .array_length = 1, .usage = 0x5, .options = 2 << 4};
      ok = (targets[i] = mmd_texture_new(dev, &td)) != NULL;
      pass.colors[i] = (struct NmbPassAttachment){.texture = targets[i], .load = 1 /* load */, .store = 1};
   }
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   const unsigned first = f ? f->nr_submits : 0;
   NmbCommandBuffer *cb = ok ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &pass) : NULL;
   ok = e && mmd_render_set_pipeline(e, rp);
   const double viewport[6] = {0, 0, DRAW_W, DRAW_H, 0, 1};
   ok = ok && mmd_render_set_viewport(e, viewport);
   draw_bind(e, 1, d->vertex, &ok);
   draw_bind(e, 2, d->fragment, &ok);
   for (unsigned i = 0; i < 31 && ok && d->vertex_inputs; i++) {
      if (d->layouts[i].stride)
         ok = mmd_encoder_set_buffer(e, 1, drw.buffer, 0, i);
   }
   ok = ok && mmd_render_draw(e, 3 /* MTLPrimitiveTypeTriangle */, 0, 3, 1, 0);
   if (!ok)
      draw_count_error(example);
   if (e && !mmd_encoder_end(e) && ok) {
      ok = false;
      draw_count_error(example);
   }
   if (cb && ok) {
      if (!mmd_command_buffer_commit(cb) || mmd_command_buffer_wait(cb, 5000) != 0) {
         ok = false;
         draw_count_error(example);
      }
   }
   if (ok) {
      drw.drawn++;
      for (unsigned s = first; f && s < f->nr_submits; s++) {
         const struct mm_fake_submit *sub = &f->submits[s % MM_FAKE_MAX_SUBMITS];
         const uint64_t jcs[2] = {sub->vtc_jc, sub->frag_jc};
         for (unsigned j = 0; j < 2; j++) {
            char *text = NULL;
            if (!jcs[j])
               continue;
            drw.chains++;
            if (!mm_test_decode(f, jcs[j], &text)) {
               drw.undecodable++;
               count_reason(j ? "pandecode: a fragment chain it does not accept" :
                                "pandecode: a vertex/tiler chain it does not accept", example);
               if (getenv("MM_PIPELINES_DUMP"))
                  fprintf(stderr, "==== %s ====\n%s\n", example, text ? text : "");
            }
            free(text);
         }
      }
   }
   mmd_command_buffer_release(cb);
   for (unsigned i = 0; i < 8; i++)
      mmd_texture_release(targets[i]);
}

static void
draw_finish(void)
{
   mmd_buffer_release(drw.buffer);
   mmd_texture_release(drw.tex2d);
   mmd_texture_release(drw.tex1d);
   mmd_sampler_release(drw.sampler);
}

/* ---- a first frame (MM_PIPELINES_FRAME=1) --------------------------------------------------------------------- */

#define FRAME_MAX 512
#define FRAME_DW 828
#define FRAME_DH 1702

static struct {
   unsigned n;
   struct {
      NmbRenderPipeline *rp;
      struct NmbRenderPipelineDescriptor d;
      NmbFunction *vf, *ff;
      char example[96];
   } p[FRAME_MAX];
   char refused[1024];
   unsigned passes, draws, pipelines_drawn;
} frm;

static bool
frame_wanted(void)
{
   return getenv("MM_PIPELINES_FRAME") && *getenv("MM_PIPELINES_FRAME") == '1';
}

static bool
frame_keep(NmbRenderPipeline *rp, const struct NmbRenderPipelineDescriptor *d, NmbFunction *vf, NmbFunction *ff,
           const char *example)
{
   if (frm.n == FRAME_MAX)
      return false;
   frm.p[frm.n].rp = rp;
   frm.p[frm.n].d = *d;
   frm.p[frm.n].vf = vf;
   frm.p[frm.n].ff = ff;
   snprintf(frm.p[frm.n].example, sizeof(frm.p[0].example), "%s", example);
   frm.n++;
   return true;
}

static void
frame_refused(const char *what, const char *example)
{
   const size_t len = strlen(frm.refused);
   snprintf(frm.refused + len, sizeof(frm.refused) - len, "%s%s [%s]: %s", len ? "; " : "", what, example,
            mmd_last_error());
   count_reason(mmd_last_error(), example);
}

/* the colour formats of a pipeline, as a key: two pipelines of one key draw in one pass */
static bool
frame_same_targets(const struct NmbRenderPipelineDescriptor *a, const struct NmbRenderPipelineDescriptor *b)
{
   for (unsigned i = 0; i < 8; i++)
      if (a->colors[i].format != b->colors[i].format)
         return false;
   return true;
}

/* a function's bindings: buffers, samplers, and textures -- 1D and 3D ones of their kind, a 2D one SOURCE */
static bool
frame_bind(NmbEncoder *e, uint32_t stage, const NmbFunction *fn, NmbTexture *source, NmbTexture *tex3d)
{
   struct mm_air_binding b[96];
   const unsigned n = mm_air_function_bindings(mm_function_air(fn), b, 96);
   bool ok = true;
   for (unsigned i = 0; i < n && ok; i++) {
      if (b[i].kind == 0 && b[i].size > DRAW_BUFFER)
         continue;
      const bool three_d = b[i].type_name && strstr(b[i].type_name, "texture3d");
      ok = b[i].kind == 0   ? mmd_encoder_set_buffer(e, stage, drw.buffer, 0, b[i].index)
           : b[i].kind == 1 ? mmd_encoder_set_texture(e, stage, b[i].one_d ? drw.tex1d : three_d ? tex3d : source,
                                                      b[i].index)
                            : mmd_encoder_set_sampler(e, stage, drw.sampler, b[i].index);
   }
   return ok;
}

/* draw with pipeline I in E: its bindings, a viewport, its vertex buffers, a triangle */
static bool
frame_draw(NmbEncoder *e, unsigned i, NmbTexture *source, NmbTexture *tex3d, unsigned w, unsigned h)
{
   const struct NmbRenderPipelineDescriptor *d = &frm.p[i].d;
   const double vp[6] = {0, 0, w, h, 0, 1};
   bool ok = mmd_render_set_pipeline(e, frm.p[i].rp) && mmd_render_set_viewport(e, vp) &&
             frame_bind(e, 1, frm.p[i].vf, source, tex3d) &&
             (!frm.p[i].ff || frame_bind(e, 2, frm.p[i].ff, source, tex3d));
   for (unsigned b = 0; b < 31 && ok && d->vertex_inputs; b++)
      if (d->layouts[b].stride)
         ok = mmd_encoder_set_buffer(e, 1, drw.buffer, 0, b);
   ok = ok && mmd_render_draw(e, 3 /* MTLPrimitiveTypeTriangle */, 0, 3, 1, 0);
   frm.draws += ok;
   return ok;
}

static void
frame_on_scheduled(void *ctx)
{
   struct mm_fake_gpu *f = ctx;
   __atomic_store_n(&frm.passes, f->nr_submits | 0x80000000u, __ATOMIC_RELEASE); /* the submissions so far */
}

static int
frame_replay(NmbDevice *dev, NmbQueue *q)
{
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   if (!frm.n || !f || !drw.buffer) {
      if (!drw.buffer) { /* the draws' shared buffer, textures and sampler (draw_pipeline makes them) */
         const struct NmbTextureDescriptor t2 = {.type = 2, .format = 70, .width = 16, .height = 16, .depth = 1,
                                                 .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
         const struct NmbTextureDescriptor t1 = {.type = 0, .format = 55, .width = 256, .height = 1, .depth = 1,
                                                 .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
         const struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1,
                                                 .max_anisotropy = 1, .lod_max = 1000.0f};
         drw.buffer = mmd_buffer_new(dev, DRAW_BUFFER, 0, NULL);
         drw.tex2d = mmd_texture_new(dev, &t2);
         drw.tex1d = mmd_texture_new(dev, &t1);
         drw.sampler = mmd_sampler_new(dev, &sd);
      }
      if (!frm.n || !f || !drw.buffer) {
         printf("mm-pipelines: frame: no pipelines to draw\n");
         return 1;
      }
   }
   /* the drawable: an IOSurface's bytes (the frontend's import), the wallpaper over a buffer, a colour cube */
   const uint64_t row = mmd_device_linear_bytes_per_row(dev, 80, FRAME_DW);
   const size_t surface_size = (size_t)((row * FRAME_DH + 16383) & ~16383ull);
   void *surface = NULL;
   if (posix_memalign(&surface, 16384, surface_size))
      surface = NULL;
   NmbBuffer *sbuf = surface ? mmd_buffer_new_no_copy(dev, surface, surface_size, 0) : NULL;
   const struct NmbTextureDescriptor dd = {.type = 2, .format = 80, .width = FRAME_DW, .height = FRAME_DH, .depth = 1,
                                           .levels = 1, .samples = 1, .array_length = 1, .usage = 5};
   const struct NmbSurfacePlane plane = {.offset = 0, .bytes_per_row = row};
   NmbTexture *drawable = sbuf ? mmd_texture_new_iosurface(sbuf, &dd, &plane) : NULL;
   const uint64_t wrow = mmd_device_linear_bytes_per_row(dev, 80, 920);
   NmbBuffer *wbuf = mmd_buffer_new(dev, wrow * 1208, 0, NULL);
   const struct NmbTextureDescriptor wd = {.type = 2, .format = 80, .width = 920, .height = 1208, .depth = 1,
                                           .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
   NmbTexture *wallpaper = wbuf ? mmd_texture_new_on_buffer(wbuf, &wd, 0, wrow, false) : NULL;
   const struct NmbTextureDescriptor cd = {.type = 7, .format = 70, .width = 16, .height = 16, .depth = 16,
                                           .levels = 1, .samples = 1, .array_length = 1, .usage = 1};
   NmbTexture *cube = mmd_texture_new(dev, &cd);
   if (!drawable || !wallpaper || !cube) {
      frame_refused("the frame's textures", "drawable, wallpaper, colour cube");
      printf("mm-pipelines: frame: its textures: %s\n", mmd_last_error());
      return 1;
   }
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   const unsigned first = f->nr_submits;
   frm.passes = 0;
   /* every target made, released at the end: at most 8 a pipeline and the chain's */
   NmbTexture **made = calloc(8 * frm.n + 16, sizeof(*made));
   unsigned nr_made = 0, passes = 0, offscreen = 0, chained = 0;
   bool *drawn = made ? calloc(frm.n, sizeof(bool)) : NULL;
   /* a set of colour formats whose pass could not be made: its pipelines are refused once, not tried again each */
   bool *given_up = drawn ? calloc(frm.n, sizeof(bool)) : NULL;
   if (!given_up)
      drawn = NULL;
   NmbTexture *source = wallpaper; /* what the next pass samples: the last offscreen target */

   /* 1. offscreen: one pass per set of colour formats that is not the drawable's, into private targets of them */
   for (unsigned i = 0; i < frm.n && cb && drawn; i++) {
      const struct NmbRenderPipelineDescriptor *d = &frm.p[i].d;
      if (drawn[i] || given_up[i] || d->colors[0].format == 80)
         continue;
      struct NmbRenderPassDescriptor pass = {.width = 414, .height = 404, .array_length = 1, .samples = 1};
      bool ok = true;
      NmbTexture *first_target = NULL;
      for (unsigned c = 0; c < 8 && ok; c++) {
         if (!d->colors[c].format)
            continue;
         const struct NmbTextureDescriptor td = {.type = 2, .format = d->colors[c].format, .width = 414,
                                                 .height = 404, .depth = 1, .levels = 1, .samples = 1,
                                                 .array_length = 1, .usage = 5, .options = 2 << 4};
         NmbTexture *t = mmd_texture_new(dev, &td);
         ok = t != NULL;
         if (!ok) {
            frame_refused("an offscreen target", frm.p[i].example);
            break;
         }
         made[nr_made++] = t;
         first_target = first_target ? first_target : t;
         pass.colors[c] = (struct NmbPassAttachment){.texture = t, .load = 2 /* clear */, .store = 1};
      }
      NmbEncoder *e = ok ? mmd_render_encoder_new(cb, &pass) : NULL;
      if (ok && !e)
         frame_refused("an offscreen pass", frm.p[i].example);
      for (unsigned j = i; !e && j < frm.n; j++)
         given_up[j] = given_up[j] || frame_same_targets(&frm.p[j].d, d);
      for (unsigned j = i; e && j < frm.n; j++) {
         if (drawn[j] || !frame_same_targets(&frm.p[j].d, d))
            continue;
         drawn[j] = true;
         if (!frame_draw(e, j, source, cube, 414, 404)) {
            frame_refused("an offscreen draw", frm.p[j].example);
            mmd_encoder_discard(e);
            e = NULL;
         }
      }
      if (e && !mmd_encoder_end(e))
         frame_refused("an offscreen pass end", frm.p[i].example);
      else if (e) {
         passes++;
         offscreen++;
         struct NmbTextureDescriptor got;
         mmd_texture_describe(first_target, &got);
         if (got.format != 115 && got.format != 55 && got.format != 30 && got.format != 10)
            source = first_target; /* sample what a BGRA/RGBA pass made, as the backdrop passes do */
      }
   }

   /* 2. the glass backdrop's chain: a 5-level target, level n drawn from a view of level n-1, with a pipeline whose one
    *    target is BGRA8 and whose fragment function samples a 2D texture */
   int chain = -1;
   for (unsigned i = 0; i < frm.n && chain < 0; i++) {
      const struct NmbRenderPipelineDescriptor *d = &frm.p[i].d;
      bool one = d->colors[0].format == 80;
      for (unsigned c = 1; c < 8; c++)
         one = one && !d->colors[c].format;
      if (one)
         chain = (int)i;
   }
   if (chain >= 0 && cb) {
      const struct NmbTextureDescriptor ld = {.type = 2, .format = 80, .width = 480, .height = 464, .depth = 1,
                                              .levels = 5, .samples = 1, .array_length = 1, .usage = 5,
                                              .options = 2 << 4};
      NmbTexture *levels = mmd_texture_new(dev, &ld);
      if (!levels)
         frame_refused("the level chain's target", frm.p[chain].example);
      else
         made[nr_made++] = levels;
      for (unsigned l = 0; levels && l < 5; l++) {
         const unsigned w = 480 >> l, h = 464 >> l;
         struct NmbRenderPassDescriptor pass = {.width = w, .height = h, .array_length = 1, .samples = 1};
         pass.colors[0] = (struct NmbPassAttachment){.texture = levels, .level = l, .load = 0, .store = 1};
         const uint64_t lv[2] = {l ? l - 1 : 0, 1}, sl[2] = {0, 1};
         NmbTexture *view = l ? mmd_texture_new_view(levels, 80, 2, lv, sl, false) : NULL;
         NmbEncoder *e = (!l || view) ? mmd_render_encoder_new(cb, &pass) : NULL;
         if (!e || !frame_draw(e, (unsigned)chain, l ? view : source, cube, w, h)) {
            frame_refused("a level of the chain", frm.p[chain].example);
            if (e)
               mmd_encoder_discard(e);
         } else if (!mmd_encoder_end(e))
            frame_refused("a level pass end", frm.p[chain].example);
         else
            passes++, chained++;
         mmd_texture_release(view);
      }
      if (levels)
         source = levels;
   }

   /* 3. the drawable, loaded: every pipeline into BGRA8 at colour 0, the extra colours memoryless */
   for (unsigned i = 0; i < frm.n && cb && drawn; i++) {
      const struct NmbRenderPipelineDescriptor *d = &frm.p[i].d;
      if (drawn[i] || given_up[i] || d->colors[0].format != 80)
         continue; /* a pipeline of another colour 0 had its offscreen pass (or was given up with its set) */
      struct NmbRenderPassDescriptor pass = {.width = FRAME_DW, .height = FRAME_DH, .array_length = 1, .samples = 1};
      pass.colors[0] = (struct NmbPassAttachment){.texture = drawable, .load = 1, .store = 1};
      bool ok = true;
      for (unsigned c = 1; c < 8 && ok; c++) {
         if (!d->colors[c].format)
            continue;
         const struct NmbTextureDescriptor md = {.type = 2, .format = d->colors[c].format, .width = FRAME_DW,
                                                 .height = FRAME_DH, .depth = 1, .levels = 1, .samples = 1,
                                                 .array_length = 1, .usage = 4, .options = 3 << 4};
         NmbTexture *t = mmd_texture_new(dev, &md);
         ok = t != NULL;
         if (!ok) {
            frame_refused("a memoryless colour", frm.p[i].example);
            break;
         }
         made[nr_made++] = t;
         pass.colors[c] = (struct NmbPassAttachment){.texture = t, .load = 0, .store = 0};
      }
      NmbEncoder *e = ok ? mmd_render_encoder_new(cb, &pass) : NULL;
      if (ok && !e)
         frame_refused("a drawable pass", frm.p[i].example);
      for (unsigned j = i; !e && j < frm.n; j++)
         given_up[j] = given_up[j] || frame_same_targets(&frm.p[j].d, d);
      for (unsigned j = i; e && j < frm.n; j++) {
         if (drawn[j] || !frame_same_targets(&frm.p[j].d, d))
            continue;
         drawn[j] = true;
         if (!frame_draw(e, j, (j % 2) ? source : wallpaper, cube, FRAME_DW, FRAME_DH)) {
            frame_refused("a drawable draw", frm.p[j].example);
            mmd_encoder_discard(e);
            e = NULL;
         }
      }
      if (e && !mmd_encoder_end(e))
         frame_refused("a drawable pass end", frm.p[i].example);
      else if (e)
         passes++;
   }
   for (unsigned i = 0; drawn && i < frm.n; i++)
      frm.pipelines_drawn += drawn[i];

   /* 4. committed as commitAndWaitUntilSubmitted, then the present's wait for completion */
   bool scheduled_ok = false, completed = false;
   unsigned clean = 0, chains = 0, submitted = 0;
   if (cb && mmd_command_buffer_on_scheduled(cb, frame_on_scheduled, f) && mmd_command_buffer_commit(cb) &&
       mmd_command_buffer_wait_scheduled(cb)) {
      completed = mmd_command_buffer_wait(cb, 20000) == 0 && mmd_command_buffer_status(cb) == 4;
      for (int i = 0; i < 400 && !__atomic_load_n(&frm.passes, __ATOMIC_ACQUIRE); i++)
         nanosleep(&(struct timespec){0, 5000000}, NULL);
      submitted = f->nr_submits - first;
      scheduled_ok = (frm.passes & 0x80000000u) && (frm.passes & 0x7fffffffu) == f->nr_submits;
      for (unsigned s = first; s < f->nr_submits; s++) {
         const struct mm_fake_submit *sub = &f->submits[s % MM_FAKE_MAX_SUBMITS];
         const uint64_t jcs[2] = {sub->vtc_jc, sub->frag_jc};
         bool ok = true;
         for (unsigned j = 0; j < 2; j++) {
            char *text = NULL;
            if (!jcs[j])
               continue;
            chains++;
            if (!mm_test_decode(f, jcs[j], &text)) {
               ok = false;
               if (getenv("MM_PIPELINES_DUMP"))
                  fprintf(stderr, "==== frame submission %u ====\n%s\n", s - first, text ? text : "");
            }
            free(text);
         }
         clean += ok;
      }
   } else {
      frame_refused("the commit", "the frame's command buffer");
   }
   const bool ok = !*frm.refused && completed && scheduled_ok && clean == submitted && submitted == passes &&
                   frm.pipelines_drawn == frm.n && submitted <= MM_FAKE_MAX_SUBMITS;
   printf("mm-pipelines: frame: %u passes (%u offscreen, %u levels of a chain, %u on the drawable), %u draws with %u of "
          "%u pipelines, one command buffer: %u submissions, %s, %s, %u of %u decoded clean (%u chains)%s%s\n",
          passes, offscreen, chained, passes - offscreen - chained, frm.draws, frm.pipelines_drawn, frm.n, submitted,
          scheduled_ok ? "scheduled once all were in the kernel's queue" : "NOT scheduled after the last submission",
          completed ? "completed" : "NOT completed", clean, submitted, chains, *frm.refused ? "; refused: " : "",
          frm.refused);
   mmd_command_buffer_release(cb);
   for (unsigned i = 0; i < nr_made; i++)
      mmd_texture_release(made[i]);
   free(made);
   free(given_up);
   for (unsigned i = 0; i < frm.n; i++) {
      mmd_render_pipeline_release(frm.p[i].rp);
      mmd_function_release(frm.p[i].vf);
      mmd_function_release(frm.p[i].ff);
   }
   free(drawn);
   mmd_texture_release(cube);
   mmd_texture_release(wallpaper);
   mmd_texture_release(drawable);
   mmd_buffer_release(wbuf);
   mmd_buffer_release(sbuf);
   free(surface);
   return ok ? 0 : 1;
}

/* ---- the journal's K line (a compute pipeline) ------------------------------------------------------------- */

/* "K t=.. tid=.. main=.. us=.. ok=.. | k NAME constants... [| refused ...] | callers" (NativeBridgeMetalFrontend.mm,
 * journalComputePipeline): the kernel made again as a compute pipeline with its constant values. Its binary is keyed
 * by the function alone (air.c mm_compile_air_kernel), so this is the entry the phone looks up. Each distinct
 * kernel line once. */
static struct {
   unsigned lines, unique, made, refused, failed, bad;
   char **seen;
} kj;

static void
replay_kernel(NmbDevice *dev, char *line)
{
   kj.lines++;
   char *k = strstr(line, " | k ");
   if (!k) {
      kj.bad++;
      return;
   }
   k += 5;
   char *end = strstr(k, " | ");
   const size_t len = end ? (size_t)(end - k) : strlen(k);
   for (unsigned i = 0; i < kj.unique; i++)
      if (strlen(kj.seen[i]) == len && !strncmp(kj.seen[i], k, len))
         return;
   kj.seen = realloc(kj.seen, (kj.unique + 1) * sizeof(*kj.seen));
   kj.seen[kj.unique++] = strndup(k, len);
   char *seg = strndup(k, len);
   struct fn_spec *fs = calloc(1, sizeof(*fs));
   if (!fs || !parse_function(seg, fs)) {
      kj.bad++;
      free(fs);
      free(seg);
      return;
   }
   NmbFunction *fn = NULL;
   NmbComputePipeline *cp = NULL;
   for (unsigned i = 0; i < nr_libs; i++) {
      if (!from_has(&libs[i], fs))
         continue;
      from = &libs[i];
      NmbFunction *f = make_function(fs);
      NmbComputePipeline *p = f ? mmd_compute_pipeline_new(dev, f) : NULL;
      if (p) {
         twins += cp != NULL;
         mmd_compute_pipeline_release(cp);
         mmd_function_release(fn);
         cp = p;
         fn = f;
      } else {
         mmd_function_release(f);
      }
   }
   from = NULL;
   if (!cp)
      fn = make_function(fs); /* the reason, said again */
   if (fn && !cp)
      cp = mmd_compute_pipeline_new(dev, fn);
   if (cp) {
      kj.made++;
   } else {
      const char *why = mmd_last_error();
      if (strstr(why, "not supported"))
         kj.refused++;
      else
         kj.failed++;
      count_reason(why, fs->name);
   }
   mmd_compute_pipeline_release(cp);
   mmd_function_release(fn);
   free(fs);
   free(seg);
}

static NmbRenderPipeline *
make_render(NmbDevice *dev, struct r_line *r, NmbFunction **vertex, NmbFunction **fragment)
{
   NmbFunction *vf = make_function(&r->v);
   NmbFunction *ff = vf || !strcmp(r->v.name, "-") ? make_function(&r->f) : NULL;
   r->d.vertex = vf;
   r->d.fragment = ff;
   NmbFunction *linked[4], *of_vertex[4], *of_fragment[4];
   uint32_t nv = 0, nf = 0;
   for (unsigned i = 0; i < r->nr_linked; i++) {
      linked[i] = make_function(&r->linked[i]);
      if (linked[i] && r->vertex_linked[i])
         of_vertex[nv++] = linked[i];
      else if (linked[i])
         of_fragment[nf++] = linked[i];
   }
   r->d.vertex_linked = (struct NmbLinkedFunctions){.functions = of_vertex, .function_count = nv};
   r->d.fragment_linked = (struct NmbLinkedFunctions){.functions = of_fragment, .function_count = nf};
   /* (a function that could not be made: its own refusal is the reason, not the pipeline's of having none) */
   NmbRenderPipeline *rp = vf && (ff || !strcmp(r->f.name, "-")) ? mmd_render_pipeline_new(dev, &r->d) : NULL;
   for (unsigned i = 0; i < r->nr_linked; i++) /* the pipeline has their code */
      mmd_function_release(linked[i]);
   memset(&r->d.vertex_linked, 0, sizeof(r->d.vertex_linked));
   memset(&r->d.fragment_linked, 0, sizeof(r->d.fragment_linked));
   *vertex = vf;
   *fragment = ff;
   return rp;
}

/* ---- the two modes -------------------------------------------------------------------------------------------- */

static int
replay_journal(NmbDevice *dev, char *text)
{
   unsigned lines = 0, unique = 0, built = 0, refused = 0, failed = 0, bad = 0, journal_ok = 0, agree = 0;
   double total = 0, longest = 0;
   char **seen = NULL;
   unsigned nr_seen = 0;
   read_aliases(text);
   NmbQueue *q = mmd_queue_new(dev);
   const bool draws = getenv("MM_PIPELINES_DRAW") && *getenv("MM_PIPELINES_DRAW") == '1';
   for (char *save = NULL, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
      if (strstr(line, "native-metal: texture ") && q)
         replay_texture(dev, q, line);
      if (!strncmp(line, "K ", 2)) {
         replay_kernel(dev, line);
         continue;
      }
      if (strncmp(line, "R ", 2))
         continue;
      lines++;
      /* the same pipeline made again (another thread, a later launch): once. The key is the line past its timing. */
      const char *key = strstr(line, " label=");
      key = key ? key : line;
      const char *callers = strrchr(key, '|');
      const size_t keylen = callers ? (size_t)(callers - key) : strlen(key);
      bool dup = false;
      for (unsigned i = 0; i < nr_seen && !dup; i++)
         dup = strlen(seen[i]) == keylen && !strncmp(seen[i], key, keylen);
      if (dup)
         continue;
      seen = realloc(seen, (nr_seen + 1) * sizeof(*seen));
      seen[nr_seen++] = strndup(key, keylen);
      unique++;
      struct r_line *r = calloc(1, sizeof(*r));
      if (!r || !parse_r(line, r)) {
         bad++;
         free(r);
         continue;
      }
      journal_ok += r->journal_ok;
      const double t0 = now_ms();
      NmbFunction *vf = NULL, *ff = NULL;
      NmbRenderPipeline *rp = NULL;
      char last_why[512] = "";
      for (unsigned i = 0; i < nr_libs; i++) {
         if (!from_has(&libs[i], &r->v) || !from_has(&libs[i], &r->f))
            continue;
         from = &libs[i];
         NmbFunction *v, *f;
         NmbRenderPipeline *p = make_render(dev, r, &v, &f);
         if (p) {
            twins += rp != NULL;
            mmd_render_pipeline_release(rp);
            mmd_function_release(vf);
            mmd_function_release(ff);
            rp = p;
            vf = v;
            ff = f;
         } else {
            snprintf(last_why, sizeof(last_why), "%s", mmd_last_error());
            mmd_function_release(v);
            mmd_function_release(f);
         }
      }
      from = NULL;
      if (!rp) /* no library has both, or each refused: one from here, one from there, and the reason */
         rp = make_render(dev, r, &vf, &ff);
      else {
         r->d.vertex = vf;
         r->d.fragment = ff;
      }
      const double ms = now_ms() - t0;
      total += ms;
      longest = ms > longest ? ms : longest;
      char example[96];
      snprintf(example, sizeof(example), "%.44s + %.44s", r->v.name, r->f.name);
      if (getenv("MM_PIPELINES_TIMES"))
         printf("mm-pipelines: time: %.1f ms for %s, colour 0 format %llu, %s\n", ms, example,
                (unsigned long long)r->d.colors[0].format, rp ? "made" : "not made");
      else if (ms > 1000) /* a pipeline the phone would make in seconds: name it */
         printf("mm-pipelines: slow: %.0f ms for %s, colour 0 format %llu, %s\n", ms, example,
                (unsigned long long)r->d.colors[0].format, rp ? "made" : mmd_last_error());
      if (rp) {
         built++;
         agree += r->journal_ok == 1;
         if (draws && q)
            draw_pipeline(dev, q, rp, &r->d, example);
         if (frame_wanted() && frame_keep(rp, &r->d, vf, ff, example)) {
            free(r);
            continue; /* the frame owns the pipeline and its functions now */
         }
      } else {
         const char *why = mmd_last_error();
         if (strstr(why, "not supported"))
            refused++;
         else
            failed++;
         agree += r->journal_ok == 0;
         count_reason(why, example);
         if (*last_why && strcmp(last_why, why)) /* another library's twin has another reason */
            count_reason(last_why, example);
      }
      mmd_render_pipeline_release(rp);
      mmd_function_release(vf);
      mmd_function_release(ff);
      free(r);
   }
   for (unsigned i = 0; i < nr_seen; i++)
      free(seen[i]);
   free(seen);
   const int frame_status = frame_wanted() && q ? frame_replay(dev, q) : 0;
   draw_finish();
   mmd_queue_release(q);
   if (tex.lines)
      printf("mm-pipelines: %u texture shapes: %u made, %u not (failed or refused); mipmaps generated for %u, "
             "refused for %u\n", tex.lines, tex.made, tex.failed, tex.mipmapped, tex.mip_refused);
   printf("mm-pipelines: %u R lines, %u distinct pipelines: %u built, %u refused, %u failed, %u unreadable lines "
          "(%u specialized names from S lines)\n", lines, unique, built, refused, failed, bad, nr_aliases);
   if (kj.lines)
      printf("mm-pipelines: %u K lines, %u distinct compute pipelines: %u built, %u refused, %u failed, %u unreadable "
             "lines\n", kj.lines, kj.unique, kj.made, kj.refused, kj.failed, kj.bad);
   for (unsigned i = 0; i < kj.unique; i++)
      free(kj.seen[i]);
   free(kj.seen);
   if (nr_libs > 1)
      printf("mm-pipelines: %lu functions made from a library after the first, %lu pipelines of another library's twins\n",
             resolved_elsewhere, twins);
   printf("mm-pipelines: the journal's own outcome: %u of %u made on the phone; mali-metal agrees on %u of %u\n",
          journal_ok, unique - bad, agree, unique - bad);
   if (unique > bad)
      printf("mm-pipelines: made in %.0f ms, %.1f ms a pipeline, the longest %.0f ms (this host's build: its "
             "compiler flags and sanitizers, not the phone's)\n", total, total / (unique - bad), longest);
   if (draws)
      printf("mm-pipelines: draws: %u of %u built pipelines drawn, %u refused, %u failed; %u job chains through "
             "pandecode, %u not accepted\n", drw.drawn, drw.tried, drw.refused, drw.failed, drw.chains,
             drw.undecodable);
   for (unsigned i = 0; i < nr_reasons; i++)
      printf("mm-pipelines:   %4u x %s  [e.g. %s]\n", reasons[i].count, reasons[i].text, reasons[i].example);
   const bool draws_ok = drw.drawn == drw.tried && !drw.undecodable;
   return lines == 0 && !tex.lines && !kj.lines ? 2
          : built == unique - bad && !bad && !tex.failed && !tex.mip_refused && draws_ok && !frame_status &&
                  kj.made == kj.unique - kj.bad && !kj.bad
             ? 0
             : 1;
}

static int
sweep_functions(NmbLibrary *lib)
{
   const uint32_t n = mmd_library_function_count(lib);
   unsigned made[4] = {0}, refused = 0, failed = 0;
   double total = 0;
   for (uint32_t i = 0; i < n; i++) {
      char name[256];
      mmd_library_function_name(lib, i, name, sizeof(name));
      const double t0 = now_ms();
      NmbFunction *fn = mmd_function_new(lib, name);
      total += now_ms() - t0;
      if (getenv("MM_PIPELINES_LIST"))
         printf("%llu %s\n", fn ? (unsigned long long)mmd_function_type(fn) : 0ull, name);
      if (fn) {
         const uint64_t type = mmd_function_type(fn);
         made[type < 4 ? type : 0]++;
         mmd_function_release(fn);
      } else {
         const char *why = mmd_last_error();
         if (strstr(why, "not supported"))
            refused++;
         else
            failed++;
         count_reason(why, name);
      }
   }
   printf("mm-pipelines: %u functions: %u made (%u vertex, %u fragment, %u kernel), %u refused, %u failed, %.0f ms\n", n,
          made[0] + made[1] + made[2] + made[3], made[1], made[2], made[3], refused, failed, total);
   for (unsigned i = 0; i < nr_reasons; i++)
      printf("mm-pipelines:   %4u x %s  [e.g. %s]\n", reasons[i].count, reasons[i].text, reasons[i].example);
   return refused || failed ? 1 : 0;
}

/* MM_PIPELINES_KERNELS: every kernel function of the libraries, made as a compute pipeline as it is (no constants).
 * A compute pipeline's binary is keyed by its function alone (MM_CACHE_VERSION, the GPU, the bitcode, its constant
 * values: air.c mm_compile_air_kernel), not by any layout, so this is the entry a process's
 * newComputePipelineStateWithFunction: of that function would look up. The journal has no compute pipelines (its R lines
 * are render pipelines), and cameracaptured's first boot compiled ~130-250 of them (NRFV1's, MPSImage's, CoreImage's,
 * the Cinematic frameworks'): 22-33 s of its big cores. "1" sweeps every library given; otherwise the value is a file
 * of library paths, one a line, as given in LIBRARY. A kernel its process specializes with constant values has another
 * key; only a journal could name those. */
static struct {
   unsigned libraries, kernels, made, refused, failed, died;
   double ms;
} krn;

/* MM_PIPELINES_ISOLATE=1 (off by default): each kernel compiled in a child of its own (mmtest/isolate.c). */
static void
make_kernel_isolated(NmbDevice *dev, NmbFunction *fn, const char *name)
{
   char why[512];
   switch (mm_compute_pipeline_isolated(dev, fn, why, sizeof(why))) {
   case MM_ISOLATE_MADE:
      krn.made++;
      return;
   case MM_ISOLATE_NOT:
      if (strstr(why, "not supported"))
         krn.refused++;
      else
         krn.failed++;
      break;
   case MM_ISOLATE_DIED:
      krn.died++;
      break;
   case MM_ISOLATE_ERROR:
      krn.failed++;
      break;
   }
   count_reason(why, name);
}

static bool
kernels_wanted(const struct library *l, const char *list)
{
   if (!strcmp(list, "1"))
      return true;
   for (const char *p = list; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
      const size_t n = strcspn(p, "\n");
      if (n == strlen(l->path) && !strncmp(p, l->path, n))
         return true;
   }
   return false;
}

static int
make_kernels(NmbDevice *dev, const char *want)
{
   char *list = NULL;
   if (strcmp(want, "1")) {
      size_t n;
      if (!(list = read_file(want, &n))) {
         fprintf(stderr, "mm-pipelines: cannot read %s\n", want);
         return 2;
      }
   }
   const char *iso = getenv("MM_PIPELINES_ISOLATE");
   const bool isolate = iso && !strcmp(iso, "1");
   for (unsigned l = 0; l < nr_libs; l++) {
      if (!kernels_wanted(&libs[l], list ? list : "1"))
         continue;
      krn.libraries++;
      for (uint32_t i = 0; i < libs[l].count; i++) {
         const double t0 = now_ms();
         NmbFunction *fn = mmd_function_new(libs[l].lib, libs[l].names[i]);
         if (!fn || mmd_function_type(fn) != 3 /* kernel */) {
            mmd_function_release(fn);
            continue;
         }
         krn.kernels++;
         if (isolate) {
            make_kernel_isolated(dev, fn, libs[l].names[i]);
            krn.ms += now_ms() - t0;
            mmd_function_release(fn);
            continue;
         }
         NmbComputePipeline *cp = mmd_compute_pipeline_new(dev, fn);
         krn.ms += now_ms() - t0;
         if (cp) {
            krn.made++;
         } else {
            const char *why = mmd_last_error();
            if (strstr(why, "not supported"))
               krn.refused++;
            else
               krn.failed++;
            count_reason(why, libs[l].names[i]);
         }
         mmd_compute_pipeline_release(cp);
         mmd_function_release(fn);
      }
   }
   free(list);
   printf("mm-pipelines: kernels: %u in %u libraries: %u made, %u refused, %u failed, %.0f ms\n", krn.kernels,
          krn.libraries, krn.made, krn.refused, krn.failed, krn.ms);
   if (isolate)
      printf("mm-pipelines: kernels: %u the compiler died on, each in its own process\n", krn.died);
   return krn.failed || krn.died ? 1 : 0;
}

int
main(int argc, char **argv)
{
   if (argc < 2 || argc > 3) {
      fprintf(stderr, "usage: mm-pipelines LIBRARY[:LIBRARY...]|@LIBRARIES|builtin [pipelines.log]\n");
      return 2;
   }
   const char *cache = getenv("MM_PIPELINES_CACHE");
   NmbDevice *dev = mmd_device_open("fake", cache && *cache ? cache : NULL);
   if (!dev) {
      fprintf(stderr, "mm-pipelines: no device: %s\n", mmd_last_error());
      return 2;
   }
   if (!open_libraries(dev, argv[1]))
      return 2;
   int rc;
   if (argc == 3) {
      size_t n;
      char *text = read_file(argv[2], &n);
      if (!text) {
         fprintf(stderr, "mm-pipelines: cannot read %s\n", argv[2]);
         return 2;
      }
      rc = replay_journal(dev, text);
      free(text);
   } else {
      rc = 0;
      for (unsigned i = 0; i < nr_libs; i++) {
         if (nr_libs > 1)
            printf("mm-pipelines: %s\n", libs[i].path);
         const int r = sweep_functions(libs[i].lib);
         rc = r > rc ? r : rc;
      }
   }
   const char *kernels = getenv("MM_PIPELINES_KERNELS");
   if (kernels && *kernels && strcmp(kernels, "0")) {
      nr_reasons = 0; /* the kernels' own reasons */
      const int r = make_kernels(dev, kernels);
      for (unsigned i = 0; i < nr_reasons; i++)
         printf("mm-pipelines:   %4u x %s  [e.g. %s]\n", reasons[i].count, reasons[i].text, reasons[i].example);
      /* a refused kernel is one the phone refuses too: not a failure of the cache's making */
      rc = r == 2 ? 2 : r > rc ? r : rc;
   }
   if (cache && *cache) {
      struct NmbShaderCacheStats c;
      if (mmd_device_shader_cache_stats(dev, &c))
         printf("mm-pipelines: shader cache %s/mali-metal: %llu compiled, %llu written, %llu found\n", cache,
                (unsigned long long)c.misses, (unsigned long long)c.writes, (unsigned long long)c.hits);
   }
   for (unsigned i = 0; i < nr_libs; i++)
      close_library(&libs[i]);
   free(libs);
   mmd_device_release(dev);
   return rc;
}
