# Redmi Note 12S (sea/ocean, MT6781) bring-up

**Hardware status:** the kernel boots to a test init on a real phone (stock DT,
then with the full module list). Clocks, pinctrl, watchdog, pwrap, PMIC, UFS PHY
and UFS bind, and the UFS partition table is read (63 entries). USB works in
peripheral mode (LOG.TXT copied to a Windows 11 PC). All 8 CPUs come up. The
secure OS (TEE) starts and Android 17 reaches zygote and adbd. Display and GPU
drivers are built but **not yet tried on the phone**. Not usable as a daily kernel.

## Build
`mindone/sea/build.sh out-sea` (also run by `.github/workflows/build-sea.yml`).
Output in `out-sea/dist`: `Image`, `sea.dtb`, `modules/`, `modules.load`.
This uses plain kbuild with a custom-built Image, not the prebuilt GKI.

`mindone/sea/mtk/build.sh out-sea` then adds MediaTek's own display, IOMMU, SMI,
CMDQ, power domain and GPU frequency modules plus Mali r54p1. The sources come
from [mt6789-transsion](https://github.com/mt6789-transsion/android_kernel_devices_modules)
(already ported to 6.18, MT6781 included) at a pinned commit; only the recipe, a
small patch, empty hooks (`sea_stubs.c`) and the k7sr 38 0c 0b panel driver live
here. MediaTek's `system_heap.ko` replaces the upstream DMA-BUF system heap.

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
- Apmixed boot register writes and INFRA_TOPAXI write not ported.
- Stock "dummy" clock gates are approximated with CLK_IGNORE_UNUSED.
- No USB host/Type-C, charger, touch, modem, Wi-Fi/BT, audio, camera.
- Display runs without MMQoS/MMDVFS (DVFSRC driver missing), idle power-down and
  ESD recovery. The device tree leaves out the supplies those need, because a
  supplier without a driver keeps the display controller from probing.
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

### Log on screen
`CONFIG_ARM64_SEA_FB_LOG` (bring-up only) prints the kernel log on the
bootloader framebuffer. White bar: kernel entered. Green bar: `setup_arch()`
reached. Then the log text. The text wraps to the top; two blank lines mark
the newest line. pstore (ramoops) keeps the console across a watchdog reset; the
next log drive contains it.

Checked in QEMU with the phone's own (bootloader-modified) DTB, 8 GB of RAM and
the real load address 0x40080000, using both the stock DT and `sea.dts`. That
covers early memory setup and the DT, not MT6781 hardware.

The framebuffer pitch is 1080 pixels (confirmed on the device).

### Log over USB
The test init exports a read-only USB drive with `LOG.TXT` (upstream musb glue,
peripheral mode, PIO). The gadget part was checked in QEMU with dummy_hcd.

## Starting Android (`testimg/android.c`, `testimg/mkandroid.py`)
Runs the phone's own first stage init on this kernel. `/data` and `/metadata`
are RAM disks; nothing on the phone is mounted writable.

`CONFIG_ARM64_SEA_BRINGUP` is what protects the storage: SCSI commands go
through an allow list (reads and queries only), disks are read-only, UFS BSG is
off. It also keeps SELinux permissive and holds reboots so the collector can
export dmesg and logcat as a USB drive. **Never remove it while testing**: the
stock fstab formats partitions it cannot mount, nvdata (IMEI) included.

Checked in QEMU with the stock ramdisk and a fake ROM that tries to write to
the disk (block writes, BLKROSET, SG_IO with 10 write-type opcodes): the disk
image stayed identical. On the phone an Image of 44.5 MB never started, a
36.1 MB one did. The first run died in first stage init because the pinctrl
core had become a module that was not loaded; build.sh now expands
modules.load with all dependencies.

The third run got to `post-fs-data` on the phone: real system partitions mounted,
vold, keystore2, logd and servicemanager up. It stopped because the boot control
HAL needs `/misc` and keymaster needs the TEE driver. Both are handled now:
- `/misc` is a RAM copy (`ram2`) of the real partition, so slot data can be
  "written" without touching the storage.
- `drivers/misc/teei` is the Microtrust TEE driver (Xiaomi's 4.19 release)
  ported to 6.18 as one module, `isee.ko`. Start-up order and CPU locking follow
  the stock 6.6 module. It stays idle unless the device tree has
  `microtrust,real-drv`. Tested in QEMU against a simulated secure OS (boot,
  file service, TA load, session, shared memory), **not yet on the phone**.

The fourth run panicked 0.1 s after the secure OS wrote its first log line:
`tz_log.h` still had `char data[0]`, which 6.18 treats as an empty array, and
`init.rc` had turned `panic_on_oops` on. The arrays are fixed and
`panic_on_oops` is read-only in bring-up kernels.

The fifth run stayed up for more than five minutes: secure OS booted, APEX,
netd, zygote and adbd started, serial shell worked. `surfaceflinger` and the
composer HAL restarted in a loop because `/dev/dri` and `/dev/mali0` did not exist.

### Stage 2: display and GPU
The modules in `mtk/modules.stage2` load at 60 s, after the first log is out.
Drivers that touch hardware another driver powers or maps are only loaded once
that driver is bound (`gate[]` in `android.c`). If the phone resets during this
stage, the next boot finds the unfinished attempt in pstore and skips it once.

Checked in QEMU. With the real modules (no MT6781 hardware) the gates close and
the log is still exported. With test-only stand-ins for the power controller,
secure calls, GPU rails and GPU PLL, all SMI larbs, the IOMMU and the 13 display
components bind, the DRM device registers at 1080x2400, the GPU frequency table
is built and Mali probes up to reading the GPU ID. Real registers, picture and
rendering are untested.

The sixth run never left the Mi logo: no white bar, so the kernel was not
entered. It and the very first Android image are the only ones with a boot image
above 18 MB (22.1 and 20.4 MB); everything up to 17.9 MB started. A size limit in
the bootloader is the likely cause but is **not confirmed**. `mkandroid.py` now
refuses larger images and `testimg/mkvendor.py` puts all new modules in
vendor_boot, in place of the 6.6 ones. Boot image, vendor_boot and combined
ramdisk are each smaller than in the fifth run. Always flash (and restore) boot
and vendor_boot together. LOG.TXT also includes the bootloader's log (`expdb`).

Log drive timing: 50 s, refreshed at 150 s; at 300 s again together with a root
shell on a USB serial port (COM port on Windows, no driver needed), then
refreshed every 5 minutes. The phone reboots after 30 minutes.
