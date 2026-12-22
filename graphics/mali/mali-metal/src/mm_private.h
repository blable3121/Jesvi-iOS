/* SPDX-License-Identifier: MIT */
/* mali-metal's objects as the encoder sees them. Built with -DPAN_ARCH=6 (Mesa's genxml for Bifrost v6, the Mali-G72)
 * or -DPAN_ARCH=9 (Valhall v9, the Mali-G77): one build drives one of them. */
#ifndef MM_PRIVATE_H
#define MM_PRIVATE_H

#include <pthread.h>

#include "mali_metal.h"
#include "zs.h"

#include "genxml/gen_macros.h"
#include "compiler/pan_compiler.h"
#include "lib/pan_image.h"
#include "lib/pan_jc.h"
#include "lib/pan_pool.h"
#include "lib/pan_desc.h"
#include "lib/pan_fb.h"
#include "lib/pan_blend.h"
#include "lib/pan_earlyzs.h"

#if PAN_ARCH != 6 && PAN_ARCH != 9
#error "mali-metal is built for Bifrost v6 (Mali-G72) and Valhall v9 (Mali-G77)"
#endif

#if PAN_ARCH >= 9
/* A shader on Valhall names what it reads by a table and an index in it (Mesa's resource handles). These are the
 * tables, as Gallium's panfrost numbers them; a draw gives each stage an array of RESOURCE records in this order. */
enum mm_table {
   MM_TABLE_UBO,
   MM_TABLE_ATTRIBUTE,        /* the vertex attributes, or a fragment function's far varyings */
   MM_TABLE_ATTRIBUTE_BUFFER, /* the vertex buffers */
   MM_TABLE_SAMPLER,
   MM_TABLE_TEXTURE,
   MM_TABLE_IMAGE, /* textures a kernel writes */
   MM_TABLES,
};
#endif

/* A bump allocator over GPU buffers, the pool Mesa's pan_pool_alloc_* draw from. Device-lifetime objects (packed
 * pipeline state, texture descriptors, shader code) and per-pass transient descriptors each have one. */
/* N11: the buffers of finished passes, kept for the next ones, so a steady frame makes no kernel buffer (N10.2 on the
 * phone: 1807 creates of 366 us each per 10 s, every pass creating and closing its 64 KiB descriptor buffers). A
 * buffer comes back only from a command buffer that completed cleanly (a faulted or timed-out job may still write
 * it); the cache keeps at most `limit` bytes, the oldest given back to the kernel first. */
struct mm_bo_cache {
   pthread_mutex_t lock;
   struct mm_gpu *gpu;
   struct mm_bo *bos; /* oldest first */
   unsigned n, cap;
   uint64_t bytes, limit;
   uint64_t creates, reuses, trims; /* kernel buffers made for passes, taken from the cache, given back over the limit */
   /* P3: the buffers live passes own, by GPU address (open addressing, 0 empty): a buffer handed to a second pass, or
    * put in the cache twice, is refused and counted instead (the 22-minute fault of N12.1 looked like two passes
    * writing one buffer) */
   uint64_t *owned;
   unsigned owned_cap, owned_n;
   uint64_t double_owned, double_put;
};

struct mm_pool {
   struct pan_pool base;
   struct mm_gpu *gpu;
   struct mm_bo_cache *cache; /* a pass's pool: its buffers come from and go back to the device's cache */
   bool recycle;              /* set when the GPU is known done with the pool's buffers */
   bool exec;
   const char *name;
   struct mm_bo *bos; /* grown as needed: a long-lived process makes pipelines and textures for as long as it runs */
   unsigned nr_bos, cap_bos;
   bool locked;          /* a device's pools: pipelines and textures are made on any thread (backboardd: two) */
   pthread_mutex_t lock; /* held by mm_pool_alloc when locked */
   uint64_t used; /* in bos[nr_bos - 1] */
   uint64_t total;
   /* P6: bos[nr_bos - 1] reads zero below this (a buffer from the cache is zeroed as it is handed out, not whole) */
   uint64_t zeroed_to;
   uint64_t zeroed; /* bytes zeroed, every buffer's */
};

void mm_pool_init(struct mm_pool *pool, struct mm_gpu *gpu, size_t slab, bool exec, const char *name);
void mm_pool_init_locked(struct mm_pool *pool, struct mm_gpu *gpu, size_t slab, bool exec, const char *name);
/* The GPU address of a copy of `size` bytes of shader code in the device's code pool, one copy a binary; 0 with
 * mm_set_error on failure. */
uint64_t mm_code_upload(struct mm_device *dev, const void *data, uint32_t size);
void mm_pool_finish(struct mm_pool *pool);

/* A colour load's pre-frame shader (src/frame.c): Mesa's pan_get_fb_shader for one key, compiled once a device. */
struct mm_frame_shader {
   struct pan_fb_shader_key key;
   struct pan_shader_info info;
   uint64_t code;
   uint32_t code_size;
#if PAN_ARCH >= 9
   uint64_t program; /* its SHADER_PROGRAM */
#endif
};

/* Blend shaders made, by key (pan_blend_shader_key), each device's: an attachment Bifrost v6 cannot blend in fixed
 * function (a float target, MIN/MAX, a blend colour) */
struct mm_blend_shader {
   struct pan_blend_shader_key key;
   uint64_t code;
};

struct mm_device {
   struct mm_gpu *gpu;
   const struct pan_model *model;
   unsigned tiler_max_levels;
   bool glsl_types; /* holds a reference on Mesa's GLSL type cache */
   /* The tiler heap and the sample positions, under heap_lock: made at device open, or with MM_LAZY_HEAP=1 by the
    * first render pass (mm_device_heap_ensure), so a device that never draws holds neither. */
   struct mm_bo tiler_heap;
   struct mm_bo sample_positions;
   pthread_mutex_t heap_lock;
   unsigned heap_makes; /* times the pair was made */
   bool heap_lazy;      /* MM_LAZY_HEAP as this device read it */
   /* The render passes alive that name the heap (it is given back only at none), the times it was given back, and a
    * give-back asked for while a pass was alive: the last pass's end does it, unless another pass began. */
   unsigned heap_users, heap_releases;
   bool heap_release_wanted;
   /* How far the GPU's tiler went into the heap, read from each completed pass's heap descriptor: the most of any
    * pass, the last pass's, and the passes read (METAL-MEMORY.md: what a smaller first heap would have to hold) */
   uint64_t heap_high, heap_last;
   uint64_t heap_measured;
   struct mm_pool state; /* pipelines, textures, samplers: packed once */
   struct mm_pool code;  /* shader binaries: executable, never across a 16 MB line */
   struct mm_bo_cache bo_cache; /* passes' descriptor buffers, recycled (N11) */
#if PAN_ARCH >= 9
   /* 16 zero bytes (a vertex attribute without a buffer reads them), and 32 bytes on the sampler a texel fetch names;
    * made with the device's first function (src/valhall.c), 0 before */
   uint64_t constants;
#endif
   char cache[512];      /* <the frontend's cache>/mali-metal, or empty: compiled AIR shaders (src/air.c) */
   unsigned cache_hits, cache_stores, air_compiles;
   unsigned cache_upgrades; /* P7: entries compiled again for their constant buffers' extents (mm_ubo_ext) */
   /* The device's tables of shaders, made on whichever thread first needs one (pipelines are made on several threads,
    * passes encoded on others): under tables_lock. Each grows as needed. */
   struct mm_draw_stats draw_stats; /* P5: every ended pass's (mm_device_draw_stats), added atomically */
   bool locks; /* tables_lock and code_lock made */
   pthread_mutex_t tables_lock;
   struct mm_frame_shader **frame_shaders; /* MTLLoadActionLoad's shaders, by key (src/frame.c) */
   unsigned frame_shader_count, frame_shader_cap;
   struct mm_blend_shader *blend_shaders;
   unsigned blend_shader_count, blend_shader_cap, blend_shaders_compiled;
   /* Shader code, one copy a binary (mm_code_upload): pipelines share their functions' binaries (Core Animation's
    * vertex functions, the cache's hits), so the code a device keeps grows with its distinct binaries. */
   pthread_mutex_t code_lock;
   /* P3: texture payloads (surface descriptors in the state pool) of destroyed images, for the next image of the
    * same size: the state pool grew by every texture ever made (code_lock) */
   struct mm_payload_free {
      uint64_t gpu;
      void *cpu;
      uint32_t size, align;
   } *payload_free;
   unsigned nr_payload_free, cap_payload_free;
   uint64_t payload_reuses;
   struct hash_table_u64 *codes;
   uint64_t code_bytes, code_bytes_shared;
};

/* Words of driver-reserved FAU (push uniforms) at the start of every vertex shader: viewport scale (0..2) and
 * offset (4..6), as PanVK's graphics sysvals, and in word 3 the raw vertex offset (PanVK's vs.raw_vertex_offset: the
 * vertex job's offset_start, which pan_nir_lower_vertex_id adds to the hardware's vertex id for [[vertex_id]]), in
 * word 7 the base instance (PanVK's vs.base_instance; 0 while instanced draws refuse). */
#define MM_VS_FAU_WORDS 8
/* Every fragment function's FAU words 0-3: the blend colour (setBlendColor:), which a blend shader reads, as PanVK
 * reserves them in every fragment shader. */
#define MM_FS_FAU_WORDS 4

struct mm_shader {
   struct pan_shader_info info;
   uint64_t code;      /* GPU address of the binary */
   uint32_t code_size;
   int const_ubo;        /* the uniform buffer holding the function's constant data, -1: none */
   uint32_t const_size;
   uint64_t const_data;  /* GPU address of it */
   int table_ubo;           /* render functions: the driver's table's uniform buffer (MM_KT_BUFFERS), -1: none */
   uint32_t device_buffers; /* bit n: Metal buffer n is read or written as `device` memory, through the table */
   uint32_t texture_sizes;  /* bit n: texture n's size or level count is queried, through the table */
   /* P5: bytes the function can read of constant buffer n (air.buffer_size), 0: not known. A copy of a constant
    * buffer (setBytes:, an offset off 16 bytes) is cut to it (mm_ubo_copy). */
   uint32_t ubo_read[MM_MAX_BUFFERS];
   /* P8 (vertex functions): device buffer n, for bit n of dev_known, is reached at offsets dev_k x vertex_id + c,
    * dev_k in [dev_kmin, dev_kmax], c from dev_cmin to dev_end (the furthest byte); the rest is synced whole */
   uint32_t dev_known;
   uint32_t dev_kmin[MM_MAX_BUFFERS], dev_kmax[MM_MAX_BUFFERS], dev_cmin[MM_MAX_BUFFERS], dev_end[MM_MAX_BUFFERS];
#if PAN_ARCH >= 9
   uint64_t program; /* its SHADER_PROGRAM records, in the device's state pool: one, a vertex function's three */
#else
   struct mali_renderer_state_packed rsd; /* VS: the whole RSD; FS: the shader's part, merged with pipeline state */
#endif
};

struct mm_pipeline {
   struct mm_device *dev;
   char label[112]; /* its functions, "vertex / fragment" (mm_pass_hang_report) */
   struct mm_shader vs, fs;
   enum pipe_format rt_formats[MM_MAX_COLORS]; /* PIPE_FORMAT_NONE: no attachment */
   unsigned rt_count;                            /* the last attachment + 1 */
   struct mm_blend_state blend[MM_MAX_COLORS];
   struct pan_varying_layout vs_layout;
   /* Packed once: the VS RSD, the FS RSD + BLEND, the varying ATTRIBUTE records (VS then FS). */
#if PAN_ARCH >= 9
   uint64_t blends;                /* rt_count BLENDs */
   uint64_t zs_none;               /* the DEPTH_STENCIL of a pass with neither attachment */
   uint64_t attributes;            /* the vertex function's ATTRIBUTEs, complete: the buffers' addresses are apart */
   uint64_t far_varyings;          /* the fragment function's ATTRIBUTEs of varyings LD_VAR_BUF cannot reach, 0: none */
   uint32_t nr_attributes;
   struct pan_earlyzs_lut earlyzs;
   uint8_t rt_mask;                /* targets the function writes that exist */
   bool fs_required;               /* false: nothing of the fragment function is visible, the draw goes without it */
   bool can_kill, overdraw_alpha0, overdraw_alpha1, has_blend_shader;
#else
   uint64_t vs_rsd, fs_rsd, varyings;
#endif
   uint64_t blend_shader[MM_MAX_COLORS]; /* an attachment's blend shader (BLEND_MODE_SHADER), 0: none */
   uint32_t vs_varying_count, fs_varying_count;
   unsigned present;        /* PAN_VARY_* buffers the draw provides */
   uint32_t general_stride; /* bytes per vertex in the general varying buffer */
   /* Vertex attributes (Metal's vertex descriptor): ATTRIBUTE records per draw, as a buffer's address is only known
    * then and Bifrost wants the record's offset to carry the address's misalignment below 64 bytes. */
   struct mm_vertex_attribute attrs[8];
   uint32_t attribute_count;
   uint32_t attribute_buffer_count;
   uint32_t buffer_stride[4];
   unsigned sample_count; /* MM_MSAA: 1 or 4 */
   bool alpha_to_coverage; /* render target 0's alpha masks the samples covered (Metal's alphaToCoverageEnabled) */
   /* MM_DEPTH: the depth and the stencil attachment's formats (NONE: none) the pipeline draws with */
   enum pipe_format z_format, s_format;
#if PAN_ARCH < 9
   const void *fs_rsd_cpu; /* fs_rsd's bytes: the RENDERER_STATE and rt_count BLENDs */
#endif
};

struct mm_image {
   struct mm_device *dev;
   struct pan_image image;
   struct pan_image_plane plane;
   struct pan_image_view view;
   struct mali_texture_packed texture; /* packed once; a draw copies it into its texture table */
   bool memoryless;                    /* no memory: a target that lives in the tile buffer only */
   uint64_t payload;                   /* the surface descriptors it points at, in the device's state pool */
   void *payload_cpu;
   uint32_t payload_size, payload_align;
};

struct mm_sampler {
   struct mali_sampler_packed packed;
};

/* N10: experiment switches (mtl2-env lines; src/encoder.c mm_switches_init) */
struct mm_switches {
   char skip_pipelines[256]; /* MM_SKIP_PIPELINES: draws whose functions' names contain one of these (comma list) */
   uint32_t draw_limit, pass_limit; /* MM_DRAW_LIMIT (a pass's first N draws), MM_PASS_LIMIT (a command buffer's) */
   unsigned skip_instanced, skip_indexed, skip_blend_shaders, skip_textured, no_tiler;
   uint64_t tiler_heap_bytes, log_max_bytes;
   unsigned hang_reports; /* MM_HANG_REPORTS: how many unfinished passes a process reports (1) */
   unsigned lazy_heap;    /* MM_LAZY_HEAP=1: the tiler heap and the sample positions at the first render pass */
   unsigned idle_heap;    /* MM_IDLE_HEAP=1: the tiler heap given back at deep idle, memory pressure and the background */
   unsigned depth;        /* MM_DEPTH: depth and stencil attachments (0: a pass or a pipeline with one refuses) */
   unsigned msaa;         /* MM_MSAA: 4 samples a pixel, resolved at the store (0: refused) */
   unsigned visible;      /* MM_VISIBLE: visible functions held, kernels that write textures (0: both refused) */
   bool any;
};
extern struct mm_switches mm_sw;

struct mm_pass {
   struct mm_device *dev;
   struct mm_pool pool; /* descriptors for this pass only */
   struct pan_fb_layout layout;
   struct pan_fb_load load;
   struct pan_fb_store store;
   struct pan_tls_info tls_info;
   struct pan_tiler_context tiler_ctx;
   struct pan_jc vtc_jc;
   struct pan_ptr tls, tiler_heap_desc, tiler_ctx_desc, fbd, frag_job;
   bool holds_heap; /* counted in the device's heap_users until the pass is destroyed */
   uint64_t heap_at, heap_bytes; /* the part of the heap its tiler uses, by GPU address (mm_pass_heap_take) */
   uint64_t heap_need;           /* the most its draws can put there */
   uint32_t draws;
   uint32_t skipped; /* draws an experiment left out (mm_sw) */
   uint32_t rt_written_mask; /* bit rt: at least one draw writes attachment rt with non-zero color mask */
   uint32_t rt_read_mask;    /* bit rt: at least one draw blends or framebuffer-fetches attachment rt */
   uint32_t max_tls; /* the most scratch a thread of the pass's draws spills, bytes (0: none) */
   uint64_t scratch; /* its scratch memory, sized at the end of the pass (0: none) */
   uint32_t jobs;
   bool ended;
   bool compute;        /* mm_compute_begin: dispatches, no targets */
   uint32_t dispatches; /* and their reports (mm_pass_dispatch_report): the first ones */
   struct mm_dispatch_report dbg_dispatch[8];
   uint32_t hierarchy_mask;
   const struct mm_image *load_images[PAN_MAX_RTS]; /* MTLLoadActionLoad: the images the frame shader reads */
   struct mm_range *uses;                            /* what the pass reads and writes (mm_pass_uses): grown */
   unsigned nr_uses, cap_uses;
   bool uses_all;                                    /* out of memory for uses: every imported buffer is synced */
   bool uses_dirty;                                  /* unsorted/unmerged uses appended in O(1); coalesced in end/uses */
   uint64_t zero_ubo_gpu;                            /* shared 16 zero bytes for unused UBO slots in this pass */
   struct mm_draw_stats stats;                       /* P5: what its draws copied and read (mm_pass_draw_stats) */
   uint64_t frame_shader_code;                       /* the pre-frame shader the pass used, 0: none */
   /* MM_DEPTH: the depth and stencil attachments (NULL: none), their load and store as begun, the Z/S pre-frame
    * shader the pass used, and the last draw's RENDERER_STATE with its depth/stencil state: a draw of the same
    * pipeline and state takes it again (zs_states counts the ones made) */
   const struct mm_image *z_image, *s_image;
   uint8_t z_load, z_store, s_load, s_store;
   uint64_t zs_frame_shader_code;
   const struct mm_pipeline *zs_last_pipeline;
   struct mm_draw_zs zs_last;
   uint64_t zs_last_rsd; /* v9: its DEPTH_STENCIL */
   uint32_t zs_states;
   struct mm_job_expect *expect;                     /* P3: every job's header as the encoder left it (mm_pass_record_jobs) */
   unsigned nr_expect;
   /* N1d, --verbose: the first draws' position buffers (filled with 0xee before the GPU writes them), for the dump */
   uint64_t dbg_positions[4];
   uint32_t dbg_counts[4];
   uint64_t dbg_vertex_job[4], dbg_tiler_job[4]; /* N1e: the draws' jobs, for mm_pass_dump */
   unsigned dbg_draws;
   /* N10: every draw's jobs and counts, for mm_pass_hang_report (a few dozen bytes a draw) */
   struct mm_draw_note {
      uint64_t vertex_job, tiler_job;
      const struct mm_pipeline *pipeline;
      uint32_t first, range, instances, padded, count, index_size, primitive, textures;
   } *notes;
   unsigned nr_notes, cap_notes;
   /* Pass merging (MM_PASS_MERGE, mm_pass_continue): the pass as it was begun -- each attachment's memory, level and
    * format, its load action, and the load and store before mm_pass_end's hygiene -- so an ended pass can take the
    * draws of a later encoder on the same attachments; the stats already folded into the device's; encoders merged. */
   uint64_t target_base[PAN_MAX_RTS];
   uint32_t target_level[PAN_MAX_RTS], target_format[PAN_MAX_RTS];
   uint8_t target_load[PAN_MAX_RTS], target_store[PAN_MAX_RTS];
   uint32_t target_memoryless; /* bit rt: attachment rt is memoryless (the tile buffer only) */
   struct pan_fb_load load0;
   struct pan_fb_store store0;
   const struct mm_image *load_images0[PAN_MAX_RTS];
   struct mm_draw_stats folded;
   uint32_t continued;
};

/* A kernel (mm_kernel_new). The driver's table, one more uniform buffer past the function's own, holds what Metal
 * gives a kernel at dispatch time: the threadgroup size at byte 0 and the grid in threadgroups at byte 16 (three words
 * each), then from byte 32, 16 bytes a Metal buffer index, the address and the length of a `device` buffer. */
#define MM_KT_GROUP_SIZE 0
#define MM_KT_GROUPS 16
#define MM_KT_BUFFERS 32
/* then, 16 bytes a texture slot, what a texture size query reads (as PanVK's v6 load_tex_size reads the TEXTURE
 * descriptor's fields, and Gallium's v6 PAN_SYSVAL_TEXTURE_SIZE): the bound texture's width, height, depth or layer
 * count, and level count (mm_texture_size_entry) */
#define MM_KT_TEXTURES (MM_KT_BUFFERS + 16 * MM_MAX_BUFFERS)
/* then a word: bit n, texture n is an sRGB texture a kernel writes or reads as an attribute image, bound as its linear
 * twin; the kernel encodes what it writes to it and decodes what it reads (mm_lower_srgb_images) */
#define MM_KT_SRGB (MM_KT_TEXTURES + 16 * MM_MAX_TEXTURES)
#define MM_KT_BYTES (MM_KT_SRGB + 16)
struct mm_kernel {
   struct mm_device *dev;
   struct mm_shader cs;
#if PAN_ARCH < 9
   uint64_t rsd;             /* its RENDERER_STATE, in the device's state pool */
#endif
   int table_ubo;            /* the driver's table's uniform buffer */
   uint32_t device_buffers;  /* bit n: Metal buffer n is read or written as `device` memory */
   uint32_t texture_sizes;   /* bit n: texture n's size or level count is queried (MM_KT_TEXTURES) */
   uint32_t static_wls;      /* bytes of the kernel's own threadgroup arrays */
   bool tg_arg;              /* a [[threadgroup(0)]] argument, at tg_arg_base */
   uint32_t tg_arg_base;
};
struct nir_shader;
struct pan_varying_layout;
bool mm_air_lower_position(struct nir_shader *nir); /* [[position]] at the pixel's centre (air.c) */
bool mm_air_lower_clip_distance(struct nir_shader *nir, const struct pan_varying_layout *vs_layout); /* air.c */
bool mm_compile_air_kernel(struct mm_device *dev, const struct mm_air_function *fn, struct mm_kernel *out);
/* src/air.c: a kernel's writes and reads of a texture n (a constant index) encoded to and decoded from sRGB when bit n
 * of the driver table's word MM_KT_SRGB is set; TABLE the table's uniform buffer. True when it changed the shader. */
struct nir_shader;
bool mm_lower_srgb_images(struct nir_shader *nir, int table);
extern unsigned mm_srgb_mutation;
extern unsigned mm_swizzle_mutation; /* tests: 1 drops a texture's swizzle (the frontend before it had one) */

/* src/frame.c: the pre-frame DRAW for the pass's colour loads (none: dcd_pointer 0) */
bool mm_pass_frame_shaders(struct mm_pass *pass, struct pan_fb_frame_shaders *out);
/* src/shaders.c */
struct nir_shader;
/* A built-in function's NIR compiled as mm_compile_builtin's are (src/shaders.c); the NIR is freed */
bool mm_compile_nir(struct mm_device *dev, struct nir_shader *nir, const struct pan_varying_layout *vs_layout,
                    struct pan_varying_layout *vs_layout_out, struct mm_shader *out);
bool mm_compile_builtin(struct mm_device *dev, enum mm_builtin_shader which, const struct pan_varying_layout *vs_layout,
                        struct pan_varying_layout *vs_layout_out, const float solid[4], struct mm_shader *out);
/* src/air.c: a vertex function (vs_fn: its fragment function, or NULL -- what it reads without perspective), or a
 * fragment function against its vertex function's layout and names */
bool mm_compile_air(struct mm_device *dev, const struct mm_air_function *fn, const struct mm_air_function *vs_fn,
                    const struct pan_varying_layout *vs_layout, struct pan_varying_layout *vs_layout_out,
                    const enum pipe_format *rt_formats, struct mm_shader *out);
/* the same, with the stage's linked functions (MM_VISIBLE): the visible functions its AIR calls by name */
bool mm_compile_air_linked(struct mm_device *dev, const struct mm_air_function *fn, const struct mm_air_function *vs_fn,
                           const struct pan_varying_layout *vs_layout, struct pan_varying_layout *vs_layout_out,
                           const enum pipe_format *rt_formats, const struct mm_air_function *const *linked,
                           unsigned num_linked, struct mm_shader *out);
enum pipe_format mm_pipe_format(uint64_t mtl_format);
/* mm_pipe_format's formats and the 2D ASTC ones (LDR, sRGB, HDR): what a sampled image takes; never a target */
enum pipe_format mm_texture_pipe_format(uint64_t mtl_format);
/* MM_DEPTH on: Z16_UNORM, Z32_FLOAT or S8_UINT for Depth16Unorm, Depth32Float, Stencil8; NONE otherwise or off */
enum pipe_format mm_zs_pipe_format(uint64_t mtl_format);
/* src/encoder.c: a bound texture's driver-table entry (MM_KT_TEXTURES): width, height, depth or layers, levels */
void mm_texture_size_entry(const struct mm_image *img, uint32_t out[4]);
enum pipe_format mm_vertex_pipe_format(uint32_t mtl_vertex_format);

/* ---- what the encoder's shared half and a chip's own half ask of each other ---------------------------------- */

/* A draw as mm_pass_draw worked it out, for the chip's own records (mm_draw_jobs). Index 0: the vertex function's,
 * 1: the fragment function's. Tables are GPU addresses in the pass, 0: none. */
struct mm_draw_state {
   const struct mm_draw *d;
   const struct mm_pipeline *p;
   enum mali_draw_mode mode;
   uint32_t first, range; /* the vertices shaded */
   uint32_t instances;
   uint64_t textures[2], samplers[2], ubos[2], push[2];
   uint32_t minx, miny, maxx, maxy; /* the scissor: maxima inclusive */
   float minz, maxz;
};
/* Adds the draw's jobs to the pass's chain (src/encoder.c for v6, src/valhall.c for v9) */
extern bool mm_relaxed_draws;

/* The GPU's shortcuts, each to be turned off (MM_OFF=the sum; with MM_LIVE=1 asked of the kernel at every pass, sysctl
 * kern.hakios.mali_off, so a fault on a screen is told from another without a new start) */
enum {
   MM_OFF_KILL = 1,        /* a draw that hides stops the pixels under it (forward pixel kill) */
   MM_OFF_KILLED = 2,      /* a draw's pixels may be stopped so */
   MM_OFF_ALPHA0 = 4,      /* a pixel of alpha 0 is dropped */
   MM_OFF_ALPHA1 = 8,      /* a pixel of alpha 1 hides */
   MM_OFF_RELAXED = 16,    /* a draw's vertices start beside the last draw's */
   MM_OFF_LOAD_KILL = 32,  /* forward pixel kill of the load of a target */
   MM_OFF_LOAD_CLEAN = 64, /* a tile only loaded is not written back */
   MM_OFF_LOAD_SOME = 128, /* a target is loaded only where a draw touches it */
   MM_OFF_BESIDE = 256,    /* passes beside each other */
   MM_OFF_HALVES = 512,    /* two passes share the tiler's heap */
};
extern unsigned mm_off;
void mm_off_ask(void);
bool mm_draw_jobs(struct mm_pass *pass, const struct mm_draw_state *s);
/* The chip's packed state of a compiled function (sh->rsd or sh->program), and a pipeline's */
bool mm_shader_state(struct mm_device *dev, struct mm_shader *sh);
bool mm_pipeline_state(struct mm_pipeline *p);
/* The draw's jobs noted for the hang report */
void mm_pass_note_draw(struct mm_pass *pass, const struct mm_draw_state *s, uint64_t vertex_job, uint64_t tiler_job,
                       uint32_t padded, uint32_t jobs);
/* A constant buffer's record in a stage's table */
#if PAN_ARCH >= 9
#define MM_UBO_RECORD BUFFER
#define MM_DESCRIPTOR_SIZE 32 /* of every kind of record a table holds */
#else
#define MM_UBO_RECORD UNIFORM_BUFFER
#endif
void mm_pack_ubo(void *table, unsigned index, uint64_t gpu, uint32_t size);
/* True when the pipeline's draws hide what is under them whole (forward pixel kill) */
bool mm_pipeline_hides(const struct mm_pipeline *p);

/* A kernel's dispatch as mm_pass_dispatch worked it out */
struct mm_dispatch_state {
   const struct mm_kernel *k;
   const uint32_t *groups, *group_size;
   uint64_t textures, samplers, ubos, push, thread_storage;
   uint64_t images, image_buffers; /* v6: ATTRIBUTEs and their buffers; v9: TEXTUREs, no buffers */
   uint32_t image_count;
};
bool mm_dispatch_job(struct mm_pass *pass, const struct mm_dispatch_state *s, struct pan_ptr *job);

#if PAN_ARCH >= 9
struct nir_shader;
/* A shader's table and index of everything it reads (between pan_preprocess_nir and pan_postprocess_nir) */
bool mm_lower_res_indices(struct nir_shader *nir);
/* One SHADER_PROGRAM of a fragment function or a kernel */
void mm_pack_program(void *out, const struct pan_shader_info *info, uint64_t code);
/* A stage's array of RESOURCE records with what SHADER_ENVIRONMENT wants in its low bits; 0: out of memory */
struct mm_table_ref {
   uint64_t gpu;
   uint32_t count;
};
uint64_t mm_resources(struct mm_pass *pass, const struct mm_table_ref t[MM_TABLES]);
#endif

#endif
