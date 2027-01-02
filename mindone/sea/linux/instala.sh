#!/bin/sh
# Dentro do Linux do DroidSpaces, como root:  sh instala.sh        para tirar:  sh instala.sh remove
cd "$(dirname "$0")" || exit 1
D=${DESTDIR:-}
[ "$(id -u)" = 0 ] || [ -n "$D" ] || { echo "Rode como root."; exit 1; }
if [ "$1" = remove ]; then
	rm -rf "$D/opt/mali-mesa" "$D/opt/panfrost-kbase" "$D/usr/local/bin/mali"
	echo "removido"; exit
fi
[ "$(uname -m)" = aarch64 ] || [ -n "$D" ] || { echo "So para Linux de 64 bits (aarch64)."; exit 1; }
if [ -e /lib/ld-musl-aarch64.so.1 ]; then echo "Alpine e outros com musl nao servem: use Debian, Ubuntu, Arch ou Fedora."; exit 1; fi
g=$(getconf GNU_LIBC_VERSION 2>/dev/null | sed 's/.* 2\.//')
[ "${g:-0}" -ge 34 ] || { echo "Precisa da glibc 2.34: Debian 12, Ubuntu 22.04 ou mais novo."; exit 1; }
mkdir -p "$D/opt" "$D/usr/local/bin"
rm -rf "$D/opt/mali-mesa" "$D/opt/panfrost-kbase"
cp -a opt/mali-mesa opt/panfrost-kbase "$D/opt/" && cp mali "$D/usr/local/bin/mali" && chmod 755 "$D/usr/local/bin/mali" || exit 1
[ -z "$D" ] || exit 0
echo "Instalando as bibliotecas que os drivers usam..."
if command -v apt-get > /dev/null; then
	apt-get update -qq
	apt-get install -y libvulkan1 libegl1 libgl1 libgles2 libdrm2 libexpat1 libudev1 libwayland-client0 libx11-xcb1 \
		libxcb-dri3-0 libxcb-glx0 libxcb-keysyms1 libxcb-present0 libxcb-randr0 libxcb-shm0 libxcb-sync1 \
		libxcb-xfixes0 libxext6 libxshmfence1 libxxf86vm1 mesa-utils vulkan-tools
elif command -v pacman > /dev/null; then
	pacman -Sy --needed --noconfirm vulkan-icd-loader libglvnd libdrm expat systemd-libs wayland libx11 libxcb \
		xcb-util-keysyms libxext libxshmfence libxxf86vm mesa-utils vulkan-tools
elif command -v dnf > /dev/null; then
	dnf install -y vulkan-loader libglvnd-egl libglvnd-glx libglvnd-gles libdrm expat systemd-libs libwayland-client \
		libX11-xcb libxcb xcb-util-keysyms libXext libxshmfence libXxf86vm glx-utils egl-utils vulkan-tools
else
	echo "Distro desconhecida. Instale o vulkan-loader, libglvnd, libdrm, xcb-util-keysyms e libxshmfence dela."
fi || echo "AVISO: alguma biblioteca nao instalou, veja acima."
ldconfig 2>/dev/null
falta=$(for f in /opt/mali-mesa/usr/lib/aarch64-linux-gnu/*.so* /opt/panfrost-kbase/lib/*.so*; do
	LD_LIBRARY_PATH=${f%/*} ldd "$f" 2>/dev/null | grep "not found"; done | sort -u)
[ -z "$falta" ] || { echo "Ainda faltam:"; echo "$falta"; }
echo; mali; echo
echo "Pronto. Exemplos:  mali glxgears    mali vkcube    mali glmark2"
