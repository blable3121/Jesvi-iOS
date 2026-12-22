# Metal on the Note20's Mali-G77: the plan

**A plan: nothing here is built yet.** The goal is Metal encoded straight into the Mali's own jobs, without a Vulkan
layer in between, fast enough for iOS 27's Liquid Glass.

## What exists

| Piece | Where | Fit for the G77 (Valhall v9, job manager) |
| --- | --- | --- |
| Kernel driver: power, clocks, MMU, job slots | `redwood_mali.c`, branch `c2s-port` | ran on this phone under iOS 16.5; to be moved to this kernel |
| Metal objects, about 9,000 lines | Scion `mali-metal/src/objects.c` | calls the encoder, packs little itself: expected to stay |
| Metal shader (AIR) to NIR | Scion `mali-metal/src/air.c` | the front end, before the GPU's generation matters |
| Encoder, about 5,200 lines | Scion `mali-metal/src/encoder.c` | Bifrost v6 only; refuses any other GPU: the real work |
| Shader compiler | Mesa 26.2.6 `src/panfrost` | knows the generation as the G57, which our port uses for the G77 |
| Reference for the encoder | Mesa 26.2.6 `src/gallium/drivers/panfrost/pan_jm.c` | has v9's job path |

PanVK, Mesa's Vulkan driver, builds v6, v7 and v10 on, **not v9**. So the way through Vulkan is closed on this phone
and the encoder follows Gallium.

## What changes from v6 to v9 in the encoder

- a draw is one *malloc vertex* job, not a vertex job and a tiler job
- shaders are described by *shader program* descriptors, not renderer state
- textures, samplers and buffers are reached through resource tables; attribute images go
- the tiler context and framebuffer descriptors are packed by the same `GENX()` helpers, built with `PAN_ARCH=9`

## Order

1. Kernel driver in this tree; its self test (a WRITE_VALUE job) passes on the phone.
2. The encoder built for v9 beside v6; every job chain decoded by Mesa's `pandecode` on the build machine.
3. On the phone, from a test program: clear, triangle, textured draw, each compared with the CPU's picture.
4. Blending, compute, attachment loads: what Liquid Glass's blurs use. Then `backboardd`.
5. Speed: frame times measured, then tuned. No figure is promised before step 3.

## Licences

Before Scion's code is copied here, its `mali-metal/LICENSE` and `NOTICE` are read and kept with it.
