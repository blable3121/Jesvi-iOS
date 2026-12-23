/* SPDX-License-Identifier: MIT */
/*
 * mali-metal: a native Metal driver for the Galaxy S9's Mali-G72 (Bifrost v6, job manager), M0.
 *
 * This header is the driver's own C interface below the Metal ABI: the GPU backend (where buffers and job chains go),
 * the render-pass encoder (Metal's render pass and draws as Bifrost job chains and a framebuffer descriptor) and the
 * pipeline/texture/sampler objects it encodes from. The Metal ABI itself is the bridge's nmb_* ABI
 * (tools/ios27/metal2/bridge/NativeMetalObjects.h) under the prefix mmd_*, in src/objects.c; nothing in the frontend
 * changes shape when the per-process switch picks this driver instead of metal2vulkan.
 *
 * Plain C11; the Mesa types stay inside src/ (built with -DPAN_ARCH=6 against Mesa's genxml packers).
 */
#ifndef MALI_METAL_H
#define MALI_METAL_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GPU_ID as Mesa 26.2.6 takes it (product id << 16 | revision): Mali-G72, the Exynos 9810's, as the phone's kernel
 * answers GPU_PROD_ID 0x6221 and GPU_REVISION 0x0010 (r0p1: VERSION_MAJOR 15:12, VERSION_MINOR 11:4, STATUS 3:0).
 * Mesa looks models up by product id; the revision only gates anisotropic filtering (from r0p3), which is refused. */
#define MM_G72_GPU_ID 0x62210010ull
/* TILER_FEATURES of the G72: bin size log2 9, max levels 8 (what panfrost reads from the register). */
#define MM_G72_TILER_FEATURES 0x809u
/* The Mali-G77 of the Exynos 990 (a Note20 Ultra's), r0p1, as its GPU_ID register reads. A build drives one of the two
 * chips: PAN_ARCH 6 or 9 (Makefile, ARCH=). */
#define MM_G77_GPU_ID 0x90800010ull
#define MM_G77_TILER_FEATURES 0x809u
#define MM_G57_GPU_ID 0x90010000ull
#if PAN_ARCH >= 9
#define MM_GPU_ID MM_G77_GPU_ID
#else
#define MM_GPU_ID MM_G72_GPU_ID
#endif

/* A buffer object: CPU mapping and GPU address. */
struct mm_bo {
   void *cpu;
   uint64_t gpu;
   uint64_t size;
   bool exec;
   bool imported; /* memory the caller owns (newBufferWithBytesNoCopy:, an IOSurface's pages) */
   bool kernel_syncs; /* imported, but the kernel keeps the caches right around the passes that use it (bo_surface) */
   uint8_t kind;    /* MM_BO_KIND_*, where the backend says */
   const char *name;
   uint32_t handle; /* the backend's own */
};

/* The GPU underneath: on the host, the fake GPU (src/fake_gpu.c); on the phone (M1), starbite-drm's panfrost
 * requests (DRM_PANFROST_CREATE_BO / MMAP_BO / SUBMIT / WAIT_BO). */
/* A range of GPU memory a pass uses: read (a texture, a vertex or constant buffer, a loaded target) or written (a
 * stored target, a buffer a shader writes). */
struct mm_range {
   uint64_t gpu, size;
   bool written;
   uint8_t chains; /* the pass's chains that use it, by bit (MM_CHAIN_*) */
   /* P8: what the largest single use merged into it was (MM_USE_*, its slot) and its bytes, for "sync why" */
   uint8_t kind, slot;
   uint64_t big;
};
enum { MM_USE_TARGET, MM_USE_TEXTURE, MM_USE_INDEX, MM_USE_VERTEX, MM_USE_VS_CONSTANT, MM_USE_FS_CONSTANT,
       MM_USE_VS_DEVICE, MM_USE_FS_DEVICE, MM_USE_COMPUTE, MM_USE_KINDS };
extern const char *const mm_use_kind_names[MM_USE_KINDS];
void mm_range_take_why(struct mm_range *into, const struct mm_range *from);

/* A pass's two chains of jobs: pixels; vertices and tiling, or compute (HAKIOS_MALI_FRAGMENT, HAKIOS_MALI_VERTEX) */
enum { MM_CHAIN_FRAGMENT, MM_CHAIN_VERTEX, MM_CHAINS };

struct mm_pass;
struct mm_drm_stats;

/* A pass for mm_gpu_ops.give_all: as give's arguments */
#define MM_GIVES 64u
struct mm_give {
   struct mm_pass *pass;
   uint64_t vtc_jc, frag_jc;
};

struct mm_gpu_ops {
   bool (*bo_new)(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out);
   /* Maps caller-owned, page-aligned memory for the GPU (the IOSurface path); NULL where the backend cannot. */
   bool (*bo_import)(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out);
   /* [cpu, cpu + size) of the IOSurface ID, which begins at BASE in this process. NULL: a surface is caller-owned memory
    * like any other (bo_import). */
   bool (*bo_surface)(void *impl, uint32_t id, void *base, void *cpu, uint64_t size, const char *name, struct mm_bo *out);
   void (*bo_free)(void *impl, struct mm_bo *bo);
   /* One submission: the vertex/tiler chain (0: none), then the fragment chain (0: none). seqno: for wait. */
   bool (*submit)(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno);
   /* The same for a backend that runs passes beside each other: PASS says what it uses, so that each chain waits for
    * what it needs and no more (src/order.c). NULL: submit, one after the other. */
   bool (*give)(void *impl, struct mm_pass *pass, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno);
   /* Several, in their order, in one call to the kernel (at most MM_GIVES). *given: how many it took; seqno: the last
    * one's, if any. False when it did not take all. NULL: one by one. */
   bool (*give_all)(void *impl, const struct mm_give *gives, unsigned n, unsigned *given, uint64_t *seqno);
   /* 0 done, 1 timed out, -1 failed (fault). */
   int (*wait)(void *impl, uint64_t seqno, uint64_t timeout_ns);
   /* The caller's own memory (bo_import) kept coherent by hand, the Mali not snooping the processors' caches: the
    * imported lines of these GPU ranges cleaned and invalidated (DC CIVAC) -- before a submission, the ranges it uses;
    * after its wait, the ones it wrote. ranges NULL: every imported buffer. NULL where the backend needs none. */
   void (*sync)(void *impl, const struct mm_range *ranges, unsigned n);
   /* Whether a GPU address is in the caller's own memory (bo_import), which sync is for. NULL: it may be. */
   bool (*is_imported)(void *impl, uint64_t gpu);
   void (*stats)(void *impl, struct mm_drm_stats *out); /* NULL: none are kept */
   void (*close)(void *impl);
};

struct mm_gpu {
   const struct mm_gpu_ops *ops;
   void *impl;
   /* true: the caller syncs imported memory per submission (ops->sync with the pass's ranges, mm_pass_uses); false:
    * submit and wait sync every imported buffer themselves (the probe, M1's way) */
   bool sync_by_caller;
   uint64_t gpu_id;
   uint32_t tiler_features;
   /* For a kernel's threadgroup memory (workgroup local storage), as Mesa's pan_kmod_dev_props has them: the shader
    * cores present and the thread limits. 0: the kernel did not say (src/encoder.c then assumes the most a part of the
    * generation has, which can only over-allocate). */
   uint64_t shader_present;
   uint32_t max_threads_per_core, max_threads_per_wg, max_tasks_per_core;
};

/* ---- the fake GPU (host tests) ---------------------------------------------------------------------------------- */

#define MM_FAKE_MAX_BOS 4096
#define MM_FAKE_MAX_SUBMITS 64 /* the submission log keeps the last 64: submits[(n - 1) % 64] for submission n */

struct mm_fake_submit {
   uint64_t vtc_jc, frag_jc;
};

struct mm_fake_gpu {
   struct mm_gpu gpu;
   struct mali_va *va;
   struct mm_bo bos[MM_FAKE_MAX_BOS];
   bool live[MM_FAKE_MAX_BOS];
   unsigned nr_bos;
   struct mm_fake_submit submits[MM_FAKE_MAX_SUBMITS];
   unsigned nr_submits;
   uint64_t bytes_live;
   /* the queue's submit and completion threads submit and wait while a render thread makes and frees buffers */
   pthread_mutex_t lock;
   /* P8 tests: while held, a wait for a submission does not return (a GPU still running) */
   bool held;
   pthread_cond_t released;
};
void mm_fake_gpu_hold(struct mm_fake_gpu *, bool held);

/* ---- the phone's GPU (src/drm_gpu.c: Panfrost's DRM requests through starbite-drm) ---------------------------- */

struct mm_gpu *mm_drm_gpu_open(void);
/* HakiOS's own service, HakiosMali (src/hakios_gpu.c) */
struct mm_gpu *mm_hakios_gpu_open(void);
/* Whichever of the two this system has (src/gpu.c) */
struct mm_gpu *mm_gpu_open(void);
void mm_drm_gpu_close(struct mm_gpu *);
/* What the backend did (mmtest --verbose, the host tests). host_sync_bytes: imported (cached, caller-owned) memory whose
 * processor cache lines were cleaned and invalidated (DC CIVAC) around the GPU's use of it: the Mali does not snoop the
 * processors' caches, so a no-copy buffer or texture the GPU writes is read back from memory only after this. */
struct mm_drm_stats {
   uint64_t submits, waits, host_syncs, host_sync_bytes;
   /* N10.2: imported bytes a sync or an import found not mapped readable (their owner unmapped them), not touched */
   uint64_t host_sync_unmapped;
   int last_submit_vtc, last_submit_frag; /* the ioctls' return values (0, or -1 with errno) */
   int last_submit_errno, last_wait, last_wait_errno;
   uint64_t last_wait_us;
   uint64_t creates, closes, imports, import_hits;
   uint64_t creates_kind[8]; /* P8: creates by kind (MM_BO_KIND_*) */
   /* P3: the live buffers now, by what they are for (MM_BO_KIND_*): count and bytes */
   uint64_t live_bos[8], live_bytes[8];
};
enum { MM_BO_KIND_PASS, MM_BO_KIND_STATE, MM_BO_KIND_CODE, MM_BO_KIND_TEXTURE, MM_BO_KIND_BUFFER, MM_BO_KIND_HEAP,
       MM_BO_KIND_IMPORT, MM_BO_KIND_OTHER, MM_BO_KINDS };
/* P3: a buffer's kind by its name ("mm-pass", "mmd-texture", ...); imports are MM_BO_KIND_IMPORT */
unsigned mm_bo_kind(const char *name);
extern const char *const mm_bo_kind_names[MM_BO_KINDS];
void mm_drm_gpu_stats(struct mm_gpu *, struct mm_drm_stats *);
/* Cleans and invalidates the processors' cache lines of [cpu, cpu + size) to the point of coherency (aarch64: DC CIVAC
 * from EL0, which the S9's kernel traps and does; elsewhere nothing). */
void mm_cache_clean_invalidate(const void *cpu, uint64_t size);
/* DSB SY on this processor: the encoder's writes out to the GPU before a pass leaves it (MM_NO_PASS_DSB=1: none) */
void mm_pass_barrier(void);
/* P8: a DSB SY after GPU-read memory is written off the encoding thread (code, texture descriptors, pipeline state,
 * XR conversions, uploads); counted in mm_write_barriers. mm_write_barrier_mutation 1: none. */
void mm_write_barrier(void);
extern unsigned mm_write_barrier_mutation;
extern uint64_t mm_write_barriers;
/* N10.2: the same over the parts of [cpu, cpu + size) mapped readable in this process now (Darwin: vm_region; Linux:
 * /proc/self/maps); the rest is not touched. Returns the bytes cleaned, *skipped (when not NULL) the bytes left. */
uint64_t mm_cache_clean_invalidate_mapped(const void *cpu, uint64_t size, uint64_t *skipped);
/* How many bytes from cpu, up to size, are mapped readable without a gap. */
uint64_t mm_readable_bytes(const void *cpu, uint64_t size);
/* A fingerprint of the readable VM mappings backing [cpu, cpu + size), 0 if any gap/unreadable page. Used to
 * invalidate cached imports if the owner unmaps or remaps at the same virtual address. */
uint64_t mm_mapping_tag(const void *cpu, uint64_t size);
/* N13: the tag of [cpu, cpu + size) over region records (a test's, or the walk's): runs of one object at consecutive
 * offsets and one protection (prot: 1 read, 2 write, 4 execute, 8 shared) -- not the regions' bounds nor counts */
struct mm_map_rec {
   uint64_t lo, hi, object, offset;
   uint32_t prot;
   uint64_t refs; /* the object's reference count and share mode (Darwin's TOP_INFO): carried, never hashed */
   uint32_t share;
};
uint64_t mm_mapping_tag_of(const struct mm_map_rec *recs, unsigned n, const void *cpu, uint64_t size);
/* The host tests' stand-in for DC CIVAC (which faults on memory the process may not read): when set, called instead. */
extern void (*mm_cache_clean_hook)(const void *cpu, uint64_t size);

/* Diagnostics: 1 prints every submission, wait and job status on stderr (mmtest --verbose, MM_VERBOSE=1). */
extern int mm_verbose;
/* Where MM_VERBOSE's lines go: the file MM_LOG_FILE names (capped by MM_LOG_MAX_MB), else standard error. */
FILE *mm_verbose_out(void);
/* N10's experiment switches the command buffers read (src/encoder.c): MM_PASS_LIMIT, MM_HANG_REPORTS */
uint32_t mm_switch_pass_limit(void);
unsigned mm_switch_hang_reports(void);
/* After a pass's verbose lines: past MM_LOG_MAX_MB the file stops growing. */
void mm_verbose_check(void);
/* The tests: the switches read again from the environment (a device open reads them once a process). */
void mm_switches_reread(void);
/* MM_LAZY_HEAP=1 (an mtl2-env line; off by default): the tiler heap (MM_TILER_HEAP_MB, 16) and the sample positions
 * are made by a device's first render pass instead of at its open, so a device that never draws holds neither. */
struct mm_heap_stats {
   uint64_t bytes;           /* the tiler heap now (0: not made) */
   uint64_t positions_bytes; /* the sample positions now */
   unsigned makes;           /* times the pair was made (1 once a pass began) */
   bool lazy;                /* MM_LAZY_HEAP as the device read it at its open */
   unsigned users;           /* render passes alive that name the heap */
   unsigned releases;        /* times the heap was given back (MM_IDLE_HEAP=1, or mm_device_heap_release) */
   bool release_wanted;      /* a give-back waits for the passes alive to end */
   uint64_t high_water;      /* the most of the heap any completed pass's tiler wrote, in bytes */
   uint64_t last_used;       /* and the last completed pass's */
   uint64_t measured;        /* completed render passes whose heap descriptor was read */
};
struct mm_device;
void mm_device_heap_stats(struct mm_device *, struct mm_heap_stats *);
bool mm_device_heap_ensure(struct mm_device *);
/* The tests' twins: 1 makes the heap at device open whatever MM_LAZY_HEAP says; 2 makes one at every render pass */
extern unsigned mm_lazy_heap_mutation;
/* The heap given back: now when no render pass is alive (the bytes freed), else when the last one ends unless a pass
 * begins first (0). The next render pass makes a heap again. The driver calls it with MM_IDLE_HEAP=1 (off by default) at
 * deep idle, at memory pressure and when the process enters the background (mm_objects_background). */
uint64_t mm_device_heap_release(struct mm_device *);
/* The tests' twins: 1 gives the heap back under a pass that is alive; 2 forgets a give-back that had to wait */
extern unsigned mm_idle_heap_mutation;
/* "mali-metal: tiler heap: high-water N KiB of 16 MiB (...)": said with the driver's 10 s memory line. False before a
 * completed render pass was read. The tests' twin: 1 keeps the last pass's use as the high-water mark. */
bool mm_device_heap_line(struct mm_device *, char *out, size_t size);
extern unsigned mm_heap_mark_mutation;

struct mm_fake_gpu *mm_fake_gpu_new(void);
void mm_fake_gpu_destroy(struct mm_fake_gpu *);
/* The buffer that holds [va, va + size), or NULL. */
const struct mm_bo *mm_fake_gpu_find(const struct mm_fake_gpu *, uint64_t va, uint64_t size);
/* The CPU address of a GPU address inside a live buffer, or NULL. */
void *mm_fake_gpu_cpu(const struct mm_fake_gpu *, uint64_t va, uint64_t size);

/* What opens the device "remote", a phone's GPU over a cable: NULL but in the test programs that link remote/remote_gpu.c */
extern struct mm_gpu *(*mm_gpu_remote)(void);

/* ---- objects the encoder reads ------------------------------------------------------------------------------- */

struct mm_device;      /* device-wide: tiler heap, sample positions, descriptor arena, shader arena */
struct mm_shader;      /* one compiled Bifrost program and its packed state */
struct mm_pipeline;    /* a render pipeline: VS + FS, colour formats, blend, vertex layout, linked varyings */
struct mm_image;       /* a texture or render target, or a view of one: linear 2D, one or more levels */
struct mm_sampler;     /* a packed SAMPLER */
struct mm_pass;        /* one render pass being encoded */

/* Metal values the encoder understands directly (MTLLoadAction / MTLStoreAction / MTLPixelFormat subset). */
enum { MM_LOAD_DONT_CARE = 0, MM_LOAD_LOAD = 1, MM_LOAD_CLEAR = 2 };
/* MM_STORE_RESOLVE (MM_MSAA=1): MTLStoreActionMultisampleResolve -- the samples' average into the attachment's
 * resolve image, the multisampled image itself not kept */
enum { MM_STORE_DONT_CARE = 0, MM_STORE_STORE = 1, MM_STORE_RESOLVE = 2 };
enum { MM_FMT_RGBA8_UNORM = 70, MM_FMT_BGRA8_UNORM = 80 };
#define MM_MAX_COLORS 4 /* colour attachments a pass and a pipeline take (backboardd's drawable passes use three) */
enum { MM_PRIM_POINT = 0, MM_PRIM_LINE = 1, MM_PRIM_LINE_STRIP = 2, MM_PRIM_TRIANGLE = 3, MM_PRIM_TRIANGLE_STRIP = 4 };

struct mm_device *mm_device_new(struct mm_gpu *gpu);
void mm_device_destroy(struct mm_device *);
struct mm_gpu *mm_device_gpu(struct mm_device *);
const char *mm_last_error(void);
void mm_set_error(const char *fmt, ...);
/* Refusals: an error that starts "mali-metal: not supported" also goes to the hook, with the ABI call that refused
 * (its name without the nmb_/mmd_ prefix, set by mm_set_call just before; NULL when the encoder refused below a call).
 * The frontend's dispatch (tools/ios27/metal/gen-native-dispatch.py) installs it; nothing else does. */
void mm_set_refusal_hook(void (*hook)(const char *call, const char *reason));
/* Lines the driver must say whether or not MM_VERBOSE is set (the report of a job the GPU did not finish, once a
 * process): to the hook, one line a call without its newline; standard error when none is installed. The frontend's
 * dispatch installs its console. */
void mm_set_log_hook(void (*hook)(const char *line));
/* Metal's swizzle of a texture just made (objects.c, beside the ABI; the frontend's dispatch looks it up). */
struct NmbTexture;
bool mm_texture_swizzle(struct NmbTexture *, uint64_t swizzle);
void mm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* An unsigned switch from the environment: `dflt` when unset, empty, not a number or over `max`. */
unsigned mm_env_uint(const char *name, unsigned dflt, unsigned max);
void mm_set_call(const char *call);
/* The refusal hook (mm_set_refusal_hook) for `call` with `reason` now, whatever the reason says: the watchdog's mark. */
void mm_refuse_now(const char *call, const char *reason);

/* Queues (src/objects.c). The watchdog: a wait for a command buffer to be scheduled or completed, from any thread but its
 * queue's own, that sees the queue make no progress for MM_WATCHDOG_S seconds (5; 0 never) logs the queue's threads,
 * marks the process (the refusal hook) and _exit(70)s (MTL2_NATIVE_FAILED_EXIT=0: logs and waits on). Tests set the
 * bound here. */
void mm_queue_watchdog_seconds(double seconds);
/* Queues not yet freed (a queue whose last reference went in one of its handlers is freed by its threads as they leave) */
unsigned mm_queues_alive(void);
/* Test only: mutation twins of the P1 fixes (tests/test_queue.c); 0 in every build that ships */
enum {
   MM_QM_RELEASE_WAITS = 1,        /* a command buffer's release waits for it to finish (P1's deadlock) */
   MM_QM_HANDLER_WAITS_BLOCK = 2,  /* a handler's wait for its own queue blocks as any thread's */
   MM_QM_UNREF_JOINS = 4,          /* a queue's last release on its own thread waits for its threads to leave */
   MM_QM_FLOW_AFTER_HANDLERS = 8,  /* a command buffer is retired for the submit thread only after its handlers */
   MM_QM_SKIP_GPU_WAIT = 16,       /* retirement does not wait for the GPU (the in-flight guard's twin) */
   MM_QM_SIGNALS_SYNCED = 32,      /* a command buffer whose only steps are event signals runs synced (P7's) */
   MM_QM_COMMIT_THERE = 64,        /* commit_here leaves every command buffer to the submit thread */
};
extern unsigned mm_queue_mutation;

/* Textures: a linear 2D image over a GPU buffer (the IOSurface path imports exactly this: base, row pitch). A gpu_base
 * of 0 is a memoryless target (MTLStorageModeMemoryless): it lives in the tile buffer only, never loaded or stored. */
struct mm_image *mm_image_new(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                              uint64_t gpu_base, uint32_t row_pitch);
/* A compressed format the images take (N11: the 2D ASTC formats, LDR, sRGB and HDR -- sampled, never a target). */
bool mm_image_compressed_format(uint64_t mtl_format);
/* Levels: an image of `levels` in Mesa's linear layout (row_pitch 0; mm_image_size says how much memory), a view of
 * some levels (as a format of the same size, mtl_format 0: the image's), what a level of the view is. */
uint64_t mm_image_size(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels);
struct mm_image *mm_image_new_levels(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                                     unsigned levels, uint64_t gpu_base, uint32_t row_pitch);
/* A 1D image (one_d: MTLTextureType1D, height 1, a 1D descriptor) or a 2D one; mm_image_is_1d says which. */
struct mm_image *mm_image_new_dim(struct mm_device *, uint64_t mtl_format, bool one_d, uint32_t width, uint32_t height,
                                  unsigned levels, uint64_t gpu_base, uint32_t row_pitch);
bool mm_image_is_1d(const struct mm_image *);
/* AFBC (16x16 sparse, with YTR for RGB): for GPU-only private 2D render targets on Bifrost v6. */
uint64_t mm_image_afbc_modifier(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels);
uint64_t mm_image_size_afbc(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned levels);
struct mm_image *mm_image_new_afbc(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                                   unsigned levels, uint64_t gpu_base);
bool mm_image_is_afbc(const struct mm_image *);
/* Every level's AFBC header block set to 0 (a plain black, what Mesa's panfrost writes at creation) through `cpu`, the
 * image's memory as the CPU sees it; the bytes written (0 for an image that is not AFBC or no `cpu`). A header left as
 * it was -- a recycled BO's old contents -- gives the GPU body offsets anywhere: its reads fault (GPU fault 1215).
 * The tests' twin: mm_afbc_zero_mutation 1 writes nothing (and still says the bytes). */
uint64_t mm_image_afbc_zero_headers(const struct mm_image *, void *cpu);
extern unsigned mm_afbc_zero_mutation;
/* A 3D image (MTLTextureType3D) of `levels` in Mesa's linear layout (mm_image_size_3d says how much memory); its view
 * covers every z slice. mm_image_level_3d: a level's z slices and their stride (1 and 0 for a 1D or 2D image). */
struct mm_image *mm_image_new_3d(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                                 uint32_t depth, unsigned levels, uint64_t gpu_base);
uint64_t mm_image_size_3d(uint64_t mtl_format, uint32_t width, uint32_t height, uint32_t depth, unsigned levels);
bool mm_image_is_3d(const struct mm_image *);
void mm_image_level_3d(const struct mm_image *, unsigned level, uint32_t *depth, uint64_t *z_stride);
/* A cube image (MTLTextureTypeCube) of `levels`, size x size a face, in Mesa's linear layout: six array layers, the
 * faces +X -X +Y -Y +Z -Z (Metal's slices 0..5), each a whole chain of levels, mm_image_face_stride bytes apart
 * (mm_image_size_cube says how much memory); its view is a CUBE descriptor over the six. mm_image_face_stride is 0
 * for any other image. */
struct mm_image *mm_image_new_cube(struct mm_device *, uint64_t mtl_format, uint32_t size, unsigned levels,
                                   uint64_t gpu_base);
uint64_t mm_image_size_cube(uint64_t mtl_format, uint32_t size, unsigned levels);
bool mm_image_is_cube(const struct mm_image *);
uint64_t mm_image_face_stride(const struct mm_image *);
/* A 2D array (MTLTextureType2DArray): `layers` 2D images, each a chain of levels, mm_image_face_stride bytes apart in
 * Mesa's linear layout (mm_image_size_array says how much memory); its view is every layer. mm_image_layers: 1, 6 for a
 * cube, the array's layers. mm_image_new_layer_view: one layer of one level as a 2D image (a pass's target, a 2D view
 * of a slice). */
struct mm_image *mm_image_new_array(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                                    unsigned layers, unsigned levels, uint64_t gpu_base);
uint64_t mm_image_size_array(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned layers, unsigned levels);
struct mm_image *mm_image_new_msaa(struct mm_device *, uint64_t mtl_format, uint32_t width, uint32_t height,
                                   unsigned samples, uint64_t gpu_base);
uint64_t mm_image_size_msaa(uint64_t mtl_format, uint32_t width, uint32_t height, unsigned samples);
unsigned mm_image_layers(const struct mm_image *);
uint64_t mm_image_layer_offset(const struct mm_image *);
struct mm_image *mm_image_new_layer_view(const struct mm_image *, unsigned layer, unsigned level);
struct mm_image *mm_image_new_slices_view(const struct mm_image *, uint64_t mtl_format, unsigned first_level,
                                          unsigned last_level, unsigned first_layer, unsigned layers);
struct mm_image *mm_image_new_view(const struct mm_image *, uint64_t mtl_format, unsigned first_level,
                                   unsigned last_level);
unsigned mm_image_levels(const struct mm_image *);
/* Metal's swizzle on the image's sampled view: MTLTextureSwizzleChannels as four bytes, red's lowest (each an
 * MTLTextureSwizzle: 0 zero, 1 one, 2 red, 3 green, 4 blue, 5 alpha), 0 the identity. Only sampling reads through it, as
 * Metal swizzles reads: a pass's attachment and a kernel's write use other descriptors. False (said) for a byte over 5. */
bool mm_image_swizzle(struct mm_image *, uint32_t metal_swizzle);
void mm_image_level(const struct mm_image *, unsigned level, uint32_t *width, uint32_t *height, uint64_t *offset,
                    uint32_t *row_pitch);
void mm_image_destroy(struct mm_image *);
/* generateMipmapsForTexture on the CPU for any filterable colour format (src/encoder.c, Mesa's util_format): whether
 * the format can, and one level from the level above it (sizes and row pitches in bytes). */
/* This thread's pipeline creations take only what the shader cache holds (FailOnBinaryArchiveMiss with archives);
 * whether one missed since mm_set_cache_only. */
void mm_set_cache_only(bool on);
bool mm_cache_only_missed(void);
bool mm_mipmap_format_ok(uint64_t mtl_format);
bool mm_mipmap_level_cpu(uint64_t mtl_format, const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sp, uint8_t *dst,
                         uint32_t dw, uint32_t dh, uint32_t dp);
uint64_t mm_image_gpu(const struct mm_image *);
uint32_t mm_image_row_pitch(const struct mm_image *);

/* MTLSamplerMinMagFilter (0 nearest, 1 linear) and MTLSamplerAddressMode (0 clamp to edge, 2 repeat, 3 mirror). */
struct mm_sampler *mm_sampler_new_packed(struct mm_device *, const uint32_t words[8]);
/* The packed SAMPLER's eight words (tests). */
const uint32_t *mm_sampler_words(const struct mm_sampler *);
struct mm_sampler *mm_sampler_new(struct mm_device *, uint32_t min_filter, uint32_t mag_filter, uint32_t s_address,
                                  uint32_t t_address);
void mm_sampler_destroy(struct mm_sampler *);

/* Shaders: M0 builds its two test programs with nir_builder (src/shaders.c); M0.5 brings AIR -> NIR. */
/* MM_FS_CONVERT (G1): a held format's conversion, its key in mm_pipeline_desc.conv (src/conv.h) */
/* MM_FS_NOTHING: a pipeline without a fragment function: no colour, the depth and stencil of the primitives alone */
enum mm_builtin_shader { MM_VS_POS_UV = 1, MM_FS_TEXTURED = 2, MM_FS_SOLID = 3, MM_FS_CONVERT = 4, MM_FS_NOTHING = 5 };

struct mm_vertex_attribute {
   uint32_t format; /* MTLVertexFormat: 29 float2, 30 float3, 31 float4 */
   uint32_t offset;
   uint32_t buffer;
};

/* Metal shaders (src/air.c): the functions of a library, a metallib (MTLB, or a universal file with an AIR slice) or
 * one bare AIR module, through the AIR front end (tools/mesa/air) and Mesa's Bifrost compiler. */
struct mm_air_library;
struct mm_air_function;
struct mm_air_library *mm_air_library_new(const void *bytes, size_t size, bool bare_air);
void mm_air_library_destroy(struct mm_air_library *);
/* The device whose cache keeps the interfaces of the library's functions; it must outlive the library. None: each is
 * read from the bitcode every time. */
void mm_air_library_set_device(struct mm_air_library *, struct mm_device *);
unsigned mm_air_library_count(const struct mm_air_library *);
const char *mm_air_library_name(const struct mm_air_library *, unsigned index);
struct mm_air_function *mm_air_function_new(const struct mm_air_library *, const char *name);
/* A function specialized with Metal's function constant values (newFunctionWithName:constantValues:error:): by name,
 * or by [[function_constant(index)]] when name is NULL; type is MTLDataType, bytes the value, little-endian. A
 * required constant left unset or a type that does not match is refused. */
struct mm_function_constant {
   uint32_t index;
   const char *name;
   uint32_t type;
   uint8_t bytes[32];
};
/* the name shaders call a visible function by when it is linked (MTLFunctionDescriptor.specializedName); its own without */
void mm_air_function_set_link_name(struct mm_air_function *, const char *name);
struct mm_air_function *mm_air_function_specialize(const struct mm_air_library *, const char *name,
                                                   const struct mm_function_constant *, unsigned count);
/* How many function constants the function declares (the tests). */
unsigned mm_air_function_constant_count(const struct mm_air_function *);
void mm_air_function_destroy(struct mm_air_function *);
uint64_t mm_air_function_type(const struct mm_air_function *); /* MTLFunctionType: 1 vertex, 2 fragment, 3 kernel */
const char *mm_air_function_name(const struct mm_air_function *);
/* A function's own sampler (`constexpr sampler`), in Metal's vocabulary (MTLSamplerDescriptor's values). */
struct mm_own_sampler {
   uint32_t min_filter, mag_filter, mip_filter, address[3], compare, max_anisotropy, border_color;
   float lod_min, lod_max;
   bool normalized;
};
/* The function's samplers: the API's it declares (*api, a mask by [[sampler(n)]]) and its own (*own, a mask by the
 * index the translator gave each, past the API's; states[] their states). False, with the error set, for a state
 * this GPU cannot sample with. */
bool mm_air_function_samplers(const struct mm_air_function *fn, uint32_t *api, uint32_t *own,
                              struct mm_own_sampler states[32 /* MM_MAX_SAMPLERS */]);
/* A function's API bindings, for host tools that bind something at each (mm-pipelines' draws): buffers (constant and
 * device), sampled textures (one_d: a 1D texture) and the API's samplers; its own samplers, threadgroup memory and
 * storage images are not listed. Returns how many were written to out (at most max). */
struct mm_air_binding {
   uint32_t kind; /* 0 buffer, 1 texture, 2 sampler */
   uint32_t index, size;
   bool one_d;
   uint32_t air_kind; /* the front end's enum air_resource_kind, for a tool's diagnosis */
   const char *type_name;
};
unsigned mm_air_function_bindings(const struct mm_air_function *fn, struct mm_air_binding *out, unsigned max);
/* The AIR function behind an nmb function (NULL: a built-in one), for the same host tools */
struct NmbFunction;
const struct mm_air_function *mm_function_air(const struct NmbFunction *);
/* Where compiled shaders are kept: DIR/mali-metal (nmb_device_open's cache directory); NULL or "": nowhere. */
void mm_device_set_cache(struct mm_device *, const char *dir);
/* Whether it has a cache at all: that directory, or the entries made ahead (shaders.pack). */
bool mm_device_keeps(const struct mm_device *);
/* What the shader cache did since the device opened (the tests). */
void mm_device_shader_stats(const struct mm_device *, unsigned *compiles, unsigned *hits, unsigned *stores);

struct mm_pipeline_desc {
   enum mm_builtin_shader vs, fs;
   const struct mm_air_function *vs_air, *fs_air; /* when set, instead of the built-in vs / fs */
   /* MM_VISIBLE: each stage's linked functions (MTLLinkedFunctions.functions and .privateFunctions), visible
    * functions the stage's AIR calls by name; read while the pipeline is made */
   const struct mm_air_function *const *vs_linked, *const *fs_linked;
   uint32_t vs_linked_count, fs_linked_count;
   uint64_t color_formats[MM_MAX_COLORS]; /* MTLPixelFormat of each colour attachment, 0: none (0 must be set) */
   uint32_t attribute_count;
   struct mm_vertex_attribute attributes[8];
   uint32_t buffer_stride[4];
   float solid_color[4]; /* MM_FS_SOLID only */
   const struct mm_conv_key *conv; /* MM_FS_CONVERT only (src/conv.h): read while the pipeline is made */
   /* Each colour attachment's blending, as mali-metal/tables translates Metal's (fixed function only; set: false is
    * blending off with every channel written). */
   struct mm_blend_state {
      bool set;
      uint32_t equation; /* packed MALI_BLEND_EQUATION, the colour mask included */
      uint32_t color_mask; /* R 1, G 2, B 4, A 8; 0 turns the target's blend unit off */
      bool opaque, load_destination, alpha_zero_nop, alpha_one_store;
      /* shader: what v6's fixed-function unit cannot blend (a float target, MIN/MAX, a blend colour): a blend shader
       * of Metal's equation -- its operations and factors as MTLBlendOperation / MTLBlendFactor (rgb op, source,
       * destination, then alpha's) -- and `equation` unused */
      bool shader;
      uint8_t metal[6];
   } blend[MM_MAX_COLORS];
   /* MM_DEPTH=1: MTLPixelFormat of the depth and of the stencil attachment the pipeline draws with (0: none):
    * Depth16Unorm 250 or Depth32Float 252, Stencil8 253. With one set, colour attachment 0 may be absent (a depth-only
    * pipeline). */
   uint64_t depth_format, stencil_format;
   uint32_t sample_count; /* MM_MSAA=1: rasterSampleCount, 4 (0 or 1: one); the pass's must be the same */
   bool alpha_to_coverage; /* alphaToCoverageEnabled: render target 0's alpha masks the samples a fragment covers */
};

struct mm_pipeline *mm_pipeline_new(struct mm_device *, const struct mm_pipeline_desc *);
void mm_pipeline_destroy(struct mm_pipeline *);
/* What the pipeline compiled to, for the tests. */
uint32_t mm_pipeline_vs_size(const struct mm_pipeline *);
uint32_t mm_pipeline_fs_size(const struct mm_pipeline *);
void mm_pipeline_counts(const struct mm_pipeline *, uint32_t *fs_textures, uint32_t *fs_samplers);
void mm_pipeline_vs_counts(const struct mm_pipeline *, uint32_t *vs_textures, uint32_t *vs_samplers);

/* ---- the render-pass encoder ----------------------------------------------------------------------------------- */

/* A colour attachment: its image (NULL: none), load and store actions, clear colour. A memoryless image takes a
 * clear or don't-care load and a don't-care store only (Metal's rule). */
struct mm_pass_color {
   struct mm_image *image;
   uint32_t load, store; /* MM_LOAD_*, MM_STORE_* */
   float clear[4];
   struct mm_image *resolve; /* MM_MSAA=1, MM_STORE_RESOLVE: the one-sample image the samples' average is written to */
};

/* MM_DEPTH=1: the depth or the stencil attachment (two images: Depth16Unorm or Depth32Float, and Stencil8). Its load
 * and store actions as a colour attachment's; a memoryless one (the tile buffer only) clears or does not care, and is
 * not stored. */
struct mm_pass_zs {
   struct mm_image *image; /* NULL: none */
   uint32_t load, store;   /* MM_LOAD_*, MM_STORE_* */
   float clear_depth;      /* the depth attachment's clear value, 0..1 */
   uint32_t clear_stencil; /* the stencil attachment's, its low 8 bits */
};

struct mm_pass_desc {
   struct mm_pass_color colors[MM_MAX_COLORS]; /* attachment 0 must be set, but in a pass with depth or stencil */
   uint32_t width, height;
   struct mm_pass_zs depth, stencil; /* MM_DEPTH=1 (off: a pass with either refuses) */
   /* MM_MSAA=1: 4 for a pass of four samples a pixel (0 or 1: one). Its attachments live in the tile buffer only
    * (memoryless images: cleared or not, never loaded or stored); a colour is written back through MM_STORE_RESOLVE. */
   uint32_t sample_count;
};

/* A draw's depth/stencil state, as mali-metal/tables packs Metal's (mmt_depth_stencil_translate: the RENDERER_STATE's
 * MULTISAMPLE_MISC and STENCIL_MASK_MISC words and its two STENCIL words), the stencil reference values and the depth
 * bias (setDepthBias:slopeScale:clamp:). set false: Metal's default -- no test, no write. It acts only on what the
 * pass has: the depth function and write without a depth attachment, the stencil test without a stencil attachment,
 * are off. */
struct mm_draw_zs {
   bool set;
   uint32_t multisample_misc, stencil_mask_misc, stencil_front, stencil_back;
   uint8_t reference_front, reference_back;
   float bias, slope_scale, bias_clamp;
};

/* A buffer a function reads as `constant` (Metal's buffer argument table, one per stage): a uniform buffer to Bifrost.
 * gpu 0 (setBytes:) or an address off 16 bytes copies cpu's bytes into the pass; otherwise the buffer is read in place. */
#define MM_MAX_BUFFERS 31
/* Fragment textures and samplers a draw binds, by Metal index (CoreAnimation's functions sample at most a few) */
#define MM_MAX_TEXTURES 16
/* The API's sixteen samplers and, past them, the functions' own (constexpr) ones: RenderBox's uber_fragment has more
 * than sixteen with them. */
#define MM_MAX_SAMPLERS 32
struct mm_buffer_binding {
   uint64_t gpu;
   const void *cpu;
   uint32_t size; /* 0: not bound */
};

struct mm_draw {
   struct mm_pipeline *pipeline;
   uint32_t primitive; /* MM_PRIM_* */
   uint32_t vertex_start, vertex_count; /* indexed: vertex_count is the index count, vertex_start unused */
   uint64_t vertex_buffers[4]; /* GPU addresses (Metal setVertexBuffer:offset: resolved) */
   uint64_t vertex_buffer_size[4];
   const void *vertex_bytes[4]; /* setVertexBytes: data the pass copies, where vertex_buffers[] is 0 */
   struct mm_image *textures[MM_MAX_TEXTURES];
   struct mm_sampler *samplers[MM_MAX_SAMPLERS];
   uint32_t texture_count, sampler_count;
   struct mm_image *vs_textures[MM_MAX_TEXTURES];
   struct mm_sampler *vs_samplers[MM_MAX_SAMPLERS];
   uint32_t vs_texture_count, vs_sampler_count;
   double viewport[6]; /* MTLViewport: x, y, width, height, znear, zfar (width 0: the whole target) */
   uint32_t scissor[4]; /* x, y, width, height (width 0: none) */
   struct mm_buffer_binding buffers[2][MM_MAX_BUFFERS]; /* [0] vertex, [1] fragment, by Metal buffer index */
   /* Indexed draws: index_size 2 or 4 (0: not indexed). The indices are read on the CPU for their range (Metal's
    * shared buffers are mapped), as PanVK's STARBITE_PANVK_CPU_DIRECT path; strips restart at the all-ones index. */
   uint32_t index_size;
   uint64_t index_gpu;
   const void *index_cpu;
   int32_t base_vertex;
   /* Instanced draws (CoreAnimation's path_blit, buffer_image_blit and image_rect_blit vertex functions read
    * [[instance_id]]): 0 or 1 is one instance; the base is Metal's baseInstance, added to [[instance_id]] by the
    * front end (FAU word 7). */
   uint32_t instance_count, base_instance;
   /* setCullMode: and setFrontFacingWinding: */
   bool cull_front, cull_back, front_ccw;
   /* setBlendColor: (FAU words 0-3 of the fragment function, read by a blend shader) */
   float blend_color[4];
   /* Optional bitmask of valid indices in buffers[0..1] (objects.c's fast path avoids copying/scanning unused slots). */
   bool buffer_mask_valid;
   uint32_t buffer_mask[2];
   /* MM_DEPTH=1, a pass with a depth or a stencil attachment: the draw's own RENDERER_STATE with this state */
   struct mm_draw_zs zs;
};

struct mm_pass *mm_pass_begin(struct mm_device *, const struct mm_pass_desc *);
bool mm_pass_draw(struct mm_pass *, const struct mm_draw *);
/* Ends the pass: the vertex/tiler chain (0 when the pass drew nothing) and the fragment chain. The pass's
 * descriptors stay alive (and readable for the tests) until mm_pass_destroy. */
bool mm_pass_end(struct mm_pass *, uint64_t *vtc_jc, uint64_t *frag_jc);
void mm_pass_destroy(struct mm_pass *);
/* As mm_pass_destroy; GPU_DONE (its jobs completed cleanly, or never ran): its buffers go to the device's cache for the
 * next passes instead of back to the kernel (N11). */
void mm_pass_destroy_done(struct mm_pass *, bool gpu_done);
struct mm_bo_cache_stats {
   uint64_t creates; /* kernel buffers made for passes */
   uint64_t reuses;  /* buffers a pass took from the cache instead */
   uint64_t trims;   /* buffers given back to the kernel over the limit */
   uint64_t bytes;   /* in the cache now */
   unsigned count;
};
void mm_device_bo_cache_stats(struct mm_device *, struct mm_bo_cache_stats *);
void mm_device_bo_cache_limit(struct mm_device *, uint64_t bytes); /* 0: keep nothing (default 32 MiB) */
/* MM_DEPTH=1 in the environment when the switches were last read (default off): depth and stencil attachments. The
 * tests turn it on with setenv and mm_switches_reread(). */
bool mm_switch_depth(void);
bool mm_switch_msaa(void); /* MM_MSAA=1: passes and pipelines of 4 samples, resolved at the store */
/* MM_VISIBLE=1: a library's visible functions ([[visible]], [[stitchable]]) are functions one can hold (type 5; no
 * pipeline is made of one), and a kernel may write and read textures of access::write and read_write -- what Core
 * Image's kernels are: a stitched kernel is one module whose entry calls the visible functions it was made of. */
bool mm_switch_visible(void);
/* A Metal pixel format as a depth or a stencil attachment: 1 depth (Depth16Unorm, Depth32Float), 2 stencil (Stencil8),
 * 0 neither or one this driver does not take (Depth24Unorm_Stencil8: not an iOS format; Depth32Float_Stencil8 and its
 * X32_Stencil8 view: two planes in one texture, not yet). */
unsigned mm_zs_format_kind(uint64_t mtl_format);
/* The device's own pools (kernel buffers, bytes): the state pool (pipelines, samplers, textures' descriptors) and code */
void mm_device_pool_stats(struct mm_device *, unsigned *state_bos, uint64_t *state_bytes, unsigned *code_bos,
                          uint64_t *code_bytes);
/* What the pass encoded, for the tests and the pass log. */
struct mm_pass_stats {
   uint32_t draws, jobs, descriptor_bytes, tile_size, tiler_hierarchy_mask;
   uint64_t fbd, tiler_ctx, tiler_heap, sample_positions;
   uint64_t frame_shader; /* the colour load's pre-frame shader (MTLLoadActionLoad), 0: none */
   uint32_t frame_shaders_compiled; /* the device's, so far (one per kind of load) */
   uint64_t zs_frame_shader; /* the depth/stencil load's pre-frame shader, 0: none */
   uint32_t zs_states;       /* RENDERER_STATEs made for draws' depth/stencil state (one a run of equal draws) */
};
void mm_pass_get_stats(const struct mm_pass *, struct mm_pass_stats *);
/* P5: what encoding draws and dispatches cost the CPU, by the bytes it moves: a pass's (mm_pass_draw_stats) and the
 * device's since it opened, every ended pass's added (mm_device_draw_stats; the perf line's "encode" line). */
struct mm_draw_stats {
   uint64_t passes, draws;
   uint64_t pass_bytes;        /* descriptors and copies written to pass memory */
   uint64_t ubo_copies;        /* constant buffers copied into the pass (setBytes:, offsets off 16 bytes) */
   uint64_t ubo_copy_bytes;    /* their bytes */
   uint64_t buffer_read_bytes; /* of those, read out of a GPU buffer's mapping (write-combined on the phone) */
   uint64_t ubo_unbounded;     /* copies of a buffer with no air.buffer_size: the rest of the buffer, up to 64 KiB */
   uint64_t index_read_bytes;  /* indices read on the CPU for an indexed draw's vertex range */
   uint64_t pass_zeroed;       /* P6: pass memory zeroed (a recycled buffer's, as far as it is handed out) */
};
void mm_pass_draw_stats(const struct mm_pass *, struct mm_draw_stats *);
void mm_device_draw_stats(struct mm_device *, struct mm_draw_stats *);
/* Test only: the mutation twins of P5's bounded constant copies. 1: every constant buffer's air.buffer_size
 * forgotten (the copy is the rest of the buffer again); 2 (P7): the extents of the NIR's loads neither made, stored,
 * read nor brought into an older cache entry (a constant buffer read through a pointer copied whole again). 0 in
 * every build that ships */
extern unsigned mm_ubo_mutation;
/* P6's twins: 1, a draw's buffers synced whole again (every binding, the rest of each buffer from its offset); 2, its
 * vertex buffers not named at all (the GPU's reads uncovered) */
extern unsigned mm_sync_mutation;
/* P8's twins: 1, a vertex function's device buffer synced whole again (its extents ignored); 2, the extents neither
 * made, stored nor brought into an older cache entry */
extern unsigned mm_dev_mutation;
/* P6's twin: 1, a recycled pass buffer zeroed whole as it is taken (the old way) */
extern unsigned mm_zero_mutation;
/* tests: 1 a written texture's record without its size (the continuation), 2 the job without its attribute tables */
extern unsigned mm_image_mutation;
/* Test only: P7's twin -- 1: an XR or YCbCr texture's shadow in the driver's write-combined memory, as before P7;
 * 2: in cached memory but neither cleaned after a load nor invalidated after a pass that writes it. */
extern unsigned mm_shadow_mutation;
/* Test only: P7's GPU blits twin -- 1: every blit stays on the CPU (copies and mipmaps included), as before P7. */
extern unsigned mm_gpu_blit_mutation;
/* Tests: blits made passes on the fake GPU too (which runs no shader: off, they stay on the CPU there) */
extern unsigned mm_gpu_blit_on_fake;
/* P7: the CPU work between passes since the process started: blits run on the CPU, blits made passes and the passes
 * they took, command buffers run synced */
struct mm_cpu_stats {
   uint64_t cpu_blits, gpu_blits, gpu_passes, synced;
};
void mm_objects_cpu_stats(struct mm_cpu_stats *out);
/* Tests: a texture's GPU address (its memory's first byte; a view's, its texture's level 0) */
struct NmbTexture;
uint64_t mm_objects_texture_base(const struct NmbTexture *);
/* A pass whose jobs the GPU did not finish, decoded enough to say which job of which draw (always, not MM_VERBOSE's
 * dump): the chains' jobs by type and exception status, the first unfinished one and the draw it belongs to (its
 * pipeline's functions, vertex range, instances and their padded size, indices, primitive), the framebuffer and its
 * targets, the tiler heap and the polygon list. To mm_log, a line at a time; `what` names the pass. */
void mm_pass_hang_report(const struct mm_pass *, const char *what, uint64_t vtc_jc, uint64_t frag_jc);
/* The tests: the next unfinished pass is reported again. */
void mm_hang_report_rearm(void);
/* ---- compute (M3): a kernel function, and a pass of dispatches --------------------------------------------------- */

/* A kernel compiled for every threadgroup size: the size and the grid are read from the driver's table at run time,
 * so one binary serves every dispatch. Device buffers are global memory at the addresses in that table. */
struct mm_kernel;
struct mm_kernel *mm_kernel_new(struct mm_device *, const struct mm_air_function *);
void mm_kernel_destroy(struct mm_kernel *);
struct mm_kernel_props {
   uint32_t static_threadgroup_bytes; /* the kernel's own threadgroup arrays */
   bool threadgroup_arg;              /* a [[threadgroup(0)]] argument, sized by setThreadgroupMemoryLength: */
   uint32_t threadgroup_arg_base;     /* where it starts, past the arrays */
   uint32_t device_buffers;           /* bit n: buffer n is a `device` argument (read or written) */
   uint32_t constant_buffers;         /* bit n: buffer n is a `constant` argument */
   uint32_t textures, samplers;       /* the tables' lengths */
   uint32_t images;                   /* bit n: texture n is written or read as an image (access::write, read_write) */
   uint32_t work_registers, scratch_bytes;
};
void mm_kernel_get_props(const struct mm_kernel *, struct mm_kernel_props *);

#define MM_DISPATCH_MAX_THREADS 256 /* Metal's maxTotalThreadsPerThreadgroup here (objects.c's MO_THREADS_PER_GROUP) */
#define MM_DISPATCH_MAX_WLS 32768   /* Metal's maxThreadgroupMemoryLength here (objects.c's device answer, PanVK's maxComputeSharedMemorySize) */
struct mm_dispatch {
   const struct mm_kernel *kernel;
   uint32_t groups[3];          /* threadgroups in the grid */
   uint32_t group_size[3];      /* threads in a threadgroup */
   uint32_t threadgroup_length; /* setThreadgroupMemoryLength:atIndex:0 */
   struct mm_buffer_binding buffers[MM_MAX_BUFFERS];
   struct mm_image *textures[MM_MAX_TEXTURES];
   struct mm_sampler *samplers[MM_MAX_SAMPLERS];
   uint32_t texture_count, sampler_count;
   struct mm_image *vs_textures[MM_MAX_TEXTURES];
   struct mm_sampler *vs_samplers[MM_MAX_SAMPLERS];
   uint32_t vs_texture_count, vs_sampler_count;
   uint32_t written; /* bit n: textures[n] is a texture the caller bound, one a kernel may write (MM_VISIBLE) */
};
/* A compute pass: dispatches only, in one vertex/tiler chain of COMPUTE jobs, each after the one before (Metal's serial
 * dispatch). mm_pass_end gives that chain and no fragment chain. */
struct mm_pass *mm_compute_begin(struct mm_device *);
bool mm_pass_dispatch(struct mm_pass *, const struct mm_dispatch *);
/* The words of a dispatch's job, for the tests: the COMPUTE job, its thread storage and its driver table. */
struct mm_dispatch_report {
   uint64_t job, thread_storage, table, wls, scratch;
   uint32_t wls_size, wls_instances, wls_total;
};
bool mm_pass_dispatch_report(const struct mm_pass *, unsigned dispatch, struct mm_dispatch_report *);

/* The memory the pass reads and writes (its targets, the textures and buffers its draws name), for the caller's cache
 * maintenance of imported memory: overlapping or touching ranges merged, as many as it uses (N10.2: no limit but
 * memory's); *all only when that memory ran out (then sync everything). */
unsigned mm_pass_uses(const struct mm_pass *, const struct mm_range **ranges, bool *all);
/* what a pass is, for a log: its picture's size (0: compute), its draws or dispatches, its targets, whether one of them is
 * read first */
struct mm_pass_about {
   unsigned width, height, draws, targets;
   bool loads;
};
struct mm_pass_about mm_pass_about(const struct mm_pass *);
/* After the GPU ran a pass: each job of a chain as the GPU left its header (exception status 0x01 = done, 0 = never
 * run; a fault's code otherwise), walked from the chain's first job through the pass's own descriptors. */
struct mm_job_report {
   uint64_t gpu;
   uint32_t type, index, exception, first_incomplete;
   uint64_t fault, next;
   uint32_t words[4]; /* the header's bytes 16..31 (type, index, dependencies, next): the GPU writes only 0..15 */
};
/* P3: a job header's bytes 16..31 as the encoder left them */
struct mm_job_expect {
   uint64_t gpu;
   uint32_t words[4];
};
/* MM_PASS_CHECKS=1 (or mm_verbose): snapshot each pass's job headers at end and check them before submit / after
 * wait. -1 reads MM_PASS_CHECKS lazily (default 0: off for production passes); tests set it. */
extern int mm_pass_checks;
/* P3: records every job header of the pass's chains as they are now (after mm_pass_end). False: out of memory (the
 * pass is then not checked). */
bool mm_pass_record_jobs(struct mm_pass *, uint64_t vtc_jc, uint64_t frag_jc);
/* Pass merging (MM_PASS_MERGE). mm_pass_same_targets: are the two render passes on the same colour attachments (memory,
 * level, format) and size? mm_pass_why_not_continue: NULL when PASS (ended) may take the draws of NEXT (just begun, no
 * draws): the same attachments (memoryless the same), none of NEXT's cleared, both passes' uses known; else why not
 * ("attachments", "state", "memoryless", "memoryless cleared", "clear", "uses"). mm_pass_uses_conflict: do A and B touch memory one of them writes (or is
 * either's use unknown)? mm_pass_continue: reopen PASS for more draws -- its load kept, NEXT's store and uses taken --
 * and destroy NEXT; the caller ends PASS again (mm_pass_end, mm_pass_record_jobs). False: refused, nothing changed.
 * mm_pass_continued: how many passes were merged into it. */
bool mm_pass_same_targets(const struct mm_pass *pass, const struct mm_pass *next);
const char *mm_pass_why_not_continue(const struct mm_pass *pass, const struct mm_pass *next);
bool mm_pass_uses_conflict(const struct mm_pass *a, const struct mm_pass *b);

/* What each chain of a pass waits for (src/order.c). The numbers are the kernel's: 1, 2, 3 ... as passes are given. */
struct mm_order;
struct mm_order *mm_order_new(void);
void mm_order_free(struct mm_order *);
bool mm_order_next(struct mm_order *, struct mm_pass *, const struct mm_range *ranges, unsigned n, bool all, uint64_t done,
                   uint64_t after[MM_CHAINS]);
void mm_order_given(struct mm_order *, uint64_t number);
void mm_order_back(struct mm_order *, uint64_t number);
/* The most of the tiler heap the pass's draws may take (0: it draws nothing), the heap's size, and the part of it the
 * pass's tiler is to use, which is all of it until this says otherwise (before the pass is given to the GPU) */
uint64_t mm_pass_heap_need(const struct mm_pass *);
uint64_t mm_pass_heap_size(const struct mm_pass *);
void mm_pass_heap_take(struct mm_pass *, uint64_t offset, uint64_t size);
bool mm_pass_continue(struct mm_pass *pass, struct mm_pass *next);
uint32_t mm_pass_continued(const struct mm_pass *pass);
/* its size, draws and attachments (memory, level, format, load and store actions as begun), for the log */
size_t mm_pass_describe_targets(const struct mm_pass *pass, char *out, size_t size);
/* MM_PASS_MERGE: -1 (the default) reads the environment at the first render encoder: 0 off, 1 count only (the perf
 * line's "pass merge" says what would merge and why not), 2 merge. Tests set it. */
extern int mm_pass_merge;
/* P3: how many recorded job headers read differently now (0 when none were recorded); `first` (when not NULL) says
 * which, as expected and as read. */
unsigned mm_pass_check_jobs(const struct mm_pass *, char *first, size_t first_size);
/* P3: the pass cache's refusals: a buffer a live pass owned handed out again, a buffer put in twice */
void mm_device_bo_cache_refusals(struct mm_device *, uint64_t *double_owned, uint64_t *double_put);
/* P3: every cached pass buffer given back to the kernel; the bytes (and *count, when not NULL) */
uint64_t mm_device_bo_cache_trim(struct mm_device *, unsigned *count);
/* P8: the oldest go back until at most `keep` bytes stay */
uint64_t mm_device_bo_cache_trim_to(struct mm_device *, uint64_t keep, unsigned *count);
/* P3: destroyed images' texture payloads waiting for the next image of their size, and how many were reused */
void mm_device_payload_stats(struct mm_device *, unsigned *free_count, uint64_t *reuses);
/* P3 tests: the device's pass cache directly (put a buffer, take one of `size`); with mm_cache_mutation set the
 * ownership checks are off (the twin) */
void mm_device_bo_cache_put_test(struct mm_device *, struct mm_bo *);
bool mm_device_bo_cache_take_test(struct mm_device *, uint64_t size, struct mm_bo *);
void mm_device_bo_cache_disown_test(struct mm_device *, uint64_t gpu);
extern unsigned mm_cache_mutation; /* P4: 8 = every sync is put down to its pass naming no ranges (the sync-why twin) */
/* P3: how many passes read differently from what the encoder wrote, before their submit and after their wait */
void mm_objects_pass_changes(uint64_t *before_submit, uint64_t *while_queued);
bool mm_pass_chain_faulted(const struct mm_pass *, uint64_t first_job);
unsigned mm_pass_job_reports(const struct mm_pass *, uint64_t first_job, struct mm_job_report *out, unsigned max);
const char *mm_exception_name(uint32_t status);
/* N1d (--verbose): what the GPU left in the pass's descriptors -- FBD, fragment job, tiler context and heap, the first
 * draws' positions -- as the CPU reads them after the wait. */
void mm_pass_dump(const struct mm_pass *, FILE *f);
/* N1d: WRITE_VALUE jobs (immediate 64) into a buffer of the driver's, into `import` (caller memory, 16 KiB aligned,
 * when not NULL), and into the job buffer itself; prints what the CPU reads back. 0: every value arrived. */
int mm_write_probe(struct mm_gpu *gpu, void *import, uint64_t import_size, FILE *f);
/* Render target 0 as the framebuffer descriptor names it (after mm_pass_end). */
struct mm_rt_report {
   uint64_t base;
   uint32_t row_stride, writeback_format, internal_format;
   bool write_enable;
};
bool mm_pass_rt_report(const struct mm_pass *, unsigned rt, struct mm_rt_report *out);

/* ---- the Metal ABI's objects (src/objects.c) --------------------------------------------------------------- */

/* The fake GPU under a device opened with nmb_device_open("fake", ...): for the host tests' decoding. NULL otherwise. */
struct NmbDevice;
struct mm_fake_gpu *mm_objects_fake_gpu(struct NmbDevice *);
/* The encoder's pipeline under a render pipeline, for the host tests. */
struct NmbRenderPipeline;
struct mm_pipeline *mm_objects_pipeline(struct NmbRenderPipeline *);
/* A render encoder's pass so far, for the host tests. */
struct NmbEncoder;
void mm_objects_encoder_stats(struct NmbEncoder *, struct mm_pass_stats *);
/* AFBC (on unless MM_AFBC=0, src/objects.c): textures made AFBC, demoted to linear before a CPU blit (never used by the GPU),
 * and CPU blits refused (on one the GPU had used); process-wide. mm_objects_texture_is_afbc: its image is AFBC. */
struct mm_afbc_stats {
   uint64_t made, demoted, refused;
   /* MM_AFBC_ZERO (on by default): textures whose headers were zeroed at creation, and the bytes; and textures made
    * linear instead because their memory had no CPU mapping to zero them through */
   uint64_t zeroed, zeroed_bytes, unmapped;
};
void mm_objects_afbc_stats(struct mm_afbc_stats *);
struct NmbTexture;
bool mm_objects_texture_is_afbc(const struct NmbTexture *);
/* A texture's image (its TEXTURE descriptor), for the host tests. */
const struct mm_image *mm_objects_texture_image(const struct NmbTexture *);
/* The GPU under a device (mmtest prints its id). */
struct mm_gpu *mm_objects_gpu(struct NmbDevice *);
/* An extended-range texture over a buffer (N11, src/objects.c): its RGBA16Float shadow and what its conversions did --
 * passes before which the buffer was read (loads) and rows that differed and were converted, passes after which the
 * shadow was written back (stores), and the microseconds each side took. False for any other texture. */
struct mm_xr_stats {
   uint64_t loads, rows_converted, stores, load_us, store_us;
   uint64_t rows_stored, store_ranges; /* a two-plane YCbCr store's rows written (changed ones only) and cache ranges */
   /* P7: the shadow's memory is cached (the process's own pages, imported), and the bytes of it a load cleaned */
   bool shadow_cached;
   uint64_t shadow_cleaned;
   uint64_t gpu_loads, gpu_stores;      /* G1: conversions made passes (src/conv.h), each one pass (a store one or two) */
};
struct NmbTexture;
/* G1: 1 keeps the held formats' conversions on the CPU (MM_CPU_SHADOWS=1), 0 makes them GPU passes; -1 (the start):
 * read from the environment at the first conversion. Tests set it. */
extern int mm_cpu_shadows;
/* G1: the GPU conversions' lookup atlas (src/conv.h, MM_CONV_LUT_W x MM_CONV_LUT_H), from the CPU path's tables */
void mm_conv_lut_fill(uint16_t *atlas);
/* G1: conversion passes encoded, process-wide: loads, stores (passes), and conversions left on the CPU for a texture
 * whose planes the GPU cannot take (an address or pitch a linear image refuses) */
void mm_conv_counts(uint64_t *loads, uint64_t *stores, uint64_t *cpu_fallbacks);
/* G1, for the tests: a held texture's conversion passes as the driver makes them -- the keys (src/conv.h), the push
 * words, each store pass's size, and the textures they bind (GPU address, bytes a row, size, MTLPixelFormat) */
struct mm_conv_info {
   uint8_t load[24], store[2][24]; /* struct mm_conv_key */
   unsigned nr_store;
   uint32_t push[4], store_w[2], store_h[2];
   struct mm_conv_view { uint64_t gpu, pitch, w, h, format; } shadow, a, b;
};
bool mm_objects_texture_conv(struct NmbTexture *, struct mm_conv_info *);
struct NmbCommandBuffer;
/* A command buffer's passes, and whether it ran synced (each pass waited for, the CPU between them) */
unsigned mm_objects_command_buffer_passes(const struct NmbCommandBuffer *, bool *ran_synced);
struct NmbTexture;
bool mm_objects_texture_xr(struct NmbTexture *, void **shadow, uint64_t *shadow_gpu, uint64_t *shadow_pitch,
                           struct mm_xr_stats *stats);
/* The ranges the CPU's cache maintenance of such a texture covers around a conversion (N12): its colour plane's rows,
 * and a two-plane RGB10A8_2P_XR10 texture's alpha plane's rows; 0 for any other texture. */
unsigned mm_objects_texture_xr_ranges(struct NmbTexture *, struct mm_range out[2]);
/* The device's AIR shaders: compiled here, loaded from the disk cache, written to it (mmtest, the tests). */
void mm_objects_shader_stats(struct NmbDevice *, unsigned *compiled, unsigned *hits, unsigned *stores);
void mm_objects_bo_cache_stats(struct NmbDevice *, struct mm_bo_cache_stats *);
/* P5: the device's mm_draw_stats (every ended pass's) */
void mm_objects_draw_stats(struct NmbDevice *, struct mm_draw_stats *);
void mm_objects_res_cache_stats(struct NmbDevice *, struct mm_bo_cache_stats *);
/* N13: recycled texture memory zeroed before a first use that reads it (textures, bytes), and textures whose first use
 * wrote all of it (a whole-target clear or store, a full replace), nothing zeroed */
void mm_objects_texture_zero_stats(struct NmbDevice *, uint64_t *zeroed, uint64_t *zeroed_bytes, uint64_t *overwritten);
void mm_objects_bo_cache_limit(struct NmbDevice *, uint64_t bytes);
/* P3 tests: the device's encoder device (its pools and pass cache) */
struct mm_device *mm_objects_mm_device(struct NmbDevice *);
/* P3: both caches (pass buffers, recycled resources) given back to the kernel now; `why` is logged. The bytes. */
uint64_t mm_objects_trim(struct NmbDevice *, const char *why);
/* P3: after `ms` without a commit the caches are given back (0: never; default MM_IDLE_TRIM_MS or 3000) */
void mm_objects_idle_trim_ms(struct NmbDevice *, unsigned ms);
/* P8: what an idle trim keeps of the pass cache and the resource cache, newest first (default MM_IDLE_KEEP_KIB, or
 * MM_IDLE_KEEP_*_DEFAULT); memory pressure gives back all. */
void mm_objects_idle_keep(struct NmbDevice *, uint64_t pass_bytes, uint64_t resource_bytes);
extern unsigned mm_idle_keep_mutation; /* 1: an idle trim keeps nothing (P3's); 2: it keeps the deep floors (P8's) */
/* P9: after `ms` without a commit (0: never), a second trim to these floors (MM_IDLE_DEEP_MS, MM_IDLE_DEEP_KEEP_KIB) */
void mm_objects_idle_deep(struct NmbDevice *, unsigned ms, uint64_t pass_bytes, uint64_t resource_bytes);
uint64_t mm_objects_trims_deep(struct NmbDevice *);
/* MM_IDLE_HEAP (read at device open; this sets it for a test): the deep idle trim, mm_objects_trim (memory pressure)
 * and mm_objects_background also give the tiler heap back. mm_objects_background: what the driver does when an app or
 * an extension enters the background (both caches and the heap; 0 and nothing with the switch off); the times. */
void mm_objects_idle_heap(struct NmbDevice *, bool on);
uint64_t mm_objects_background(struct NmbDevice *);
uint64_t mm_objects_backgrounds(struct NmbDevice *);
/* the resource cache's size, and the idle trims' floors: the first keeps a close's worth of textures (P9; P8 kept
 * 8 MiB and a close after a few seconds' sit made 50 to 80 textures again), the deep one what P8's did */
#define MM_RES_CACHE_LIMIT_DEFAULT (48ull << 20)
#define MM_IDLE_KEEP_PASS_DEFAULT (16ull << 20)
#define MM_IDLE_KEEP_RES_DEFAULT (48ull << 20)
#define MM_IDLE_DEEP_MS_DEFAULT 60000u
#define MM_IDLE_DEEP_KEEP_PASS_DEFAULT (16ull << 20)
#define MM_IDLE_DEEP_KEEP_RES_DEFAULT (8ull << 20)
/* P3: trims so far: on idle, on memory pressure, and their bytes */
void mm_objects_trim_stats(struct NmbDevice *, uint64_t *idle, uint64_t *pressure, uint64_t *bytes);
/* P4: why imported memory went through the processors' caches (bytes so far, by reason), and the largest one buffer's
 * part of one segment's maintenance with its reason. Before the submit: a pass that could not name its ranges
 * (everything), a buffer that is not an IOSurface (plain), an IOSurface this process's CPU can reach (contents), one
 * under 1 MiB, one the CPU wrote since its last clean (a new import, replaceRegion). After the wait: everything, plain,
 * CPU-reachable, and an IOSurface's first MO_GPU_ONLY_AFTER writes. Mutually exclusive: the bytes sum to what the
 * driver asked the kernel side to maintain. */
enum mm_sync_why {
   MM_SYNC_BEFORE_ALL,
   MM_SYNC_BEFORE_PLAIN,
   MM_SYNC_BEFORE_EXPOSED,
   MM_SYNC_BEFORE_SMALL,
   MM_SYNC_BEFORE_DIRTY,
   MM_SYNC_AFTER_ALL,
   MM_SYNC_AFTER_PLAIN,
   MM_SYNC_AFTER_EXPOSED,
   MM_SYNC_AFTER_FIRST_WRITES,
   MM_SYNC_WHYS
};
extern const char *const mm_sync_why_names[MM_SYNC_WHYS];
void mm_objects_sync_why(struct NmbDevice *, uint64_t out[MM_SYNC_WHYS]);
/* P8: the largest bytes one buffer was maintained for in one sync since the last perf line, and the use that named
 * most of them (kind, slot, its bytes in the buffer as size, the use's own bytes as big) */
void mm_objects_sync_largest(struct NmbDevice *, uint64_t *bytes, struct mm_range *use, bool reset);
/* P10b: where a frame's time went. For each command buffer with passes, from mmd_command_buffer_new: to its commit
 * (the application's frame and the encoding), queued (to the submit thread), cache sync (the cleaning before its
 * submits), submits (the SUBMIT ioctls, to scheduled: StarbiteMali runs one chain at a time and a SUBMIT finishes the
 * chain before it, so this holds GPU time too), scheduled to done (scheduled handlers, the GPU, the completion thread's wake), new to
 * done, the gap since the last such commit, waitUntilScheduled on it; and the encoding thread's driver calls while it
 * was encoded: kernel buffers made, memory imported, pipelines compiled. p50/p95/max in ms, commit gaps in refreshes
 * (60 Hz), the three longest gaps whole. reset: start a new interval (the perf line does). mm_timing_mutation 1: the
 * scheduled time not taken (scheduled to done folded into submits). */
enum { MM_FT_ENCODE, MM_FT_QUEUED, MM_FT_SYNC, MM_FT_SUBMIT, MM_FT_GPU, MM_FT_TOTAL, MM_FT_INTERVAL, MM_FT_WAIT, MM_FT_CREATE,
       MM_FT_IMPORT, MM_FT_COMPILE, MM_FT_PHASES };
extern const char *const mm_ft_names[MM_FT_PHASES];
struct mm_frame_record {
   float ms[MM_FT_PHASES];
   uint16_t creates, imports, compiles, passes;
};
struct mm_frame_timing {
   unsigned n;
   float p50[MM_FT_PHASES], p95[MM_FT_PHASES], max[MM_FT_PHASES];
   unsigned vsyncs[4]; /* commit gaps: under half a refresh, 1, 2, 3 or more */
   unsigned passes_p50, passes_max;
   unsigned nslow;
   struct mm_frame_record slow[3];
};
void mm_objects_frame_timing(struct NmbDevice *, struct mm_frame_timing *out, bool reset);
extern unsigned mm_timing_mutation;
/* Tests only: 1 cleans what a texture reads of a plain import only the first time (P10's way, reverted: #570), the
 * twin of the missed-write tests (CPU writes the driver is not told of must be cleaned in the next frame) */
extern unsigned mm_tex_once_mutation;
/* Emits the driver's per-frame kernel call & sync summary line through mm_log (automatic every 10 s on phone). */
void mm_objects_perf_report(struct NmbDevice *);
/* The bytes nmb_library_new takes as the built-in library (mm_vs_pos_uv, mm_fs_textured, mm_fs_solid: M0's shaders,
 * written with nir_builder); any other bytes are a metallib or bare AIR (src/air.c). */
#define MM_BUILTIN_LIBRARY "mali-metal:builtin"

#ifdef __cplusplus
}
#endif
#endif
