# mali-metal/tables

Self-contained C11 translation tables from Apple Metal enums and state descriptors to Mali-G72
(Exynos 9810, Bifrost v6, `gpu_id 0x62210001`) hardware fields and Mesa 26.2.6 Panfrost types.

## Tables

| File | Scope |
|---|---|
| `include/mmt_metal.h` | Scion-written Metal enum numeric values (no Apple header text/comments) |
| `include/mmt_tables.h` | Public C11 API (plain integer/boolean outputs, no Mesa header dependency) |
| `src/mmt_format.c` | `MTLPixelFormat` → v6 format word, swizzle, sRGB, internal/writeback, capabilities, MSAA counts, YCbCr 2-plane |
| `src/mmt_blend.c` | `MTLBlendOperation` / `MTLBlendFactor` / `MTLColorWriteMask` → `MALI_BLEND_EQUATION` + blend-shader predicate |
| `src/mmt_depth.c` | `MTLCompareFunction` / `MTLStencilOperation` / depth bias / `MTLDepthClipMode` → `MULTISAMPLE_MISC`, `STENCIL_MASK_MISC`, `STENCIL` |
| `src/mmt_sampler.c` | `MTLSamplerDescriptor` fields → packed `MALI_SAMPLER` descriptor |
| `src/mmt_raster.c` | `MTLPrimitiveType`, `MTLIndexType`, cull/winding/fill, `MTLViewport` + `MTLScissorRect` → `MALI_DRAW_MODE_*`, `MALI_VIEWPORT`, VS sysvals |
| `src/mmt_pass.c` | `MTLLoadAction` / `MTLStoreAction` → FBD clear/preload/store/resolve and Z/S split |

## Build & Host Tests

Depends only on the PanVK pin's Mesa 26.2.6 build (`../tools/mesa-host.sh` or `tools/mali-metal-tables-test.sh`):

```sh
sh tools/mali-metal-tables-test.sh
```
