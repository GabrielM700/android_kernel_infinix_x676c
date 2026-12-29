# Redmi Note 12S (sea/ocean, MT6781) bring-up

**Hardware status:** the kernel boots to a test init on a real phone (stock DT,
then with the full module list). Clocks, pinctrl, watchdog, pwrap, PMIC, UFS PHY
and UFS bind, and the UFS partition table is read (63 entries). USB works in
peripheral mode (LOG.TXT copied to a Windows 11 PC). All 8 CPUs come up. Not usable as a daily kernel.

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
- No DRM display, GPU, USB host/Type-C, charger, touch, modem, Wi-Fi/BT, audio, camera.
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
the newest line. pstore has not been reliable on this phone so far.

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
`init.rc` had turned `panic_on_oops` on. The arrays are fixed, `panic_on_oops`
is read-only in bring-up kernels, and the hardware watchdog is switched off so a
panic stays on the screen. The simulated secure OS now writes a real log too.

Log drive timing: 50 s, refreshed at 120 s; at 300 s again together with a root
shell on a USB serial port (COM port on Windows, no driver needed), then
refreshed every 5 minutes. The phone reboots after 30 minutes.
