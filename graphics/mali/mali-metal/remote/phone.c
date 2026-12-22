/* SPDX-License-Identifier: MIT */
/*
 * The phone's half of the remote GPU: runs job chains made on a PC through Arm's own kernel driver (/dev/mali0), so the
 * encoder can be tried on the real Mali-G77 from a recovery or Android, before iOS runs there. Nothing is kept: a
 * connection is one GPU context, gone with it.
 *
 *   aarch64-linux-gnu-gcc -O2 -static -o mali-phone remote/phone.c
 *   adb push mali-phone /tmp; adb shell /tmp/mali-phone; adb forward tcp:9978 localabstract:mali-remote
 *
 * The driver's interface is that of r38p1 (version 11.35), a Galaxy Note20 Ultra's (exynos9830).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wire.h"

/* ---- kbase (include/uapi/gpu/arm/bv_r38p1) ---------------------------------------------------------------------- */

struct kb_version { uint16_t major, minor; };
struct kb_flags { uint32_t create_flags; };
struct kb_submit { uint64_t addr; uint32_t nr_atoms, stride; };
union kb_alloc {
   struct { uint64_t va_pages, commit_pages, extension, flags; } in;
   struct { uint64_t flags, gpu_va; } out;
};
struct kb_sync { uint64_t handle, user_addr, size; uint8_t type, padding[7]; };
struct kb_atom {
   uint64_t seq_nr, jc, udata[2], extres_list;
   uint16_t nr_extres;
   uint8_t jit_id[2];
   struct { uint8_t atom, type; } pre_dep[2];
   uint8_t atom_number, prio, device_nr, jobslot;
   uint32_t core_req;
   uint8_t renderpass_id, padding[7];
};
struct kb_event { uint32_t code; uint8_t atom, padding[3]; uint64_t udata[2]; };
_Static_assert(sizeof(struct kb_atom) == 64 && sizeof(struct kb_event) == 24 && sizeof(struct kb_sync) == 32, "");

#define KB_VERSION_CHECK _IOWR(0x80, 0, struct kb_version)
#define KB_SET_FLAGS     _IOW(0x80, 1, struct kb_flags)
#define KB_JOB_SUBMIT    _IOW(0x80, 2, struct kb_submit)
#define KB_MEM_ALLOC     _IOWR(0x80, 5, union kb_alloc)
#define KB_MEM_SYNC      _IOW(0x80, 15, struct kb_sync)
enum { CPU_RD = 1, CPU_WR = 2, GPU_RD = 4, GPU_WR = 8, GPU_EX = 16, COHERENT_LOCAL = 1 << 11, CACHED_CPU = 1 << 12,
       SAME_VA = 1 << 13, NEED_MMAP = 1 << 14 };
enum { REQ_FS = 1, REQ_CS = 2, REQ_T = 4, REQ_CLOCK = 1 << 7 /* the GPU sees the system counter */ };
#define TRACKING_PAGE (3ul << 12)
enum { TO_GPU = 1, TO_CPU = 2 };

/* ---- memory ----------------------------------------------------------------------------------------------------- */

struct area {
   uint8_t *mem, *sent; /* what the PC last knew */
   uint64_t size;
   unsigned flags;
};
static struct area areas[4096];
static unsigned nr_areas;
static int gpu, wire;

static void
die(const char *what)
{
   fprintf(stderr, "mali-phone: %s: %s\n", what, strerror(errno));
   exit(1);
}

static void
get(void *p, uint64_t n)
{
   for (uint8_t *b = p; n;) {
      const ssize_t r = read(wire, b, n > 1 << 20 ? 1 << 20 : n);
      if (r <= 0)
         exit(r ? 1 : 0);
      b += r;
      n -= r;
   }
}

static void
put(const void *p, uint64_t n)
{
   for (const uint8_t *b = p; n;) {
      const ssize_t r = write(wire, b, n > 1 << 20 ? 1 << 20 : n);
      if (r <= 0)
         exit(1);
      b += r;
      n -= r;
   }
}

static void
area_sync(const struct area *a, unsigned way)
{
   struct kb_sync s = {.handle = (uint64_t)a->mem, .user_addr = (uint64_t)a->mem, .size = a->size, .type = way};
   if (ioctl(gpu, KB_MEM_SYNC, &s))
      die("sync");
}

static uint64_t
area_new(uint64_t size, unsigned flags)
{
   size = (size + 4095) & ~4095ull;
   unsigned i = 0;
   while (i < nr_areas && areas[i].mem)
      i++;
   if (i == sizeof(areas) / sizeof(areas[0]))
      return 0;
   union kb_alloc m = {.in = {.va_pages = size >> 12, .commit_pages = size >> 12,
                              .flags = CPU_RD | CPU_WR | GPU_RD | SAME_VA | CACHED_CPU | COHERENT_LOCAL |
                                       (flags & WIRE_CODE ? GPU_EX : GPU_WR)}};
   if (ioctl(gpu, KB_MEM_ALLOC, &m)) {
      fprintf(stderr, "mali-phone: no %llu bytes: %s\n", (unsigned long long)size, strerror(errno));
      return 0;
   }
   void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)m.out.gpu_va);
   if (p == MAP_FAILED) {
      fprintf(stderr, "mali-phone: mmap of %llu bytes: %s\n", (unsigned long long)size, strerror(errno));
      return 0;
   }
   areas[i] = (struct area){.mem = p, .size = size, .flags = flags, .sent = flags & WIRE_QUIET ? NULL : calloc(1, size)};
   if (i == nr_areas)
      nr_areas++;
   if (flags & WIRE_QUIET) {
      memset(p, 0, size);
      area_sync(&areas[i], TO_GPU);
   }
   return (uint64_t)p;
}

static struct area *
area_of(uint64_t va, uint64_t size)
{
   for (unsigned i = 0; i < nr_areas; i++) {
      const uint64_t at = (uint64_t)areas[i].mem;
      if (at && va >= at && size <= areas[i].size && va - at <= areas[i].size - size)
         return &areas[i];
   }
   errno = EFAULT;
   die("an address outside every buffer");
   return NULL;
}

/* The next run of 64-byte lines from *at on where MEM is not as SENT; 0: none */
static uint64_t
changed(const struct area *a, uint64_t *at)
{
   uint64_t i = *at;
   while (i < a->size && !memcmp(a->mem + i, a->sent + i, 64))
      i += 64;
   const uint64_t from = *at = i;
   while (i < a->size && memcmp(a->mem + i, a->sent + i, 64))
      i += 64;
   return i - from;
}

/* ---- jobs ------------------------------------------------------------------------------------------------------- */

static uint64_t
now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000000000ull + t.tv_nsec;
}

/* A chain between two jobs that write the time (the system counter's) into `page`: *first the chain with them, the return
 * the last job of the chain's own, which goes on to the second and has to be ended again. */
static uint32_t *
timed(uint8_t *page, uint64_t *first)
{
   uint32_t *last = NULL;
   for (uint64_t jc = *first; jc; jc = last[6] | (uint64_t)last[7] << 32)
      last = (uint32_t *)(area_of(jc, 128)->mem + (jc - (uint64_t)area_of(jc, 128)->mem));
   memset(page, 0, 512);
   for (unsigned i = 0; i < 2; i++) {
      uint32_t *w = (uint32_t *)(page + i * 128);
      const uint64_t to = (uint64_t)page + 256 + i * 64, next = i ? 0 : *first;
      w[4] = 2 << 1 /* write a value */ | (i ? 1 << 8 /* once all before it are done */ : 0) | (0xfff0 + i) << 16;
      memcpy(&w[6], &next, 8);
      memcpy(&w[8], &to, 8);
      w[10] = 2; /* the system counter's */
   }
   const uint64_t end = (uint64_t)page + 128;
   memcpy(&last[6], &end, 8);
   *first = (uint64_t)page;
   return last;
}

static uint64_t
between(const uint8_t *page)
{
   const uint64_t a = *(const uint64_t *)(page + 256), b = *(const uint64_t *)(page + 320);
   uint64_t hz;
   __asm__("mrs %0, cntfrq_el0" : "=r"(hz));
   return b > a ? (b - a) * 1000000000 / hz : 0;
}

static void
run_once(uint64_t vertex, uint64_t fragment, struct wire_ran *r, bool clocks)
{
   static uint8_t *page;
   uint32_t *last[2] = {NULL, NULL};
   if (clocks && !page)
      page = (uint8_t *)area_new(4096, WIRE_QUIET);
   if (clocks && page) {
      if (vertex)
         last[0] = timed(page, &vertex);
      if (fragment)
         last[1] = timed(page + 2048, &fragment);
      area_sync(area_of((uint64_t)page, 4096), TO_GPU);
      for (unsigned i = 0; i < 2; i++)
         if (last[i])
            area_sync(area_of((uint64_t)last[i], 4), TO_GPU);
   }
   struct kb_atom atoms[2] = {
      {.jc = vertex, .atom_number = 1, .core_req = REQ_CS | REQ_T | (clocks ? REQ_CLOCK : 0)},
      {.jc = fragment, .atom_number = 2, .core_req = REQ_FS | (clocks ? REQ_CLOCK : 0)},
   };
   if (vertex)
      atoms[1].pre_dep[0].atom = 1, atoms[1].pre_dep[0].type = 1 /* data */;
   struct kb_submit s = {.addr = (uint64_t)&atoms[vertex ? 0 : 1], .nr_atoms = !!vertex + !!fragment,
                         .stride = sizeof(atoms[0])};
   const uint64_t start = now();
   if (ioctl(gpu, KB_JOB_SUBMIT, &s))
      die("submit");
   uint64_t mid = start, end = start;
   memset(r, 0, sizeof(*r));
   for (unsigned left = s.nr_atoms; left; left--) {
      struct pollfd p = {.fd = gpu, .events = POLLIN};
      if (poll(&p, 1, 20000) != 1)
         die("the GPU does not answer");
      struct kb_event e;
      if (read(gpu, &e, sizeof(e)) != sizeof(e))
         die("event");
      end = now();
      if (e.atom == 1)
         r->vertex_event = e.code, mid = end;
      else
         r->fragment_event = e.code;
   }
   r->vertex_ns = mid - start;
   r->fragment_ns = end - mid;
   r->best_ns = r->middle_ns = end - start;
   if (clocks && page) {
      area_sync(area_of((uint64_t)page, 4096), TO_CPU);
      for (unsigned i = 0; i < 2; i++)
         if (last[i]) {
            area_sync(area_of((uint64_t)last[i], 4), TO_CPU); /* its state, before the line is written */
            last[i][6] = last[i][7] = 0;
         }
      r->vertex_gpu_ns = last[0] ? between(page) : 0;
      r->fragment_gpu_ns = last[1] ? between(page + 2048) : 0;
   }
}

/* ---- passes beside each other ------------------------------------------------------------------------------------ */

static struct wire_ask kept[WIRE_KEPT];
static unsigned nr_kept;
static uint64_t given; /* the number of the last of them */

/* As HakiOS's own driver runs them (drivers/board/mali.c): each slot takes its chains in order, a pass's pixels after its
 * vertices, and a chain after every pass up to its `after`. The first two are said with the order of the atoms, which
 * leaves what a vertex chain waits for of the pixels; pixels need no more, as those before them are in order. */
static void
run_kept(uint32_t (*events)[2], struct wire_ran *r)
{
   struct kb_atom atoms[2 * WIRE_KEPT];
   unsigned n = 0, last[2] = {0, 0}, pixels[WIRE_KEPT + 1] = {0}; /* the newest fragment atom of the first i passes */
   memset(atoms, 0, sizeof(atoms));
   memset(events, 0, sizeof(*events) * WIRE_KEPT);
   for (unsigned i = 0; i < nr_kept; i++) {
      const struct wire_ask *k = &kept[i];
      const uint64_t before = given - nr_kept, after = k->after[1] > before ? k->after[1] - before : 0;
      unsigned mine = 0;
      if (k->a) {
         atoms[n] = (struct kb_atom){.jc = k->a, .atom_number = n + 1, .core_req = REQ_CS | REQ_T, .udata = {i, 0}};
         atoms[n].pre_dep[0].atom = last[1], atoms[n].pre_dep[0].type = last[1] ? 2 /* order */ : 0;
         atoms[n].pre_dep[1].atom = pixels[after], atoms[n].pre_dep[1].type = pixels[after] ? 1 /* data */ : 0;
         last[1] = mine = ++n;
      }
      if (k->b) {
         const unsigned vertices = mine ? mine : last[1];
         atoms[n] = (struct kb_atom){.jc = k->b, .atom_number = n + 1, .core_req = REQ_FS, .udata = {i, 1}};
         atoms[n].pre_dep[0].atom = vertices, atoms[n].pre_dep[0].type = vertices ? 1 : 0;
         atoms[n].pre_dep[1].atom = last[0], atoms[n].pre_dep[1].type = last[0] ? 2 : 0;
         last[0] = ++n;
      }
      pixels[i + 1] = last[0];
   }
   struct kb_submit s = {.addr = (uint64_t)atoms, .nr_atoms = n, .stride = sizeof(atoms[0])};
   const uint64_t start = now();
   if (n && ioctl(gpu, KB_JOB_SUBMIT, &s))
      die("submit");
   for (unsigned left = n; left; left--) {
      struct pollfd p = {.fd = gpu, .events = POLLIN};
      if (poll(&p, 1, 20000) != 1)
         die("the GPU does not answer");
      struct kb_event e;
      if (read(gpu, &e, sizeof(e)) != sizeof(e))
         die("event");
      events[e.udata[0]][e.udata[1]] = e.code;
   }
   memset(r, 0, sizeof(*r));
   r->best_ns = r->middle_ns = now() - start;
}

static int
by_time(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

/* One pass (vertex, fragment), or with `together` those kept */
static void
run(uint64_t vertex, uint64_t fragment, unsigned runs, bool together)
{
   uint32_t events[WIRE_KEPT][2];
   if (runs < 1)
      runs = 1;
   uint64_t *times = calloc(runs, sizeof(*times));
   struct wire_ran best = {.best_ns = ~0ull};
   for (unsigned n = 0; n < runs; n++) {
      if (n) /* as it was before the first: the GPU writes its jobs' states, and the heap's fill */
         for (unsigned i = 0; i < nr_areas; i++)
            if (areas[i].mem && areas[i].sent)
               for (uint64_t at = 0, len; (len = changed(&areas[i], &at)); at += len)
                  memcpy(areas[i].mem + at, areas[i].sent + at, len);
      for (unsigned i = 0; i < nr_areas; i++)
         if (areas[i].mem && (n || !(areas[i].flags & WIRE_QUIET)))
            area_sync(&areas[i], TO_GPU);
      struct wire_ran r;
      if (together)
         run_kept(events, &r);
      else
         run_once(vertex, fragment, &r, runs > 1);
      bool bad = (r.vertex_event | r.fragment_event) > 1;
      for (unsigned i = 0; together && i < nr_kept; i++)
         bad |= (events[i][0] | events[i][1]) > 1;
      times[n] = r.best_ns;
      const uint64_t v = best.vertex_gpu_ns, f = best.fragment_gpu_ns;
      if (bad || r.best_ns < best.best_ns)
         best = r;
      if (n) {
         best.vertex_gpu_ns = v < r.vertex_gpu_ns ? v : r.vertex_gpu_ns;
         best.fragment_gpu_ns = f < r.fragment_gpu_ns ? f : r.fragment_gpu_ns;
      }
      for (unsigned i = 0; i < nr_areas; i++)
         if (areas[i].mem && areas[i].sent)
            area_sync(&areas[i], TO_CPU);
      if (bad) {
         runs = n + 1;
         break;
      }
   }
   qsort(times, runs, sizeof(*times), by_time);
   best.middle_ns = times[runs / 2];
   free(times);
   if (together) {
      put(events, nr_kept * sizeof(events[0]));
      nr_kept = 0;
   }
   put(&best, sizeof(best));
   for (unsigned i = 0; i < nr_areas; i++) {
      struct area *a = &areas[i];
      if (!a->mem || !a->sent || (a->flags & WIRE_CODE))
         continue;
      for (uint64_t at = 0, len; (len = changed(a, &at)); at += len) {
         const struct wire_part part = {(uint64_t)a->mem + at, len};
         put(&part, sizeof(part));
         put(a->mem + at, len);
         memcpy(a->sent + at, a->mem + at, len);
      }
   }
   put(&(struct wire_part){0}, sizeof(struct wire_part));
}

static void
serve(void)
{
   /* The driver's pool of pages emptied. Once it is full (16384 pages: after some fifty contexts) a new context's first
    * chain failed in about one start of three, with 0x60 (no tiler memory) or 0x58 (invalid data), while the same chain
    * over the same memory then ran every time; with a pool not full, never (200 starts). Why is not known. */
   for (unsigned i = 0; i < 2; i++) {
      const int f = open("/sys/class/misc/mali0/device/mem_pool_max_size", O_WRONLY | O_CLOEXEC);
      if (f < 0 || write(f, i ? "16384" : "0", i ? 5 : 1) < 0)
         perror("mali-phone: mem_pool_max_size");
      if (f >= 0)
         close(f);
   }
   gpu = open("/dev/mali0", O_RDWR | O_CLOEXEC);
   if (gpu < 0)
      die("/dev/mali0");
   struct kb_version v = {11, 35};
   struct kb_flags f = {0};
   if (ioctl(gpu, KB_VERSION_CHECK, &v) || ioctl(gpu, KB_SET_FLAGS, &f) ||
       mmap(NULL, 4096, PROT_NONE, MAP_SHARED, gpu, TRACKING_PAGE) == MAP_FAILED)
      die("a GPU context");
   for (;;) {
      struct wire_ask q;
      get(&q, sizeof(q));
      if (q.op == WIRE_ALLOC) {
         const uint64_t va = area_new(q.a, (unsigned)q.b);
         put(&va, sizeof(va));
      } else if (q.op == WIRE_FREE) {
         struct area *a = area_of(q.a, 1);
         munmap(a->mem, a->size);
         free(a->sent);
         memset(a, 0, sizeof(*a));
      } else if (q.op == WIRE_WRITE) {
         struct area *a = area_of(q.a, q.b);
         get(a->mem + (q.a - (uint64_t)a->mem), q.b);
         if (a->sent)
            memcpy(a->sent + (q.a - (uint64_t)a->mem), a->mem + (q.a - (uint64_t)a->mem), q.b);
      } else if (q.op == WIRE_RUN) {
         run(q.a, q.b, q.runs, false);
      } else if (q.op == WIRE_GIVE && nr_kept < WIRE_KEPT) {
         kept[nr_kept++] = q;
         given++;
      } else if (q.op == WIRE_GO) {
         run(0, 0, q.runs, true);
      } else {
         errno = EPROTO;
         die("a word not known");
      }
   }
}

int
main(void)
{
   signal(SIGPIPE, SIG_IGN);
   signal(SIGCHLD, SIG_IGN);
   struct sockaddr_un at = {.sun_family = AF_UNIX};
   static const char name[] = "mali-remote";
   memcpy(at.sun_path + 1, name, sizeof(name) - 1);
   const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
   if (s < 0 || bind(s, (struct sockaddr *)&at, sizeof(at.sun_family) + sizeof(name)) || listen(s, 4))
      die("listen");
   for (;;) {
      wire = accept(s, NULL, NULL);
      if (wire < 0)
         continue;
      const pid_t p = fork();
      if (!p)
         serve();
      close(wire);
   }
}
