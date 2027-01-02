# Redmi Note 12S (sea/ocean, MT6781) bring-up

**Hardware status:** Android 17 (EvolutionX) runs on the phone in enforcing mode, with the
phone's own data: PIN, fingerprint, deep sleep, Wi-Fi, Bluetooth, cameras, 33 W charging and
USB sticks are confirmed. The images for daily use (`daily/`, below) do not open
the lock screen yet. [CHECKLIST.md](CHECKLIST.md) says what was seen on the phone and
in which image (Portuguese), [MODULES.md](MODULES.md) lists every module of the stock ROM.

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

## Included (runs on the phone)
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
- USB host with Type-C, FM radio and the hardware codecs are in, but not confirmed on the
  phone. Suspend is rehearsed, then allowed (see below).
- Ultrasound proximity outside of calls keeps the processor awake, as MediaTek has it for this chip.
  Pocket mode or an always-on display register it with the screen off, and then the phone does not
  sleep. With the vendor images for 6.6 the sensor never answered there, so nobody noticed.
- Display runs without MMQoS/MMDVFS (DVFSRC driver missing), idle power-down and
  ESD recovery. The device tree leaves out the supplies those need, because a
  supplier without a driver keeps the display controller from probing.
- The s5khm2sp main camera has no published source; the other eleven sensors do.
- The dtbo from YgorBRxx/android_device_xiaomi_sea-prebuilt (kernel_6.6)
  applies cleanly on `sea.dtb` with fdtoverlay (that repo's dtb.img is identical
  to the DTB used here). Not tested with the bootloader.
- Module loading needs a ramdisk that ships `modules/` and `modules.load`.

## Turbo (`turbo/`)
The daily kernel with other choices for scheduling, storage and network. `TURBO=1 build.sh`
adds `turbo/turbo.config`; only the boot image differs, the vendor_boot and odm_dlkm of the
daily one go with it. Added:

- BORE 7.0.6 on EEVDF (`kernel/sched/bore.c`), on at start: `/proc/sys/kernel/sched_bore`.
  Its state is in the vendor field of `task_struct`, so that the struct does not change.
- ADIOS 3.3.0 (`block/adios.c`), the default I/O scheduler. In
  `/sys/block/<disk>/queue/scheduler` the others are still there.
- BBR version 3, the default for TCP. CUBIC is still there.
- CAKE, NAT for IPv6, ipset, and the TTL and hop limit targets, for sharing the connection.
- NTSYNC, open to apps that run Windows programs.
- Short reads and writes in sysfs no longer allocate memory.
- AutoFDO: compiled with the profile that comes with android17-6.18. Google measured 3.3 % on
  cold starts of apps and 4 to 7 % on binder with it, on a Pixel 8.

`turbo/check.py` compares the structs and symbols of both kernels, because the modules are
built once and MODVERSIONS is off. In QEMU: the schedulers and BBR are in use; 12000 tasks;
16 tasks at a time write and read back 64 MB, cached and direct; 125 MB over TCP; no damage.
How fast it is can only be seen on the phone. Left out: root and what hides it.

### Overclock (this kernel only)
The phone starts with what MediaTek signed off, and the limits go up once Android runs, if the boot
image says so (`sea.oc=1`, which `mkdaily.py` writes for the kernel with KernelSU only), through
`turbo/oc-module/`: the command `sea` and a page in KernelSU's manager. After a fall, what had not
proved itself yet goes: a changed voltage, the idle steps, the GPU's limit, WALT.

- GPU: 1004 MHz. With the divider 4 that MediaTek uses, 1004 MHz asks the PLL for 4016 MHz
  and it ends at 3800; above 950 MHz the divider is 2. Parameter `max_khz` of
  `mtk_gpufreq_mt6781`; `status` shows the chip's own frequency meter.
- The chip has a limit of its own. A write to CON1 of the PLL that comes to more than about 1004 MHz
  does nothing, whatever the divider: asked for 1250, 1100 and 1050 MHz it read back 1000 and the
  meter counted 999984 kHz. MediaTek's code stops the phone when it reads something else than it
  wrote (`BUG_ON`), which was the crash right past 1000 MHz. Now such a clock only is not used, and
  `oc_info` says why. The A76 has the same at about 2066 MHz: asked for 2400 the firmware said 2400,
  and they ran at 600, which is why `sea_cpufreq` ends at 2060 MHz, where MediaTek has 2050.
- Nothing gets around it. FHCTL, the hopping controller next to the PLLs, can hand the PLL its number
  in place of CON1. That and two more ways were tried on the phone, all ended at 1000 or 1004 MHz.
  The last number CON1 took was 0x134ec5, 1004 MHz, so the table ends there and the test is gone.
- Idle steps, in `sea_cpufreq`: A55 300 MHz, A76 500, interconnect 400. Of MediaTek's entries 875, 919
  and 1155 MHz went for them, as the firmware has room for 16. It knows a second divider (1, 2, 4)
  behind the PLL's own, found by reading it: 300 MHz is 2400 / 4 / 2. Until the module writes
  `low_steps` the firmware does not see them: the entry before is there twice. `low_mv` is the voltage
  of the first and the last one, 600, which is MediaTek's lowest, down to 550. `low_kept` and `low_lost`
  count whether the second divider was still there when the A55 left 300 MHz; the first time it is
  not, the entries go. Below 600 mV the module goes only after 300 good ones.
- The PLL runs for as long as the GPU has power: otherwise nobody uses it while the GPU waits for a
  new clock, and the clock framework cuts its power at every change. Above 950 MHz the GPU also
  waits longer, the meter checks each new clock first, and the buck stays out of its saving mode.
- When the kernel panics, both drivers write their clocks and voltages into the log.

More voltage for the A76 is not to be had by changing `sspm.img`. The preloader checks the
signature of that partition (`[SBC] cert verify, part = sspm_a`), before any boot loader that
could be told not to: a changed one keeps the phone from starting, fastboot included. It would
not have been enough either. `vsram_proc12` follows `vproc12` 100 mV above and stops at 1118 mV
(measured: 775 and 875, 1000 and 1100, 1031 and 1118), so the cores would end up above their SRAM.

In QEMU with a made-up PLL and regulators all 50 GPU entries were set, up and down, without a
mismatch. What the real PLL does shows on the phone only: `oc-teste.sh` goes up step by step and
stops at the first wrong result.

## Voltage, interconnect, frames
For every kernel here, all of it as MediaTek has it until asked for, except the last one:

- `sea_cpufreq` `a55_mv`, `a76_mv`, `cci_mv`, and `offset_mv` of `mtk_gpufreq_mt6781`: -100 to
  +50 mV on every entry of a table, while it runs. The stock kernels have a calibration (EEM) that
  lowers the voltage for each chip and hands the firmware another table; this uses the same way.
  Here the tables are those for the worst chip, so most phones have something to give. Never more
  than 1118 mV (CPU) and 1100 mV (GPU), never less than the slowest entry has. Also as
  `/proc/eem/EEM_DET_{L,B,CCI}/eem_offset`, in steps of 6.25 mV, where tuning apps look.
- `cci_mode`: 1 is MediaTek's map for performance, 1400 MHz instead of 1050 with the A76 at its
  fastest. Also as `/proc/cpufreq/cpufreq_cci_mode`, which the vendor's power service writes for
  the games it knows. `cci_min` and `cci_max` in MHz.
- Memory stays at the speed the boot loader sets, 4266, as nothing asks the DVFSRC for less.
- `sea_frame.c`, in `ged.ko`: what FPSGO is for. FPSGO hears of frames from MediaTek's own libgui,
  which an AOSP ROM does not have, so on those it does nothing with 6.6 either. Neither did the first
  sea_frame: it relied on the GPU's library to tell GED, which that does not do (the phone's logs of 2
  January 2027 have a game at full GPU load and not one frame). Now `mali_kbase` tells of each frame:
  the fence for its buffer is made there, on any ROM, for GLES and Vulkan.
  For each thread of the app that matters the work of a frame is counted, in time on the fastest core
  and clock, and the next frame gets a floor (uclamp) that does as much in 4/5 of its time. A frame
  that is more work than expected, or late, gets all there is until it is done. What it takes on top
  is learnt from late frames. `sea_frame=0` turns it off, `sea_frame_info` shows what it sees,
  `told` how many frames it heard of, `sea_frame_hz` sets a rate to aim for.
  `sea_frame_core.h` is the arithmetic, `frame-sim.c` runs it against a model of the phone,
  `frame-test.c` the whole against a real kernel in QEMU. In the model a game that needs 4 ms per
  frame and thread runs at 90 frames a second with about 420 mW for the cores, 750 at full clock. That
  compares ways to do it. What a game does on the phone is for the phone to show.

## Logs of a crash
The boot loader copies the pstore of the first crash to the partition `expdb` and puts it back over
the memory at every start, until someone clears it; in the stock ROM that is MediaTek's aee. Without
it every later crash is lost, and Android reports the first one again and again. `sea pstore`, at
every boot, keeps a copy in `/data/adb/sea-quedas` and clears the header (magic 0xaee0dead at
offset 0, the pstore at 0x3800). Baseband Guard refused that write at first, so `expdb` is on its
list of allowed partitions now: nothing but logs is in there.

The first thing it showed: for a recovery the boot loader turns the sensor processor off in the
device tree, `scp.ko` does not load then, and init gives up on the first module that fails. So
`modules.load.recovery` goes without it and what depends on it (`NOT_IN_RECOVERY` in `mkdaily.py`).

## Schedulers and governors (`sched/`)
EEVDF is what 6.18 itself has; the turbo kernels add BORE to it. As modules:

- `sugov_ext.ko`: MediaTek's governor of 6.6, with its files (`up_rate_limit_us`,
  `down_rate_limit_us`, `target_margin`, `turn_point_freq`, ...). 6.18 looks at energy only with
  schedutil; a hook tells it that this one is as good. In use unless told otherwise.
- `sea-hmp.ko`: `/sys/module/sea_hmp/parameters/mode`. `eas` leaves the kernel alone; `hmp` moves
  a task to the big cores above 70 % of a small one and back below 50 %; `hybrid` lets EAS decide
  between the two.
- `sched-walt.ko`: Qualcomm's WALT with its governor, from the 6.18 that OnePlus released for
  Android 17 (`walt.patch` has the changes). It counts in the vendor field of `task_struct`, for
  which the boot image asks with `android_arch_task_struct_size=512`; without it the module does
  not load. It stays until the next start. An experiment: it was written for other processors.

`persist.vendor.sea.sched` (eas, hybrid, hmp, walt) and `persist.vendor.sea.gov` choose, then
`setprop ctl.restart sea_tune`. In QEMU: all three, heavy and light tasks, processors and governors
coming and going, and the whole of Android up to the point where it wants the secure system.
There WALT looked ten times slower until time was counted in instructions; then it was even.

## A recovery that does not come up (`daily/recovery.sh`)
On kernel 6.18 it leaves its log, and the console of the start before, in `sea-ofox` on the partition
`rescue`. After four starts in a row in which recovery itself did not come up it removes the command in
`misc`, so that Android starts. (Until 2 January 2027 any start shorter than two minutes counted, and
"fastboot" in the menu ended in Android.)
When init itself dies, the kernel writes where, and the message its C library left
(`init_last_words()` in `kernel/exit.c`): that is how the recovery ends on the phone, and only there.

## Battery (`mtk/sea_gauge.h`)
The percentage comes from counted charge and from the voltage at rest, each with its own error,
along the vendor's curves for the temperature. Until now a stored percentage within 25 points of
what the voltage said was believed and never corrected, and once 0 was stored nothing was stored
again: a phone at 4 % could show 15 and go out. `gauge-test.c` runs 400 batteries through it.

Below 3.25 V under load, or when the next load would get there, the A55, the A76 and the GPU slow
down in steps, as the vendor's 6.6 does and 6.18 did not. Overclocking ends at 15 %.

## Daily use (`daily/`, `vendor/apply-618.py`)
The third set of these images runs on the phone with its own data: the PIN opens, the power key
restarts. The first one called the right PIN wrong, could not be restarted with the power key,
and hung after about half an hour. Open: a faint noise (the ultrasound proximity sensor, which
switches the earpiece and a microphone on and off with the screen) and now and then a flicker
when the screen goes on or off. What was wrong:

- Holding the power key did nothing. `mtk-pmic-keys` took the bits of MT6397 for those of the
  MT6358 family, and with them cleared the one that lets the key reset the phone. The test
  images had a timer of their own that hid this; the daily kernel did not. The bits are right
  now, as in the module of kernel 6.6.
- The PIN: the storage answers the first command to the protected memory with "unit attention"
  after it was reset. `sea-rpmb` passed that on as an error, and the secure system did without
  its counters until the next start. Now it repeats the command, as the driver of 6.6 does; the
  log of android28 has that one repetition and no failure after it. It also loads in the first
  stage and wakes the storage, again as with 6.6.
- The hang left no log. The screen stood still and went dark, with the torch on and about when
  the phone may have been let go to sleep; the torch stayed on for hours, so nothing ever reset
  the chip. **The cause is not known.** What is known is why nothing ended it, see the table:
  the watchdog of the chip was set to raise an interrupt first (mode 0x5d, from the boot
  loader; now it resets at once), a driver that does not return from suspend was waited for
  without end, and Android switches the detector of hung tasks off. Until more is known the
  torch keeps the phone from deep sleep.

Restarting, switching off and crashing are otherwise left to what the kernel has for it:

| | kernel 6.6 on this phone | here |
| --- | --- | --- |
| power key held | the PMIC resets, `long-press-mode` in the device tree | the same |
| a processor hangs | MediaTek's `aee_hangdet` panics after about 30 s | `CONFIG_BOOTPARAM_SOFTLOCKUP_PANIC`, `..._HARDLOCKUP_PANIC`, 20 s |
| all of them hang | watchdog of the chip, 31 s | the same, `mtk_wdt` |
| a driver hangs in suspend or resume | only if all processors hang with it | `pm.dpm_watchdog_enabled=1`, 25 s; part of 6.18, off by default |
| a task hangs, such as on the storage | no restart in this ROM | Android's own `ro.khungtask.enable=true`, 12 minutes, found after 12 to 24 |
| panic | restarts at once, `CONFIG_PANIC_TIMEOUT=-1` | the same |
| power off | `rtc-mt6397` takes back the alarm, then PSCI | the same |

"Restart to the boot loader" used to end in Android. The boot loader had found a note of an old
crash in its piece of SRAM; it then switches the phone off and on by the PMIC, and the target in
the watchdog's register is gone. `sea-bootinfo` clears that note at every start, as the phone's
other kernels do.

What the logs of the turbo kernel with root in daily use showed:

- The camera opened until the screen had been off, and then never again before a restart; face
  unlock and stabilised video went with it. The link from the image processor to the scaler
  (`mdp_mt6781.c`) asked three clocks whether it was on, and the third does not exist on this
  chip, so it was never found on and never switched off: 1380 uses were still counted. The
  power of the block goes with the screen and takes the real switch with it, but the kernel
  believed the clock was on and did not set it again. The image processor then waits for the
  scaler, MediaTek's camera service gives up after some seconds and ends itself. Kernel 6.6
  asks the two clocks there are, and so does this now.
- "USB debugging" without a cable. The end of a connection was only told if the controller had
  seen the bus go quiet, which no log ever showed. Now it is also told when the charger has no
  supply and no computer counts frames on the bus.
- A flash of dark green when the screen goes on. The panel came up from zero in steps, and at
  the lowest ones it shows green blotches. The first brightness is now taken at once. That this
  is the cause is a guess from how it looks when going off.
- The same flash was still there at times. The panel was switched on with a brightness of zero
  and Android's first brightness came some frames later; zero is not black on it. The picture is
  now switched on together with the first brightness.
- The screen came a second after the power key. The last message of a driver while the phone
  wakes up had no line end (the face detector's), and 6.18 waits up to a second for such a
  message to be complete before anything else runs. Each wake-up took it, those by Wi-Fi as well,
  so it cost sleep too: 1012 ms before, 12 ms now in QEMU with a driver that does the same.
- The touch controller kept the phone awake for half a second for every touch in a pocket.
- In fastbootd a transfer of 64 MB stopped half way (the computer's write timed out). Why is not
  known. The USB driver now looks twice a second for a request that stands still, writes down
  what the controller knows and takes a packet that waits; it also no longer goes through the
  core's run time power management, which writes all registers back without a lock.
- The infrared transmitter: `/dev/spidev3.0`, which the vendor's service opens, was missing.
- OrangeFox restarted over and over. No log of it exists. The ramdisk no longer gives it more
  modules than Android starts with.
- Calls are still silent, although the stream to the modem now opens and runs and every switch
  on the way is set. The sound driver writes down six times in a call what reaches the earpiece
  and what leaves the microphone ("call: to the ear ..."), which tells the silent end.
- No deep sleep: in 55 s with the screen off nothing in the kernel held the phone awake, and
  Android never asked for it. That is an app's wake lock.

After such a restart the last messages of the kernel are in Android's own notes, no root needed:
`adb shell dumpsys dropbox --print SYSTEM_LAST_KMSG`, once the phone is unlocked.

The timers that used to be in every kernel for this phone (15 s for the drivers to finish, 10 s
of power key) are only in the test kernels now, and say so in the log if they were needed.

`build.sh` makes the kernel for this; `TEST=1 build.sh` adds `sea-test.config`, without which
the test images below do not start. The daily one has none of their locks and timers.

`daily/mkdaily.py boot.img vendor_boot.img out-sea/dist out` makes three images:

- `boot.img`: the kernel in the header and with the ramdisk of the phone's own boot image. The
  version in that header is part of what the keys of /data are bound to, so it stays. The
  ramdisk gets one more property, `ro.khungtask.enable=true`.
- `vendor_boot.img`: the given one (stock, or with OrangeFox) with its modules and device tree
  replaced. Only what is needed to mount the partitions, show a picture and take a touch.
- `odm_dlkm.img`: all other modules. A failing module there does not keep Android from
  starting, one in vendor_boot does. Kernel 6.6 has nothing in that partition, so its own
  modules in vendor_dlkm stay where they are.

`vendor/apply-618.py TREE` adds to an unpacked vendor image what this kernel needs: a script
that loads odm_dlkm, rules for SELinux, labels. The script ends at once on any other kernel.
Then one vendor image serves both kernels, and changing between them means to write boot and
vendor_boot, nothing else.

Checked in QEMU with the ROM's own system, vendor and the images above, on simulated hardware:
both init stages, all partitions, every module of odm_dlkm except FM (its chip is not
simulated), the Wi-Fi and Bluetooth drivers, the low power modules, zram, charge cycles,
charging while off, and OrangeFox up to its own program. It cannot go beyond the keys of
/data there, as there is no secure system.

/data between the two kernels was checked in QEMU as well, with the ROM's own f2fs tools: made
and filled by 6.6, changed by 6.18, read back and changed by 6.6, and again after 6.18 was
killed while writing. With the encryption, compression and case folding the ROM uses. No file
differed and fsck found nothing.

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
The modules in `mtk/modules.stage2` load right before init, as in the stock boot.
Drivers that touch hardware another driver powers or maps are only loaded once
that driver is bound (`gate[]` in `android.c`). If the phone resets before the
first log is out, the next boot recognises it in pstore and leaves these modules
out once, so that the log can be copied.

Checked in QEMU. With the real modules (no MT6781 hardware) the gates close and
the log is still exported. With test-only stand-ins for the power controller,
secure calls, GPU rails and GPU PLL, all SMI larbs, the IOMMU and the 13 display
components bind, the DRM device registers at 1080x2400, the GPU frequency table
is built and Mali probes up to reading the GPU ID. Real registers, picture and
rendering are untested.

The sixth run never left the Mi logo: no white bar, so the kernel was not
entered. Its boot image was 22.1 MB. Moving the modules to vendor_boot
(`testimg/mkvendor.py`, in place of the 6.6 ones) fixed it. The exact reason is
unknown: the bootloader log shows a 6.6 image with a bigger kernel starting, but
that one had a valid AVB footer and ours do not. `mkandroid.py` stays below the
largest size that worked. Always flash (and restore) boot
and vendor_boot together. LOG.TXT also includes the bootloader's log (`expdb`).

The seventh run loaded all 23 modules on the phone at 60 s: IOMMU, 13 display
components, DRM at 1080x2400, GPU at 300 and 950 MHz, Mali probed as `mali0`, and
the composer HAL stopped crashing. Two things kept Android from drawing:
- `/dev/mali0` stayed root-only. The ROM does `chmod 666` once, in post-fs-data,
  long before 60 s. Hence the early load now.
- `system_server` died with "Failed to create ashmem". In android17-6.18 ashmem
  is written in Rust, which this build leaves out.
  `drivers/staging/android/ashmem_c.c` is the C driver from android16-6.12 with
  the memfd ioctls of the Rust version.

The log text looked sheared after the display driver took over because the
bootloader's second layer has a pitch of 1088 pixels, not 1080. `seafb` now
draws each buffer with its own pitch.

The eighth run kept Android up for at least 10 minutes. All modules loaded 1 to
2 s after power-on, before init. SurfaceFlinger and the boot animation created
GPU contexts, and the composer switched the panel between 60 and 90 Hz without
errors. The screen went black because the first GPU job was refused ("Stride 72
passed to job_submit"): the vendor's Mali library uses MediaTek's 72-byte job
layout. `CONFIG_MALI_MTK_GPU_BM_2` selects it; the module now accepts the same
two sizes (64 and 72) as the stock one. The bandwidth predictor behind that
option stays out.

`mtk/sea_touch.c` is a small driver for the FT3418 touch controller (points
only). In the eighth run every read timed out and held up the boot for 8 s. The
MT6781 I2C controller lacks the DMA mode bits that the MT8192 settings turn on;
`i2c-mt65xx` now has an `mt6781` entry with the values of MediaTek's driver.

Bring-up kernels refuse to suspend (Android asks for it when the screen turns
off), the power and volume-up keys work through `mtk-pmic-keys`, and the
collector raises the screen timeout to 30 minutes.

The ninth run stayed up for 20 minutes without a kernel error. The GPU draws the
boot animation, touch and keys deliver events, and `system_server` starts all its
services. It then restarted every 65 s, for one reason with a second one behind:
- `PersistentDataBlockService` must write to the `frp` partition, which is
  read-only here. It now gets an unchanged copy in RAM, on a loop device.
- The audio HAL waits 51 s for the Wi-Fi/Bluetooth chip, which has no driver yet,
  and every audio call of `system_server` waits 5 s with it. The collector sets
  `vendor.connsys.driver.ready` so that the HAL fails at once instead.

Holding the power key restarts the phone: the PMIC does it after about 8 s, and in bring-up
kernels a timer after 15 s if the PMIC did not.

The tenth run booted Android 17 to the launcher in 103 s and ran for over 10
minutes without a kernel error. Display, GPU, touch, power and volume-up worked.

### Stage 3: keys, battery, vibration, sound

Loaded after stage 2, about 2 s after power-on (`mtk/modules.stage3`). If the
previous boot died early with stage 3 loaded, only stage 3 is skipped. All of it
was tested in QEMU against a RAM-backed PMIC and audio block first.
- Volume down: `mtk-kpd`, the SoC keypad.
- `mtk/sea_battery.c`: `battery` and `usb` power supplies from the MT6366 ADC and
  fuel gauge and the BQ25890 status register. The charger keeps the bootloader's
  settings: no fast charging, no thermal limits. The percentage starts from the one
  the 6.6 kernel keeps in the PMIC and follows the PMIC's charge counter.
- `mtk/sea_haptic.c`: AW8622 vibrator over PWM with a generated 208 Hz sine, behind
  the sysfs files the vendor's vibrator service writes.
- Sound: MediaTek's MT6781 audio block, MT6366 codec and AW87xxx amplifier
  drivers (`mtk/Kbuild.sound`). Playback and capture streams open, run and close in
  QEMU. The audio DSP, headset detection, FM and Bluetooth audio are left out.

In the eleventh run volume down, vibration and battery status worked. Sound played
into silent amplifiers: the AW87xxx driver of the module sources misreads the
header of `/vendor/firmware/aw87xxx_acf.bin`; the MindOne one reads it. The
percentage was 31 where 6.6 showed 54: it came from the voltage alone, and around
50 % the curve is so flat that 50 mV are 12 points.

`com.android.phone` still restarts every few seconds: the radio service exits
without a modem driver.

### Stage 4: modules the ROM loads itself

The ROM's scripts insert Wi-Fi, Bluetooth and GPS modules by name from
`/vendor_dlkm/lib/modules`. `mtk/build.sh` builds them (`modules.vendor`) and
`android.c` puts them in that place with a bind mount, so the partition and its 6.6
modules stay untouched. Sources: the connectivity modules of the mt6789-transsion
project with the MT6781 files selected (`connectivity.patch`). Two things differ from
MT6789: the chip's memory window has to be opened through `emi-mpu`, and the radio
supply `vcn33` is one regulator here (`dts/sea.dts`). In QEMU the driver goes through
the same steps as the stock boot log up to the first answer from the chip.

Mali's probe read its device structure after freeing it whenever the probe failed
or was deferred. QEMU caught it.

Log drive timing: 50 s, refreshed at 150 s; at 300 s again together with a root
shell on a USB serial port (COM port on Windows, no driver needed), then
refreshed every 5 minutes. After 30 minutes the phone restarts to fastboot.

In the twelfth run Wi-Fi, Bluetooth and the hotspot worked. Nothing that plays
sound or video did: the vendor image declares the codec store
`IComponentStore/dolby`, but its service only registers the older HIDL one, so
`mediaserver` waits forever. `android.c` hides the vendor's codec declaration;
Android's software codecs remain.

**That run also stored a wrong year in the phone's clock chip.** Upstream
`rtc-mt6397` counts from 1900 where the MT6781 boot loader and the vendor kernels
count from 1968. The boot loader then showed 2094 and the 6.6 system no longer got
past the logo (cause not proven). The driver now uses 1968 on MT6781 and repairs a
stored year when it loads. Do not use kernels between f485936f1 and this change.

The fourteenth run confirmed sound, video, Dolby and Bluetooth audio, with the clock
right from the start.

### Stage 5: sensors, headset. Stage 6: modem

The remaining vendor modules come from the same sources plus what those lack for MT6781,
which Motorola's published 6.6 modules have (`mtk/vendor-set.files`), adapted to 6.18 by
`mtk/vendor-set.patch`. `mtk/build.sh` builds all of them; the collector loads two groups
after stage 4, each skipped like the other stages if the previous boot died early (7 to
10 are described with the seventeenth run):
- `mtk/modules.stage5`: SCP (the co-processor the motion and light sensors hang on) and
  the sensor drivers.
- `mtk/modules.stage6`: modem interface (`ccci`) and mobile data (`ccmni`, `dpmaif`).

Headset detection (`mt6358-accdet`) loads with the sound drivers in stage 3.
`sea_test_stubs.c` stands in for the DVFSRC, EMI and devapc modules, which stay out: the
bus and Vcore keep the boot loader's operating point.

The modem and several services look for calibration data. `android.c` mounts `nvdata`,
`nvcfg`, `persist`, `protect1` and `protect2` read-only and puts a RAM layer on top.

All of this ran in QEMU without a kernel error, with registers that read as all ones.
There SCP and modem never answer, so only the phone can show whether they start.

The fifteenth run stopped 0.3 s into Android: init passes every mount whose source is
called `overlay` to `overlay_remounter`, which gave up on those RAM layers. They have
another source name since, and the emulator's stand-in for init makes the same check.
Before that the SCP firmware started and answered, and the modem driver printed the
same lines as under the 6.6 kernel; whether modem and sensors work is still open. If
init dies the collector now says so on the screen and returns to fastboot 5 minutes
later.

The sixteenth run got to the boot animation. The battery ADC has its calibration and
the modem's thermistor reads what it does under 6.6. Starting the modem killed its
driver: the MT6789 sources have two bits of `power_flow_config` the other way round,
so it took a voltage step that the stock MT6781 driver leaves out (bit 4 there, checked
in the stock module and its log). It died holding a regulator lock and the storage hung
behind it. The bits are back in place. If Android never reports `sys.boot_completed`,
the next start of the same build leaves out the stage that began last; tried in QEMU over
three starts.

The seventeenth run (Android 17, EvolutionX) had the modem with IMS, rotation and
automatic brightness, and brought these to light:

- Wired headset: accdet raised 4.8 million interrupts nobody handled. The audio group
  of the MT6366 is bit 7 of its top interrupt register, upstream's header says 6.
- microSD: the driver was not in the image, and the slot's supply was the regulator
  that needs the slot switch's interrupt.
- Battery: the bootloader leaves 500 mA of input and 448 mA of charge, less than
  Android takes. `sea-battery` now sets both every 5 s, by the kind of supply and the
  battery's temperature.
- 90 Hz had the colours of 60 Hz: the panel command that changes the gamma was in
  the driver but only goes out with `change_fps_by_vfp_send_cmd`. After screen off the
  panel also came back in 60 Hz settings whatever the rate.
- Green blotches while the screen went off: Xiaomi's driver waits 50 ms before it
  sets brightness 0, so that the black frame is there first. This one does now, too.
- Double tap to wake: the touch controller goes to its gesture mode with the screen
  off (`/proc/tp_gesture`, on by default), or to sleep if that is switched off.
- Fingerprint: `sea-fpc` powers and resets the FPC sensor and passes its interrupt on;
  the picture is read by the vendor's trusted application. Not tried yet.

Stage 8, CPU temperature and frequency:

- `lvts_thermal` stays in stage 8, together with the board's two thermistors
  (`thermal-generic-adc`). The zones carry the names the vendor's thermal service asks for.
- Stage 12, last of all: `sea_cpufreq.c`. The nineteenth run hung as soon as this driver
  set a PLL itself, the way upstream does on the MT8186. Xiaomi's kernels leave PLLs and
  voltages to the firmware of the SSPM, so this one does too: tables go to shared memory,
  three commands go through `sspm.ko`, and after that a request is one write. The tables
  match the stock ones for the 6781T entry by entry. In QEMU a stand-in for the firmware
  takes the commands and follows the requests.
- `lvts_thermal` (upstream) knows the MT6781 now. The CPU slows down from 85 degrees;
  there is no trip that switches the phone off, the chip's own reset at 117 stays.

Stage 9, cameras: MediaTek's `isp6s_lag` drivers with the eleven sensor drivers and power
sequences Xiaomi published for this phone, autofocus (DW9800V), calibration memory and
flash (OCP8132, refused below 10 % battery). `sea_camera/` in `vendor-set.patch` stands
in for the bandwidth and secure-path modules: it sets the clocks and raises Vcore to
800 mV while a sensor mode needs the faster ISP clock.

Stage 10, proximity sensor. It is ultrasound: the sensor hub plays a tone through the
earpiece and listens. It is loaded with stage 3, as it adds a stream and controls to
the sound card, but counts as the newest stage; `modules.card` holds the card's own
driver, which goes without that stream if the engine is missing.

- `elliptic-ultrasound` is Xiaomi's driver, with the numbers of Xiaomi's 4.19 source,
  which the stock 6.6 modules share: IPI 35, sensor 73, 32 KiB of debug memory.
- `ultra_ipi.c` knows both message formats that firmwares of this phone use.
- Android's half does not work under 6.6 either: `libnotifyaudiohal.so` in the AOSP
  vendor images for this phone is the one of the AIDL audio service, but these images
  carry the HIDL one. The library of the stock MIUI vendor speaks HIDL. Put it at
  `dist/notify.so` before `mkvendor.py` and the test image mounts it over the other.

### What the nineteenth run showed

The CPU driver hung the phone (above). The next start left out stages 8 to 10, so cameras
and proximity were never loaded. A start now leaves out only the stage in which the one
before it stopped, until the phone is switched off completely.

- Lock screen and fingerprint: the daemon of the trusted system waits to hear that `/data`
  is decrypted, which nothing says when `/data` is a RAM disk. The test image now does.
- microSD: the driver found the card, but the test image's fstab had no line for `vold`.
- Bluetooth: `libbt-vendor.so` in the vendor image uses a pointer it never checks when
  Bluetooth is switched off. Not a kernel problem.
- Screen off: brightness 0 now switches the panel off (0x28) rather than dimming it to 0,
  and it comes back on with the next brightness.
- Charging: `sea-battery` asks a wall charger for 9 V once (up to 18 W), and only below
  90 % and 43 degrees. The 33 W path (charge pump) is still open. The files it offers sit
  where the vendor's SELinux policy expects them.
- `sea-socinfo`: the chip's name in `/proc/cpuinfo` and `/sys/devices/soc0`.

### What the twentieth run showed

SD card, proximity, camera preview and video, Bluetooth and the screen turning off work.
Causes found and changed for the next image:

- Taking a photo stopped the camera with an Oops in `mtk-jpeg`: on 6.18 the second
  argument of a V4L2 ioctl callback is always NULL. The handle now comes from the file.
- Two thermistors read 74 °C on a phone at 40 °C, because their table was in ADC counts
  while this ADC answers in millivolts. Android throttled for it.
- The wall charger was taken for an unknown one: the pull-up of the USB gadget disturbs the
  charger chip's look at D+/D-. The PHY now lets go of them for a second look.
- Restart from the ROM: the image held it back on purpose. It passes once Android is up.
- No screen lock: the secure system was asked for its storage before the folders existed.
- The lens motor had no supply (`vibr` of the PMIC feeds the lens here, not the vibrator).
- The GPU followed the load once in 100 ms by one of 49 points. MediaTek's driver waits for
  frame times that Android without MediaTek's framework never sends (`gpu_fps` stays 1). It
  now looks once a frame and takes steps of 3 to 11 points, up and down alike.

### What the twenty-first run showed

Photos, waking by a double tap and the corrected temperatures work. Causes found and
changed for the next image:

- Hardware video: every request of the vendor's `v3avpud` was refused, because the buffer
  in `struct share_obj` is 64 bytes in the 32-bit daemon and 80 in the newer header. The
  size is part of the ioctl number. The daemon asked again without a pause, which also
  cost CPU time and filled the log.
- GPU: the floor that `ged` and the power HAL ask for was refused each time ("invalid
  limiter"), because `ged` was built with the numbers of a newer chip's list. And the
  quicker steps announced for the twenty-first image were not in it: they were in one of
  the two source trees, the module came from the other. Both are in now, and `build.sh`
  stops when the trees differ in a file that both of them build.
- Charging: a switch on the board connects D+/D- either to the USB controller or to the
  charger chip (GPIO 42 and 43). Nothing moved it, so the charger chip looked at open lines
  and called a wall charger unknown: 5 V, 1 A. It is moved for the detection now. The
  charger's interrupt is used as well, where it was looked at every 5 s.
- Restart to the bootloader or recovery: the mode went into the register only at the very
  end. It is now written as soon as Android begins to shut down, and printed. In QEMU the
  display's command engine crashed in its shutdown (`mtk-cmdq` calls a hook that mt6781
  does not have, on any command error); that is fixed, and if the drivers do not finish
  in 15 s the restart goes on without them.
- The screen lock still fails. The secure side is asked twice and gives no reason; the next
  image writes down each file it asks for and tries a PIN by itself (set, check, remove).
- LOG.TXT missed the interesting minutes under 141 000 repeated lines. Repeats are counted
  instead of kept, and Android's own log has a section of its own.

### What the twenty-second run showed

- Hardware video, Wi-Fi, Bluetooth, camera and sound went on under enforcing, and the
  rehearsed suspend stopped and resumed all devices. Restart to the boot loader works.
- Charging came and went. "Charging" was reported only while the battery gained, so with the
  screen on it flickered; the limits for a warm battery were far below the vendor's (512 mA
  at 48 degrees, where it allows 2.4 A); a supply that switched off when asked for 9 V was
  asked again each time it came back; and a computer behind a cable that claims 3 A was asked
  for 2 A. All four are changed. A supply that drops out after the request stays at 5 V.
- A call had no sound in either direction. The 64-bit audio HAL starts the speech stream with
  a stop threshold of `~0U`, which means "never" there but not in the kernel, so the start
  failed for lack of data. The hostless DAI of the MT6781 was the only one without the
  conversion. `/dev/usip`, where the HAL leaves the tuning of a call for the modem, was
  missing as well (`sea-usip`). In QEMU, with the HAL's settings, both directions start now.
- The screen lock fails because the secure side finds no `/dev/rpmb0`. `sea-rpmb` provides it,
  for reading only: the test image loads it after five minutes and logs what is asked for.
  Writing there cannot be undone by flashing, so the kernel refuses it until it is known how
  the records relate to the files in `/data`.
- A USB stick was found but not mounted: the ROM's fstab names the port as the 6.6 kernel does.
- Going back to the 6.6 kernel with the charger plugged in made that kernel panic at 0.5 s
  (`usb_prepare_clock` from its charger driver), which has nothing to do with this one.

### What the twenty-fourth run showed

- 9 V from USB PD works: 2.5 A into the battery at 39 to 41 degrees. Android starts, and
  enforcing began at 95 s, after Android had finished; the ROM looks at that moment and
  complains, so it begins at about 7 s now.
- A stick in the port was fed (5 V) and never seen. The controller only looks at its ID
  input when a session begins, and mainline sets the session bit first and the PHY to host
  afterwards. `musb/mediatek.c` now ends the session, lets the PHY report "no VBUS", and
  begins a new one as a host, like MediaTek's driver; it tries up to eight times and writes
  what it sees to the log. A gadget driver that comes or goes, which this image's log drive
  and Android both do, no longer ends the session of a host.
- The screen flashed in lines at low brightness. Each change between 60 and 90 Hz stopped
  the video, sent the panel its settings and started it again. They now go out in the pause
  after a frame, like a new brightness, and the frame length changes one frame later.
- The firmware refused every one of the tries to switch a processor off, awake or asleep:
  it wants to be told first that the kernel's side is ready, which `mtk-lpm` does. See
  "Enforcing, and sleep".
- Raise to wake woke the phone in a loop when it lay on its face or side. The sensor hub
  says which way the phone was turned; MediaTek's driver drops that and reports a pickup.
- No charge cycles were reported to Android.

A phone that is off and charging showed the battery once and never again, on this kernel as
on 4.19 and 6.6: the panel wakes up with a brightness of zero, and only Android sets one. The
panel driver now does when the boot loader says the phone is only charging.

### What the twenty-fifth run showed

- The firmware switches processors, clusters and the whole processor block off now. The sleep
  test ended at its second step because the power key was pressed during it; it gave up there,
  and so Android was never allowed to sleep. It now goes on the next time the screen is off.
- SELinux refused from second 6 on, and Android started.
- A stick was seen, at high speed. Its first transfer failed: the USB controller's driver can
  only address 4 GB, the buffer lay above that, and `swiotlb=noforce` in the phone's device
  tree takes the kernel its bounce buffer. The bring-up kernel now keeps 8 MB in that case.
  In QEMU, a USB controller held to 32 bits fails the same way with the old kernel and reads
  the stick with this one.
- Xiaomi's supply passed the check by the ROM's service and offered PPS up to 11 V and 3 A.
  The pump did not start: the chip is an SC8551A, which has no alarm registers, and the driver
  wanted those set as well. The service also repeated its check every minute, as
  `pd_authentication` always read 0.
- The lock screen: the gatekeeper answered with an error within 6 ms and never asked for the
  replay protected memory. On the 6.6 kernel the secure system opens `/dev/rpmb0` once, 0.3 s
  after it started; here the driver came at second 300. It comes before the secure system now.
  It still only reads: with an empty `/data`, Android asks the secure side to forget all users,
  and that memory has the records of the phone's real one.
- The whole screen flashed at changes between 60 and 90 Hz. The new length of the pause came
  one frame too early. Xiaomi's 4.19 kernel for this phone (`sea-t-oss`) waits for the first
  frame with the new settings to pass; so does this one now.
- Raise to wake worked at times. The same 4.19 sources have the hub report each change (not one
  event per question) and pass on its number, 1 or 2. These two lines replace what the
  twenty-fifth image had for it.
- The charge cycles are in `old_fg_data0`; `old_fg_data` was left behind by an older vendor.

### What the twenty-sixth run showed

- Android sleeps, a stick can be read, the charge cycles are there, the pump charges, raise to
  wake works, and the power key lights the screen of a phone that is off and charging.
- That sleep was a light one: 26 MHz off for 0 % of the time, 96 % on the 6.6 kernel. Two
  reasons, both missing pieces of this port:
  - The radio chip woke the processors 30 microseconds after each start of sleep, 324 times out
    of 325. Its firmware writes its log to memory and rings for someone to fetch it. The sources
    had `CONFIG_MTK_CONNSYS_DEDICATED_LOG_PATH` off, so nobody answered, and its controller
    never slept. The phone's own modules are built with it.
  - The firmware named clocks that were on: those of USB, whose driver never stopped them,
    and those of four SPI ports and the audio DSP, which the boot loader leaves on. The 6.6
    kernel has `clk-disable-unused` for these, with the list in the phone's device tree. It is
    stage 15 now. Of that list, everything that was on without a user in the log of this run
    is switched off; `musb` stops its clocks and the PHY when the system goes to sleep.
- With a computer on the cable and the screen off, the drive came and went: the phone went to
  sleep every second or so. MediaTek's USB driver holds "USB suspend lock" as long as the port
  is in use. So does this one now, for a computer that has given the device an address and for
  something on the port as a host; it looks every five seconds whether that is still there.
  `sea-battery` keeps the phone awake for five seconds after anything happens on the port, and
  as long as something goes into the battery: its temperature decides how much may, and nobody
  looks at it during sleep. The charge cycles count from the PMIC's counter now, which goes on
  during sleep.
- The screen still flashed at times between 60 and 90 Hz. The three commands to the panel take
  about as long as its pause at 90 Hz, 20 lines or 91 microseconds; the last, which makes the
  others count, could slip into the next frame. Xiaomi's kernel sends the first two ahead of the
  picture on the way to 60 Hz. So does this one now.
- The lock screen: the secure system did open `/dev/rpmb0` in time, and asked for number 0x57.
  The driver knew the numbers of the 4.19 kernel, 5 to 9. The 6.6 module of the phone has 0x55
  to 0x59 for the same.

### What the twenty-seventh run showed
Deep sleep with Wi-Fi on, and no more flicker. With the phone's own data: PIN and fingerprint
work, face unlock does not, and the interface restarted once.

- `/dev/camera-fdvt` was missing. The device tree has a second node with the same compatible
  that only stands for the IOMMU; the driver took that one first, failed and never came to the
  real one. Every start of a camera then waited two seconds for the face detector, longer than
  face unlock is patient. The node without registers is now put off until the real one is there.
- VCU and the image processor started only after 33 s. They wait for a mailbox of the secure
  world, for which there is no driver, until the kernel gives up on it. `sea_stubs.c` has an
  empty one. Before that, the vendor's `v3avpud` found no `/dev/vcu` and ended, the test image
  stopped it for good, and the codec service then crashed whenever it was asked, 75 times. The
  system waits for that service, and its watchdog restarted the interface.
- zram was missing, so memory was short.
- The kernel's own domain was permissive in the test images, which hid that it may not read
  firmware: since this version it needs the permission `firmware_load` for that. Wi-Fi,
  Bluetooth, FM and the speaker amplifier would have had none.
- The amplifier's driver waited for its settings inside a shared worker and gave up after a few
  seconds. It now asks again every second for a minute, without holding anything up.
- `fuelgauged` ends at once here, as `sea-battery` does its work, and init starts it again
  every five seconds. It is stopped on this kernel.

### Can it write? (`testimg/writetest.h`)

Up to here this kernel has only read from the phone's storage, apart from 4 KiB of `misc`.
Once Android is up, the test images write to 8 MiB in the middle of `expdb`, the partition for
crash dumps: large and small writes, then encrypted by the storage controller and decrypted by
software, and the reverse. What was there is put back. The kernel's lock opens for exactly these
blocks and only for the collector. The results are lines "storage:" in LOG.TXT.

### Charge pump, 33 W (`sea-charge-pump`)

The SC8551A next to the charger (a BQ25970 in other phones) halves the supply's voltage and doubles the current. It does
not regulate, so the driver has the supply (USB PD with PPS) follow the battery in steps of
20 mV, five times a second. Xiaomi's supplies offer PPS only after an exchange with the ROM's
service `batterysecret`; the driver has the files that service wants, and `tcpm` passes its
messages on. Limits are below Xiaomi's: 5 A up to 39 degrees, less above, none from 45.5; up
to 85 % and 4.40 V. It stops for any fault of the chip, for readings that are old or differ,
and when the supply stops answering; a second timer switches the pump off if nobody has looked
for 1.5 s, and the chip itself does after 5 s. Then the BQ25890 goes on with 9 V. After three
failures it stays there until the plug is pulled.

A supply that resets itself looks like a plug pulled out and put back; if that happens within
ten seconds of the pump running, it counts as one of the three failures.

While the pump is in use, `tcpm` asks for 5 V after a reset of the connection, not for 9: with
9 V straight into the pump the battery got 6 A in QEMU until the driver looked again.

In QEMU, against a stand-in for the supply and an SC8551A: 2.5 A at 8.66 V in, 5 A into the
battery, steady; with an over-voltage and with lost messages it stopped and went back to 9 V.
The second timer never had to act there. The pump itself has not run on the phone yet.

### Calls (`sea-usip`, `mt6781-dai-hostless`)

The sound of a call never passes through Linux: PCM 2 of the audio block carries it between
the modem and the codec. The HAL tells the modem over `/dev/ccci_aud`, opens the
"Hostless_Speech" stream (PCM 22, capture first, then playback), sets the routes and starts it.
Kernel 6.18 refuses to open a playback stream without a route (-EINVAL in
`dpcm_fe_dai_open()`), so neither side heard the other: the log of the phone has "cannot open
device 22 for card 0: Invalid argument". Kernel 6.6 makes the same check, but when the stream
is prepared. `sound/soc/soc-pcm.c` does so again. Tried in QEMU with a card that has the
widgets, routes and streams of the MT6781 for a call, in the order of the HAL: the old kernel
fails as the phone does, the new one starts the modem and the codec in both directions, twice
in a row, and still refuses to start a stream that has no route. Not heard on the phone yet.

### Stage 14: Type-C, and USB sticks

`tcpci_rt1711h` drives the RT1715, for its role (a phone that feeds a USB stick, or takes
power) and for USB PD up to 9 V and 2 A. The USB controller starts as a device and becomes
a host when the chip says so; the 5 V for the stick come from the charger chip. If no PD
contract is there after 3 s, a wall charger is asked for 9 V the older way (QC).
The I2C buses have the numbers of the stock kernel (charger 5-006a, Type-C 9-004e).
The refusal of SCSI writes that protects the phone's storage does not apply to disks below
the phone's own USB port, so a stick can be written to.

### Enforcing, and sleep

The collector gives the files and block devices this image puts in place of the ROM's the
labels their originals have. SELinux refuses from the moment the nodes of `/data` and `misc`
have theirs, about 7 s. If Android has not finished starting after 140 s it only reports
again. The kernel's own domain stays permissive.

The twenty-third image enforced from second 8 and did not start: `ueventd` made the nodes of
the RAM disks after that, with a label `tune2fs` may not touch, so `/data` was never mounted.
The labels now follow the nodes, and enforcing follows the labels.

Sleep is suspend-to-idle; the firmware has no system suspend. The firmware also refuses to
switch off a processor, let alone the whole cluster, until `mtk-lpm-legacy` and its three
companions have told it so; they are MediaTek's, with the MT6781 parts from Motorola's
sources. The calls they make to the firmware are the same as those of the modules in the
phone's 6.6 kernel (compared by disassembly).

The collector loads them once Android is up, not before second 110. Whenever the screen has
been off for six seconds after that, without a computer, a stick or a call, it goes on with the
steps that are left: `pm_test` devices and platform, two seconds each, and one real sleep of
20 s that the clock ends. A screen that comes on in between only delays that. At minute 20 it
switches the screen off itself. LOG.TXT has how often each idle state was used and refused. If
all of that worked, Android may from then on let the phone sleep. If a boot ends in one of the
steps, the next one leaves them out, and the modules with them.

LOG.TXT is also written anew whenever the phone is plugged into a computer.

### Stage 13: hardware video codecs

`mtk-vcu` and the V4L2 codecs, last and only with the cameras' stage, whose helper module
keeps their clocks (`sea-mm`). The code is the one of the phone's 6.6 kernel, not the newer
one of the other drivers: the vendor's `v3avpud`, which programs the hardware, shares
structures with the driver that changed since. If the stage is left out, the vendor's codec
store is hidden as before. Nothing has been decoded or encoded on the phone yet.

### The phone's own data (`mkandroid.py ... --real-data`)

A boot image made this way gives Android the phone's `/data` and `/metadata` through
`dm-snapshot`: the partitions are opened for reading only, changes go to a RAM disk and
are gone with the next restart. The refusal of SCSI writes stays as it is. It answers
what an empty `/data` cannot: whether the keys of the trusted environment open on this
kernel, and whether the apps of the phone run.

A message that arrives in this mode would be lost, so apps (every uid from 10000 on) get no
network; calls, their registration and the rest of the system do. The rule is an iptables one,
set again whenever `netd` clears the list; without it the radio is switched off. The SD card
stays out, there is no root shell on USB, and LOG.TXT has only the system's own messages. The
run ends after three hours. If a boot with it does not finish, the next one uses an empty
`/data` again.

The PIN of the phone can be checked in this mode, but not set or changed. Its record is in
memory only the secure system can write, and a restart does not bring back what was there. A try
to unlock writes a count of failures; a new or deleted PIN would replace the record while the
files that belong to it are forgotten, and the phone's own PIN would be lost. So the PIN
service runs from a copy that answers `enroll`, `deleteUser` and `deleteAllUsers` with an error.
Only if that copy is in place may `sea-rpmb` write, and only after it has read once in the same
boot. With an empty `/data` it never may: Android then asks to forget all users.

Tried in QEMU with an f2fs image encrypted the way vold sets up `default-key`
(AES-256-XTS, 4 KiB sectors): Android's real first stage mounts the snapshot, the files
read back right, 29 MB of changes hold, and the disk image has the same checksum after.

### The phone's own data, loaded like the daily images (`--real-data --daily`)

The PIN was right in the test images and wrong in the daily ones, so this one differs from them
as little as a test image can. The wrapper loads what the daily `vendor_boot` has, and leaves
`odm_dlkm` and the rest to the vendor image (`vendor/init.sea618.sh`). Both kernels have the same
release for that. Still a test image: changes to /data, persist and the others go to RAM, the
PIN service cannot set or delete a PIN, the kernel refuses to write to the storage. LOG.TXT says
which modules of odm_dlkm are missing, when `/dev/rpmb0` was there and for whom, every request to
it, and what the lock screen's services say. It also has the notes Android kept of earlier boots
(`/data/system/dropbox`, system entries only), as the daily images leave no log.

After half an hour it hangs all processors on purpose (`reboot.sea_hang`, test kernels only). The
chip has to restart the phone within 31 s, and the next boot of the image says in its log whether
it did. Holding the power key for about 8 s does the same by the PMIC.

Checked in QEMU with the ROM's own system and vendor: all modules of odm_dlkm but the SD card
driver, which is left out on purpose; the watchdog's register goes from 0x5d to 0x15; switching
off and restarting with an alarm set; the hang; no write to the disk image. Not on the phone.

### Started for recovery

Without `androidboot.force_normal_boot=1` neither recovery nor Android starts. The
collector repairs the clock, prints the command in `misc`, offers LOG.TXT with the
log of the previous boot at 50 s and restarts to fastboot at 150 s.

The thirteenth run confirmed the clock repair on the phone (year 126 found, 58 on
the next start) and showed the reason for the recovery loop: `boot-fastboot` in
`misc`, which recovery could not remove because the disk is read-only here. The
collector now removes it. The kernel lets one single write pass for that: 4 KiB, the
block named beforehand by the collector, data starting with 2 KiB of zeros. In QEMU
exactly bytes 0 to 2047 of `misc` change and the slot data behind them stay.
