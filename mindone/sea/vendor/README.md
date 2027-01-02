# Changes to the vendor image

For the AOSP vendor image of the sea; they serve kernel 6.6 and 6.18 alike.

- `libpowerhal.c` -> `lib64/libpowerhal.so` (`vendor_file`): MediaTek's power service passes
  every request on to this library, which the image lacks. Touch and app start raise CPU and
  GPU floors for a limited time.
- `mapper50.c` -> `lib64/hw/mapper.mediatek.so`, the original renamed to
  `mapper.mediatek-base.so` (both `same_process_hal_file`): SMPTE ST 2094-50 metadata, kept
  in one more page of shared memory per buffer that `patch_alloc.py` makes the allocator
  reserve.
- `init.sea.balance.rc` -> `etc/init/`: background tasks on four small cores, GPU steps.
- `patch_eis.py`: changes `lib64/libmtkcam_metastore.so` so that camera apps are offered
  Android's video stabilization; `persist.vendor.camera.eis.enable` 0 takes it away again.
- `patch_gbuffer.py`: six libraries of MediaTek and Xiaomi reserve 256 bytes for a
  `GraphicBuffer`, which has 3376 in this vendor's `libui.so`. Stabilization (Vidhance) makes such
  buffers, and each one wiped 3 kB of the camera service, with any kernel. `sea eis` of
  `turbo/oc-module` puts corrected copies in place until the next start.
- `patch_prox.py` with `prox/prox.c`: the sound HAL keeps the phone awake for as long as the
  ultrasound proximity sensor is on. Now it switches the sensor off ten seconds after the screen
  went off, unless there is a call of any kind, and on again with the screen.
- From the HyperOS 2 vendor of this phone (OS2.0.215.0): `lib64/soundfx/libaudiopreprocessing_mtk.so`,
  which `audio_effects.xml` names for echo cancelling in calls of apps but the image lacked, and
  `etc/security/cacerts_supl`, where `mtk_agpsd` looks for the certificates of assisted GPS. All
  else that only the HyperOS vendors have is an older version of something here, a test tool, or
  belongs to Xiaomi's own apps.
- `init.sea618.sh` also has the service `sea_tune`: OC (only where the kernel has KernelSU)
  and scheduler, by `persist.vendor.sea.oc`, `.sched` and `.gov`. Each time the phone goes
  down within an hour the next start asks for less, and after three times for nothing.
- `sepolicy-extra.cil`: appended to `vendor_sepolicy.cil`; `precompiled_sepolicy` is built
  again from it. Types ending in `_202604` belong to that vendor API level.

- `vendor64.py`: makes the image 64-bit but for the video service `v3avpud` and its libraries.
  It wants a directory `files/` next to it, which is not here: the IMS programs of the Infinix
  X6886 (`volte_imcb` with the modem's version, 0x8b for 0x8f) and the gauge of the Poco X7 Pro.

Both libraries were run under QEMU with the vendor's own files, not yet on a phone.
