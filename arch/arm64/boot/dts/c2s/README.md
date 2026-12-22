# Galaxy Note20 Ultra 5G (c2s, SM-N986B)

Exynos 990. **Not booted with this kernel yet.** The values are the phone's own (its device tree and `/proc`), or were
used on it by the iOS 16.5 port (the `c2s-port` branch).

| Part | What it is | Here |
| --- | --- | --- |
| Cores | A55 ×4, A76 ×2, M5 ×2: all ARMv8.2 with LSE, half precision, dot product, RCpc; no pointer authentication | the kernel's own flags fit |
| Interrupts | GIC-400 (GICv2) | `gic_v3_irq.c`, `gic-version = <2>` |
| Storage | UFS at 0x13100000 | `ufshc.c`, `ufs-exynos`: written from the iOS 16.5 port's, tested against a model only |
| USB | DWC3 at 0x10e00000 | `dwc3.c`, `exynos990_usb.c`: the kernel's log and a few commands, `usb_gadget=5`; `recovery_after=S` brings TWRP back by itself |
| Touch | sec_ts, I2C-7 at 0x48 | `sec_ts.c`, `touchscreen=1`: tested against a model only |
| GPU | Mali-G77 MP11 r0p1 (Valhall v9, job manager) at 0x18500000, interrupts 300 to 302 (SPI), up to 800 MHz | `mali.c`, `BoardMali.cpp`, `mali=1`: tested against a model only. No Metal yet: [GPU.md](GPU.md) |
| Display | DECON at 0x19050000, DPP at 0x19091000 on | the firmware's framebuffer |
