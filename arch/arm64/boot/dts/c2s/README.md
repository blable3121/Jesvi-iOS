# Galaxy Note20 Ultra 5G (c2s, SM-N986B)

Exynos 990. **Runs Darwin 27.2 (24B119) from its own storage, drawn by its GPU through Metal, at 120 Hz.** It is still
started over USB by a computer each time. Porting to another Exynos 990 phone:
[Documentation/exynos990.md](../../../../../Documentation/exynos990.md).

"Works" below means seen on the phone. Everything is off until its boot argument asks for it.

| Part | What it is | Driver and boot argument | State |
| --- | --- | --- | --- |
| Cores | A55 x4, A76 x2, M5 x2: ARMv8.2, no pointer authentication | `exynos_cores.c`, `cpus=7` | Works: seven of eight. The first A55 stays the loader's, for USB |
| Clocks | three groups of cores, GPU, memory | `exynos_clock.c`, `clocks_max=100` | Works: by load, by touch, by heat |
| Interrupts | GIC-400 (GICv2) | `gic_v3_irq.c`, `gic-version = <2>` | Works |
| Storage | UFS at 0x13100000 | `ufshc.c`, `ufs=2 ufs_native=1 ufs_write=1` | Works, read and written |
| USB | DWC3 at 0x10e00000 | the loader's own | Works: start, log, installing applications |
| GPU | Mali-G77 MP11 r0p1 at 0x18500000 | `mali.c`, `BoardMali.cpp`, `mali=1 metal=1` | Works: [GPU.md](GPU.md) |
| Display | DECON, DPP, S6E3HAC panel | `exynos_dpp.c`, `fb_hz=120 panel_hz=120` | Works |
| Brightness | over the panel's link | `backlight=2` | Works |
| Touch | S6SY79A ("sec_ts"), I2C 0x48 | `sec_ts.c`, `touchscreen=1` | Works |
| Keys | pins gpa0-3, gpa0-4, gpa2-4 | `exynos_keys.c`, `buttons=1` | Works |
| Battery, charging | MAX77705 | `max77705.c`, on by itself on this phone | Works from a computer's port. A wall charger was not tried |
| Wi-Fi | BCM4375 on PCIe | `exynos_pcie.c`, `bcm4375.c`, `wifi=1` | Works |
| Bluetooth | BCM4375 on a UART | `exynos_bt.c`, `bt=1` | Starts. Pairing and sound not tried |
| Speakers, microphone | two CS35L41; PDM microphone | `exynos_sound.c`, `exynos_mic.c`, `sound=1` | Speakers work. The microphone was not judged by ear |
| Headphones | in the USB port | `usb_headphones.c`, `headphones=1` | Work. Their microphone and buttons do not |
| Sensors | behind a BCM4775 | `bcm4775.c`, `sensors=1 hub=6` | Motion and compass work. Light and proximity are not confirmed |
| Vibration | CS40L25A | `exynos_haptic.c`, `haptic=5` | The chip plays; how it feels is not confirmed |
| Flashlight | S2MPB02 | `s2mpb02.c`, `torch=3` | Works |
| Front camera | S5K3J1 | `exynos_camera.c`, `cam=1\|2\|5` | **Does not work**: no picture yet, and `cam=5` stopped the kernel |
| Rear cameras, modem, fingerprint, pen, NFC | | none | Nothing written |

The private files this needs (firmware, calibration, addresses) are read from the phone itself into `firmware/c2s/`, which
git ignores. They are not in the repository and must not be put there.
