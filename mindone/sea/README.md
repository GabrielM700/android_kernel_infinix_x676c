# Redmi Note 12S (sea/ocean, MT6781) bring-up

**Nothing here has been booted on hardware. Do not flash.**

## Build
`mindone/sea/build.sh out-sea` (also run by `.github/workflows/build-sea.yml`).
Output in `out-sea/dist`: `Image`, `sea.dtb`, `modules/`, `modules.load`.
This uses plain kbuild with a custom-built Image, not the prebuilt GKI.

## Included (builds and links; untested)
| Part | Source |
| --- | --- |
| Clocks | `drivers/clk/mediatek/clk-mt6781.c`, port from 4.19 |
| Pinctrl/EINT | `drivers/pinctrl/mediatek/pinctrl-mt6781.c`, port from 4.19 |
| PMIC wrapper | MT6781 entry added to `mtk-pmic-wrap.c`, values read from the stock module |
| PMIC MT6366, UFS, watchdog, UART, I2C, reset | upstream drivers |
| Device tree | `dts/sea.dts`, from the stock vendor_boot DTB |

## Known gaps
- DRV_EH (extra I2C pin drive) not ported; EINT debounce/port mask unverified.
- Power domains (`clk-mt6781-pg.c`), apmixed boot register writes and
  INFRA_TOPAXI write not ported. MM/CAM/VDEC/VENC gates have no power handling.
- Stock "dummy" clock gates are approximated with CLK_IGNORE_UNUSED.
- No display, GPU, USB, charger, touch, modem, Wi-Fi/BT, audio, camera.
- The dtbo from YgorBRxx/android_device_xiaomi_sea-prebuilt (kernel_6.6)
  applies cleanly on `sea.dtb` with fdtoverlay (that repo's dtb.img is identical
  to the DTB used here). Not tested with the bootloader.
- Module loading needs a ramdisk that ships `modules/` and `modules.load`.

## Test images (bring-up log capture only)
`testimg/mkimage.py stock_boot.img stock_vendor_boot.img out-sea/dist out`
builds a boot image (new kernel + a ramdisk with `testimg/init.c` and the
modules) and a vendor_boot image (only the DTB replaced). The init mounts no
block device; it loads the modules, logs `SEATEST:` lines and reboots after
about 20 s. Init and module loading were checked in QEMU virt (no MT6781
hardware there). Keep stock backups before flashing.
