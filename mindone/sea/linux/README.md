# Linux in a container on the phone's Mali-G57

For Debian 12, Ubuntu 22.04 or newer, Arch or Fedora in DroidSpaces. Android keeps `mali_kbase`;
Mesa talks to the same `/dev/mali0`. Made on 2 January 2027 from

- `ravindu644/mesa-for-android-container`, branch `zygone/wayland-dmabuf`, 7dda980: PanVK (Vulkan 1.3)
  and Zink (OpenGL 4.6 on it), in `/opt/mali-mesa`;
- `ravindu644/tensor-g1-proot-gpu`, branch `zygone/mediatek-atoms`, f3ef883: Panfrost (OpenGL 3.1),
  in `/opt/panfrost-kbase`.

`instala.sh` puts them there, `mali PROGRAM` runs something with them. Zygone's own script for desktops
(`DESKTOP_GPU=mali`) looks in the same two places and needs no `mali`.

The kernel's part:

- `mali_kbase` r54p1 has the fix for containers (PID namespaces) and MediaTek's atoms already. New:
  `kbase_jd_fence_dma_bufs()` puts a fence on the dma-bufs that an atom of PanVK names, as
  CONFIG_MALI_DMA_FENCE did, so that a Wayland compositor waits for the picture (`PANVK_KBASE_EXTRES=1`).
- `vgem.ko`, in the KernelSU module, for `/dev/dri/renderD128`: the display driver here has no render
  node. `sea linux 1`.

`build-panfrost.sh` and `cross.ini` are how the second was compiled; the first had
`-Dplatforms=x11,wayland -Dgallium-drivers=zink,softpipe -Dvulkan-drivers=panfrost -Dpanfrost-kmds=kbase
-Dglvnd=enabled -Dllvm=disabled --prefix=/opt/mali-mesa/usr`, against Ubuntu 22.04.

Tested without the phone only: `fake-g57.c` is an LD_PRELOAD library that answers like this kernel's
driver, from its own headers, with jobs that end at once. In qemu-user PanVK, Zink and Panfrost open it,
take MediaTek's atom layout (strides 64 and 72) and run `glxinfo` in an X server. What they draw is for
the phone to show.
