# mali-metal

> **In this repository** the driver has been taken on from here to the Mali-G77 (Valhall v9) and is what draws Darwin 27 on a
> Galaxy Note20 Ultra: see [GPU.md](../../../arch/arm64/boot/dts/c2s/GPU.md) and [exynos990.md](../../../Documentation/exynos990.md).
> What follows is Scion's own text from commit 6e866c8, for the Mali-G72 it began on. Its milestones, "off by default" and its
> links to `docs/ios27` are about that tree, not this one.

A native Metal driver for the Galaxy S9's Mali-G72 (Bifrost v6, job manager): Metal's render passes and draws
encoded straight into Bifrost job chains and framebuffer descriptors, without metal2vulkan's translation and
PanVK's Vulkan layer in between. The design, the costs it removes and the milestones are in
[docs/ios27/NATIVE-METAL.md](../docs/ios27/NATIVE-METAL.md).

This is **M0** and the first part of **M1**: desk work, host-tested, off everywhere. Nothing in the bundle builds or
loads it: M1's phone test is `mmtest`, a separate program (`tools/ios27/metal2/mk-mmtest.sh`), and no process is switched.

| | |
|---|---|
| `include/mali_metal.h` | the driver's C interface: GPU backend ops, the fake GPU, images, samplers, pipelines, the pass encoder |
| `src/encoder.c` | render pass → FBD + tiler context + fragment job; draw → vertex job + tiler job, attribute/varying records, push uniforms (viewport transform), texture and sampler tables |
| `src/shaders.c` | the built-in shaders (nir_builder) compiled by Mesa's Bifrost compiler; M0.5 replaces them with AIR → NIR |
| `src/objects.c` | the Metal objects: the bridge's `nmb_*` ABI as `mmd_*` (device, buffers incl. no-copy, textures incl. over a buffer, samplers, library, pipelines, queues, command buffers with a completion thread, render encoders, draws) |
| `src/drm_gpu.c` | the phone's GPU (M1): Panfrost's DRM requests through starbite-drm to StarbiteMali (CREATE_BO with NOEXEC for data, MMAP_BO, IMPORT_HOST, two SUBMITs per pass linked by a sync object, sync-object waits) |
| `mmtest/` | the M1 phone test: `device`, `clear`, `triangle` through the `mmd_*` ABI, and `--reference` (the CPU's picture the GPU's must equal) |
| `src/fake_gpu.c` | the host tests' GPU: buffers at addresses from the kernel's own allocator (`drivers/gpu/mali/hakios.mali_va.h`), submissions recorded |
| `tools/gen-stubs.py` | generates, from the bridge's header, the `mmd_*` declarations, a refusing stub for every call not implemented, and the ABI table |
| `tools/mesa-host.sh` | fetches and builds the PanVK pin's Mesa (26.2.6 + the pin's patches) for the host: only the libraries linked here |
| `tests/` | the host tests (below) |

## Tests

    tools/mesa-host.sh            # once: Mesa 26.2.6 under out/mesa (about 300 MB; rm -rf out/mesa removes it)
    make test                     # ASan + UBSan
    make mmtest                   # the phone's test program on the host: --backend fake, and the reference picture
    make abi                      # no Mesa: the object layer against the generated ABI

What they hold:

- a **clear pass** and a **textured draw** (a strip over a 256x128 BGRA8 target, a 64x64 RGBA8 texture, a linear
  sampler) encoded on the fake GPU, and every chain decoded by **Mesa's pandecode** for the G72's GPU_ID with no
  complaint (in a child process, every live buffer mapped);
- **structure**: job indices, the tiler job's dependency on its vertex job, every descriptor pointer inside a live
  buffer, shaders in executable buffers, and the descriptors unpacked and compared with what was asked (framebuffer
  size and bounds, render target base/pitch/clear word, tile size, sample positions, tiler context size, hierarchy
  mask and heap, vertex buffer address/stride/terminator, texture size and surface, first vertex);
- **mutation twins**: five deliberately broken copies (a tiler job without its dependency, attribute buffers outside
  memory, a framebuffer half as wide, a moved render target, a vertex shader pointing at data) must each be caught,
  and pandecode must fail on the one that sends it outside memory;
- **the Metal ABI end to end**: a frame through `mmd_*` as the frontend would make it (a vertex buffer at Metal
  index 30, the target a texture over a no-copy buffer as an IOSurface arrives), completion handlers on another
  thread, the submission decoded; and the refusals the fallback depends on (MTLLoadActionLoad, blending, instancing,
  compute, metallibs, an unknown backend), each NULL/false with its reason;
- **the phone backend** (`src/drm_gpu.c`) against a **stand-in kernel** that answers starbite-drm's calls as
  StarbiteMali does: the same frame goes through it, then the requests are checked (the device's parameters, NOEXEC on
  every data buffer, IMPORT_HOST's 16 KiB rule, the fragment chain submitted with `PANFROST_JD_REQ_FS` and waiting on
  the vertex/tiler chain's sync object, every live buffer in each list, nothing left open when the device goes) and
  the chains it submitted decoded by pandecode; and its failures (no device, a refused SUBMIT, misaligned memory);
- **compressed textures** (`tests/test_n11.c`): the 2D ASTC formats (Metal's 186-236: sRGB, LDR and HDR, every block
  size) as sampled textures in the driver's own memory, linear, rows of blocks -- Core Animation's 828x1702 ASTC 4x4
  snapshot uploaded and read back block for block, heap sizes, blits and views in whole blocks of the same format, a
  draw sampling it whose TEXTURE descriptor and surface (the block size in the pointer's low bits) pandecode reads;
  twins: regions off the block grid, short rows, other formats, targets, 1D and buffer-backed ones refused by name;
- the generated ABI: every `nmb_*` has an `mmd_*` of the same type (a compile-time check), 48 implemented and the
  rest refusing with `mali-metal: not supported: <name>`.

## Off by default

The switch is per process and does not exist yet in the frontend (M1, see the design doc §7): until a process is
named in `/var/local/mtl2-native`, nothing changes; a refusal sends that process back to metal2vulkan.
