# Metal on the Note20's Mali-G77

The goal is Metal encoded straight into the Mali's own jobs, without a Vulkan layer in between, fast enough for iOS 27's
Liquid Glass.

**Where it stands.** The kernel's half is written and has run against a model of the chip, on a PC only. The encoder for
this GPU's generation is not written. Nothing of this has run on the phone.

## The chip, as it says itself

| | |
| --- | --- |
| GPU_ID | 0x9080, r0p1: Mali-G77, 11 shader cores, Valhall v9, job manager |
| Shader cores | mask 0x670077. **Not one run of bits**: per-core memory is sized by the highest core's number, not by how many there are |
| Interrupts | jobs 333, MMU 334, GPU 332 (SPI 0x12d, 0x12e, 0x12c), level |
| Clock | 156 to 800 MHz. The driver leaves it as the firmware set it, and says it at start, until there is a governor |

Voltages Android gives it, for that governor: 800 MHz 712.5 mV, 702 681.25, 572 650, 455 612.5, 377 587.5, 260 550,
156 512.5.

Errata of r0p1 that the kernel has to deal with (Arm's kbase r38p1 lists them), all in `mali.c`:

| Erratum | What is done |
| --- | --- |
| TTRX_3485 | an empty picture is drawn on every core each time the cores get power, before any other job. The iOS 16.5 port did not do this |
| TTRX_2968, TTRX_3162 | bit 29 of SHADER_CONFIG |
| TTRX_3076 | a bus fault is followed by a reset |
| TTRX_921 | the L2 is written out before the cores lose power |

## The kernel's half

| Piece | File |
| --- | --- |
| Power, reset, page tables, the two job slots, hangs, faults | `drivers/board/mali.c`, boot-arg `mali=1` |
| The service programs open, "HakiosMali" | `drivers/iokit/BoardMali.cpp` |
| What a program asks of it | `include/board/mali.h` |
| The model of the chip, and what is tried against it | `workbench/mali_driver_test.c` |

What was chosen with frame times in mind:

- Each program has a GPU address space and a queue of its own. The window server's passes go first.
- The vertices of the next frame run beside the pixels of this one. The next job is in the slot before the last ends, so
  the GPU does not wait for a processor between two.
- A pass that reads a surface another program is still drawing into begins when that is over, without anybody's thread
  waiting for it.
- How far a program's passes have got is in a page it can read: no call to ask.
- Programs clean their own memory out of the cache (`DC CIVAC` works for them here): no call for that either.
- After 100 ms with nothing to do the GPU loses its power (`mali_idle_ms`).

Known gaps: the clock does not change with the load or the heat. Surfaces reach the panel by a copy, as the display's
controller has no driver yet: about 17.8 MB a frame at 1440x3088.

## The Metal half: Scion's mali-metal, from v6 to v9

`mali-metal` (MIT; its `LICENSE` and `NOTICE` go with any code taken from it) drives a Mali-G72, Bifrost v6. Its objects
(9,017 lines), its Metal shader front end (1,788) and most of its encoder (5,208) do not depend on the generation. It
refuses any GPU but v6. The chip's structures are packed at some 40 places, all in `encoder.c` but one in `shaders.c`.

PanVK, Mesa's Vulkan driver, is built for v6, v7 and v10 on, **not v9**. So the model to follow is Gallium's `pan_jm.c`
(Mesa 26.2.6), which has v9's job path.

| In `encoder.c` | v6 | v9 |
| --- | --- | --- |
| `mm_device_new` | refuses all but arch 6 | takes arch 9; built with `PAN_ARCH=9` |
| `mm_pass_draw`: the jobs | a vertex job, then a tiler job that depends on it | one malloc vertex job: primitive, instance count, allocation, tiler, scissor, indices, draw, position and varying shaders |
| `mm_pass_draw`: varyings | buffers the driver sizes and gives | the GPU takes them from the tiler heap: `mm_varying_buffer` goes, and the heap needs more than 16 MB or measuring |
| `mm_link_varyings`, `mm_emit_varying` | attribute records for each varying | gone; only the size of a vertex's varyings is given (`ALLOCATION`) |
| `mm_fs_rsd`, `mm_pack_fs_state` | renderer state: shader, depth, stencil and blend in one | a shader program, a depth/stencil and blend descriptors, each its own; the rest moves into the draw's flags |
| the vertex shader's state (`shaders.c`) | renderer state | shader programs, one for positions and one for varyings |
| textures, samplers, constant buffers, attributes | a pointer to each kind of table | one resource table that points at tables of 32-byte descriptors |
| `mm_pass_draw`: viewport | a viewport descriptor | a scissor in the job, depth limits in the draw |
| `mm_pass_dispatch` | compute job with invocation, parameters and draw | compute payload with a shader environment; images are texture and buffer descriptors, not attribute pairs |
| push constants | `push_uniforms` | the same words as FAU, counted in 64 bits |
| shaders (`mm_pipeline_new`, `mm_blend_shader`) | Bifrost code | the same calls with this GPU's ID give Valhall code; resource numbers must be turned into table and index first, as Gallium does |
| framebuffer, tiler context, thread storage | Mesa's `GENX()` helpers | the same helpers, built for v9 |
| tests | every chain decoded by Mesa's `pandecode` | the same, told this GPU's ID |

`drm_gpu.c` (628 lines, Panfrost's requests of Linux) is replaced by a small file that speaks to HakiosMali:

| `struct mm_gpu_ops` | HakiosMali |
| --- | --- |
| `bo_new` | `HAKIOS_MALI_BUFFER`, new; shaders with `HAKIOS_MALI_CODE` |
| `bo_import` | `HAKIOS_MALI_BUFFER`, its own memory, or an IOSurface by its ID |
| `bo_free` | `HAKIOS_MALI_FREE`; may be called while the GPU still uses it |
| `submit` | `HAKIOS_MALI_GIVE`: both chains in one call, with the surfaces it reads and draws into |
| `wait` | the page of its own first, then `HAKIOS_MALI_WAIT` |
| `sync` | `DC CIVAC` in the program |

## Order

1. ~~The kernel's driver and service, against a model.~~ Written.
2. The encoder built for v9, on a PC: a clear, a triangle and a textured draw, decoded by `pandecode` without a complaint.
3. On the phone: the driver's own two jobs at start (`mali=1`), then a test program that draws the same three pictures,
   each compared with the CPU's.
4. Blending, compute and attachment loads: what Liquid Glass's blurs use. Then `backboardd`.
5. The clock's governor and the display controller's own scan-out, then frame times. No figure is promised before step 3.
