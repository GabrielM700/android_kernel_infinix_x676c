#!/usr/bin/env bash
# Build the MT6781 (sea) kernel, modules and DTB with plain kbuild.
# Usage: [TEST=1|TURBO=1|ROOT=1] mindone/sea/build.sh [output-dir]   (needs clang, lld, flex, bison)
# TEST=1 builds the kernel for the images of testimg/, which cannot write to the storage.
# TURBO=1 builds the one of turbo/, for the modules of the daily one.
# ROOT=1 implies TURBO=1 and adds turbo/root.config (KernelSU+SUSFS, NoMount,
#        Baseband Guard, Droidspaces, USB gadget). Same modules as the daily one.
set -euo pipefail
src=$(cd "$(dirname "$0")/../.." && pwd)
out=$(realpath -m "${1:-$src/out-sea}")
export ARCH=arm64 LLVM=1 LOCALVERSION=
cd "$src"

fragments=(mindone/sea/sea.config)
[ -z "${TEST:-}" ] || fragments+=(mindone/sea/sea-test.config)
if [ -n "${ROOT:-}" ]; then TURBO=1; fi
if [ -n "${TURBO:-}" ]; then
	fragments+=(mindone/sea/turbo/turbo.config)
	export KBUILD_BUILD_HOST=turbo	# the release has to be the same, this tells them apart
fi
[ -z "${ROOT:-}" ] || fragments+=(mindone/sea/turbo/root.config)
make O="$out" gki_defconfig
scripts/kconfig/merge_config.sh -m -O "$out" "$out/.config" "${fragments[@]}"
make O="$out" olddefconfig
# No BTF: it adds 6.6 MB and the phone's bootloader did not start a 44.5 MB
# Image, while 37.6 MB works. Other MediaTek SoCs are dropped for the same reason.
other_socs=$(sed -nE 's/^CONFIG_((PINCTRL|COMMON_CLK)_MT[0-9]+[A-Z0-9_]*)=.*/\1/p' "$out/.config" |
	grep -v MT6781 | sed 's/^/-d /')
# shellcheck disable=SC2086
scripts/config --file "$out/.config" $other_socs
scripts/config --file "$out/.config" -d DEBUG_INFO_BTF -d RUST -d MODVERSIONS \
	-d LTO_CLANG_THIN -e LTO_NONE \
	-d MTK_SCPSYS -d MTK_SCPSYS_PM_DOMAINS -d MTK_MMSYS
make O="$out" olddefconfig
while read -r line; do
	case $line in
	CONFIG_*=n) ! grep -q "^${line%n}" "$out/.config" ||
		{ echo "config option not disabled: $line" >&2; exit 1; } ;;
	CONFIG_*) grep -qx "$line" "$out/.config" ||
		{ echo "config option not applied: $line" >&2; exit 1; } ;;
	esac
done < <(cat "${fragments[@]}" | tac | awk -F= '!/^CONFIG_/ || !seen[$1]++')

# Google's record of where a kernel spends its time while the 100 most used apps start and run,
# made with this very version: the compiler lays the code out for that.
[ -z "${TURBO:-}" ] || export CLANG_AUTOFDO_PROFILE="$src/gki/aarch64/afdo/kernel.afdo"

make O="$out" -j"$(nproc)" Image modules headers

dist="$out/dist"
rm -rf "$dist"; mkdir -p "$dist/modules"
cp "$out/arch/arm64/boot/Image" "$dist/"
size=$(stat -c %s "$dist/Image")
[ "$size" -le 37700000 ] ||
	{ echo "Image is $size bytes; the bootloader is only known to take 37.7 MB" >&2; exit 1; }
"$out/scripts/dtc/dtc" -q -I dts -O dtb -o "$dist/sea.dtb" mindone/sea/dts/sea.dts
rm -rf "$out/modroot"
make O="$out" INSTALL_MOD_PATH="$out/modroot" INSTALL_MOD_STRIP=1 modules_install
find "$out/modroot" -name '*.ko' -exec cp -t "$dist/modules" {} +
# expand modules.load with every dependency, dependencies first
rel=$(cat "$out/include/config/kernel.release")
depmod -b "$out/modroot" "$rel"
python3 -I - "$out/modroot/lib/modules/$rel/modules.dep" mindone/sea/modules.load \
	> "$dist/modules.load" <<'PY'
import os, sys
deps = {}
for line in open(sys.argv[1]):
    mod, _, rest = line.partition(":")
    deps[os.path.basename(mod)] = [os.path.basename(d) for d in rest.split()]
done = []
def load(m):
    if m in done:
        return
    if m not in deps:
        sys.exit(f"module {m} was not built")
    for d in deps[m]:
        load(d)
    done.append(m)
for m in open(sys.argv[2]).read().split():
    load(m)
print("\n".join(done))
PY
echo "artifacts in $dist"

# static bring-up init (used by testimg/mkimage.py)
clang --target=aarch64-linux-gnu -fuse-ld=lld -static -nostdlib -ffreestanding \
	-Os -s -Wall -DLOG_OFFSET=49664 -I"$out/usr/include" -include "$src/tools/include/nolibc/nolibc.h" \
	-o "$dist/init" mindone/sea/testimg/init.c
clang --target=aarch64-linux-gnu -fuse-ld=lld -static -nostdlib -ffreestanding \
	-Os -s -Wall -DIMG_SIZE=$((48 << 20)) -I"$out/usr/include" \
	-include "$src/tools/include/nolibc/nolibc.h" \
	-o "$dist/android_init" mindone/sea/testimg/android.c
