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
# Wi-Fi/Bluetooth/GPS come from the same project's connectivity modules
cn_url=https://github.com/mt6789-transsion/android_vendor_mediatek_kernel_modules
cn_rev=876cfc12cc472afa824e02b23d370b4a939f5fce
vnd=$out/mtk-vnd
conn=$out/mtk-conn
# sensors, modem, camera, codecs, charging ...: the rest of the vendor modules
full=$out/mtk-full
export ARCH=arm64 LLVM=1

if [ ! -e "$dm/.sea-$rev" ]; then
	[ ! -e "$dm" ] || { echo "$dm exists but is not our checkout" >&2; exit 1; }
	git init -q "$dm"
	git -C "$dm" fetch -q --depth 1 "$url" "$rev"
	git -C "$dm" checkout -q FETCH_HEAD
	git -C "$dm" apply "$here/mtk-modules.patch"
	touch "$dm/.sea-$rev"
fi
# GPU clocks above 950 MHz, off until asked for
if [ ! -e "$dm/.sea-gpu-oc" ]; then
	git -C "$dm" apply "$here/gpu-oc.patch"
	touch "$dm/.sea-gpu-oc"
fi
cp "$here/Kbuild.modules" "$dm/Kbuild"
cp "$here"/sea_*.c "$here"/sea_*.h "$dm/"
rm -f "$dm/sea_cpufreq.c" "$dm/sea_usip.c"	# need drivers of the other tree, see below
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
	"$dm/sound/soc/mediatek/audio_dsp" "$dm/sound/soc/mediatek/ultrasound" \
	"$snd/sound/soc/mediatek/"
cp "$dm"/sound/soc/codecs/mt6358* "$snd/sound/soc/codecs/"
# the copy in the module sources misreads the header of aw87xxx_acf.bin
rm -rf "$snd/sound/soc/codecs/aw87xxx"
cp -r "$src/mindone/modules/snd_soc_aw87xxx" "$snd/sound/soc/codecs/aw87xxx"
cp -r "$src/mindone/modules/include/mindone" "$snd/"
cp "$here/Kbuild.sound" "$snd/Kbuild"

# memory permissions and serial link of the connectivity chip
mkdir -p "$vnd/drivers/misc/mediatek" "$vnd/drivers/memory/mediatek"
cp -r "$dm/drivers/misc/mediatek/btif" "$vnd/drivers/misc/mediatek/"
cp -r "$dm/drivers/memory/mediatek/emi_legacy" "$vnd/drivers/memory/mediatek/"
cp "$here/sea_test_stubs.c" "$vnd/sea-test-stubs.c"
cp "$here/Kbuild.vendor" "$vnd/Kbuild"
if [ ! -e "$conn/.sea-$cn_rev" ]; then
	rm -rf "$conn"
	git init -q "$conn"
	git -C "$conn" remote add origin "$cn_url"
	git -C "$conn" sparse-checkout set connectivity
	git -C "$conn" fetch -q --depth 1 --filter=blob:none origin "$cn_rev"
	git -C "$conn" checkout -q FETCH_HEAD
	git -C "$conn" apply "$here/connectivity.patch"
	touch "$conn/.sea-$cn_rev"
fi
cp "$here/Kbuild.conn" "$conn/Kbuild"
# the sources look for each other below this path
mkdir -p "$out/mtk-top/vendor/mediatek"
ln -sfn "$conn" "$out/mtk-top/vendor/mediatek/kernel_modules"

# The same sources plus what they lack for MT6781, mostly makefiles, taken from
# Motorola's published 6.6 modules (vendor-set.files); vendor-set.patch adapts
# both to 6.18 and brings the options of the stock kernel (sea_ext.mk, sea_ext.h).
mo_url=https://github.com/MotorolaMobilityLLC/kernel-kernel_device_modules-6.6
mo_rev=9b049a46b9fc6b08372fb1bb782d0f49dc7c9ef1
sum=$(cat "$here/vendor-set.files" "$here/vendor-set.patch" | sha256sum | cut -c1-16)
if [ ! -e "$full/.sea-$sum" ]; then
	rm -rf "$full"
	git clone -q --shared --no-checkout "$dm" "$full"
	git -C "$full" checkout -q "$rev"
	git -C "$full" remote add moto "$mo_url"
	git -C "$full" fetch -q --depth 1 --filter=blob:none moto "$mo_rev"
	mo=$(git -C "$full" rev-parse FETCH_HEAD)
	# all files in one request, checkout alone would ask for them one by one
	git -C "$full" ls-tree -r "$mo" |
		awk -F'\t' 'NR == FNR { want[$0]; next } $2 in want { split($1, a, " "); print a[3] }' \
			"$here/vendor-set.files" - |
		git -C "$full" -c fetch.negotiationAlgorithm=noop fetch -q moto --no-tags \
			--no-write-fetch-head --filter=blob:none --stdin
	git -C "$full" checkout -q "$mo" --pathspec-from-file="$here/vendor-set.files"
	git -C "$full" apply --index "$here/vendor-set.patch"
	git -C "$full" apply "$here/gpu-oc.patch"
	touch "$full/.sea-$sum"
fi

# a source that both trees have must be the same one: the module of $dm is the one used
grep -oE '[^ ]+\.o( |$)' "$dm/Kbuild" | sed 's/\.o *$//' | sort -u | while read -r o; do
	[ ! -e "$dm/$o.c" ] || [ ! -e "$full/$o.c" ] || cmp "$dm/$o.c" "$full/$o.c"
done
cp "$here/sea_cpufreq.c" "$here/sea_battery.h" "$here/sea_usip.c" "$full/drivers/misc/mediatek/sea/"

# governor, HMP, and Qualcomm's WALT from the 6.18 kernel that OnePlus released
op_url=https://github.com/OnePlusOSS/android_kernel_oneplus_sm8975
op_rev=0e4693b7b87268a642ba1f36e2bc63b93612daf4
sched=$out/sea-sched
mkdir -p "$sched"
sum=$(sha256sum "$here/../sched/walt.patch" | cut -c1-16)
if [ ! -e "$sched/walt/.sea-$sum" ]; then
	rm -rf "$sched/walt" "$sched/op"
	git init -q "$sched/op"
	git -C "$sched/op" remote add origin "$op_url"
	git -C "$sched/op" sparse-checkout set kernel/sched/walt include/linux/sched
	git -C "$sched/op" fetch -q --depth 1 --filter=blob:none origin "$op_rev"
	git -C "$sched/op" checkout -q FETCH_HEAD
	cp -r "$sched/op/kernel/sched/walt" "$sched/walt"
	mkdir -p "$sched/walt/include/linux/sched"
	cp "$sched/op/include/linux/sched/walt.h" "$sched/walt/include/linux/sched/"
	patch -s -p1 -d "$sched/walt" < "$here/../sched/walt.patch"
	rm -rf "$sched/op" "$sched/walt/Makefile" "$sched/walt/Kconfig"
	touch "$sched/walt/.sea-$sum"
fi
cp "$here"/../sched/*.c "$here/../sched/Kbuild" "$sched/"

cd "$src"
make O="$out" M="$dm" -j"$(nproc)" modules
make O="$out" M="$mali" DM="$dm" KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers" \
	-j"$(nproc)" modules
make O="$out" M="$snd" DM="$dm" KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers" \
	-j"$(nproc)" modules
make O="$out" M="$vnd" DM="$dm" KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers" \
	-j"$(nproc)" modules
make O="$out" M="$conn" DM="$dm" TOP="$out/mtk-top" \
	KCFLAGS="-Wno-error -Wno-missing-prototypes -Wno-missing-declarations -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-implicit-fallthrough" \
	KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers $vnd/Module.symvers" \
	-j"$(nproc)" modules
# The warnings about unknown symbols concern modules for other phones that share a
# directory; package.py leaves out what cannot be loaded.
make O="$out" M="$full" KBUILD_MODPOST_WARN=1 \
	KCFLAGS="-Wno-error -Wno-missing-prototypes -Wno-missing-declarations -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-implicit-fallthrough -Wno-undef -Wno-visibility -Wno-error=incompatible-pointer-types -Wno-error=int-conversion" \
	KBUILD_EXTRA_SYMBOLS="$dm/Module.symvers $snd/Module.symvers" \
	-j"$(nproc)" modules
# stand-ins for modules the cameras do not need; see the Kbuild there
make O="$out" M="$full/drivers/misc/mediatek/sea_camera" KBUILD_MODPOST_WARN=1 \
	KCFLAGS="-Wno-error -Wno-missing-prototypes -Wno-undef" modules
make O="$out" M="$sched" -j"$(nproc)" modules

dist=$out/dist
[ -d "$dist/modules" ] || { echo "run ../build.sh first" >&2; exit 1; }
cat "$here/modules.stage2" "$here/modules.stage3" "$here/modules.card" | while read -r m; do
	[ -n "$m" ] || continue
	ko=$dm/$m
	[ -e "$ko" ] || ko=$mali/$m
	[ -e "$ko" ] || ko=$snd/$m
	# or a module of the kernel itself, already in place
	[ -e "$ko" ] || [ ! -e "$dist/modules/$m" ] || continue
	llvm-strip -S -o "$dist/modules/$m" "$ko"
done
cp "$here/modules.stage2" "$here/modules.stage3" "$here/modules.card" "$dist/"
# replaces the upstream "system" DMA-BUF heap, so it has to be there early
llvm-strip -S -o "$dist/modules/system_heap.ko" "$dm/system_heap.ko"
grep -qx system_heap.ko "$dist/modules.load" ||
	echo system_heap.ko >> "$dist/modules.load"
echo "MediaTek modules in $dist/modules"

# modules the ROM's own scripts load by name, with the index files they need
rm -rf "$dist/vendor"
mkdir "$dist/vendor"
while read -r m; do
	ko=$(find "$vnd" "$conn" "$dist/modules" -name "$m" | head -n 1)
	[ -n "$ko" ] || { echo "$m was not built" >&2; exit 1; }
	llvm-strip -S -o "$dist/vendor/$m" "$ko"
done < "$here/modules.vendor"
python3 -I "$here/modindex.py" "$dist/vendor" "$here/modules.vendor"
echo "vendor modules in $dist/vendor"

# later stages of the test image
cp "$dist/vendor/emi-mpu.ko" "$dist/modules/"
llvm-strip -S -o "$dist/modules/sea-test-stubs.ko" "$vnd/sea-test-stubs.ko"
cat "$here/modules.early" "$here"/modules.stage[5-9] "$here"/modules.stage1[02345] "$here/modules.sleep" | while read -r m; do
	[ -n "$m" ] || continue
	ko=$(find "$full" -name "$m" | head -n 1)
	[ -n "$ko" ] || ko=$(find "$dm" -name "$m" | head -n 1)
	[ -z "$ko" ] || llvm-strip -S -o "$dist/modules/$m" "$ko"
	[ -e "$dist/modules/$m" ] || { echo "$m was not built" >&2; exit 1; }
done
cp "$here/modules.early" "$here"/modules.stage[5-9] "$here"/modules.stage1[02345] "$here/modules.sleep" "$dist/"
while read -r m; do
	llvm-strip -S -o "$dist/modules/$m" "$sched/$m"
done < "$here/../daily/modules.sched"

# everything under the names of the stock vendor_dlkm and system_dlkm
python3 -I "$here/package.py" "$out" "$here/stock" "$dist/dlkm"
