# Another Exynos 990 phone

For whoever has a Galaxy S20, S20+, S20 Ultra or Note20 with this chip and wants to start from the Note20 Ultra's port. What
that port can do today: [arch/arm64/boot/dts/c2s/README.md](../arch/arm64/boot/dts/c2s/README.md). **No other Exynos 990 phone has been
tried.** The steps below are how this one was done and what is known to differ.

## What is not in this repository

You bring these from your own phone and your own copy of iOS:

- iOS's files (the system image, the shared cache, `DeviceTree.bin`);
- your phone's device tree, firmware (Wi-Fi, Bluetooth, sensor hub, amplifiers, motor) and calibration, in `firmware/NAME/`, which git
  ignores;
- `shaders.pack`, if you want one ([graphics/mali](../graphics/mali/README.md)).

None of these may be published. Do not ask for the Note20 Ultra's: some of them belong to one single phone.

## What fits every Exynos 990, and what does not

"The chip's" code should work as it is. "The phone's" code has this phone's pins, addresses or limits in it: compare each with your
phone's device tree first.

| The chip's | File |
| --- | --- |
| GPU | `drivers/board/mali.c`, `drivers/iokit/BoardMali.cpp`, `graphics/mali/` |
| Cores and their clocks, heat | `exynos_cores.c`, `exynos_clock.c` |
| Interrupts, timer, watchdog, addresses | `arch/arm64/boot/dts/c2s/soc.dtsi` (its `name` is `exynos990`) |
| Storage controller | `ufshc.c` and what it includes |
| PCIe, pins, display scaling | `exynos_pcie.c`, `exynos_pins.h`, `exynos_dpp.c` (it also sends the panel's commands: below) |

| The phone's | File | What to compare |
| --- | --- | --- |
| Panel | `exynos_panel.h`, `exynos_dpp.c` | S6E3HAC, 1440x3088: 120 Hz and brightness commands, picture size |
| Touch | `sec_ts.c` | bus pins, address, attention pin, the S2DOS05 that feeds it |
| Battery, charging | `max77705.c` | bus pins, and **the battery's limits** |
| Power chips' meters, flashlight | `exynos_rails.c`, `s2mpb02.c` | bus pins, which supply is what |
| Wi-Fi, Bluetooth | `bcm4375.c`, `exynos_bt.c` | power pins; the S20s have the same chip, with firmware and NVRAM of their own |
| Sound, microphone | `exynos_sound.c`, `exynos_mic.c` | the amplifiers' kind, addresses and reset pins |
| Vibration | `exynos_haptic.c` | the chip, its reset pin and its firmware |
| Sensors | `bcm4775.c` | which hub, its pins and firmware |
| Camera | `exynos_camera.c`, `components/camera/` | the sensors, their buses, pins and supplies (front S5K3J1 and main S5KHM1 here; the wide and the zoom are not done), and **the sensors' register tables: make them from your own phone's firmware, they are not in this repository** |
| Partitions | `dts/c2s/board.dts`, `storage` | **the block numbers**, below |

## Before it can hurt your phone

- **Storage.** `storage` in `board.dts` says which blocks Darwin may write. The Note20 Ultra's numbers on another phone would overwrite
  other partitions. Read your own partition table, and leave `ufs_write=1` out (then nothing writes) until they are right.
- **Charging.** The drivers go by the chip's name, so they start on your phone too. The charger is given this phone's limits only when
  the board is called `c2s`. Keep `charge=1` out of your boot arguments until you have put your battery's limits into `max77705.c`.
- **Pins.** `touchscreen=1`, `sound=1`, `wifi=1`, `bt=1`, `sensors=1`, `haptic=`, `torch=`, `cam=` and `headphones=1` drive pins and supplies
  of the Note20 Ultra. Switch each on only after comparing its pins. Leave them out and nothing of the kind is touched. The battery's
  meter is read by default: `fuel=0` leaves even that alone.
- Do not name your board `c2s`.
- Keep a way back: your own firmware for download mode, and a recovery that starts.

## Order of work

1. **A board of your own.** Copy `arch/arm64/boot/dts/c2s` to `dts/NAME`. Keep `soc.dtsi`. In `board.dts` set the name, `loader`
   (where S-Boot leaves the framebuffer, a partition to keep the log in), `uefi` and `storage`. `tools/boards.py check` reads it over.
2. **UEFI.** `arch/arm64/boot/uefi/c2s` builds Mu-Silicium for this phone. Look first whether Mu-Silicium knows yours. `StartLoader.c` is ours:
   it starts the loader from the boot image.
3. **The loader over USB.** It answers fastboot's protocol from a core of its own, so that a kernel is sent and started without writing it to
   the phone, and the log comes back. Get this far before anything else: every later step uses it.
4. **The kernel to its log**, with nothing but `debug=0x14e cpus=1`; then `cpus=7`.
5. **GPU and screen**: `mali=1 metal=1`. The GPU's own tests against a model run on a PC (`workbench/run.sh mali_driver_test`).
6. **Storage, reading first.** Then touch, and the rest one at a time.

## Starting without a computer

Once it runs, the kernel, the small image and the start line go into the boot image, and the phone starts by itself with a
picture of yours instead of the loader's text:

- `arch/arm64/boot/mkpayload.py --own-start` puts them behind the loader; `BOOT_LOGO=FILE.bmp` for
  `arch/arm64/boot/uefi/c2s/build.sh` is the picture. **Such an image has your phone's identity in it: do not give it to anyone.**
- The loader waits 1.2 s, or 3 s with a cable in. Any fastboot command in that time (`fastboot getvar product`) holds it, and it starts
  iOS after two minutes of silence unless told `fastboot oem stay`. Volume up held while the picture shows holds it too.
- `fastboot oem stop` ends a running iOS and leaves the phone in the loader; `fastboot reboot` from there goes to the recovery.
- When the kernel ends within a minute of its start, the next start is the recovery's, so a bad image does not go round in circles.

`arch/arm64/boot/src/own_start.c` has the rules, `workbench/loader_samsung_test.c` tries them.

## Building

On Linux (this was done in WSL). [building.md](building.md) has what each build needs.

```sh
# the kernel
kernel/assemble.sh --update DIR
THEOS=... TOOLCHAIN=cctools XNU_CLANG_DIR=/usr/lib/llvm-20/bin kernel/build.sh

# the libraries, the Metal driver, the small image
export IOS=... OBJ=... HAKIOS_BOARD=NAME BOARD=NAME XNUDEPS=... THEOS=...
bash darwin/userland/inj26.sh
bash darwin/userland/mali.sh
bash darwin/userland/root26-darwin.sh

# the loader's image for the boot partition
IDENTITY=DeviceTree.bin LOADER_CFLAGS="-DPAYLOAD_BASE=0xC4000000ULL -DPAYLOAD_MAX_SIZE=0x04000000ULL" arch/arm64/boot/build.sh
python3 arch/arm64/boot/mkpayload.py -o usb.payload loader.efi=... --cmdline "debug=0x14e" --usb
python3 arch/arm64/boot/mkboot.py --board NAME -p usb.payload -o boot.img
```

One start, with the phone in the loader:

```sh
python3 arch/arm64/boot/mkpayload.py -o run.payload loader.efi=... KERNEL IMAGE --cmdline "loader_return_after=600 bootcpu=4 ..." --usb
fastboot stage run.payload
fastboot oem run
fastboot oem log && fastboot get_staged live.log
```

The Note20 Ultra's boot arguments, for comparison:

```
debug=0x14e cpus=7 bootcpu=4 identity=SEED touchscreen=1 buttons=1 mali=1 metal=1 fb_hz=120 panel_hz=120 backlight=2
ufs=2 ufs_native=1 ufs_write=1 root_apfs=ufs_darwin var_apfs=1 clocks_max=100 launchd_unsecure_cache=1
wifi=1 bt=1 sound=1 headphones=1 sensors=1 hub=6 torch=3 haptic=5
```

`identity=` is worth having from the first start: make one with `tools/identity.py NAME`. Without it the phone is another device at every
start, and iOS throws away what it had kept for the last one, the drawn icons among it.

## Only the GPU

To use the Metal driver under a kernel of your own you need `graphics/mali` and a kernel side that answers `include/board/mali.h`:
buffers, submissions, waiting. `mali.c` with `BoardMali.cpp` is that side here, and depends on `board/mmio.h`, the interrupt controller and
the power and clock registers at its top. `mali-metal/include/mali_metal.h` has the interface the driver itself is written
against, with a stand-in GPU that runs on a PC.

## Patches worth taking alone

| What | Where |
| --- | --- |
| SHA-256 with the processor's instructions, for checking code pages | `crypto/mc_sha256.c` |
| A program's entitlements parsed once, not at every question | `security/amfi/miniamfi_entitlements.cpp` |
| Atomic, cache and unmap paths of UniXNU's | `NOTICE.md`, "ios-hyper" |
| Which cores the interface runs on | `exynos_clock.c`, `kernel/patches/0004-mach.patch`, boot-arg `big_first` |
| arm64e programs on a processor without pointer authentication | `kernel/patches/README.md`, `osfmk/arm64/a64emu.c` |

Keep the licence and notice lines with whatever you take ([NOTICE.md](../NOTICE.md)).
