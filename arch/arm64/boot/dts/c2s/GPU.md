# Metal on the Exynos 990's Mali-G77

Metal is encoded straight into the Mali's own jobs. There is no Vulkan layer in between. It draws all of Darwin 27's
interface, Liquid Glass included.

Measured on a Note20 Ultra at 120 Hz: opening Control Centre 116 to 122 frames a second; an unlock with application
switching about 100 on average, with gaps while programs start. Darwin draws at 832x1792 and the display controller
scales that to the panel.

## The chip

| | |
| --- | --- |
| GPU_ID | 0x9080, r0p1: Mali-G77, 11 shader cores, Valhall v9, job manager |
| Shader cores | mask 0x670077. **Not one run of bits**: per-core memory is sized by the highest core's number, not by how many there are |
| Interrupts | jobs 333, MMU 334, GPU 332 (SPI 0x12d, 0x12e, 0x12c), level |
| Clock | 156 to 800 MHz, set by `exynos_clock.c`: full speed while the interface moves, lower at rest and when hot |
| Memory | coherent with the cores' caches (`mali_coherent=0`: treated as if not) |

Errata of r0p1 that `mali.c` deals with (Arm's kbase r38p1 lists them):

| Erratum | What is done |
| --- | --- |
| TTRX_3485 | an empty picture is drawn on every core each time the cores get power, before any other job |
| TTRX_2968, TTRX_3162 | bit 29 of SHADER_CONFIG |
| TTRX_3076 | a bus fault is followed by a reset |
| TTRX_921 | the L2 is written out before the cores lose power |

## The pieces

| Piece | File |
| --- | --- |
| Power, reset, page tables, the two job slots, hangs, faults | `drivers/board/mali.c`, boot-arg `mali=1` |
| The service programs open, "HakiosMali" | `drivers/iokit/BoardMali.cpp` |
| Metal's objects and the encoder, in each program | [`graphics/mali/`](../../../../../graphics/mali/README.md) |
| Frames to the panel without a copy | `drivers/board/exynos_dpp.c`, `drivers/iokit/MiniIOMobileFramebuffer.cpp` |
| The model of the chip, and what is tried against it | `workbench/mali_driver_test.c` |

How it is kept fast:

- Each program has a GPU address space and a queue of its own. The window server's passes go first.
- The vertices of the next frame run beside the pixels of this one, and the next job is in the slot before the last ends.
- A pass that reads a surface another program still draws into begins when that is over. No thread waits for it.
- How far a program's passes have got is in a page it can read: no call to ask.
- The display scans the frame out where it was drawn. A third buffer is used when a frame is late (`fb_over=0`: not).
- Compiled shaders are kept on the phone. **The first start after `MM_CACHE_VERSION` changes builds them again**: about 780
  programs, some 70 slow seconds, once.
- After 100 ms with nothing to do the GPU loses its power (`mali_idle_ms`).

## When something is drawn wrong

`mali_job_ms=` is the time after which a job counts as hung. The Metal driver's own switches are
environment variables, and are taken from the boot arguments too: `MM_OFF=`, `MM_AFBC=0`, `MM_PASS_MERGE=0`,
`MM_SKIP_PIPELINES=NAME` leave something out, which is the quickest way to the pass at fault. `MM_JOURNAL=1` writes down what is asked for.

Known gaps: some of Core Image's kernels are refused (a sharpening filter of the camera's among them), and automatic heaps can be 16 KB short.
