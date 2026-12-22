# Metal for Mali

`mali-metal/` is a Metal driver that writes the Mali's own job chains, with no Vulkan in between. It uses Mesa's
Panfrost libraries for the shader compiler and for packing descriptors.

It comes from Scion (github.com/Scion-Project, commit 6e866c8), where it drives the Galaxy S9's Mali-G72. The first
commit here is that tree as it was, less the parts the native driver does not use (the metal2vulkan bridge and its
patches, the old PanVK builds). The changes for the Mali-G77 come after it, so `git log` shows which is which.

| Folder | What | Licence |
| --- | --- | --- |
| `mali-metal/` | the driver and its tests | MIT (`mali-metal/LICENSE`, `NOTICE`) |
| `tools/ios27/metal2/` | the Objective-C side: `MTLDevice` and the rest | MIT (`LICENSE.IOS-26-Hot`, `bridge/LICENSE`) |
| `tools/ios27/metal/` | the bundle's build, which needs a Mac | MIT (`LICENSE.scion`) |
| `tools/ios27/mesa-ios/` | patches to Mesa 26.2.6 | MIT, as Mesa |
| `tools/mesa/air/` | Metal's shader bitcode to Mesa's NIR | MIT (`LICENSE.scion`) |
| `drivers/gpu/mali/` | one header the tests share with Scion's kernel driver | see the file |
