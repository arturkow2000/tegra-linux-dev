#!/bin/sh
# Cross-build for the TF101: build.sh SYSROOT [CLANG]
set -e
S=${1:?sysroot}
CL=${2:-clang}
WP=${WAYLAND_PROTOCOLS_DIR:-$S/usr/share/wayland-protocols}
O=${O:-build}
mkdir -p $O
for p in stable/linux-dmabuf/linux-dmabuf-v1 stable/xdg-shell/xdg-shell; do
	n=$(basename $p)
	wayland-scanner client-header $WP/$p.xml $O/$n-client.h
	wayland-scanner private-code $WP/$p.xml $O/$n-protocol.c
done
CF="--target=armv7a-poky-linux-gnueabihf --sysroot=$S -mthumb -mfpu=vfpv3-d16 -mfloat-abi=hard -mcpu=cortex-a9 -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 -O2 -g -Wall -Wextra -Iuapi -I$O"
for c in tegra2d.c vdeplay.c $O/linux-dmabuf-v1-protocol.c $O/xdg-shell-protocol.c; do
	$CL $CF -c $c -o $O/$(basename $c .c).o
done
$CL --target=armv7a-poky-linux-gnueabihf --sysroot=$S --rtlib=compiler-rt --unwindlib=none \
	-fuse-ld=lld -resource-dir=$S/usr/lib/clang/23.1.1 -mfloat-abi=hard --dyld-prefix=/usr \
	-Wl,--dynamic-linker=/usr/lib/ld-linux-armhf.so.3 \
	-o $O/vdeplay $O/tegra2d.o $O/vdeplay.o $O/linux-dmabuf-v1-protocol.o $O/xdg-shell-protocol.o \
	-lavcodec -lavutil -lwayland-client
