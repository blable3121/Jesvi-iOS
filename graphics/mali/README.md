# Metal for Mali

`mali-metal/` is a Metal driver that writes the Mali's own job chains, with no Vulkan in between. It uses Mesa's
Panfrost libraries for the shader compiler and for packing descriptors.

It draws Darwin 27 on a Galaxy Note20 Ultra (Exynos 990, Mali-G77). How well, and how the pieces fit:
[GPU.md](../../arch/arm64/boot/dts/c2s/GPU.md). For another phone: [exynos990.md](../../Documentation/exynos990.md).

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
| `plugin/` | the bundle Darwin loads, and the few shaders of our own in it (`shaders/*.metallib`, made from the sources beside them on a Mac) | this repository's |

## Building

On Linux, `darwin/userland/mali.sh` makes the driver for the phone (`$OBJ/MaliMetal`), and Mesa's compiler with it the first
time. `darwin/userland/root26-darwin.sh` puts it into the image. The tests need no phone:

    cd graphics/mali/mali-metal
    tools/mesa-host.sh      # once
    make test

A `shaders.pack` (`tools/ios27/metal2/pack-shaders.py`, given to `root26-darwin.sh` as `MALI_SHADERS=`) holds shaders translated
ahead of time, so that the first start is quicker. It is made of Apple's shaders from your own copy of the system. It is optional
and must never be put into git.

## Another GPU

The encoder is built for Valhall v9 with a job manager: `PAN_ARCH=9`. The G57, G77 and G68/G78 are of that generation by Mesa's
tables; only the G77 r0p1 was tried. A Mali with a command stream front end (G710 on) needs another encoder and another
kernel driver.
