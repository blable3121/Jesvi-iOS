/* SPDX-License-Identifier: MIT */
/*
 * The Metal objects: the bridge's nmb_* ABI (tools/ios27/metal2/bridge/NativeMetalObjects.h) as mmd_*, over the
 * encoder (src/encoder.c). Every mmd_* has its nmb_*'s type exactly (out/host/gen/mmd_abi.h is generated from the
 * header and declares them), so the frontend's per-process switch can take either table.
 *
 * What M1 needs is here: the device, buffers (also over caller memory: the IOSurface path), linear 2D textures and
 * their uploads, samplers, the built-in library, render pipelines, queues, command buffers with completion,
 * render encoders with vertex buffers, fragment textures and samplers, viewport, scissor and non-indexed draws.
 * Everything else is generated (out/host/gen/stubs.c) and refuses with "mali-metal: not supported: <name>"; a
 * refusal is the frontend's cue to fall back to metal2vulkan for the process (docs/ios27/NATIVE-METAL.md, §7).
 *
 * Plain C11 over include/mali_metal.h: no Mesa type is visible here.
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* clock_gettime */
#endif
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <sys/sysctl.h>
#endif

#include "mali_metal.h"
#include "mmt_tables.h"
#include "mmd_abi.h"
#include "ycbcr.h"
#include "conv.h"

#define MMD_REFUSE(...)                                                                                        \
   do {                                                                                                         \
      mm_set_call(__func__ + 4);                                                                                \
      mm_set_error(__VA_ARGS__);                                                                                \
   } while (0)

/* A refusal on behalf of a named call (for helpers the mmd_* entry points share) */
#define MO_REFUSE(call, ...)                                                                                   \
   do {                                                                                                         \
      mm_set_call(call);                                                                                        \
      mm_set_error(__VA_ARGS__);                                                                                \
   } while (0)

/* A library made from these bytes is the built-in one (shaders written with nir_builder, src/shaders.c); any other
 * bytes are a metallib or, with nmb_library_new's air flag, one bare AIR module (src/air.c). */
static const char mmd_builtin_magic[] = MM_BUILTIN_LIBRARY;
static const struct {
   const char *name;
   enum mm_builtin_shader kind;
   uint64_t type; /* MTLFunctionType */
} mmd_builtins[] = {
   {"mm_vs_pos_uv", MM_VS_POS_UV, 1},
   {"mm_fs_textured", MM_FS_TEXTURED, 2},
   {"mm_fs_solid", MM_FS_SOLID, 2},
};

/* P10b: the driver calls a thread made while it encoded a command buffer (from mmd_command_buffer_new to its commit):
 * kernel buffers made (a resource cache miss), memory imported, pipelines compiled -- milliseconds and counts */
struct mo_costs {
   double create, import, compile;
   unsigned creates, imports, compiles;
};
static _Thread_local struct mo_costs mo_tls_costs;

struct mo_res_cache {
   pthread_mutex_t lock;
   struct mm_bo *bos;
   unsigned count, cap;
   uint64_t bytes, limit;
   uint64_t creates, reuses, trims;
   /* N13: recycled texture memory zeroed before a first use that reads it (textures, bytes), and textures whose first
    * use overwrote all of it so that nothing was zeroed */
   uint64_t zeroed, zeroed_bytes, overwritten;
};

struct NmbDevice {
   struct mm_fake_gpu *fake;
   struct mm_gpu *gpu;
   struct mm_device *dev;
   /* nmb_device_work_stats: render and compute pipelines made (count, total and longest microseconds, failed) */
   pthread_mutex_t stats_lock;
   uint64_t pipelines, pipeline_us, pipeline_max_us, pipelines_failed;
   double perf_t0;
   uint64_t perf_frames;
   struct mm_drm_stats perf_last;
   struct mm_draw_stats perf_draw_last; /* P5: the encode line */
   pthread_mutex_t imports_lock;
   NmbBuffer *imports_head;
   /* P4: bytes of imported memory maintained, by reason (under imports_lock), what the last perf line saw, and the
    * largest one buffer's share of one segment since then */
   uint64_t sync_why[MM_SYNC_WHYS], sync_why_last[MM_SYNC_WHYS];
   uint64_t sync_why_max;
   unsigned sync_why_max_k;
   struct mm_range sync_why_max_use; /* P8: the use that gave the largest one most of its bytes */
   /* P10b: each finished command buffer with passes since the last perf line (stats_lock), and the last such commit */
   struct mm_frame_record *ft;
   unsigned ft_n, ft_cap, ft_dropped;
   double ft_last_commit;
   struct mo_res_cache res_cache;
   struct mo_conv_dev *conv; /* G1: the conversion passes' atlas and pipelines (mo_conv_dev_get) */
   NmbTexture *null_texture; /* mo_null_image: what a texture slot the draw or dispatch leaves unbound reads */
   struct mo_gpu_blit *gpu_blit; /* P7: blits as passes (mo_gpu_blit_get), made at the first */
   NmbTexture *null_texture_3d; /* ... and a slot the function declares a texture3d */
   NmbTexture *null_texture_cube; /* ... and a slot it declares a texturecube */
   struct mm_image *null_image;
   struct mm_image *null_image_3d;
   struct mm_image *null_image_cube;
   /* Its queues alive. A device released while one is (a handler that drops the last references to its command
    * buffer, queue and device: the queue's threads still run) goes when the last of them does (mo_device_queue_gone). */
   pthread_mutex_t life_lock;
   unsigned live_queues;
   bool release_pending;
   /* P3: the caches given back after a while without a commit (trim thread, started at the first commit) and on
    * the system's memory pressure (Darwin: a dispatch source) */
   pthread_mutex_t trim_lock;
   pthread_cond_t trim_cond;
   pthread_t trim_thread;
   bool trim_started, trim_stop;
   unsigned trim_stage; /* P9: 0 none since the last commit, 1 the idle trim, 2 the deep one */
   unsigned idle_trim_ms;
   uint64_t idle_keep_pass, idle_keep_res; /* P8: what an idle trim keeps of each cache (newest first) */
   /* P9: and after a longer sit, a second trim to smaller floors (a close after a few seconds' sit made its 50 to 80
    * textures again when the first trim kept 8 MiB of a 31 MiB resource cache) */
   unsigned idle_deep_ms;
   uint64_t deep_keep_pass, deep_keep_res;
   double last_commit;
   uint64_t trims_idle, trims_pressure, trimmed_bytes, trims_deep;
   /* MM_IDLE_HEAP=1 (off by default): the tiler heap is given back at the deep idle trim, at memory pressure and when
    * the process enters the background; the next render pass makes it again (METAL-MEMORY.md) */
   bool idle_heap;
   uint64_t backgrounds, heap_given_bytes;
#if defined(__APPLE__)
   dispatch_queue_t pressure_q;
   dispatch_source_t pressure;
   bool background_observed;
#endif
};

static double mo_now(void);

/* P7: the completion thread's CPU work between passes, for the perf line's "cpu between passes": XR and YCbCr
 * conversions, blits, and command buffers run synced (each waits for every earlier one, then at each blit). */
enum { MO_CPU_LOAD, MO_CPU_STORE, MO_CPU_BLIT, MO_CPU_KINDS };
static const char *const mo_cpu_names[MO_CPU_KINDS] = {"conversion in", "conversion out", "blits on the CPU"};
static struct {
   pthread_mutex_t lock;
   uint64_t n[MO_CPU_KINDS], us[MO_CPU_KINDS], bytes[MO_CPU_KINDS], synced, wc_stores;
   uint64_t gpu_blits, gpu_passes; /* P7: blits made passes, and the passes they took */
   /* P7 (the close path: phone 1's render thread 1.0-1.5 s of each 3 s close in waitUntilScheduled): why command
    * buffers ran synced (a blit, an event op, an XR or YCbCr store), how long the submit thread waited for the earlier
    * ones to complete before each, and how long it then ran them (their passes waited for, their CPU steps) */
   uint64_t synced_blits, synced_events, synced_xr, flow_wait_us, synced_run_us;
   uint64_t signals_after; /* P8: command buffers whose signals came after their passes, not synced */
   uint64_t longest_us;
   char longest[96];
   /* MM_PASS_MERGE: render encoders begun on the attachments of a pass of the last MO_MERGE_WINDOW (candidates), and of
    * those the ones merged into it (or, count only, that would be) and the pixels whose writeback and reload that
    * saved; the ones not, by why (mo_merge_why_names) */
   uint64_t merge_candidates, merged, merged_px, merge_not[9]; /* MO_MERGE_WHYS_N */
   unsigned merge_told; /* refusals described in the log (the first MO_MERGE_TELL) */
} mo_cpu = {.lock = PTHREAD_MUTEX_INITIALIZER};
#define MO_MERGE_WHYS_N 9
static const char *const mo_merge_why_names[MO_MERGE_WHYS_N] = {"no earlier pass on them", "cleared", "event op or CPU blit after it",
                                                  "extended-range texture", "a pass between touches its memory",
                                                  "other", "memoryless cleared", "memoryless differs", "uses unknown"};


static void
mo_cpu_note(unsigned kind, double t0, uint64_t bytes, const char *what, uint64_t w, uint64_t h, uint64_t format)
{
   const uint64_t us = (uint64_t)((mo_now() - t0) * 1e6);
   pthread_mutex_lock(&mo_cpu.lock);
   mo_cpu.n[kind]++;
   mo_cpu.us[kind] += us;
   mo_cpu.bytes[kind] += bytes;
   if (us > mo_cpu.longest_us) {
      mo_cpu.longest_us = us;
      snprintf(mo_cpu.longest, sizeof(mo_cpu.longest), "%s %llux%llu format %llu", what, (unsigned long long)w,
               (unsigned long long)h, (unsigned long long)format);
   }
   pthread_mutex_unlock(&mo_cpu.lock);
}

static const char *mo_fourcc(uint32_t code, char out[5]);

struct NmbHeap;
/* What a resource made from a heap keeps: the heap, the place it asked for (placement heaps), the bytes it counts
 * in the heap, and whether it was made aliasable (its bytes then count no more). */
struct mo_heap_ref {
   struct NmbHeap *heap;
   uint64_t offset, bytes;
   bool aliasable;
};
static void mo_heap_drop(struct mo_heap_ref *r);

/* A count of who holds an object. Never a plain ++ or --: Core Animation makes a heap's textures and views on its render
 * thread while the queue's completion thread lets go of the last frame's, and one lost ++ frees the object under whoever
 * still has it (the phone's window server, once in some hours: heap_new_texture on a freed heap). */
static void
mo_hold(unsigned *refs)
{
   __atomic_add_fetch(refs, 1, __ATOMIC_RELAXED);
}

static bool /* true: that was the last */
mo_let_go(unsigned *refs)
{
   return __atomic_sub_fetch(refs, 1, __ATOMIC_ACQ_REL) == 0;
}

struct NmbBuffer {
   NmbDevice *device;
   struct mm_bo bo;
   uint64_t length;
   uint64_t purgeable; /* MTLPurgeableState as last set: 0 means non-volatile (never set) */
   struct mo_heap_ref heap;
   bool is_iosurface, cpu_exposed, cpu_dirty;
   bool tex_synced; /* mm_tex_once_mutation (tests only): a texture of it was cleaned once */
   /* P7: an XR or YCbCr texture's shadow (mo_shadow_new): the driver's own pages, cached. Its CPU writes (a load's rows)
    * are cleaned where they are made; after a pass every range the pass wrote is invalidated, for the store to read. */
   bool shadow;
   /* N13: an IOSurface import's GPU writes (segments that wrote it) since it was imported or this process wrote it:
    * the first MO_GPU_ONLY_AFTER of them are invalidated after the wait for another process's CPU reader */
   unsigned gpu_writes;
   NmbBuffer *imp_prev, *imp_next;
};

struct NmbTexture {
   NmbDevice *device;
   struct mm_bo bo; /* owned storage (size 0 when on a buffer) */
   NmbBuffer *on; /* the buffer it is a view of, or NULL */
   uint64_t base, row_pitch;
   struct NmbTextureDescriptor desc;
   struct mm_image *image;
   NmbTexture *of;                /* a texture view: the texture it views (held until the view goes) */
   uint64_t purgeable;            /* MTLPurgeableState as last set: 0 means non-volatile (never set) */
   unsigned refs;                 /* the frontend's reference and one for each view of it */
   struct mo_heap_ref heap;
   struct mm_image *level_view[16]; /* a render pass attachment's level above 0, made at first use */
   struct mm_image **layer_view;    /* a 2D array's (or cube's) slice of a level as a pass's target: layers x levels */
   struct mo_xr *xr;                /* an extended-range texture over a buffer: its packed memory (N11) */
   NmbTexture *keep; /* a two-plane YCbCr texture's view as its _sRGB twin: the texture it views (held until it goes) */
   /* N13: its memory came from the cache (mo_bo_take) and holds a released texture's bytes, one bit a level (a 2D
    * texture's levels each; bit 0 the whole memory of any other): a level is zeroed before the first use that reads
    * any of it (mo_texture_fresh), not at all when the first use writes all of it (mo_texture_written) */
   uint16_t stale;
   /* AFBC (on unless MM_AFBC=0): afbc_used once its image went to the GPU (an attachment, a binding, a view), after which a CPU
    * blit cannot demote it to linear; afbc_old, the AFBC image a demotion replaced (freed with the texture) */
   bool afbc_used;
   struct mm_image *afbc_old;
   unsigned first_level; /* a view: its level 0 is this level of the texture whose memory it is */
   NmbTexture *stencil; /* Depth32Float_Stencil8 (MM_DEPTH): its Stencil8 half; the texture itself is the Depth32Float one */
   uint32_t swizzle;    /* Metal's swizzle (mm_texture_swizzle), 0 for none: given again to an image that replaces its own */
};

struct NmbFence {
   NmbDevice *device;
};

struct NmbSampler {
   struct mm_sampler *s;
};

struct NmbLibrary {
   NmbDevice *device;
   struct mm_air_library *air; /* NULL: the built-in library */
};

struct NmbFunction {
   enum mm_builtin_shader kind;
   uint64_t type;
   const struct mm_conv_key *conv; /* MM_FS_CONVERT (G1): the conversion, read while a pipeline is made */
   struct mm_air_function *air; /* NULL: a built-in function */
};

/* The call a refusal below this point belongs to (mm_set_refusal_hook), for errors raised in src/air.c and the
 * encoder; cleared when the call succeeds. */
#define MMD_CALL() mm_set_call(__func__ + 4)

/* A function's samplers past the ones the encoder binds: its own (`constexpr sampler`, made with the pipeline) and,
 * for every index it does not declare, a filler -- there are at least as many samplers as textures (pan_compiler.c:
 * sampler_count = texture_count; more where the function reads more, air.c's mm_nir_sampler_count), and Metal binds
 * only those the function names. */
struct mo_samplers {
   uint32_t api;                                /* the [[sampler(n)]] the function declares: the encoder's */
   struct mm_sampler *own[MM_MAX_SAMPLERS];     /* its own, by the translator's index */
   struct mm_sampler *filler;                   /* for the indices it declares not at all */
};

struct mo_stage_textures {
   struct mo_samplers samplers;
   uint32_t d3;         /* bit n: texture n is texture3d */
   uint32_t cube;       /* bit n: texture n is texturecube or depthcube */
   uint32_t tex_count, samp_count;
};

struct NmbRenderPipeline {
   struct mm_pipeline *p;
   uint32_t slot_buffer[4]; /* encoder vertex buffer index (Metal's) of each of the pipeline's buffer slots */
   uint32_t slots;
   struct mo_stage_textures stages[2]; /* [0] vertex, [1] fragment */
};

/* A queue runs its command buffers in commit order (Metal's guarantee): a persistent submit thread hands each pure-GPU
 * command buffer's passes to the kernel back-to-back without waits between them and fires its scheduled handlers as soon
 * as the last pass is queued, while a persistent complete thread waits once per GPU run off the render/submit path. */
#define MO_MAX_INFLIGHT_CBS 8
struct NmbQueue {
   NmbDevice *device;
   unsigned refs;
   pthread_mutex_t lock;
   pthread_cond_t sub_cond, cmp_cond, idle_cond;
   NmbCommandBuffer *sub_head, *sub_tail;
   NmbCommandBuffer *cmp_head, *cmp_tail;
   NmbCommandBuffer *ended; /* finished and released: for the completion thread to destroy */
   uint64_t next_ticket;
   unsigned in_complete; /* handed to the completion thread and not yet retired (their GPU work not waited for) */
   bool submitting; /* a command buffer is off the list and not yet with the completion thread: the next waits (one order) */
   bool threads_started, threads_failed, stopping;
   pthread_t sub_thread, cmp_thread;
   unsigned threads_alive;
   bool self_reap; /* the last reference went on one of the queue's own threads: the last thread to leave frees it */
   /* A queue thread (by mo_role) blocked in a wait for one of this queue's command buffers, from a handler; the submit
    * thread waiting for the completion thread to retire command buffers (MO_MAX_INFLIGHT_CBS, or before a synced
    * one). With the queue's lock. mo_wait_own reads them to see a wait that could only end by its own thread. */
   NmbCommandBuffer *blocked[3]; /* what it waits for */
   bool blocked_completed[3];    /* ... to be completed (else scheduled) */
   bool flow_wait, flow_synced;  /* the submit thread's wait, for a synced command buffer (in_complete 0) */
   /* The watchdog's view (atomics): each thread's state (enum mo_state), its command buffer and since when; any change
    * of state is progress (CLOCK_MONOTONIC ns). */
   int state[3];
   uint64_t state_ticket[3], state_since[3];
   uint64_t progress;
};

/* MTLEvent and MTLSharedEvent within the process: a value, waiters, and listeners notified once on their own thread. */
struct mmd_listener {
   uint64_t value;
   void (*handler)(void *, uint64_t);
   void *context;
   struct mmd_listener *next;
};
struct NmbEvent {
   bool shared;
   uint64_t value;
   pthread_mutex_t lock;
   pthread_cond_t changed;
   struct mmd_listener *listeners;
};

/* An event wait or signal between a command buffer's passes: before pass `at` (wait) or after pass `at` - 1 (signal). */
struct mmd_event_op {
   NmbEvent *event;
   uint64_t value;
   unsigned at;
   bool signal;
   unsigned seq; /* the command buffer's order of event and blit operations */
};

/* A blit, recorded with the pass boundary it sits at (`at`: after pass at - 1, before pass at) and run there by the
 * completion thread on the CPU (see the blit encoder below). */
enum mmd_blit_kind { MMD_BLIT_COPY_BUFFER, MMD_BLIT_FILL, MMD_BLIT_COPY_TEXTURE, MMD_BLIT_BUFFER_TO_TEXTURE,
                     MMD_BLIT_TEXTURE_TO_BUFFER, MMD_BLIT_MIPMAPS };
struct mmd_blit_op {
   enum mmd_blit_kind kind;
   unsigned at, seq;
   NmbBuffer *sb, *db;
   NmbTexture *st, *dt;
   uint64_t so, dof, size, bpr, sl, dl, sx, sy, dx, dy, w, h;
   uint64_t sz, dz, d, bpi; /* z origins and depth (3D textures), the buffer's bytes per image */
   uint64_t ss, ds;         /* slices */
   uint8_t value;
};
#define MMD_MAX_EVENT_OPS 8

/* An extended-range texture over a buffer (N11) that a pass reads (its shadow is filled from the buffer before the pass)
 * or writes (the buffer is filled from its shadow after it). The pass holds a reference to the texture. */
struct mmd_xr_use {
   NmbTexture *t;
   bool load, store;
   bool discard; /* a colour attachment not stored: the GPU leaves the shadow other than the buffer */
};

struct mmd_pass {
   struct mm_pass *pass;
   uint64_t vtc_jc, frag_jc;
   struct mmd_xr_use *xr;
   unsigned nr_xr;
};

struct NmbCommandBuffer {
   NmbQueue *queue;
   NmbCommandBuffer *qnext;
   struct mmd_pass *passes;
   unsigned nr_passes, cap_passes;
   void (*on_completed[4])(void *);
   void *on_completed_ctx[4];
   unsigned nr_on_completed;
   void (*on_scheduled[4])(void *);
   void *on_scheduled_ctx[4];
   unsigned nr_on_scheduled;
   struct mmd_event_op event_ops[MMD_MAX_EVENT_OPS];
   unsigned nr_event_ops;
   struct mmd_blit_op *blits;
   unsigned nr_blits, cap_blits, seq;
   uint64_t ticket;
   uint64_t last_seqno;
   unsigned submitted_passes;
   bool scheduled, sched_started, has_gpu_wait, submit_failed, finished;
   double gpu_start, gpu_end; /* seconds, CLOCK_MONOTONIC: the first submit and the last wait */
   /* P10b: made, committed, scheduled (before its scheduled handlers); the gap since the device's last commit with
    * passes; what the encoding thread's driver calls cost; the time a thread waited for it to be scheduled (cb->lock) */
   double t_new, t_commit, t_sched, interval, wait, sync_ms;
   double flow_ms; /* how long the submit thread held it for the ones before it, how many, and why (MM_WAIT_SAY) */
   unsigned flow_n;
   bool flow_synced;
   struct mo_costs costs;
   uint64_t status; /* MTLCommandBufferStatus */
   char error[160];
   bool committed;
   bool released;    /* released before it finished: the completion thread destroys it after its handlers (P1) */
   bool ran_synced;  /* run on the submit thread (mo_run_synced_cb): the completion thread only finishes it */
   bool signals_after; /* P8: only event signals: a plain one, its signals set by the completion thread */
   uint64_t synced_status;
   pthread_mutex_t lock;
   pthread_cond_t done;
   NmbEncoder *open;
   NmbEncoder *free_enc; /* one cached encoder per CB so multi-pass frames avoid per-pass calloc/free */
   /* G1: the held textures its passes used, whose conversions are GPU passes: the shadow current (loaded or rendered
    * in this command buffer), a store owed at the commit */
   struct mo_conv_cbt *conv;
   unsigned nr_conv;
};

#define MMD_MAX_VB 31
struct NmbEncoder {
   NmbCommandBuffer *cb;
   struct mm_pass *pass; /* NULL: a blit encoder */
   unsigned first_blit;  /* a blit encoder: the command buffer's first blit that is its own */
   bool compute;         /* a compute encoder: pass is mm_compute_begin's, its bindings are slot 0's */
   NmbRenderPipeline *pipeline;
   NmbComputePipeline *kernel;
   uint32_t threadgroup_length; /* setThreadgroupMemoryLength:atIndex:0 */
   uint32_t bind_mask[2], bytes_mask[2], vb_mask;
   uint16_t tex_mask[2], samp_mask[2];
   double viewport[6];
   uint32_t scissor[4];
   uint32_t cull_mode, winding, fill_mode; /* setCullMode:, setFrontFacingWinding:, setTriangleFillMode: */
   bool scissor_empty;                      /* setScissorRect: of width or height 0: draws are skipped */
   /* State that only acts on a depth/stencil attachment (none can be made yet: such a pass refuses at
    * render_encoder_new), recorded, so the calls are not refusals and the draw can use them the day the attachment
    * exists; and the blend colour, which each draw passes to its fragment function's FAU (a blend shader reads it). */
   struct mmt_depth_stencil_state ds;
   bool ds_set;
   uint32_t stencil_ref[2]; /* front, back */
   float depth_bias[3];     /* bias, slope scale, clamp */
   float blend_color[4];
   struct mmd_xr_use *xr; /* the extended-range textures over buffers the pass reads or writes (N11) */
   unsigned nr_xr;
   /* Larger per-slot tables at the tail; only active indices in the bitmasks are zeroed on encoder reuse. */
   uint64_t vb[MMD_MAX_VB], vb_size[MMD_MAX_VB];
   /* Metal's buffer argument tables, [0] vertex (or a compute encoder's kernel) [1] fragment: the buffer (for setBuffer offsets) and what the draw
    * binds; setBytes: copies live in bytes[][] (reused across passes in a CB) until the draw copies them on. */
   NmbBuffer *buffer[2][MM_MAX_BUFFERS];
   struct mm_buffer_binding bind[2][MM_MAX_BUFFERS];
   void *bytes[2][MM_MAX_BUFFERS];
   size_t bytes_cap[2][MM_MAX_BUFFERS];
   struct mm_image *textures[2][MM_MAX_TEXTURES];
   struct mm_sampler *samplers[2][MM_MAX_TEXTURES];
};

static void mo_xr_uses_release(struct mmd_xr_use *xr, unsigned n);
struct mmd_pass;
struct mo_conv_tex;
static void mo_conv_before(NmbCommandBuffer *cb, struct mmd_pass *rec);
static bool mo_conv_commit(NmbCommandBuffer *cb);
static void mo_conv_dev_destroy(NmbDevice *d);
static void mo_conv_tex_free(struct mo_conv_tex *g);

static void
mo_encoder_destroy(NmbEncoder *e)
{
   if (!e)
      return;
   for (unsigned s = 0; s < 2; s++) {
      uint32_t m = e->bytes_mask[s];
      while (m) {
         const unsigned i = (unsigned)__builtin_ctz(m);
         m &= m - 1;
         free(e->bytes[s][i]);
      }
   }
   mo_xr_uses_release(e->xr, e->nr_xr);
   free(e);
}

static NmbEncoder *
mo_encoder_take(NmbCommandBuffer *cb)
{
   NmbEncoder *e = cb->free_enc;
   if (e) {
      cb->free_enc = NULL;
      e->cb = cb;
      return e;
   }
   e = calloc(1, sizeof(*e));
   if (e)
      e->cb = cb;
   return e;
}

static void
mo_encoder_return(NmbCommandBuffer *cb, NmbEncoder *e)
{
   if (!e)
      return;
   if (!cb || cb->free_enc) {
      mo_encoder_destroy(e);
      return;
   }
   for (unsigned s = 0; s < 2; s++) {
      uint32_t m = e->bind_mask[s];
      while (m) {
         const unsigned i = (unsigned)__builtin_ctz(m);
         m &= m - 1;
         e->buffer[s][i] = NULL;
         e->bind[s][i] = (struct mm_buffer_binding){0};
      }
      e->bind_mask[s] = 0;
   }
   uint32_t vm = e->vb_mask;
   while (vm) {
      const unsigned i = (unsigned)__builtin_ctz(vm);
      vm &= vm - 1;
      e->vb[i] = 0;
      e->vb_size[i] = 0;
   }
   e->vb_mask = 0;
   for (unsigned s = 0; s < 2; s++) {
      uint32_t tm = e->tex_mask[s];
      while (tm) {
         const unsigned i = (unsigned)__builtin_ctz(tm);
         tm &= tm - 1;
         e->textures[s][i] = NULL;
      }
      e->tex_mask[s] = 0;
      uint32_t sm = e->samp_mask[s];
      while (sm) {
         const unsigned i = (unsigned)__builtin_ctz(sm);
         sm &= sm - 1;
         e->samplers[s][i] = NULL;
      }
      e->samp_mask[s] = 0;
   }
   mo_xr_uses_release(e->xr, e->nr_xr);
   e->xr = NULL;
   e->nr_xr = 0;
   e->pass = NULL;
   e->compute = false;
   e->pipeline = NULL;
   e->kernel = NULL;
   e->threadgroup_length = 0;
   memset(e->viewport, 0, sizeof(e->viewport));
   memset(e->scissor, 0, sizeof(e->scissor));
   e->cull_mode = e->winding = e->fill_mode = 0;
   e->scissor_empty = false;
   memset(&e->ds, 0, sizeof(e->ds));
   e->ds_set = false;
   e->stencil_ref[0] = e->stencil_ref[1] = 0;
   memset(e->depth_bias, 0, sizeof(e->depth_bias));
   memset(e->blend_color, 0, sizeof(e->blend_color));
   cb->free_enc = e;
}

const char *
mmd_last_error(void)
{
   return mm_last_error();
}

static void
mo_gpu_close(NmbDevice *d)
{
   if (d->fake)
      mm_fake_gpu_destroy(d->fake);
   else
      d->gpu->ops->close(d->gpu->impl);
}

/* ---- device ------------------------------------------------------------------------------------------------- */

static uint64_t
mo_bo_class_size(uint64_t min_bytes)
{
   const uint64_t aligned = min_bytes ? ((min_bytes + 4095ull) & ~4095ull) : 4096ull;
   if (aligned <= 16384ull)
      return aligned;
   const uint64_t pages = aligned >> 12;
   const unsigned msb = 63u - (unsigned)__builtin_clzll(pages);
   const uint64_t gran = 1ull << (msb >= 2 ? msb - 2 : 0);
   return ((pages + gran - 1) & ~(gran - 1)) << 12;
}

static bool
mo_bo_take(NmbDevice *d, uint64_t min_bytes, bool need_zero, const char *name, struct mm_bo *out, bool *recycled)
{
   if (recycled)
      *recycled = false;
   struct mo_res_cache *c = &d->res_cache;
   const uint64_t aligned = min_bytes ? ((min_bytes + 4095ull) & ~4095ull) : 4096ull;
   const uint64_t cls = mo_bo_class_size(aligned);

   pthread_mutex_lock(&c->lock);
   const bool enabled = c->limit > 0 && cls <= c->limit;
   int best = -1;
   if (enabled) {
      for (unsigned i = c->count; i > 0; i--) {
         const struct mm_bo *b = &c->bos[i - 1];
         if (b->size >= aligned && b->size <= cls && (best < 0 || b->size < c->bos[best].size)) {
            best = (int)(i - 1);
            if (b->size == cls)
               break;
         }
      }
      if (best >= 0) {
         *out = c->bos[best];
         c->bytes -= out->size;
         memmove(&c->bos[best], &c->bos[best + 1], (c->count - (unsigned)best - 1) * sizeof(*c->bos));
         c->count--;
         c->reuses++;
      }
   }
   pthread_mutex_unlock(&c->lock);

   if (best >= 0) {
      if (need_zero && out->cpu)
         memset(out->cpu, 0, min_bytes <= out->size ? min_bytes : out->size);
      if (recycled)
         *recycled = !need_zero;
      return true;
   }
   const uint64_t alloc_size = enabled ? cls : aligned;
   const double t0 = mo_now();
   const bool made = d->gpu->ops->bo_new(d->gpu->impl, alloc_size, false, name, out);
   mo_tls_costs.create += (mo_now() - t0) * 1e3;
   mo_tls_costs.creates++;
   if (!made)
      return false;
   pthread_mutex_lock(&c->lock);
   c->creates++;
   pthread_mutex_unlock(&c->lock);
   return true;
}

static void
mo_bo_put(NmbDevice *d, struct mm_bo *bo)
{
   if (!d || !bo->size)
      return;
   if (bo->imported) {
      d->gpu->ops->bo_free(d->gpu->impl, bo);
      return;
   }
   struct mo_res_cache *c = &d->res_cache;
   pthread_mutex_lock(&c->lock);
   bool kept = false;
   if (c->limit && bo->size <= c->limit) {
      if (c->count == c->cap) {
         const unsigned cap = c->cap ? c->cap * 2 : 32;
         struct mm_bo *bos = realloc(c->bos, cap * sizeof(*bos));
         if (bos) {
            c->bos = bos;
            c->cap = cap;
         }
      }
      if (c->count < c->cap) {
         c->bos[c->count++] = *bo;
         c->bytes += bo->size;
         kept = true;
      }
   }
   struct mm_bo trimmed[64];
   unsigned nt = 0;
   while (c->count && c->bytes > c->limit) {
      struct mm_bo old = c->bos[0];
      c->bytes -= old.size;
      memmove(&c->bos[0], &c->bos[1], (c->count - 1) * sizeof(*c->bos));
      c->count--;
      c->trims++;
      if (nt < sizeof(trimmed) / sizeof(trimmed[0]))
         trimmed[nt++] = old;
      else
         d->gpu->ops->bo_free(d->gpu->impl, &old);
   }
   pthread_mutex_unlock(&c->lock);
   for (unsigned i = 0; i < nt; i++)
      d->gpu->ops->bo_free(d->gpu->impl, &trimmed[i]);
   if (!kept)
      d->gpu->ops->bo_free(d->gpu->impl, bo);
}

/* P8: the oldest go back until at most `keep` bytes stay (0: all) */
static uint64_t
mo_res_cache_trim_to(NmbDevice *d, uint64_t keep, unsigned *count)
{
   struct mo_res_cache *c = &d->res_cache;
   pthread_mutex_lock(&c->lock);
   unsigned n = 0;
   uint64_t bytes = 0;
   while (n < c->count && c->bytes - bytes > keep)
      bytes += c->bos[n++].size;
   struct mm_bo *gone = n ? malloc(n * sizeof(*gone)) : NULL;
   if (n && !gone) {
      pthread_mutex_unlock(&c->lock);
      if (count)
         *count = 0;
      return 0;
   }
   if (n) {
      memcpy(gone, c->bos, n * sizeof(*gone));
      memmove(c->bos, c->bos + n, (c->count - n) * sizeof(*c->bos));
   }
   c->count -= n;
   c->bytes -= bytes;
   c->trims += n;
   if (!c->count) {
      free(c->bos);
      c->bos = NULL;
      c->cap = 0;
   }
   pthread_mutex_unlock(&c->lock);
   for (unsigned i = 0; i < n; i++)
      d->gpu->ops->bo_free(d->gpu->impl, &gone[i]);
   free(gone);
   if (count)
      *count = n;
   return bytes;
}

unsigned mm_idle_keep_mutation;

/* P3/P8: gives back both caches down to a floor each (0, 0: all) */
static uint64_t
mo_trim_keep(NmbDevice *d, const char *why, uint64_t keep_pass, uint64_t keep_res)
{
   unsigned np = 0, nr = 0;
   const uint64_t bp = mm_device_bo_cache_trim_to(d->dev, keep_pass, &np);
   const uint64_t br = mo_res_cache_trim_to(d, keep_res, &nr);
   pthread_mutex_lock(&d->trim_lock);
   d->trimmed_bytes += bp + br;
   pthread_mutex_unlock(&d->trim_lock);
   if (np + nr) {
      struct mm_bo_cache_stats pc = {0}, rc = {0};
      mm_device_bo_cache_stats(d->dev, &pc);
      mm_objects_res_cache_stats(d, &rc);
      mm_log("mali-metal: trim (%s): pass cache %u buffers (%.1f MiB), resource cache %u (%.1f MiB) given back; kept "
             "%u (%.1f MiB) and %u (%.1f MiB)",
             why, np, (double)bp / 1048576.0, nr, (double)br / 1048576.0, pc.count, (double)pc.bytes / 1048576.0,
             rc.count, (double)rc.bytes / 1048576.0);
   }
   return bp + br;
}

/* MM_IDLE_HEAP=1: the tiler heap too, now when no render pass is alive, else at the end of the last one */
static uint64_t
mo_heap_give_back(NmbDevice *d, const char *why)
{
   pthread_mutex_lock(&d->trim_lock);
   const bool on = d->idle_heap;
   pthread_mutex_unlock(&d->trim_lock);
   if (!on)
      return 0;
   const uint64_t bytes = mm_device_heap_release(d->dev);
   if (bytes) {
      pthread_mutex_lock(&d->trim_lock);
      d->trimmed_bytes += bytes;
      d->heap_given_bytes += bytes;
      pthread_mutex_unlock(&d->trim_lock);
      mm_log("mali-metal: tiler heap: %u MiB given back (%s; MM_IDLE_HEAP=1); the next render pass makes it again",
             (unsigned)(bytes >> 20), why);
   }
   return bytes;
}

uint64_t
mm_objects_trim(NmbDevice *d, const char *why)
{
   const uint64_t caches = mo_trim_keep(d, why, 0, 0);
   return caches + mo_heap_give_back(d, why);
}

void
mm_objects_idle_heap(NmbDevice *d, bool on)
{
   pthread_mutex_lock(&d->trim_lock);
   d->idle_heap = on;
   pthread_mutex_unlock(&d->trim_lock);
}

/* The process entered the background (an app or an extension: it is about to be suspended, and a suspended process's
 * GPU memory stays wired). With MM_IDLE_HEAP=1 both caches and the tiler heap are given back; the bytes. */
uint64_t
mm_objects_background(NmbDevice *d)
{
   pthread_mutex_lock(&d->trim_lock);
   const bool on = d->idle_heap;
   if (on)
      d->backgrounds++;
   pthread_mutex_unlock(&d->trim_lock);
   return on ? mm_objects_trim(d, "the process entered the background") : 0;
}

uint64_t
mm_objects_backgrounds(NmbDevice *d)
{
   pthread_mutex_lock(&d->trim_lock);
   const uint64_t n = d->backgrounds;
   pthread_mutex_unlock(&d->trim_lock);
   return n;
}

void
mm_objects_idle_keep(NmbDevice *d, uint64_t pass_bytes, uint64_t resource_bytes)
{
   pthread_mutex_lock(&d->trim_lock);
   d->idle_keep_pass = pass_bytes;
   d->idle_keep_res = resource_bytes;
   pthread_mutex_unlock(&d->trim_lock);
}

void
mm_objects_idle_deep(NmbDevice *d, unsigned ms, uint64_t pass_bytes, uint64_t resource_bytes)
{
   pthread_mutex_lock(&d->trim_lock);
   d->idle_deep_ms = ms;
   d->deep_keep_pass = pass_bytes;
   d->deep_keep_res = resource_bytes;
   pthread_cond_broadcast(&d->trim_cond);
   pthread_mutex_unlock(&d->trim_lock);
}

uint64_t
mm_objects_trims_deep(NmbDevice *d)
{
   pthread_mutex_lock(&d->trim_lock);
   const uint64_t n = d->trims_deep;
   pthread_mutex_unlock(&d->trim_lock);
   return n;
}

void
mm_objects_idle_trim_ms(NmbDevice *d, unsigned ms)
{
   pthread_mutex_lock(&d->trim_lock);
   d->idle_trim_ms = ms;
   pthread_cond_broadcast(&d->trim_cond);
   pthread_mutex_unlock(&d->trim_lock);
}

void
mm_objects_trim_stats(NmbDevice *d, uint64_t *idle, uint64_t *pressure, uint64_t *bytes)
{
   pthread_mutex_lock(&d->trim_lock);
   if (idle)
      *idle = d->trims_idle;
   if (pressure)
      *pressure = d->trims_pressure;
   if (bytes)
      *bytes = d->trimmed_bytes;
   pthread_mutex_unlock(&d->trim_lock);
}

static void *
mo_trim_thread(void *arg)
{
   NmbDevice *d = arg;
   pthread_mutex_lock(&d->trim_lock);
   while (!d->trim_stop) {
      const unsigned ms = d->idle_trim_ms;
      const double idle = mo_now() - d->last_commit;
      const unsigned deep_ms = d->idle_deep_ms;
      if (ms && d->trim_stage == 0 && idle * 1000.0 >= ms) {
         d->trim_stage = 1;
         d->trims_idle++;
         /* P8: the working set of the next wake stays (a close after an app sat still made its 100 to 300 pass and
          * texture buffers again); memory pressure still gives back all. P9: the resource cache's floor is the
          * cache (a close's snapshot and backdrop textures, 31 MiB on the phone); the deep trim takes it down.
          * mm_idle_keep_mutation 1: nothing kept (P3's); 2: the deep floors at once (P8's). */
         const bool keep = mm_idle_keep_mutation != 1, deep = mm_idle_keep_mutation == 2;
         const uint64_t kp = !keep ? 0 : deep ? d->deep_keep_pass : d->idle_keep_pass;
         const uint64_t kr = !keep ? 0 : deep ? d->deep_keep_res : d->idle_keep_res;
         pthread_mutex_unlock(&d->trim_lock);
         char why[64];
         snprintf(why, sizeof(why), "no commit for %u ms", ms);
         mo_trim_keep(d, why, kp, kr);
         pthread_mutex_lock(&d->trim_lock);
         continue;
      }
      if (ms && deep_ms && d->trim_stage == 1 && idle * 1000.0 >= deep_ms) {
         d->trim_stage = 2;
         d->trims_deep++;
         const uint64_t kp = d->deep_keep_pass, kr = d->deep_keep_res;
         pthread_mutex_unlock(&d->trim_lock);
         char why[64];
         snprintf(why, sizeof(why), "no commit for %u ms, deep", deep_ms);
         mo_trim_keep(d, why, kp, kr);
         mo_heap_give_back(d, why);
         pthread_mutex_lock(&d->trim_lock);
         continue;
      }
      /* wake at the next deadline, or in a second when none is left or off (a commit or a new period wakes it) */
      double wait_s = !ms                                       ? 1.0
                      : d->trim_stage == 0                      ? (double)ms / 1000.0 - idle
                      : d->trim_stage == 1 && deep_ms           ? (double)deep_ms / 1000.0 - idle
                                                                : 1.0;
      if (wait_s < 0.001)
         wait_s = 0.001;
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      const long long ns = (long long)ts.tv_nsec + (long long)(wait_s * 1e9);
      ts.tv_sec += (time_t)(ns / 1000000000ll);
      ts.tv_nsec = (long)(ns % 1000000000ll);
      pthread_cond_timedwait(&d->trim_cond, &d->trim_lock, &ts);
   }
   pthread_mutex_unlock(&d->trim_lock);
   return NULL;
}

#if defined(__APPLE__)
static void
mo_pressure_event(void *ctx)
{
   NmbDevice *d = ctx;
   const unsigned long level = d->pressure ? dispatch_source_get_data(d->pressure) : 0;
   pthread_mutex_lock(&d->trim_lock);
   d->trims_pressure++;
   pthread_mutex_unlock(&d->trim_lock);
   mm_objects_trim(d, level & DISPATCH_MEMORYPRESSURE_CRITICAL ? "memory pressure: critical" : "memory pressure: warn");
}

static void
mo_pressure_noop(void *ctx)
{
   (void)ctx;
}

/* UIKit's "did enter background" for an app, Foundation's for an extension: posted in this process, by name (no UIKit
 * here). backboardd and SpringBoard never get one. */
static void
mo_background_event(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object,
                    CFDictionaryRef info)
{
   (void)center;
   (void)name;
   (void)object;
   (void)info;
   mm_objects_background(observer);
}
#endif

/* At a commit: the time, and the trim thread (and the memory-pressure source) started the first time. */
static void
mo_trim_commit(NmbDevice *d)
{
   pthread_mutex_lock(&d->trim_lock);
   d->last_commit = mo_now();
   const bool was_trimmed = d->trim_stage != 0;
   d->trim_stage = 0;
   const bool start = !d->trim_started;
   d->trim_started = true;
   if (start && pthread_create(&d->trim_thread, NULL, mo_trim_thread, d) != 0)
      d->trim_started = false;
   if (was_trimmed)
      pthread_cond_broadcast(&d->trim_cond);
   pthread_mutex_unlock(&d->trim_lock);
#if defined(__APPLE__)
   if (start && !d->fake) {
      d->pressure_q = dispatch_queue_create("mali-metal.memory-pressure", DISPATCH_QUEUE_SERIAL);
      d->pressure = d->pressure_q ? dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                           DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                                           d->pressure_q)
                                  : NULL;
      if (d->pressure) {
         dispatch_set_context(d->pressure, d);
         dispatch_source_set_event_handler_f(d->pressure, mo_pressure_event);
         dispatch_resume(d->pressure);
      }
      if (d->idle_heap) {
         CFNotificationCenterRef nc = CFNotificationCenterGetLocalCenter();
         CFNotificationCenterAddObserver(nc, d, mo_background_event, CFSTR("UIApplicationDidEnterBackgroundNotification"),
                                         NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
         CFNotificationCenterAddObserver(nc, d, mo_background_event, CFSTR("NSExtensionHostDidEnterBackgroundNotification"),
                                         NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
         d->background_observed = true;
      }
   }
#endif
}

static void
mo_trim_stop(NmbDevice *d)
{
#if defined(__APPLE__)
   if (d->background_observed) {
      CFNotificationCenterRemoveEveryObserver(CFNotificationCenterGetLocalCenter(), d);
      d->background_observed = false;
   }
   if (d->pressure) {
      dispatch_source_cancel(d->pressure);
      dispatch_sync_f(d->pressure_q, NULL, mo_pressure_noop); /* a handler running now has returned */
      dispatch_release(d->pressure);
      d->pressure = NULL;
   }
   if (d->pressure_q) {
      dispatch_release(d->pressure_q);
      d->pressure_q = NULL;
   }
#endif
   pthread_mutex_lock(&d->trim_lock);
   const bool started = d->trim_started;
   d->trim_stop = true;
   pthread_cond_broadcast(&d->trim_cond);
   pthread_mutex_unlock(&d->trim_lock);
   if (started)
      pthread_join(d->trim_thread, NULL);
}

static void
mo_res_cache_finish(NmbDevice *d)
{
   struct mo_res_cache *c = &d->res_cache;
   for (unsigned i = 0; i < c->count; i++)
      d->gpu->ops->bo_free(d->gpu->impl, &c->bos[i]);
   free(c->bos);
   c->bos = NULL;
   c->count = c->cap = 0;
   c->bytes = 0;
   pthread_mutex_destroy(&c->lock);
}

/* The window server draws a picture of glass through five to nine targets of the screen's size, 6 to 12 MiB each, and
 * new ones at each turn of an animation: more than MM_RES_CACHE_LIMIT_DEFAULT, so it asked the kernel for memory (and
 * gave as much back) picture by picture, 0.2 to 1.5 ms each. Where there is a lot of memory it keeps this much; memory
 * pressure still gives back all. 0: no more than anyone. */
static uint64_t
mo_much_memory(void)
{
#ifdef __APPLE__
   uint64_t bytes = 0;
   size_t size = sizeof(bytes);
   if (strcmp(getprogname(), "backboardd") == 0 && sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 &&
       bytes >= 5ull << 30)
      return 256ull << 20;
#endif
   return 0;
}

/* loader: "fake" opens the host tests' fake GPU; NULL, "hakios", "panfrost" or "starbite" the phone's, whichever kernel it
 * has (src/gpu.c). */
NmbDevice *
mmd_device_open(const char *loader, const char *cache)
{
   const bool fake = loader && strcmp(loader, "fake") == 0;
   const bool remote = mm_gpu_remote && loader && strcmp(loader, "remote") == 0;
   if (!fake && !remote && loader && strcmp(loader, "hakios") != 0 && strcmp(loader, "panfrost") != 0 &&
       strcmp(loader, "starbite") != 0) {
      MMD_REFUSE("mali-metal: not supported: a GPU backend for \"%s\" (fake, hakios, panfrost or starbite)", loader);
      return NULL;
   }
   NmbDevice *d = calloc(1, sizeof(*d));
   if (!d) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   if (fake) {
      if (!(d->fake = mm_fake_gpu_new())) {
         free(d);
         MMD_REFUSE("mali-metal: out of memory");
         return NULL;
      }
      d->gpu = &d->fake->gpu;
   } else if (!(d->gpu = remote ? mm_gpu_remote() : mm_gpu_open())) {
      free(d);
      return NULL;
   }
   if (!(d->dev = mm_device_new(d->gpu))) {
      mo_gpu_close(d);
      free(d);
      return NULL;
   }
   mm_device_set_cache(d->dev, cache);
   d->perf_t0 = mo_now();
   pthread_mutex_init(&d->stats_lock, NULL);
   pthread_mutex_init(&d->imports_lock, NULL);
   pthread_mutex_init(&d->life_lock, NULL);
   pthread_mutex_init(&d->res_cache.lock, NULL);
   const uint64_t much = mo_much_memory();
   d->res_cache.limit = much ? much : MM_RES_CACHE_LIMIT_DEFAULT;
   pthread_mutex_init(&d->trim_lock, NULL);
   pthread_cond_init(&d->trim_cond, NULL);
   {
      const char *e = getenv("MM_IDLE_TRIM_MS");
      d->idle_trim_ms = e ? (unsigned)strtoul(e, NULL, 10) : 3000;
      /* P8: MM_IDLE_KEEP_KIB=pass,resource; P9: MM_IDLE_DEEP_MS and MM_IDLE_DEEP_KEEP_KIB=pass,resource (defaults in
       * mali_metal.h) */
      d->idle_keep_pass = MM_IDLE_KEEP_PASS_DEFAULT;
      d->idle_keep_res = much ? much : MM_IDLE_KEEP_RES_DEFAULT;
      d->deep_keep_pass = MM_IDLE_DEEP_KEEP_PASS_DEFAULT;
      d->deep_keep_res = much ? much / 2 : MM_IDLE_DEEP_KEEP_RES_DEFAULT;
      const char *ih = getenv("MM_IDLE_HEAP");
      d->idle_heap = ih && strtoul(ih, NULL, 10) == 1;
      const char *dm = getenv("MM_IDLE_DEEP_MS");
      d->idle_deep_ms = dm ? (unsigned)strtoul(dm, NULL, 10) : MM_IDLE_DEEP_MS_DEFAULT;
      const char *dk = getenv("MM_IDLE_DEEP_KEEP_KIB");
      if (dk) {
         char *end = NULL;
         d->deep_keep_pass = (uint64_t)strtoull(dk, &end, 10) << 10;
         if (end && *end == ',')
            d->deep_keep_res = (uint64_t)strtoull(end + 1, NULL, 10) << 10;
      }
      const char *k = getenv("MM_IDLE_KEEP_KIB");
      if (k) {
         char *end = NULL;
         d->idle_keep_pass = (uint64_t)strtoull(k, &end, 10) << 10;
         if (end && *end == ',')
            d->idle_keep_res = (uint64_t)strtoull(end + 1, NULL, 10) << 10;
      }
   }
   /* imported memory synced per pass, the ranges it names (mo_sync), not every imported buffer at every submit */
   d->gpu->sync_by_caller = d->gpu->ops->sync != NULL;
   return d;
}

struct mm_fake_gpu *
mm_objects_fake_gpu(struct NmbDevice *d)
{
   return d ? d->fake : NULL;
}

struct mm_pipeline *
mm_objects_pipeline(struct NmbRenderPipeline *rp)
{
   return rp ? rp->p : NULL;
}

void
mm_objects_shader_stats(NmbDevice *d, unsigned *compiled, unsigned *hits, unsigned *stores)
{
   mm_device_shader_stats(d->dev, compiled, hits, stores);
}

void
mm_objects_bo_cache_stats(NmbDevice *d, struct mm_bo_cache_stats *out)
{
   mm_device_bo_cache_stats(d->dev, out);
}

struct mm_device *
mm_objects_mm_device(NmbDevice *d)
{
   return d->dev;
}

void
mm_objects_res_cache_stats(NmbDevice *d, struct mm_bo_cache_stats *out)
{
   struct mo_res_cache *c = &d->res_cache;
   pthread_mutex_lock(&c->lock);
   *out = (struct mm_bo_cache_stats){c->creates, c->reuses, c->trims, c->bytes, c->count};
   pthread_mutex_unlock(&c->lock);
}

void
mm_objects_texture_zero_stats(NmbDevice *d, uint64_t *zeroed, uint64_t *zeroed_bytes, uint64_t *overwritten)
{
   struct mo_res_cache *c = &d->res_cache;
   pthread_mutex_lock(&c->lock);
   *zeroed = c->zeroed;
   *zeroed_bytes = c->zeroed_bytes;
   *overwritten = c->overwritten;
   pthread_mutex_unlock(&c->lock);
}

/* The texture whose memory a texture (or a view of it) is */
static NmbTexture *
mo_texture_owner(const NmbTexture *t)
{
   while (t && t->of)
      t = t->of;
   return (NmbTexture *)t;
}

static uint32_t mo_block(uint64_t format, uint32_t *bw, uint32_t *bh);
static uint64_t mo_texture_format(const NmbTexture *t);

/* Recycled levels [first, first + count) of the texture o whose memory it is zeroed (a 2D texture's levels each, at
 * their offsets and rows; any other texture's whole memory) */

static void
mo_texture_zero_levels(NmbTexture *o, unsigned first, unsigned count)
{
   uint64_t bytes = 0;
   if (o->desc.type != 2 || o->desc.levels > 16) {
      if (!(o->stale & 1))
         return;
      o->stale = 0;
      memset(o->bo.cpu, 0, o->bo.size);
      bytes = o->bo.size;
   } else {
      for (unsigned l = first; l < first + count && l < o->desc.levels; l++) {
         if (!(o->stale & (1u << l)))
            continue;
         o->stale &= (uint16_t)~(1u << l);
         uint32_t w, h, pitch;
         uint64_t offset;
         if (o->desc.levels == 1) {
            memset(o->bo.cpu, 0, o->bo.size);
            bytes += o->bo.size;
            continue;
         }
         mm_image_level(o->image, l, &w, &h, &offset, &pitch);
         uint32_t bw, bh;
         mo_block(mo_texture_format(o), &bw, &bh);
         const uint64_t len = (uint64_t)pitch * ((h + bh - 1) / bh);
         if (offset < o->bo.size) {
            const uint64_t n = len < o->bo.size - offset ? len : o->bo.size - offset;
            memset((uint8_t *)o->bo.cpu + offset, 0, n);
            bytes += n;
         }
      }
   }
   if (!bytes)
      return;
   struct mo_res_cache *c = &o->device->res_cache;
   pthread_mutex_lock(&c->lock);
   c->zeroed++;
   c->zeroed_bytes += bytes;
   pthread_mutex_unlock(&c->lock);
}

/* Before a use of levels [first, first + count) of t (a view's own levels) that reads or keeps any of their bytes:
 * the recycled ones zeroed, as a new kernel buffer is. The memory is free of the GPU (the cache takes a buffer back
 * only once its last command buffer completed), and every pass of a command buffer runs after its encoding, so the
 * CPU's zeroes come before any GPU write of it. */
static void
mo_texture_fresh(const NmbTexture *t, unsigned first, unsigned count)
{
   NmbTexture *o = mo_texture_owner(t);
   if (!o || !o->stale)
      return;
   mo_texture_zero_levels(o, t->first_level + first, count);
}

static void
mo_texture_fresh_all(const NmbTexture *t)
{
   mo_texture_fresh(t, 0, (unsigned)t->desc.levels);
}

/* A first use that writes every byte of level l of t (a store of a whole level of a 2D texture, a replace of all of
 * it): nothing of that level to zero */
static void
mo_texture_written(const NmbTexture *t, unsigned l)
{
   NmbTexture *o = mo_texture_owner(t);
   if (!o || !o->stale)
      return;
   l += t->first_level;
   if (o->desc.type != 2 || o->desc.levels > 16 || !(o->stale & (1u << l))) {
      if (o->desc.type != 2 || o->desc.levels > 16)
         mo_texture_fresh_all(t);
      return;
   }
   o->stale &= (uint16_t)~(1u << l);
   struct mo_res_cache *c = &o->device->res_cache;
   pthread_mutex_lock(&c->lock);
   c->overwritten++;
   pthread_mutex_unlock(&c->lock);
}

void
mm_objects_bo_cache_limit(NmbDevice *d, uint64_t bytes)
{
   mm_device_bo_cache_limit(d->dev, bytes);
   struct mo_res_cache *c = &d->res_cache;
   struct mm_bo trimmed[64];
   unsigned nt = 0;
   pthread_mutex_lock(&c->lock);
   c->limit = bytes;
   while (c->count && c->bytes > c->limit) {
      struct mm_bo old = c->bos[0];
      c->bytes -= old.size;
      memmove(&c->bos[0], &c->bos[1], (c->count - 1) * sizeof(*c->bos));
      c->count--;
      c->trims++;
      if (nt < sizeof(trimmed) / sizeof(trimmed[0]))
         trimmed[nt++] = old;
      else
         d->gpu->ops->bo_free(d->gpu->impl, &old);
   }
   pthread_mutex_unlock(&c->lock);
   for (unsigned i = 0; i < nt; i++)
      d->gpu->ops->bo_free(d->gpu->impl, &trimmed[i]);
}

static void
mo_perf_tick(NmbDevice *d, bool force, bool count_frame)
{
   if (!d || d->fake)
      return;
   const double now = mo_now();
   struct mm_drm_stats cur = {0};
   double elapsed = 0;
   uint64_t frames = 0;
   struct mm_drm_stats prev = {0};
   bool emit = false;

   pthread_mutex_lock(&d->stats_lock);
   if (count_frame)
      d->perf_frames++;
   if (!d->perf_t0)
      d->perf_t0 = now;
   elapsed = now - d->perf_t0;
   if (d->perf_frames > 0 && (force || elapsed >= 10.0)) {
      emit = true;
      frames = d->perf_frames;
      prev = d->perf_last;
      mm_drm_gpu_stats(d->gpu, &cur);
      d->perf_last = cur;
      d->perf_frames = 0;
      d->perf_t0 = now;
   }
   pthread_mutex_unlock(&d->stats_lock);

   if (!emit)
      return;
   const double f = (double)frames;
   const uint64_t dc = cur.creates - prev.creates, dl = cur.closes - prev.closes;
   const uint64_t di = cur.imports - prev.imports, dh = cur.import_hits - prev.import_hits;
   const uint64_t ds = cur.submits - prev.submits, dw = cur.waits - prev.waits;
   const uint64_t dy = cur.host_syncs - prev.host_syncs, db = cur.host_sync_bytes - prev.host_sync_bytes;
   mm_log("mali-metal: perf (%.1f s, %llu frames): create %llu (%.1f/f), close %llu (%.1f/f), import %llu (%.1f/f, "
          "hits %llu), submit %llu (%.1f/f), wait %llu (%.1f/f), sync %llu (%.1f/f, %.1f KiB/f)",
          elapsed > 0 ? elapsed : 0.0, (unsigned long long)frames, (unsigned long long)dc, dc / f,
          (unsigned long long)dl, dl / f, (unsigned long long)di, di / f, (unsigned long long)dh,
          (unsigned long long)ds, ds / f, (unsigned long long)dw, dw / f, (unsigned long long)dy, dy / f,
          (double)db / 1024.0 / f);
   if (dc) {
      /* P8: what the creates were for */
      char ck[256];
      size_t ca = 0;
      for (unsigned k = 0; k < MM_BO_KINDS && ca < sizeof(ck); k++) {
         const uint64_t n = cur.creates_kind[k] - prev.creates_kind[k];
         if (n)
            ca += (size_t)snprintf(ck + ca, sizeof(ck) - ca, "%s%s %llu", ca ? ", " : "", mm_bo_kind_names[k],
                                   (unsigned long long)n);
      }
      mm_log("mali-metal: creates by kind: %s", ca ? ck : "none");
   }
   /* P5: what encoding cost, by the bytes it wrote and read (mm_draw_stats) */
   struct mm_draw_stats es, ep;
   mm_device_draw_stats(d->dev, &es);
   pthread_mutex_lock(&d->stats_lock);
   ep = d->perf_draw_last;
   d->perf_draw_last = es;
   pthread_mutex_unlock(&d->stats_lock);
   const double ndraws = es.draws > ep.draws ? (double)(es.draws - ep.draws) : 0.0;
   mm_log("mali-metal: encode (per frame): passes %.1f, draws %.1f, pass memory %.1f KiB (%.0f B/draw); constant copies "
          "%.1f (%.2f KiB, %.2f KiB out of buffers, %.1f unbounded); indices read %.2f KiB; pass memory zeroed %.1f KiB",
          (double)(es.passes - ep.passes) / f, ndraws / f, (double)(es.pass_bytes - ep.pass_bytes) / 1024.0 / f,
          ndraws > 0 ? (double)(es.pass_bytes - ep.pass_bytes) / ndraws : 0.0, (double)(es.ubo_copies - ep.ubo_copies) / f,
          (double)(es.ubo_copy_bytes - ep.ubo_copy_bytes) / 1024.0 / f,
          (double)(es.buffer_read_bytes - ep.buffer_read_bytes) / 1024.0 / f,
          (double)(es.ubo_unbounded - ep.ubo_unbounded) / f,
          (double)(es.index_read_bytes - ep.index_read_bytes) / 1024.0 / f,
          (double)(es.pass_zeroed - ep.pass_zeroed) / 1024.0 / f);
   /* P7: the completion thread's CPU work between passes */
   {
      static uint64_t last_n[MO_CPU_KINDS], last_us[MO_CPU_KINDS], last_bytes[MO_CPU_KINDS], last_synced, last_wc;
      static uint64_t last_gb, last_gp, last_why[3], last_fw, last_sr, last_sa;
      static uint64_t last_cl, last_cs, last_cc; /* G1: conversions as GPU passes, and their CPU fallbacks */
      uint64_t why[3], fw, sr, sa;
      uint64_t n[MO_CPU_KINDS], us[MO_CPU_KINDS], by[MO_CPU_KINDS], synced, wc, longest, gb, gp;
      char lw[96];
      pthread_mutex_lock(&mo_cpu.lock);
      for (unsigned k = 0; k < MO_CPU_KINDS; k++) {
         n[k] = mo_cpu.n[k] - last_n[k];
         us[k] = mo_cpu.us[k] - last_us[k];
         by[k] = mo_cpu.bytes[k] - last_bytes[k];
         last_n[k] = mo_cpu.n[k];
         last_us[k] = mo_cpu.us[k];
         last_bytes[k] = mo_cpu.bytes[k];
      }
      synced = mo_cpu.synced - last_synced;
      last_synced = mo_cpu.synced;
      wc = mo_cpu.wc_stores - last_wc;
      last_wc = mo_cpu.wc_stores;
      longest = mo_cpu.longest_us;
      gb = mo_cpu.gpu_blits - last_gb;
      gp = mo_cpu.gpu_passes - last_gp;
      last_gb = mo_cpu.gpu_blits;
      last_gp = mo_cpu.gpu_passes;
      const uint64_t now_why[3] = {mo_cpu.synced_blits, mo_cpu.synced_events, mo_cpu.synced_xr};
      for (unsigned k = 0; k < 3; k++) {
         why[k] = now_why[k] - last_why[k];
         last_why[k] = now_why[k];
      }
      sa = mo_cpu.signals_after - last_sa;
      last_sa = mo_cpu.signals_after;
      fw = mo_cpu.flow_wait_us - last_fw;
      sr = mo_cpu.synced_run_us - last_sr;
      last_fw = mo_cpu.flow_wait_us;
      last_sr = mo_cpu.synced_run_us;
      uint64_t cl, cs, cc;
      mm_conv_counts(&cl, &cs, &cc);
      const uint64_t dcl = cl - last_cl, dcs = cs - last_cs, dcc = cc - last_cc;
      last_cl = cl, last_cs = cs, last_cc = cc;
      snprintf(lw, sizeof(lw), "%s", longest ? mo_cpu.longest : "none");
      mo_cpu.longest_us = 0;
      pthread_mutex_unlock(&mo_cpu.lock);
      mm_log("mali-metal: cpu between passes (per frame): %s %.1f (%.2f ms, %.0f KiB), %s %.1f (%.2f ms, %.0f KiB read, "
             "%llu from write-combined memory), %s %.1f (%.2f ms, %.0f KiB); blits on the GPU %.1f (%.1f passes); "
             "synced command buffers %.1f (blits %.1f, events %.1f, XR/YCbCr stores %.1f; waited for the earlier ones "
             "%.2f ms, ran %.2f ms); signals after the passes, not synced %.1f; conversions as GPU passes %.1f in, "
             "%.1f out (CPU fallbacks %.1f); longest %.1f ms (%s)",
             mo_cpu_names[MO_CPU_LOAD], n[0] / f, us[0] / 1e3 / f, by[0] / 1024.0 / f, mo_cpu_names[MO_CPU_STORE],
             n[1] / f, us[1] / 1e3 / f, by[1] / 1024.0 / f, (unsigned long long)wc, mo_cpu_names[MO_CPU_BLIT], n[2] / f,
             us[2] / 1e3 / f, by[2] / 1024.0 / f, gb / f, gp / f, synced / f, why[0] / f, why[1] / f, why[2] / f,
             fw / 1e3 / f, sr / 1e3 / f, sa / f, dcl / f, dcs / f, dcc / f, longest / 1e3, lw);
   }
   /* MM_PASS_MERGE: what merged (or, count only, would have), and why the rest did not */
   if (__atomic_load_n(&mm_pass_merge, __ATOMIC_RELAXED) > 0) {
      static uint64_t last_c, last_m, last_px, last_not[MO_MERGE_WHYS_N];
      uint64_t c, m, px, no[MO_MERGE_WHYS_N];
      pthread_mutex_lock(&mo_cpu.lock);
      c = mo_cpu.merge_candidates - last_c;
      m = mo_cpu.merged - last_m;
      px = mo_cpu.merged_px - last_px;
      last_c = mo_cpu.merge_candidates;
      last_m = mo_cpu.merged;
      last_px = mo_cpu.merged_px;
      for (unsigned k = 0; k < MO_MERGE_WHYS_N; k++) {
         no[k] = mo_cpu.merge_not[k] - last_not[k];
         last_not[k] = mo_cpu.merge_not[k];
      }
      pthread_mutex_unlock(&mo_cpu.lock);
      char nots[400];
      size_t at = 0;
      for (unsigned k = 0; k < MO_MERGE_WHYS_N && at < sizeof(nots); k++)
         if (no[k])
            at += (size_t)snprintf(nots + at, sizeof(nots) - at, "%s%s %.1f", at ? ", " : "", mo_merge_why_names[k],
                                   no[k] / f);
      mm_log("mali-metal: pass merge %s (per frame): candidates %.1f, merged %.1f (%.2f Mpx of writeback and reload "
             "saved); not: %s",
             __atomic_load_n(&mm_pass_merge, __ATOMIC_RELAXED) == 2 ? "on" : "counted only", c / f, m / f,
             (double)px / 1e6 / f, at ? nots : "none");
   }
   /* P3: where the memory is, and whether any pass's memory changed under it */
   char kinds[400];
   size_t at = 0;
   uint64_t nb = 0, bytes = 0;
   for (unsigned k = 0; k < MM_BO_KINDS; k++) {
      nb += cur.live_bos[k];
      bytes += cur.live_bytes[k];
      if (cur.live_bos[k] && at < sizeof(kinds))
         at += (size_t)snprintf(kinds + at, sizeof(kinds) - at, "%s%s %llu (%.1f MiB)", at ? ", " : "",
                                mm_bo_kind_names[k], (unsigned long long)cur.live_bos[k],
                                (double)cur.live_bytes[k] / 1048576.0);
   }
   if (!at)
      kinds[0] = 0;
   struct mm_bo_cache_stats pc = {0}, rc = {0};
   mm_device_bo_cache_stats(d->dev, &pc);
   mm_objects_res_cache_stats(d, &rc);
   uint64_t owned = 0, put = 0, before = 0, queued = 0;
   mm_device_bo_cache_refusals(d->dev, &owned, &put);
   mm_objects_pass_changes(&before, &queued);
   uint64_t t_idle = 0, t_pressure = 0, t_bytes = 0;
   mm_objects_trim_stats(d, &t_idle, &t_pressure, &t_bytes);
   mm_log("mali-metal: memory: %llu buffers (%.1f MiB): %s; pass cache %u (%.1f MiB), resource cache %u (%.1f MiB); "
          "trims: idle %llu, pressure %llu (%.1f MiB); refused: owned twice %llu, put twice %llu; pass memory changed: "
          "before the submit %llu, while queued %llu",
          (unsigned long long)nb, (double)bytes / 1048576.0, kinds, pc.count, (double)pc.bytes / 1048576.0, rc.count,
          (double)rc.bytes / 1048576.0, (unsigned long long)t_idle, (unsigned long long)t_pressure,
          (double)t_bytes / 1048576.0, (unsigned long long)owned, (unsigned long long)put, (unsigned long long)before,
          (unsigned long long)queued);
   char heap_line[256];
   if (mm_device_heap_line(d->dev, heap_line, sizeof(heap_line)))
      mm_log("%s", heap_line);
   /* P4: why the imported memory synced this interval was synced */
   uint64_t why[MM_SYNC_WHYS], last[MM_SYNC_WHYS], max;
   unsigned max_k;
   pthread_mutex_lock(&d->imports_lock);
   memcpy(why, d->sync_why, sizeof(why));
   memcpy(last, d->sync_why_last, sizeof(last));
   memcpy(d->sync_why_last, d->sync_why, sizeof(why));
   max = d->sync_why_max;
   max_k = d->sync_why_max_k;
   const struct mm_range max_use = d->sync_why_max_use;
   d->sync_why_max = 0;
   pthread_mutex_unlock(&d->imports_lock);
   char wl[600];
   size_t wa = 0;
   for (unsigned k = 0; k < MM_SYNC_WHYS && wa < sizeof(wl); k++)
      wa += (size_t)snprintf(wl + wa, sizeof(wl) - wa, "%s%s %.1f", k == 0 ? "before the submit: " : k == MM_SYNC_AFTER_ALL ? "; after the wait: " : ", ",
                             mm_sync_why_names[k], (double)(why[k] - last[k]) / 1024.0 / f);
   /* P8: and which binding gave it most of those bytes (a range is named for the largest single use merged in it) */
   char mu[160] = "";
   if (max && max_use.big)
      snprintf(mu, sizeof(mu), "; most of it (%.1f KiB) in a range named for %s %u (%.1f KiB from that use)",
               (double)max_use.size / 1024.0, max_use.kind < MM_USE_KINDS ? mm_use_kind_names[max_use.kind] : "?",
               max_use.slot, (double)max_use.big / 1024.0);
   mm_log("mali-metal: sync why (KiB/f): %s; largest one buffer %.1f KiB (%s%s)", wl, (double)max / 1024.0,
          max ? mm_sync_why_names[max_k] : "none", mu);
   /* P10b: where each frame's time went (command buffers with passes), and the longest gaps between their commits */
   struct mm_frame_timing ft;
   mm_objects_frame_timing(d, &ft, true);
   if (ft.n) {
      char tl[900];
      size_t ta = 0;
      for (unsigned k = 0; k < MM_FT_PHASES && ta < sizeof(tl); k++)
         ta += (size_t)snprintf(tl + ta, sizeof(tl) - ta, "%s%s %.1f/%.1f/%.1f",
                                k == 0 ? "" : k == MM_FT_CREATE ? "; its thread's driver calls: " : ", ", mm_ft_names[k],
                                ft.p50[k], ft.p95[k], ft.max[k]);
      mm_log("mali-metal: frame timing (ms, p50/p95/max of %u command buffers with passes, passes each p50 %u max %u, "
             "two SUBMITs a pass): %s; commits apart in refreshes: under 0.5 %u, 1 %u, 2 %u, 3+ %u",
             ft.n, ft.passes_p50, ft.passes_max, tl, ft.vsyncs[0], ft.vsyncs[1], ft.vsyncs[2], ft.vsyncs[3]);
      char sl[900];
      size_t sa = 0;
      for (unsigned i = 0; i < ft.nslow && sa < sizeof(sl); i++) {
         const struct mm_frame_record *r = &ft.slow[i];
         sa += (size_t)snprintf(sl + sa, sizeof(sl) - sa,
                                "%s%.1f since the last commit: %u passes, new to commit %.1f (creates %u in %.1f, imports %u in "
                                "%.1f, compiles %u in %.1f), queued %.1f, cache sync %.1f, submits %.1f, scheduled to done "
                                "%.1f, waitUntilScheduled %.1f",
                                i ? "; " : "", r->ms[MM_FT_INTERVAL], r->passes, r->ms[MM_FT_ENCODE], r->creates,
                                r->ms[MM_FT_CREATE], r->imports, r->ms[MM_FT_IMPORT], r->compiles, r->ms[MM_FT_COMPILE],
                                r->ms[MM_FT_QUEUED], r->ms[MM_FT_SYNC], r->ms[MM_FT_SUBMIT], r->ms[MM_FT_GPU],
                                r->ms[MM_FT_WAIT]);
      }
      if (ft.nslow)
         mm_log("mali-metal: slowest gaps (ms): %s", sl);
   }
}

const char *const mm_sync_why_names[MM_SYNC_WHYS] = {
   [MM_SYNC_BEFORE_ALL] = "everything",
   [MM_SYNC_BEFORE_PLAIN] = "plain buffers",
   [MM_SYNC_BEFORE_EXPOSED] = "CPU-reachable IOSurfaces",
   [MM_SYNC_BEFORE_SMALL] = "IOSurfaces under 1 MiB",
   [MM_SYNC_BEFORE_DIRTY] = "IOSurfaces the CPU wrote",
   [MM_SYNC_AFTER_ALL] = "everything",
   [MM_SYNC_AFTER_PLAIN] = "plain buffers",
   [MM_SYNC_AFTER_EXPOSED] = "CPU-reachable IOSurfaces",
   [MM_SYNC_AFTER_FIRST_WRITES] = "IOSurfaces' first writes",
};

void
mm_objects_sync_why(NmbDevice *d, uint64_t out[MM_SYNC_WHYS])
{
   pthread_mutex_lock(&d->imports_lock);
   memcpy(out, d->sync_why, sizeof(d->sync_why));
   pthread_mutex_unlock(&d->imports_lock);
}

/* P4: `bytes` of buffer b maintained for reason k (imports_lock held) */
static void
mo_sync_why_add(NmbDevice *d, unsigned k, uint64_t bytes, const struct mm_range *use)
{
   if (mm_cache_mutation & 8)
      k = k >= MM_SYNC_AFTER_ALL ? MM_SYNC_AFTER_ALL : MM_SYNC_BEFORE_ALL;
   d->sync_why[k] += bytes;
   if (bytes > d->sync_why_max) {
      d->sync_why_max = bytes;
      d->sync_why_max_k = k;
      d->sync_why_max_use = use ? *use : (struct mm_range){0};
   }
}

void
mm_objects_sync_largest(NmbDevice *d, uint64_t *bytes, struct mm_range *use, bool reset)
{
   pthread_mutex_lock(&d->imports_lock);
   *bytes = d->sync_why_max;
   *use = d->sync_why_max_use;
   if (reset) {
      d->sync_why_max = 0;
      d->sync_why_max_use = (struct mm_range){0};
   }
   pthread_mutex_unlock(&d->imports_lock);
}

void
mm_objects_perf_report(NmbDevice *d)
{
   mo_perf_tick(d, true, false);
}

void
mm_objects_draw_stats(NmbDevice *d, struct mm_draw_stats *out)
{
   memset(out, 0, sizeof(*out));
   if (d)
      mm_device_draw_stats(d->dev, out);
}

void
mm_objects_encoder_stats(struct NmbEncoder *e, struct mm_pass_stats *out)
{
   memset(out, 0, sizeof(*out));
   if (e && e->pass)
      mm_pass_get_stats(e->pass, out);
}

struct mm_gpu *
mm_objects_gpu(struct NmbDevice *d)
{
   return d ? d->gpu : NULL;
}

static void mo_gpu_blit_destroy(NmbDevice *d);

static void
mo_device_destroy(NmbDevice *d)
{
   mo_trim_stop(d);
   mo_gpu_blit_destroy(d);
   mmd_texture_release(d->null_texture);
   mmd_texture_release(d->null_texture_3d);
   mmd_texture_release(d->null_texture_cube);
   mo_conv_dev_destroy(d);
   mo_res_cache_finish(d);
   mm_device_destroy(d->dev);
   mo_gpu_close(d);
   pthread_mutex_destroy(&d->stats_lock);
   pthread_mutex_destroy(&d->imports_lock);
   pthread_mutex_destroy(&d->life_lock);
   pthread_mutex_destroy(&d->trim_lock);
   pthread_cond_destroy(&d->trim_cond);
   free(d->ft);
   free(d);
}

void
mmd_device_release(NmbDevice *d)
{
   if (!d)
      return;
   pthread_mutex_lock(&d->life_lock);
   const bool later = d->live_queues > 0;
   d->release_pending = later;
   pthread_mutex_unlock(&d->life_lock);
   if (!later)
      mo_device_destroy(d);
}

/* A queue of the device is gone: a device released before it goes now. */
static void
mo_device_queue_gone(NmbDevice *d)
{
   pthread_mutex_lock(&d->life_lock);
   const bool last = --d->live_queues == 0 && d->release_pending;
   pthread_mutex_unlock(&d->life_lock);
   if (last)
      mo_device_destroy(d);
}

size_t
mmd_device_name(const NmbDevice *d, char *out, size_t size)
{
#if PAN_ARCH >= 9
   static const char name[] = "Mali-G77 MP11 (mali-metal)";
#else
   static const char name[] = "Mali-G72 MP18 (mali-metal)";
#endif
   (void)d;
   if (out && size) {
      strncpy(out, name, size - 1);
      out[size - 1] = 0;
   }
   return sizeof(name) - 1;
}

uint64_t
mmd_device_max_buffer_length(const NmbDevice *d)
{
   (void)d;
   return 256ull << 20; /* what one GPU address range below 4 GB gives a buffer here */
}

static uint32_t
mo_bytes_per_pixel(uint64_t format)
{
   struct mmt_pixel_format_info fi;
   /* the formats mm_pipe_format() takes: uncompressed, one plane, colour, not held as RGBA16F; and with MM_DEPTH=1
    * the one-plane depth and stencil formats (mm_zs_format_kind: Depth16Unorm, Depth32Float, Stencil8) */
   if (format > UINT32_MAX || !mmt_pixel_format((uint32_t)format, &fi) || !fi.supported || fi.block_w != 1 ||
       fi.block_h != 1 || fi.planes != 1 || fi.held_as_rgba16f)
      return 0;
   if (fi.depth_stencil && !(mm_switch_depth() && mm_zs_format_kind(format)))
      return 0;
   return fi.bytes_per_block;
}

/* A texture format's texel block (N11): 1x1 and its bytes for mo_bytes_per_pixel's formats; for a compressed one the
 * encoder samples (mm_texture_pipe_format: 2D ASTC -- Core Animation's snapshots are ASTC 4x4, format 204), its block
 * footprint and bytes (mali-metal/tables' block_w, block_h, bytes_per_block). 0 for any other format. Rows of a
 * compressed texture's memory, and of the CPU's and a buffer's bytes for it, are rows of blocks. */
static uint32_t
mo_block(uint64_t format, uint32_t *bw, uint32_t *bh)
{
   *bw = *bh = 1;
   const uint32_t bpp = mo_bytes_per_pixel(format);
   struct mmt_pixel_format_info fi;
   if (bpp || !mm_image_compressed_format(format) || !mmt_pixel_format((uint32_t)format, &fi))
      return bpp;
   *bw = fi.block_w;
   *bh = fi.block_h;
   return fi.bytes_per_block;
}

static bool
mo_compressed(uint64_t format)
{
   uint32_t bw, bh;
   return mo_block(format, &bw, &bh) && (bw > 1 || bh > 1);
}

/* A region [x, x + w) x [y, y + h) of a level lw x lh of a texture of format: in whole blocks, but where it reaches the
 * level's right or bottom edge (Metal's rule for compressed regions). Refused by name otherwise. */
static bool
mo_block_region(const char *call, uint64_t format, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t lw,
                uint32_t lh)
{
   uint32_t bw, bh;
   mo_block(format, &bw, &bh);
   if (x % bw || y % bh || (w % bw && x + w != lw) || (h % bh && y + h != lh)) {
      MO_REFUSE(call, "mali-metal: not supported: a region at %llu,%llu of %llux%llu in a level %ux%u of format %llu, "
                "whose blocks are %ux%u (N11: whole blocks, or to the level's edge)", (unsigned long long)x,
                (unsigned long long)y, (unsigned long long)w, (unsigned long long)h, lw, lh,
                (unsigned long long)format, bw, bh);
      return false;
   }
   return true;
}

/* The row pitch of a one-level texture in the driver's memory: its rows of texel blocks at Bifrost's linear row
 * alignment (64 bytes; Mesa's for ASTC on v6 is 16) */
static uint64_t
mo_row_pitch(uint64_t format, uint64_t width)
{
   uint32_t bw, bh;
   const uint32_t bb = mo_block(format, &bw, &bh);
   if (!bb || width == 0 || width > 8192) {
      MMD_REFUSE("mali-metal: not supported: linear rows of format %llu", (unsigned long long)format);
      return 0;
   }
   return ((width + bw - 1) / bw * bb + 63) & ~63ull;
}

/* The formats mali-metal holds in another (mali-metal/tables' held_as_rgba16f): the extended-range BGRA10_XR, BGR10_XR
 * and RGB10A8_2P_XR10 families (550-555), which no Mali-G72 format has, held as RGBA16Float in the driver's own
 * memory and as a pipeline's colour format -- what the frontend's SWEET_MTL2_DEXR does to 552-555 before a back end
 * sees them, where metal2vulkan (which holds them raw) accepts all six. A held texture keeps its Metal format in its
 * descriptor; its bytes are RGBA16Float's, not Metal's, so the CPU's access and buffer blits of it refuse by name. */
static uint64_t
mo_held_format(uint64_t format)
{
   struct mmt_pixel_format_info fi = {0};
   if (format > UINT32_MAX)
      return format;
   if (mo_ycc_format(format, NULL))
      return 115; /* a two-plane YCbCr texture's shadow (N13: src/ycbcr.h) */
   if (format >= 576 && format <= 579)
      return 115; /* R10Unorm_X6 / RG10Unorm_X12 (N13): a 10-bit code in a 16-bit word's top bits, no G72 format */
   mmt_pixel_format((uint32_t)format, &fi);
   return fi.held_as_rgba16f ? 115 /* MTLPixelFormatRGBA16Float */ : format;
}

/* A pipeline's colour format as mali-metal renders it: what the bridge makes a pipeline for, mali-metal makes one for
 * (Core Animation builds pipelines for formats ahead of any texture of them: N8.2's 550). A held format renders as its
 * texture is held (mo_held_format); the two-plane YCbCr formats (Metal's 500-620, every one the bridge has a pipeline
 * for) as RGBA16Float, the frontend's converted colour (a YCbCr texture is held in an RGBA16Float shadow, N13, so a pass
 * renders into that and the store converts it back into the planes); the bfloat formats as the float32 ones that hold every bfloat value exactly; RGBX8Snorm
 * as RGBA8Snorm, the 8-bit snorm target v6 has; R10Unorm_PACKED / RG10Unorm_PACKED (588/589) as R16Unorm / RG16Unorm:
 * FigMetalTransfer pre-compiles plane-transfer pipelines in them and only needs the pipeline state to exist (a texture
 * of either stays refused by name, so no pass renders into one). */
static bool
mo_two_plane_ycbcr(uint64_t format)
{
   static const uint16_t first[] = {500, 502, 505, 520, 525, 540, 564, 580, 591, 608, 615};
   static const uint16_t last[] = {500, 503, 510, 523, 530, 548, 575, 585, 602, 613, 620};
   for (unsigned i = 0; i < sizeof(first) / sizeof(first[0]); i++)
      if (format >= first[i] && format <= last[i])
         return format != 521 && format != 524; /* the one-plane 4:2:2 and 4:4:4 between them */
   return false;
}

static uint64_t
mo_pipeline_format(uint64_t format)
{
   if (mo_two_plane_ycbcr(format))
      return 115; /* MTLPixelFormatRGBA16Float */
   switch (format) {
   case 26: return 55;   /* R16Bfloat: R32Float */
   case 66: return 105;  /* RG16Bfloat: RG32Float */
   case 116: return 125; /* RGBA16Bfloat: RGBA32Float */
   case 302: return 72;  /* RGBX8Snorm: RGBA8Snorm */
   case 588: return 20;  /* R10Unorm_PACKED: R16Unorm (FigMetalTransfer's plane-transfer pipelines; no texture of it) */
   case 589: return 60;  /* RG10Unorm_PACKED: RG16Unorm (the same) */
   default: return mo_held_format(format);
   }
}

/* The format of a texture's memory: its own, or the one it is held in */
static uint64_t
mo_texture_format(const NmbTexture *t)
{
   return mo_held_format(t->desc.format);
}

static bool
mo_texture_held(const NmbTexture *t, const char *call, const char *what)
{
   if (mo_texture_format(t) == t->desc.format)
      return false;
   MO_REFUSE(call, "mali-metal: not supported: %s a texture of format %llu, held as RGBA16Float (its bytes are not "
             "Metal's)", what, (unsigned long long)t->desc.format);
   return true;
}

uint64_t
mmd_device_linear_bytes_per_row(const NmbDevice *d, uint64_t format, uint64_t width)
{
   (void)d;
   const uint32_t bpp = mo_bytes_per_pixel(format);
   if (!bpp || width == 0 || width > 8192) {
      MMD_REFUSE("mali-metal: not supported: linear rows of format %llu", (unsigned long long)format);
      return 0;
   }
   return (width * bpp + 63) & ~63ull; /* Bifrost's linear row alignment */
}

/* ---- device queries ------------------------------------------------------------------------------------------ */

/* What this driver can say about itself, by Metal selector (nmb_device_answer_selector / nmb_device_answer). The
 * frontend installs every selector listed here as a method of its device class at device open, so a refusal here
 * is a refusal of every process at its first frame: the list is the bridge's (Apple's private counts and flags the
 * frontend asks for, and the public queries), and each value is what mali-metal on this G72 does -- not what an
 * Apple GPU does, and not what metal2vulkan answers where the two differ. Where the answer is about the frontend
 * rather than the back end (the frontend implements it the same way over either), it is the frontend's. */
enum { MO_COUNT = 0, MO_FLAG = 1, MO_COUNT_ARG = 2, MO_FLAG_ARG = 3 };
#define MO_LINEAR_ALIGN 64 /* a texture's base and rows over a buffer or a surface: what the driver's own use */
#define MO_MAX_TEXTURE_SIDE 16384
#define MO_THREADS_PER_GROUP 256 /* compute: Bifrost runs 256 threads a workgroup at any register count */
static const struct {
   const char *selector;
   uint32_t kind;
   uint64_t value;
} mo_answers[] = {
   /* Apple's private counts */
   {"gpuCoreCount", MO_COUNT, 18}, /* MP18 */
   {"maxVertexAmplificationCount", MO_COUNT, 1},
   {"deviceLinearTextureAlignmentBytes", MO_COUNT, MO_LINEAR_ALIGN},
   {"linearTextureAlignmentBytes", MO_COUNT, MO_LINEAR_ALIGN},
   {"iosurfaceTextureAlignmentBytes", MO_COUNT, MO_LINEAR_ALIGN},
   {"iosurfaceReadOnlyTextureAlignmentBytes", MO_COUNT, MO_LINEAR_ALIGN},
   {"maxVertexBuffers", MO_COUNT, MM_MAX_BUFFERS},
   {"maxFragmentBuffers", MO_COUNT, MM_MAX_BUFFERS},
   {"maxComputeBuffers", MO_COUNT, MM_MAX_BUFFERS},
   {"maxTileBuffers", MO_COUNT, 0}, /* no tile shaders */
   {"maxVertexTextures", MO_COUNT, MM_MAX_TEXTURES},
   {"maxFragmentTextures", MO_COUNT, MM_MAX_TEXTURES},
   {"maxComputeTextures", MO_COUNT, MM_MAX_TEXTURES},
   {"maxTileTextures", MO_COUNT, 0},
   {"maxVertexSamplers", MO_COUNT, MM_MAX_TEXTURES},
   {"maxFragmentSamplers", MO_COUNT, MM_MAX_TEXTURES},
   {"maxComputeSamplers", MO_COUNT, MM_MAX_TEXTURES},
   {"maxTileSamplers", MO_COUNT, 0},
   {"maxComputeThreadgroupMemory", MO_COUNT, 32768}, /* Bifrost's shared memory, as PanVK's maxComputeSharedMemorySize */
   {"maxComputeThreadgroupMemoryAlignmentBytes", MO_COUNT, 16},
   {"maxRasterizationRateLayerCount", MO_COUNT, 0},
   {"maxTextureWidth2D", MO_COUNT, MO_MAX_TEXTURE_SIDE},
   {"maxTextureHeight2D", MO_COUNT, MO_MAX_TEXTURE_SIDE},
   {"maxTextureLayers", MO_COUNT, 1}, /* 2D textures of one slice */
   {"maxTotalComputeThreadsPerThreadgroup", MO_COUNT, MO_THREADS_PER_GROUP},
   {"maxViewportCount", MO_COUNT, 1},
   /* Apple's private flags */
   {"isFramebufferReadSupported", MO_FLAG, 1}, /* [[color(n)]]: Bifrost's tile reads */
   {"isLargeMRTSupported", MO_FLAG, 0},
   {"isRGB10A2GammaSupported", MO_FLAG, 0},
   {"supportsBufferWithAddressRanges", MO_FLAG, 0},
   {"supportsBufferWithIOSurface", MO_FLAG, 0},
   {"supportsCommandBufferJump", MO_FLAG, 0},
   {"supportsComputeCompressedTextureWrite", MO_FLAG, 0},
   {"supportsConditionalLoadStore", MO_FLAG, 0},
   {"supportsDynamicAttributeStride", MO_FLAG, 0},
   {"supportsExtendedXR10Formats", MO_FLAG, 0},
   {"supportsFloat16BCubicFiltering", MO_FLAG, 0},
   {"supportsHeapWithAddressRanges", MO_FLAG, 0},
   {"supportsImageBlocks", MO_FLAG, 0},
   {"supportsMemoryOrderAtomics", MO_FLAG, 0},
   {"supportsNativeHardwareFP16", MO_FLAG, 1}, /* Bifrost's 16-bit ALU, which the compiler uses for half */
   {"supportsNonSquareTileShaders", MO_FLAG, 0},
   {"supportsProgrammableSamplePositions", MO_FLAG, 0},
   {"supportsResourceDetachBacking", MO_FLAG, 0},
   {"supportsSharedTextureHandles", MO_FLAG, 0},
   {"supportsSIMDReduction", MO_FLAG, 0},
   {"supportsSIMDShuffleAndFill", MO_FLAG, 0},
   {"supportsTexture2DMultisampleArray", MO_FLAG, 0},
   {"supportsTileShaders", MO_FLAG, 0},
   /* the public queries */
   {"maxThreadgroupMemoryLength", MO_COUNT, 32768},
   {"argumentBuffersSupport", MO_COUNT, 0}, /* MTLArgumentBuffersTier1 */
   {"readWriteTextureSupport", MO_COUNT, 0}, /* MTLReadWriteTextureTierNone */
   {"maxColorAttachments", MO_COUNT, MM_MAX_COLORS},
   {"minConstantBufferAlignmentBytes", MO_COUNT, 4}, /* any offset: a misaligned one is copied into the pass */
   {"deviceLinearReadOnlyTextureAlignmentBytes", MO_COUNT, MO_LINEAR_ALIGN},
   {"areRasterOrderGroupsSupported", MO_FLAG, 0},
   {"supportsRasterOrderGroups", MO_FLAG, 0},
   {"isDepth24Stencil8PixelFormatSupported", MO_FLAG, 0},
   {"areProgrammableSamplePositionsSupported", MO_FLAG, 0},
   {"supports32BitFloatFiltering", MO_FLAG, 0},
   {"supportsMemorylessRenderTargets", MO_FLAG, 1},
   {"supportsSamplerReductionMode", MO_FLAG, 0},
   {"supportsYCBCRFormats12", MO_FLAG, 0},
   {"supportsYCBCRPackedFormats12", MO_FLAG, 0},
   {"supportsSIMDGroup", MO_FLAG, 0},
   {"minimumLinearTextureAlignmentForPixelFormat:", MO_COUNT_ARG, 0},
   {"supportsTextureSampleCount:", MO_FLAG_ARG, 0},
   {"supportsVertexAmplificationCount:", MO_FLAG_ARG, 0},
   {"supportsRasterizationRateMapWithLayerCount:", MO_FLAG_ARG, 0},
   {"supportsFamily:", MO_FLAG_ARG, 0},
   {"supportsPrimitiveType:", MO_FLAG_ARG, 0},
   {"supportsTextureWriteRoundingMode:", MO_FLAG_ARG, 0},
};

/* The GPU families supportsFamily: answers true: the target hardware's (iPad7,1's Apple3 and the families below it),
 * as over the bridge. The OS was built against them and takes its only working path through them (Core Image's
 * Metal context needs Apple2; QuartzCore splits a frame into command buffers of 128 draws where Apple3 is false).
 * Each row of those families this driver does not meet stays a refusal by name where it is used, and
 * nmb_device_family_waivers lists them. */
static const struct {
   int64_t raw;
   const char *name;
} mo_families[] = {
   {1001, "Apple1"}, {1002, "Apple2"}, {1003, "Apple3"}, {3001, "Common1"}, {3002, "Common2"},
};
#define MO_WAIVED_DEPTH "depth and stencil attachments; "
#define MO_WAIVED_DEPTH_ON \
   "depth clamp and a function-less depth pipeline (MM_DEPTH=1: Depth16Unorm, Depth32Float, Stencil8 and " \
   "Depth32Float_Stencil8 attachments are on); "
static const char mo_waived_rest[] =
   "MSAA targets and resolve; texture arrays and cube textures (3D: sampled and blitted, "
   "not rendered into); compressed formats (PVRTC, ETC2, ASTC); kernel texture writes, SIMD-group functions; occlusion "
   "queries; visibility results; YCbCr planes";

const char *
mmd_device_answer_selector(size_t index, uint32_t *kind)
{
   if (index >= sizeof(mo_answers) / sizeof(mo_answers[0]))
      return NULL;
   if (kind)
      *kind = mo_answers[index].kind;
   return mo_answers[index].selector;
}

bool
mmd_device_answer(const NmbDevice *d, const char *selector, uint64_t arg, uint64_t *out)
{
   (void)d;
   if (!selector || !out) {
      MMD_REFUSE("mali-metal: a device query without a selector or an answer");
      return false;
   }
   unsigned i = 0;
   const unsigned n = sizeof(mo_answers) / sizeof(mo_answers[0]);
   while (i < n && strcmp(mo_answers[i].selector, selector) != 0)
      i++;
   if (i == n) {
      /* not "not supported": the frontend asks only what the list above names; anything else is its mistake */
      MMD_REFUSE("mali-metal: %s is not a device query of mali-metal", selector);
      return false;
   }
   uint64_t v = mo_answers[i].value;
   if (!strcmp(selector, "minimumLinearTextureAlignmentForPixelFormat:")) {
      if (!mo_bytes_per_pixel(arg)) {
         MMD_REFUSE("mali-metal: no linear texture of pixel format %llu", (unsigned long long)arg);
         return false;
      }
      v = MO_LINEAR_ALIGN;
   } else if (!strcmp(selector, "supportsTextureSampleCount:")) {
      /* MM_MSAA=1 draws 4 samples a pixel (encoder.c); without this answer no client asks for them, and the frontend's
       * SWEET_MTL2_MSAA2 (2 made with 4, MercuryPosterExtension's poster) cannot see 4 here */
      v = arg == 1 || (arg == 4 && mm_switch_msaa());
   } else if (!strcmp(selector, "supportsVertexAmplificationCount:")) {
      v = arg == 1;
   } else if (!strcmp(selector, "supportsRasterizationRateMapWithLayerCount:")) {
      v = 0;
   } else if (!strcmp(selector, "supportsFamily:")) {
      v = 0;
      for (unsigned f = 0; f < sizeof(mo_families) / sizeof(mo_families[0]); f++)
         v |= mo_families[f].raw == (int64_t)arg;
   } else if (!strcmp(selector, "supportsPrimitiveType:")) {
      uint32_t mode;
      v = arg <= UINT32_MAX && mmt_draw_mode((uint32_t)arg, &mode); /* points, lines, strips, triangles */
   } else if (!strcmp(selector, "supportsTextureWriteRoundingMode:")) {
      v = arg == 0; /* MTLTextureWriteRoundingModeNative */
   }
   *out = v;
   return true;
}

size_t
mmd_device_vendor_name(const NmbDevice *d, char *out, size_t size)
{
   (void)d;
   static const char name[] = "ARM";
   if (out && size) {
      strncpy(out, name, size - 1);
      out[size - 1] = 0;
   }
   return sizeof(name) - 1;
}

/* The rows of the target families (mo_families) this driver does not meet, one family per line. */
size_t
mmd_device_family_waivers(const NmbDevice *d, char *out, size_t size)
{
   (void)d;
   char text[2048];
   size_t len = 0;
   for (unsigned f = 0; f < sizeof(mo_families) / sizeof(mo_families[0]) && len < sizeof(text); f++)
      len += (size_t)snprintf(text + len, sizeof(text) - len, "%s: %s%s\n", mo_families[f].name,
                              mm_switch_depth() ? MO_WAIVED_DEPTH_ON : MO_WAIVED_DEPTH, mo_waived_rest);
   if (len >= sizeof(text))
      len = sizeof(text) - 1;
   if (out && size) {
      const size_t k = len < size - 1 ? len : size - 1;
      memcpy(out, text, k);
      out[k] = 0;
   }
   return len;
}

bool
mmd_device_max_threads_per_threadgroup(const NmbDevice *d, uint64_t out[3])
{
   (void)d;
   if (!out) {
      MMD_REFUSE("mali-metal: maxThreadsPerThreadgroup without an answer");
      return false;
   }
   out[0] = out[1] = out[2] = MO_THREADS_PER_GROUP;
   return true;
}

/* A render or compute pipeline made (or not) since t0, for nmb_device_work_stats. */
static void
mo_count_pipeline(NmbDevice *d, double t0, bool made)
{
   const uint64_t us = (uint64_t)((mo_now() - t0) * 1e6);
   mo_tls_costs.compile += (double)us / 1e3;
   mo_tls_costs.compiles++;
   pthread_mutex_lock(&d->stats_lock);
   d->pipelines++;
   d->pipeline_us += us;
   if (us > d->pipeline_max_us)
      d->pipeline_max_us = us;
   d->pipelines_failed += !made;
   pthread_mutex_unlock(&d->stats_lock);
}

/* The bridge's ten words: pipeline makings (count, total us, longest us, waited us, failed), runtime messages (info,
 * warning+: mali-metal keeps none), shader cache hits / misses (AIR compiles) / writes. */
bool
mmd_device_work_stats(const NmbDevice *d, uint64_t out[10])
{
   if (!d || !out) {
      MMD_REFUSE("mali-metal: work stats of no device");
      return false;
   }
   unsigned compiled = 0, hits = 0, stores = 0;
   mm_device_shader_stats(d->dev, &compiled, &hits, &stores);
   pthread_mutex_lock((pthread_mutex_t *)&d->stats_lock);
   out[0] = d->pipelines;
   out[1] = d->pipeline_us;
   out[2] = d->pipeline_max_us;
   out[3] = 0; /* pipelines are made on the caller's thread: nobody waits for another's */
   out[4] = d->pipelines_failed;
   pthread_mutex_unlock((pthread_mutex_t *)&d->stats_lock);
   out[5] = out[6] = 0;
   out[7] = hits;
   out[8] = compiled;
   out[9] = stores;
   return true;
}

bool
mmd_device_shader_cache_stats(const NmbDevice *d, struct NmbShaderCacheStats *out)
{
   if (!d || !out) {
      MMD_REFUSE("mali-metal: shader cache stats of no device");
      return false;
   }
   unsigned compiled = 0, hits = 0, stores = 0;
   mm_device_shader_stats(d->dev, &compiled, &hits, &stores);
   memset(out, 0, sizeof(*out));
   out->hits = hits;
   out->misses = compiled;
   out->writes = stores;
   return true;
}

size_t
mmd_device_work_counts_text(const NmbDevice *d, char *out, size_t size)
{
   uint64_t w[10];
   if (!mmd_device_work_stats(d, w))
      return 0;
   char text[160];
   const int n = snprintf(text, sizeof(text), "mali-metal pipelines %llu (%llu failed), shader compiles %llu, cache hits "
                          "%llu, stores %llu", (unsigned long long)w[0], (unsigned long long)w[4],
                          (unsigned long long)w[8], (unsigned long long)w[7], (unsigned long long)w[9]);
   if (out && size) {
      strncpy(out, text, size - 1);
      out[size - 1] = 0;
   }
   return n > 0 ? (size_t)n : 0;
}

/* mali-metal keeps no runtime messages: its refusals reach the frontend's hook, its errors nmb_last_error. */
size_t
mmd_last_warning(char *out, size_t size)
{
   if (out && size)
      out[0] = 0;
   return 0;
}

size_t
mmd_take_message(char *out, size_t size)
{
   if (out && size)
      out[0] = 0;
   return 0;
}

/* ---- buffers ----------------------------------------------------------------------------------------------- */

NmbBuffer *
mmd_buffer_new(NmbDevice *d, uint64_t length, uint64_t options, const void *bytes)
{
   (void)options; /* every buffer is shared CPU/GPU memory on this SoC */
   if (length == 0 || length > mmd_device_max_buffer_length(d)) {
      MMD_REFUSE("mali-metal: a buffer of %llu bytes", (unsigned long long)length);
      return NULL;
   }
   NmbBuffer *b = calloc(1, sizeof(*b));
   if (!b) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   if (!mo_bo_take(d, length, bytes == NULL, "mmd-buffer", &b->bo, NULL)) {
      free(b);
      return NULL;
   }
   b->device = d;
   b->length = length;
   if (bytes)
      memcpy(b->bo.cpu, bytes, length);
   mm_write_barrier(); /* P8: the copy (or the zeroing) out to the GPU before another thread commits a pass that reads it */
   return b;
}

/* The caller's memory; or, when SURFACE is an IOSurface's ID and the backend knows what that is, that surface's */
static NmbBuffer *
mo_buffer_import(NmbDevice *d, uint32_t surface, void *surface_base, void *pointer, uint64_t length)
{
   if (!d->gpu->ops->bo_import) {
      MMD_REFUSE("mali-metal: not supported: caller memory on this GPU backend");
      return NULL;
   }
   NmbBuffer *b = calloc(1, sizeof(*b));
   if (!b) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   const double t0 = mo_now();
   const bool as_surface = surface && d->gpu->ops->bo_surface &&
                           d->gpu->ops->bo_surface(d->gpu->impl, surface, surface_base, pointer, length, "mmd-surface", &b->bo);
   const bool imported = as_surface || d->gpu->ops->bo_import(d->gpu->impl, pointer, length, "mmd-buffer-no-copy", &b->bo);
   mo_tls_costs.import += (mo_now() - t0) * 1e3;
   mo_tls_costs.imports++;
   if (!imported) {
      free(b);
      return NULL;
   }
   b->device = d;
   b->length = length;
   b->cpu_dirty = true;
   pthread_mutex_lock(&d->imports_lock);
   b->imp_next = d->imports_head;
   if (d->imports_head)
      d->imports_head->imp_prev = b;
   d->imports_head = b;
   pthread_mutex_unlock(&d->imports_lock);
   return b;
}

NmbBuffer *
mmd_buffer_new_no_copy(NmbDevice *d, void *pointer, uint64_t length, uint64_t options)
{
   (void)options;
   return mo_buffer_import(d, 0, NULL, pointer, length);
}

NmbBuffer *
mmd_buffer_new_surface(NmbDevice *d, uint32_t surface, void *surface_base, void *pointer, uint64_t length)
{
   return mo_buffer_import(d, surface, surface_base, pointer, length);
}

bool
mmd_device_kernel_surfaces(const NmbDevice *d)
{
   return d->gpu->ops->bo_surface != NULL;
}

void
mmd_buffer_release(NmbBuffer *b)
{
   if (!b)
      return;
   NmbDevice *d = b->device;
   if (b->bo.imported && d) {
      pthread_mutex_lock(&d->imports_lock);
      if (b->imp_prev)
         b->imp_prev->imp_next = b->imp_next;
      else if (d->imports_head == b)
         d->imports_head = b->imp_next;
      if (b->imp_next)
         b->imp_next->imp_prev = b->imp_prev;
      b->imp_prev = b->imp_next = NULL;
      pthread_mutex_unlock(&d->imports_lock);
   }
   mo_heap_drop(&b->heap);
   mo_bo_put(d, &b->bo);
   free(b);
}

void *
mmd_buffer_contents(const NmbBuffer *b)
{
   NmbBuffer *m = (NmbBuffer *)b;
   if (m->bo.imported) {
      pthread_mutex_lock(&m->device->imports_lock);
      __atomic_store_n(&m->cpu_exposed, true, __ATOMIC_RELEASE);
      m->cpu_dirty = true;
      pthread_mutex_unlock(&m->device->imports_lock);
   }
   return b->bo.cpu;
}

uint64_t
mmd_buffer_length(const NmbBuffer *b)
{
   return b->length;
}

uint64_t
mmd_buffer_gpu_address(const NmbBuffer *b)
{
   return b->bo.gpu;
}

/* ---- textures ---------------------------------------------------------------------------------------------- */

/* Textures: 2D, or 1D (a row: height 1; QuartzCore's lookup tables, N5), one sample, uncompressed one-plane colour
 * formats, linear; levels where the driver allocates the memory (the glass backdrop's 5-level target), one level over a
 * buffer's bytes or an IOSurface. 3D (QuartzCore's colour cubes: fixed_frag_*_cp* sample a texture3d, N7.1) on the
 * driver's own memory only, up to Metal's 2048 a side. Cube (MTLTextureTypeCube: MapKit's snapshot service makes an
 * 8x8 RGBA8 one) on the driver's own memory only, square faces, the levels a 2D texture of the face's size has: Mesa
 * lays it out as six array layers (mm_image_new_cube), which Metal's slices 0..5 address, and v6's TEXTURE samples it
 * as a cube (its six surfaces), so texturecube sampling is the hardware's own. */
/* MM_MSAA=1: a multisampled texture, MTLTextureType2DMultisample (4) of exactly four samples. The Mali-G72 keeps a
 * pixel's samples in the tile buffer, and the encoder's passes of four samples (mm_pass_begin) take only attachments
 * that live there alone and leave through MTLStoreActionMultisampleResolve, the writeback averaging them into a
 * one-sample texture: so the texture is MTLStorageModeMemoryless, one level, one layer, a colour format the tile buffer
 * renders or a depth/stencil one. Four is the only count: v6's sample patterns are 1, 4, 8 and 16, and 8 or more
 * samples of a BGRA8 pixel do not fit a 16x16 tile's colour buffer. A Private or Shared one (SpringBoard's Siri orb
 * asks for a 2DMultisample BGRA8 target) is made the same way, without memory: its samples live in the tile buffer
 * only, so a pass that loads or stores it, a function that samples it and its bytes are refused by name there (the
 * encoder's memoryless checks, mmd_encoder_set_texture, mo_texture_region). Over a buffer or an IOSurface it is
 * refused here. */
static bool
mo_texture_msaa_ok(const struct NmbTextureDescriptor *t, bool own_memory)
{
   uint32_t bw, bh;
   if (t->type != 4 /* MTLTextureType2DMultisample */ || t->samples != 4 || t->levels > 1 ||
       (t->depth && t->depth != 1) || t->array_length > 1 || t->width == 0 || t->height == 0 ||
       mo_compressed(t->format) || !mo_block(t->format, &bw, &bh)) {
      MMD_REFUSE("mali-metal: not supported: a multisampled texture of type %llu format %llu %llux%llux%llu, %llu levels, "
                 "%llu samples, %llu layers (MM_MSAA: 2DMultisample of 4 samples, one level, one layer, an uncompressed "
                 "format)", (unsigned long long)t->type, (unsigned long long)t->format, (unsigned long long)t->width,
                 (unsigned long long)t->height, (unsigned long long)t->depth, (unsigned long long)t->levels,
                 (unsigned long long)t->samples, (unsigned long long)t->array_length);
      return false;
   }
   if (!own_memory) {
      MMD_REFUSE("mali-metal: not supported: a multisampled texture (format %llu, 4 samples) over a buffer or an "
                 "IOSurface (MM_MSAA: its samples live in the tile buffer only and leave through a multisample resolve)",
                 (unsigned long long)t->format);
      return false;
   }
   return true;
}

static bool
mo_texture_desc_ok(const struct NmbTextureDescriptor *t, bool own_memory)
{
   /* MM_MSAA=1 takes multisampled textures (off: the refusal below, as before) */
   if (mm_switch_msaa() && (t->type == 4 /* MTLTextureType2DMultisample */ || t->samples > 1))
      return mo_texture_msaa_ok(t, own_memory);
   const bool three_d = t->type == 7 /* MTLTextureType3D */;
   const bool cube = t->type == 5 /* MTLTextureTypeCube */;
   /* a 2D array (MTLTextureType2DArray): its slices are Mesa's array layers (mm_image_new_array), on the driver's own
    * memory, up to Metal's 2048 */
   const bool array = t->type == 3 /* MTLTextureType2DArray */;
   if (array && (!own_memory || t->array_length == 0 || t->array_length > 2048 || mo_compressed(t->format))) {
      MMD_REFUSE("mali-metal: not supported: a 2D array texture of format %llu, %llu slices%s (on the driver's own "
                 "memory, 1..2048 slices, an uncompressed format: Mesa's layout of array layers)",
                 (unsigned long long)t->format, (unsigned long long)t->array_length,
                 own_memory ? "" : ", over a buffer or an IOSurface");
      return false;
   }
   if (cube && (!own_memory || t->width != t->height)) {
      MMD_REFUSE("mali-metal: not supported: a cube texture of format %llu, %llux%llu faces%s (on the driver's own "
                 "memory, square faces: Mesa's layout of six array layers)", (unsigned long long)t->format,
                 (unsigned long long)t->width, (unsigned long long)t->height,
                 own_memory ? "" : ", over a buffer or an IOSurface");
      return false;
   }
   uint64_t max_levels = 1; /* floor(log2(the largest side)) + 1 */
   uint64_t side = t->width > t->height ? t->width : t->height;
   if (three_d && t->depth > side)
      side = t->depth;
   for (; side > 1; side >>= 1)
      max_levels++;
   uint32_t bw, bh;
   if (mo_compressed(t->format) && (t->type != 2 || !own_memory)) {
      mo_block(t->format, &bw, &bh);
      MMD_REFUSE("mali-metal: not supported: a compressed texture (format %llu, %ux%u blocks) of type %llu%s (N11: 2D, "
                 "in the driver's own memory)", (unsigned long long)t->format, bw, bh, (unsigned long long)t->type,
                 own_memory ? "" : " over a buffer or an IOSurface");
      return false;
   }
   if (mm_zs_format_kind(t->format) && mo_bytes_per_pixel(t->format) && (t->type != 2 || !own_memory)) {
      MMD_REFUSE("mali-metal: not supported: a depth or stencil texture (format %llu) of type %llu%s (MM_DEPTH: 2D, in "
                 "the driver's own memory)", (unsigned long long)t->format, (unsigned long long)t->type,
                 own_memory ? "" : " over a buffer or an IOSurface");
      return false;
   }
   if ((t->type != 2 /* MTLTextureType2D */ && t->type != 0 /* MTLTextureType1D */ && !(three_d && own_memory) &&
        !cube && !array) ||
       (t->type == 0 && t->height != 1) || !mo_block(t->format, &bw, &bh) ||
       (t->levels > 1 && (!own_memory || t->levels > max_levels)) || t->samples > 1 ||
       (!three_d && t->depth && t->depth != 1) ||
       (three_d && (t->depth == 0 || t->depth > 2048 || t->width > 2048 || t->height > 2048)) ||
       (t->array_length > 1 && !array) || t->width == 0 || t->height == 0) {
      MMD_REFUSE("mali-metal: not supported: texture type %llu format %llu %llux%llux%llu, %llu levels, %llu samples "
                 "(M3: 2D or 1D, uncompressed one-plane colour formats, one sample; levels, 3D, cube and 2D array, on "
                 "the driver's own memory; N11: 2D ASTC)",
                 (unsigned long long)t->type, (unsigned long long)t->format, (unsigned long long)t->width,
                 (unsigned long long)t->height, (unsigned long long)t->depth, (unsigned long long)t->levels,
                 (unsigned long long)t->samples);
      return false;
   }
   return true;
}

/* AFBC (PR 533), on by default: a GPU-only private 2D render target of one level is AFBC (16x16 sparse, YTR for RGB)
 * on Bifrost v6 unless MM_AFBC=0 is in the process's environment (read at each creation, so a test may switch it).
 * What it does is counted (mm_objects_afbc_stats): made, demoted (to linear before a CPU blit, never drawn), refused
 * (a CPU blit on one the GPU already used). */
static uint64_t mo_afbc_made, mo_afbc_demoted, mo_afbc_refused, mo_afbc_zeroed, mo_afbc_zeroed_bytes, mo_afbc_unmapped;

/* MM_AFBC_ZERO (GPU fault 1215), on unless MM_AFBC_ZERO=0: an AFBC texture's headers are zeroed when it is made. Its
 * memory comes from the resource cache with whatever the last owner left in it, and a header of old bytes sends the
 * GPU's texture reads and tile preloads to body offsets anywhere in the address space -- the WidgetRenderer and
 * backboardd read faults (AS_FAULTSTATUS 0x...c1/c2/c3). Read at each creation, so a test may switch it. */
static bool
mo_afbc_zero_on(void)
{
   return mm_env_uint("MM_AFBC_ZERO", 1, 1) != 0;
}

static bool
mo_afbc_on(void)
{
   const bool v = mm_env_uint("MM_AFBC", 1, 1) != 0;
   static int logged;
   if (v && !__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
      mm_log("mali-metal: AFBC on (the default; MM_AFBC=0 turns it off): one-level private 2D render targets are AFBC 16x16 sparse");
   return v;
}

void
mm_objects_afbc_stats(struct mm_afbc_stats *s)
{
   s->made = __atomic_load_n(&mo_afbc_made, __ATOMIC_RELAXED);
   s->demoted = __atomic_load_n(&mo_afbc_demoted, __ATOMIC_RELAXED);
   s->refused = __atomic_load_n(&mo_afbc_refused, __ATOMIC_RELAXED);
   s->zeroed = __atomic_load_n(&mo_afbc_zeroed, __ATOMIC_RELAXED);
   s->zeroed_bytes = __atomic_load_n(&mo_afbc_zeroed_bytes, __ATOMIC_RELAXED);
   s->unmapped = __atomic_load_n(&mo_afbc_unmapped, __ATOMIC_RELAXED);
}

bool
mm_objects_texture_is_afbc(const struct NmbTexture *t)
{
   return t && mm_image_is_afbc(t->image);
}

const struct mm_image *
mm_objects_texture_image(const struct NmbTexture *t)
{
   return t ? t->image : NULL;
}

static bool
mo_texture_use_afbc(const struct NmbTextureDescriptor *desc)
{
   if (!mo_afbc_on())
      return false;
   if (desc->type != 2 /* MTLTextureType2D */)
      return false;
   if (((desc->options >> 4) & 0xf) != 2 /* MTLStorageModePrivate */)
      return false;
   if (!(desc->usage & 4 /* MTLTextureUsageRenderTarget */))
      return false;
   if (desc->usage & (2 /* MTLTextureUsageShaderWrite */ | 0x10 /* MTLTextureUsagePixelFormatView */))
      return false;
   if (desc->samples > 1 || desc->array_length > 1)
      return false;
   /* one level only: mipmaps are made on the CPU (mo_blit_run), which cannot read or write AFBC */
   if (desc->levels > 1)
      return false;
   /* a held format (XR, held as RGBA16Float) or a YCbCr one: their conversions read and write the bytes linearly */
   if (mo_held_format(desc->format) != desc->format || mo_ycc_format(desc->format, NULL))
      return false;
   return mm_image_afbc_modifier(desc->format, (uint32_t)desc->width, (uint32_t)desc->height, 1) != 0;
}

static NmbTexture *
mo_texture_make(NmbDevice *d, const struct NmbTextureDescriptor *desc, NmbBuffer *on, uint64_t base,
                uint64_t row_pitch, struct mm_bo *owned, bool afbc)
{
   NmbTexture *t = calloc(1, sizeof(*t));
   if (!t) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   const unsigned levels = desc->levels > 1 ? (unsigned)desc->levels : 1;
   /* levels: Mesa's layout of them (row pitch 0); one level: the row pitch the frontend and the buffer were given */
   t->image = afbc ? mm_image_new_afbc(d->dev, desc->format, (uint32_t)desc->width, (uint32_t)desc->height, levels, base)
              : desc->type == 7 /* MTLTextureType3D */
                 ? mm_image_new_3d(d->dev, desc->format, (uint32_t)desc->width, (uint32_t)desc->height,
                                   (uint32_t)desc->depth, levels, base)
              : desc->type == 5 /* MTLTextureTypeCube: Mesa's layout, its own rows */
                 ? mm_image_new_cube(d->dev, desc->format, (uint32_t)desc->width, levels, base)
              : desc->type == 3 /* MTLTextureType2DArray: Mesa's layout of its slices as layers */
                 ? mm_image_new_array(d->dev, desc->format, (uint32_t)desc->width, (uint32_t)desc->height,
                                      (unsigned)desc->array_length, levels, base)
              : desc->type == 4 && base /* backed MTLTextureType2DMultisample (MM_MSAA): 4 samples in Mesa's layout */
                 ? mm_image_new_msaa(d->dev, desc->format, (uint32_t)desc->width, (uint32_t)desc->height,
                                     (unsigned)desc->samples, base)
                 : mm_image_new_dim(d->dev, desc->format, desc->type == 0 /* MTLTextureType1D */, desc->width,
                                    desc->height, levels, base, levels > 1 ? 0 : row_pitch);
   if (!t->image) {
      free(t);
      return NULL;
   }
   t->device = d;
   t->on = on;
   t->base = base;
   t->row_pitch = row_pitch;
   t->refs = 1;
   t->desc = *desc;
   t->desc.samples = desc->type == 4 /* MTLTextureType2DMultisample (MM_MSAA): 4 */ ? desc->samples : 1;
   t->desc.array_length = desc->type == 3 /* MTLTextureType2DArray */ ? desc->array_length : 1;
   if (desc->type != 7)
      t->desc.depth = 1;
   t->desc.levels = levels;
   if (owned)
      t->bo = *owned;
   return t;
}

/* The bytes a texture of this descriptor takes: one level, rows of the linear pitch; levels, Mesa's layout of them */
static uint64_t
mo_texture_bytes(NmbDevice *d, const struct NmbTextureDescriptor *desc)
{
   (void)d;
   const uint64_t pitch = mo_row_pitch(desc->format, desc->width);
   uint32_t bw, bh;
   mo_block(desc->format, &bw, &bh);
   if (desc->type == 7 /* MTLTextureType3D */)
      return mm_image_size_3d(desc->format, (uint32_t)desc->width, (uint32_t)desc->height, (uint32_t)desc->depth,
                              desc->levels > 1 ? (unsigned)desc->levels : 1);
   if (desc->type == 5 /* MTLTextureTypeCube: six faces */)
      return mm_image_size_cube(desc->format, (uint32_t)desc->width, desc->levels > 1 ? (unsigned)desc->levels : 1);
   if (desc->type == 3 /* MTLTextureType2DArray: its slices */)
      return mm_image_size_array(desc->format, (uint32_t)desc->width, (uint32_t)desc->height,
                                 (unsigned)desc->array_length, desc->levels > 1 ? (unsigned)desc->levels : 1);
   if (desc->type == 4 /* MTLTextureType2DMultisample */)
      return mm_image_size_msaa(desc->format, (uint32_t)desc->width, (uint32_t)desc->height,
                                (unsigned)desc->samples);
   if (desc->levels > 1)
      return mm_image_size(desc->format, (uint32_t)desc->width, (uint32_t)desc->height, (unsigned)desc->levels);
   return pitch * ((desc->height + bh - 1) / bh); /* rows of blocks */
}

/* A two-plane YCbCr format (src/ycbcr.h) is made over an IOSurface's planes only: plain creation, a heap's, a linear
 * texture's or one over a buffer answers nil in Metal (and the bridge), so here a refusal by name. */
static bool
mo_ycc_elsewhere(const struct NmbTextureDescriptor *desc, const char *call)
{
   if (!desc || !mo_ycc_format(desc->format, NULL))
      return false;
   MO_REFUSE(call, "mali-metal: not supported: a two-plane YCbCr texture (format %llu) but over an IOSurface's planes "
             "(Metal makes it only with newTextureWithDescriptor:iosurface:plane:)", (unsigned long long)desc->format);
   return true;
}

static NmbTexture *mo_texture_new_held(NmbDevice *d, const struct NmbTextureDescriptor *desc);
static uint8_t *mo_texture_cpu(const NmbTexture *t);

/* MM_DEPTH: Depth32Float_Stencil8 (SpringBoard's, WidgetRenderer's and AegirPoster's depth/stencil targets) is two
 * one-plane images, as Panfrost keeps Z32_FLOAT_S8X24_UINT (its separate stencil): the texture is its Depth32Float
 * half, which a pass's depth attachment writes and a function samples (Metal samples the depth of this format), and it
 * holds a Stencil8 texture of the same size, levels, samples and storage, which the pass's stencil attachment writes
 * and an X32_Stencil8 view reads. Its bytes (replaceRegion, getBytes, blits) are refused by name: the pair is not one
 * memory here (its memory format stays 260, which mo_bytes_per_pixel has not). */
static NmbTexture *
mo_texture_new_d32s8(NmbDevice *d, const struct NmbTextureDescriptor *desc)
{
   struct NmbTextureDescriptor half = *desc;
   half.format = 252; /* MTLPixelFormatDepth32Float */
   NmbTexture *t = mo_texture_new_held(d, &half);
   if (!t)
      return NULL;
   half.format = 253; /* MTLPixelFormatStencil8 */
   t->stencil = mo_texture_new_held(d, &half);
   if (!t->stencil) {
      mmd_texture_release(t);
      return NULL;
   }
   t->desc.format = 260;
   return t;
}

/* newTextureWithDescriptor: in the driver's own memory; a held format (mo_held_format) in the format it is held in */
NmbTexture *
mmd_texture_new(NmbDevice *d, const struct NmbTextureDescriptor *desc)
{
   if (mo_ycc_elsewhere(desc, "texture_new"))
      return NULL;
   if (desc && desc->format >= 576 && desc->format <= 579) {
      MMD_REFUSE("mali-metal: not supported: a texture of format %llu without memory (Metal makes R10Unorm_X6 and "
                 "RG10Unorm_X12 over an IOSurface's plane or a buffer only)", (unsigned long long)desc->format);
      return NULL;
   }
   if (desc && desc->format == 260 /* MTLPixelFormatDepth32Float_Stencil8 */ && mm_switch_depth())
      return mo_texture_new_d32s8(d, desc);
   if (!desc || mo_held_format(desc->format) == desc->format)
      return mo_texture_new_held(d, desc);
   struct NmbTextureDescriptor held = *desc;
   held.format = mo_held_format(desc->format);
   NmbTexture *t = mo_texture_new_held(d, &held);
   if (t)
      t->desc.format = desc->format;
   return t;
}

static NmbTexture *
mo_texture_new_held(NmbDevice *d, const struct NmbTextureDescriptor *desc)
{
   if (!mo_texture_desc_ok(desc, true))
      return NULL;
   const uint64_t pitch = mo_row_pitch(desc->format, desc->width);
   const unsigned levels = desc->levels > 1 ? (unsigned)desc->levels : 1;
   const bool memoryless = ((desc->options >> 4) & 0xf) == 3;
   bool afbc = !memoryless && mo_texture_use_afbc(desc);
   /* an AFBC texture's memory fits its linear layout too, so a CPU blit before any GPU use may demote it in place */
   uint64_t size = mo_texture_bytes(d, desc);
   if (afbc) {
      const uint64_t a = mm_image_size_afbc(desc->format, (uint32_t)desc->width, (uint32_t)desc->height, levels);
      size = a > size ? a : size;
   }
   if (!size) {
      mm_set_call("texture_new");
      return NULL;
   }
   if (memoryless) {
      /* MTLStorageModeMemoryless: no memory, a target in the tile buffer only */
      return mo_texture_make(d, desc, NULL, 0, pitch, NULL, false);
   }
   struct mm_bo bo;
   bool recycled = false;
   if (!mo_bo_take(d, size, false, "mmd-texture", &bo, &recycled))
      return NULL;
   const bool zero = afbc && mo_afbc_zero_on();
   if (zero && !bo.cpu) {
      /* no CPU view to zero the headers through: linear (the memory fits it), never AFBC over old bytes */
      afbc = false;
      __atomic_add_fetch(&mo_afbc_unmapped, 1, __ATOMIC_RELAXED);
   }
   NmbTexture *t = mo_texture_make(d, desc, NULL, bo.gpu, afbc ? 0 : pitch, &bo, afbc);
   if (!t)
      mo_bo_put(d, &bo);
   else if (afbc) {
      __atomic_add_fetch(&mo_afbc_made, 1, __ATOMIC_RELAXED);
      if (zero) {
         __atomic_add_fetch(&mo_afbc_zeroed, 1, __ATOMIC_RELAXED);
         __atomic_add_fetch(&mo_afbc_zeroed_bytes, mm_image_afbc_zero_headers(t->image, bo.cpu), __ATOMIC_RELAXED);
      }
   } else
      t->stale = !recycled || !bo.cpu ? 0
                 : desc->type == 2 && desc->levels <= 16 ? (uint16_t)((1u << desc->levels) - 1) : 1;
   return t;
}

/* ---- extended-range textures over a buffer (N11) ------------------------------------------------------------------
 *
 * An IOSurface (or a buffer) of an extended-range format -- BGR10_XR (554, 'w30r': 32 bits, blue in bits 0-9, green
 * 10-19, red 20-29, 30-31 zero) or BGRA10_XR (552, 64 bits: blue, green, red, alpha in 16-bit chunks, each its 10 bits
 * in bits 6-15) -- keeps its packed memory: other processes read and write it. No Mali-G72 format reads it, so the
 * texture is held (mo_held_format) in a shadow, RGBA16Float in the driver's own memory, and the GPU only ever sees the
 * shadow. The completion thread converts on the CPU at pass boundaries:
 *  - before a pass that reads the texture (samples it, or loads it as a colour attachment), the buffer's rows into the
 *    shadow -- only the rows that differ from the mirror, a copy of the packed bytes as last converted, so an
 *    unchanged surface costs a compare and no conversion;
 *  - after a pass that writes it (stores it as a colour attachment, or a kernel's writable texture), the shadow into
 *    the buffer, and the mirror with it.
 * An XR code x is the value (x - 384) / 510 (Metal's MTLPixelFormat documentation): 384 is 0.0, 894 is 1.0, the rest
 * of 0..1023 the extended range [-0.75294, 1.25294]. Writing rounds to the nearest code and clamps to 0..1023; alpha
 * (BGRA10_XR) is clamped to [0, 1] both ways, as Metal clamps it; BGR10_XR reads alpha 1. The _sRGB variants (553, 555)
 * hold sRGB-encoded codes: the shadow holds linear values, through the sRGB curve extended to negative values by
 * symmetry. Every code survives a round trip through RGBA16Float exactly (a half's error is below half a code).
 * The two-plane RGB10A8_2P_XR10 family (550, 551; N12) is plane 0 of a two-plane IOSurface of CoreVideo's
 * kCVPixelFormatType_30RGBLE_8A_BiPlanar ('b3a8'): plane 0 the colour words of BGR10_XR (blue bits 0-9, green 10-19,
 * red 20-29, 30-31 zero), plane 1 one 8-bit alpha byte a pixel (unorm: byte / 255), each plane at its own offset and
 * rows (the frontend's NmbSurfacePlane: offset and bytes_per_row for plane 0, chroma_offset and chroma_bytes_per_row
 * for plane 1). It is held in the same shadow; a load reads both planes into it, a store writes both back, alpha as
 * round(a * 255) of a clamped to [0, 1]. Over a buffer, over another plane or OSType it is refused by name. */

struct mo_xr {
   pthread_mutex_t lock;
   const NmbBuffer *buffer; /* the packed memory: the frontend's buffer over the surface's pages */
   uint8_t *cpu;            /* its first row in the buffer's mapping */
   uint64_t gpu, pitch;     /* its GPU address (the import's cache maintenance) and bytes a row */
   uint32_t bpp;            /* 4 (BGR10_XR, and the colour plane of RGB10A8_2P_XR10) or 8 (BGRA10_XR) */
   bool srgb;
   /* R10Unorm_X6 / RG10Unorm_X12 (576-579, N13): bpp 2 or 4, one or two 16-bit words, each a 10-bit unorm code in
    * bits 6-15 (code / 1023), the low 6 bits unread and written zero */
   bool x6;
   /* RGB10A8_2P_XR10 (550, 551): its alpha plane, one byte a pixel; NULL for the one-plane formats */
   uint8_t *alpha_cpu;
   uint64_t alpha_gpu, alpha_pitch;
   uint8_t *mirror; /* the packed rows as last converted, width * bpp bytes each (then width alpha bytes) */
   bool mirror_valid;
   struct mm_xr_stats stats;
   /* a two-plane YCbCr texture (N13, src/ycbcr.h): plane 0 is the luma plane at cpu/gpu/pitch, plane 1 the chroma
    * plane at alpha_cpu/alpha_gpu/alpha_pitch, alpha_rows rows of it; the mirror holds the luma rows (row_bytes each)
    * then the chroma rows (alpha_row_bytes each), dirty one flag a row of each */
   bool is_ycc;
   struct mo_ycc ycc;
   uint64_t alpha_rows, row_bytes, alpha_row_bytes;
   uint8_t *dirty;
   uint16_t *to_half; /* the half of each step of the format's grid (mo_ycc_den + 1 of them) */
   uint8_t *scratch;  /* a store's converted luma row then chroma row, compared with the mirror's */
   /* the surface's planes as made (the matrix resolved, the frontend's string not kept): an _sRGB-twin view is another
    * conversion over the same planes */
   struct NmbSurfacePlane sp;
   int matrix;
   /* over plane 1 of an unpacked surface whose chroma is not halved vertically (the bridge's reading of it): its codes
    * are the luma, the chroma codes zero (zero, a private zeroed row read at pitch 0) */
   bool ycc_plane1;
   uint8_t *zero;
   /* P7: the shadow's memory, cached pages of this process imported as a no-copy buffer (mo_shadow_new); NULL when the
    * shadow is the driver's write-combined memory, which the processors read back at about 25 MB/s */
   NmbBuffer *shadow_buf;
   void *shadow_mem;
   uint64_t shadow_len;
   struct mo_conv_tex *gc; /* G1: the GPU conversions' textures over its planes and shadow (mo_conv_tex_get) */
};

/* Bytes a pixel of an extended-range format the driver converts over a buffer; 0 for any other format. */
static uint32_t
mo_xr_bytes_per_pixel(uint64_t format)
{
   switch (format) {
   case 552: case 553: return 8; /* BGRA10_XR(_sRGB) */
   case 554: case 555: return 4; /* BGR10_XR(_sRGB) */
   case 550: case 551: return 4; /* RGB10A8_2P_XR10(_sRGB): plane 0's colour word (plane 1: a byte) */
   case 576: case 577: return 2; /* R10Unorm_X6(_sRGB): a 16-bit word, the code in bits 6-15 */
   case 578: case 579: return 4; /* RG10Unorm_X12(_sRGB): two such words, red then green */
   default: return 0;
   }
}

/* The texture whose memory a texture (or a view of it) is, when that is an XR texture over a buffer */
static NmbTexture *
mo_xr_root(NmbTexture *t)
{
   while (t && !t->xr && t->of)
      t = t->of;
   return t && t->xr ? t : NULL;
}

static uint16_t
mo_half_from_float(float f)
{
   union { float f; uint32_t u; } v = {f};
   const uint16_t sign = (uint16_t)((v.u >> 16) & 0x8000);
   const float a = fabsf(f);
   if (a != a)
      return 0x7e00;
   if (a == 0.0f)
      return sign;
   if (a >= 65520.0f)
      return sign | 0x7c00;
   if (a < 6.103515625e-05f) /* a subnormal half: a multiple of 2^-24 */
      return sign | (uint16_t)lrintf(a * 16777216.0f);
   int e;
   const float m = frexpf(a, &e); /* a = m * 2^e, m in [0.5, 1) */
   uint32_t mant = (uint32_t)lrintf((m * 2.0f - 1.0f) * 1024.0f), exp = (uint32_t)(e - 1 + 15);
   if (mant == 1024) {
      mant = 0;
      exp++;
   }
   return sign | (uint16_t)(exp << 10) | (uint16_t)mant;
}

static float
mo_half_to_float(uint16_t h)
{
   const uint32_t exp = (h >> 10) & 31, mant = h & 1023;
   float v;
   if (exp == 0)
      v = ldexpf((float)mant, -24);
   else if (exp == 31)
      v = mant ? NAN : INFINITY;
   else
      v = ldexpf((float)(mant | 1024), (int)exp - 25);
   return (h & 0x8000) ? -v : v;
}

static float
mo_srgb_to_linear(float v)
{
   const float a = fabsf(v), l = a <= 0.04045f ? a / 12.92f : powf((a + 0.055f) / 1.055f, 2.4f);
   return v < 0 ? -l : l;
}

static float
mo_linear_to_srgb(float v)
{
   const float a = fabsf(v), s = a <= 0.0031308f ? a * 12.92f : 1.055f * powf(a, 1.0f / 2.4f) - 0.055f;
   return v < 0 ? -s : s;
}

/* The conversion tables, made once: an XR code to a half and a half to an XR code, for colour (linear and sRGB) and
 * alpha. 3 * 128 KiB + 6 KiB. */
static struct {
   uint16_t to_half[3][1024]; /* [0] colour, [1] sRGB colour, [2] alpha */
   uint16_t to_code[3][65536];
   uint16_t a8_to_half[256];  /* RGB10A8_2P_XR10's alpha byte: byte / 255 */
   uint8_t half_to_a8[65536]; /* and back: round(a * 255), a clamped to [0, 1], a NaN 0 */
   /* R10Unorm_X6 / RG10Unorm_X12: [0] code / 1023, [1] the sRGB decode of code / 1023; to_x6 a half to its code,
    * the value clamped to [0, 1] (a NaN 0), [1] encoded first, rounded to nearest */
   uint16_t x6_to_half[2][1024];
   uint16_t to_x6[2][65536];
} mo_xr_tables;
static pthread_once_t mo_xr_tables_once = PTHREAD_ONCE_INIT;

static uint16_t
mo_xr_code(float v, unsigned kind)
{
   if (v != v)
      v = 0.0f;
   if (kind == 2)
      v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
   else if (kind == 1)
      v = mo_linear_to_srgb(v);
   const float c = v * 510.0f + 384.0f;
   return c <= 0.0f ? 0 : c >= 1023.0f ? 1023 : (uint16_t)lrintf(c);
}

static void
mo_xr_tables_make(void)
{
   for (unsigned k = 0; k < 3; k++) {
      for (unsigned x = 0; x < 1024; x++) {
         float v = ((float)x - 384.0f) / 510.0f;
         if (k == 1)
            v = mo_srgb_to_linear(v);
         else if (k == 2)
            v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
         mo_xr_tables.to_half[k][x] = mo_half_from_float(v);
      }
      for (unsigned h = 0; h < 65536; h++)
         mo_xr_tables.to_code[k][h] = mo_xr_code(mo_half_to_float((uint16_t)h), k);
   }
   for (unsigned b = 0; b < 256; b++)
      mo_xr_tables.a8_to_half[b] = mo_half_from_float((float)b / 255.0f);
   for (unsigned h = 0; h < 65536; h++) {
      float a = mo_half_to_float((uint16_t)h);
      a = a != a || a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
      mo_xr_tables.half_to_a8[h] = (uint8_t)lrintf(a * 255.0f);
   }
   for (unsigned k = 0; k < 2; k++) {
      for (unsigned c = 0; c < 1024; c++)
         mo_xr_tables.x6_to_half[k][c] = mo_half_from_float(k ? mo_srgb_to_linear((float)c / 1023.0f)
                                                              : (float)c / 1023.0f);
      for (unsigned h = 0; h < 65536; h++) {
         float v = mo_half_to_float((uint16_t)h);
         v = v != v || v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
         mo_xr_tables.to_x6[k][h] = (uint16_t)lrintf((k ? mo_linear_to_srgb(v) : v) * 1023.0f);
      }
   }
}

/* One row of packed XR into RGBA16Float, and back */
static void
mo_xr_row_to_half(const struct mo_xr *xr, const uint8_t *in, const uint8_t *alpha, uint16_t *out, uint64_t width)
{
   const uint16_t *c = mo_xr_tables.to_half[xr->srgb], *a = mo_xr_tables.to_half[2];
   if (xr->x6) {
      const uint16_t *k = mo_xr_tables.x6_to_half[xr->srgb];
      for (uint64_t x = 0; x < width; x++, out += 4) {
         uint16_t ch[2] = {0, 0};
         memcpy(ch, in + x * xr->bpp, xr->bpp);
         out[0] = k[ch[0] >> 6];
         out[1] = xr->bpp == 4 ? k[ch[1] >> 6] : 0;
         out[2] = 0;
         out[3] = 0x3c00; /* a channel the format lacks reads 0, alpha 1 */
      }
      return;
   }
   for (uint64_t x = 0; x < width; x++, out += 4) {
      if (xr->bpp == 4) {
         uint32_t w;
         memcpy(&w, in + x * 4, 4);
         out[0] = c[(w >> 20) & 1023];
         out[1] = c[(w >> 10) & 1023];
         out[2] = c[w & 1023];
         out[3] = alpha ? mo_xr_tables.a8_to_half[alpha[x]] : 0x3c00; /* the alpha plane's byte, or 1.0 */
      } else {
         uint16_t ch[4];
         memcpy(ch, in + x * 8, 8);
         out[0] = c[ch[2] >> 6];
         out[1] = c[ch[1] >> 6];
         out[2] = c[ch[0] >> 6];
         out[3] = a[ch[3] >> 6];
      }
   }
}

static void
mo_xr_row_from_half(const struct mo_xr *xr, const uint16_t *in, uint8_t *out, uint8_t *alpha, uint64_t width)
{
   const uint16_t *c = mo_xr_tables.to_code[xr->srgb], *a = mo_xr_tables.to_code[2];
   if (xr->x6) {
      const uint16_t *k = mo_xr_tables.to_x6[xr->srgb];
      for (uint64_t x = 0; x < width; x++, in += 4) {
         const uint16_t ch[2] = {(uint16_t)(k[in[0]] << 6), (uint16_t)(k[in[1]] << 6)};
         memcpy(out + x * xr->bpp, ch, xr->bpp);
      }
      return;
   }
   for (uint64_t x = 0; x < width; x++, in += 4) {
      if (xr->bpp == 4) {
         const uint32_t w = (uint32_t)c[in[2]] | (uint32_t)c[in[1]] << 10 | (uint32_t)c[in[0]] << 20;
         memcpy(out + x * 4, &w, 4);
         if (alpha)
            alpha[x] = mo_xr_tables.half_to_a8[in[3]];
      } else {
         const uint16_t ch[4] = {(uint16_t)(c[in[2]] << 6), (uint16_t)(c[in[1]] << 6), (uint16_t)(c[in[0]] << 6),
                                 (uint16_t)(a[in[3]] << 6)};
         memcpy(out + x * 8, ch, 8);
      }
   }
}

/* The packed memory's lines out of the processors' caches (cacheable pages the Mali does not snoop: another process's
 * GPU reads or wrote them), before the CPU reads it and after it wrote it. */
static unsigned
mo_xr_ranges(const struct mo_xr *xr, uint64_t height, struct mm_range r[2])
{
   /* each plane's own rows: the colour plane's, and the alpha plane's of a two-plane texture -- not the bytes between */
   r[0] = (struct mm_range){.gpu = xr->gpu, .size = xr->pitch * height, .written = true};
   r[1] = (struct mm_range){.gpu = xr->alpha_gpu, .size = xr->alpha_pitch * (xr->is_ycc ? xr->alpha_rows : height),
                            .written = true};
   return xr->alpha_cpu && !xr->ycc_plane1 ? 2 : 1;
}

static void
mo_xr_sync(NmbDevice *d, const struct mo_xr *xr, uint64_t height)
{
   struct mm_gpu *gpu = d->gpu;
   if (!xr->buffer->bo.imported || !gpu->sync_by_caller || !gpu->ops->sync)
      return;
   struct mm_range r[2];
   gpu->ops->sync(gpu->impl, r, mo_xr_ranges(xr, height, r));
}

unsigned mm_shadow_mutation;


/* P7: an XR or YCbCr texture's shadow. The driver's own memory (CREATE_BO) is mapped write-combined, and every store
 * reads the whole shadow back (RGBA16Float: 11 MiB for an 828x1702 surface) at about 25 MB/s -- near half a second a
 * store on the phone, on the completion thread, with every later command buffer waiting behind it. The shadow is
 * instead this process's own pages (cached), imported as a no-copy buffer: the processors read it at memory speed, and
 * the cache maintenance is the import's: a load cleans the rows it converted (mo_shadow_clean), and after a pass the
 * ranges it wrote are invalidated (mo_sync_segment) before the store reads them -- about a millisecond a side for a
 * full screen. Where an import is not possible (no IMPORT_HOST), the shadow is the driver's memory as before. */
static bool mo_conv_on(void);

/* G1: whether a plane at gpu, pitch bytes a row, is a linear image the conversion passes take (mo_conv_alias) */
static bool
mo_conv_plane_ok(uint64_t gpu, uint64_t pitch)
{
   return gpu && gpu % 64 == 0 && pitch % (PAN_ARCH >= 9 ? 64 : 16) == 0;
}

/* gpu_converts (G1): the conversions are GPU passes, the shadow memory only the GPU touches -- the driver's own, which
 * takes no cache maintenance (a cached import would be invalidated after every pass that writes it) */
static NmbTexture *
mo_shadow_new(NmbDevice *d, const struct NmbTextureDescriptor *held, struct mo_xr *xr, bool gpu_converts)
{
   if (gpu_converts || mm_shadow_mutation == 1 || !d->gpu->ops->bo_import)
      return mo_texture_new_held(d, held);
   if (!mo_texture_desc_ok(held, true))
      return NULL;
   const uint64_t pitch = mo_row_pitch(held->format, held->width);
   const uint64_t size = mo_texture_bytes(d, held);
   if (!size) {
      mm_set_call("texture_new");
      return NULL;
   }
   const uint64_t len = (size + 16383) & ~(uint64_t)16383; /* whole 16 KiB pages: the kernel's import unit */
   void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   if (mem == MAP_FAILED)
      return mo_texture_new_held(d, held);
   NmbBuffer *b = mmd_buffer_new_no_copy(d, mem, len, 0);
   if (!b) {
      munmap(mem, len);
      return mo_texture_new_held(d, held);
   }
   pthread_mutex_lock(&d->imports_lock);
   b->shadow = true;
   b->cpu_dirty = false;
   pthread_mutex_unlock(&d->imports_lock);
   NmbTexture *t = mo_texture_make(d, held, b, b->bo.gpu, pitch, NULL, false);
   if (!t) {
      mmd_buffer_release(b);
      munmap(mem, len);
      return NULL;
   }
   xr->shadow_buf = b;
   xr->shadow_mem = mem;
   xr->shadow_len = len;
   xr->stats.shadow_cached = true;
   return t;
}

/* A load's converted rows [lo, hi) of a cached shadow, cleaned: the GPU reads memory, not the processors' caches. */
static void
mo_shadow_clean(NmbTexture *t, uint64_t lo, uint64_t hi)
{
   struct mo_xr *xr = t->xr;
   struct mm_gpu *gpu = t->device->gpu;
   if (!xr->shadow_buf || lo >= hi || mm_shadow_mutation == 2 || !gpu->sync_by_caller || !gpu->ops->sync)
      return;
   const struct mm_range r = {.gpu = t->base + lo * t->row_pitch, .size = (hi - lo) * t->row_pitch, .written = true};
   gpu->ops->sync(gpu->impl, &r, 1);
   xr->stats.shadow_cleaned += r.size;
}

unsigned
mm_objects_texture_xr_ranges(struct NmbTexture *t, struct mm_range out[2])
{
   return t && t->xr ? mo_xr_ranges(t->xr, t->desc.height, out) : 0;
}

/* Before a pass that reads it: the rows of the buffer that changed since they were last converted, into the shadow. */
static void mo_ycc_load(NmbTexture *t);
static void mo_ycc_store(NmbTexture *t);

static void
mo_xr_load(NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   if (xr->is_ycc) {
      mo_ycc_load(t);
      return;
   }
   const double t0 = mo_now();
   const uint64_t w = t->desc.width, h = t->desc.height, row = w * xr->bpp, arow = xr->alpha_cpu ? w : 0;
   pthread_mutex_lock(&xr->lock);
   mo_xr_sync(t->device, xr, h);
   unsigned rows = 0;
   uint64_t lo = h, hi = 0;
   for (uint64_t y = 0; y < h; y++) {
      uint8_t *m = xr->mirror + y * (row + arow), *ma = arow ? m + row : NULL;
      const uint8_t *src = xr->cpu + y * xr->pitch, *asrc = arow ? xr->alpha_cpu + y * xr->alpha_pitch : NULL;
      if (xr->mirror_valid && !memcmp(m, src, row) && (!arow || !memcmp(ma, asrc, arow)))
         continue;
      memcpy(m, src, row); /* converted from the copy: one consistent row, whatever another process does meanwhile */
      if (arow)
         memcpy(ma, asrc, arow);
      mo_xr_row_to_half(xr, m, ma, (uint16_t *)(mo_texture_cpu(t) + y * t->row_pitch), w);
      rows++;
      lo = y < lo ? y : lo;
      hi = y + 1;
   }
   mo_shadow_clean(t, lo, hi);
   xr->mirror_valid = true;
   xr->stats.loads++;
   xr->stats.rows_converted += rows;
   xr->stats.load_us += (uint64_t)((mo_now() - t0) * 1e6);
   pthread_mutex_unlock(&xr->lock);
   mo_cpu_note(MO_CPU_LOAD, t0, (uint64_t)rows * t->row_pitch, "XR load", w, h, t->desc.format);
   if (mm_verbose)
      fprintf(mm_verbose_out(), "mali-metal: XR texture %llux%llu fmt %llu: %u rows into its shadow\n",
              (unsigned long long)w, (unsigned long long)h, (unsigned long long)t->desc.format, rows);
}

/* After a pass that wrote it: the shadow into the buffer (and the mirror), where other processes read it. */
static void
mo_xr_store(NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   if (xr->is_ycc) {
      mo_ycc_store(t);
      return;
   }
   const double t0 = mo_now();
   const uint64_t w = t->desc.width, h = t->desc.height, row = w * xr->bpp, arow = xr->alpha_cpu ? w : 0;
   pthread_mutex_lock(&xr->lock);
   for (uint64_t y = 0; y < h; y++) {
      uint8_t *m = xr->mirror + y * (row + arow), *ma = arow ? m + row : NULL;
      mo_xr_row_from_half(xr, (const uint16_t *)(mo_texture_cpu(t) + y * t->row_pitch), m, ma, w);
      memcpy(xr->cpu + y * xr->pitch, m, row);
      if (arow)
         memcpy(xr->alpha_cpu + y * xr->alpha_pitch, ma, arow);
   }
   mo_xr_sync(t->device, xr, h);
   xr->mirror_valid = true;
   xr->stats.stores++;
   xr->stats.store_us += (uint64_t)((mo_now() - t0) * 1e6);
   const bool wc = !xr->shadow_buf;
   pthread_mutex_unlock(&xr->lock);
   mo_cpu_note(MO_CPU_STORE, t0, h * t->row_pitch, "XR store", w, h, t->desc.format);
   if (wc)
      __atomic_fetch_add(&mo_cpu.wc_stores, 1, __ATOMIC_RELAXED);
}

/* The XR textures a pass uses, at its boundaries: loads before it (after == false), stores after it. A colour
 * attachment the pass does not store leaves the shadow as the tile buffer left it, which is not the buffer: the
 * mirror is forgotten, and the next pass that reads the texture converts every row again. */
static void
mo_xr_pass(const struct mmd_pass *rec, bool after)
{
   for (unsigned i = 0; i < rec->nr_xr; i++) {
      struct mo_xr *xr = rec->xr[i].t->xr;
      if (!after && rec->xr[i].load)
         mo_xr_load(rec->xr[i].t);
      if (after && rec->xr[i].store)
         mo_xr_store(rec->xr[i].t);
      else if (after && rec->xr[i].discard) {
         pthread_mutex_lock(&xr->lock);
         xr->mirror_valid = false;
         pthread_mutex_unlock(&xr->lock);
      }
   }
   /* P8: a conversion's stores out to the GPU from this thread (the completion thread's stores are read by passes the
    * submit thread sends; a mutex orders them for processors, not for the GPU) */
   if (rec->nr_xr)
      mm_write_barrier();
}

/* An encoder's note that its pass reads (load) or writes (store) a texture: kept when it is an XR texture over a
 * buffer (or a view of one), with a reference until the command buffer goes. */
static bool
mo_xr_note(NmbEncoder *e, NmbTexture *t, bool load, bool store, bool discard)
{
   NmbTexture *root = mo_xr_root(t);
   if (!root || (!load && !store && !discard))
      return true;
   for (unsigned i = 0; i < e->nr_xr; i++)
      if (e->xr[i].t == root) {
         e->xr[i].load |= load;
         e->xr[i].store |= store;
         e->xr[i].discard |= discard;
         return true;
      }
   struct mmd_xr_use *n = realloc(e->xr, (e->nr_xr + 1) * sizeof(*n));
   if (!n) {
      MMD_REFUSE("mali-metal: out of memory");
      return false;
   }
   e->xr = n;
   mo_hold(&root->refs);
   e->xr[e->nr_xr++] = (struct mmd_xr_use){root, load, store, discard};
   return true;
}

static void
mo_xr_uses_release(struct mmd_xr_use *xr, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      mmd_texture_release(xr[i].t);
   free(xr);
}

static void
mo_xr_free(struct mo_xr *xr)
{
   if (!xr)
      return;
   pthread_mutex_destroy(&xr->lock);
   if (xr->shadow_buf)
      mmd_buffer_release(xr->shadow_buf);
   if (xr->shadow_mem)
      munmap(xr->shadow_mem, xr->shadow_len);
   free(xr->mirror);
   free(xr->dirty);
   free(xr->to_half);
   free(xr->scratch);
   free(xr->zero);
   mo_conv_tex_free(xr->gc);
   free(xr);
}

/* An XR texture over a buffer: a shadow of RGBA16Float in the driver's own memory, the buffer's packed rows converted
 * into it before the first pass that reads it. */
static NmbTexture *
mo_texture_new_xr(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset, uint64_t bytes_per_row,
                  uint64_t alpha_offset, uint64_t alpha_bytes_per_row)
{
   const bool planes = desc->format == 550 || desc->format == 551;
   const uint32_t bpp = mo_xr_bytes_per_pixel(desc->format);
   struct NmbTextureDescriptor held = *desc;
   held.format = mo_held_format(desc->format);
   held.options &= ~0xf0ull; /* the shadow is the driver's memory, whatever storage mode the buffer's texture has */
   if (!mo_texture_desc_ok(&held, false))
      return NULL;
   if (bytes_per_row < desc->width * bpp || bytes_per_row * desc->height > b->length ||
       offset > b->length - bytes_per_row * desc->height || !b->bo.cpu) {
      MMD_REFUSE("mali-metal: an extended-range %llux%llu texture of format %llu at %llu, %llu bytes a row, outside a "
                 "%llu-byte buffer (or one the CPU cannot read)", (unsigned long long)desc->width,
                 (unsigned long long)desc->height, (unsigned long long)desc->format, (unsigned long long)offset,
                 (unsigned long long)bytes_per_row, (unsigned long long)b->length);
      return NULL;
   }
   /* the alpha plane: its rows wide enough, after the colour plane's last byte (Metal's GPU reads the two planes as
    * two; the bridge refuses one that starts inside plane 0), inside the buffer */
   if (planes && (alpha_bytes_per_row < desc->width || alpha_offset < offset + bytes_per_row * (desc->height - 1) +
                  desc->width * bpp || alpha_bytes_per_row * desc->height > b->length ||
                  alpha_offset > b->length - alpha_bytes_per_row * desc->height)) {
      MMD_REFUSE("mali-metal: a two-plane extended-range %llux%llu texture (format %llu) whose alpha plane at %llu, "
                 "%llu bytes a row, overlaps its colour plane at %llu or lies outside a %llu-byte buffer",
                 (unsigned long long)desc->width, (unsigned long long)desc->height, (unsigned long long)desc->format,
                 (unsigned long long)alpha_offset, (unsigned long long)alpha_bytes_per_row,
                 (unsigned long long)offset, (unsigned long long)b->length);
      return NULL;
   }
   pthread_once(&mo_xr_tables_once, mo_xr_tables_make);
   struct mo_xr *xr = calloc(1, sizeof(*xr));
   if (xr)
      xr->mirror = malloc(desc->width * (bpp + (planes ? 1 : 0)) * desc->height);
   const bool gpu_converts = mo_conv_on() && mo_conv_plane_ok(b->bo.gpu + offset, bytes_per_row) &&
                             (!planes || mo_conv_plane_ok(b->bo.gpu + alpha_offset, alpha_bytes_per_row));
   NmbTexture *t = xr && xr->mirror ? mo_shadow_new(b->device, &held, xr, gpu_converts) : NULL;
   if (!t) {
      if (!xr || !xr->mirror)
         MMD_REFUSE("mali-metal: out of memory");
      else
         mm_set_call("texture_new_iosurface");
      mo_xr_free(xr);
      return NULL;
   }
   pthread_mutex_init(&xr->lock, NULL);
   xr->buffer = b;
   xr->cpu = (uint8_t *)b->bo.cpu + offset;
   xr->gpu = b->bo.gpu + offset;
   xr->pitch = bytes_per_row;
   xr->bpp = bpp;
   xr->x6 = desc->format >= 576 && desc->format <= 579;
   /* 577 decodes sRGB; 579 reads code / 1023 as 578 does (the bridge's measurement of Metal), and is written as 578 */
   xr->srgb = desc->format == 553 || desc->format == 555 || desc->format == 551 || desc->format == 577;
   if (planes) {
      xr->alpha_cpu = (uint8_t *)b->bo.cpu + alpha_offset;
      xr->alpha_gpu = b->bo.gpu + alpha_offset;
      xr->alpha_pitch = alpha_bytes_per_row;
   }
   t->xr = xr;
   t->stale = 0; /* the shadow is converted in full before a pass reads it */
   t->desc.format = desc->format;
   return t;
}

/* ---- two-plane YCbCr textures over an IOSurface's planes (N13; the arithmetic in src/ycbcr.h) ------------------ */

static pthread_once_t mo_ycc_tables_once = PTHREAD_ONCE_INIT;

/* Before a pass that reads it: the planes' rows that changed since they were last converted (a luma row, or a chroma
 * row the texel row filters from), into the shadow. */
static void
mo_ycc_load(NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   const struct mo_ycc *y = &xr->ycc;
   const double t0 = mo_now();
   const uint64_t w = t->desc.width, h = t->desc.height, ch = xr->alpha_rows, row = xr->row_bytes,
                  crow = xr->alpha_row_bytes, cw = mo_ycc_cw(y, w);
   pthread_mutex_lock(&xr->lock);
   mo_xr_sync(t->device, xr, h);
   uint8_t *ml = xr->mirror, *mc = xr->mirror + h * row, *dl = xr->dirty, *dc = xr->dirty + h;
   for (uint64_t r = 0; r < h; r++) {
      const uint8_t *src = xr->cpu + r * xr->pitch;
      dl[r] = !xr->mirror_valid || memcmp(ml + r * row, src, row);
      if (dl[r])
         memcpy(ml + r * row, src, row); /* converted from the copy: one consistent row, whatever another process does */
   }
   for (uint64_t r = 0; r < ch; r++) {
      const uint8_t *src = xr->alpha_cpu + r * xr->alpha_pitch;
      dc[r] = !xr->mirror_valid || memcmp(mc + r * crow, src, crow);
      if (dc[r])
         memcpy(mc + r * crow, src, crow);
   }
   unsigned rows = 0;
   uint64_t lo = h, hi = 0;
   for (uint64_t r = 0; r < h; r++) {
      bool d = dl[r];
      if (y->sy) {
         const uint64_t c0 = r / 2, c1 = (r & 1) ? (c0 + 1 < ch ? c0 + 1 : ch - 1) : (c0 ? c0 - 1 : 0);
         d = d || dc[c0] || dc[c1];
      } else
         d = d || dc[r];
      if (!d)
         continue;
      uint16_t *out = (uint16_t *)(mo_texture_cpu(t) + r * t->row_pitch);
      const uint8_t *lrow = ml + r * row;
      lo = r < lo ? r : lo;
      hi = r + 1;
      for (uint64_t x = 0; x < w; x++, out += 4) {
         unsigned cb, cr, rgb[3];
         mo_ycc_chroma(y, mc, crow, cw, ch, x, r, &cb, &cr);
         mo_ycc_texel(y, mo_ycc_code(y, lrow, x), cb, cr, rgb);
         out[0] = xr->to_half[rgb[0]];
         out[1] = xr->to_half[rgb[1]];
         out[2] = xr->to_half[rgb[2]];
         out[3] = 0x3c00; /* alpha 1 */
      }
      rows++;
   }
   mo_shadow_clean(t, lo, hi);
   xr->mirror_valid = true;
   xr->stats.loads++;
   xr->stats.rows_converted += rows;
   xr->stats.load_us += (uint64_t)((mo_now() - t0) * 1e6);
   pthread_mutex_unlock(&xr->lock);
   mo_cpu_note(MO_CPU_LOAD, t0, (uint64_t)rows * t->row_pitch, "YCbCr load", w, h, t->desc.format);
   if (mm_verbose)
      fprintf(mm_verbose_out(), "mali-metal: YCbCr texture %llux%llu fmt %llu: %u rows into its shadow\n",
              (unsigned long long)w, (unsigned long long)h, (unsigned long long)t->desc.format, rows);
}

/* The rows flagged in dirty[0, n) of a plane at gpu, pitch apart, row bytes each: as few ranges as the runs of them,
 * at most cap (past that one range from the first flagged row to the last) */
static unsigned
mo_ycc_runs(const uint8_t *dirty, uint64_t n, uint64_t gpu, uint64_t pitch, uint64_t row, struct mm_range *r,
            unsigned cap)
{
   unsigned k = 0;
   uint64_t first = UINT64_MAX, last = 0;
   for (uint64_t i = 0; i < n;) {
      if (!dirty[i]) {
         i++;
         continue;
      }
      uint64_t j = i;
      while (j < n && dirty[j])
         j++;
      if (first == UINT64_MAX)
         first = i;
      last = j - 1;
      if (k < cap)
         r[k] = (struct mm_range){.gpu = gpu + i * pitch, .size = (j - 1 - i) * pitch + row, .written = true};
      k++;
      i = j;
   }
   if (k > cap) {
      r[0] = (struct mm_range){.gpu = gpu + first * pitch, .size = (last - first) * pitch + row, .written = true};
      k = 1;
   }
   return k;
}

enum { MO_YCC_RUNS = 16 };

/* After a pass that stored it: the shadow into both planes -- each row converted, and written (and its lines cleaned)
 * only where it differs from the mirror, what the planes held as this texture last read or wrote them (every row while
 * the mirror is not valid). A row another process wrote since, while this one neither read nor wrote it, is not
 * rewritten when the pass's row equals the mirror's: an order of two writers that no event or lock gives, which a
 * Metal pass does not give either. The layouts stored (mo_ycc_renders: unpacked, 8 or 10 bits) have every byte of a
 * row's codes covered. A layout no pass stores (a kernel's write of an _sRGB twin, a packed or plane-1 texture: the
 * bridge drops those) leaves the planes and forgets the mirror, so that the next read converts every row again. */
static void
mo_ycc_store(NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   const struct mo_ycc *y = &xr->ycc;
   const double t0 = mo_now();
   const uint64_t w = t->desc.width, h = t->desc.height, ch = xr->alpha_rows, row = xr->row_bytes,
                  crow = xr->alpha_row_bytes, cw = mo_ycc_cw(y, w);
   const unsigned max = (1u << y->bits) - 1;
   pthread_mutex_lock(&xr->lock);
   if (xr->ycc_plane1 || !mo_ycc_renders(y, w, h)) {
      xr->mirror_valid = false;
      pthread_mutex_unlock(&xr->lock);
      return;
   }
   uint8_t *ml = xr->mirror, *mc = xr->mirror + h * row, *dl = xr->dirty, *dc = xr->dirty + h;
   const uint8_t *shadow = mo_texture_cpu(t);
   uint8_t *lout = xr->scratch, *cout = xr->scratch + row;
   const bool valid = xr->mirror_valid;
#define MO_YCC_PX(px, py) ((const uint16_t *)(shadow + (py) * t->row_pitch) + (px) * 4)
#define MO_YCC_KEEP(out, mrow, bytes, flag)                                                                            \
   do {                                                                                                                \
      flag = !valid || memcmp(mrow, out, bytes);                                                                       \
      if (flag)                                                                                                        \
         memcpy(mrow, out, bytes);                                                                                     \
   } while (0)
   if (y->out == MO_YCC_CODES) { /* 4:4:4 only: a texel's Y, Cb, Cr on its own rows */
      for (uint64_t r = 0; r < h; r++) {
         for (uint64_t x = 0; x < w; x++) {
            const uint16_t *p = MO_YCC_PX(x, r);
            unsigned c[3];
            for (unsigned k = 0; k < 3; k++) {
               const float v = mo_half_to_float(p[k]);
               c[k] = v != v ? 0 : (unsigned)floor((double)(v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v) * max + 0.5);
            }
            mo_ycc_put(y, lout, x, c[1]);          /* Y: green */
            mo_ycc_put(y, cout, 2 * x, c[2]);      /* Cb: blue */
            mo_ycc_put(y, cout, 2 * x + 1, c[0]);  /* Cr: red */
         }
         MO_YCC_KEEP(lout, ml + r * row, row, dl[r]);
         MO_YCC_KEEP(cout, mc + r * crow, crow, dc[r]);
      }
   } else {
      int64_t c[3][3], o[3];
      mo_ycc_rows(y, c, o);
      const unsigned tb = y->bits == 8 ? 6 : 4, ts = 26 - tb;
      for (uint64_t r = 0; r < h; r++) {
         for (uint64_t x = 0; x < w; x++) {
            const uint16_t *p = MO_YCC_PX(x, r);
            const int64_t g[3] = {mo_ycc_grid(mo_half_to_float(p[0])), mo_ycc_grid(mo_half_to_float(p[1])),
                                  mo_ycc_grid(mo_half_to_float(p[2]))};
            const int64_t term = (c[0][0] * g[0] + c[0][1] * g[1] + c[0][2] * g[2]) >> ts;
            mo_ycc_put(y, lout, x, mo_ycc_clamp_code(o[0] + ((term + (1 << (tb - 1))) >> tb), max));
         }
         MO_YCC_KEEP(lout, ml + r * row, row, dl[r]);
      }
      const unsigned k = y->sx + y->sy;
      for (uint64_t cy = 0; cy < ch; cy++) {
         for (uint64_t cx = 0; cx < cw; cx++) {
            int64_t sum[2] = {0, 0};
            for (unsigned j = 0; j <= y->sy; j++)
               for (unsigned i = 0; i <= y->sx; i++) {
                  const uint16_t *p = MO_YCC_PX((cx << y->sx) + i, (cy << y->sy) + j);
                  const int64_t g[3] = {mo_ycc_grid(mo_half_to_float(p[0])), mo_ycc_grid(mo_half_to_float(p[1])),
                                        mo_ycc_grid(mo_half_to_float(p[2]))};
                  for (unsigned q = 0; q < 2; q++)
                     sum[q] += (c[q + 1][0] * g[0] + c[q + 1][1] * g[1] + c[q + 1][2] * g[2]) >> ts;
               }
            for (unsigned q = 0; q < 2; q++)
               mo_ycc_put(y, cout, 2 * cx + q,
                          mo_ycc_clamp_code(o[q + 1] + ((sum[q] + ((int64_t)1 << (tb - 1 + k))) >> (tb + k)), max));
         }
         MO_YCC_KEEP(cout, mc + cy * crow, crow, dc[cy]);
      }
   }
#undef MO_YCC_KEEP
#undef MO_YCC_PX
   uint64_t written = 0;
   for (uint64_t r = 0; r < h; r++)
      if (dl[r]) {
         memcpy(xr->cpu + r * xr->pitch, ml + r * row, row);
         written++;
      }
   for (uint64_t r = 0; r < ch; r++)
      if (dc[r]) {
         memcpy(xr->alpha_cpu + r * xr->alpha_pitch, mc + r * crow, crow);
         written++;
      }
   struct mm_gpu *gpu = t->device->gpu;
   unsigned nr = 0;
   if (written) {
      struct mm_range r[2 * MO_YCC_RUNS];
      nr = mo_ycc_runs(dl, h, xr->gpu, xr->pitch, row, r, MO_YCC_RUNS);
      nr += mo_ycc_runs(dc, ch, xr->alpha_gpu, xr->alpha_pitch, crow, r + nr, MO_YCC_RUNS);
      if (xr->buffer->bo.imported && gpu->sync_by_caller && gpu->ops->sync)
         gpu->ops->sync(gpu->impl, r, nr);
   }
   xr->mirror_valid = true;
   xr->stats.stores++;
   xr->stats.rows_stored += written;
   xr->stats.store_ranges += nr;
   xr->stats.store_us += (uint64_t)((mo_now() - t0) * 1e6);
   const bool wc = !xr->shadow_buf;
   pthread_mutex_unlock(&xr->lock);
   mo_cpu_note(MO_CPU_STORE, t0, h * t->row_pitch, "YCbCr store", w, h, t->desc.format);
   if (wc)
      __atomic_fetch_add(&mo_cpu.wc_stores, 1, __ATOMIC_RELAXED);
}

/* A two-plane YCbCr texture of desc over a plane of the surface sp names (the frontend's import of its pages, b), the
 * matrix resolved (mo_ycc_matrix; -1: one Metal does not read): held in an RGBA16Float shadow (src/ycbcr.h). Plane 0
 * reads both planes. Plane 1, as the bridge reads it, of an unpacked surface whose chroma is not halved vertically
 * ('422v', '444f', '_RB4', ...): its codes are the luma, its rows plane 1's, the chroma codes zero; no pass stores it.
 * Refused by name: plane 1 of a 4:2:0 or packed surface, an OSType whose codes are not the format's (bits, packing) or
 * whose chroma plane is coarser than the format's, a matrix Metal does not read, a size other than the surface's, and
 * planes whose rows do not hold their codes, overlap or lie outside the buffer. */
static NmbTexture *
mo_texture_new_ycc(NmbBuffer *b, const struct NmbTextureDescriptor *desc, const struct NmbSurfacePlane *sp, int matrix)
{
   struct mo_ycc y;
   char cc[5];
   mo_ycc_format(desc->format, &y);
   unsigned sbits = 0, ssx = 0, ssy = 0;
   bool spacked = false, video = false;
   const bool known = sp->has_ycbcr && mo_ycc_surface(sp->pixel_format, &sbits, &spacked, &video, &ssx, &ssy);
   const bool plane1 = sp->plane == 1;
   if (!known || sbits != y.bits || spacked != y.packed || (ssx && !y.sx) || (ssy && !y.sy) || sp->plane > 1 ||
       (plane1 && (spacked || ssy)) || matrix < 0) {
      MMD_REFUSE("mali-metal: not supported: a two-plane YCbCr texture (format %llu) over plane %llu of an IOSurface of "
                 "OSType '%s'%s%s%s (N13: plane 0 of a two-plane surface of the format's codes and no coarser chroma, "
                 "or plane 1 of an unpacked one whose chroma is not halved vertically; matrix BT.601, BT.709, BT.2020 "
                 "or SMPTE 240M)", (unsigned long long)desc->format, (unsigned long long)sp->plane,
                 mo_fourcc(sp->pixel_format, cc), sp->has_ycbcr ? "" : " without a second plane",
                 matrix < 0 ? ", matrix " : "", matrix < 0 ? (sp->matrix ? sp->matrix : "?") : "");
      return NULL;
   }
   y.video = video;
   y.matrix = (uint8_t)matrix;
   const uint64_t w = desc->width, h = desc->height, cw = mo_ycc_cw(&y, w), ch = mo_ycc_ch(&y, h);
   const uint64_t row = mo_ycc_row_bytes(&y, w), crow = mo_ycc_row_bytes(&y, 2 * cw);
   const uint64_t lend = sp->offset + sp->bytes_per_row * (h - 1) + row,
                  cend = sp->chroma_offset + sp->chroma_bytes_per_row * (ch - 1) + crow;
   const bool planes_ok = plane1 ? sp->offset == sp->chroma_offset && sp->bytes_per_row == sp->chroma_bytes_per_row
                                 : sp->chroma_bytes_per_row >= crow && cend <= b->length &&
                                      (sp->chroma_offset >= lend || cend <= sp->offset);
   if (!w || !h || w != sp->width || h != sp->height || desc->levels != 1 || sp->bytes_per_row < row ||
       lend > b->length || !b->bo.cpu || !planes_ok) {
      MMD_REFUSE("mali-metal: not supported: a %llux%llu two-plane YCbCr texture (format %llu) over plane %llu of a "
                 "%llux%llu IOSurface of OSType '%s', at %llu (%llu bytes a row), chroma at %llu (%llu bytes a row), in "
                 "a %llu-byte buffer (N13: the surface's size, one level, rows that hold their codes, planes apart and "
                 "inside the buffer)", (unsigned long long)w, (unsigned long long)h, (unsigned long long)desc->format,
                 (unsigned long long)sp->plane, (unsigned long long)sp->width, (unsigned long long)sp->height,
                 mo_fourcc(sp->pixel_format, cc), (unsigned long long)sp->offset,
                 (unsigned long long)sp->bytes_per_row, (unsigned long long)sp->chroma_offset,
                 (unsigned long long)sp->chroma_bytes_per_row, (unsigned long long)b->length);
      return NULL;
   }
   struct NmbTextureDescriptor held = *desc;
   held.format = 115;
   held.options &= ~0xf0ull; /* the shadow is the driver's memory */
   if (!mo_texture_desc_ok(&held, false))
      return NULL;
   pthread_once(&mo_ycc_tables_once, mo_ycc_tables_make);
   struct mo_xr *xr = calloc(1, sizeof(*xr));
   const unsigned den = mo_ycc_den(&y);
   if (xr) {
      xr->mirror = malloc(h * row + ch * crow);
      xr->dirty = malloc(h + ch);
      xr->to_half = malloc((den + 1) * sizeof(uint16_t));
      xr->scratch = malloc(row + crow);
      xr->zero = plane1 ? calloc(1, crow) : NULL;
   }
   const bool mem = xr && xr->mirror && xr->dirty && xr->to_half && xr->scratch && (!plane1 || xr->zero);
   const bool gpu_converts = mo_conv_on() && mo_conv_plane_ok(b->bo.gpu + sp->offset, sp->bytes_per_row) &&
                             (plane1 || mo_conv_plane_ok(b->bo.gpu + sp->chroma_offset, sp->chroma_bytes_per_row));
   NmbTexture *t = mem ? mo_shadow_new(b->device, &held, xr, gpu_converts) : NULL;
   if (!t) {
      if (!mem)
         MMD_REFUSE("mali-metal: out of memory");
      else
         mm_set_call("texture_new_iosurface");
      mo_xr_free(xr);
      return NULL;
   }
   for (unsigned i = 0; i <= den; i++)
      xr->to_half[i] = mo_half_from_float((float)((double)i / den));
   pthread_mutex_init(&xr->lock, NULL);
   xr->buffer = b;
   xr->is_ycc = true;
   xr->ycc = y;
   xr->sp = *sp;
   xr->sp.matrix = NULL;
   xr->matrix = matrix;
   xr->ycc_plane1 = plane1;
   xr->cpu = (uint8_t *)b->bo.cpu + sp->offset;
   xr->gpu = b->bo.gpu + sp->offset;
   xr->pitch = sp->bytes_per_row;
   if (plane1) {
      xr->alpha_cpu = xr->zero; /* every chroma row the one zeroed row */
      xr->alpha_gpu = 0;
      xr->alpha_pitch = 0;
   } else {
      xr->alpha_cpu = (uint8_t *)b->bo.cpu + sp->chroma_offset;
      xr->alpha_gpu = b->bo.gpu + sp->chroma_offset;
      xr->alpha_pitch = sp->chroma_bytes_per_row;
   }
   xr->alpha_rows = ch;
   xr->row_bytes = row;
   xr->alpha_row_bytes = crow;
   t->xr = xr;
   t->stale = 0; /* the shadow is converted in full before a pass reads it */
   t->desc.format = desc->format;
   return t;
}

/* Whether a pass may store into the texture (or view) t: false, refused by name, for a two-plane YCbCr texture whose
 * layout or size no store is defined for (src/ycbcr.h's mo_ycc_renders) */
static bool
mo_ycc_target_ok(NmbTexture *t, unsigned i)
{
   NmbTexture *root = mo_xr_root(t);
   if (!root || !root->xr->is_ycc ||
       (!root->xr->ycc_plane1 && mo_ycc_renders(&root->xr->ycc, root->desc.width, root->desc.height)))
      return true;
   MMD_REFUSE("mali-metal: not supported: rendering into a %llux%llu two-plane YCbCr texture of format %llu%s on colour "
              "attachment %u (N13: the unpacked YCBCR8/10 formats at sizes their chroma blocks tile, and RGB8/10_444_2P; "
              "not the _sRGB twins, the packed or the subsampled code formats, nor a texture over plane 1)", (unsigned long long)root->desc.width,
              (unsigned long long)root->desc.height, (unsigned long long)root->desc.format,
              root->xr->ycc_plane1 ? " over plane 1" : "", i);
   return false;
}

bool
mm_objects_texture_xr(struct NmbTexture *t, void **shadow, uint64_t *shadow_gpu, uint64_t *shadow_pitch,
                      struct mm_xr_stats *stats)
{
   if (!t || !t->xr)
      return false;
   *shadow = mo_texture_cpu(t);
   *shadow_gpu = t->base;
   *shadow_pitch = t->row_pitch;
   pthread_mutex_lock(&t->xr->lock);
   *stats = t->xr->stats;
   pthread_mutex_unlock(&t->xr->lock);
   return true;
}

/* A linear texture over a buffer's bytes: an IOSurface's base and row pitch arrive here. An extended-range format
 * (BGR10_XR, BGRA10_XR) keeps the buffer's packed bytes and is held in a shadow (mo_texture_new_xr). */
NmbTexture *
mmd_texture_new_on_buffer(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset,
                          uint64_t bytes_per_row, bool iosurface)
{
   if (mo_ycc_elsewhere(desc, "texture_new_on_buffer"))
      return NULL;
   if (desc && (desc->format == 550 || desc->format == 551)) {
      MMD_REFUSE("mali-metal: not supported: a two-plane extended-range texture (format %llu) over a buffer or a "
                 "surface without planes (N12: over plane 0 of a two-plane 'b3a8' IOSurface only)",
                 (unsigned long long)desc->format);
      return NULL;
   }
   if (desc && mo_xr_bytes_per_pixel(desc->format))
      return mo_texture_new_xr(b, desc, offset, bytes_per_row, 0, 0);
   if (!mo_texture_desc_ok(desc, false))
      return NULL;
   if (bytes_per_row * desc->height > b->length || offset > b->length - bytes_per_row * desc->height) {
      MMD_REFUSE("mali-metal: a %llux%llu texture at %llu, %llu bytes a row, past a %llu-byte buffer",
                 (unsigned long long)desc->width, (unsigned long long)desc->height, (unsigned long long)offset,
                 (unsigned long long)bytes_per_row, (unsigned long long)b->length);
      return NULL;
   }
   if (b->bo.imported) {
      pthread_mutex_lock(&b->device->imports_lock);
      if (iosurface)
         b->is_iosurface = true;
      else
         __atomic_store_n(&b->cpu_exposed, true, __ATOMIC_RELEASE);
      pthread_mutex_unlock(&b->device->imports_lock);
   }
   return mo_texture_make(b->device, desc, b, b->bo.gpu + offset, bytes_per_row, NULL, false);
}

/* A four-character code as text, for a refusal ('b3a8'); unprintable bytes as '?' */
static const char *
mo_fourcc(uint32_t code, char out[5])
{
   for (unsigned i = 0; i < 4; i++) {
      const char c = (char)(code >> (24 - 8 * i));
      out[i] = c >= 32 && c < 127 ? c : '?';
   }
   out[4] = 0;
   return out;
}

/* newTextureWithDescriptor:iosurface:plane: -- the frontend imports the surface's pages as a no-copy buffer
 * (its base rounded down to a page) and passes the plane's place in it: its offset and bytes a row (and, for a
 * two-plane surface, plane 1's offset and rows, the OSType and the plane index). A texture of a one-plane format over
 * any plane of a planar surface (N12) is that plane's bytes alone: Core Animation samples the planes of a YCbCr
 * surface ('420v', '420f', 'x420', 'xf20') as R8/RG8 (R16/RG16 for the 10-bit ones) textures with its own conversion
 * shaders, and plane 1 of a 'b3a8' as R8; the cache maintenance of a pass covers the plane's rows only. RGB10A8_2P_XR10
 * (550, 551) over plane 0 of a 'b3a8' surface reads both planes (mo_texture_new_xr). A two-plane YCbCr format (500-545,
 * N13: src/ycbcr.h) over plane 0 of a YCbCr or '_RB4' surface reads both planes through an RGBA16Float shadow
 * (mo_texture_new_ycc); the rest of 500-620 is refused by name. */
NmbTexture *
mmd_texture_new_iosurface(NmbBuffer *b, const struct NmbTextureDescriptor *desc, const struct NmbSurfacePlane *sp)
{
   if (!b || !desc || !sp) {
      MMD_REFUSE("mali-metal: an IOSurface texture without a buffer, a descriptor or a plane");
      return NULL;
   }
   char cc[5];
   if (desc->format == 550 || desc->format == 551) {
      if (!sp->has_ycbcr || sp->plane != 0 || sp->pixel_format != 0x62336138 /* 'b3a8' */) {
         MMD_REFUSE("mali-metal: not supported: a two-plane extended-range texture (format %llu) over plane %llu of an "
                    "IOSurface of OSType '%s'%s (N12: plane 0 of a two-plane 'b3a8' surface)",
                    (unsigned long long)desc->format, (unsigned long long)sp->plane, mo_fourcc(sp->pixel_format, cc),
                    sp->has_ycbcr ? "" : " without a second plane");
         return NULL;
      }
      if (!sp->bytes_per_row || sp->bytes_per_row < desc->width * 4) {
         MMD_REFUSE("mali-metal: an IOSurface of %llu bytes a row for a %llu-pixel-wide texture",
                    (unsigned long long)sp->bytes_per_row, (unsigned long long)desc->width);
         return NULL;
      }
      return mo_texture_new_xr(b, desc, sp->offset, sp->bytes_per_row, sp->chroma_offset, sp->chroma_bytes_per_row);
   }
   if (mo_ycc_format(desc->format, NULL))
      return mo_texture_new_ycc(b, desc, sp, mo_ycc_matrix(sp->matrix));
   if ((sp->planar || sp->has_ycbcr) && mo_two_plane_ycbcr(desc->format)) {
      MMD_REFUSE("mali-metal: not supported: a two-plane YCbCr texture (format %llu) over plane %llu of an IOSurface of "
                 "OSType '%s' (N12: a plane as a one-plane format, R8/RG8/R16/RG16)", (unsigned long long)desc->format,
                 (unsigned long long)sp->plane, mo_fourcc(sp->pixel_format, cc));
      return NULL;
   }
   const uint32_t bpp = mo_xr_bytes_per_pixel(desc->format) ? mo_xr_bytes_per_pixel(desc->format)
                                                             : mo_bytes_per_pixel(desc->format);
   if (!sp->bytes_per_row || sp->bytes_per_row < desc->width * bpp) {
      MMD_REFUSE("mali-metal: an IOSurface of %llu bytes a row for a %llu-pixel-wide texture",
                 (unsigned long long)sp->bytes_per_row, (unsigned long long)desc->width);
      return NULL;
   }
   return mmd_texture_new_on_buffer(b, desc, sp->offset, sp->bytes_per_row, true);
}

/* newTextureViewWithPixelFormat:[textureType:levels:slices:] -- the same memory, some of its levels, as a format of the
 * same size; some of an array's slices or a cube's faces as a 2D texture (one) or a 2D array. The view holds its
 * texture until it goes. */
NmbTexture *
mmd_texture_new_view(NmbTexture *t, uint64_t format, uint64_t kind, const uint64_t levels[2], const uint64_t slices[2],
                     bool whole)
{
   if (!t) {
      MMD_REFUSE("mali-metal: a view of no texture");
      return NULL;
   }
   const uint64_t first = whole ? 0 : levels[0], count = whole ? t->desc.levels : levels[1];
   if (t->stencil) {
      /* Depth32Float_Stencil8 (MM_DEPTH): X32_Stencil8 views its Stencil8 half; the whole texture as itself is the
       * texture (one more reference: the same memory, levels and format) */
      if (format == 261 /* MTLPixelFormatX32_Stencil8 */) {
         NmbTexture *v = mmd_texture_new_view(t->stencil, 253, kind, levels, slices, whole);
         if (v)
            v->desc.format = 261;
         return v;
      }
      if (format == 260 && kind == t->desc.type && (whole || (first == 0 && count == t->desc.levels &&
                                                             slices[0] == 0 && slices[1] == 1))) {
         mo_hold(&t->refs);
         return t;
      }
      MMD_REFUSE("mali-metal: not supported: a view as format %llu, levels %llu+%llu of a Depth32Float_Stencil8 texture "
                 "(MM_DEPTH: X32_Stencil8, or the whole texture as itself)", (unsigned long long)format,
                 (unsigned long long)first, (unsigned long long)count);
      return NULL;
   }
   /* held formats (mo_held_format) on both sides of a view: a held format views RGBA16Float memory (a held texture's or
    * an RGBA16Float one's, as the frontend's DEXR does), and a held texture is viewed only as RGBA16Float or held */
   const uint64_t held = mo_held_format(format), memory = mo_texture_format(t);
   const bool held_ok = (held == format || memory == 115) && (memory == t->desc.format || held == 115);
   const uint64_t has = t->desc.type == 3 /* 2DArray */ ? t->desc.array_length : t->desc.type == 5 /* Cube */ ? 6 : 1;
   const bool layered = t->desc.type == 3 || t->desc.type == 5;
   const bool all = whole || (kind == t->desc.type && slices[0] == 0 && slices[1] == has);
   if (!all && !((layered || t->desc.type == 2 /* 2D */) && slices[1] && slices[0] < has && slices[1] <= has - slices[0] &&
                 (kind == 3 || (kind == 2 && slices[1] == 1)))) {
      MMD_REFUSE("mali-metal: not supported: a view of type %llu, slices %llu+%llu of a texture of type %llu, %llu slices "
                 "(a 2D texture, an array or a cube as a 2D texture of one slice or an array of some; others whole)",
                 (unsigned long long)kind, (unsigned long long)slices[0], (unsigned long long)slices[1],
                 (unsigned long long)t->desc.type, (unsigned long long)has);
      return NULL;
   }
   if ((mo_ycc_format(format, NULL) || mo_ycc_format(t->desc.format, NULL)) && format != t->desc.format) {
      /* a converted YCbCr texture as its _sRGB twin (or back), whole: another conversion over the same planes, as the
       * bridge makes it */
      NmbTexture *r = mo_xr_root(t);
      const bool twin = r && r->xr->is_ycc && r == t && whole && (format == t->desc.format + 20 ||
                        format + 20 == t->desc.format) && t->desc.format >= 500 && t->desc.format <= 530 &&
                        format >= 500 && format <= 530 && mo_ycc_format(format, NULL);
      if (!twin) {
         MMD_REFUSE("mali-metal: not supported: a view as format %llu of a texture of format %llu (N13: a two-plane "
                    "YCbCr texture is viewed as its own format, or a converted one whole as its _sRGB twin)",
                    (unsigned long long)format, (unsigned long long)t->desc.format);
         return NULL;
      }
      struct NmbTextureDescriptor vd = t->desc;
      vd.format = format;
      NmbTexture *v = mo_texture_new_ycc((NmbBuffer *)r->xr->buffer, &vd, &r->xr->sp, r->xr->matrix);
      if (!v) {
         mm_set_call("texture_new_view");
         return NULL;
      }
      v->keep = t;
      mo_hold(&t->refs);
      return v;
   }
   uint32_t vbw, vbh, tbw, tbh;
   const uint32_t vbb = mo_block(held, &vbw, &vbh), tbb = mo_block(memory, &tbw, &tbh);
   if ((mo_compressed(format) || mo_compressed(t->desc.format)) && format != t->desc.format) {
      MMD_REFUSE("mali-metal: not supported: a view as format %llu of a texture of format %llu (N11: a compressed "
                 "texture is viewed as its own format only)", (unsigned long long)format,
                 (unsigned long long)t->desc.format);
      return NULL;
   }
   if (!vbb || vbb != tbb || vbw != tbw || vbh != tbh || !held_ok || !count ||
       first >= t->desc.levels || count > t->desc.levels - first) {
      MMD_REFUSE("mali-metal: not supported: a view of levels %llu+%llu as format %llu of a texture of %llu levels "
                 "as format %llu (M2: levels it has, a format of the same size)", (unsigned long long)first,
                 (unsigned long long)count, (unsigned long long)format, (unsigned long long)t->desc.levels,
                 (unsigned long long)t->desc.format);
      return NULL;
   }
   mo_texture_owner(t)->afbc_used = true;
   NmbTexture *v = calloc(1, sizeof(*v));
   if (!v || !(v->image = mm_image_new_slices_view(t->image, held, (unsigned)first, (unsigned)(first + count - 1),
                                                   all ? 0 : (unsigned)slices[0], all ? 0 : (unsigned)slices[1]))) {
      if (v)
         mm_set_call("texture_new_view");
      else
         MMD_REFUSE("mali-metal: out of memory");
      free(v);
      return NULL;
   }
   v->device = t->device;
   v->on = t->on;
   v->base = t->base;
   v->of = t;
   v->first_level = t->first_level + (unsigned)first;
   v->refs = 1;
   mo_hold(&t->refs);
   v->desc = t->desc;
   v->desc.format = format;
   v->desc.levels = count;
   if (!all) {
      v->desc.type = kind;
      v->desc.array_length = slices[1];
   }
   uint32_t w, h, pitch;
   mm_image_level(v->image, 0, &w, &h, NULL, &pitch);
   v->desc.width = w;
   v->desc.height = h;
   v->row_pitch = pitch;
   return v;
}

/* Metal's swizzle of a texture the frontend has just made or taken from its pool: a descriptor's (newTextureWithDescriptor:
 * and its variants, d.swizzle) or a view's (newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:, a view
 * descriptor's). `swizzle` is MTLTextureSwizzleChannels as four bytes, red's lowest; 0x05040302 (or 0) is the identity.
 * Sampling reads through it (mm_image_swizzle); attachments and kernels' writes are unchanged, as in Metal. A texture
 * another object holds (a view of it, or a view that is the texture itself) and a Depth32Float_Stencil8 are refused,
 * since the swizzle would reach them too. Exported beside the ABI: the frontend's dispatch looks it up, and without it
 * (the bridge, an older library) textures read unswizzled as before. */
bool
mm_texture_swizzle(NmbTexture *t, uint64_t swizzle)
{
   if (!t || !t->image) {
      mm_set_call("texture_swizzle");
      mm_set_error("mali-metal: not supported: a swizzle of no texture");
      return false;
   }
   const uint32_t word = swizzle == 0x05040302u ? 0 : (uint32_t)swizzle;
   if (word == t->swizzle)
      return true;
   if ((swizzle >> 32) || t->stencil || t->refs > 1) {
      mm_set_call("texture_swizzle");
      mm_set_error("mali-metal: not supported: swizzle %016llx of a texture %s", (unsigned long long)swizzle,
                   (swizzle >> 32) ? "(not four bytes)" : t->stencil ? "of format Depth32Float_Stencil8" :
                                                                       "another object holds (a view of it)");
      return false;
   }
   if (!mm_image_swizzle(t->image, word)) {
      mm_set_call("texture_swizzle");
      return false;
   }
   t->swizzle = word;
   return true;
}

/* A view made at its first use, kept at *AT; another thread's, where one was there first */
static struct mm_image *
mo_view_keep(struct mm_image **at, struct mm_image *made)
{
   struct mm_image *have = NULL;
   if (__atomic_compare_exchange_n(at, &have, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return made;
   mm_image_destroy(made);
   return have;
}

/* The one level of a render pass attachment: the texture's own image for its level 0, a view made once for another. */
static struct mm_image *
mo_texture_level_image(NmbTexture *t, uint64_t level)
{
   if (level >= t->desc.levels || level >= sizeof(t->level_view) / sizeof(t->level_view[0]))
      return NULL;
   mo_texture_owner(t)->afbc_used = true;
   if (t->desc.levels == 1)
      return t->image;
   struct mm_image *have = __atomic_load_n(&t->level_view[level], __ATOMIC_ACQUIRE);
   return have ? have : mo_view_keep(&t->level_view[level], mm_image_new_view(t->image, 0, (unsigned)level, (unsigned)level));
}

/* The slices a render pass's target or a blit names: an array's, a cube's six faces, one of any other texture */
static unsigned
mo_texture_slices(const NmbTexture *t)
{
   return t->desc.type == 3 /* MTLTextureType2DArray */ ? (unsigned)t->desc.array_length
          : t->desc.type == 5 /* MTLTextureTypeCube */  ? 6
                                                        : 1;
}

/* One slice of one level of a 2D array, or a cube's face, as a render pass's target: a 2D view of that layer, made once
 * (the slice of any other texture is its level's image, slice 0 only) */
static struct mm_image *
mo_texture_slice_image(NmbTexture *t, uint64_t level, uint64_t slice)
{
   const unsigned layers = mo_texture_slices(t);
   if (layers < 2)
      return slice ? NULL : mo_texture_level_image(t, level);
   if (level >= t->desc.levels || slice >= layers)
      return NULL;
   if (!t->layer_view && !(t->layer_view = calloc((size_t)layers * t->desc.levels, sizeof(*t->layer_view))))
      return NULL;
   struct mm_image **v = &t->layer_view[slice * t->desc.levels + level];
   struct mm_image *have = __atomic_load_n(v, __ATOMIC_ACQUIRE);
   return have ? have : mo_view_keep(v, mm_image_new_layer_view(t->image, (unsigned)slice, (unsigned)level));
}

void
mmd_texture_release(NmbTexture *t)
{
   if (!t || !mo_let_go(&t->refs))
      return;
   for (unsigned l = 0; l < sizeof(t->level_view) / sizeof(t->level_view[0]); l++)
      mm_image_destroy(t->level_view[l]);
   if (t->layer_view) {
      for (size_t l = 0; l < (size_t)mo_texture_slices(t) * t->desc.levels; l++)
         mm_image_destroy(t->layer_view[l]);
      free(t->layer_view);
   }
   if (t->of)
      mmd_texture_release(t->of);
   if (t->keep)
      mmd_texture_release(t->keep);
   if (t->stencil)
      mmd_texture_release(t->stencil);
   mo_xr_free(t->xr);
   mm_image_destroy(t->image);
   mm_image_destroy(t->afbc_old);
   mo_heap_drop(&t->heap);
   if (t->bo.size)
      mo_bo_put(t->device, &t->bo);
   free(t);
}

void
mmd_texture_describe(const NmbTexture *t, struct NmbTextureDescriptor *out)
{
   *out = t->desc;
}

/* The CPU address of a texture's memory (a view's: its texture's), NULL for a memoryless one. */
static uint8_t *
mo_texture_cpu(const NmbTexture *t)
{
   if (t->of)
      return mo_texture_cpu(t->of);
   return t->on ? (uint8_t *)t->on->bo.cpu + (t->base - t->on->bo.gpu) : t->bo.cpu;
}

/* A region of a level: inside the level and the caller's bytes; where the level is, its row pitch and (3D) the stride
 * of its z slices. A 1D or 2D texture's region is at z 0, one deep; a 3D one's z slices are bytes_per_image apart in
 * the caller's bytes. A cube's slice is a face (0..5: +X -X +Y -Y +Z -Z), its levels a face stride apart in Mesa's
 * layout. */
static bool
mo_texture_region(const char *call, const NmbTexture *t, const uint64_t region[6], uint64_t level, uint64_t slice,
                  uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length, uint64_t *offset,
                  uint32_t *row_pitch, uint64_t *z_stride)
{
   if (t && mo_texture_owner(t)->stencil) {
      /* Depth32Float_Stencil8 (mo_texture_new_d32s8): two images, not Metal's one memory of the pair */
      MO_REFUSE(call, "mali-metal: not supported: the bytes of a Depth32Float_Stencil8 texture (MM_DEPTH: a "
                "Depth32Float and a Stencil8 image; render into it and sample it)");
      return false;
   }
   if (t && t->desc.type == 4 /* MTLTextureType2DMultisample */) {
      MO_REFUSE(call, "mali-metal: not supported: CPU bytes on a 2DMultisample texture");
      return false;
   }
   if (mo_texture_held(t, call, "the CPU's access to"))
      return false;
   uint32_t bw, bh;
   const uint64_t x = region[0], y = region[1], z = region[2], w = region[3], h = region[4],
                  bb = mo_block(t->desc.format, &bw, &bh);
   /* the caller's bytes: rows of texel blocks (a compressed texture's: rows of its blocks) */
   const uint64_t row = (w + bw - 1) / bw * bb, rows = (h + bh - 1) / bh;
   const uint64_t d = region[5] ? region[5] : 1;
   uint32_t lw = 0, lh = 0, ld = 1;
   *z_stride = 0;
   /* a cube's faces, a 2D array's slices (a view of one slice: that one), Mesa's layers */
   const unsigned layers = mo_texture_slices(t);
   if (level < t->desc.levels) {
      mm_image_level(t->image, (unsigned)level, &lw, &lh, offset, row_pitch);
      mm_image_level_3d(t->image, (unsigned)level, &ld, z_stride);
   }
   const uint64_t image = rows ? bytes_per_row * (rows - 1) + row : 0;
   if (level >= t->desc.levels || slice >= layers || z > ld || d > ld - z || x > lw || w > lw - x || y > lh || h > lh - y ||
       bytes_per_row < row || (d > 1 && bytes_per_image < bytes_per_row * rows) ||
       (h && (d - 1) * bytes_per_image + image > length)) {
      MMD_REFUSE("mali-metal: a texture region outside the texture or its bytes");
      return false;
   }
   if (!mo_block_region(call, t->desc.format, x, y, w, h, lw, lh))
      return false;
   if (mm_image_layers(t->image) > 1) {
      /* the face or slice: Mesa's layout, also with one level (a view of one slice: from its layer) */
      *offset += mm_image_layer_offset(t->image) + slice * mm_image_face_stride(t->image);
      return true;
   }
   if (t->of || t->desc.levels > 1)
      return true;
   *offset = 0; /* one level over a buffer or an IOSurface: the row pitch it was made with */
   *row_pitch = (uint32_t)t->row_pitch;
   return true;
}

bool
mmd_texture_replace(NmbTexture *t, const uint64_t region[6], uint64_t level, uint64_t slice, const void *bytes,
                    uint64_t bytes_per_row, uint64_t bytes_per_image, uint64_t length)
{
   uint64_t offset, zs;
   uint32_t pitch;
   if (!mo_texture_region("texture_replace", t, region, level, slice, bytes_per_row, bytes_per_image, length, &offset,
                          &pitch, &zs))
      return false;
   if (mm_image_is_afbc(t->image)) {
      MMD_REFUSE("mali-metal: replaceRegion: on an AFBC private texture");
      return false;
   }
   uint8_t *dst = mo_texture_cpu(t);
   if (!dst) {
      MMD_REFUSE("mali-metal: replaceRegion: on a memoryless texture");
      return false;
   }
   {
      const NmbTexture *o = mo_texture_owner(t);
      const uint64_t lw = t->desc.width >> level, lh = t->desc.height >> level;
      if (o->desc.type == 2 && region[0] == 0 && region[1] == 0 && region[3] >= (lw ? lw : 1) &&
          region[4] >= (lh ? lh : 1))
         mo_texture_written(t, (unsigned)level); /* every texel of the level: nothing of it to zero */
      else
         mo_texture_fresh(t, (unsigned)level, 1);
   }
   dst += offset;
   uint32_t bw, bh;
   const uint64_t bb = mo_block(t->desc.format, &bw, &bh), depth = region[5] ? region[5] : 1;
   const uint64_t rows = (region[4] + bh - 1) / bh, row = (region[3] + bw - 1) / bw * bb; /* rows of blocks */
   if (region[0] == 0 && row == pitch && bytes_per_row == pitch) {
      const uint64_t dst_y0 = (region[1] / bh) * pitch;
      if (depth == 1 || bytes_per_image == zs) {
         memcpy(dst + region[2] * zs + dst_y0, bytes, depth * rows * pitch);
      } else {
         for (uint64_t z = 0; z < depth; z++)
            memcpy(dst + (region[2] + z) * zs + dst_y0, (const uint8_t *)bytes + z * bytes_per_image, rows * pitch);
      }
   } else {
      for (uint64_t z = 0; z < depth; z++)
         for (uint64_t r = 0; r < rows; r++)
            memcpy(dst + (region[2] + z) * zs + (region[1] / bh + r) * pitch + region[0] / bw * bb,
                   (const uint8_t *)bytes + z * bytes_per_image + r * bytes_per_row, row);
   }
   const NmbTexture *root = t->of ? t->of : t;
   if (root->on && root->on->bo.imported) {
      pthread_mutex_lock(&root->device->imports_lock);
      root->on->cpu_dirty = true;
      root->on->gpu_writes = 0;
      pthread_mutex_unlock(&root->device->imports_lock);
   }
   mm_write_barrier(); /* P8: the rows out to the GPU before another thread commits a pass that reads them */
   return true;
}

bool
mmd_texture_get_bytes(const NmbTexture *t, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image,
                      uint64_t length, const uint64_t region[6], uint64_t level, uint64_t slice)
{
   uint64_t offset, zs;
   uint32_t pitch;
   if (!mo_texture_region("texture_get_bytes", t, region, level, slice, bytes_per_row, bytes_per_image, length,
                          &offset, &pitch, &zs))
      return false;
   const NmbTexture *root = t->of ? t->of : t;
   if (root->on && root->on->bo.imported && t->device->gpu->sync_by_caller && t->device->gpu->ops->sync) {
      const struct mm_range r = {.gpu = root->on->bo.gpu, .size = root->on->bo.size, .written = true};
      t->device->gpu->ops->sync(t->device->gpu->impl, &r, 1);
   }
   if (mm_image_is_afbc(t->image)) {
      MMD_REFUSE("mali-metal: getBytes: on an AFBC private texture");
      return false;
   }
   mo_texture_fresh(t, (unsigned)level, 1);
   const uint8_t *src = mo_texture_cpu(t);
   if (!src) {
      MMD_REFUSE("mali-metal: getBytes: on a memoryless texture");
      return false;
   }
   src += offset;
   uint32_t bw, bh;
   const uint64_t bb = mo_block(t->desc.format, &bw, &bh), depth = region[5] ? region[5] : 1;
   const uint64_t rows = (region[4] + bh - 1) / bh, row = (region[3] + bw - 1) / bw * bb; /* rows of blocks */
   for (uint64_t z = 0; z < depth; z++)
      for (uint64_t r = 0; r < rows; r++)
         memcpy((uint8_t *)bytes + z * bytes_per_image + r * bytes_per_row,
                src + (region[2] + z) * zs + (region[1] / bh + r) * pitch + region[0] / bw * bb, row);
   return true;
}

/* ---- samplers ---------------------------------------------------------------------------------------------- */

/* A sampler through mali-metal/tables (mmt_sampler_translate): filters, mipmaps (nearest or linear between levels,
 * the descriptor's LOD clamps), every address mode with its border colour, compare functions, pixel coordinates.
 * Anisotropy is a ceiling Metal lets a device lower: this G72 (r0p1) is below the revision Mesa's model gives
 * anisotropic filtering (min_rev_anisotropic r0p3), so it samples isotropically, as Panfrost does there.
 * lodAverage is a quality hint for the quad's LOD; it is not honoured. */
/* Bicubic (2) is a filter Apple's GPUs have and this one has not: linear, the nearest it does. RenderBox makes such a
 * sampler with its device and ends the program without one -- iconservicesagent, at every icon it was asked for. */
static uint32_t
mo_filter(uint64_t filter)
{
   return filter == 2 ? 1 : (uint32_t)filter;
}

NmbSampler *
mmd_sampler_new(NmbDevice *d, const struct NmbSamplerDescriptor *desc)
{
   struct mmt_sampler_desc packed;
   if (!desc || desc->min_filter > 2 || desc->mag_filter > 2 || desc->mip_filter > 2 || desc->compare > 7 ||
       !mmt_sampler_translate(mo_filter(desc->min_filter), mo_filter(desc->mag_filter), (uint32_t)desc->mip_filter,
                              (uint32_t)desc->s_address, (uint32_t)desc->t_address, (uint32_t)desc->r_address,
                              (uint32_t)desc->compare, desc->lod_min, desc->lod_max, 0.0f, 1,
                              (uint32_t)desc->border_color, desc->normalized != 0, &packed)) {
      MMD_REFUSE("mali-metal: not supported: this sampler (filters %llu/%llu, mip filter %llu, address %llu/%llu/%llu, "
                 "compare %llu, border colour %llu)", desc ? (unsigned long long)desc->min_filter : 0,
                 desc ? (unsigned long long)desc->mag_filter : 0, desc ? (unsigned long long)desc->mip_filter : 0,
                 desc ? (unsigned long long)desc->s_address : 0, desc ? (unsigned long long)desc->t_address : 0,
                 desc ? (unsigned long long)desc->r_address : 0, desc ? (unsigned long long)desc->compare : 0,
                 desc ? (unsigned long long)desc->border_color : 0);
      return NULL;
   }
   NmbSampler *s = calloc(1, sizeof(*s));
   if (!s || !(s->s = mm_sampler_new_packed(d->dev, packed.opaque))) {
      free(s);
      return NULL;
   }
   return s;
}

void
mmd_sampler_release(NmbSampler *s)
{
   if (!s)
      return;
   mm_sampler_destroy(s->s);
   free(s);
}

/* ---- the library ------------------------------------------------------------------------------------------- */

NmbLibrary *
mmd_library_new(NmbDevice *d, const void *bytes, size_t length, bool air)
{
   NmbLibrary *l = calloc(1, sizeof(*l));
   if (!l) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   l->device = d;
   if (!bytes || length != sizeof(mmd_builtin_magic) - 1 || memcmp(bytes, mmd_builtin_magic, length) != 0) {
      MMD_CALL();
      if (!(l->air = mm_air_library_new(bytes, length, air))) {
         free(l);
         return NULL;
      }
      mm_air_library_set_device(l->air, d->dev);
      mm_set_call(NULL);
   }
   return l;
}

void
mmd_library_release(NmbLibrary *l)
{
   if (l)
      mm_air_library_destroy(l->air);
   free(l);
}

uint32_t
mmd_library_function_count(const NmbLibrary *l)
{
   if (l->air)
      return mm_air_library_count(l->air);
   return sizeof(mmd_builtins) / sizeof(mmd_builtins[0]);
}

size_t
mmd_library_function_name(const NmbLibrary *l, uint32_t index, char *out, size_t size)
{
   if (index >= mmd_library_function_count(l))
      return 0;
   const char *n = l->air ? mm_air_library_name(l->air, index) : mmd_builtins[index].name;
   if (out && size) {
      strncpy(out, n, size - 1);
      out[size - 1] = 0;
   }
   return strlen(n);
}

NmbFunction *
mmd_function_new(NmbLibrary *l, const char *name)
{
   if (l->air) {
      NmbFunction *f = calloc(1, sizeof(*f));
      if (!f) {
         MMD_REFUSE("mali-metal: out of memory");
         return NULL;
      }
      MMD_CALL();
      if (!(f->air = mm_air_function_new(l->air, name))) {
         free(f);
         return NULL;
      }
      mm_set_call(NULL);
      f->type = mm_air_function_type(f->air);
      return f;
   }
   for (uint32_t i = 0; i < mmd_library_function_count(l); i++) {
      if (name && strcmp(name, mmd_builtins[i].name) == 0) {
         NmbFunction *f = calloc(1, sizeof(*f));
         if (!f) {
            MMD_REFUSE("mali-metal: out of memory");
            return NULL;
         }
         f->kind = mmd_builtins[i].kind;
         f->type = mmd_builtins[i].type;
         return f;
      }
   }
   MMD_REFUSE("mali-metal: no function \"%s\" in the library", name ? name : "(null)");
   return NULL;
}

/* newFunctionWithName:constantValues:error: and newFunctionWithDescriptor:error: (its constant values; a specialized
 * name is only a label, and options ask nothing a render function needs here). */
NmbFunction *
mmd_function_new_specialized(NmbLibrary *l, const char *name, const struct NmbConstant *constants, uint32_t count)
{
   if (!l->air) {
      MMD_REFUSE("mali-metal: not supported: function constants for the built-in functions");
      return NULL;
   }
   if (count > 256) {
      MMD_REFUSE("mali-metal: not supported: %u function constant values", count);
      return NULL;
   }
   struct mm_function_constant *v = calloc(count ? count : 1, sizeof(*v));
   NmbFunction *f = calloc(1, sizeof(*f));
   if (!v || !f) {
      free(v);
      free(f);
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   for (uint32_t i = 0; i < count; i++) {
      const struct NmbConstant *c = &constants[i];
      if (c->length > sizeof(v[i].bytes) || (c->length && !c->bytes) || c->index > UINT32_MAX || c->type > UINT32_MAX) {
         MMD_REFUSE("mali-metal: not supported: function constant %u (%llu bytes of type %llu)", i,
                    (unsigned long long)c->length, (unsigned long long)c->type);
         free(v);
         free(f);
         return NULL;
      }
      v[i].index = (uint32_t)c->index;
      v[i].name = c->name;
      v[i].type = (uint32_t)c->type;
      if (c->length)
         memcpy(v[i].bytes, c->bytes, c->length);
   }
   MMD_CALL();
   f->air = mm_air_function_specialize(l->air, name, v, count);
   free(v);
   if (!f->air) {
      free(f);
      return NULL;
   }
   mm_set_call(NULL);
   f->type = mm_air_function_type(f->air);
   return f;
}

NmbFunction *
mmd_function_new_with_descriptor(NmbLibrary *l, const char *name, const char *specialized_name, uint64_t options,
                                 const struct NmbConstant *constants, uint32_t count, bool has_constants)
{
   if (options & ~1ull) { /* MTLFunctionOptionCompileToBinary: compiled at pipeline creation anyway */
      MMD_REFUSE("mali-metal: not supported: function options 0x%llx", (unsigned long long)options);
      return NULL;
   }
   NmbFunction *f = has_constants ? mmd_function_new_specialized(l, name, constants, count) : mmd_function_new(l, name);
   if (f && f->air && specialized_name)
      mm_air_function_set_link_name(f->air, specialized_name);
   return f;
}

void
mmd_function_release(NmbFunction *f)
{
   if (f)
      mm_air_function_destroy(f->air);
   free(f);
}

uint64_t
mmd_function_type(const NmbFunction *f)
{
   return f->type;
}

const struct mm_air_function *
mm_function_air(const struct NmbFunction *f)
{
   return f ? f->air : NULL;
}

/* ---- render pipelines -------------------------------------------------------------------------------------- */

/* The texture slots a function declares texture3d (its AIR resources' type names): their empty slots get the 3D null
 * image. */
static uint32_t
mo_textures_named(const struct mm_air_function *fn, const char *name, const char *name2)
{
   struct mm_air_binding b[96];
   const unsigned n = mm_air_function_bindings(fn, b, sizeof(b) / sizeof(b[0]));
   uint32_t mask = 0;
   for (unsigned i = 0; i < n; i++)
      if (b[i].kind == 1 && b[i].index < MM_MAX_TEXTURES && b[i].type_name &&
          (strstr(b[i].type_name, name) || (name2 && strstr(b[i].type_name, name2))))
         mask |= 1u << b[i].index;
   return mask;
}

static uint32_t
mo_textures_3d(const struct mm_air_function *fn)
{
   return mo_textures_named(fn, "texture3d", NULL);
}

/* ... and texturecube (depthcube): their empty slots get the cube null image, a CUBE descriptor as the function's
 * sample instruction has (Bifrost's cube coordinates select a face of the descriptor's six) */
static uint32_t
mo_textures_cube(const struct mm_air_function *fn)
{
   return mo_textures_named(fn, "texturecube", "depthcube");
}

/* The function's own samplers, packed as an API sampler would be from the same values (mmd_sampler_new). */
static bool
mo_samplers_make(NmbDevice *d, const char *call, const struct mm_air_function *fn, struct mo_samplers *out)
{
   memset(out, 0, sizeof(*out));
   if (!fn)
      return true; /* a built-in function: what it samples, the encoder binds */
   struct mm_own_sampler st[MM_MAX_SAMPLERS];
   uint32_t own = 0;
   if (!mm_air_function_samplers(fn, &out->api, &own, st)) {
      mm_set_call(call);
      return false;
   }
   for (unsigned i = 0; i < MM_MAX_SAMPLERS; i++) {
      if (!(own & (1u << i)))
         continue;
      struct mmt_sampler_desc packed;
      const struct mm_own_sampler *o = &st[i];
      if (!mmt_sampler_translate(mo_filter(o->min_filter), mo_filter(o->mag_filter), o->mip_filter, o->address[0], o->address[1],
                                 o->address[2], o->compare, o->lod_min, o->lod_max, 0.0f, o->max_anisotropy,
                                 o->border_color, o->normalized, &packed) ||
          !(out->own[i] = mm_sampler_new_packed(d->dev, packed.opaque))) {
         MO_REFUSE(call, "mali-metal: not supported: the function's own sampler %u (filters %u/%u/%u, address "
                   "%u/%u/%u, compare %u, border %u)", i, o->min_filter, o->mag_filter, o->mip_filter, o->address[0],
                   o->address[1], o->address[2], o->compare, o->border_color);
         return false;
      }
   }
   out->filler = mm_sampler_new(d->dev, 0, 0, 0, 0);
   return out->filler != NULL;
}

static void
mo_samplers_free(struct mo_samplers *s)
{
   for (unsigned i = 0; i < MM_MAX_SAMPLERS; i++)
      mm_sampler_destroy(s->own[i]);
   mm_sampler_destroy(s->filler);
   memset(s, 0, sizeof(*s));
}

/* The samplers a draw or dispatch hands the encoder: the bound ones, the function's own at theirs, the filler at
 * every other index -- one the function never names (Bifrost counts as many samplers as textures), and one it names
 * that the application left unbound (Metal does not ask for a sampler the function does not use; one it does use
 * reads with the filler's nearest-filtered clamp, as a texture slot left empty reads mo_null_image). */
static void
mo_samplers_bind(const struct mo_samplers *s, struct mm_sampler *const bound[MM_MAX_TEXTURES],
                 struct mm_sampler *out[MM_MAX_SAMPLERS], uint32_t n)
{
   for (uint32_t i = 0; i < n; i++)
      out[i] = s->own[i] ? s->own[i] : i < MM_MAX_TEXTURES && bound[i] ? bound[i] : s->filler;
}

#define MO_MAX_LINKED 16

/* A stage's linked functions (functions and privateFunctions) as the AIR functions the compile links by name: each
 * a visible function of a library mali-metal read, MM_VISIBLE on. Binary functions and groups (function pointer
 * tables filled at pipeline time) are refused by name. */
static bool
mo_linked(const struct NmbLinkedFunctions *l, const struct mm_air_function **out, uint32_t *count)
{
   *count = 0;
   if (!l->function_count && !l->private_function_count && !l->binary_function_count && !l->group_count)
      return true;
   if (!mm_switch_visible()) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline with linked functions (MM_VISIBLE=1 "
                 "links them)");
      return false;
   }
   if (l->binary_function_count || l->group_count) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline with linked %s",
                l->binary_function_count ? "binary functions" : "function groups");
      return false;
   }
   for (unsigned k = 0; k < 2; k++) {
      NmbFunction *const *fns = k ? l->private_functions : l->functions;
      const uint32_t n = k ? l->private_function_count : l->function_count;
      for (uint32_t i = 0; i < n; i++) {
         const NmbFunction *f = fns[i];
         if (!f || !f->air || mm_air_function_type(f->air) != 5 /* MTLFunctionTypeVisible */) {
            MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a linked function that is not a visible function "
                       "of an AIR library (%s)", f && f->air ? mm_air_function_name(f->air) : "built-in");
            return false;
         }
         if (*count == MO_MAX_LINKED) {
            MO_REFUSE("render_pipeline_new", "mali-metal: not supported: more than %u linked functions", MO_MAX_LINKED);
            return false;
         }
         out[(*count)++] = f->air;
      }
   }
   return true;
}

static NmbRenderPipeline *
mo_render_pipeline(NmbDevice *d, const struct NmbRenderPipelineDescriptor *desc)
{
   if (!desc->vertex) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline without a vertex function");
      return NULL;
   }
   /* No fragment function: nothing goes to the colour attachments, depth and stencil are the primitives' own (RenderBox's
    * path_edges, the lines of a shape too complex for its other ways: without it Settings' Wi-Fi, Bluetooth and Battery
    * icons had nothing on them). With rasterization off besides, a vertex function run for what it writes to buffers. */
   static const NmbFunction nothing = {.kind = MM_FS_NOTHING, .type = 2};
   const NmbFunction *fragment = desc->fragment ? desc->fragment : &nothing;
   if (!desc->fragment && !desc->rasterization) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline that rasterizes nothing (a vertex "
                "function alone)");
      return NULL;
   }
   for (unsigned i = MM_MAX_COLORS; i < 8; i++) {
      if (desc->colors[i].format) {
         MO_REFUSE("render_pipeline_new", "mali-metal: not supported: colour attachment %u (M2: 0..%u)", i, MM_MAX_COLORS - 1);
         return NULL;
      }
   }
   /* MM_DEPTH=1: depth and stencil attachments (off: the refusal below, as before) */
   const bool zs_on = mm_switch_depth();
   const bool has_zs = desc->depth_format || desc->stencil_format;
   bool any_color = false;
   for (unsigned i = 0; i < MM_MAX_COLORS; i++)
      any_color |= desc->colors[i].format != 0;
   /* none at all (no colour, depth or stencil attachment): a pipeline for passes of no attachments, whose fragments
    * write buffers and textures only */
   if (!desc->colors[0].format && !(zs_on && has_zs) && (any_color || has_zs)) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline without colour attachment 0");
      return NULL;
   }
   /* MM_MSAA=1: rasterSampleCount reaches the encoder, which takes 4 and refuses any other count by name (off: the
    * refusal below, as before) */
   const bool msaa_on = mm_switch_msaa();
   if ((has_zs && !zs_on) || (desc->samples > 1 && !msaa_on)) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: this render pipeline (M2: no depth/stencil, one sample)");
      return NULL;
   }
   /* MM_VISIBLE: linked functions, the visible functions a stage calls by name (RenderBox's custom_blend) */
   const struct mm_air_function *vs_linked[MO_MAX_LINKED], *fs_linked[MO_MAX_LINKED];
   uint32_t vs_linked_count = 0, fs_linked_count = 0;
   if (!mo_linked(&desc->vertex_linked, vs_linked, &vs_linked_count) ||
       !mo_linked(&desc->fragment_linked, fs_linked, &fs_linked_count))
      return NULL;
   /* Depth32Float_Stencil8 (260) is its two halves (mo_texture_new_d32s8): Depth32Float for depth, Stencil8 for stencil */
   const uint64_t z_format = desc->depth_format == 260 ? 252 : desc->depth_format;
   const uint64_t s_format = desc->stencil_format == 260 ? 253 : desc->stencil_format;
   if (has_zs && ((z_format && mm_zs_format_kind(z_format) != 1) || (s_format && mm_zs_format_kind(s_format) != 2))) {
      MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline with depth attachment format %llu and "
                "stencil attachment format %llu (MM_DEPTH: depth is Depth16Unorm 250, Depth32Float 252 or "
                "Depth32Float_Stencil8 260, stencil is Stencil8 253 or Depth32Float_Stencil8 260; Depth24Unorm_Stencil8 "
                "255 is not taken)",
                (unsigned long long)desc->depth_format, (unsigned long long)desc->stencil_format);
      return NULL;
   }
   if (!desc->colors[0].format) {
      for (unsigned i = 1; i < MM_MAX_COLORS; i++) {
         if (desc->colors[i].format) {
            MO_REFUSE("render_pipeline_new", "mali-metal: not supported: a render pipeline with colour attachment %u and not 0", i);
            return NULL;
         }
      }
   }
   struct mm_pipeline_desc pd = {
      .vs = desc->vertex->kind,
      .fs = fragment->kind,
      .vs_air = desc->vertex->air,
      .fs_air = fragment->air,
      .vs_linked = vs_linked,
      .fs_linked = fs_linked,
      .vs_linked_count = vs_linked_count,
      .fs_linked_count = fs_linked_count,
      .solid_color = {1, 1, 1, 1},
      .conv = fragment->conv,
      .depth_format = z_format,
      .stencil_format = s_format,
      .sample_count = desc->samples > 1 ? (desc->samples > UINT32_MAX ? UINT32_MAX : (uint32_t)desc->samples) : 1,
      .alpha_to_coverage = desc->alpha_to_coverage != 0,
   };
   /* Blending through mali-metal/tables, per attachment: the fixed-function unit's equation, or a blend shader where
    * v6 needs one (MIN/MAX, a constant colour, a target format the tile buffer cannot blend). */
   for (unsigned i = 0; i < MM_MAX_COLORS; i++) {
      const struct NmbColorAttachment *c = &desc->colors[i];
      if (!c->format)
         continue;
      struct mmt_pixel_format_info fi;
      struct mmt_blend_result br;
      const uint64_t format = mo_pipeline_format(c->format);
      if (format > UINT32_MAX || !mmt_pixel_format((uint32_t)format, &fi) || !fi.supported || !fi.render_target) {
         MO_REFUSE("render_pipeline_new", "mali-metal: not supported: colour format %llu on attachment %u (%s)",
                    (unsigned long long)c->format, i, fi.reason ? fi.reason : "not a colour render target");
         return NULL;
      }
      if (c->write_mask > 0xf ||
          !mmt_blend_translate(c->blending != 0, (uint32_t)c->rgb_operation, (uint32_t)c->source_rgb,
                               (uint32_t)c->destination_rgb, (uint32_t)c->alpha_operation, (uint32_t)c->source_alpha,
                               (uint32_t)c->destination_alpha, desc->fragment ? (uint32_t)c->write_mask : 0,
                               fi.blendable_hw, false, &br)) {
         MO_REFUSE("render_pipeline_new", "mali-metal: a blend state outside Metal's values on attachment %u (operations %llu/%llu, "
                    "factors %llu %llu %llu %llu, mask %llu)", i, (unsigned long long)c->rgb_operation,
                    (unsigned long long)c->alpha_operation, (unsigned long long)c->source_rgb,
                    (unsigned long long)c->destination_rgb, (unsigned long long)c->source_alpha,
                    (unsigned long long)c->destination_alpha, (unsigned long long)c->write_mask);
         return NULL;
      }
      pd.color_formats[i] = format;
      if (br.needs_shader) {
         /* v6's fixed-function unit cannot (br.reason): a blend shader of Metal's equation, made with the pipeline */
         pd.blend[i] = (struct mm_blend_state){
            .set = true, .shader = true, .color_mask = br.mali_color_mask,
            .metal = {(uint8_t)c->rgb_operation, (uint8_t)c->source_rgb, (uint8_t)c->destination_rgb,
                      (uint8_t)c->alpha_operation, (uint8_t)c->source_alpha, (uint8_t)c->destination_alpha}};
         continue;
      }
      pd.blend[i] = (struct mm_blend_state){.set = true, .equation = br.equation_word, .color_mask = br.mali_color_mask,
                                            .opaque = br.opaque, .load_destination = br.load_destination,
                                            .alpha_zero_nop = br.alpha_zero_nop, .alpha_one_store = br.alpha_one_store};
   }
   NmbRenderPipeline *rp = calloc(1, sizeof(*rp));
   if (!rp) {
      MO_REFUSE("render_pipeline_new", "mali-metal: out of memory");
      return NULL;
   }
   /* Metal's vertex buffer indices (0..30) folded onto the encoder's four buffer slots, in first-use order. */
   if (desc->vertex_inputs) {
      for (unsigned i = 0; i < 31; i++) {
         const struct NmbVertexAttribute *a = &desc->attributes[i];
         if (!a->format)
            continue;
         if (i >= 8 || a->buffer >= 31) {
            MO_REFUSE("render_pipeline_new", "mali-metal: not supported: vertex attribute %u on buffer %llu (M0: attributes 0..7)", i,
                       (unsigned long long)a->buffer);
            goto fail;
         }
         const struct NmbVertexLayout *lay = &desc->layouts[a->buffer];
         if (lay->step_function != 1 /* per vertex */ || lay->stride == 0) {
            MO_REFUSE("render_pipeline_new", "mali-metal: not supported: vertex buffer %llu's step function %llu (M0: per vertex)",
                       (unsigned long long)a->buffer, (unsigned long long)lay->step_function);
            goto fail;
         }
         unsigned slot = 0;
         while (slot < rp->slots && rp->slot_buffer[slot] != a->buffer)
            slot++;
         if (slot == rp->slots) {
            if (rp->slots == 4) {
               MO_REFUSE("render_pipeline_new", "mali-metal: not supported: more than four vertex buffers");
               goto fail;
            }
            rp->slot_buffer[rp->slots++] = (uint32_t)a->buffer;
            pd.buffer_stride[slot] = (uint32_t)lay->stride;
         }
         pd.attributes[i] = (struct mm_vertex_attribute){(uint32_t)a->format, (uint32_t)a->offset, slot};
         pd.attribute_count = i + 1 > pd.attribute_count ? i + 1 : pd.attribute_count;
      }
   }
   mm_set_call("render_pipeline_new");
   if (!(rp->p = mm_pipeline_new(d->dev, &pd)))
      goto fail;
   const struct mm_air_function *stage_fn[2] = {desc->vertex->air, fragment->air};
   mm_pipeline_vs_counts(rp->p, &rp->stages[0].tex_count, &rp->stages[0].samp_count);
   mm_pipeline_counts(rp->p, &rp->stages[1].tex_count, &rp->stages[1].samp_count);
   for (unsigned s = 0; s < 2; s++) {
      rp->stages[s].d3 = mo_textures_3d(stage_fn[s]);
      rp->stages[s].cube = mo_textures_cube(stage_fn[s]);
      if (!mo_samplers_make(d, "render_pipeline_new", stage_fn[s], &rp->stages[s].samplers))
         goto fail;
   }
   mm_set_call(NULL);
   return rp;
fail:
   for (unsigned s = 0; s < 2; s++)
      mo_samplers_free(&rp->stages[s].samplers);
   mm_pipeline_destroy(rp->p);
   free(rp);
   return NULL;
}

/* newRenderPipelineStateWithDescriptor: -- timed for nmb_device_work_stats (count, total, longest, failed). */
NmbRenderPipeline *
mmd_render_pipeline_new(NmbDevice *d, const struct NmbRenderPipelineDescriptor *desc)
{
   const double t0 = mo_now();
   NmbRenderPipeline *rp = mo_render_pipeline(d, desc);
   mo_count_pipeline(d, t0, rp != NULL);
   return rp;
}

/* MTLPipelineOptionFailOnBinaryArchiveMiss (0x4) with archives listed: the pipeline is made when everything it needs
 * is in the shader cache (which keeps what Metal's archives would: every compiled function, by content), and missed
 * otherwise -- nil and an error, as Metal's miss, a failure and not a refusal. Metal and metal2vulkan ignore the
 * option when no archive is listed; so does this. N7.1 (10 Dec): CoreAnimation asks each pipeline with 0x4 first and,
 * on a miss, again without it (the journal's pairs); a few (its generic precompiled ones) it asks only with 0x4 and
 * goes on without them. */
static bool
mo_archive_lookup_only(const struct NmbPipelineOptions *options)
{
   return options && (options->flags & 4 /* MTLPipelineOptionFailOnBinaryArchiveMiss */) && options->archive_count;
}

static void
mo_archive_missed(const char *call, const struct NmbPipelineOptions *options)
{
   char why[256]; /* mm_set_error writes the buffer mm_last_error reads */
   snprintf(why, sizeof(why), "%s", mm_last_error());
   MO_REFUSE(call, "mali-metal: a binary archive miss (pipeline options 0x%llx: not "
             "in the shader cache; %s)", (unsigned long long)options->flags, why);
}

/* newRenderPipelineStateWithDescriptor:options:...: the reflection options ask nothing the ABI returns. */
NmbRenderPipeline *
mmd_render_pipeline_new_with_options(NmbDevice *d, const struct NmbRenderPipelineDescriptor *desc,
                                     const struct NmbPipelineOptions *options)
{
   if (!mo_archive_lookup_only(options))
      return mmd_render_pipeline_new(d, desc);
   mm_set_cache_only(true);
   NmbRenderPipeline *rp = mmd_render_pipeline_new(d, desc);
   const bool missed = mm_cache_only_missed();
   mm_set_cache_only(false);
   if (!rp && missed)
      mo_archive_missed("render_pipeline_new_with_options", options);
   return rp;
}

void
mmd_render_pipeline_release(NmbRenderPipeline *rp)
{
   if (!rp)
      return;
   mm_pipeline_destroy(rp->p);
   for (unsigned s = 0; s < 2; s++)
      mo_samplers_free(&rp->stages[s].samplers);
   free(rp);
}

/* ---- queues and command buffers ---------------------------------------------------------------------------- */

/* A queue's two threads (mo_submit_thread, mo_complete_thread) run the command buffers' handlers: the scheduled ones on
 * the submit thread, the completed ones on the completion thread. A handler may release its command buffer (Core
 * Animation's completed handler drops the frontend's last reference to it, and so to its queue and device, every
 * frame), commit another, wait for one, or release the queue or the device; none of that may wait for the thread it
 * runs on. P1 (10 Dec, the first native backboardd): the completed handler's release waited for that handler to
 * return, the queue stopped, and backboardd's render thread waited for "scheduled" for good. So: a command buffer
 * released before it finished is destroyed by the completion thread once its handlers return; a queue whose last
 * reference goes on one of its own threads is freed by the last of them to leave; a device released while a queue
 * lives goes with the last queue; and a wait from a queue thread for its own queue's command buffers waits only for
 * what the other thread can still bring about (mo_wait_own), never for itself. */
enum mo_role { MO_ROLE_NONE, MO_ROLE_SUBMIT, MO_ROLE_COMPLETE };
enum { MO_SCHEDULED, MO_COMPLETED, MO_FINISHED }; /* what a wait waits for (mo_reached) */
static _Thread_local NmbQueue *mo_tls_queue;  /* the queue whose thread this is */
static _Thread_local enum mo_role mo_tls_role;
static _Thread_local uint64_t mo_tls_ticket;  /* the command buffer that thread is working on */

/* What a queue thread is doing (the watchdog's report) */
enum mo_state { MO_IDLE, MO_FLOW_WAIT, MO_SUBMITTING, MO_EVENT_WAIT, MO_GPU_WAIT, MO_SCHEDULED_HANDLERS,
                MO_COMPLETED_HANDLERS, MO_WAITING_OWN };
static const char *const mo_state_names[] = {
   "idle", "waiting for the completion thread to retire command buffers", "submitting passes",
   "waiting for an event", "waiting for the GPU", "running scheduled handlers", "running completed handlers",
   "waiting, in a handler, for a command buffer of its own queue"};

unsigned mm_queue_mutation;
static unsigned mo_queues_alive;

unsigned
mm_queues_alive(void)
{
   return __atomic_load_n(&mo_queues_alive, __ATOMIC_SEQ_CST);
}

static uint64_t
mo_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* pthread_cond_timedwait for at most rel_ns (Darwin has no pthread_condattr_setclock: its relative wait instead) */
static void
mo_cond_wait_ns(pthread_cond_t *c, pthread_mutex_t *m, uint64_t rel_ns)
{
#ifdef __APPLE__
   struct timespec ts = {(time_t)(rel_ns / 1000000000ull), (long)(rel_ns % 1000000000ull)};
   pthread_cond_timedwait_relative_np(c, m, &ts);
#else
   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);
   uint64_t ns = (uint64_t)ts.tv_nsec + rel_ns % 1000000000ull;
   ts.tv_sec += (time_t)(rel_ns / 1000000000ull + ns / 1000000000ull);
   ts.tv_nsec = (long)(ns % 1000000000ull);
   pthread_cond_timedwait(c, m, &ts);
#endif
}

static void
mo_state(NmbQueue *q, enum mo_role role, enum mo_state state, uint64_t ticket)
{
   const uint64_t now = mo_now_ns();
   __atomic_store_n(&q->state[role], (int)state, __ATOMIC_RELAXED);
   __atomic_store_n(&q->state_ticket[role], ticket, __ATOMIC_RELAXED);
   __atomic_store_n(&q->state_since[role], now, __ATOMIC_RELAXED);
   __atomic_store_n(&q->progress, now, __ATOMIC_RELEASE);
}

static void
mo_queue_free(NmbQueue *q)
{
   NmbDevice *d = q->device;
   pthread_mutex_destroy(&q->lock);
   pthread_cond_destroy(&q->sub_cond);
   pthread_cond_destroy(&q->cmp_cond);
   pthread_cond_destroy(&q->idle_cond);
   free(q);
   __atomic_sub_fetch(&mo_queues_alive, 1, __ATOMIC_SEQ_CST);
   mo_device_queue_gone(d);
}

/* A queue thread leaves its loop: when the queue's last reference went on one of its threads (self_reap), the last
 * thread out frees it. */
static void
mo_thread_leaves(NmbQueue *q)
{
   pthread_mutex_lock(&q->lock);
   const bool reap = --q->threads_alive == 0 && q->self_reap;
   pthread_cond_broadcast(&q->idle_cond);
   pthread_mutex_unlock(&q->lock);
   if (reap)
      mo_queue_free(q);
}

static void
mo_queue_unref(NmbQueue *q)
{
   if (!q)
      return;
   pthread_mutex_lock(&q->lock);
   const bool last = --q->refs == 0;
   const bool started = q->threads_started;
   const bool own = mo_tls_queue == q;
   if (last && started) {
      q->stopping = true;
      q->self_reap = own && !(mm_queue_mutation & MM_QM_UNREF_JOINS);
      pthread_cond_broadcast(&q->sub_cond);
      pthread_cond_broadcast(&q->cmp_cond);
   }
   if (last && started && own && (mm_queue_mutation & MM_QM_UNREF_JOINS)) {
      /* the mutation twin: wait for the threads to leave as a join would, this one included (it never does) */
      while (q->threads_alive)
         pthread_cond_wait(&q->idle_cond, &q->lock);
   }
   pthread_mutex_unlock(&q->lock);
   if (!last)
      return;
   if (started && own) {
      /* a handler dropped the last reference: this thread cannot join itself; the threads free the queue as they go */
      pthread_detach(q->sub_thread);
      pthread_detach(q->cmp_thread);
      return;
   }
   if (started) {
      pthread_join(q->sub_thread, NULL);
      pthread_join(q->cmp_thread, NULL);
   }
   mo_queue_free(q);
}

NmbQueue *
mmd_queue_new(NmbDevice *d)
{
   NmbQueue *q = calloc(1, sizeof(*q));
   if (!q) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   q->device = d;
   q->refs = 1;
   pthread_mutex_init(&q->lock, NULL);
   pthread_cond_init(&q->sub_cond, NULL);
   pthread_cond_init(&q->cmp_cond, NULL);
   pthread_cond_init(&q->idle_cond, NULL);
   pthread_mutex_lock(&d->life_lock);
   d->live_queues++;
   pthread_mutex_unlock(&d->life_lock);
   __atomic_add_fetch(&mo_queues_alive, 1, __ATOMIC_SEQ_CST);
   return q;
}

void
mmd_queue_release(NmbQueue *q)
{
   mo_queue_unref(q);
}

NmbCommandBuffer *
mmd_command_buffer_new(NmbQueue *q)
{
   NmbCommandBuffer *cb = calloc(1, sizeof(*cb));
   if (!cb) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   pthread_mutex_lock(&q->lock);
   q->refs++;
   pthread_mutex_unlock(&q->lock);
   cb->queue = q;
   cb->t_new = mo_now();
   memset(&mo_tls_costs, 0, sizeof(mo_tls_costs)); /* (what this thread's calls cost from here to the commit) */
   pthread_mutex_init(&cb->lock, NULL);
   pthread_cond_init(&cb->done, NULL);
   return cb;
}

static void
mo_cb_destroy(NmbCommandBuffer *cb)
{
   if (cb->open)
      mmd_encoder_discard(cb->open);
   /* a command buffer that completed (status 4: every job done, none faulted or timed out) or was never committed gives
    * its passes' buffers to the device's cache; one that errored gives them back to the kernel */
   const bool gpu_done = cb->status == 4 || cb->status < 2;
   for (unsigned i = 0; i < cb->nr_passes; i++) {
      mm_pass_destroy_done(cb->passes[i].pass, gpu_done);
      mo_xr_uses_release(cb->passes[i].xr, cb->passes[i].nr_xr);
   }
   free(cb->passes);
   free(cb->blits);
   free(cb->conv);
   mo_encoder_destroy(cb->free_enc);
   pthread_mutex_destroy(&cb->lock);
   pthread_cond_destroy(&cb->done);
   NmbQueue *q = cb->queue;
   free(cb);
   mo_queue_unref(q);
}

static void mo_wait_watched(NmbCommandBuffer *cb, int what);

/* A command buffer still running is not freed under the GPU. Released on a queue thread (a handler: its own, or
 * another command buffer's), it is marked and the completion thread destroys it once its completed handlers have
 * returned: that thread may be this one. From any other thread the release waits for it to finish, so what its handlers
 * use may go when the release returns; that wait is watched (mo_wait_watched).
 * WAIT false is for a caller whose handlers hold what they use: one still running is only marked, and one that finished
 * goes to the completion thread too (q->ended): its passes' buffers go back to the cache one by one, a third of a
 * millisecond of the window server's drawing thread at each picture, which released the picture before. */
static void
mo_cb_release(NmbCommandBuffer *cb, bool wait)
{
   if (!cb)
      return;
   if (cb->committed) {
      NmbQueue *q = cb->queue;
      if (wait && !mo_tls_queue)
         mo_wait_watched(cb, MO_FINISHED);
      pthread_mutex_lock(&cb->lock);
      while (!cb->finished && (mm_queue_mutation & MM_QM_RELEASE_WAITS)) /* the twin: before P1's fix */
         pthread_cond_wait(&cb->done, &cb->lock);
      const bool later = !cb->finished;
      cb->released = later;
      pthread_mutex_unlock(&cb->lock);
      if (later)
         return;
      if (!wait && mo_tls_queue != q) {
         pthread_mutex_lock(&q->lock);
         const bool there = q->threads_started; /* (the command buffer holds the queue: they stay) */
         if (there) {
            cb->qnext = q->ended;
            q->ended = cb;
            pthread_cond_signal(&q->cmp_cond);
         }
         pthread_mutex_unlock(&q->lock);
         if (there)
            return;
      }
   }
   mo_cb_destroy(cb);
}

void
mmd_command_buffer_release(NmbCommandBuffer *cb)
{
   mo_cb_release(cb, true);
}

void
mmd_command_buffer_release_later(NmbCommandBuffer *cb)
{
   mo_cb_release(cb, false);
}

bool
mmd_command_buffer_on_completed(NmbCommandBuffer *cb, void (*handler)(void *context), void *context)
{
   if (cb->committed || cb->nr_on_completed == 4) {
      MMD_REFUSE("mali-metal: a completion handler after commit (or a fifth one)");
      return false;
   }
   cb->on_completed[cb->nr_on_completed] = handler;
   cb->on_completed_ctx[cb->nr_on_completed++] = context;
   return true;
}

/* Imported memory (IOSurfaces, no-copy buffers: cacheable pages the Mali does not snoop) around one pass: before the
 * submit every range it uses is cleaned (what the processors wrote reaches memory) and invalidated; after the wait the
 * ranges it wrote are invalidated (the processors read what the GPU wrote, not lines they held). DC CIVAC from EL0 runs
 * at about 10 GB/s on iOS 27 (N1e: 128 KiB in 13 us), so a full-screen target costs about half a millisecond a side. */
static int
mo_cmp_range(const void *a, const void *b)
{
   const struct mm_range *ra = a, *rb = b;
   return ra->gpu < rb->gpu ? -1 : ra->gpu > rb->gpu ? 1 : 0;
}

/* Maintains imported memory once for a whole contiguous GPU segment `[first, end)`: skips non-imported device buffers,
 * merges duplicate/overlapping ranges across passes in the segment, skips pre-submit clean on >= 1 MiB IOSurface
 * buffers that have no CPU writes since their last clean, and skips post-wait invalidate on IOSurface render targets
 * that are never CPU-exposed (getBytes invalidates on demand) once the GPU has written them MO_GPU_ONLY_AFTER times.
 *
 * N13, the post-wait side: another process reads some of the IOSurfaces this one renders with its CPU -- a screenshot
 * (a new surface the render server draws the display into, which SpringBoard encodes), a scene snapshot, a widget's
 * archive -- and calls nothing here. The Mali writes memory past the processors' caches; a line of the surface any
 * processor still holds (the kernel's zero fill of new pages, a reader's earlier read, a prefetch) would be read
 * instead of what the GPU wrote. DC CIVAC by address is broadcast to the inner-shareable domain and the caches are
 * physically tagged, so the writer's invalidate after the wait is the one that serves every reader: Apple's readers
 * (coherent GPUs) never do their own. The bridge invalidates every written surface after completion, but for one the
 * GPU has written more than 4 times in a row with no seed change (SWEET_MTL2_FLUSH=2: the swap chain, Core Animation's
 * own targets), then only every 64th time. Here: the first MO_GPU_ONLY_AFTER segments that write an IOSurface import
 * (since its import, or since this process wrote it) invalidate what they wrote; later ones do not -- the display's
 * swap-chain surfaces, written every frame, pay nothing in the steady state. (The bridge's every-64th refresh is left
 * out: a reader of a surface written for the 70th time gains nothing from a refresh at the 64th.) */
enum { MO_GPU_ONLY_AFTER = 4 };
static void
mo_sync_segment_run(NmbCommandBuffer *cb, struct mm_gpu *gpu, unsigned first, unsigned end, bool after)
{
   if (!gpu->sync_by_caller || !gpu->ops->sync || first >= end)
      return;
   NmbDevice *d = cb->queue->device;
   pthread_mutex_lock(&d->imports_lock);
   const bool has_imports = d->imports_head != NULL;
   pthread_mutex_unlock(&d->imports_lock);
   if (!has_imports)
      return;

   struct mm_range stack_in[64], stack_out[64];
   struct mm_range *in = stack_in, *out = stack_out;
   unsigned cap_in = 64, nr_in = 0, cap_out = 64, nr_out = 0;
   bool all = false;

   for (unsigned p = first; p < end && !all; p++) {
      const struct mm_range *ranges;
      bool pass_all = false;
      const unsigned n = mm_pass_uses(cb->passes[p].pass, &ranges, &pass_all);
      if (pass_all) {
         all = true;
         break;
      }
      for (unsigned i = 0; i < n; i++) {
         if (after && !ranges[i].written)
            continue;
         if (nr_in == cap_in) {
            const unsigned ncap = cap_in * 2;
            struct mm_range *g = in == stack_in ? malloc(ncap * sizeof(*g)) : realloc(in, ncap * sizeof(*g));
            if (!g) {
               all = true;
               break;
            }
            if (in == stack_in)
               memcpy(g, stack_in, nr_in * sizeof(*g));
            in = g;
            cap_in = ncap;
         }
         in[nr_in++] = ranges[i];
      }
   }
   if (all) {
      gpu->ops->sync(gpu->impl, NULL, 0);
      pthread_mutex_lock(&d->imports_lock);
      for (NmbBuffer *b = d->imports_head; b; b = b->imp_next) {
         mo_sync_why_add(d, after ? MM_SYNC_AFTER_ALL : MM_SYNC_BEFORE_ALL, b->bo.size, NULL);
         if (!after && b->is_iosurface && !b->cpu_exposed && b->length >= (1u << 20))
            b->cpu_dirty = false;
      }
      pthread_mutex_unlock(&d->imports_lock);
      if (in != stack_in)
         free(in);
      return;
   }
   if (!nr_in)
      return;

   qsort(in, nr_in, sizeof(*in), mo_cmp_range);
   unsigned merged = 0;
   for (unsigned i = 0; i < nr_in; i++) {
      if (merged && in[i].gpu <= in[merged - 1].gpu + in[merged - 1].size) {
         const uint64_t hi_prev = in[merged - 1].gpu + in[merged - 1].size;
         const uint64_t hi_cur = in[i].gpu + in[i].size;
         if (hi_cur > hi_prev)
            in[merged - 1].size = hi_cur - in[merged - 1].gpu;
         in[merged - 1].written |= in[i].written;
         mm_range_take_why(&in[merged - 1], &in[i]);
      } else {
         in[merged++] = in[i];
      }
   }

   pthread_mutex_lock(&d->imports_lock);
   for (NmbBuffer *b = d->imports_head; b; b = b->imp_next) {
      const bool iosurface_only = b->is_iosurface && !b->cpu_exposed;
      if (b->bo.kernel_syncs)
         continue;
      /* P7: a shadow's CPU writes are cleaned by the load that makes them; what a pass wrote is invalidated, always */
      if (b->shadow && (!after || mm_shadow_mutation == 2))
         continue;
      if (after ? iosurface_only && b->gpu_writes >= MO_GPU_ONLY_AFTER
                : (iosurface_only && b->length >= (1u << 20) && !b->cpu_dirty))
         continue;
      const uint64_t blo = b->bo.gpu, bhi = b->bo.gpu + b->bo.size;
      const unsigned why = !b->is_iosurface ? (after ? MM_SYNC_AFTER_PLAIN : MM_SYNC_BEFORE_PLAIN)
                           : b->cpu_exposed ? (after ? MM_SYNC_AFTER_EXPOSED : MM_SYNC_BEFORE_EXPOSED)
                           : after          ? MM_SYNC_AFTER_FIRST_WRITES
                           : b->length < (1u << 20) ? MM_SYNC_BEFORE_SMALL
                                                    : MM_SYNC_BEFORE_DIRTY;
      uint64_t why_bytes = 0, best_bytes = 0;
      struct mm_range best = {0};
      bool used = false;
      for (unsigned i = 0; i < merged; i++) {
         const uint64_t lo = in[i].gpu > blo ? in[i].gpu : blo;
         const uint64_t hi_r = in[i].gpu + in[i].size;
         const uint64_t hi = hi_r < bhi ? hi_r : bhi;
         if (lo >= hi)
            continue;
         /* the missed-write tests' twin: P10's way, a texture over a plain import cleaned only the first time */
         if (mm_tex_once_mutation && !after && !b->is_iosurface && in[i].kind == MM_USE_TEXTURE && b->tex_synced)
            continue;
         if (mm_tex_once_mutation && !after && !b->is_iosurface && in[i].kind == MM_USE_TEXTURE)
            b->tex_synced = true;
         used = true;
         why_bytes += hi - lo;
         if (hi - lo > best_bytes) {
            best_bytes = hi - lo;
            best = in[i];
            best.size = hi - lo; /* (its bytes in this buffer) */
         }
         if (nr_out == cap_out) {
            const unsigned ncap = cap_out * 2;
            struct mm_range *g = out == stack_out ? malloc(ncap * sizeof(*g)) : realloc(out, ncap * sizeof(*g));
            if (!g) {
               pthread_mutex_unlock(&d->imports_lock);
               gpu->ops->sync(gpu->impl, NULL, 0);
               if (in != stack_in)
                  free(in);
               if (out != stack_out)
                  free(out);
               return;
            }
            if (out == stack_out)
               memcpy(g, stack_out, nr_out * sizeof(*g));
            out = g;
            cap_out = ncap;
         }
         out[nr_out++] = (struct mm_range){.gpu = lo, .size = hi - lo, .written = in[i].written};
      }
      if (used)
         mo_sync_why_add(d, why, why_bytes, &best);
      if (used && !after && iosurface_only && b->length >= (1u << 20))
         b->cpu_dirty = false;
      if (used && after && iosurface_only)
         b->gpu_writes++;
   }
   pthread_mutex_unlock(&d->imports_lock);

   if (nr_out)
      gpu->ops->sync(gpu->impl, out, nr_out);
   if (in != stack_in)
      free(in);
   if (out != stack_out)
      free(out);
}

/* P10b: the time a command buffer's submit thread spends cleaning before its submits (cb->sync_ms) */
static void
mo_sync_segment(NmbCommandBuffer *cb, struct mm_gpu *gpu, unsigned first, unsigned end, bool after)
{
   const double t0 = after ? 0 : mo_now();
   mo_sync_segment_run(cb, gpu, first, end, after);
   if (!after)
      cb->sync_ms += (mo_now() - t0) * 1e3;
}

/* The completion thread: one per committed command buffer in M0 (M1: one per queue, waiting on the kernel's
 * job-done events). It submits the passes in order, waits for each, then runs the handlers. */
/* What the GPU left in a pass's job headers (MM_VERBOSE=1, mmtest --verbose): the phone's first runs said nothing. */
static void
mo_report_chain(const struct mm_pass *pass, const char *name, uint64_t first)
{
   struct mm_job_report jobs[64];
   const unsigned n = first ? mm_pass_job_reports(pass, first, jobs, 64) : 0;
   if (!first)
      fprintf(mm_verbose_out(), "mali-metal:   %s chain: none\n", name);
   for (unsigned j = 0; j < n; j++)
      fprintf(mm_verbose_out(), "mali-metal:   %s job %u at 0x%llx: type %u index %u, exception status 0x%02x (%s), first incomplete "
              "task %u, fault pointer 0x%llx\n", name, j, (unsigned long long)jobs[j].gpu, jobs[j].type, jobs[j].index,
              jobs[j].exception, mm_exception_name(jobs[j].exception), jobs[j].first_incomplete,
              (unsigned long long)jobs[j].fault);
}

static int mo_hang_reported; /* mm_pass_hang_report: the first unfinished pass of the process */

void
mm_hang_report_rearm(void)
{
   __atomic_store_n(&mo_hang_reported, 0, __ATOMIC_SEQ_CST);
}

static void
mo_report_pass(unsigned i, const struct mmd_pass *rec, bool submitted, uint64_t seqno, int waited)
{
   struct mm_pass_stats st;
   struct mm_rt_report rt;
   mm_pass_get_stats(rec->pass, &st);
   fprintf(mm_verbose_out(), "mali-metal: pass %u: %u draws, %u jobs; submit %s, seqno %llu; wait -> %d (0 done, 1 timed out, -1 "
           "failed)\n", i, st.draws, st.jobs, submitted ? "ok" : "FAILED", (unsigned long long)seqno, waited);
   if (mm_pass_rt_report(rec->pass, 0, &rt))
      fprintf(mm_verbose_out(), "mali-metal:   fbd 0x%llx: rt0 base 0x%llx, row stride %u, write enable %d, writeback format %u, "
              "internal format %u\n", (unsigned long long)st.fbd, (unsigned long long)rt.base, rt.row_stride,
              rt.write_enable, rt.writeback_format, rt.internal_format);
   mo_report_chain(rec->pass, "vertex/tiler", rec->vtc_jc);
   mo_report_chain(rec->pass, "fragment", rec->frag_jc);
   mm_pass_dump(rec->pass, mm_verbose_out());
   mm_verbose_check();
}

/* Whether a job of the pass did not complete. Only where the GPU writes the headers: the fake GPU runs nothing. */
static bool
mo_pass_faulted(const struct mmd_pass *rec, bool fake)
{
   if (fake)
      return false;
   return (rec->vtc_jc && mm_pass_chain_faulted(rec->pass, rec->vtc_jc)) ||
          (rec->frag_jc && mm_pass_chain_faulted(rec->pass, rec->frag_jc));
}

static double
mo_now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void mo_event_set(NmbEvent *ev, uint64_t value);

static bool mo_blit_run(NmbDevice *d, const struct mmd_blit_op *op);

/* What was recorded at pass boundary `at` (before pass `at`, after pass `at` - 1): event signals and waits and blits,
 * in the order recorded. False when a blit failed (its error is the command buffer's). */
static bool
mo_event_ops(NmbCommandBuffer *cb, unsigned at)
{
   unsigned i = 0, j = 0;
   while (i < cb->nr_event_ops || j < cb->nr_blits) {
      const bool ev = j == cb->nr_blits || (i < cb->nr_event_ops && cb->event_ops[i].seq < cb->blits[j].seq);
      if (!ev) {
         const struct mmd_blit_op *b = &cb->blits[j++];
         if (b->at == at && !mo_blit_run(cb->queue->device, b)) {
            snprintf(cb->error, sizeof(cb->error), "%s", mm_last_error());
            return false;
         }
         continue;
      }
      const struct mmd_event_op *op = &cb->event_ops[i++];
      if (op->at != at)
         continue;
      if (op->signal) {
         mo_event_set(op->event, op->value);
      } else {
         NmbQueue *q = cb->queue;
         if (mo_tls_queue == q)
            mo_state(q, mo_tls_role, MO_EVENT_WAIT, cb->ticket);
         pthread_mutex_lock(&op->event->lock);
         while (op->event->value < op->value)
            pthread_cond_wait(&op->event->changed, &op->event->lock);
         pthread_mutex_unlock(&op->event->lock);
         if (mo_tls_queue == q)
            mo_state(q, mo_tls_role, MO_SUBMITTING, cb->ticket);
      }
   }
   return true;
}

/* Scheduled, once: Metal's "handed to the GPU". The frontend's commitAndWaitUntilSubmitted -- Core Animation's server
 * commits a frame with it and only then names the surface in its swap -- is a commit and a wait for this, and the
 * kernel's present waits for the chains queued when the swap came (PRESENT.md: the GPU queue's last chain number). So it
 * comes once the last pass is submitted: every earlier pass is done by then (they run one at a time), the last is in the
 * kernel's queue, and the present waits for it. Before M4 it came before the first submit, and a swap could name a
 * surface none of whose passes the kernel had yet. It comes earlier only where waiting longer could deadlock: before a
 * wait for an event (the CPU may signal it once this command buffer is scheduled). Scheduled handlers still run before
 * the completed ones. */
static void
mo_scheduled(NmbCommandBuffer *cb)
{
   pthread_mutex_lock(&cb->lock);
   const bool already = cb->sched_started;
   cb->sched_started = true;
   if (!already && cb->status < 3)
      cb->status = 3; /* scheduled */
   if (!already && mm_timing_mutation != 1)
      cb->t_sched = mo_now();
   pthread_mutex_unlock(&cb->lock);
   if (already)
      return;
   NmbQueue *q = cb->queue;
   const bool own = mo_tls_queue == q;
   if (own && cb->nr_on_scheduled)
      mo_state(q, mo_tls_role, MO_SCHEDULED_HANDLERS, cb->ticket);
   for (unsigned i = 0; i < cb->nr_on_scheduled; i++)
      cb->on_scheduled[i](cb->on_scheduled_ctx[i]);
   pthread_mutex_lock(&cb->lock);
   cb->scheduled = true;
   pthread_cond_broadcast(&cb->done);
   pthread_mutex_unlock(&cb->lock);
   if (own)
      mo_state(q, mo_tls_role, MO_SUBMITTING, cb->ticket);
}

/* an event wait recorded at AT (before pass AT; at nr_passes, after the last) */
static bool
mo_waits_at(const NmbCommandBuffer *cb, unsigned at)
{
   for (unsigned i = 0; i < cb->nr_event_ops; i++)
      if (cb->event_ops[i].at == at && !cb->event_ops[i].signal)
         return true;
   return false;
}

static bool
mo_has_ops_at(const NmbCommandBuffer *cb, unsigned at)
{
   for (unsigned i = 0; i < cb->nr_event_ops; i++)
      if (cb->event_ops[i].at == at)
         return true;
   for (unsigned i = 0; i < cb->nr_blits; i++)
      if (cb->blits[i].at == at)
         return true;
   return false;
}

static bool
mo_pass_has_xr_write(const struct mmd_pass *rec)
{
   for (unsigned i = 0; i < rec->nr_xr; i++)
      if (rec->xr[i].store || rec->xr[i].discard)
         return true;
   return false;
}

static bool
mo_cb_needs_sync_steps(const NmbCommandBuffer *cb)
{
   if (cb->nr_event_ops || cb->nr_blits)
      return true;
   for (unsigned i = 0; i < cb->nr_passes; i++)
      if (mo_pass_has_xr_write(&cb->passes[i]))
         return true;
   return false;
}

/* P8: a command buffer whose only steps are event signals (no wait, no blit, no XR write) needs nothing from the CPU
 * between its passes: it goes as a plain one, and the completion thread sets its events once its passes are done, in
 * order, before the flow lets a later synced command buffer start. Run synced (P7's, MM_QM_SIGNALS_SYNCED), the submit
 * thread waited for every earlier command buffer and then for this one's GPU work before it took the next: the next
 * frame's commitAndWaitUntilSubmitted waited for it. */
static bool
mo_cb_signals_only(const NmbCommandBuffer *cb)
{
   if ((mm_queue_mutation & MM_QM_SIGNALS_SYNCED) || !cb->nr_event_ops || cb->nr_blits)
      return false;
   for (unsigned i = 0; i < cb->nr_event_ops; i++)
      if (!cb->event_ops[i].signal)
         return false;
   for (unsigned i = 0; i < cb->nr_passes; i++)
      if (mo_pass_has_xr_write(&cb->passes[i]))
         return false;
   return true;
}

int mm_pass_checks = -1;

static bool
mo_pass_checks_on(void)
{
   if (mm_verbose)
      return true;
   int c = __atomic_load_n(&mm_pass_checks, __ATOMIC_RELAXED);
   if (c < 0) {
      const char *v = getenv("MM_PASS_CHECKS");
      c = v && v[0] && v[0] != '0' ? 1 : 0;
      __atomic_store_n(&mm_pass_checks, c, __ATOMIC_RELAXED);
   }
   return c != 0;
}

/* Submits pass `i` into the kernel's queue after any XR shadow load. */
/* P3: passes whose job headers read differently from what the encoder wrote: before the submit, after the wait */
static uint64_t mo_changed_before_submit, mo_changed_while_queued;
static unsigned mo_changed_logged;

static void
mo_pass_changed(const struct mmd_pass *rec, unsigned i, const NmbCommandBuffer *cb, bool queued)
{
   if (!mo_pass_checks_on())
      return;
   char first[320];
   const unsigned n = mm_pass_check_jobs(rec->pass, first, sizeof(first));
   if (!n)
      return;
   __atomic_fetch_add(queued ? &mo_changed_while_queued : &mo_changed_before_submit, 1, __ATOMIC_RELAXED);
   if (__atomic_fetch_add(&mo_changed_logged, 1, __ATOMIC_RELAXED) < 20)
      mm_log("mali-metal: pass memory changed %s: pass %u of %u of command buffer %llu, %u job headers: %s",
             queued ? "while queued (read after the wait)" : "between the pass's end and its submit", i, cb->nr_passes,
             (unsigned long long)cb->ticket, n, first);
}

void
mm_objects_pass_changes(uint64_t *before_submit, uint64_t *while_queued)
{
   if (before_submit)
      *before_submit = __atomic_load_n(&mo_changed_before_submit, __ATOMIC_RELAXED);
   if (while_queued)
      *while_queued = __atomic_load_n(&mo_changed_while_queued, __ATOMIC_RELAXED);
}

static bool
mo_submit_pass(NmbCommandBuffer *cb, struct mm_gpu *gpu, unsigned i, uint64_t *seqno)
{
   if (mm_verbose) { /* N1d: what the headers say before the GPU has them (pan_jc_add_job leaves status 0) */
      mo_report_chain(cb->passes[i].pass, "before the submit: vertex/tiler", cb->passes[i].vtc_jc);
      mo_report_chain(cb->passes[i].pass, "before the submit: fragment", cb->passes[i].frag_jc);
   }
   mo_xr_pass(&cb->passes[i], false);
   mo_pass_changed(&cb->passes[i], i, cb, false);
   if (!(gpu->ops->give ? gpu->ops->give(gpu->impl, cb->passes[i].pass, cb->passes[i].vtc_jc, cb->passes[i].frag_jc, seqno)
                        : gpu->ops->submit(gpu->impl, cb->passes[i].vtc_jc, cb->passes[i].frag_jc, seqno))) {
      snprintf(cb->error, sizeof(cb->error), "%s", mm_last_error());
      if (mm_verbose)
         mo_report_pass(i, &cb->passes[i], false, 0, -2);
      return false;
   }
   return true;
}

/* Waits once for a segment `[first, end)` whose passes chained in the kernel's queue, then syncs written ranges,
 * updates XR shadows, and checks every submitted pass's job headers for faults. */
static uint64_t
mo_retire_passes(NmbCommandBuffer *cb, struct mm_gpu *gpu, bool fake, unsigned first, unsigned end, uint64_t last_seqno,
                 bool has_seqno, uint64_t status, bool *hang_logged)
{
   int waited = 0;
   if (has_seqno && !(mm_queue_mutation & MM_QM_SKIP_GPU_WAIT)) {
      waited = gpu->ops->wait(gpu->impl, last_seqno, UINT64_MAX);
      if (waited != 0 && status == 4) {
         snprintf(cb->error, sizeof(cb->error), "%s", mm_last_error());
         status = 5;
      }
   }
   if (has_seqno && waited == 0 && status == 4)
      mo_sync_segment(cb, gpu, first, end, true);
   for (unsigned i = first; i < end; i++) {
      mo_pass_changed(&cb->passes[i], i, cb, true);
      if (has_seqno && waited == 0 && status == 4)
         mo_xr_pass(&cb->passes[i], true);
      if (mm_verbose)
         mo_report_pass(i, &cb->passes[i], true, i + 1 == end ? last_seqno : 0, i + 1 == end ? waited : 0);
      if (status == 4 && mo_pass_faulted(&cb->passes[i], fake)) {
         snprintf(cb->error, sizeof(cb->error), "mali-metal: a job of pass %u did not complete (the hang report says which)",
                  i);
         status = 5;
      }
      if (status == 5 && has_seqno && !*hang_logged &&
          __atomic_fetch_add(&mo_hang_reported, 1, __ATOMIC_SEQ_CST) < mm_switch_hang_reports()) {
         *hang_logged = true;
         char what[96];
         snprintf(what, sizeof(what), "pass %u of %u of command buffer %llu", i, cb->nr_passes,
                  (unsigned long long)cb->ticket);
         mm_log("mali-metal: hang: %s (wait -> %d): %s", what, waited, cb->error);
         mm_pass_hang_report(cb->passes[i].pass, what, cb->passes[i].vtc_jc, cb->passes[i].frag_jc);
      }
   }
   return status;
}

/* P10b: a finished command buffer with passes, for the frame timing line (mm_objects_frame_timing) */
unsigned mm_timing_mutation;
unsigned mm_tex_once_mutation;

static float
mo_ms_clamp(double ms)
{
   return ms > 0 ? (float)ms : 0.0f;
}

static void
mo_frame_record(NmbDevice *d, NmbCommandBuffer *cb)
{
   const double done = mo_now();
   pthread_mutex_lock(&cb->lock);
   const double wait = cb->wait;
   pthread_mutex_unlock(&cb->lock);
   const double sched = cb->t_sched ? cb->t_sched : done;
   const double start = cb->gpu_start && cb->gpu_start <= sched ? cb->gpu_start : sched;
   const double commit = cb->t_commit ? cb->t_commit : start;
   struct mm_frame_record r = {0};
   r.ms[MM_FT_ENCODE] = mo_ms_clamp((commit - cb->t_new) * 1e3);
   r.ms[MM_FT_QUEUED] = mo_ms_clamp((start - commit) * 1e3);
   r.ms[MM_FT_SYNC] = mo_ms_clamp(cb->sync_ms);
   r.ms[MM_FT_SUBMIT] = mo_ms_clamp((sched - start) * 1e3 - cb->sync_ms);
   r.passes = cb->nr_passes < 65535 ? (uint16_t)cb->nr_passes : 65535;
   r.ms[MM_FT_GPU] = mo_ms_clamp((done - sched) * 1e3);
   r.ms[MM_FT_TOTAL] = mo_ms_clamp((done - cb->t_new) * 1e3);
   r.ms[MM_FT_INTERVAL] = mo_ms_clamp(cb->interval * 1e3);
   r.ms[MM_FT_WAIT] = mo_ms_clamp(wait);
   r.ms[MM_FT_CREATE] = mo_ms_clamp(cb->costs.create);
   r.ms[MM_FT_IMPORT] = mo_ms_clamp(cb->costs.import);
   r.ms[MM_FT_COMPILE] = mo_ms_clamp(cb->costs.compile);
   r.creates = cb->costs.creates < 65535 ? (uint16_t)cb->costs.creates : 65535;
   r.imports = cb->costs.imports < 65535 ? (uint16_t)cb->costs.imports : 65535;
   r.compiles = cb->costs.compiles < 65535 ? (uint16_t)cb->costs.compiles : 65535;
   pthread_mutex_lock(&d->stats_lock);
   if (d->ft_n == d->ft_cap && d->ft_cap < 4096) {
      const unsigned cap = d->ft_cap ? d->ft_cap * 2 : 256;
      struct mm_frame_record *g = realloc(d->ft, cap * sizeof(*g));
      if (g) {
         d->ft = g;
         d->ft_cap = cap;
      }
   }
   if (d->ft_n < d->ft_cap)
      d->ft[d->ft_n++] = r;
   else
      d->ft_dropped++;
   pthread_mutex_unlock(&d->stats_lock);
}

static int
mo_cmp_float(const void *a, const void *b)
{
   const float x = *(const float *)a, y = *(const float *)b;
   return x < y ? -1 : x > y;
}

void
mm_objects_frame_timing(NmbDevice *d, struct mm_frame_timing *out, bool reset)
{
   memset(out, 0, sizeof(*out));
   pthread_mutex_lock(&d->stats_lock);
   const unsigned n = d->ft_n;
   struct mm_frame_record *r = n ? malloc(n * sizeof(*r)) : NULL;
   if (r)
      memcpy(r, d->ft, n * sizeof(*r));
   if (reset)
      d->ft_n = 0;
   pthread_mutex_unlock(&d->stats_lock);
   if (!r)
      return;
   out->n = n;
   float *v = malloc(n * sizeof(*v));
   for (unsigned k = 0; v && k < MM_FT_PHASES; k++) {
      for (unsigned i = 0; i < n; i++)
         v[i] = r[i].ms[k];
      qsort(v, n, sizeof(*v), mo_cmp_float);
      out->p50[k] = v[n / 2];
      out->p95[k] = v[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1];
      out->max[k] = v[n - 1];
   }
   free(v);
   uint16_t *pc = malloc(n * sizeof(*pc));
   if (pc) {
      for (unsigned i = 0; i < n; i++)
         pc[i] = r[i].passes;
      for (unsigned i = 1; i < n; i++) /* (insertion sort: a few hundred) */
         for (unsigned j = i; j > 0 && pc[j - 1] > pc[j]; j--) {
            const uint16_t t = pc[j];
            pc[j] = pc[j - 1];
            pc[j - 1] = t;
         }
      out->passes_p50 = pc[n / 2];
      out->passes_max = pc[n - 1];
      free(pc);
   }
   for (unsigned i = 0; i < n; i++) {
      const float iv = r[i].ms[MM_FT_INTERVAL];
      if (iv <= 0)
         continue; /* (the first since the device was made) */
      const double refreshes = iv / (1000.0 / 60.0);
      out->vsyncs[refreshes < 0.5 ? 0 : refreshes < 1.5 ? 1 : refreshes < 2.5 ? 2 : 3]++;
      /* the slowest three gaps, longest first */
      unsigned at = out->nslow < 3 ? out->nslow : 3;
      while (at > 0 && out->slow[at - 1].ms[MM_FT_INTERVAL] < iv)
         at--;
      if (at < 3) {
         const unsigned last = out->nslow < 3 ? out->nslow : 2;
         for (unsigned j = last; j > at; j--)
            out->slow[j] = out->slow[j - 1];
         out->slow[at] = r[i];
         if (out->nslow < 3)
            out->nslow++;
      }
   }
   free(r);
}

const char *const mm_ft_names[MM_FT_PHASES] = {
   [MM_FT_ENCODE] = "new to commit",
   [MM_FT_QUEUED] = "queued",
   [MM_FT_SYNC] = "cache sync",
   [MM_FT_SUBMIT] = "submits",
   [MM_FT_GPU] = "scheduled to done",
   [MM_FT_TOTAL] = "new to done",
   [MM_FT_INTERVAL] = "since the last commit",
   [MM_FT_WAIT] = "waitUntilScheduled",
   [MM_FT_CREATE] = "creates",
   [MM_FT_IMPORT] = "imports",
   [MM_FT_COMPILE] = "compiles",
};

/* On the completion thread, in commit order: the status, the completed handlers, then (released before it finished)
 * the command buffer's end. */
static void
mo_finish_cb(NmbCommandBuffer *cb, uint64_t status)
{
   NmbQueue *q = cb->queue;
   mo_scheduled(cb);
   if (cb->nr_passes > 0)
      mo_frame_record(q->device, cb);
   if (cb->submitted_passes > 0 || cb->nr_passes > 0)
      mo_perf_tick(q->device, false, true);
   pthread_mutex_lock(&cb->lock);
   cb->gpu_end = mo_now();
   cb->status = status;
   pthread_cond_broadcast(&cb->done);
   pthread_mutex_unlock(&cb->lock);
   if (cb->nr_on_completed)
      mo_state(q, MO_ROLE_COMPLETE, MO_COMPLETED_HANDLERS, cb->ticket);
   for (unsigned i = 0; i < cb->nr_on_completed; i++)
      cb->on_completed[i](cb->on_completed_ctx[i]);
   pthread_mutex_lock(&cb->lock);
   cb->finished = true;
   const bool reap = cb->released;
   pthread_cond_broadcast(&cb->done);
   pthread_mutex_unlock(&cb->lock);
   if (reap)
      mo_cb_destroy(cb); /* may drop the queue's last reference: its threads then free it as they leave */
}

/* The submit thread may hand on more command buffers: one retired (its GPU work waited for). */
static void
mo_flow_release(NmbQueue *q)
{
   pthread_mutex_lock(&q->lock);
   q->in_complete--;
   pthread_cond_broadcast(&q->idle_cond);
   pthread_mutex_unlock(&q->lock);
}

static void *
mo_complete_thread(void *arg)
{
   NmbQueue *q = arg;
   struct mm_gpu *gpu = q->device->gpu;
   const bool fake = q->device->fake != NULL;
   mo_tls_queue = q;
   mo_tls_role = MO_ROLE_COMPLETE;
   for (;;) {
      pthread_mutex_lock(&q->lock);
      while (!q->cmp_head && !q->ended && !q->stopping)
         pthread_cond_wait(&q->cmp_cond, &q->lock);
      if (q->ended) { /* (first: with always something to complete they would never go) */
         NmbCommandBuffer *over = q->ended;
         q->ended = over->qnext;
         pthread_mutex_unlock(&q->lock);
         mo_cb_destroy(over); /* (as in mo_finish_cb: maybe the queue's last reference, and it stops) */
         continue;
      }
      NmbCommandBuffer *cb = q->cmp_head;
      if (!cb && q->stopping) {
         pthread_mutex_unlock(&q->lock);
         break;
      }
      q->cmp_head = cb->qnext;
      if (!q->cmp_head)
         q->cmp_tail = NULL;
      cb->qnext = NULL;
      pthread_mutex_unlock(&q->lock);

      mo_tls_ticket = cb->ticket;
      uint64_t status = cb->synced_status;
      if (!cb->ran_synced) {
         mo_state(q, MO_ROLE_COMPLETE, MO_GPU_WAIT, cb->ticket);
         bool hang_logged = false;
         status = mo_retire_passes(cb, gpu, fake, 0, cb->submitted_passes, cb->last_seqno, cb->has_gpu_wait,
                                   cb->submit_failed ? 5 : 4, &hang_logged);
         /* P8: its signals, now that its passes are done (mo_cb_signals_only) */
         if (cb->signals_after && status == 4) {
            for (unsigned at = 0; at <= cb->nr_passes; at++)
               if (!mo_event_ops(cb, at)) {
                  status = 5;
                  break;
               }
            pthread_mutex_lock(&mo_cpu.lock);
            mo_cpu.signals_after++;
            pthread_mutex_unlock(&mo_cpu.lock);
         }
      }
      /* its GPU work is done: the submit thread need not wait for its handlers (a completed handler that commits a
       * command buffer and waits for it to be scheduled would otherwise wait for itself) */
      const bool flow_after = mm_queue_mutation & MM_QM_FLOW_AFTER_HANDLERS;
      if (!flow_after)
         mo_flow_release(q);
      mo_finish_cb(cb, status);
      if (flow_after)
         mo_flow_release(q);
      mo_tls_ticket = 0;
      mo_state(q, MO_ROLE_COMPLETE, MO_IDLE, 0);
   }
   mo_tls_queue = NULL;
   mo_thread_leaves(q);
   return NULL;
}

static void
mo_run_synced_cb(NmbCommandBuffer *cb)
{
   NmbQueue *q = cb->queue;
   struct mm_gpu *gpu = q->device->gpu;
   const bool fake = q->device->fake != NULL;
   const uint32_t limit = mm_switch_pass_limit();
   uint64_t status = 4;
   bool hang_logged = false;

   cb->gpu_start = mo_now();
   unsigned i = 0;
   while (i < cb->nr_passes && status == 4) {
      if (mo_waits_at(cb, i))
         mo_scheduled(cb);
      if (!mo_event_ops(cb, i)) {
         status = 5;
         break;
      }
      if (i >= limit) {
         if (i + 1 == cb->nr_passes)
            mo_scheduled(cb);
         i++;
         continue;
      }
      const unsigned first = i;
      unsigned seg_end = i;
      while (seg_end < cb->nr_passes && seg_end < limit) {
         seg_end++;
         if (seg_end == cb->nr_passes || mo_has_ops_at(cb, seg_end) || mo_pass_has_xr_write(&cb->passes[seg_end - 1]))
            break;
      }
      mo_sync_segment(cb, gpu, first, seg_end, false);
      uint64_t last_seqno = 0;
      bool has_seqno = false;
      while (i < seg_end) {
         uint64_t seqno = 0;
         if (!mo_submit_pass(cb, gpu, i, &seqno)) {
            status = 5;
            break;
         }
         last_seqno = seqno;
         has_seqno = true;
         i++;
      }
      if (status == 4 && i == cb->nr_passes)
         mo_scheduled(cb);
      status = mo_retire_passes(cb, gpu, fake, first, i, last_seqno, has_seqno, status, &hang_logged);
   }
   if (status == 4 && mo_waits_at(cb, cb->nr_passes))
      mo_scheduled(cb);
   if (status == 4 && !mo_event_ops(cb, cb->nr_passes))
      status = 5;
   mo_scheduled(cb);
   /* finished by the completion thread, in commit order, so that every completed handler runs there */
   cb->synced_status = status;
   cb->ran_synced = true;
}

/* A command buffer that asks nothing of the CPU between its passes: they go to the kernel one after another. */
static void
mo_run_plain_cb(NmbCommandBuffer *cb)
{
   NmbQueue *q = cb->queue;
   struct mm_gpu *gpu = q->device->gpu;
   cb->gpu_start = mo_now();
   const uint32_t limit = mm_switch_pass_limit();
   const unsigned sync_end = cb->nr_passes < limit ? cb->nr_passes : limit;
   mo_sync_segment(cb, gpu, 0, sync_end, false);
   for (unsigned i = 0; i < sync_end && !cb->submit_failed;) {
      uint64_t seqno = 0;
      unsigned given = 0;
      if (gpu->ops->give_all && !mm_verbose) { /* as many in a call as it takes */
         struct mm_give gives[MM_GIVES];
         const unsigned n = sync_end - i < MM_GIVES ? sync_end - i : MM_GIVES;
         for (unsigned k = 0; k < n; k++) {
            const struct mmd_pass *rec = &cb->passes[i + k];
            mo_xr_pass(&cb->passes[i + k], false);
            mo_pass_changed(&cb->passes[i + k], i + k, cb, false);
            gives[k] = (struct mm_give){rec->pass, rec->vtc_jc, rec->frag_jc};
         }
         if (!gpu->ops->give_all(gpu->impl, gives, n, &given, &seqno)) {
            snprintf(cb->error, sizeof(cb->error), "%s", mm_last_error());
            cb->submit_failed = true;
         }
      } else if (mo_submit_pass(cb, gpu, i, &seqno)) {
         given = 1;
      } else {
         cb->submit_failed = true;
      }
      if (given) {
         i += given;
         cb->last_seqno = seqno;
         cb->has_gpu_wait = true;
         cb->submitted_passes = i;
      }
      mo_state(q, MO_ROLE_SUBMIT, MO_SUBMITTING, cb->ticket);
   }
   mo_scheduled(cb);
}

/* From here the completion thread owns it (it may destroy it, released, after its handlers). */
static void
mo_hand_over(NmbQueue *q, NmbCommandBuffer *cb)
{
   pthread_mutex_lock(&q->lock);
   q->in_complete++;
   if (q->cmp_tail)
      q->cmp_tail->qnext = cb;
   else
      q->cmp_head = cb;
   q->cmp_tail = cb;
   mo_state(q, MO_ROLE_SUBMIT, MO_IDLE, 0);
   q->submitting = false;
   if (q->sub_head)
      pthread_cond_signal(&q->sub_cond);
   pthread_cond_signal(&q->cmp_cond);
   pthread_mutex_unlock(&q->lock);
}

static void *
mo_submit_thread(void *arg)
{
   NmbQueue *q = arg;
   mo_tls_queue = q;
   mo_tls_role = MO_ROLE_SUBMIT;
   for (;;) {
      pthread_mutex_lock(&q->lock);
      while (q->submitting || (!q->sub_head && !q->stopping))
         pthread_cond_wait(&q->sub_cond, &q->lock);
      NmbCommandBuffer *cb = q->sub_head;
      if (!cb && q->stopping) {
         pthread_mutex_unlock(&q->lock);
         break;
      }
      q->sub_head = cb->qnext;
      if (!q->sub_head)
         q->sub_tail = NULL;
      cb->qnext = NULL;
      q->submitting = true;
      cb->signals_after = mo_cb_signals_only(cb);
      const bool synced = !cb->signals_after && mo_cb_needs_sync_steps(cb);
      const double flow_t0 = mo_now();
      if (synced ? q->in_complete > 0 : q->in_complete >= MO_MAX_INFLIGHT_CBS) {
         q->flow_wait = true;
         q->flow_synced = synced;
         cb->flow_n = q->in_complete;
         cb->flow_synced = synced;
         mo_state(q, MO_ROLE_SUBMIT, MO_FLOW_WAIT, cb->ticket);
         while (synced ? q->in_complete > 0 : q->in_complete >= MO_MAX_INFLIGHT_CBS)
            pthread_cond_wait(&q->idle_cond, &q->lock);
         q->flow_wait = false;
      }
      cb->flow_ms = (mo_now() - flow_t0) * 1e3;
      pthread_mutex_unlock(&q->lock);
      mo_tls_ticket = cb->ticket;
      mo_state(q, MO_ROLE_SUBMIT, MO_SUBMITTING, cb->ticket);

      if (synced) {
         const double run_t0 = mo_now();
         mo_run_synced_cb(cb);
         pthread_mutex_lock(&mo_cpu.lock);
         mo_cpu.synced++;
         if (cb->nr_blits)
            mo_cpu.synced_blits++;
         else if (cb->nr_event_ops)
            mo_cpu.synced_events++;
         else
            mo_cpu.synced_xr++;
         mo_cpu.flow_wait_us += (uint64_t)((run_t0 - flow_t0) * 1e6);
         mo_cpu.synced_run_us += (uint64_t)((mo_now() - run_t0) * 1e6);
         pthread_mutex_unlock(&mo_cpu.lock);
      } else {
         mo_run_plain_cb(cb);
      }
      mo_hand_over(q, cb);
      mo_tls_ticket = 0;
   }
   mo_tls_queue = NULL;
   mo_thread_leaves(q);
   return NULL;
}

/* A queue's threads do a few hundred microseconds of work that a frame waits for. Made plain they rank below the
 * threads that ask for the frame (31 against 46 and more), and a phone that opens an app has work of that rank on every
 * core: the window server slept 20 to 170 ms of a frame in "wait until scheduled" while its submit thread waited for a
 * core. So they rank as the interface does. */
static int
mo_thread_new(pthread_t *t, void *(*run)(void *), void *arg)
{
#ifdef __APPLE__
   pthread_attr_t a;
   if (pthread_attr_init(&a) == 0) {
      (void)pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
      const int r = pthread_create(t, &a, run, arg);
      pthread_attr_destroy(&a);
      return r;
   }
#endif
   return pthread_create(t, NULL, run, arg);
}

/* With the queue's lock */
static bool
mo_queue_start_threads(NmbQueue *q)
{
   if (q->threads_started)
      return true;
   if (q->threads_failed)
      return false;
   q->threads_alive = 1;
   if (mo_thread_new(&q->sub_thread, mo_submit_thread, q) != 0) {
      q->threads_alive = 0;
      q->threads_failed = true;
      return false;
   }
   q->threads_alive = 2;
   if (mo_thread_new(&q->cmp_thread, mo_complete_thread, q) != 0) {
      q->threads_alive = 1;
      q->stopping = true;
      pthread_cond_broadcast(&q->sub_cond);
      pthread_mutex_unlock(&q->lock);
      pthread_join(q->sub_thread, NULL);
      pthread_mutex_lock(&q->lock);
      q->stopping = false;
      q->threads_failed = true;
      return false;
   }
   q->threads_started = true;
   return true;
}

static bool
mo_commit(NmbCommandBuffer *cb, bool here)
{
   if (cb->committed || cb->open) {
      MMD_REFUSE("mali-metal: commit of a committed command buffer or one with an open encoder");
      return false;
   }
   if (cb->nr_conv && !mo_conv_commit(cb)) /* G1: the stores its passes owe, passes at its end */
      return false;
   NmbQueue *q = cb->queue;
   mm_pass_barrier(); /* (what this thread wrote for the passes is out to the GPU before the submit thread has them) */
   mo_trim_commit(q->device);
   cb->t_commit = mo_now();
   cb->costs = mo_tls_costs;
   if (cb->nr_passes) {
      NmbDevice *d = q->device;
      pthread_mutex_lock(&d->stats_lock);
      cb->interval = d->ft_last_commit ? cb->t_commit - d->ft_last_commit : 0;
      d->ft_last_commit = cb->t_commit;
      pthread_mutex_unlock(&d->stats_lock);
   }
   cb->committed = true;
   cb->status = 2; /* committed */
   pthread_mutex_lock(&q->lock);
   if (!mo_queue_start_threads(q)) {
      pthread_mutex_unlock(&q->lock);
      pthread_mutex_lock(&cb->lock);
      cb->status = 5;
      cb->finished = true;
      pthread_cond_broadcast(&cb->done);
      pthread_mutex_unlock(&cb->lock);
      MMD_REFUSE("mali-metal: no completion thread");
      return false;
   }
   cb->ticket = ++q->next_ticket; /* from 1: a queue thread between command buffers works on ticket 0 */
   cb->qnext = NULL;
   if (here && mo_tls_queue != q && !(mm_queue_mutation & MM_QM_COMMIT_THERE) && !q->submitting && !q->sub_head &&
       q->in_complete < MO_MAX_INFLIGHT_CBS) {
      cb->signals_after = mo_cb_signals_only(cb);
      if (cb->signals_after || !mo_cb_needs_sync_steps(cb)) {
         q->submitting = true;
         pthread_mutex_unlock(&q->lock);
         mo_state(q, MO_ROLE_SUBMIT, MO_SUBMITTING, cb->ticket);
         mo_run_plain_cb(cb);
         mo_hand_over(q, cb);
         return true;
      }
   }
   if (q->sub_tail)
      q->sub_tail->qnext = cb;
   else
      q->sub_head = cb;
   q->sub_tail = cb;
   pthread_cond_signal(&q->sub_cond);
   pthread_mutex_unlock(&q->lock);
   return true;
}

bool
mmd_command_buffer_commit(NmbCommandBuffer *cb)
{
   return mo_commit(cb, false);
}

/* A commit by a thread that goes on only once it is scheduled: its passes go to the kernel from here, without a wait for
 * the submit thread to get a core, when nothing before it is still to go and it needs no steps by the CPU (else as any
 * commit). Its scheduled handlers run here, then. The caller holds the command buffer until this returns. */
bool
mmd_command_buffer_commit_here(NmbCommandBuffer *cb)
{
   return mo_commit(cb, true);
}

/* With cb->lock: whether the command buffer is scheduled (or further), completed, or finished (its completed handlers
 * returned) */
static bool
mo_reached(const NmbCommandBuffer *cb, int what)
{
   return what == MO_FINISHED ? cb->finished : what == MO_COMPLETED ? cb->status >= 4 : cb->scheduled || cb->status >= 4;
}

/* A wait from a queue thread (a handler) that would wait for itself: not waited, said once a process. */
static void
mo_gave_up(const NmbCommandBuffer *cb, bool completed, const char *why)
{
   static int said;
   mm_set_error("mali-metal: a %s handler waited for command buffer %llu of its own queue to be %s, which %s: not "
                "waited", mo_tls_role == MO_ROLE_SUBMIT ? "scheduled" : "completed", (unsigned long long)cb->ticket,
                completed ? "completed" : "scheduled", why);
   if (!__atomic_exchange_n(&said, 1, __ATOMIC_SEQ_CST))
      mm_log("%s (in command buffer %llu's handler; said once)", mm_last_error(), (unsigned long long)mo_tls_ticket);
}

/* A wait on one of the queue's threads, from a handler, for a command buffer of that queue. The submit thread
 * schedules command buffers in commit order and the completion thread completes them in commit order, so what only
 * the waiting thread could bring about is not waited for: on the completion thread, any completion (it already set
 * the status of the one whose handlers run); on the submit thread, the scheduling of a later command buffer or the
 * completion of this or a later one. What the other thread brings about is waited for while that thread is not itself
 * blocked on this one (a wait of its own, or the submit thread waiting for the completion thread to retire). True when
 * it was reached. */
static bool
mo_wait_own(NmbCommandBuffer *cb, bool completed)
{
   NmbQueue *q = cb->queue;
   const enum mo_role role = mo_tls_role;
   const uint64_t cur = mo_tls_ticket;
   pthread_mutex_lock(&cb->lock);
   bool reached = mo_reached(cb, completed ? MO_COMPLETED : MO_SCHEDULED) || (!completed && role == MO_ROLE_SUBMIT && cb->sched_started);
   if (!reached && (mm_queue_mutation & MM_QM_HANDLER_WAITS_BLOCK)) { /* the mutation twin: wait as any thread */
      while (!mo_reached(cb, completed ? MO_COMPLETED : MO_SCHEDULED))
         pthread_cond_wait(&cb->done, &cb->lock);
      reached = true;
   }
   pthread_mutex_unlock(&cb->lock);
   if (reached)
      return true;
   if (completed && role == MO_ROLE_COMPLETE) {
      mo_gave_up(cb, completed, "only this thread completes");
      return false;
   }
   if (role == MO_ROLE_SUBMIT && (!completed || cb->ticket >= cur)) {
      mo_gave_up(cb, completed, "only this thread hands on");
      return false;
   }
   pthread_mutex_lock(&q->lock);
   q->blocked[role] = cb;
   q->blocked_completed[role] = completed;
   pthread_mutex_unlock(&q->lock);
   mo_state(q, role, MO_WAITING_OWN, cur);
   const enum mo_role other = role == MO_ROLE_SUBMIT ? MO_ROLE_COMPLETE : MO_ROLE_SUBMIT;
   bool stuck = false;
   for (;;) {
      /* the other thread waits for this one: in a handler's wait that has not been reached (the command buffer it
       * waits for cannot go meanwhile: only the completion thread destroys one, and that thread is one of the two
       * waiting), or (the submit thread) for retirements only the completion thread makes */
      pthread_mutex_lock(&q->lock);
      NmbCommandBuffer *ot = q->blocked[other];
      const bool oc = q->blocked_completed[other];
      stuck = role == MO_ROLE_COMPLETE && q->flow_wait &&
              (q->flow_synced ? q->in_complete > 0 : q->in_complete >= MO_MAX_INFLIGHT_CBS);
      pthread_mutex_unlock(&q->lock);
      if (ot && !stuck) {
         pthread_mutex_lock(&ot->lock);
         stuck = !mo_reached(ot, oc ? MO_COMPLETED : MO_SCHEDULED);
         pthread_mutex_unlock(&ot->lock);
      }
      pthread_mutex_lock(&cb->lock);
      reached = mo_reached(cb, completed ? MO_COMPLETED : MO_SCHEDULED);
      if (!reached && !stuck) {
         mo_cond_wait_ns(&cb->done, &cb->lock, 20000000ull); /* and look at the other thread again */
         reached = mo_reached(cb, completed ? MO_COMPLETED : MO_SCHEDULED);
      }
      pthread_mutex_unlock(&cb->lock);
      if (reached || stuck)
         break;
   }
   pthread_mutex_lock(&q->lock);
   q->blocked[role] = NULL;
   pthread_mutex_unlock(&q->lock);
   mo_state(q, role, role == MO_ROLE_SUBMIT ? MO_SCHEDULED_HANDLERS : MO_COMPLETED_HANDLERS, cur);
   if (!reached)
      mo_gave_up(cb, completed, "the other thread of the queue waits for this one");
   return reached;
}

/* ---- the watchdog: a wait for "scheduled" or "completed" that sees its queue make no progress ---------------------- */

static pthread_once_t mo_watchdog_once = PTHREAD_ONCE_INIT;
static uint64_t mo_watchdog_bound_ns;

static void
mo_watchdog_read(void)
{
   uint64_t ns = 5000000000ull;
   const char *v = getenv("MM_WATCHDOG_S");
   if (v && *v) {
      char *end;
      const double sec = strtod(v, &end);
      if (!*end && sec >= 0 && sec < 1e6)
         ns = (uint64_t)(sec * 1e9);
   }
   __atomic_store_n(&mo_watchdog_bound_ns, ns, __ATOMIC_SEQ_CST);
}

static uint64_t
mo_watchdog_ns(void)
{
   pthread_once(&mo_watchdog_once, mo_watchdog_read);
   return __atomic_load_n(&mo_watchdog_bound_ns, __ATOMIC_SEQ_CST);
}

void
mm_queue_watchdog_seconds(double seconds)
{
   pthread_once(&mo_watchdog_once, mo_watchdog_read);
   __atomic_store_n(&mo_watchdog_bound_ns, (uint64_t)(seconds * 1e9), __ATOMIC_SEQ_CST);
}

static void
mo_watchdog_fire(NmbCommandBuffer *cb, int what, uint64_t quiet_ns)
{
   static const char *const whats[] = {"scheduled", "completed", "finished (its completed handlers returned)"};
   static const char *const calls[] = {"command_buffer_wait_scheduled", "command_buffer_wait", "command_buffer_release"};
   static int fired;
   if (__atomic_exchange_n(&fired, 1, __ATOMIC_SEQ_CST))
      return;
   NmbQueue *q = cb->queue;
   const uint64_t now = mo_now_ns();
   pthread_mutex_lock(&q->lock);
   unsigned to_submit = 0, to_complete = 0;
   for (NmbCommandBuffer *c = q->sub_head; c; c = c->qnext)
      to_submit++;
   for (NmbCommandBuffer *c = q->cmp_head; c; c = c->qnext)
      to_complete++;
   const unsigned in_complete = q->in_complete;
   const uint64_t last_ticket = q->next_ticket;
   const bool blocked_sub = q->blocked[MO_ROLE_SUBMIT] != NULL, blocked_cmp = q->blocked[MO_ROLE_COMPLETE] != NULL;
   pthread_mutex_unlock(&q->lock);
   pthread_mutex_lock(&cb->lock);
   const uint64_t status = cb->status;
   const bool sched = cb->scheduled, sched_started = cb->sched_started;
   pthread_mutex_unlock(&cb->lock);
   mm_log("mali-metal: watchdog: a wait for command buffer %llu to be %s (status %llu, scheduled %d, handlers started "
          "%d) has seen its queue make no progress for %.1f s (MM_WATCHDOG_S=%.1f): the queue's threads",
          (unsigned long long)cb->ticket, whats[what], (unsigned long long)status, sched,
          sched_started, quiet_ns / 1e9, mo_watchdog_ns() / 1e9);
   static const char *const names[3] = {"", "submit", "completion"};
   for (int r = MO_ROLE_SUBMIT; r <= MO_ROLE_COMPLETE; r++) {
      const int st = __atomic_load_n(&q->state[r], __ATOMIC_RELAXED);
      const uint64_t t = __atomic_load_n(&q->state_ticket[r], __ATOMIC_RELAXED);
      const uint64_t since = __atomic_load_n(&q->state_since[r], __ATOMIC_RELAXED);
      mm_log("mali-metal: watchdog:   %s thread: %s, command buffer %llu, for %.1f s", names[r],
             st >= 0 && st <= MO_WAITING_OWN ? mo_state_names[st] : "?", (unsigned long long)t,
             since && now > since ? (now - since) / 1e9 : 0.0);
   }
   mm_log("mali-metal: watchdog:   %u to submit, %u to complete, %u not yet retired; last committed %llu; blocked in a "
          "handler's wait: submit %d, completion %d", to_submit, to_complete, in_complete,
          (unsigned long long)last_ticket, blocked_sub, blocked_cmp);
   char why[200];
   snprintf(why, sizeof(why), "mali-metal: watchdog: command buffer %llu not %s, its queue still for %.1f s (a hang)",
            (unsigned long long)cb->ticket, whats[what], quiet_ns / 1e9);
   /* the marker first (the frontend's refusal hook writes it), then the end a failed command buffer has (N10) */
   mm_refuse_now(calls[what], why);
   const char *stay = getenv("MTL2_NATIVE_FAILED_EXIT");
   if (stay && !strcmp(stay, "0")) {
      mm_log("mali-metal: watchdog: MTL2_NATIVE_FAILED_EXIT=0: the process stays and waits on");
      return;
   }
   mm_log("mali-metal: watchdog: the process exits (status 70) so that it is started again (the frontend counts the "
          "hang as a strike: on mali-metal again, unless it is the third in a row in one boot)");
   _exit(70);
}

/* A wait from any thread but the queue's own (backboardd's render thread): for as long as it takes while the queue
 * makes progress; once it has made none for MM_WATCHDOG_S (5 s; 0: never), the watchdog. */
static void
mo_wait_watched(NmbCommandBuffer *cb, int what)
{
   NmbQueue *q = cb->queue;
   uint64_t bound = mo_watchdog_ns();
   const uint64_t start = mo_now_ns();
   pthread_mutex_lock(&cb->lock);
   while (!mo_reached(cb, what)) {
      if (!bound) {
         pthread_cond_wait(&cb->done, &cb->lock);
         continue;
      }
      const uint64_t p = __atomic_load_n(&q->progress, __ATOMIC_ACQUIRE);
      const uint64_t from = p > start ? p : start;
      const uint64_t now = mo_now_ns();
      if (now < from + bound) {
         mo_cond_wait_ns(&cb->done, &cb->lock, from + bound - now);
         continue;
      }
      pthread_mutex_unlock(&cb->lock);
      mo_watchdog_fire(cb, what, now - from);
      bound = 0; /* it stayed (MTL2_NATIVE_FAILED_EXIT=0), or another wait fired it: wait on */
      pthread_mutex_lock(&cb->lock);
   }
   pthread_mutex_unlock(&cb->lock);
}

int
mmd_command_buffer_wait(NmbCommandBuffer *cb, uint64_t timeout_ms)
{
   (void)timeout_ms; /* the GPU's own end is the kernel's wait (a hung job fails the command buffer); the watchdog's */
   if (!cb->committed)
      return 1;
   if (mo_tls_queue == cb->queue) /* UINT64_MAX: native dispatch's release, which need not wait (release defers) */
      return timeout_ms == UINT64_MAX ? 1 : mo_wait_own(cb, true) ? 0 : 1;
   mo_wait_watched(cb, MO_COMPLETED);
   return 0;
}

bool
mmd_command_buffer_on_scheduled(NmbCommandBuffer *cb, void (*handler)(void *context), void *context)
{
   if (cb->committed || cb->nr_on_scheduled == 4) {
      MMD_REFUSE("mali-metal: a scheduled handler after commit (or a fifth one)");
      return false;
   }
   cb->on_scheduled[cb->nr_on_scheduled] = handler;
   cb->on_scheduled_ctx[cb->nr_on_scheduled++] = context;
   return true;
}

bool
mmd_command_buffer_wait_scheduled(NmbCommandBuffer *cb)
{
   if (!cb->committed) {
      MMD_REFUSE("mali-metal: waitUntilScheduled before commit");
      return false;
   }
   if (mo_tls_queue == cb->queue)
      return mo_wait_own(cb, false);
   /* until its scheduled handlers have run (on the submit thread), as Metal's does */
   const double t0 = mo_now();
   mo_wait_watched(cb, MO_SCHEDULED);
   const double t1 = mo_now(), waited = (t1 - t0) * 1e3;
   pthread_mutex_lock(&cb->lock);
   cb->wait += waited;
   pthread_mutex_unlock(&cb->lock);
   /* MM_WAIT_SAY=MS: what a wait longer than that was for */
   static int said = -1;
   int say = __atomic_load_n(&said, __ATOMIC_RELAXED);
   if (say < 0)
      __atomic_store_n(&said, say = (int)mm_env_uint("MM_WAIT_SAY", 0, 60000), __ATOMIC_RELAXED);
   if (say && waited >= say)
      mm_log("tl: m waited %.1f ms at %llu for %llu: before the submit thread %.1f, held %.1f by %u%s, sync %.1f, submits %.1f; "
             "%u passes, %u blits, %u events, signals after %d",
             waited, (unsigned long long)(t1 * 1e6), (unsigned long long)cb->ticket,
             (cb->gpu_start - cb->t_commit) * 1e3 - cb->flow_ms, cb->flow_ms, cb->flow_n, cb->flow_synced ? " (synced)" : "",
             cb->sync_ms, (cb->t_sched - cb->gpu_start) * 1e3 - cb->sync_ms, cb->nr_passes, cb->nr_blits, cb->nr_event_ops,
             cb->signals_after);
   return true;
}

double
mmd_command_buffer_gpu_time(const NmbCommandBuffer *cb, bool end)
{
   return cb->status >= 4 ? (end ? cb->gpu_end : cb->gpu_start) : 0;
}

/* Whether a resource's storage is in this command buffer's work: 0 once it completed, else "unknown" (the frontend
 * then waits, as it would for any pending command buffer). */
int
mmd_command_buffer_uses_buffer(const NmbCommandBuffer *cb, const NmbBuffer *b)
{
   (void)b;
   return cb->status >= 4 ? 0 : -1;
}

int
mmd_command_buffer_uses_texture(const NmbCommandBuffer *cb, const NmbTexture *t)
{
   (void)t;
   return cb->status >= 4 ? 0 : -1;
}

static bool
mo_event_op(NmbCommandBuffer *cb, NmbEvent *ev, uint64_t value, bool signal)
{
   if (cb->committed || cb->open || !ev || cb->nr_event_ops == MMD_MAX_EVENT_OPS) {
      MMD_REFUSE("mali-metal: not supported: an event %s %s (after commit, inside an encoder, or a ninth)",
                 signal ? "signal" : "wait", cb->nr_event_ops == MMD_MAX_EVENT_OPS ? "past eight" : "here");
      return false;
   }
   cb->event_ops[cb->nr_event_ops++] = (struct mmd_event_op){ev, value, cb->nr_passes, signal, cb->seq++};
   return true;
}

bool
mmd_command_buffer_signal_event(NmbCommandBuffer *cb, NmbEvent *ev, uint64_t value)
{
   return mo_event_op(cb, ev, value, true);
}

bool
mmd_command_buffer_wait_event(NmbCommandBuffer *cb, NmbEvent *ev, uint64_t value)
{
   return mo_event_op(cb, ev, value, false);
}

NmbEvent *
mmd_event_new(NmbDevice *d, bool shared)
{
   (void)d;
   NmbEvent *ev = calloc(1, sizeof(*ev));
   if (!ev) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   ev->shared = shared;
   pthread_mutex_init(&ev->lock, NULL);
   pthread_cond_init(&ev->changed, NULL);
   return ev;
}

void
mmd_event_release(NmbEvent *ev)
{
   if (!ev)
      return;
   for (struct mmd_listener *l = ev->listeners, *n; l; l = n) {
      n = l->next;
      free(l);
   }
   pthread_mutex_destroy(&ev->lock);
   pthread_cond_destroy(&ev->changed);
   free(ev);
}

uint64_t
mmd_shared_event_value(const NmbEvent *ev)
{
   NmbEvent *e = (NmbEvent *)ev;
   pthread_mutex_lock(&e->lock);
   const uint64_t v = e->value;
   pthread_mutex_unlock(&e->lock);
   return v;
}

struct mo_notify {
   void (*handler)(void *, uint64_t);
   void *context;
   uint64_t value;
};

static void *
mo_notify_thread(void *arg)
{
   struct mo_notify n = *(struct mo_notify *)arg;
   free(arg);
   n.handler(n.context, n.value);
   return NULL;
}

/* A listener's handler on a thread of its own (the bridge's listener thread), never on the signaller's. */
static void
mo_notify(void (*handler)(void *, uint64_t), void *context, uint64_t value)
{
   struct mo_notify *n = malloc(sizeof(*n));
   pthread_t t;
   pthread_attr_t a;
   if (!n)
      return;
   *n = (struct mo_notify){handler, context, value};
   pthread_attr_init(&a);
   pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
   if (pthread_create(&t, &a, mo_notify_thread, n) != 0) {
      free(n);
      handler(context, value); /* no thread: late is better than never */
   }
   pthread_attr_destroy(&a);
}

static void
mo_event_set(NmbEvent *ev, uint64_t value)
{
   struct mmd_listener *fire = NULL;
   pthread_mutex_lock(&ev->lock);
   ev->value = value;
   pthread_cond_broadcast(&ev->changed);
   for (struct mmd_listener **l = &ev->listeners; *l;) {
      if ((*l)->value <= value) {
         struct mmd_listener *f = *l;
         *l = f->next;
         f->next = fire;
         fire = f;
      } else {
         l = &(*l)->next;
      }
   }
   pthread_mutex_unlock(&ev->lock);
   for (struct mmd_listener *f = fire, *n; f; f = n) {
      n = f->next;
      mo_notify(f->handler, f->context, value);
      free(f);
   }
}

bool
mmd_shared_event_set_value(NmbEvent *ev, uint64_t value)
{
   mo_event_set(ev, value);
   return true;
}

bool
mmd_shared_event_wait(NmbEvent *ev, uint64_t value, uint64_t timeout_ms)
{
   struct timespec until;
   clock_gettime(CLOCK_REALTIME, &until);
   until.tv_sec += (time_t)(timeout_ms / 1000);
   until.tv_nsec += (long)(timeout_ms % 1000) * 1000000;
   if (until.tv_nsec >= 1000000000) {
      until.tv_sec++;
      until.tv_nsec -= 1000000000;
   }
   pthread_mutex_lock(&ev->lock);
   int rc = 0;
   while (ev->value < value && rc == 0)
      rc = pthread_cond_timedwait(&ev->changed, &ev->lock, &until);
   const bool reached = ev->value >= value;
   pthread_mutex_unlock(&ev->lock);
   return reached;
}

bool
mmd_shared_event_notify(NmbEvent *ev, uint64_t value, void (*handler)(void *context, uint64_t value), void *context)
{
   struct mmd_listener *l = calloc(1, sizeof(*l));
   if (!l) {
      MMD_REFUSE("mali-metal: out of memory");
      return false;
   }
   pthread_mutex_lock(&ev->lock);
   if (ev->value >= value) {
      const uint64_t now = ev->value;
      pthread_mutex_unlock(&ev->lock);
      free(l);
      mo_notify(handler, context, now);
      return true;
   }
   *l = (struct mmd_listener){value, handler, context, ev->listeners};
   ev->listeners = l;
   pthread_mutex_unlock(&ev->lock);
   return true;
}

uint64_t
mmd_command_buffer_status(const NmbCommandBuffer *cb)
{
   NmbCommandBuffer *m = (NmbCommandBuffer *)cb;
   pthread_mutex_lock(&m->lock);
   uint64_t s = m->status;
   pthread_mutex_unlock(&m->lock);
   return s;
}

size_t
mmd_command_buffer_error(const NmbCommandBuffer *cb, char *out, size_t size)
{
   const size_t n = strlen(cb->error);
   if (out && size) {
      strncpy(out, cb->error, size - 1);
      out[size - 1] = 0;
   }
   return n;
}

/* ---- render encoders --------------------------------------------------------------------------------------- */

/* ---- pass merging (MM_PASS_MERGE) ----------------------------------------------------------------------------
 * Core Animation ends and begins its passes on the drawable many times a frame: an offscreen pass (a shadow, a mask, a
 * blur level) between two of the drawable's makes the GPU write the whole drawable back and read it in again (the
 * pre-frame shader), and each pass is two more chains on the job slots. A render encoder begun on the attachments of
 * a pass ended in this command buffer, loading them (or not caring), continues that pass instead -- when nothing
 * recorded since needs the earlier pass first: no event op or CPU blit after it, no extended-range texture in either,
 * and no pass between touching memory the earlier pass or this one writes, nor writing what they read (their uses,
 * mm_pass_uses_conflict: the drawable sampled by a blur is a conflict). The merged pass runs after the passes between,
 * which is the order the reads and writes allowed anyway. */
int mm_pass_merge = -1;
#define MO_MERGE_WINDOW 12
enum { MO_MERGE_ATTACHMENTS, MO_MERGE_CLEAR, MO_MERGE_OPS, MO_MERGE_XR, MO_MERGE_CONFLICT, MO_MERGE_OTHER,
       MO_MERGE_ML_CLEAR, MO_MERGE_ML, MO_MERGE_USES, MO_MERGE_WHYS };
#define MO_MERGE_TELL 24

static int
mo_pass_merge_mode(void)
{
   int m = __atomic_load_n(&mm_pass_merge, __ATOMIC_RELAXED);
   if (m < 0) {
      const char *v = getenv("MM_PASS_MERGE");
      m = v && v[0] >= '0' && v[0] <= '2' ? v[0] - '0' : 0;
      __atomic_store_n(&mm_pass_merge, m, __ATOMIC_RELAXED);
   }
   return m;
}

static bool
mo_ops_after(const NmbCommandBuffer *cb, unsigned k)
{
   for (unsigned i = 0; i < cb->nr_event_ops; i++)
      if (cb->event_ops[i].at > k)
         return true;
   for (unsigned i = 0; i < cb->nr_blits; i++)
      if (cb->blits[i].at > k)
         return true;
   return false;
}

/* E (just begun, its attachments noted) continues the latest pass on its attachments if it may (mode 2), or is
 * counted as if (mode 1). */
static void
mo_pass_merge_try(NmbCommandBuffer *cb, NmbEncoder *e, int mode, uint64_t px)
{
   int k = -1;
   for (unsigned back = 1; back <= MO_MERGE_WINDOW && back <= cb->nr_passes; back++)
      if (mm_pass_same_targets(cb->passes[cb->nr_passes - back].pass, e->pass)) {
         k = (int)(cb->nr_passes - back);
         break;
      }
   int why = -1;
   if (k < 0) {
      why = MO_MERGE_ATTACHMENTS;
   } else {
      const struct mmd_pass *rec = &cb->passes[k];
      const char *no = mm_pass_why_not_continue(rec->pass, e->pass);
      if (no)
         why = !strcmp(no, "clear")                ? MO_MERGE_CLEAR
               : !strcmp(no, "memoryless cleared") ? MO_MERGE_ML_CLEAR
               : !strcmp(no, "memoryless")         ? MO_MERGE_ML
               : !strcmp(no, "uses")               ? MO_MERGE_USES
                                                   : MO_MERGE_OTHER;
      else if (rec->nr_xr || e->nr_xr)
         why = MO_MERGE_XR;
      else if (mo_ops_after(cb, (unsigned)k))
         why = MO_MERGE_OPS;
      for (unsigned j = (unsigned)k + 1; why < 0 && j < cb->nr_passes; j++) {
         if (cb->passes[j].nr_xr)
            why = MO_MERGE_XR;
         else if (mm_pass_uses_conflict(rec->pass, cb->passes[j].pass) ||
                  mm_pass_uses_conflict(e->pass, cb->passes[j].pass))
            why = MO_MERGE_CONFLICT;
      }
   }
   if (why < 0 && mode == 2) {
      struct mmd_pass rec = cb->passes[k];
      if (mm_pass_continue(rec.pass, e->pass)) {
         memmove(&cb->passes[k], &cb->passes[k + 1], (cb->nr_passes - (unsigned)k - 1) * sizeof(*cb->passes));
         cb->nr_passes--;
         e->pass = rec.pass; /* ended again by mmd_encoder_end, then the command buffer's last pass */
      } else {
         why = MO_MERGE_OTHER;
      }
   }
   pthread_mutex_lock(&mo_cpu.lock);
   const bool tell = k >= 0 && why >= 0 && mo_cpu.merge_told < MO_MERGE_TELL;
   if (tell)
      mo_cpu.merge_told++;
   if (k >= 0)
      mo_cpu.merge_candidates++;
   if (why >= 0) {
      mo_cpu.merge_not[why]++;
   } else {
      mo_cpu.merged++;
      mo_cpu.merged_px += px;
   }
   pthread_mutex_unlock(&mo_cpu.lock);
   if (tell) { /* the first refusals of a candidate, described: what to look at next */
      char a[256], b[256];
      mm_pass_describe_targets(cb->passes[k].pass, a, sizeof(a));
      mm_pass_describe_targets(e->pass, b, sizeof(b));
      mm_log("mali-metal: pass merge: not (%s): pass %d of %u, %s; then %s", mo_merge_why_names[why], k,
             cb->nr_passes, a, b);
   }
}

NmbEncoder *
mmd_render_encoder_new(NmbCommandBuffer *cb, const struct NmbRenderPassDescriptor *desc)
{
   if (cb->committed || cb->open) {
      MMD_REFUSE("mali-metal: an encoder on a committed command buffer or beside an open one");
      return NULL;
   }
   for (unsigned i = MM_MAX_COLORS; i < 8; i++) {
      if (desc->colors[i].texture) {
         MMD_REFUSE("mali-metal: not supported: colour attachment %u (M2: 0..%u)", i, MM_MAX_COLORS - 1);
         return NULL;
      }
   }
   /* MM_DEPTH=1: depth and stencil attachments (off: the refusal below, as before) */
   const bool zs_on = mm_switch_depth();
   const bool has_zs = desc->depth.texture || desc->stencil.texture;
   /* MM_MSAA=1: passes of four samples (off: the refusal below, as before) */
   const bool msaa_on = mm_switch_msaa();
   /* A pass with no attachments at all (MapKit's SnapshotService): Metal sizes it by renderTargetWidth/Height and
    * defaultRasterSampleCount, and its fragments reach memory only through buffers and textures they write. */
   bool any_color = false;
   for (unsigned i = 0; i < MM_MAX_COLORS; i++)
      any_color |= desc->colors[i].texture != NULL;
   const bool empty = !any_color && !has_zs;
   /* A visibility result buffer is taken: nothing is written to it while the mode is Disabled, and
    * mmd_render_set_visibility_mode refuses Boolean and Counting by name (MapKit's SnapshotService binds one to every
    * pass, N1-N7). The refusal says which part of the pass is not supported. */
   const char *why = NULL;
   if (has_zs && !zs_on)
      why = "a depth/stencil attachment (MM_DEPTH=1 turns them on)";
   else if (!desc->colors[0].texture && !has_zs && !empty)
      why = "colour attachment 0 is not set, another is";
   else if (desc->samples > 1 && !msaa_on)
      why = "more than one sample a pixel (MM_MSAA=1 turns 4 on)";
   else if (desc->array_length > 1)
      why = "more than one layer (renderTargetArrayLength)";
   else if (empty && (!desc->width || !desc->height))
      why = "no attachment and no renderTargetWidth/Height";
   if (why) {
      MMD_REFUSE("mali-metal: not supported: this render pass: %s (M2: colour attachments 0..%u with 0 set, "
                 "depth/stencil with MM_DEPTH, 4 samples with MM_MSAA, one layer; or no attachment at all, with "
                 "renderTargetWidth/Height)", why, MM_MAX_COLORS - 1);
      return NULL;
   }
   /* The pass's samples a pixel: Metal's are its attachments' (2DMultisample textures, MM_MSAA), and
    * defaultRasterSampleCount when it has none; all of them must agree. Off, every attachment has one. */
   uint64_t samples = desc->samples > 1 ? desc->samples : 1;
   if (msaa_on) {
      const struct NmbPassAttachment *all[MM_MAX_COLORS + 2] = {[MM_MAX_COLORS] = &desc->depth, &desc->stencil};
      for (unsigned i = 0; i < MM_MAX_COLORS; i++)
         all[i] = &desc->colors[i];
      bool first = desc->samples <= 1;
      for (unsigned i = 0; i < MM_MAX_COLORS + 2; i++) {
         if (!all[i]->texture)
            continue;
         const uint64_t n = all[i]->texture->desc.samples > 1 ? all[i]->texture->desc.samples : 1;
         if (first) {
            samples = n;
            first = false;
         } else if (n != samples) {
            MMD_REFUSE("mali-metal: a render pass whose attachments are of %llu and %llu samples (%s %u%s)",
                       (unsigned long long)samples, (unsigned long long)n,
                       i < MM_MAX_COLORS ? "colour attachment" : i == MM_MAX_COLORS ? "depth" : "stencil",
                       i < MM_MAX_COLORS ? i : 0, desc->samples > 1 ? ", or defaultRasterSampleCount" : "");
            return NULL;
         }
      }
   }
   const bool msaa = samples > 1;
   struct mm_pass_desc pd = {
      .width = (uint32_t)desc->width,
      .height = (uint32_t)desc->height,
      /* the encoder takes 4 and refuses any other count by name */
      .sample_count = msaa ? (samples > UINT32_MAX ? UINT32_MAX : (uint32_t)samples) : 0,
   };
   const struct NmbPassAttachment *zs_att[2] = {&desc->depth, &desc->stencil};
   static const char *const zs_name[2] = {"depth", "stencil"};
   for (unsigned i = 0; i < 2; i++) {
      const struct NmbPassAttachment *a = zs_att[i];
      if (!a->texture)
         continue;
      /* Depth32Float_Stencil8 (mo_texture_new_d32s8): the texture is its depth half, its stencil the stencil half */
      NmbTexture *zt = i == 1 && a->texture->stencil ? a->texture->stencil : a->texture;
      const uint64_t f = zt->stencil ? 252 : zt->desc.format;
      const uint64_t ztype = zt->desc.type;
      if (mm_zs_format_kind(f) != i + 1 ||
          (ztype != 2 /* MTLTextureType2D */ && !(msaa && ztype == 4 /* 2DMultisample, in the tile buffer */))) {
         MMD_REFUSE("mali-metal: not supported: a texture of format %llu, type %llu as the %s attachment (MM_DEPTH: a 2D "
                    "texture; depth is Depth16Unorm 250, Depth32Float 252 or Depth32Float_Stencil8 260, stencil is "
                    "Stencil8 253 or Depth32Float_Stencil8 260)", (unsigned long long)a->texture->desc.format,
                    (unsigned long long)a->texture->desc.type, zs_name[i]);
         return NULL;
      }
      struct mm_image *img = mo_texture_level_image(zt, a->level);
      if (!img || a->slice || a->depth_plane || a->store > 1 || a->load > 2) {
         MMD_REFUSE("mali-metal: not supported: the %s attachment's level/slice/plane %llu/%llu/%llu, load %llu, store "
                    "%llu (a level it has, slice 0, load, clear or don't care, store or don't care)", zs_name[i],
                    (unsigned long long)a->level, (unsigned long long)a->slice, (unsigned long long)a->depth_plane,
                    (unsigned long long)a->load, (unsigned long long)a->store);
         return NULL;
      }
      struct mm_pass_zs *z = i == 0 ? &pd.depth : &pd.stencil;
      *z = (struct mm_pass_zs){.image = img, .load = (uint32_t)a->load, .store = (uint32_t)a->store};
      if (i == 0) {
         if (!(a->clear[0] >= 0.0 && a->clear[0] <= 1.0)) {
            MMD_REFUSE("mali-metal: not supported: a depth clear value outside 0..1 (%g)", a->clear[0]);
            return NULL;
         }
         z->clear_depth = (float)a->clear[0];
      } else {
         z->clear_stencil = (uint32_t)a->clear[0] & 0xff;
      }
   }
   for (unsigned i = 0; i < MM_MAX_COLORS; i++) {
      const struct NmbPassAttachment *c = &desc->colors[i];
      if (!c->texture)
         continue;
      if (c->texture->desc.type == 0 /* MTLTextureType1D */) {
         MMD_REFUSE("mali-metal: not supported: a 1D texture as colour attachment %u (Metal renders into 2D and "
                    "array textures; a 1D one is for sampling and blits here)", i);
         return NULL;
      }
      if (c->texture->desc.type == 7 /* MTLTextureType3D */) {
         MMD_REFUSE("mali-metal: not supported: a 3D texture as colour attachment %u (a z slice as a target: 3D "
                    "textures are for sampling and blits here)", i);
         return NULL;
      }
      /* The memory's format must be one v6 renders into (a held one is RGBA16Float): RGB9E5 and RGBX8Snorm are for
       * sampling here, and a pass into one would write a target descriptor of a format the tile buffer has not. */
      struct mmt_pixel_format_info fi;
      const uint64_t memory = mo_texture_format(c->texture);
      if (memory > UINT32_MAX || !mmt_pixel_format((uint32_t)memory, &fi) || !fi.supported || !fi.render_target) {
         MMD_REFUSE("mali-metal: not supported: rendering into MTLPixelFormat %llu on colour attachment %u (%s)",
                    (unsigned long long)c->texture->desc.format, i,
                    fi.reason && fi.reason[0] ? fi.reason : "not a colour render target on Bifrost v6");
         return NULL;
      }
      if (!mo_ycc_target_ok(c->texture, i))
         return NULL;
      /* a 2D array's slice, a cube's face: a 2D view of that layer (mo_texture_slice_image); any other's slice 0 */
      struct mm_image *img = mo_texture_slice_image(c->texture, c->level, c->slice);
      /* MM_MSAA, a pass of four samples: MultisampleResolve (2), and StoreAndMultisampleResolve (3) -- its store half
       * has nowhere to go, as the multisampled texture is memoryless (mo_texture_msaa_ok): both are the encoder's
       * resolve, the writeback averaging the tile's four samples into the resolve texture */
      if (!img || c->depth_plane || c->store > (msaa ? 3 : 1) || c->load > 2) {
         MMD_REFUSE("mali-metal: not supported: colour attachment %u's level/slice/plane %llu/%llu/%llu, load %llu, "
                    "store %llu (M2: a level it has, a slice it has, load, clear or don't care, store or "
                    "don't care%s)", i,
                    (unsigned long long)c->level, (unsigned long long)c->slice, (unsigned long long)c->depth_plane,
                    (unsigned long long)c->load, (unsigned long long)c->store,
                    msaa ? "; MM_MSAA: or (store and) multisample resolve" : "");
         return NULL;
      }
      const bool resolves = msaa && c->store >= 2;
      struct mm_image *resolve = NULL;
      if (resolves && c->resolve_texture) {
         NmbTexture *r = c->resolve_texture;
         if (r->desc.type != 2 /* MTLTextureType2D */ || mo_xr_root(r) || mo_texture_format(r) != r->desc.format ||
             c->resolve_slice || !(resolve = mo_texture_level_image(r, c->resolve_level))) {
            MMD_REFUSE("mali-metal: not supported: colour attachment %u resolves into a texture of type %llu format "
                       "%llu, level/slice %llu/%llu (MM_MSAA: a 2D texture's level, slice 0, in its own format: the "
                       "writeback averages into the bytes the texture is; not an extended-range or YCbCr one)", i,
                       (unsigned long long)r->desc.type, (unsigned long long)r->desc.format,
                       (unsigned long long)c->resolve_level, (unsigned long long)c->resolve_slice);
            return NULL;
         }
      }
      pd.colors[i] = (struct mm_pass_color){
         .image = img,
         .load = (uint32_t)c->load,
         .store = resolves ? MM_STORE_RESOLVE : (uint32_t)c->store,
         .resolve = resolve, /* none: the encoder refuses the resolve by name */
         .clear = {(float)c->clear[0], (float)c->clear[1], (float)c->clear[2], (float)c->clear[3]},
      };
   }
   NmbEncoder *e = mo_encoder_take(cb);
   if (!e) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   if (!(e->pass = mm_pass_begin(cb->queue->device->dev, &pd))) {
      mo_encoder_return(cb, e);
      return NULL;
   }
   for (unsigned i = 0; i < MM_MAX_COLORS; i++) {
      const struct NmbPassAttachment *c = &desc->colors[i];
      if (c->texture && !mo_xr_note(e, c->texture, c->load == 1 /* MTLLoadActionLoad */,
                                    c->store == 1 /* MTLStoreActionStore */, c->store != 1)) {
         mm_pass_destroy(e->pass);
         e->pass = NULL;
         mo_encoder_return(cb, e);
         return NULL;
      }
   }
   /* recycled memory (N13): a target the pass clears (or does not load) and stores whole is written all over by the
    * tile writeback, so nothing is zeroed; one it loads, or stores in part, is zeroed first */
   for (unsigned i = 0; i < MM_MAX_COLORS + 2; i++) {
      const struct NmbPassAttachment *c = i < MM_MAX_COLORS ? &desc->colors[i] : zs_att[i - MM_MAX_COLORS];
      if (!c->texture)
         continue;
      /* a Depth32Float_Stencil8 stencil attachment writes the texture's Stencil8 half */
      const NmbTexture *ct = i == MM_MAX_COLORS + 1 && c->texture->stencil ? c->texture->stencil : c->texture;
      const NmbTexture *o = mo_texture_owner(ct);
      const uint64_t lw = ct->desc.width >> c->level, lh = ct->desc.height >> c->level;
      if (c->load != 1 && c->store == 1 && o->desc.type == 2 && desc->width >= (lw ? lw : 1) &&
          desc->height >= (lh ? lh : 1))
         mo_texture_written(ct, (unsigned)c->level);
      else if (c->load == 1 || c->store == 1)
         mo_texture_fresh(ct, (unsigned)c->level, 1);
      /* MM_MSAA: the resolve texture is written by the writeback, all of it when the pass covers its level */
      if (i < MM_MAX_COLORS && msaa && c->store >= 2 && c->resolve_texture) {
         const NmbTexture *r = c->resolve_texture;
         const uint64_t rw = r->desc.width >> c->resolve_level, rh = r->desc.height >> c->resolve_level;
         if (mo_texture_owner(r)->desc.type == 2 && desc->width >= (rw ? rw : 1) && desc->height >= (rh ? rh : 1))
            mo_texture_written(r, (unsigned)c->resolve_level);
         else
            mo_texture_fresh(r, (unsigned)c->resolve_level, 1);
      }
   }
   const int merge = has_zs || empty ? 0 : mo_pass_merge_mode(); /* one with depth, stencil or nothing is its own */
   if (merge)
      mo_pass_merge_try(cb, e, merge,
                        (uint64_t)(pd.width ? pd.width : desc->colors[0].texture->desc.width >> desc->colors[0].level) *
                           (pd.height ? pd.height : desc->colors[0].texture->desc.height >> desc->colors[0].level));
   cb->open = e;
   return e;
}

void
mmd_encoder_discard(NmbEncoder *e)
{
   if (!e)
      return;
   if (e->pass) {
      mm_pass_destroy(e->pass);
      e->pass = NULL;
   }
   NmbCommandBuffer *cb = e->cb;
   cb->open = NULL;
   mo_encoder_return(cb, e);
}

static void mo_blits_to_gpu(NmbCommandBuffer *cb, unsigned first);

bool
mmd_encoder_end(NmbEncoder *e)
{
   NmbCommandBuffer *cb = e->cb;
   if (!e->pass) { /* a blit encoder: its operations are already in the command buffer */
      cb->open = NULL;
      const unsigned first = e->first_blit;
      mo_encoder_return(cb, e);
      mo_blits_to_gpu(cb, first); /* P7: the ones the GPU can do, as passes */
      return true;
   }
   struct mmd_pass rec = {.pass = e->pass, .xr = e->xr, .nr_xr = e->nr_xr};
   if (!mm_pass_end(e->pass, &rec.vtc_jc, &rec.frag_jc)) {
      mmd_encoder_discard(e);
      return false;
   }
   if (mo_pass_checks_on())
      (void)mm_pass_record_jobs(e->pass, rec.vtc_jc, rec.frag_jc); /* P3: checked at the submit and after the wait */
   if (rec.nr_xr) {
      cb->open = NULL; /* G1: the conversions it needs before it, passes of their own */
      mo_conv_before(cb, &rec);
      cb->open = e;
   }
   if (cb->nr_passes == cb->cap_passes) {
      unsigned cap = cb->cap_passes ? cb->cap_passes * 2 : 4;
      struct mmd_pass *n = realloc(cb->passes, cap * sizeof(*n));
      if (!n) {
         mmd_encoder_discard(e);
         MMD_REFUSE("mali-metal: out of memory");
         return false;
      }
      cb->passes = n;
      cb->cap_passes = cap;
   }
   cb->passes[cb->nr_passes++] = rec;
   e->xr = NULL; /* the pass's now */
   e->nr_xr = 0;
   e->pass = NULL;
   cb->open = NULL;
   mo_encoder_return(cb, e);
   return true;
}

/* The binding table of a stage (0 compute, 1 vertex, 2 fragment) in this encoder: a render encoder's vertex and
 * fragment tables, a compute encoder's kernel table (slot 0); -1 for any other. */
static int
mo_stage_slot(const NmbEncoder *e, uint32_t stage)
{
   if (!e || !e->pass)
      return -1; /* a blit encoder binds nothing */
   if (e->compute)
      return stage == 0 ? 0 : -1;
   return stage == 1 || stage == 2 ? (int)stage - 1 : -1;
}

/* stage: 0 compute, 1 vertex, 2 fragment. */
bool
mmd_encoder_set_buffer(NmbEncoder *e, uint32_t stage, NmbBuffer *b, uint64_t offset, uint32_t index)
{
   const int s = mo_stage_slot(e, stage);
   if (s < 0 || index >= MM_MAX_BUFFERS) {
      MMD_REFUSE("mali-metal: not supported: buffer %u of stage %u (render encoders: vertex and fragment 0..30; "
                 "compute encoders: the kernel's 0..30)", index, stage);
      return false;
   }
   if (b && offset > b->length) {
      MMD_REFUSE("mali-metal: buffer %u's offset %llu is past its length", index, (unsigned long long)offset);
      return false;
   }
   e->buffer[s][index] = b;
   if (b && b->bo.imported && !__atomic_load_n(&b->cpu_exposed, __ATOMIC_ACQUIRE)) {
      pthread_mutex_lock(&b->device->imports_lock);
      __atomic_store_n(&b->cpu_exposed, true, __ATOMIC_RELEASE);
      b->cpu_dirty = true;
      pthread_mutex_unlock(&b->device->imports_lock);
   }
   e->bind[s][index] = (struct mm_buffer_binding){
      .gpu = b ? b->bo.gpu + offset : 0,
      .cpu = b && b->bo.cpu ? (const char *)b->bo.cpu + offset : NULL,
      .size = b ? (uint32_t)(b->length - offset > UINT32_MAX ? UINT32_MAX : b->length - offset) : 0,
   };
   if (b)
      e->bind_mask[s] |= 1u << index;
   else
      e->bind_mask[s] &= ~(1u << index);
   if (stage == 1) {
      e->vb[index] = e->bind[0][index].gpu;
      e->vb_size[index] = b ? b->length - offset : 0;
      if (b)
         e->vb_mask |= 1u << index;
   }
   return true;
}

bool
mmd_encoder_set_buffer_offset(NmbEncoder *e, uint32_t stage, uint64_t offset, uint32_t index)
{
   const int s = mo_stage_slot(e, stage);
   if (s < 0 || index >= MM_MAX_BUFFERS) {
      MMD_REFUSE("mali-metal: not supported: buffer %u of stage %u (render encoders: vertex and fragment 0..30; "
                 "compute encoders: the kernel's 0..30)", index, stage);
      return false;
   }
   NmbBuffer *b = e->buffer[s][index];
   if (!b) {
      MMD_REFUSE("mali-metal: an offset for buffer %u, which no setBuffer bound", index);
      return false;
   }
   return mmd_encoder_set_buffer(e, stage, b, offset, index);
}

/* setVertexBytes: and setFragmentBytes: (Metal: up to 4 KiB), copied now as Metal does. */
bool
mmd_encoder_set_bytes(NmbEncoder *e, uint32_t stage, const void *bytes, size_t length, uint32_t index)
{
   const int s = mo_stage_slot(e, stage);
   if (s < 0 || index >= MM_MAX_BUFFERS || length > 4096 || (length && !bytes)) {
      MMD_REFUSE("mali-metal: not supported: %zu bytes at buffer %u of stage %u (vertex and fragment, or a kernel's, "
                 "up to 4 KiB)", length, index, stage);
      return false;
   }
   const size_t need = length ? length : 1;
   void *copy = e->bytes[s][index];
   if (need > e->bytes_cap[s][index]) {
      copy = realloc(copy, need);
      if (!copy) {
         MMD_REFUSE("mali-metal: out of memory");
         return false;
      }
      e->bytes[s][index] = copy;
      e->bytes_cap[s][index] = need;
      e->bytes_mask[s] |= 1u << index;
   }
   if (length)
      memcpy(copy, bytes, length);
   e->buffer[s][index] = NULL;
   e->bind[s][index] = (struct mm_buffer_binding){.cpu = copy, .size = (uint32_t)length};
   e->bind_mask[s] |= 1u << index;
   if (stage == 1) {
      e->vb[index] = 0; /* vertex data by setVertexBytes: the pass copies it at the draw (mm_draw.vertex_bytes) */
      e->vb_size[index] = length;
      e->vb_mask |= 1u << index;
   }
   return true;
}

bool
mmd_encoder_set_texture(NmbEncoder *e, uint32_t stage, NmbTexture *t, uint32_t index)
{
   const int s = mo_stage_slot(e, stage);
   if (s < 0 || index >= MM_MAX_TEXTURES) {
      MMD_REFUSE("mali-metal: not supported: texture %u of stage %u (vertex and fragment, or kernel textures 0..%u)",
                 index, stage, MM_MAX_TEXTURES - 1);
      return false;
   }
   /* a multisampled texture (MM_MSAA) has no memory: its samples live in the tile buffer and leave resolved (a
    * memoryless one-sample texture is another matter: the pass merge reads it from the tile buffer, G1) */
   if (t && t->desc.type == 4 /* MTLTextureType2DMultisample */) {
      MMD_REFUSE("mali-metal: not supported: texture %u is a multisampled texture of format %llu, which has no memory "
                 "to sample or write (MM_MSAA: its samples live in the tile buffer)", index,
                 (unsigned long long)t->desc.format);
      return false;
   }
   /* an XR texture over a buffer is read (and, by a kernel that may write it, written) through its shadow */
   if (t && !mo_xr_note(e, t, true, e->compute && (t->desc.usage & 2 /* MTLTextureUsageShaderWrite */), false))
      return false;
   if (t) {
      mo_texture_fresh_all(t);
      mo_texture_owner(t)->afbc_used = true;
   }
   e->textures[s][index] = t ? t->image : NULL;
   if (t)
      e->tex_mask[s] |= (uint16_t)(1u << index);
   else
      e->tex_mask[s] &= (uint16_t)~(1u << index);
   return true;
}

bool
mmd_encoder_set_sampler(NmbEncoder *e, uint32_t stage, NmbSampler *s, uint32_t index)
{
   const int slot = mo_stage_slot(e, stage);
   if (slot < 0 || index >= MM_MAX_TEXTURES) {
      MMD_REFUSE("mali-metal: not supported: sampler %u of stage %u (vertex and fragment, or kernel samplers 0..%u)",
                 index, stage, MM_MAX_TEXTURES - 1);
      return false;
   }
   e->samplers[slot][index] = s ? s->s : NULL;
   if (s)
      e->samp_mask[slot] |= (uint16_t)(1u << index);
   else
      e->samp_mask[slot] &= (uint16_t)~(1u << index);
   return true;
}

bool
mmd_render_set_pipeline(NmbEncoder *e, NmbRenderPipeline *rp)
{
   e->pipeline = rp;
   return true;
}

bool
mmd_render_set_viewport(NmbEncoder *e, const double viewport[6])
{
   memcpy(e->viewport, viewport, sizeof(e->viewport));
   return true;
}

bool
mmd_render_set_scissor(NmbEncoder *e, const uint64_t rect[4])
{
   for (unsigned i = 0; i < 4; i++) {
      if (rect[i] > 16384) {
         MMD_REFUSE("mali-metal: a scissor past 16384");
         return false;
      }
   }
   /* An empty scissor (Metal allows a width or height of 0) passes nothing: the draws until the next scissor are
    * skipped, and the encoder's last real scissor is kept (the encoder's width 0 means "no scissor"). */
   e->scissor_empty = rect[2] == 0 || rect[3] == 0;
   if (!e->scissor_empty)
      for (unsigned i = 0; i < 4; i++)
         e->scissor[i] = (uint32_t)rect[i];
   return true;
}

/* ---- depth / stencil state, and the render state that needs no hardware yet ------------------------------ */

struct NmbDepthStencil {
   struct mmt_depth_stencil_state st;
};

/* A side's stencil is off when it is Metal's default (nil): compare Always, every operation Keep. */
static bool
mo_stencil_enabled(const struct NmbStencil *s)
{
   return !(s->compare == 7 && s->failure == 0 && s->depth_failure == 0 && s->pass == 0);
}

/* newDepthStencilStateWithDescriptor:, through mali-metal/tables (checked against Mesa's Panfrost depth/stencil
 * packing). Values outside Metal's enums refuse by name. */
NmbDepthStencil *
mmd_depth_stencil_new(NmbDevice *d, const struct NmbDepthStencilDescriptor *desc)
{
   (void)d;
   const struct NmbStencil *f = &desc->front, *b = &desc->back;
   struct mmt_depth_stencil_state st;
   bool ok = desc->compare <= 7 && desc->write <= 1;
   const uint64_t v[] = {f->compare, f->failure, f->depth_failure, f->pass, b->compare, b->failure, b->depth_failure, b->pass};
   for (unsigned i = 0; i < 8; i++)
      ok = ok && v[i] <= 7;
   /* Metal's two sides are independent: a nil side is Always/Keep, not the other side's (the table's "side off" is
    * Gallium's one-sided stencil, where the back takes the front's). So with either side on, both go as given. */
   const bool stencil = mo_stencil_enabled(f) || mo_stencil_enabled(b);
   ok = ok && mmt_depth_stencil_translate((uint32_t)desc->compare, desc->write != 0, stencil,
                                          (uint32_t)f->compare, (uint32_t)f->failure, (uint32_t)f->depth_failure,
                                          (uint32_t)f->pass, (uint8_t)f->read_mask, (uint8_t)f->write_mask,
                                          stencil, (uint32_t)b->compare, (uint32_t)b->failure,
                                          (uint32_t)b->depth_failure, (uint32_t)b->pass, (uint8_t)b->read_mask,
                                          (uint8_t)b->write_mask, 0, 0, 0, false, false, 0 /* clip */, &st);
   if (!ok) {
      MMD_REFUSE("mali-metal: not supported: a depth/stencil state outside Metal's values (compare %llu, write %llu, "
                 "stencil front %llu/%llu/%llu/%llu, back %llu/%llu/%llu/%llu)",
                 (unsigned long long)desc->compare, (unsigned long long)desc->write, (unsigned long long)f->compare,
                 (unsigned long long)f->failure, (unsigned long long)f->depth_failure, (unsigned long long)f->pass,
                 (unsigned long long)b->compare, (unsigned long long)b->failure, (unsigned long long)b->depth_failure,
                 (unsigned long long)b->pass);
      return NULL;
   }
   NmbDepthStencil *ds = calloc(1, sizeof(*ds));
   if (ds)
      ds->st = st;
   return ds;
}

void
mmd_depth_stencil_release(NmbDepthStencil *ds)
{
   free(ds);
}

/* setDepthStencilState: (nil: the default, no test, no writes). Metal applies it only with a depth or stencil
 * attachment; a pass with one refuses at render_encoder_new until mali-metal draws into one, so here it is recorded. */
bool
mmd_render_set_depth_stencil(NmbEncoder *e, NmbDepthStencil *ds)
{
   e->ds_set = ds != NULL;
   if (ds)
      e->ds = ds->st;
   else
      memset(&e->ds, 0, sizeof(e->ds));
   return true;
}

bool
mmd_render_set_stencil_reference(NmbEncoder *e, uint32_t front, uint32_t back)
{
   e->stencil_ref[0] = front & 0xff;
   e->stencil_ref[1] = back & 0xff;
   return true;
}

/* setDepthBias:slopeScale:clamp: acts on depth only: recorded, as the depth/stencil state. */
bool
mmd_render_set_depth_bias(NmbEncoder *e, float bias, float slope_scale, float clamp)
{
   e->depth_bias[0] = bias;
   e->depth_bias[1] = slope_scale;
   e->depth_bias[2] = clamp;
   return true;
}

/* setBlendColorRed:green:blue:alpha:. Only a pipeline with a constant blend factor reads it: on Bifrost v6 through a
 * blend shader, from the fragment function's FAU words 0-3, which each draw fills. */
bool
mmd_render_set_blend_color(NmbEncoder *e, const float color[4])
{
   memcpy(e->blend_color, color, sizeof(e->blend_color));
   return true;
}

/* The private setLineWidth:. Lines draw one pixel wide; 1 is accepted, any other width refuses by name. */
bool
mmd_render_set_line_width(NmbEncoder *e, float width)
{
   (void)e;
   if (width != 1.0f) {
      MMD_REFUSE("mali-metal: not supported: line width %g (lines are drawn 1 pixel wide)", (double)width);
      return false;
   }
   return true;
}

/* setVisibilityResultMode:offset:. Disabled (0) is what a pass without a visibility buffer has; Boolean and
 * Counting need the G72's occlusion counters and a resolve, not written: refused by name. */
bool
mmd_render_set_visibility_mode(NmbEncoder *e, uint64_t mode, uint64_t offset)
{
   (void)e;
   if (mode != 0) {
      MMD_REFUSE("mali-metal: not supported: visibility result mode %llu (offset %llu): occlusion queries",
                 (unsigned long long)mode, (unsigned long long)offset);
      return false;
   }
   return true;
}

/* setCullMode:, setFrontFacingWinding: and setTriangleFillMode:, translated at the draw by mali-metal/tables (culling
 * applies to triangles only). Lines fill has no Bifrost v6 equivalent: refused. */
bool
mmd_render_set_raster(NmbEncoder *e, uint64_t cull_mode, uint64_t winding, uint64_t fill_mode)
{
   struct mmt_draw_state st;
   if (cull_mode > UINT32_MAX || winding > UINT32_MAX || fill_mode > UINT32_MAX ||
       !mmt_draw_state_translate((uint32_t)cull_mode, (uint32_t)winding, (uint32_t)fill_mode, true, &st) ||
       st.fill_unsupported) {
      MMD_REFUSE("mali-metal: not supported: cull mode %llu, winding %llu, fill mode %llu%s%s",
                 (unsigned long long)cull_mode, (unsigned long long)winding, (unsigned long long)fill_mode,
                 st.reason ? ": " : "", st.reason ? st.reason : "");
      return false;
   }
   e->cull_mode = (uint32_t)cull_mode;
   e->winding = (uint32_t)winding;
   e->fill_mode = (uint32_t)fill_mode;
   return true;
}

/* Metal's null texture: a 1x1 texture of zeros (transparent black), made once a device, bound at every texture slot a
 * draw or dispatch leaves empty. Metal never asks an application to bind a texture its function does not sample, and
 * Bifrost counts textures up to the highest index a function uses (pan_compiler.c: texture_count =
 * BITSET_LAST_BIT(textures_used)): QuartzCore's image_rect_blit_frag samples texture 3 alone, so slots 0-2 need a
 * descriptor although nothing is bound there. The AIR front end also reserves a slot past a function's own textures
 * for air.get_null_texture_* (air_resource.null_texture: "the runtime owes it a 1x1 zero-filled texture") --
 * QuartzCore's Vfx functions declare 0..14 and read 15. A slot the function does sample and the application left
 * unbound is undefined in Metal; here it reads zero, never another texture's memory. A slot the function declares a
 * texture3d (QuartzCore's colour cubes) gets a 1x1x1 3D image, so the descriptor's dimension is the one its sample
 * instruction has; every other slot the 1x1 2D one (a 1D slot too: Mesa's v6 descriptor of a 1x1 2D image). */
enum mo_null_kind { MO_NULL_2D, MO_NULL_3D, MO_NULL_CUBE };

static struct mm_image *
mo_null_image(NmbDevice *d, enum mo_null_kind kind)
{
   struct mm_image **cache = kind == MO_NULL_3D ? &d->null_image_3d : kind == MO_NULL_CUBE ? &d->null_image_cube
                                                                                           : &d->null_image;
   struct mm_image *cached = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
   if (cached)
      return cached;
   pthread_mutex_lock(&d->stats_lock);
   NmbTexture **slot = kind == MO_NULL_3D     ? &d->null_texture_3d
                       : kind == MO_NULL_CUBE ? &d->null_texture_cube
                                              : &d->null_texture;
   if (!*slot) {
      const struct NmbTextureDescriptor desc = {.type = kind == MO_NULL_3D     ? 7
                                                        : kind == MO_NULL_CUBE ? 5 /* six 1x1 faces */
                                                                               : 2,
                                                .format = 70 /* RGBA8Unorm */, .width = 1,
                                                .height = 1, .depth = 1, .levels = 1, .samples = 1, .array_length = 1,
                                                .usage = 1};
      *slot = mmd_texture_new(d, &desc);
      if (*slot && (*slot)->bo.cpu)
         memset((*slot)->bo.cpu, 0, (*slot)->bo.size);
   }
   struct mm_image *image = *slot ? (*slot)->image : NULL;
   if (image)
      __atomic_store_n(cache, image, __ATOMIC_RELEASE);
   pthread_mutex_unlock(&d->stats_lock);
   return image;
}

static bool
mo_bind_stage_textures(NmbDevice *dev, const struct mo_stage_textures *st, struct mm_image *const bound_t[MM_MAX_TEXTURES],
                       struct mm_sampler *const bound_s[MM_MAX_TEXTURES], struct mm_image *out_t[MM_MAX_TEXTURES],
                       struct mm_sampler *out_s[MM_MAX_SAMPLERS], uint32_t *out_ntex, uint32_t *out_nsamp)
{
   *out_ntex = st->tex_count;
   *out_nsamp = st->samp_count;
   if (st->tex_count) {
      struct mm_image *null_image = mo_null_image(dev, MO_NULL_2D);
      struct mm_image *null_3d = st->d3 ? mo_null_image(dev, MO_NULL_3D) : null_image;
      struct mm_image *null_cube = st->cube ? mo_null_image(dev, MO_NULL_CUBE) : null_image;
      if (!null_image || !null_3d || !null_cube)
         return false;
      for (uint32_t i = 0; i < st->tex_count; i++)
         out_t[i] = bound_t[i]            ? bound_t[i]
                    : (st->d3 >> i) & 1   ? null_3d
                    : (st->cube >> i) & 1 ? null_cube
                                          : null_image;
   }
   if (st->samp_count)
      mo_samplers_bind(&st->samplers, bound_s, out_s, st->samp_count);
   return true;
}

static bool
mo_draw(NmbEncoder *e, struct mm_draw *d, uint32_t instances, uint32_t base_instance)
{
   if (!e->pass || e->compute) {
      MMD_REFUSE("mali-metal: a draw in a %s encoder", e->compute ? "compute" : "blit");
      return false;
   }
   if (instances == 0)
      return true; /* Metal draws nothing */
   d->instance_count = instances;
   d->base_instance = base_instance;
   if (!e->pipeline) {
      MMD_REFUSE("mali-metal: a draw without a render pipeline state");
      return false;
   }
   NmbRenderPipeline *rp = e->pipeline;
   d->pipeline = rp->p;
   if (e->scissor_empty)
      return true; /* an empty scissor: nothing of the draw is inside it */
   struct mmt_draw_state st;
   const bool polygon = d->primitive == MM_PRIM_TRIANGLE || d->primitive == MM_PRIM_TRIANGLE_STRIP;
   d->cull_front = d->cull_back = d->front_ccw = false;
   if (mmt_draw_state_translate(e->cull_mode, e->winding, e->fill_mode, polygon, &st)) {
      d->cull_front = st.cull_front;
      d->cull_back = st.cull_back;
      d->front_ccw = st.front_face_ccw;
   }
   d->buffer_mask_valid = true;
   for (unsigned s = 0; s < 2; s++) {
      uint32_t m = e->bind_mask[s];
      d->buffer_mask[s] = m;
      while (m) {
         const unsigned i = (unsigned)__builtin_ctz(m);
         m &= m - 1;
         d->buffers[s][i] = e->bind[s][i];
      }
   }
   memcpy(d->blend_color, e->blend_color, sizeof(d->blend_color));
   for (unsigned s = 0; s < rp->slots; s++) {
      const uint32_t idx = rp->slot_buffer[s];
      d->vertex_buffers[s] = e->vb[idx];
      d->vertex_buffer_size[s] = e->vb_size[idx];
      d->vertex_bytes[s] = d->vertex_buffers[s] ? NULL : ((e->bind_mask[0] >> idx) & 1 ? e->bind[0][idx].cpu : NULL);
   }
   NmbDevice *dev = e->cb->queue->device;
   if (!mo_bind_stage_textures(dev, &rp->stages[0], e->textures[0], e->samplers[0], d->vs_textures, d->vs_samplers,
                               &d->vs_texture_count, &d->vs_sampler_count) ||
       !mo_bind_stage_textures(dev, &rp->stages[1], e->textures[1], e->samplers[1], d->textures, d->samplers,
                               &d->texture_count, &d->sampler_count))
      return false;
   memcpy(d->viewport, e->viewport, sizeof(d->viewport));
   memcpy(d->scissor, e->scissor, sizeof(d->scissor));
   /* MM_DEPTH: the encoder's depth/stencil state, stencil references and depth bias, for a pass with a depth or a
    * stencil attachment (mm_pass_draw ignores it in any other) */
   memset(&d->zs, 0, sizeof(d->zs));
   d->zs.set = e->ds_set;
   d->zs.multisample_misc = e->ds.multisample_misc;
   d->zs.stencil_mask_misc = e->ds.stencil_mask_misc;
   d->zs.stencil_front = e->ds.stencil_front;
   d->zs.stencil_back = e->ds.stencil_back;
   d->zs.reference_front = (uint8_t)e->stencil_ref[0];
   d->zs.reference_back = (uint8_t)e->stencil_ref[1];
   d->zs.bias = e->depth_bias[0];
   d->zs.slope_scale = e->depth_bias[1];
   d->zs.bias_clamp = e->depth_bias[2];
   return mm_pass_draw(e->pass, d);
}

bool
mmd_render_draw(NmbEncoder *e, uint64_t primitive, uint32_t start, uint32_t count, uint32_t instances,
                uint32_t base_instance)
{
   struct mm_draw d;
   d.primitive = (uint32_t)primitive;
   d.vertex_start = start;
   d.vertex_count = count;
   d.index_size = 0;
   d.index_gpu = 0;
   d.index_cpu = NULL;
   d.base_vertex = 0;
   return mo_draw(e, &d, instances, base_instance);
}

/* index_type: MTLIndexTypeUInt16 (0) or UInt32 (1). The indices' range is read on the CPU (mm_pass_draw): the buffer
 * must be mapped, as Metal's shared and managed buffers are. */
bool
mmd_render_draw_indexed(NmbEncoder *e, uint64_t primitive, uint32_t count, uint64_t index_type, NmbBuffer *indices,
                        uint64_t offset, uint32_t instances, int32_t base_vertex, uint32_t base_instance)
{
   const uint32_t size = index_type == 0 ? 2 : index_type == 1 ? 4 : 0;
   if (!size || !indices) {
      MMD_REFUSE("mali-metal: an indexed draw with index type %llu and %s index buffer", (unsigned long long)index_type,
                 indices ? "an" : "no");
      return false;
   }
   if (offset % size || offset > indices->length || (uint64_t)count * size > indices->length - offset) {
      MMD_REFUSE("mali-metal: %u indices at offset %llu do not fit the index buffer (%llu bytes)", count,
                 (unsigned long long)offset, (unsigned long long)indices->length);
      return false;
   }
   struct mm_draw d;
   d.primitive = (uint32_t)primitive;
   d.vertex_start = 0;
   d.vertex_count = count;
   d.index_size = size;
   d.index_gpu = indices->bo.gpu + offset;
   d.index_cpu = indices->bo.cpu ? (const char *)indices->bo.cpu + offset : NULL;
   d.base_vertex = base_vertex;
   return mo_draw(e, &d, instances, base_instance);
}

/* ---- purgeable state, fences ------------------------------------------------------------------------------------- */

/* setPurgeableState: answers the state before. The driver never purges: a volatile or empty resource keeps its memory
 * and its bytes (what Metal allows: the contents of an emptied resource are undefined, not gone), so the state is only
 * remembered. MTLPurgeableState: 1 keep current (a query), 2 non-volatile, 3 volatile, 4 empty. */
static uint64_t
mo_purgeable(uint64_t *slot, uint64_t state)
{
   const uint64_t before = *slot ? *slot : 2;
   if (state < 1 || state > 4) {
      MMD_REFUSE("mali-metal: MTLPurgeableState %llu", (unsigned long long)state);
      return 0;
   }
   if (state != 1)
      *slot = state;
   return before;
}

uint64_t
mmd_texture_set_purgeable_state(const NmbTexture *t, uint64_t state)
{
   return t ? mo_purgeable(&((NmbTexture *)t)->purgeable, state) : 0;
}

uint64_t
mmd_buffer_set_purgeable_state(const NmbBuffer *b, uint64_t state)
{
   return b ? mo_purgeable(&((NmbBuffer *)b)->purgeable, state) : 0;
}

/* MTLFence: the completion thread submits a command buffer's passes one after another and waits for each before the
 * next, and a queue's command buffers in commit order (Metal's fences order encoders of one queue), so whatever an
 * encoder updates a fence after is done before any later encoder that waits on it starts. A fence is an object to hold; updating and waiting have nothing to add. */
NmbFence *
mmd_fence_new(NmbDevice *d)
{
   NmbFence *f = calloc(1, sizeof(*f));
   if (!f) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   f->device = d;
   return f;
}

void
mmd_fence_release(NmbFence *f)
{
   free(f);
}

bool
mmd_encoder_update_fence(NmbEncoder *e, NmbFence *f, uint64_t stages)
{
   (void)stages;
   if (!e || !f) {
      MMD_REFUSE("mali-metal: updateFence: without an encoder or a fence");
      return false;
   }
   return true;
}

bool
mmd_encoder_wait_fence(NmbEncoder *e, NmbFence *f, uint64_t stages)
{
   (void)stages;
   if (!e || !f) {
      MMD_REFUSE("mali-metal: waitForFence: without an encoder or a fence");
      return false;
   }
   return true;
}

/* ---- blit encoder ------------------------------------------------------------------------------------------ */

/* Every blit runs on the CPU, on the command buffer's completion thread, at its place between the passes: after
 * each earlier pass of the command buffer has been waited for, before any later one is submitted. That makes it
 * exact on this tile-based GPU: a pass's colour reaches memory only when its fragment job completes, which the wait
 * already waits for, and nothing of a later pass is in flight. Imported memory (IOSurfaces, no-copy buffers:
 * cacheable pages the Mali does not snoop) is cleaned and invalidated around the copy, as around a pass.
 * The cost is the copy's: memcpy speed for buffers and rows, a box filter per level for mipmaps. That is cheap for
 * the small uploads and levels CoreAnimation blits, and about a millisecond for a full-screen texture; a GPU copy
 * pass is the later step if the phone shows big ones. Textures are 2D, slice 0, as everything else here. */

NmbEncoder *
mmd_blit_encoder_new(NmbCommandBuffer *cb)
{
   if (cb->committed || cb->open) {
      MMD_REFUSE("mali-metal: an encoder on a committed command buffer or beside an open one");
      return NULL;
   }
   NmbEncoder *e = mo_encoder_take(cb);
   if (!e) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   e->first_blit = cb->nr_blits;
   cb->open = e;
   return e;
}

static bool
mo_blit_add(NmbEncoder *e, const char *call, struct mmd_blit_op op)
{
   NmbCommandBuffer *cb = e ? e->cb : NULL;
   if (!e || e->pass || cb->open != e) {
      MO_REFUSE(call, "mali-metal: a blit outside an open blit encoder");
      return false;
   }
   if (cb->nr_blits == cb->cap_blits) {
      const unsigned cap = cb->cap_blits ? cb->cap_blits * 2 : 8;
      struct mmd_blit_op *n = realloc(cb->blits, cap * sizeof(*n));
      if (!n) {
         MO_REFUSE(call, "mali-metal: out of memory");
         return false;
      }
      cb->blits = n;
      cb->cap_blits = cap;
   }
   op.at = cb->nr_passes;
   op.seq = cb->seq++;
   cb->blits[cb->nr_blits++] = op;
   return true;
}

static uint8_t *
mo_buffer_cpu(const NmbBuffer *b)
{
   return b ? b->bo.cpu : NULL;
}

/* A slice's level's place: its size, its offset from mo_texture_cpu() and its row pitch (one-level textures over a
 * buffer or an IOSurface: the pitch they were made with). */
static bool
mo_texture_level(const NmbTexture *t, uint64_t slice, uint64_t level, uint32_t *w, uint32_t *h, uint64_t *offset,
                 uint32_t *pitch)
{
   if (!t || level >= t->desc.levels || !t->image || slice >= mo_texture_slices(t))
      return false;
   mm_image_level(t->image, (unsigned)level, w, h, offset, pitch);
   if (mm_image_layers(t->image) > 1) { /* a cube, an array or a view of one: Mesa's layout */
      *offset += mm_image_layer_offset(t->image) + slice * mm_image_face_stride(t->image);
   } else if (!t->of && t->desc.levels == 1) {
      *offset = 0;
      *pitch = (uint32_t)t->row_pitch;
   }
   return true;
}

/* Before a CPU blit with t: an AFBC texture the GPU has not used yet (no attachment, binding or view of it) is
 * demoted in place to the linear layout (its memory was sized for both, mo_texture_new_held), as zeroed memory in
 * either layout is a texture of zeroes; one already used is refused (counted). Blits on the GPU (#559's pass
 * machinery) would keep it AFBC; until then this keeps every blit's bytes right. */
static bool
mo_afbc_settle(const char *call, NmbTexture *t)
{
   if (!t || !mm_image_is_afbc(t->image))
      return true;
   if (t->afbc_used || t->of || t->refs != 1 || t->afbc_old) {
      __atomic_add_fetch(&mo_afbc_refused, 1, __ATOMIC_RELAXED);
      MO_REFUSE(call, "mali-metal: not supported: a CPU blit with an AFBC private texture the GPU has used "
                "(AFBC is on by default; MM_AFBC=0 makes such textures linear)");
      return false;
   }
   const uint64_t pitch = mo_row_pitch(t->desc.format, t->desc.width);
   struct mm_image *lin = mm_image_new_dim(t->device->dev, t->desc.format, false, t->desc.width, t->desc.height, 1,
                                           t->base, (uint32_t)pitch);
   if (!lin) {
      mm_set_call(call);
      return false;
   }
   if (t->swizzle && !mm_image_swizzle(lin, t->swizzle)) {
      mm_set_call(call);
      mm_image_destroy(lin);
      return false;
   }
   t->afbc_old = t->image;
   t->image = lin;
   t->row_pitch = pitch;
   __atomic_add_fetch(&mo_afbc_demoted, 1, __ATOMIC_RELAXED);
   return true;
}

/* A region [x, x + w) x [y, y + h) of a slice's level; z 0, depth 1 but in a 3D texture, where [z, z + d) */
static bool
mo_blit_region(const char *call, const NmbTexture *t, uint64_t slice, uint64_t level, const uint64_t origin[3],
               const uint64_t size[3])
{
   uint32_t lw = 0, lh = 0, ld = 1, pitch;
   uint64_t off, zs;
   uint32_t bw, bh;
   if (t && mm_image_is_afbc(t->image)) {
      /* a backstop: every blit settles its AFBC textures first (mo_afbc_settle) */
      MO_REFUSE(call, "mali-metal: not supported: a CPU blit with an AFBC private texture");
      return false;
   }
   if (mo_xr_root((NmbTexture *)t)) {
      /* its shadow is filled and drained at pass boundaries only (N11); a blit on the CPU would see neither */
      MO_REFUSE(call, "mali-metal: not supported: a blit with an extended-range texture over a buffer (format %llu)",
                (unsigned long long)t->desc.format);
      return false;
   }
   if (!t || !mo_block(mo_texture_format(t), &bw, &bh) || !mo_texture_cpu(t)) {
      MO_REFUSE(call, "mali-metal: not supported: a blit with a texture that is memoryless or of format %llu",
                t ? (unsigned long long)t->desc.format : 0ull);
      return false;
   }
   if (slice >= mo_texture_slices(t) ||
       (t->desc.type != 7 /* MTLTextureType3D */ && (origin[2] || size[2] != 1))) {
      MO_REFUSE(call, "mali-metal: not supported: a blit of slice %llu, z %llu, depth %llu (an array's slices, a cube's "
                "faces, else slice 0; 3D: z slices of slice 0)", (unsigned long long)slice,
                (unsigned long long)origin[2], (unsigned long long)size[2]);
      return false;
   }
   if (level < t->desc.levels)
      mm_image_level_3d(t->image, (unsigned)level, &ld, &zs);
   if (!mo_texture_level(t, slice, level, &lw, &lh, &off, &pitch) || origin[0] > lw || size[0] > lw - origin[0] ||
       origin[1] > lh || size[1] > lh - origin[1] || origin[2] > ld || size[2] > ld - origin[2]) {
      MO_REFUSE(call, "mali-metal: a blit region outside level %llu of the texture", (unsigned long long)level);
      return false;
   }
   return mo_block_region(call, t->desc.format, origin[0], origin[1], size[0], size[1], lw, lh);
}

static bool
mo_blit_buffer_range(const char *call, const NmbBuffer *b, uint64_t offset, uint64_t size)
{
   if (!mo_buffer_cpu(b) || offset > b->length || size > b->length - offset) {
      MO_REFUSE(call, "mali-metal: a blit range [%llu, +%llu) outside its buffer", (unsigned long long)offset,
                (unsigned long long)size);
      return false;
   }
   return true;
}

bool
mmd_blit_copy_buffer(NmbEncoder *e, NmbBuffer *source, uint64_t source_offset, NmbBuffer *destination,
                     uint64_t destination_offset, uint64_t size)
{
   if (!mo_blit_buffer_range("blit_copy_buffer", source, source_offset, size) ||
       !mo_blit_buffer_range("blit_copy_buffer", destination, destination_offset, size))
      return false;
   return mo_blit_add(e, "blit_copy_buffer", (struct mmd_blit_op){.kind = MMD_BLIT_COPY_BUFFER, .sb = source,
                      .db = destination, .so = source_offset, .dof = destination_offset, .size = size});
}

bool
mmd_blit_fill_buffer(NmbEncoder *e, NmbBuffer *b, uint64_t start, uint64_t end, uint8_t value)
{
   if (end < start || !mo_blit_buffer_range("blit_fill_buffer", b, start, end - start))
      return false;
   return mo_blit_add(e, "blit_fill_buffer", (struct mmd_blit_op){.kind = MMD_BLIT_FILL, .db = b, .dof = start,
                      .size = end - start, .value = value});
}

bool
mmd_blit_copy_texture(NmbEncoder *e, NmbTexture *source, uint64_t source_slice, uint64_t source_level,
                      const uint64_t source_origin[3], const uint64_t size[3], NmbTexture *destination,
                      uint64_t destination_slice, uint64_t destination_level, const uint64_t destination_origin[3])
{
   const char *call = "blit_copy_texture";
   if (!mo_afbc_settle(call, source) || !mo_afbc_settle(call, destination) || !mo_blit_region(call, source, source_slice, source_level, source_origin, size) ||
       !mo_blit_region(call, destination, destination_slice, destination_level, destination_origin, size))
      return false;
   uint32_t sbw, sbh, dbw, dbh;
   if ((mo_compressed(source->desc.format) || mo_compressed(destination->desc.format)) &&
       source->desc.format != destination->desc.format) {
      MO_REFUSE(call, "mali-metal: not supported: a texture copy between formats %llu and %llu (N11: a compressed "
                "texture copies to and from its own format only, in blocks)", (unsigned long long)source->desc.format,
                (unsigned long long)destination->desc.format);
      return false;
   }
   if (mo_block(mo_texture_format(source), &sbw, &sbh) != mo_block(mo_texture_format(destination), &dbw, &dbh)) {
      MO_REFUSE(call, "mali-metal: a texture copy between formats %llu and %llu of other sizes",
                (unsigned long long)source->desc.format, (unsigned long long)destination->desc.format);
      return false;
   }
   mo_texture_fresh_all(source);
   mo_texture_fresh_all(destination);
   return mo_blit_add(e, call, (struct mmd_blit_op){.kind = MMD_BLIT_COPY_TEXTURE, .st = source, .dt = destination,
                      .sl = source_level, .dl = destination_level, .sx = source_origin[0], .sy = source_origin[1],
                      .dx = destination_origin[0], .dy = destination_origin[1], .w = size[0], .h = size[1],
                      .sz = source_origin[2], .dz = destination_origin[2], .d = size[2], .ss = source_slice,
                      .ds = destination_slice});
}

bool
mmd_blit_buffer_to_texture(NmbEncoder *e, NmbBuffer *source, uint64_t offset, uint64_t bytes_per_row,
                           uint64_t bytes_per_image, const uint64_t size[3], NmbTexture *destination, uint64_t slice,
                           uint64_t level, const uint64_t origin[3])
{
   const char *call = "blit_buffer_to_texture";
   if (!mo_afbc_settle(call, destination) || !mo_blit_region(call, destination, slice, level, origin, size) ||
       mo_texture_held(destination, call, "a buffer's bytes into"))
      return false;
   uint32_t bw, bh;
   const uint64_t bb = mo_block(destination->desc.format, &bw, &bh);
   const uint64_t row = (size[0] + bw - 1) / bw * bb, rows = (size[1] + bh - 1) / bh; /* rows of blocks */
   if (bytes_per_row < row || (size[2] > 1 && bytes_per_image < bytes_per_row * rows) ||
       !mo_blit_buffer_range(call, source, offset,
                             rows && size[2] ? (size[2] - 1) * bytes_per_image + bytes_per_row * (rows - 1) + row : 0))
      return false;
   mo_texture_fresh_all(destination);
   return mo_blit_add(e, call, (struct mmd_blit_op){.kind = MMD_BLIT_BUFFER_TO_TEXTURE, .sb = source, .dt = destination,
                      .so = offset, .bpr = bytes_per_row, .dl = level, .dx = origin[0], .dy = origin[1],
                      .w = size[0], .h = size[1], .dz = origin[2], .d = size[2], .bpi = bytes_per_image, .ds = slice});
}

bool
mmd_blit_texture_to_buffer(NmbEncoder *e, NmbTexture *source, uint64_t slice, uint64_t level, const uint64_t origin[3],
                           const uint64_t size[3], NmbBuffer *destination, uint64_t offset, uint64_t bytes_per_row,
                           uint64_t bytes_per_image)
{
   const char *call = "blit_texture_to_buffer";
   if (!mo_afbc_settle(call, source) || !mo_blit_region(call, source, slice, level, origin, size) || mo_texture_held(source, call, "the bytes of"))
      return false;
   uint32_t bw, bh;
   const uint64_t bb = mo_block(source->desc.format, &bw, &bh);
   const uint64_t row = (size[0] + bw - 1) / bw * bb, rows = (size[1] + bh - 1) / bh; /* rows of blocks */
   if (bytes_per_row < row || (size[2] > 1 && bytes_per_image < bytes_per_row * rows) ||
       !mo_blit_buffer_range(call, destination, offset,
                             rows && size[2] ? (size[2] - 1) * bytes_per_image + bytes_per_row * (rows - 1) + row : 0))
      return false;
   mo_texture_fresh_all(source);
   return mo_blit_add(e, call, (struct mmd_blit_op){.kind = MMD_BLIT_TEXTURE_TO_BUFFER, .st = source, .db = destination,
                      .dof = offset, .bpr = bytes_per_row, .sl = level, .sx = origin[0], .sy = origin[1],
                      .w = size[0], .h = size[1], .sz = origin[2], .d = size[2], .bpi = bytes_per_image, .ss = slice});
}

/* The formats generateMipmapsForTexture: filters here: every channel an 8-bit normalized one (unorm, or sRGB, which
 * is averaged in linear light, as the GPU's own filtering of it is). */
static bool
mo_mipmap_format(uint64_t format, unsigned *channels, bool *srgb)
{
   struct mmt_pixel_format_info fi;
   if (format > UINT32_MAX || !mmt_pixel_format((uint32_t)format, &fi) || !fi.supported || fi.block_w != 1 ||
       fi.planes != 1 || fi.depth_stencil || fi.held_as_rgba16f || !fi.linear_filter)
      return false;
   switch (format) {
   case 10: case 11:                          /* R8Unorm, R8Unorm_sRGB */
      *channels = 1; break;
   case 30: case 31:                          /* RG8Unorm, RG8Unorm_sRGB */
      *channels = 2; break;
   case 70: case 71: case 80: case 81:        /* RGBA8Unorm(_sRGB), BGRA8Unorm(_sRGB) */
      *channels = 4; break;
   default:
      return false;
   }
   *srgb = fi.srgb;
   return fi.bytes_per_block == *channels;
}

bool
mmd_blit_generate_mipmaps(NmbEncoder *e, NmbTexture *t)
{
   unsigned channels;
   bool srgb;
   if (t && !mo_afbc_settle("blit_generate_mipmaps", t))
      return false;
   if (!t || !mo_texture_cpu(t) ||
       (!mo_mipmap_format(mo_texture_format(t), &channels, &srgb) && !mm_mipmap_format_ok(mo_texture_format(t)))) {
      MO_REFUSE("blit_generate_mipmaps", "mali-metal: not supported: generating the mipmaps of %s %llu (filterable "
                "colour formats with memory: not integer, depth/stencil, compressed, planar or memoryless)",
                t && !mo_texture_cpu(t) ? "a memoryless texture of format" : "format",
                t ? (unsigned long long)t->desc.format : 0ull);
      return false;
   }
   if (t->desc.type != 0 && t->desc.type != 2) {
      /* the levels are made for slice 0 (MTLTextureType1D, 2D); an array's, a cube's or a 3D texture's other slices
       * and depths would keep what they held */
      MO_REFUSE("blit_generate_mipmaps", "mali-metal: not supported: generating the mipmaps of a texture of type "
                "%llu (1D and 2D textures)", (unsigned long long)t->desc.type);
      return false;
   }
   mo_texture_fresh_all(t);
   return mo_blit_add(e, "blit_generate_mipmaps", (struct mmd_blit_op){.kind = MMD_BLIT_MIPMAPS, .dt = t});
}

static float mo_srgb_lut[256];
static pthread_once_t mo_srgb_once = PTHREAD_ONCE_INIT;

static void
mo_srgb_init(void)
{
   for (unsigned i = 0; i < 256; i++) {
      const float c = (float)i / 255.0f;
      mo_srgb_lut[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
   }
}

static uint8_t
mo_srgb_encode(float l)
{
   const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
   const float v = c * 255.0f + 0.5f;
   return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)v;
}

/* Level l + 1 from level l: the mean of each 2x2 block (a 1-texel edge, where a size is odd or 1, is clamped). */
static void
mo_mipmap_level(uint8_t *base, const NmbTexture *t, unsigned level, unsigned channels, bool srgb)
{
   uint32_t sw, sh, dw, dh, sp, dp;
   uint64_t so, dof;
   mo_texture_level(t, 0, level, &sw, &sh, &so, &sp);
   mo_texture_level(t, 0, level + 1, &dw, &dh, &dof, &dp);
   for (uint32_t y = 0; y < dh; y++) {
      const uint32_t y0 = y * 2 < sh ? y * 2 : sh - 1, y1 = y * 2 + 1 < sh ? y * 2 + 1 : y0;
      const uint8_t *r0 = base + so + (uint64_t)y0 * sp, *r1 = base + so + (uint64_t)y1 * sp;
      uint8_t *d = base + dof + (uint64_t)y * dp;
      for (uint32_t x = 0; x < dw; x++) {
         const uint32_t x0 = x * 2 < sw ? x * 2 : sw - 1, x1 = x * 2 + 1 < sw ? x * 2 + 1 : x0;
         for (unsigned c = 0; c < channels; c++) {
            const uint8_t a = r0[x0 * channels + c], b = r0[x1 * channels + c], p = r1[x0 * channels + c],
                          q = r1[x1 * channels + c];
            /* alpha (the 4th channel) is linear in sRGB formats */
            if (srgb && !(channels == 4 && c == 3))
               d[x * channels + c] = mo_srgb_encode(
                  (mo_srgb_lut[a] + mo_srgb_lut[b] + mo_srgb_lut[p] + mo_srgb_lut[q]) * 0.25f);
            else
               d[x * channels + c] = (uint8_t)((a + b + p + q + 2) >> 2);
         }
      }
   }
}

/* What the processors wrote or are about to read of imported memory: cleaned and invalidated (the pages are
 * cacheable and the Mali does not snoop them). Memory mali-metal allocated needs nothing. */
static void
mo_blit_sync(NmbDevice *d, const struct mm_bo *bo)
{
   struct mm_gpu *gpu = d->gpu;
   if (!bo || !bo->imported || !gpu->sync_by_caller || !gpu->ops->sync)
      return;
   const struct mm_range r = {.gpu = bo->gpu, .size = bo->size, .written = true};
   gpu->ops->sync(gpu->impl, &r, 1);
}

static const struct mm_bo *
mo_texture_bo(const NmbTexture *t)
{
   if (!t)
      return NULL;
   if (t->of)
      return mo_texture_bo(t->of);
   return t->on ? &t->on->bo : &t->bo;
}

static bool
mo_blit_run(NmbDevice *d, const struct mmd_blit_op *op)
{
   const double t0 = mo_now();
   const struct mm_bo *in[2] = {op->sb ? &op->sb->bo : NULL, mo_texture_bo(op->st)};
   const struct mm_bo *out[2] = {op->db ? &op->db->bo : NULL, mo_texture_bo(op->dt)};
   for (unsigned i = 0; i < 2; i++) {
      mo_blit_sync(d, in[i]);
      mo_blit_sync(d, out[i]);
   }
   uint32_t w, h, ld, sp = 0, dp = 0;
   uint64_t so = 0, dof = 0, szs = 0, dzs = 0;
   const uint8_t *src = NULL;
   uint8_t *dst = NULL;
   uint64_t bpp = 0;
   uint32_t bw = 1, bh = 1; /* the texture's texel block: 1x1, or a compressed one's (one format on both sides) */
   switch (op->kind) {
   case MMD_BLIT_COPY_BUFFER:
      memmove(mo_buffer_cpu(op->db) + op->dof, mo_buffer_cpu(op->sb) + op->so, op->size);
      break;
   case MMD_BLIT_FILL:
      memset(mo_buffer_cpu(op->db) + op->dof, op->value, op->size);
      break;
   case MMD_BLIT_COPY_TEXTURE:
   case MMD_BLIT_BUFFER_TO_TEXTURE:
   case MMD_BLIT_TEXTURE_TO_BUFFER:
      if (op->st) {
         mo_texture_level(op->st, op->ss, op->sl, &w, &h, &so, &sp);
         mm_image_level_3d(op->st->image, (unsigned)op->sl, &ld, &szs);
         bpp = mo_block(mo_texture_format(op->st), &bw, &bh);
         src = mo_texture_cpu(op->st) + so + op->sz * szs + op->sy / bh * sp;
         src += op->sx / bw * bpp;
      } else {
         src = mo_buffer_cpu(op->sb) + op->so;
         sp = 0;
         szs = op->bpi;
      }
      if (op->dt) {
         mo_texture_level(op->dt, op->ds, op->dl, &w, &h, &dof, &dp);
         mm_image_level_3d(op->dt->image, (unsigned)op->dl, &ld, &dzs);
         bpp = mo_block(mo_texture_format(op->dt), &bw, &bh);
         dst = mo_texture_cpu(op->dt) + dof + op->dz * dzs + op->dy / bh * dp;
         dst += op->dx / bw * bpp;
      } else {
         dst = mo_buffer_cpu(op->db) + op->dof;
         dzs = op->bpi;
      }
      /* z slices: a 3D texture's surface stride, a buffer's bytes per image (one slice elsewhere: depth 1) */
      for (uint64_t z = 0; z < (op->d ? op->d : 1); z++)
         for (uint64_t r = 0; r < (op->h + bh - 1) / bh; r++) /* rows of blocks */
            memmove(dst + z * dzs + r * (op->dt ? dp : op->bpr), src + z * szs + r * (op->st ? sp : op->bpr),
                    (op->w + bw - 1) / bw * bpp);
      break;
   case MMD_BLIT_MIPMAPS: {
      unsigned channels;
      bool srgb;
      if (mo_mipmap_format(mo_texture_format(op->dt), &channels, &srgb)) {
         /* 8-bit unorm and sRGB: integer means, sRGB through a table (exact, and the common case) */
         pthread_once(&mo_srgb_once, mo_srgb_init);
         for (unsigned l = 0; l + 1 < op->dt->desc.levels; l++)
            mo_mipmap_level(mo_texture_cpu(op->dt), op->dt, l, channels, srgb);
         break;
      }
      /* every other filterable format (BGR5A1, RGBA16Float, RGB10A2, RG11B10Float, ...): through floats */
      uint8_t *base = mo_texture_cpu(op->dt);
      for (unsigned l = 0; l + 1 < op->dt->desc.levels; l++) {
         uint32_t sw, sh, dw, dh, sp, dp;
         uint64_t so, dof;
         mo_texture_level(op->dt, 0, l, &sw, &sh, &so, &sp);
         mo_texture_level(op->dt, 0, l + 1, &dw, &dh, &dof, &dp);
         mm_mipmap_level_cpu(mo_texture_format(op->dt), base + so, sw, sh, sp, base + dof, dw, dh, dp);
      }
      break;
   }
   }
   for (unsigned i = 0; i < 2; i++)
      mo_blit_sync(d, out[i]);
   static const char *const kinds[] = {"blit copy buffer", "blit fill", "blit copy texture", "blit buffer to texture",
                                       "blit texture to buffer", "blit mipmaps"};
   const NmbTexture *tex = op->dt ? op->dt : op->st;
   uint64_t bytes = op->size;
   if (op->kind == MMD_BLIT_MIPMAPS && op->dt)
      bytes = op->dt->desc.width * op->dt->desc.height * 4;
   else if (op->kind >= MMD_BLIT_COPY_TEXTURE && op->kind <= MMD_BLIT_TEXTURE_TO_BUFFER)
      bytes = (op->w + bw - 1) / bw * bpp * ((op->h + bh - 1) / bh) * (op->d ? op->d : 1);
   mo_cpu_note(MO_CPU_BLIT, t0, bytes, kinds[op->kind], tex ? tex->desc.width : op->size, tex ? tex->desc.height : 1,
               tex ? tex->desc.format : 0);
   return true;
}

/* ---- P7: blits as GPU passes ------------------------------------------------------------------------------------
 *
 * A blit on the CPU (mo_blit_run) splits its command buffer: the command buffer runs synced (it waits for every
 * earlier one, then for each pass before the blit), and the copy reads the source through the driver's write-combined
 * mapping (about 25 MB/s on the phone: some 200 ms for a full-screen texture). A texture copy and a mipmap chain the
 * GPU can do are made here, when their blit encoder ends, into ordinary passes: the built-in textured quad
 * (mm_vs_pos_uv, mm_fs_textured) drawn into the destination level, sampling the source level with a sampler whose
 * level range is that one level. The command buffer then has one GPU segment, no CPU wait and no CPU read.
 *
 *   - a copy: same format both sides, a colour format the GPU renders and filters, not sRGB or snorm (the round trip
 *     through floats is exact for unorm, float and packed float formats only), 2D, one sample, not the same level of
 *     one texture, neither side a shadowed XR or YCbCr texture; nearest sampling at the texels' centres. A copy that
 *     covers the whole destination level does not load it.
 *   - mipmaps: a 2D colour texture of a format the GPU renders and filters (sRGB included: it filters in linear and
 *     encodes on store, as Metal's does); each level from the one above, bilinear at the centre of each 2x2 block.
 *
 * Every other blit stays on the CPU at its place. mm_gpu_blit_mutation (tests): 1 keeps every blit on the CPU. */
unsigned mm_gpu_blit_mutation;
/* The fake GPU decodes passes and runs no shader: a blit made a pass there would leave its destination unwritten, and
 * the tests that read a blit's result back (test_m3, test_n71) compare it with the CPU's. There blits stay on the CPU
 * unless a test that checks the passes themselves (test_n11_xr's P7) sets this. */
unsigned mm_gpu_blit_on_fake;

struct mo_gpu_blit {
   pthread_mutex_t lock;
   bool failed;
   NmbLibrary *lib;
   NmbFunction *vs, *fs;
   NmbSampler *nearest[16], *linear[16];
   struct {
      uint64_t format;
      NmbRenderPipeline *rp;
   } rp[32];
   unsigned nr_rp;
};

static void
mo_gpu_blit_destroy(NmbDevice *d)
{
   struct mo_gpu_blit *g = d->gpu_blit;
   if (!g)
      return;
   for (unsigned i = 0; i < g->nr_rp; i++)
      mmd_render_pipeline_release(g->rp[i].rp);
   for (unsigned i = 0; i < 16; i++) {
      mmd_sampler_release(g->nearest[i]);
      mmd_sampler_release(g->linear[i]);
   }
   mmd_function_release(g->vs);
   mmd_function_release(g->fs);
   mmd_library_release(g->lib);
   pthread_mutex_destroy(&g->lock);
   free(g);
   d->gpu_blit = NULL;
}

/* The pipeline for FORMAT and the sampler for LEVEL (linear or nearest), made at first use; false when the GPU
 * cannot (the caller keeps the blit on the CPU). Refusals made here are not the caller's: the last error is kept. */
static bool
mo_gpu_blit_state(NmbDevice *d, uint64_t format, unsigned level, bool linear, NmbRenderPipeline **rp,
                  NmbSampler **smp)
{
   static pthread_mutex_t make_lock = PTHREAD_MUTEX_INITIALIZER;
   pthread_mutex_lock(&make_lock);
   if (!d->gpu_blit) {
      struct mo_gpu_blit *g = calloc(1, sizeof(*g));
      if (g) {
         pthread_mutex_init(&g->lock, NULL);
         g->lib = mmd_library_new(d, mmd_builtin_magic, sizeof(mmd_builtin_magic) - 1, false);
         g->vs = g->lib ? mmd_function_new(g->lib, "mm_vs_pos_uv") : NULL;
         g->fs = g->lib ? mmd_function_new(g->lib, "mm_fs_textured") : NULL;
         g->failed = !g->vs || !g->fs;
      }
      d->gpu_blit = g;
   }
   pthread_mutex_unlock(&make_lock);
   struct mo_gpu_blit *g = d->gpu_blit;
   if (!g || g->failed || level >= 16)
      return false;
   pthread_mutex_lock(&g->lock);
   *rp = NULL;
   for (unsigned i = 0; i < g->nr_rp; i++)
      if (g->rp[i].format == format)
         *rp = g->rp[i].rp;
   if (!*rp && g->nr_rp < 32) {
      struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
      if (rpd) {
         rpd->vertex = g->vs;
         rpd->fragment = g->fs;
         rpd->colors[0] = (struct NmbColorAttachment){.format = format, .write_mask = 0xf};
         rpd->vertex_inputs = 1;
         rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30}; /* float2 position */
         rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30}; /* float2 texture coordinate */
         rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
         *rp = mmd_render_pipeline_new(d, rpd);
         free(rpd);
      }
      if (*rp) {
         g->rp[g->nr_rp].format = format;
         g->rp[g->nr_rp++].rp = *rp;
      }
   }
   NmbSampler **slot = linear ? &g->linear[level] : &g->nearest[level];
   if (!*slot) {
      const struct NmbSamplerDescriptor sd = {.min_filter = linear, .mag_filter = linear, .mip_filter = 1,
                                              .normalized = 1, .lod_min = (float)level, .lod_max = (float)level};
      *slot = mmd_sampler_new(d, &sd);
   }
   *smp = *slot;
   const bool ok = *rp && *smp;
   pthread_mutex_unlock(&g->lock);
   return ok;
}

/* A colour format the GPU renders into and filters, one plane, uncompressed, not held as another */
static bool
mo_gpu_blit_format(uint64_t format, bool copy)
{
   struct mmt_pixel_format_info fi;
   if (format > UINT32_MAX || !mmt_pixel_format((uint32_t)format, &fi) || !fi.supported || !fi.render_target ||
       !fi.texturable || !fi.linear_filter || fi.depth_stencil || fi.block_w != 1 || fi.block_h != 1 ||
       fi.planes != 1 || fi.held_as_rgba16f || mo_held_format(format) != format)
      return false;
   /* a copy is bytes: through floats only where every code comes back as itself (not sRGB, not snorm's two -1s) */
   static const uint64_t snorm[] = {12, 22, 32, 62, 72, 112};
   if (copy) {
      if (fi.srgb)
         return false;
      for (unsigned i = 0; i < sizeof(snorm) / sizeof(snorm[0]); i++)
         if (format == snorm[i])
            return false;
   }
   return true;
}

/* One pass: the region (w x h at dx, dy) of DST's level DL drawn from SRC's level SL at (sx, sy), nearest or (a
 * mipmap level) bilinear. */
static bool
mo_gpu_blit_pass(NmbCommandBuffer *cb, NmbTexture *dst, unsigned dl, uint64_t dx, uint64_t dy, uint64_t w, uint64_t h,
                 NmbTexture *src, unsigned sl, uint64_t sx, uint64_t sy, uint64_t sw_region, uint64_t sh_region,
                 bool linear)
{
   NmbDevice *d = cb->queue->device;
   NmbRenderPipeline *rp;
   NmbSampler *smp;
   uint32_t dlw, dlh, slw, slh, pitch;
   uint64_t off;
   if (!mo_texture_level(dst, 0, dl, &dlw, &dlh, &off, &pitch) || !mo_texture_level(src, 0, sl, &slw, &slh, &off, &pitch) ||
       !mo_gpu_blit_state(d, dst->desc.format, sl, linear, &rp, &smp))
      return false;
   const bool whole = dx == 0 && dy == 0 && w == dlw && h == dlh;
   struct NmbRenderPassDescriptor *pd = calloc(1, sizeof(*pd));
   if (!pd)
      return false;
   pd->colors[0] = (struct NmbPassAttachment){.texture = dst, .level = dl, .load = whole ? 0 : 1, .store = 1};
   pd->width = dlw;
   pd->height = dlh;
   NmbEncoder *e = mmd_render_encoder_new(cb, pd);
   free(pd);
   if (!e)
      return false;
   const float u0 = (float)sx / slw, v0 = (float)sy / slh, u1 = (float)(sx + sw_region) / slw,
               v1 = (float)(sy + sh_region) / slh;
   const float quad[16] = {-1, -1, u0, v1, 1, -1, u1, v1, -1, 1, u0, v0, 1, 1, u1, v0};
   const double vp[6] = {(double)dx, (double)dy, (double)w, (double)h, 0.0, 1.0};
   const uint64_t sc[4] = {dx, dy, w, h};
   const bool ok = mmd_render_set_pipeline(e, rp) && mmd_encoder_set_bytes(e, 1, quad, sizeof(quad), 30) &&
                   mmd_encoder_set_texture(e, 2, src, 0) && mmd_encoder_set_sampler(e, 2, smp, 0) &&
                   mmd_render_set_viewport(e, vp) && mmd_render_set_scissor(e, sc) &&
                   mmd_render_draw(e, 4 /* triangle strip */, 0, 4, 1, 0);
   if (!ok) {
      mmd_encoder_discard(e);
      return false;
   }
   return mmd_encoder_end(e);
}

/* The passes for one blit, or false (nothing made: the blit stays on the CPU) */
static bool
mo_gpu_blit_op(NmbCommandBuffer *cb, const struct mmd_blit_op *op, unsigned *passes)
{
   *passes = 0;
   if (op->kind == MMD_BLIT_COPY_TEXTURE) {
      NmbTexture *st = op->st, *dt = op->dt;
      if (!st || !dt || mo_xr_root(st) || mo_xr_root(dt) || st->desc.format != dt->desc.format ||
          !mo_gpu_blit_format(dt->desc.format, true) || st->desc.type != 2 || dt->desc.type != 2 ||
          st->desc.samples > 1 || dt->desc.samples > 1 || op->sz || op->dz || op->d > 1 || !op->w || !op->h ||
          !mo_texture_cpu(dt) || (mo_texture_owner(st) == mo_texture_owner(dt) && op->sl + st->first_level ==
                                  op->dl + dt->first_level))
         return false;
      if (!mo_gpu_blit_pass(cb, dt, (unsigned)op->dl, op->dx, op->dy, op->w, op->h, st, (unsigned)op->sl, op->sx,
                            op->sy, op->w, op->h, false))
         return false;
      *passes = 1;
      return true;
   }
   if (op->kind == MMD_BLIT_MIPMAPS) {
      NmbTexture *t = op->dt;
      if (!t || mo_xr_root(t) || t->desc.type != 2 || t->desc.samples > 1 || t->desc.levels < 2 ||
          !mo_gpu_blit_format(t->desc.format, false) || !mo_texture_cpu(t))
         return false;
      for (unsigned l = 0; l + 1 < t->desc.levels; l++) {
         uint32_t w, h, sw, sh, pitch;
         uint64_t off;
         if (!mo_texture_level(t, 0, l + 1, &w, &h, &off, &pitch) || !mo_texture_level(t, 0, l, &sw, &sh, &off, &pitch))
            return false;
         if (!mo_gpu_blit_pass(cb, t, l + 1, 0, 0, w, h, t, l, 0, 0, sw, sh, true))
            return false; /* the levels made are made again on the CPU, after them */
         ++*passes;
      }
      return true;
   }
   return false;
}

/* At the end of a blit encoder: its blits from FIRST on, each made passes where the GPU can, the rest left on the CPU
 * at the place they now take (after any pass made before them). */
static void
mo_blits_to_gpu(NmbCommandBuffer *cb, unsigned first)
{
   if (mm_gpu_blit_mutation == 1 || (cb->queue->device->fake && !mm_gpu_blit_on_fake))
      return;
   unsigned keep = first;
   const unsigned n = cb->nr_blits;
   for (unsigned i = first; i < n; i++) {
      struct mmd_blit_op op = cb->blits[i];
      unsigned passes = 0;
      const bool gpu = mo_gpu_blit_op(cb, &op, &passes);
      if (passes) {
         pthread_mutex_lock(&mo_cpu.lock);
         mo_cpu.gpu_blits += gpu;
         mo_cpu.gpu_passes += passes;
         pthread_mutex_unlock(&mo_cpu.lock);
      }
      if (gpu)
         continue;
      op.at = cb->nr_passes;
      cb->blits[keep++] = op;
   }
   cb->nr_blits = keep;
   mm_set_error("%s", "");
}

uint64_t
mm_objects_texture_base(const NmbTexture *t)
{
   return t ? t->base : 0;
}

void
mm_objects_cpu_stats(struct mm_cpu_stats *out)
{
   pthread_mutex_lock(&mo_cpu.lock);
   *out = (struct mm_cpu_stats){.cpu_blits = mo_cpu.n[MO_CPU_BLIT], .gpu_blits = mo_cpu.gpu_blits,
                                .gpu_passes = mo_cpu.gpu_passes, .synced = mo_cpu.synced};
   pthread_mutex_unlock(&mo_cpu.lock);
}

/* ---- binary archives ------------------------------------------------------------------------------------------ */

/* A binary archive here keeps no binaries: mali-metal's shader cache (the device's cache directory) keeps every
 * compiled function, keyed by its AIR and constants, whether or not an archive named it. Adding a pipeline makes it
 * (so its shaders are compiled and cached, as Metal's add does) and counts it; serializing writes a short text file
 * saying so; an archive opened from a file takes any file (another driver's archive included) as an empty archive. */
struct NmbBinaryArchive {
   NmbDevice *device;
   uint64_t render, compute;
};

NmbBinaryArchive *
mmd_binary_archive_new(NmbDevice *d, const char *path)
{
   if (path) {
      FILE *f = fopen(path, "rb");
      if (!f) {
         MMD_REFUSE("mali-metal: binary archive %s cannot be opened", path);
         return NULL;
      }
      fclose(f);
   }
   NmbBinaryArchive *a = calloc(1, sizeof(*a));
   if (!a) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   a->device = d;
   return a;
}

void
mmd_binary_archive_release(NmbBinaryArchive *a)
{
   free(a);
}

bool
mmd_binary_archive_add_render(NmbBinaryArchive *a, const struct NmbRenderPipelineDescriptor *desc)
{
   NmbRenderPipeline *rp = mmd_render_pipeline_new(a->device, desc);
   if (!rp)
      return false; /* its refusal or failure, by the pipeline's name */
   mmd_render_pipeline_release(rp);
   a->render++;
   return true;
}

bool
mmd_binary_archive_serialize(NmbBinaryArchive *a, const char *path)
{
   FILE *f = path ? fopen(path, "w") : NULL;
   if (!f) {
      MMD_REFUSE("mali-metal: binary archive %s cannot be written", path ? path : "(no path)");
      return false;
   }
   fprintf(f, "mali-metal binary archive: %llu render and %llu compute pipelines were added; the binaries are in "
           "mali-metal's shader cache, not here\n", (unsigned long long)a->render, (unsigned long long)a->compute);
   const bool ok = fclose(f) == 0;
   if (!ok)
      MMD_REFUSE("mali-metal: binary archive %s cannot be written", path);
   return ok;
}

/* ---- heaps ---------------------------------------------------------------------------------------------------- */

/* A heap here is a budget, not one allocation: each resource made from it is its own allocation, counted against the
 * heap's size. Metal allows it: resources of a heap that alias each other have undefined contents once another
 * alias is written, so separate memory is a valid answer, with more memory used than the heap's size suggests.
 * makeAliasable gives a resource's bytes back to the heap's count (its memory is freed with the resource). A
 * placement heap takes the offsets it is given (heapOffset answers them); an automatic heap places at the next
 * aligned byte of its count. */
struct NmbHeap {
   NmbDevice *device;
   uint64_t type, size, used, purgeable;
   unsigned refs; /* the frontend's, and one for each resource made from it */
   unsigned full; /* resources an automatic heap had no room for (logged: the first) */
};

static pthread_mutex_t mo_heap_lock = PTHREAD_MUTEX_INITIALIZER; /* every heap's `used`, `full` and its resources' `aliasable` */

#define MO_HEAP_ALIGN 16384ull /* a page: what every allocation of this driver is rounded to */

static uint64_t
mo_heap_round(uint64_t bytes)
{
   return (bytes + MO_HEAP_ALIGN - 1) & ~(MO_HEAP_ALIGN - 1);
}

static void
mo_heap_unref(struct NmbHeap *h)
{
   if (h && mo_let_go(&h->refs))
      free(h);
}

/* the resource's bytes given back to the heap's count, once */
static void
mo_heap_count_no_more(struct mo_heap_ref *r)
{
   pthread_mutex_lock(&mo_heap_lock);
   if (!r->aliasable)
      r->heap->used -= r->bytes;
   r->aliasable = true;
   pthread_mutex_unlock(&mo_heap_lock);
}

static void
mo_heap_drop(struct mo_heap_ref *r)
{
   if (!r->heap)
      return;
   mo_heap_count_no_more(r);
   mo_heap_unref(r->heap);
   r->heap = NULL;
}

bool
mmd_device_heap_buffer_size_and_align(const NmbDevice *d, uint64_t length, uint64_t options, uint64_t out[2])
{
   (void)d;
   (void)options;
   out[0] = mo_heap_round(length ? length : 1);
   out[1] = MO_HEAP_ALIGN;
   return true;
}

bool
mmd_device_heap_texture_size_and_align(const NmbDevice *d, const struct NmbTextureDescriptor *in, uint64_t out[2])
{
   struct NmbTextureDescriptor held_desc = in ? *in : (struct NmbTextureDescriptor){0};
   held_desc.format = mo_held_format(held_desc.format); /* a held format's size is RGBA16Float's (mmd_texture_new) */
   const struct NmbTextureDescriptor *desc = in ? &held_desc : NULL;
   if (!mo_texture_desc_ok(desc, true))
      return false;
   const uint64_t bytes = mo_texture_bytes((NmbDevice *)d, desc);
   if (!bytes) {
      mm_set_call("device_heap_texture_size_and_align");
      return false;
   }
   out[0] = mo_heap_round(bytes);
   out[1] = MO_HEAP_ALIGN;
   return true;
}

NmbHeap *
mmd_heap_new(NmbDevice *d, uint64_t type, uint64_t size, uint64_t options)
{
   (void)options;
   if (type > 1 || size == 0) {
      MMD_REFUSE("mali-metal: not supported: a heap of type %llu and %llu bytes (automatic 0 and placement 1)",
                 (unsigned long long)type, (unsigned long long)size);
      return NULL;
   }
   NmbHeap *h = calloc(1, sizeof(*h));
   if (!h) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   h->device = d;
   h->type = type;
   h->size = mo_heap_round(size);
   h->refs = 1;
   return h;
}

void
mmd_heap_release(NmbHeap *h)
{
   mo_heap_unref(h);
}

uint64_t
mmd_heap_size(const NmbHeap *h)
{
   return h->size;
}

uint64_t
mmd_heap_used_size(const NmbHeap *h)
{
   return h->used;
}

uint64_t
mmd_heap_allocated_size(const NmbHeap *h)
{
   return h->size;
}

uint64_t
mmd_heap_max_available_size(const NmbHeap *h, uint64_t alignment)
{
   (void)alignment; /* every place is page aligned, past any alignment Metal asks for */
   return h->used >= h->size ? 0 : h->size - h->used;
}

uint64_t
mmd_heap_set_purgeable_state(const NmbHeap *h, uint64_t state)
{
   NmbHeap *m = (NmbHeap *)h;
   const uint64_t before = m->purgeable ? m->purgeable : 2;
   if (state >= 2 && state <= 4)
      m->purgeable = state;
   return before;
}

/* Room for `bytes` at `offset` (UINT64_MAX: the heap places it): placement heaps take the offset they are given */
static bool
mo_heap_take_locked(NmbHeap *h, const char *call, uint64_t bytes, uint64_t offset, struct mo_heap_ref *r)
{
   const uint64_t need = mo_heap_round(bytes);
   if (h->type == 1 && offset == UINT64_MAX) {
      MO_REFUSE(call, "mali-metal: a resource of a placement heap without an offset");
      return false;
   }
   const uint64_t at = h->type == 1 ? offset : h->used;
   if (h->type == 0 && need > h->size - (h->used < h->size ? h->used : h->size)) {
      /* N11: a full automatic heap is Metal's answer, not a refusal: nil, and the caller (Core Animation) makes the
       * resource elsewhere -- what maxAvailableSizeWithAlignment: told it. The error says OutOfMemory(Heap), the
       * frontend's mark for an answer it does not log (the old path's words); the first of each heap is logged here,
       * so the phone still sees a heap fill up once. */
      if (!h->full++)
         mm_log("mali-metal: %s: an automatic heap of %llu bytes is full: %llu used, %llu asked (a nil, as Metal; "
                "later ones of this heap not logged)",
                call, (unsigned long long)h->size, (unsigned long long)h->used, (unsigned long long)need);
      mm_set_error("mali-metal: OutOfMemory(Heap): %llu bytes do not fit a heap of %llu (%llu used)",
                   (unsigned long long)need, (unsigned long long)h->size, (unsigned long long)h->used);
      return false;
   }
   if (at > h->size || need > h->size - at) {
      MO_REFUSE(call, "mali-metal: %llu bytes at %llu do not fit a heap of %llu (%llu used)", (unsigned long long)need,
                (unsigned long long)at, (unsigned long long)h->size, (unsigned long long)h->used);
      return false;
   }
   h->used += need;
   mo_hold(&h->refs);
   *r = (struct mo_heap_ref){.heap = h, .offset = at, .bytes = need};
   return true;
}

static bool
mo_heap_take(NmbHeap *h, const char *call, uint64_t bytes, uint64_t offset, struct mo_heap_ref *r)
{
   pthread_mutex_lock(&mo_heap_lock);
   const bool ok = mo_heap_take_locked(h, call, bytes, offset, r);
   pthread_mutex_unlock(&mo_heap_lock);
   return ok;
}

NmbBuffer *
mmd_heap_new_buffer(const NmbHeap *h, uint64_t length, uint64_t options, uint64_t offset)
{
   NmbHeap *m = (NmbHeap *)h;
   struct mo_heap_ref r;
   if (!mo_heap_take(m, "heap_new_buffer", length, offset, &r))
      return NULL;
   NmbBuffer *b = mmd_buffer_new(m->device, length, options, NULL);
   if (!b) {
      mo_heap_drop(&r);
      return NULL;
   }
   b->heap = r;
   return b;
}

NmbTexture *
mmd_heap_new_texture(const NmbHeap *h, const struct NmbTextureDescriptor *desc, uint64_t offset)
{
   if (mo_ycc_elsewhere(desc, "heap_new_texture"))
      return NULL;
   NmbHeap *m = (NmbHeap *)h;
   uint64_t sa[2];
   struct mo_heap_ref r;
   if (!mmd_device_heap_texture_size_and_align(m->device, desc, sa) ||
       !mo_heap_take(m, "heap_new_texture", sa[0], offset, &r))
      return NULL;
   NmbTexture *t = mmd_texture_new(m->device, desc);
   if (!t) {
      mo_heap_drop(&r);
      return NULL;
   }
   t->heap = r;
   return t;
}

bool
mmd_buffer_make_aliasable(const NmbBuffer *b)
{
   struct mo_heap_ref *r = (struct mo_heap_ref *)&b->heap;
   if (r->heap)
      mo_heap_count_no_more(r);
   return true;
}

bool
mmd_buffer_is_aliasable(const NmbBuffer *b)
{
   return b->heap.aliasable;
}

uint64_t
mmd_buffer_heap_offset(const NmbBuffer *b)
{
   return b->heap.heap ? b->heap.offset : 0;
}

bool
mmd_texture_make_aliasable(const NmbTexture *t)
{
   struct mo_heap_ref *r = (struct mo_heap_ref *)&t->heap;
   if (r->heap)
      mo_heap_count_no_more(r);
   return true;
}

bool
mmd_texture_is_aliasable(const NmbTexture *t)
{
   return t->heap.aliasable;
}

uint64_t
mmd_texture_heap_offset(const NmbTexture *t)
{
   return t->heap.heap ? t->heap.offset : 0;
}

/* newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage: (private): a 2D texture over a buffer's bytes, as
 * newTextureWithDescriptor:offset:bytesPerRow:, at the linear alignment the device answers (64 bytes). */
NmbTexture *
mmd_texture_new_linear(NmbBuffer *b, const struct NmbTextureDescriptor *desc, uint64_t offset, uint64_t bytes_per_row,
                       uint64_t bytes_per_image)
{
   if (mo_ycc_elsewhere(desc, "texture_new_linear"))
      return NULL;
   (void)bytes_per_image; /* one slice */
   if (!b || !desc) {
      MMD_REFUSE("mali-metal: a linear texture without a buffer or a descriptor");
      return NULL;
   }
   if (offset % 64 || bytes_per_row % 64) {
      MMD_REFUSE("mali-metal: a linear texture at %llu, %llu bytes a row: not at the device's 64-byte alignment",
                 (unsigned long long)offset, (unsigned long long)bytes_per_row);
      return NULL;
   }
   NmbTexture *t = mmd_texture_new_on_buffer(b, desc, offset, bytes_per_row, false);
   if (!t)
      mm_set_call("texture_new_linear");
   return t;
}

/* ---- compute (M3) ------------------------------------------------------------------------------------------ */

/* A kernel, compiled once for every threadgroup size (src/air.c mm_compile_air_kernel): the size and the grid come from
 * the driver's table at each dispatch, device buffers are global memory at the addresses there. What it does not do
 * is refused by name when the pipeline is made: texture writes (v6's attribute images), SIMD-group functions (a
 * Bifrost group is 4 threads), a device buffer chosen at run time. */
struct NmbComputePipeline {
   NmbDevice *device;
   struct mm_kernel *k;
   uint64_t max_threads;
   struct mo_samplers samplers;
   uint32_t textures_3d; /* bit n: the kernel's texture n is a texture3d (mo_textures_3d) */
   uint32_t textures_cube; /* bit n: ... a texturecube or depthcube (mo_textures_cube) */
};

#define MO_EXECUTION_WIDTH 4 /* a Bifrost v6 warp (pan_subgroup_size(6)) */

static NmbComputePipeline *
mo_compute_pipeline(NmbDevice *d, NmbFunction *fn, uint64_t max_threads)
{
   if (!fn || !fn->air || mm_air_function_type(fn->air) != 3) {
      MO_REFUSE("compute_pipeline_new", "mali-metal: %s",
                !fn ? "a compute pipeline without a function"
                    : "not supported: a compute pipeline of a function that is not a kernel");
      return NULL;
   }
   NmbComputePipeline *cp = calloc(1, sizeof(*cp));
   if (!cp) {
      MO_REFUSE("compute_pipeline_new", "mali-metal: out of memory");
      return NULL;
   }
   mm_set_call("compute_pipeline_new");
   cp->textures_3d = mo_textures_3d(fn->air);
   cp->textures_cube = mo_textures_cube(fn->air);
   if (!(cp->k = mm_kernel_new(d->dev, fn->air)) || !mo_samplers_make(d, "compute_pipeline_new", fn->air, &cp->samplers)) {
      mo_samplers_free(&cp->samplers);
      mm_kernel_destroy(cp->k);
      free(cp);
      return NULL;
   }
   mm_set_call(NULL);
   cp->device = d;
   cp->max_threads = max_threads && max_threads < MO_THREADS_PER_GROUP ? max_threads : MO_THREADS_PER_GROUP;
   return cp;
}

NmbComputePipeline *
mmd_compute_pipeline_new(NmbDevice *d, NmbFunction *fn)
{
   const double t0 = mo_now();
   NmbComputePipeline *cp = mo_compute_pipeline(d, fn, 0);
   mo_count_pipeline(d, t0, cp != NULL);
   return cp;
}

NmbComputePipeline *
mmd_compute_pipeline_new_with_options(NmbDevice *d, NmbFunction *fn, const struct NmbPipelineOptions *options)
{
   if (!mo_archive_lookup_only(options))
      return mmd_compute_pipeline_new(d, fn);
   mm_set_cache_only(true);
   NmbComputePipeline *cp = mmd_compute_pipeline_new(d, fn);
   const bool missed = mm_cache_only_missed();
   mm_set_cache_only(false);
   if (!cp && missed)
      mo_archive_missed("compute_pipeline_new_with_options", options);
   return cp;
}

/* MTLComputePipelineDescriptor: maxTotalThreadsPerThreadgroup lowers the pipeline's maximum;
 * threadGroupSizeIsMultipleOfThreadExecutionWidth and the buffers' mutability are hints. */
NmbComputePipeline *
mmd_compute_pipeline_new_with_descriptor(NmbDevice *d, const struct NmbComputePipelineDescriptor *desc,
                                         const struct NmbPipelineOptions *options)
{
   if (!desc) {
      MMD_REFUSE("mali-metal: a compute pipeline without a descriptor");
      return NULL;
   }
   if (desc->linked.function_count || desc->indirect || desc->adding_binary_functions) {
      MO_REFUSE("compute_pipeline_new_with_descriptor", "mali-metal: not supported: this compute pipeline (%s)",
                desc->indirect ? "indirect command buffers" : "linked or binary functions");
      return NULL;
   }
   const bool lookup = mo_archive_lookup_only(options);
   if (lookup)
      mm_set_cache_only(true);
   const double t0 = mo_now();
   NmbComputePipeline *cp = mo_compute_pipeline(d, desc->function, desc->max_threads);
   mo_count_pipeline(d, t0, cp != NULL);
   if (lookup) {
      const bool missed = mm_cache_only_missed();
      mm_set_cache_only(false);
      if (!cp && missed)
         mo_archive_missed("compute_pipeline_new_with_descriptor", options);
   }
   return cp;
}

void
mmd_compute_pipeline_release(NmbComputePipeline *cp)
{
   if (!cp)
      return;
   mm_kernel_destroy(cp->k);
   mo_samplers_free(&cp->samplers);
   free(cp);
}

uint64_t
mmd_compute_pipeline_max_threads(const NmbComputePipeline *cp)
{
   return cp ? cp->max_threads : 0;
}

uint64_t
mmd_compute_pipeline_execution_width(const NmbComputePipeline *cp)
{
   return cp ? MO_EXECUTION_WIDTH : 0;
}

uint64_t
mmd_compute_pipeline_static_threadgroup_memory(const NmbComputePipeline *cp)
{
   struct mm_kernel_props p;
   if (!cp)
      return 0;
   mm_kernel_get_props(cp->k, &p);
   return p.static_threadgroup_bytes;
}

/* requiredThreadsPerThreadgroup: none (0, 0, 0), as Metal answers for a kernel that sets none. */
bool
mmd_compute_pipeline_required_threads(const NmbComputePipeline *cp, uint64_t out[3])
{
   if (!cp || !out) {
      MMD_REFUSE("mali-metal: requiredThreadsPerThreadgroup without a pipeline or an answer");
      return false;
   }
   out[0] = out[1] = out[2] = 0;
   return true;
}

bool
mmd_binary_archive_add_compute(NmbBinaryArchive *a, NmbFunction *fn)
{
   NmbComputePipeline *cp = mmd_compute_pipeline_new(a->device, fn);
   if (!cp)
      return false;
   mmd_compute_pipeline_release(cp);
   a->compute++;
   return true;
}

bool
mmd_binary_archive_add_compute_descriptor(NmbBinaryArchive *a, const struct NmbComputePipelineDescriptor *desc)
{
   NmbComputePipeline *cp = mmd_compute_pipeline_new_with_descriptor(a->device, desc, NULL);
   if (!cp)
      return false;
   mmd_compute_pipeline_release(cp);
   a->compute++;
   return true;
}

/* A compute encoder is a pass of its own: its dispatches in one chain of COMPUTE jobs, submitted and waited for as a
 * render pass is, between the passes before and after it. */
NmbEncoder *
mmd_compute_encoder_new(NmbCommandBuffer *cb)
{
   if (cb->committed || cb->open) {
      MMD_REFUSE("mali-metal: an encoder on a committed command buffer or beside an open one");
      return NULL;
   }
   NmbEncoder *e = mo_encoder_take(cb);
   if (!e) {
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   if (!(e->pass = mm_compute_begin(cb->queue->device->dev))) {
      mo_encoder_return(cb, e);
      MMD_REFUSE("mali-metal: out of memory");
      return NULL;
   }
   e->compute = true;
   cb->open = e;
   return e;
}

bool
mmd_compute_set_pipeline(NmbEncoder *e, NmbComputePipeline *cp)
{
   if (!e || !e->compute) {
      MMD_REFUSE("mali-metal: setComputePipelineState: outside a compute encoder");
      return false;
   }
   e->kernel = cp;
   return true;
}

/* setThreadgroupMemoryLength:atIndex: -- the kernel's [[threadgroup(0)]] argument (the front end takes one, at
 * index 0); Metal wants a multiple of 16 bytes. */
bool
mmd_compute_set_threadgroup_memory(NmbEncoder *e, uint32_t length, uint32_t index)
{
   if (!e || !e->compute) {
      MMD_REFUSE("mali-metal: setThreadgroupMemoryLength: outside a compute encoder");
      return false;
   }
   if (index != 0) {
      MMD_REFUSE("mali-metal: not supported: threadgroup memory at index %u (a kernel's [[threadgroup(0)]] only)",
                 index);
      return false;
   }
   if (length % 16 || length > MM_DISPATCH_MAX_WLS) {
      MMD_REFUSE("mali-metal: %u bytes of threadgroup memory (a multiple of 16, at most %u)", length,
                 MM_DISPATCH_MAX_WLS);
      return false;
   }
   e->threadgroup_length = length;
   return true;
}

/* dispatchThreadgroups: (threads false: size is the grid in threadgroups) and dispatchThreads: (true: in threads).
 * A grid of threads that is not whole threadgroups needs non-uniform threadgroups, which Metal has from Apple4; this
 * device claims Apple2, so that is refused by name rather than rounded up into threads the kernel would not expect. */
bool
mmd_compute_dispatch(NmbEncoder *e, const uint64_t size[3], const uint64_t per_group[3], bool threads)
{
   if (!e || !e->compute) {
      MMD_REFUSE("mali-metal: a dispatch outside a compute encoder");
      return false;
   }
   if (!e->kernel) {
      MMD_REFUSE("mali-metal: a dispatch without a compute pipeline state");
      return false;
   }
   struct mm_dispatch d = {.kernel = e->kernel->k, .threadgroup_length = e->threadgroup_length};
   uint64_t threads_in_group = 1;
   for (unsigned i = 0; i < 3; i++) {
      if (!per_group[i] || per_group[i] > MO_THREADS_PER_GROUP) {
         MMD_REFUSE("mali-metal: a threadgroup of %llux%llux%llu threads", (unsigned long long)per_group[0],
                    (unsigned long long)per_group[1], (unsigned long long)per_group[2]);
         return false;
      }
      threads_in_group *= per_group[i];
      uint64_t groups = size[i];
      if (threads) {
         if (size[i] % per_group[i]) {
            MMD_REFUSE("mali-metal: not supported: dispatchThreads: of %llux%llux%llu in threadgroups of "
                       "%llux%llux%llu (non-uniform threadgroups: Apple4 and later)", (unsigned long long)size[0],
                       (unsigned long long)size[1], (unsigned long long)size[2], (unsigned long long)per_group[0],
                       (unsigned long long)per_group[1], (unsigned long long)per_group[2]);
            return false;
         }
         groups = size[i] / per_group[i];
      }
      if (groups > UINT32_MAX) {
         MMD_REFUSE("mali-metal: a grid of %llu threadgroups along %c", (unsigned long long)groups, "xyz"[i]);
         return false;
      }
      d.groups[i] = (uint32_t)groups;
      d.group_size[i] = (uint32_t)per_group[i];
   }
   if (threads_in_group > e->kernel->max_threads) {
      MMD_REFUSE("mali-metal: %llu threads in a threadgroup, past the pipeline's %llu",
                 (unsigned long long)threads_in_group, (unsigned long long)e->kernel->max_threads);
      return false;
   }
   memcpy(d.buffers, e->bind[0], sizeof(d.buffers));
   d.texture_count = MM_MAX_TEXTURES;
   d.sampler_count = MM_MAX_SAMPLERS;
   struct mm_image *null_image = mo_null_image(e->cb->queue->device, MO_NULL_2D);
   struct mm_image *null_3d = e->kernel->textures_3d ? mo_null_image(e->cb->queue->device, MO_NULL_3D) : null_image;
   struct mm_image *null_cube =
      e->kernel->textures_cube ? mo_null_image(e->cb->queue->device, MO_NULL_CUBE) : null_image;
   if (!null_image || !null_3d || !null_cube)
      return false;
   for (unsigned i = 0; i < MM_MAX_TEXTURES; i++) /* mo_null_image */
      d.textures[i] = e->textures[0][i]                      ? e->textures[0][i]
                      : (e->kernel->textures_3d >> i) & 1    ? null_3d
                      : (e->kernel->textures_cube >> i) & 1  ? null_cube
                                                             : null_image;
   d.written = e->tex_mask[0]; /* MM_VISIBLE: a kernel writes the textures the encoder bound, never the null image */
   mo_samplers_bind(&e->kernel->samplers, e->samplers[0], d.samplers, d.sampler_count);
   mm_set_call("compute_dispatch");
   if (!mm_pass_dispatch(e->pass, &d))
      return false;
   mm_set_call(NULL);
   return true;
}

/* ---- G1: the held formats' conversions as GPU passes (src/conv.h) ------------------------------------------------
 *
 * An XR or YCbCr texture's shadow is the content while its command buffer runs: a pass that reads it gets a load pass
 * before it (the planes into the shadow), unless an earlier pass of the same command buffer loaded or rendered it; a
 * pass that writes it owes a store, one pass (two for subsampled chroma) at the command buffer's end. The passes are
 * the command buffer's own, chained with the rest in one segment: no CPU conversion, no wait, no synced command
 * buffer, no cache maintenance of the shadow (the driver's memory, which only the GPU touches). The planes are
 * textures of integer formats over the surface's pages, rendered and read as any IOSurface texture is.
 *
 * MM_CPU_SHADOWS=1 (mm_cpu_shadows) keeps the CPU path of N11-N13 (mo_xr_pass) for A/B; so does a texture whose
 * planes the GPU cannot take as linear images (counted: mm_conv_counts). */

int mm_cpu_shadows = -1;
static uint64_t mo_conv_n_loads, mo_conv_n_stores, mo_conv_n_cpu;

void
mm_conv_counts(uint64_t *loads, uint64_t *stores, uint64_t *cpu_fallbacks)
{
   *loads = __atomic_load_n(&mo_conv_n_loads, __ATOMIC_RELAXED);
   *stores = __atomic_load_n(&mo_conv_n_stores, __ATOMIC_RELAXED);
   *cpu_fallbacks = __atomic_load_n(&mo_conv_n_cpu, __ATOMIC_RELAXED);
}

static bool
mo_conv_on(void)
{
   int v = __atomic_load_n(&mm_cpu_shadows, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *s = getenv("MM_CPU_SHADOWS");
      v = s && atoi(s) ? 1 : 0;
      __atomic_store_n(&mm_cpu_shadows, v, __ATOMIC_RELAXED);
      mm_log("mali-metal: held-format conversions %s", v ? "on the CPU (MM_CPU_SHADOWS=1)" : "as GPU passes (G1)");
   }
   return v == 0;
}

void
mm_conv_lut_fill(uint16_t *a)
{
   pthread_once(&mo_xr_tables_once, mo_xr_tables_make);
   pthread_once(&mo_ycc_tables_once, mo_ycc_tables_make);
#define ROW(r) (a + (size_t)(r) * MM_CONV_LUT_W)
   memset(a, 0, (size_t)MM_CONV_LUT_W * MM_CONV_LUT_H * sizeof(uint16_t));
   for (unsigned k = 0; k < 3; k++) {
      memcpy(ROW(MM_LUT_XR_HALF + 4 * k), mo_xr_tables.to_half[k], sizeof(mo_xr_tables.to_half[k]));
      memcpy(ROW(MM_LUT_XR_CODE + 256 * k), mo_xr_tables.to_code[k], sizeof(mo_xr_tables.to_code[k]));
   }
   for (unsigned k = 0; k < 2; k++) {
      memcpy(ROW(MM_LUT_X6_HALF + 4 * k), mo_xr_tables.x6_to_half[k], sizeof(mo_xr_tables.x6_to_half[k]));
      memcpy(ROW(MM_LUT_X6_CODE + 256 * k), mo_xr_tables.to_x6[k], sizeof(mo_xr_tables.to_x6[k]));
   }
   memcpy(ROW(MM_LUT_A8_HALF), mo_xr_tables.a8_to_half, sizeof(mo_xr_tables.a8_to_half));
   for (unsigned h = 0; h < 65536; h++) {
      const float v = mo_half_to_float((uint16_t)h);
      const double c = v != v ? 0.0 : (double)(v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v);
      ROW(MM_LUT_HALF_A8)[h] = mo_xr_tables.half_to_a8[h];
      ROW(MM_LUT_GRID)[h] = (uint16_t)mo_ycc_grid(v);
      ROW(MM_LUT_CODE8)[h] = v != v ? 0 : (uint16_t)floor(c * 255 + 0.5); /* mo_ycc_store's MO_YCC_CODES */
      ROW(MM_LUT_CODE10)[h] = v != v ? 0 : (uint16_t)floor(c * 1023 + 0.5);
   }
   /* the shadow's half of each step of a YCbCr format's grid (mo_texture_new_ycc's to_half), the sRGB one through
    * mo_ycc_srgb_step */
   for (unsigned i = 0; i <= 2048; i++)
      ROW(MM_LUT_DEN2048)[i] = mo_half_from_float((float)((double)i / 2048));
   for (unsigned q = 0; q <= 8192; q++)
      ROW(MM_LUT_SRGB)[q] = mo_half_from_float((float)((double)mo_ycc_srgb_step(q) / 8192));
   for (unsigned i = 0; i <= 255; i++)
      ROW(MM_LUT_DEN255)[i] = mo_half_from_float((float)((double)i / 255));
   for (unsigned i = 0; i <= 1023; i++)
      ROW(MM_LUT_DEN1023)[i] = mo_half_from_float((float)((double)i / 1023));
#undef ROW
}

/* The device's: the atlas, the vertex function, a pipeline per key (made at first use, kept) */
struct mo_conv_dev {
   pthread_mutex_t lock;
   bool tried, failed;
   NmbTexture *lut;
   NmbSampler *smp; /* nearest, bound at each slot (the compiler counts a sampler per texture; txf reads none) */
   NmbFunction vs;
   struct {
      struct mm_conv_key key;
      NmbRenderPipeline *rp;
   } rp[64];
   unsigned nr_rp;
};

static void
mo_conv_dev_destroy(NmbDevice *d)
{
   struct mo_conv_dev *g = d->conv;
   if (!g)
      return;
   for (unsigned i = 0; i < g->nr_rp; i++)
      mmd_render_pipeline_release(g->rp[i].rp);
   mmd_texture_release(g->lut);
   mmd_sampler_release(g->smp);
   pthread_mutex_destroy(&g->lock);
   free(g);
   d->conv = NULL;
}

static struct mo_conv_dev *
mo_conv_dev_get(NmbDevice *d)
{
   static pthread_mutex_t make_lock = PTHREAD_MUTEX_INITIALIZER;
   pthread_mutex_lock(&make_lock);
   struct mo_conv_dev *g = d->conv;
   if (!g && (g = calloc(1, sizeof(*g)))) {
      pthread_mutex_init(&g->lock, NULL);
      g->vs = (NmbFunction){.kind = MM_VS_POS_UV, .type = 1};
      const struct NmbTextureDescriptor ld = {.type = 2, .format = 23 /* R16Uint */, .width = MM_CONV_LUT_W,
                                              .height = MM_CONV_LUT_H, .depth = 1, .levels = 1, .samples = 1,
                                              .array_length = 1, .usage = 1 /* shader read */};
      uint16_t *a = malloc((size_t)MM_CONV_LUT_W * MM_CONV_LUT_H * sizeof(uint16_t));
      g->lut = a ? mmd_texture_new(d, &ld) : NULL;
      const uint64_t region[6] = {0, 0, 0, MM_CONV_LUT_W, MM_CONV_LUT_H, 1};
      if (g->lut) {
         mm_conv_lut_fill(a);
         if (!mmd_texture_replace(g->lut, region, 0, 0, a, MM_CONV_LUT_W * sizeof(uint16_t), 0,
                                  (uint64_t)MM_CONV_LUT_W * MM_CONV_LUT_H * sizeof(uint16_t))) {
            mmd_texture_release(g->lut);
            g->lut = NULL;
         }
      }
      free(a);
      const struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
      g->smp = mmd_sampler_new(d, &sd);
      g->failed = !g->lut || !g->smp;
      if (g->failed)
         mm_log("mali-metal: G1: no conversion atlas (%s): held-format conversions stay on the CPU", mm_last_error());
      d->conv = g;
   }
   pthread_mutex_unlock(&make_lock);
   return g && !g->failed ? g : NULL;
}

static NmbRenderPipeline *
mo_conv_pipeline(NmbDevice *d, struct mo_conv_dev *g, const struct mm_conv_key *key)
{
   pthread_mutex_lock(&g->lock);
   NmbRenderPipeline *rp = NULL;
   for (unsigned i = 0; i < g->nr_rp && !rp; i++)
      if (!memcmp(&g->rp[i].key, key, sizeof(*key)))
         rp = g->rp[i].rp;
   if (!rp && g->nr_rp < sizeof(g->rp) / sizeof(g->rp[0])) {
      struct NmbRenderPipelineDescriptor *pd = calloc(1, sizeof(*pd));
      NmbFunction fs = {.kind = MM_FS_CONVERT, .type = 2, .conv = key};
      uint64_t formats[2];
      const unsigned n = mm_conv_targets(key, formats);
      if (pd && n) {
         pd->vertex = &g->vs;
         pd->fragment = &fs;
         for (unsigned i = 0; i < n; i++)
            pd->colors[i] = (struct NmbColorAttachment){.format = formats[i], .write_mask = 0xf};
         pd->vertex_inputs = 1;
         pd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30}; /* float2 position */
         pd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30}; /* float2 (the vertex function's uv, unread) */
         pd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
         rp = mmd_render_pipeline_new(d, pd);
         if (!rp)
            mm_log("mali-metal: G1: no conversion pipeline (kind %u): %s", key->kind, mm_last_error());
      }
      free(pd);
      if (rp) {
         g->rp[g->nr_rp].key = *key;
         g->rp[g->nr_rp++].rp = rp;
      }
   }
   pthread_mutex_unlock(&g->lock);
   return rp;
}

/* A texture's: the shadow as RGBA16Uint, the planes as integer textures (src/conv.h), the keys of its passes */
struct mo_conv_tex {
   bool ok;
   NmbTexture *shadow, *a, *b;
   struct mm_conv_key load, store[2];
   unsigned nr_store;
   uint32_t push[4]; /* the chroma plane's last column and row */
   uint32_t store_w[2], store_h[2];
};

static void
mo_conv_tex_free(struct mo_conv_tex *g)
{
   if (!g)
      return;
   mmd_texture_release(g->shadow);
   mmd_texture_release(g->a);
   mmd_texture_release(g->b);
   free(g);
}

static NmbTexture *
mo_conv_alias(NmbDevice *d, NmbBuffer *on, uint64_t format, uint64_t w, uint64_t h, uint64_t gpu, uint64_t pitch)
{
   const struct NmbTextureDescriptor desc = {.type = 2, .format = format, .width = w, .height = h, .depth = 1,
                                             .levels = 1, .samples = 1, .array_length = 1,
                                             .usage = 1 | 4 /* shader read, render target */};
   if (!mo_conv_plane_ok(gpu, pitch))
      return NULL;
   return mo_texture_make(d, &desc, on, gpu, pitch, NULL, false);
}

/* Made at the texture's first conversion (under its lock); NULL when the GPU cannot take its planes */
static struct mo_conv_tex *
mo_conv_tex_get(NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   if (xr->gc)
      return xr->gc->ok ? xr->gc : NULL;
   struct mo_conv_tex *g = calloc(1, sizeof(*g));
   if (!g)
      return NULL;
   xr->gc = g;
   NmbDevice *d = t->device;
   NmbBuffer *on = (NmbBuffer *)xr->buffer;
   const uint64_t w = t->desc.width, h = t->desc.height;
   g->shadow = mo_conv_alias(d, NULL, 113, w, h, t->base, t->row_pitch);
   if (!xr->is_ycc) {
      struct mm_conv_key k = {.bpp = (uint8_t)xr->bpp, .x6 = xr->x6, .srgb = xr->srgb, .alpha = xr->alpha_cpu != NULL};
      uint64_t f[2];
      k.kind = MM_CONV_XR_STORE;
      mm_conv_targets(&k, f);
      g->a = mo_conv_alias(d, on, f[0], w, h, xr->gpu, xr->pitch);
      if (k.alpha)
         g->b = mo_conv_alias(d, on, 13, w, h, xr->alpha_gpu, xr->alpha_pitch);
      g->store[0] = k;
      g->store_w[0] = (uint32_t)w, g->store_h[0] = (uint32_t)h;
      g->nr_store = 1;
      k.kind = MM_CONV_XR_LOAD;
      g->load = k;
      g->ok = g->shadow && g->a && (!k.alpha || g->b);
   } else {
      const struct mo_ycc *y = &xr->ycc;
      struct mm_conv_key k = {.kind = MM_CONV_YCC_LOAD, .bits = y->bits, .unit = y->unit, .packed = y->packed,
                              .sx = y->sx, .sy = y->sy, .out = y->out, .video = y->video, .matrix = y->matrix,
                              .plane1 = xr->ycc_plane1};
      const uint64_t cw = mo_ycc_cw(y, w), ch = xr->alpha_rows;
      g->load = k;
      g->push[0] = (uint32_t)(cw - 1);
      g->push[1] = (uint32_t)(ch - 1);
      if (y->packed) {
         g->a = mo_conv_alias(d, on, 53, (w + 2) / 3, h, xr->gpu, xr->pitch);
         g->b = mo_conv_alias(d, on, 53, (2 * cw + 2) / 3, ch, xr->alpha_gpu, xr->alpha_pitch);
      } else {
         g->a = mo_conv_alias(d, on, y->unit == 2 ? 23 : 13, w, h, xr->gpu, xr->pitch);
         if (!xr->ycc_plane1)
            g->b = mo_conv_alias(d, on, y->unit == 2 ? 63 : 33, cw, ch, xr->alpha_gpu, xr->alpha_pitch);
      }
      if (!xr->ycc_plane1 && mo_ycc_renders(y, w, h)) {
         if (!y->sx && !y->sy) {
            g->store[0] = k;
            g->store[0].kind = MM_CONV_YCC_STORE_444;
            g->store_w[0] = (uint32_t)w, g->store_h[0] = (uint32_t)h;
            g->nr_store = 1;
         } else {
            g->store[0] = g->store[1] = k;
            g->store[0].kind = MM_CONV_YCC_STORE_LUMA;
            g->store[1].kind = MM_CONV_YCC_STORE_CHROMA;
            g->store_w[0] = (uint32_t)w, g->store_h[0] = (uint32_t)h;
            g->store_w[1] = (uint32_t)cw, g->store_h[1] = (uint32_t)ch;
            g->nr_store = 2;
         }
      }
      g->ok = g->shadow && g->a && (xr->ycc_plane1 || g->b);
   }
   if (!g->ok) {
      mm_log("mali-metal: G1: a %llux%llu held texture (format %llu) keeps its conversions on the CPU: its planes "
             "(at 0x%llx, %llu bytes a row) are not linear images the GPU takes", (unsigned long long)w,
             (unsigned long long)h, (unsigned long long)t->desc.format, (unsigned long long)xr->gpu,
             (unsigned long long)xr->pitch);
      return NULL;
   }
   return g;
}

/* One conversion pass: target(s) rt[], sources a, b (the atlas at 0), w x h */
static bool
mo_conv_pass(NmbCommandBuffer *cb, NmbTexture *held, const struct mm_conv_key *key, NmbTexture *rt0, NmbTexture *rt1,
             NmbTexture *src_a, NmbTexture *src_b, uint32_t w, uint32_t h, const uint32_t push[4])
{
   NmbDevice *d = cb->queue->device;
   struct mo_conv_dev *g = mo_conv_dev_get(d);
   NmbRenderPipeline *rp = g ? mo_conv_pipeline(d, g, key) : NULL;
   if (!rp)
      return false;
   struct NmbRenderPassDescriptor *pd = calloc(1, sizeof(*pd));
   if (!pd)
      return false;
   /* every texel written: nothing loaded (MTLLoadActionDontCare), all stored */
   pd->colors[0] = (struct NmbPassAttachment){.texture = rt0, .load = 0, .store = 1};
   if (rt1)
      pd->colors[1] = (struct NmbPassAttachment){.texture = rt1, .load = 0, .store = 1};
   pd->width = w;
   pd->height = h;
   NmbEncoder *e = mmd_render_encoder_new(cb, pd);
   free(pd);
   if (!e)
      return false;
   static const float tri[12] = {-1, -1, 0, 0, 3, -1, 0, 0, -1, 3, 0, 0}; /* one triangle over the target */
   const double vp[6] = {0, 0, (double)w, (double)h, 0.0, 1.0};
   bool ok = mmd_render_set_pipeline(e, rp) && mmd_encoder_set_bytes(e, 1, tri, sizeof(tri), 30) &&
             mmd_encoder_set_texture(e, 2, g->lut, 0) && mmd_encoder_set_texture(e, 2, src_a, 1) &&
             (!src_b || mmd_encoder_set_texture(e, 2, src_b, 2)) && mmd_encoder_set_sampler(e, 2, g->smp, 0) &&
             mmd_encoder_set_sampler(e, 2, g->smp, 1) && mmd_encoder_set_sampler(e, 2, g->smp, 2) &&
             mmd_render_set_viewport(e, vp);
   if (ok) {
      memcpy(e->blend_color, push, sizeof(e->blend_color)); /* the fragment function's push words (MM_FS_FAU_WORDS) */
      ok = mmd_render_draw(e, 3 /* triangles */, 0, 3, 1, 0);
   }
   /* the held texture referenced by the pass until the command buffer goes (a use that converts nothing) */
   struct mmd_xr_use *u = ok ? malloc(sizeof(*u)) : NULL;
   if (!u) {
      mmd_encoder_discard(e);
      return false;
   }
   mo_hold(&held->refs);
   *u = (struct mmd_xr_use){.t = held};
   e->xr = u;
   e->nr_xr = 1;
   return mmd_encoder_end(e);
}

/* The command buffer's entry for a held texture (made when absent) */
struct mo_conv_cbt {
   NmbTexture *t;
   bool current, store;
};

static struct mo_conv_cbt *
mo_conv_cb_entry(NmbCommandBuffer *cb, NmbTexture *t)
{
   for (unsigned i = 0; i < cb->nr_conv; i++)
      if (cb->conv[i].t == t)
         return &cb->conv[i];
   struct mo_conv_cbt *n = realloc(cb->conv, (cb->nr_conv + 1) * sizeof(*n));
   if (!n)
      return NULL;
   cb->conv = n;
   n[cb->nr_conv] = (struct mo_conv_cbt){.t = t}; /* referenced by the pass that named it, until the cb goes */
   return &n[cb->nr_conv++];
}

/* Before a pass is added (mmd_encoder_end): its held textures' conversions made passes of the command buffer -- a
 * load before it where it reads a shadow not current, a store owed where it writes one. What is left on the CPU (a
 * texture the GPU cannot take, a pass that could not be made) keeps its use's flags for mo_xr_pass. */
static void mo_conv_siblings(NmbCommandBuffer *cb, NmbTexture *t);

static void
mo_conv_before(NmbCommandBuffer *cb, struct mmd_pass *rec)
{
   if (!mo_conv_on())
      return;
   for (unsigned i = 0; i < rec->nr_xr; i++) {
      struct mmd_xr_use *u = &rec->xr[i];
      NmbTexture *t = u->t;
      if (!u->load && !u->store && !u->discard)
         continue;
      pthread_mutex_lock(&t->xr->lock);
      struct mo_conv_tex *g = mo_conv_tex_get(t);
      pthread_mutex_unlock(&t->xr->lock);
      struct mo_conv_cbt *c = g ? mo_conv_cb_entry(cb, t) : NULL;
      if (!c) {
         __atomic_fetch_add(&mo_conv_n_cpu, 1, __ATOMIC_RELAXED);
         continue;
      }
      if (u->load)
         mo_conv_siblings(cb, t);
      if (u->load && (!c->current || mm_conv_mutation == 5)) {
         if (!mo_conv_pass(cb, t, &g->load, g->shadow, NULL, g->a, g->b, (uint32_t)t->desc.width,
                           (uint32_t)t->desc.height, g->push)) {
            __atomic_fetch_add(&mo_conv_n_cpu, 1, __ATOMIC_RELAXED);
            continue; /* the CPU loads it before the pass */
         }
         c->current = true;
         __atomic_fetch_add(&mo_conv_n_loads, 1, __ATOMIC_RELAXED);
         pthread_mutex_lock(&t->xr->lock);
         t->xr->stats.gpu_loads++;
         pthread_mutex_unlock(&t->xr->lock);
         if (mm_verbose)
            fprintf(mm_verbose_out(), "mali-metal: G1: %llux%llu format %llu: a load pass before pass %u\n",
                    (unsigned long long)t->desc.width, (unsigned long long)t->desc.height,
                    (unsigned long long)t->desc.format, cb->nr_passes);
      }
      if (u->store) {
         c->store = true;
         c->current = true; /* the pass renders the content */
      }
      /* a target not stored: the tile writeback skipped, the shadow left as it was */
      if (mm_conv_mutation != 4)
         u->load = u->store = u->discard = false;
   }
}

/* A held texture's store passes, encoded now: true when made (or when no pass stores its layout: the planes are left
 * as they are, mo_ycc_store's rule); false leaves the store to the CPU */
static bool
mo_conv_store(NmbCommandBuffer *cb, NmbTexture *t)
{
   struct mo_xr *xr = t->xr;
   struct mo_conv_tex *g = xr->gc;
   bool ok = true;
   for (unsigned s = 0; s < g->nr_store && ok; s++) {
      const bool mrt = g->store[s].kind == MM_CONV_YCC_STORE_444 || (g->store[s].kind == MM_CONV_XR_STORE &&
                                                                      g->store[s].alpha);
      NmbTexture *rt0 = g->store[s].kind == MM_CONV_YCC_STORE_CHROMA ? g->b : g->a;
      ok = mo_conv_pass(cb, t, &g->store[s], rt0, mrt ? g->b : NULL, g->shadow, NULL, g->store_w[s], g->store_h[s],
                        g->push);
   }
   pthread_mutex_lock(&xr->lock);
   xr->mirror_valid = false; /* the planes are the GPU's now: a CPU load converts them all again */
   if (g->nr_store && ok)
      xr->stats.gpu_stores++;
   pthread_mutex_unlock(&xr->lock);
   if (!g->nr_store)
      return true;
   __atomic_fetch_add(ok ? &mo_conv_n_stores : &mo_conv_n_cpu, 1, __ATOMIC_RELAXED);
   return ok;
}

/* Whether two held textures' planes share bytes (an _sRGB twin, a view over plane 1 of the same surface) */
static bool
mo_conv_overlap(const NmbTexture *a, const NmbTexture *b)
{
   if (a->xr->buffer != b->xr->buffer || mm_conv_mutation == 6)
      return false;
   struct mm_range ra[2], rb[2];
   const unsigned na = mo_xr_ranges(a->xr, a->desc.height, ra), nb = mo_xr_ranges(b->xr, b->desc.height, rb);
   for (unsigned i = 0; i < na; i++)
      for (unsigned j = 0; j < nb; j++)
         if (ra[i].gpu < rb[j].gpu + rb[j].size && rb[j].gpu < ra[i].gpu + ra[i].size)
            return true;
   return false;
}

/* Before t's load: a store owed by another texture over the same planes is made now, so the load reads it, and every
 * shadow over those planes is current no more */
static void
mo_conv_siblings(NmbCommandBuffer *cb, NmbTexture *t)
{
   for (unsigned i = 0; i < cb->nr_conv; i++) {
      struct mo_conv_cbt *c = &cb->conv[i];
      if (c->t == t || !c->store || !mo_conv_overlap(c->t, t))
         continue;
      if (!mo_conv_store(cb, c->t))
         continue; /* left to the CPU after the last pass: t reads the planes as they were */
      c->store = false;
      for (unsigned k = 0; k < cb->nr_conv; k++)
         if (k != i && mo_conv_overlap(cb->conv[k].t, c->t))
            cb->conv[k].current = false;
   }
}

/* At the commit: each owed store, passes at the command buffer's end. A store the GPU could not make is the CPU's
 * after the last pass (mo_xr_pass), as before G1. */
static bool
mo_conv_commit(NmbCommandBuffer *cb)
{
   for (unsigned i = 0; i < cb->nr_conv; i++) {
      struct mo_conv_cbt *c = &cb->conv[i];
      if (!c->store)
         continue;
      NmbTexture *t = c->t;
      c->store = false;
      if (mo_conv_store(cb, t))
         continue;
      if (!cb->nr_passes)
         return false;
      struct mmd_pass *last = &cb->passes[cb->nr_passes - 1];
      struct mmd_xr_use *n = realloc(last->xr, (last->nr_xr + 1) * sizeof(*n));
      if (!n) {
         MMD_REFUSE("mali-metal: out of memory");
         return false;
      }
      mo_hold(&t->refs);
      n[last->nr_xr++] = (struct mmd_xr_use){.t = t, .store = true};
      last->xr = n;
   }
   return true;
}

static void
mo_conv_view(const NmbTexture *t, struct mm_conv_view *v)
{
   *v = t ? (struct mm_conv_view){t->base, t->row_pitch, t->desc.width, t->desc.height, t->desc.format}
          : (struct mm_conv_view){0};
}

bool
mm_objects_texture_conv(struct NmbTexture *t, struct mm_conv_info *out)
{
   memset(out, 0, sizeof(*out));
   if (!t || !t->xr)
      return false;
   pthread_mutex_lock(&t->xr->lock);
   struct mo_conv_tex *g = mo_conv_tex_get(t);
   pthread_mutex_unlock(&t->xr->lock);
   if (!g)
      return false;
   memcpy(out->load, &g->load, sizeof(g->load));
   for (unsigned i = 0; i < 2; i++)
      memcpy(out->store[i], &g->store[i], sizeof(g->store[i]));
   out->nr_store = g->nr_store;
   memcpy(out->push, g->push, sizeof(out->push));
   memcpy(out->store_w, g->store_w, sizeof(out->store_w));
   memcpy(out->store_h, g->store_h, sizeof(out->store_h));
   mo_conv_view(g->shadow, &out->shadow);
   mo_conv_view(g->a, &out->a);
   mo_conv_view(g->b, &out->b);
   return true;
}

unsigned
mm_objects_command_buffer_passes(const struct NmbCommandBuffer *cb, bool *ran_synced)
{
   if (ran_synced)
      *ran_synced = cb->ran_synced;
   return cb->nr_passes;
}
