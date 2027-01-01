#!/bin/bash
# quick out-of-cmake build of wlfreerdp3 against the image's FreeRDP libraries
set -e
# pa-inc: PulseAudio 17.0's src/pulse/*.h with version.h filled in; pa-lib:
# the device's libpulse.so.0 (the image's FreeRDP has no Pulse rdpsnd backend,
# so the client carries its own, see wlf_pulse.c)
SRC=/tmp/claude-1000/s/931015575087/scratchpad/frdp/freerdp3-3.32.1
S=/tmp/claude-1000/s/931015575087/scratchpad/sys
CL=/nix/store/z6isqywni6hl1xsy53g1lww6kj4z1j3x-clang-23.1.6/bin/clang
O=/tmp/claude-1000/s/931015575087/scratchpad/wlbuild/out
mkdir -p $O/gen/uwac
cat > $O/gen/uwac/config.h <<'X'
#ifndef UWAC_CONFIG_H
#define UWAC_CONFIG_H
#define UWAC_HAVE_TM_GMTOFF
#define UWAC_HAVE_MKOSTEMP
#define UWAC_HAVE_POLL_H
#define UWAC_HAVE_SYSLOG_H
#define UWAC_HAVE_STRERROR_R
#endif
X
for p in $SRC/uwac/protocols/*.xml $SRC/client/Wayland/protocols/linux-dmabuf-v1.xml; do
	n=$(basename $p .xml)
	wayland-scanner client-header < $p > $O/gen/$n-client-protocol.h
	wayland-scanner private-code < $p > $O/gen/$n-protocol.c
done
CF="--target=armv7a-poky-linux-gnueabihf --sysroot=$S -mthumb -mfpu=vfpv3-d16 -mfloat-abi=hard -mcpu=cortex-a9 -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 -O2 -g -std=gnu23 -Wall -Wno-unused-parameter
 -I$O/gen -I$SRC/uwac/include -I$S/usr/include/freerdp3 -I$S/usr/include/winpr3 -I$S/usr/include/libdrm
 -DBUILD_IVI -DBUILD_FULLSCREEN_SHELL -DENABLE_XKBCOMMON -DWITH_WAYLAND_TEGRA -DWITH_WAYLAND_PULSE
 -I/tmp/claude-1000/s/931015575087/scratchpad/pa-inc"
objs=()
for c in $SRC/uwac/libuwac/*.c $SRC/client/Wayland/*.c $SRC/client/Wayland/tegra/tegra2d.c $O/gen/*.c; do
	o=$O/$(basename $c .c).o
	$CL $CF -c $c -o $o &
	objs+=($o)
done
$CL $CF -I$SRC/channels/rdpsnd/client -Dpulse_freerdp_rdpsnd_client_subsystem_entry=wlf_rdpsnd_pulse_entry \
	-c $SRC/channels/rdpsnd/client/pulse/rdpsnd_pulse.c -o $O/rdpsnd_pulse.o &
objs+=($O/rdpsnd_pulse.o)
wait
for o in "${objs[@]}"; do test -f $o || { echo "missing $o"; exit 1; }; done
$CL --target=armv7a-poky-linux-gnueabihf --sysroot=$S --rtlib=compiler-rt --unwindlib=none \
	-fuse-ld=lld -resource-dir=$S/usr/lib/clang/23.1.1 -mfloat-abi=hard --dyld-prefix=/usr \
	-Wl,--dynamic-linker=/usr/lib/ld-linux-armhf.so.3 -o $O/wlfreerdp3 "${objs[@]}" \
	-lfreerdp-client3 -lfreerdp3 -lwinpr3 -lavcodec -lavutil -lwayland-client -lwayland-cursor -lxkbcommon -L/tmp/claude-1000/s/931015575087/scratchpad/pa-lib -lpulse -lm
ls -la $O/wlfreerdp3
