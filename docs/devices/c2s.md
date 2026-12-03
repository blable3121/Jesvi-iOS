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

## Bring-up findings (2026-12-03, N986BXXSIHYH3)

- **UEFI storage:** a UFS read straight into 0xff000000 fails, and Mu's UfsDxe never clears a failed transfer, so every
  later read and write fails too. The loader now reads only through its own `ufs_buffer` (Y2S_LOG_FLASH builds).
- **Kernel:** boots on core 0 through arm_init, the UFS driver, touch power, charger and USB gadget, mounts the root
  and starts `launchd` (log returned with `loader_return_after=45`).
- **Data volume:** userdata is LBA 3129344, 59343872 blocks of 4096 (256 GB model), not the S20+'s 2850304/28382208,
  so the kernel refused writes and the HFS data volume did not mount. Boot-arg `ufs_data=3129344:59343872`.
- **Screen:** the panel is 1440x3088 (S-Boot's window ends at 1439,3087); Mu-y2s reports 1440x3200. Boot-args
  `fb_panel_h=3088` (kernel framebuffer) and `fb_scaler=0 fb_mode=0` (the scaler path assumes 1440x3200).
- **USB gadget:** enumerates only when Log access started the controller first; Windows reports a device-descriptor
  failure (also with `usb_gadget_fs=1`). Not solved.
