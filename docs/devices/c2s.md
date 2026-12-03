# Galaxy Note20 Ultra 5G (SM-N986B, c2s)

Measured 2026-12-02 over adb (root shell) on a phone with the stock N986BXXSIHYH3 bootloader,
running a ColorOS port. No IMEI, serials or EFS contents are recorded here.

| Fact | Value | Source |
|---|---|---|
| Model / CSC | SM-N986B | ro.boot.em.model |
| Board | Samsung C2S EUR OPENX rev 23, EXYNOS990 | /proc/device-tree/model |
| RAM | 12 GB (dram_info 01,07,00,12G) | /proc/cmdline |
| Panel | SDC_810456 (s6e3hac), 1440x3088 | /sys/class/lcd/panel/lcd_type |
| Framebuffer | 0xF1000000 | s3cfb.bootloaderfb |
| Touch | sec_ts @0x48, i2c-7 | /sys/bus/i2c/devices |
| Haptics | cs40l25a @3-0040 | /sys/bus/i2c/devices |
| Torch | s2mpb02 @11-0059 | /sys/bus/i2c/devices |
| PMIC / charger | s2mps19, s2mps22, MAX77705 @5-0066 | /sys/bus/i2c/devices |
| Wi-Fi | BCM4375 B1, bcmdhd_sta.bin_b1 | /vendor/etc/wifi, dmesg dhd |
| boot / recovery | 61865984 / 69009408 (same as S20 family) | blockdev |
| super | 10276044800, group_basic max 10271850496; stock odm ends at 0x243226000, iOS tail at 0x243300000 | blockdev, stock super lpdump |
| userdata | 243072499712 (256 GB model); the profile uses the first 116253523968 bytes, like other large-storage phones | blockdev |
| dtbo / vbmeta / metadata | 8388608 / 65536 / 33554432 | blockdev |

Differences from z3s that need proof on the phone: panel height (3088 vs 3200) in the y2s UEFI
framebuffer, super size (larger: offsets taken from y2s still fit), S Pen (not driven).
Stock N986B boot DT table: SHA-256 30c57690... (340952 bytes). Its FDT differs from the shared S20 tree only in the
order of `list-scen` (bus scenarios); the 64-byte Samsung header differs, so c2s builds use their own stock DTBH.
