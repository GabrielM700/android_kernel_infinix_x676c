#!/usr/bin/env bash
# Build the MediaTek display/GPU modules for MT6781 (sea) against the kernel
# built by ../build.sh. The sources are MediaTek's device modules, already
# ported to 6.18 by the mt6789-transsion project; only the recipe, a small
# patch, the panel driver and empty hooks live here.
# Usage: mindone/sea/mtk/build.sh kernel-output-dir [module-source-dir]
set -euo pipefail
url=https://github.com/mt6789-transsion/android_kernel_devices_modules
rev=183fc353b0176301abeeefe2a74ac60e3ec8ddc4
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../../.." && pwd)
out=$(realpath "$1")
dm=$(realpath -m "${2:-$out/mtk-modules}")
mali=$out/mtk-mali
snd=$out/mtk-snd
export ARCH=arm64 LLVM=1

if [ ! -e "$dm/.sea-$rev" ]; then
	[ ! -e "$dm" ] || { echo "$dm exists but is not our checkout" >&2; exit 1; }
	git init -q "$dm"
	git -C "$dm" fetch -q --depth 1 "$url" "$rev"
	git -C "$dm" checkout -q FETCH_HEAD
	git -C "$dm" apply "$here/mtk-modules.patch"
	touch "$dm/.sea-$rev"
fi
cp "$here/Kbuild.modules" "$dm/Kbuild"
cp "$here"/sea_*.c "$dm/"
cp "$here/panel-k7sr-38-0c-0b.c" "$dm/drivers/gpu/drm/panel/"

# Mali r54p1 comes from the MindOne modules in this tree
mkdir -p "$mali/src" "$mali/inc"
cp -r "$src/mindone/modules/mali_kbase_r54/." "$mali/src/"
cp -r "$src/mindone/modules/include/drivers/gpu/mediatek/gpu_mali/mali_avalon/r54p1/." "$mali/inc/"
cp -r "$src/mindone/modules/include/mindone" "$mali/inc/"
# declares the bandwidth hooks this Mali release calls
cp "$src/mindone/modules/mtk_gpu_qos/gpu_bm.h" "$mali/inc/"
cp "$here/Kbuild.mali" "$mali/Kbuild"

# only the sound sources this phone needs, in a module tree of their own
mkdir -p "$snd/sound/soc/mediatek" "$snd/sound/soc/codecs"
cp -r "$dm/sound/soc/mediatek/common" "$dm/sound/soc/mediatek/mt6781" \
	"$dm/sound/soc/mediatek/audio_dsp" "$snd/sound/soc/mediatek/"
cp "$dm"/sound/soc/codecs/mt6358* "$snd/sound/soc/codecs/"
cp -r "$dm/sound/soc/codecs/aw87xxx" "$snd/sound/soc/codecs/"
cp "$here/Kbuild.sound" "$snd/Kbuild"

cd "$src"
make O="$out" M="$dm" -j"$(nproc)" modules
make O="$out" M="$mali" DM="$dm" KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers" \
	-j"$(nproc)" modules
make O="$out" M="$snd" DM="$dm" KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers" \
	-j"$(nproc)" modules

dist=$out/dist
[ -d "$dist/modules" ] || { echo "run ../build.sh first" >&2; exit 1; }
cat "$here/modules.stage2" "$here/modules.stage3" | while read -r m; do
	[ -n "$m" ] || continue
	ko=$dm/$m
	[ -e "$ko" ] || ko=$mali/$m
	[ -e "$ko" ] || ko=$snd/$m
	llvm-strip -S -o "$dist/modules/$m" "$ko"
done
cp "$here/modules.stage2" "$here/modules.stage3" "$dist/"
# replaces the upstream "system" DMA-BUF heap, so it has to be there early
llvm-strip -S -o "$dist/modules/system_heap.ko" "$dm/system_heap.ko"
grep -qx system_heap.ko "$dist/modules.load" ||
	echo system_heap.ko >> "$dist/modules.load"
echo "MediaTek modules in $dist/modules"
