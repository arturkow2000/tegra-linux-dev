set unstable
set lists

# The device, root's and the unprivileged test user's logins, and the key for
# both (gitignored)
device := env("TEGRA_DEVICE", "192.168.0.162")
root_host := env("TEGRA_HOST", "root@" + device)
test_host := env("TEGRA_TEST_HOST", "maia@" + device)
ssh_opts := "-o IdentitiesOnly=yes -i " + justfile_directory() / "scripts/maia_ed25519"
ssh := "ssh " + ssh_opts

kernel_common_flags := [
    "HOSTCC=x86_64-unknown-linux-gnu-clang",
    "ARCH=arm",
    "LLVM=1"
]

[arg("debug", long, value="true", help="Build kernel with additional debug features enabled")]
kernel-build debug="false":
    #!/usr/bin/env nu
    let nproc = sys cpu | length
    let cfg_path = [ "cfg" (if {{ debug }} { "debug" } else { "standard" }) ] | path join
    if not ($cfg_path | path exists) {
        error make {
            msg: $"($cfg_path) not found"
        }
    }
    let cfg_path_abs = $cfg_path | path expand

    # Use sccache only when the cache directory is actually mounted.
    let cc_flags = if ($env.SCCACHE_DIR? | default "" | path exists) {
        [ "CC=sccache clang" ]
    } else {
        print -e "warning: SCCACHE_DIR not available, building without sccache"
        []
    }

    # current rust caching is broken with linux build:
    # CannotCache(more than one --emit)

    cd external/linux

    let build_dir = if {{ debug }} { [ (pwd) build-debug ] } else { [ (pwd) build ] } | path join
    if not ($build_dir | path exists) {
        mkdir --fail-if-exists $build_dir
        cp $cfg_path_abs ([ $build_dir ".config" ] | path join)
        make $"O=($build_dir)" -j $nproc {{ kernel_common_flags }} olddefconfig
    }
    make $"O=($build_dir)" -j $nproc {{ kernel_common_flags }} ...$cc_flags all compile_commands.json

## Drop the sccache wrapper so clangd sees clang as the compiler.
#let ccdb = [ $build_dir compile_commands.json ] | path join
#open $ccdb
#| update command {|e| $e.command | str replace -r '^sccache ' '' }
#| to json --indent 2
#| save --force $ccdb

# Build the out-of-tree nvhost-compat module against the kernel build
[arg("debug", long, value="true", help="Build against the debug kernel build")]
nvhost-build debug="false":
    #!/usr/bin/env nu
    let build_dir = [ (pwd) external linux (if {{ debug }} { "build-debug" } else { "build" }) ] | path join
    make -C external/linux $"O=($build_dir)" -j (sys cpu | length) {{ kernel_common_flags }} $"M=(pwd)/nvhost-compat" modules

# Arguments go to scripts/deploy-kernel.nu, e.g. --reboot, see its --help.
#
# Deploy the kernel built in external/linux to the device as its default test kernel
[positional-arguments]
kernel-deploy *args:
    nu scripts/deploy-kernel.nu "$@"

# Copy nvhost-compat to the device and (re)load it
[arg("host", long, help="Device to load onto (default: $TEGRA_HOST or root@192.168.0.162)")]
nvhost-load host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ root_host }}" }
    scp {{ ssh_opts }} nvhost-compat/nvhost_compat.ko $"($host):/tmp/"
    {{ ssh }} $host "rmmod nvhost_compat 2>/dev/null; insmod /tmp/nvhost_compat.ko && dmesg | tail -n 5"

# Build the nvhost-compat ABI tests (static, nolibc) and run them on the device
[arg("host", long, help="Device to run on (default: $TEGRA_HOST or root@192.168.0.162)")]
nvhost-test host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ root_host }}" }
    # nolibc needs the kernel's uapi headers, built in their own directory so
    # that this can run alongside a kernel build; Tegra 2 has no NEON;
    # -fno-builtin: no printf() to puts() rewrite, nolibc has no puts()
    make -s -C external/linux O=build-headers {{ kernel_common_flags }} headers
    for t in [ nvmap_test dmabuf_test ] {
        (clang --target=armv7a-linux-gnueabihf -mcpu=cortex-a9 -mfpu=vfpv3-d16 -Os -static -nostdlib -fno-stack-protector -fno-builtin -fuse-ld=lld -Wall
            -I external/linux/tools/include/nolibc -I external/linux/build-headers/usr/include -include nolibc.h
            $"nvhost-compat/test/($t).c" -o $"nvhost-compat/test/($t)")
    }
    scp {{ ssh_opts }} nvhost-compat/test/nvmap_test nvhost-compat/test/dmabuf_test $"($host):/tmp/"
    let card = {{ ssh }} $host "ls /dev/dri/card* | head -n 1" | str trim
    {{ ssh }} $host $"/tmp/nvmap_test && /tmp/dmabuf_test ($card)"

# The system's L4T stack is in /usr/lib/l4t, used when it's chosen at boot
# (tambora.graphics=l4t, the default): ld.so.conf puts egl, wsi and lib (the
# blobs) in front of the system libraries, /usr/lib/gbm/tegra_gbm.so links to
# gbm. This replaces the EGL proxy, nvhook, libnvwsi and the GBM backend there
# with the ones built here, as root: /usr has to be writable (`ostree admin
# unlock --hotfix`). The test programs go to ~/l4t of the unprivileged user.
#
# Build egl-headless and nvhook, install them in the device's L4T stack
[arg("host", long, help="Device and user for the test programs (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
egl-deploy host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    let rsh = "{{ ssh }}"
    let libs = [ (pwd) external l4t-drivers usr lib ] | path join
    # release build: it translates every command stream, the debug one ten
    # times slower; its trace events work the same
    cargo build -p nvhook --release --target tegra20-unknown-linux-gnueabihf.json -Zbuild-std=std,panic_abort -Zjson-target-spec
    let nvhook = [ (pwd) target tegra20-unknown-linux-gnueabihf release libnvhook.so ] | path join
    # wl-dmabuf, wl-egl and libnvwsi link against the device's own
    # libwayland-client and -egl; before configuring, or CMake links them as
    # -l, which finds no unversioned names in the sysroot
    rsync -aL --mkpath -e $rsh $"($root):/usr/lib/libwayland-client.so.0" $"($root):/usr/lib/libwayland-egl.so.1" egl-headless/build/sysroot/
    if not ("egl-headless/build/build.ninja" | path exists) {
        (cmake -S egl-headless -B egl-headless/build -G Ninja
            -DCMAKE_TOOLCHAIN_FILE=tegra.cmake
            -DTEGRA_TRIPLE=armv7l-unknown-linux-gnueabihf
            $"-DNVIDIA_LIB_DIR=($libs)" $"-DNVHOOK_LIBRARY=($nvhook)")
    } else {
        cmake egl-headless/build $"-DNVHOOK_LIBRARY=($nvhook)"
    }
    cmake --build egl-headless/build
    # no -a: the files go to root, not to the local user's uid
    let put = {|files: list<string>, dir: string| rsync -rlptv --chmod=go-w -e $rsh ...$files $"($root):/usr/lib/l4t/($dir)/" }
    do $put [ egl-headless/build/egl-proxy/libEGL.so.1 $nvhook ] egl
    do $put [ egl-headless/build/nvwsi-null/libnvwsi.so ] wsi
    do $put [ egl-headless/build/gbm/tegra_gbm.so ] gbm
    (rsync -a --mkpath -e $rsh egl-headless/build/egl-headless egl-headless/build/triangle egl-headless/build/window
        egl-headless/build/platform egl-headless/build/dmabuf egl-headless/build/pitch egl-headless/build/fbo egl-headless/build/wl-dmabuf egl-headless/build/wl-egl $"($host):l4t/")

# Build egl-headless and run it on the device as an unprivileged user with the L4T blobs
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
[arg("strace", long, value="true", help="Run under strace, the trace is left in /tmp/egl.strace on the device")]
[arg("app", long, help="Program to run: egl-headless (default), triangle, window, platform or dmabuf")]
egl-test host="" strace="false" app="egl-headless": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    let wrap = if {{ strace }} { "strace -f -o /tmp/egl.strace " } else { "" }
    # platform and dmabuf take the DRM card, the others no arguments
    let args = if "{{ app }}" in [ platform dmabuf ] {
        {{ ssh }} $host "ls /dev/dri/card* | head -n 1" | str trim
    } else { "" }
    {{ ssh }} $host $"cd ~/l4t && ($wrap)./{{ app }} ($args)"

# Run the headless tests with the NVIDIA blobs on nvhook's emulated nvmap and nvhost, with no kernel module
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
nvhook-test host="": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    for app in [ egl-headless triangle window ] {
        let out = {{ ssh }} $host $"cd ~/l4t && ./($app) 2>&1" | complete
        print $out.stdout
        if not ($out.stdout | str contains "PASS") {
            error make { msg: $"($app) failed" }
        }
    }

# Links against the device's own libdrm and libgbm, the NVIDIA libEGL and
# libGLESv2; needs the libdrm and gbm headers from the dev shell.
#
# It runs in a new logind session of the user on seat0, started over the root
# login, which takes the seat (and DRM master) from the compositor; the seat
# goes back to the previously active session when kmscube exits. See
# scripts/run-in-seat-session.sh.
#
# Build external/kmscube and run it on the device in a session of its own, with the L4T blobs
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
[arg("strace", long, value="true", help="Run under strace, the trace is left in /tmp/kmscube.strace on the device")]
[arg("seconds", long, help="How long to let kmscube run (default: 10)")]
kmscube host="" strace="false" seconds="10" *args: (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    let rsh = "{{ ssh }}"
    let libs = [ (pwd) external l4t-drivers usr lib ] | path join
    let build = [ (pwd) external kmscube build-tegra ] | path join
    let sysroot = [ $build sysroot ] | path join
    for var in [ KHRONOS_INCLUDE_DIR LIBDRM_INCLUDE_DIR GBM_INCLUDE_DIR ] {
        if ($env | get -o $var) == null {
            error make { msg: $"($var) is not set, rebuild the dev container" }
        }
    }
    # link against exactly what runs on the device
    rsync -aL --mkpath -e $rsh $"($host):/usr/lib/libdrm.so.2" $"($host):/usr/lib/libgbm.so.1" $"($sysroot)/"
    # configured every time, so that the paths follow dev shell rebuilds
    do {
        let tc = [ (pwd) egl-headless tegra.cmake ] | path join
        # kmscube defines the same globals in several files; CFLAGS adds to
        # the toolchain's flags where CMAKE_C_FLAGS would replace them
        with-env { CFLAGS: "-fcommon" } { (cmake -S external/kmscube -B $build -G Ninja
            $"-DCMAKE_TOOLCHAIN_FILE=($tc)"
            -DTEGRA_TRIPLE=armv7l-unknown-linux-gnueabihf
            -DCMAKE_SKIP_RPATH=ON
            $"-DCMAKE_EXE_LINKER_FLAGS=-Wl,--as-needed -Wl,-rpath-link,($libs) -Wl,-rpath-link,($sysroot)"
            $"-DLIBDRM_INCLUDE_DIRS=($env.LIBDRM_INCLUDE_DIR)/libdrm;($env.LIBDRM_INCLUDE_DIR)"
            $"-DDRM_LIBRARY=($sysroot)/libdrm.so.2"
            $"-DLIBGBM_INCLUDE_DIRS=($env.GBM_INCLUDE_DIR)"
            $"-DGBM_LIBRARY=($sysroot)/libgbm.so.1"
            $"-DLIBEGL_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DEGL_LIBRARY=($libs)/libEGL.so.1"
            $"-DLIBGLES_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DGLES_LIBRARY=($libs)/libGLESv2.so.2"
            # FindLibM wants a directory with math.h, the compiler finds it anyway
            $"-DLIBM_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DLIBM_LIBRARIES=(armv7l-unknown-linux-gnueabihf-clang -print-file-name=libm.so)") }
    }
    cmake --build $build
    rsync -a -e $rsh $"($build)/kmscube" $"($host):l4t/"
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    let wrap = if {{ strace }} { "strace -f -o /tmp/kmscube.strace " } else { "" }
    # this kmscube defaults to card0, use the device's card unless told otherwise
    let args = "{{ args }}"
    let args = if ($args =~ '(^|\s)(-D|--device)') { $args } else {
        let card = {{ ssh }} $root "ls /dev/dri/card* | head -n 1" | str trim
        $"-D ($card) ($args)"
    }
    # NVWSI_DEBUG and NVWSI_DUMP are passed on, see egl-headless/nvwsi-null
    let wsi_env = [ NVWSI_DEBUG NVWSI_DUMP ] | where { |v| ($env | get -o $v) != null } | each { |v| $"($v)=($env | get $v) " } | str join
    # kmscube quits ("user interrupted!") once stdin is readable, which a pipe
    # from sleep makes it after the given time; timeout in case it hangs
    let limit = {{ seconds }} + 10
    let cmd = $"cd l4t && sleep {{ seconds }} | ($wsi_env)timeout ($limit) ($wrap)./kmscube ($args)"
    open --raw scripts/run-in-seat-session.sh | {{ ssh }} $root $"sh -s -- ($user) sh -c '($cmd)'"

# A bare labwc (empty config dir, so no autostart or Tambora session setup)
# with a single client, foot by default, run in ~/l4t; closing it ends the
# session. E.g. --client "./wl-dmabuf --nvmap" tests the dma-buf import,
# --client ./wl-egl a GL client. It runs in a logind session of its own like
# kmscube, the main session gets the seat back after.
# --debug enables labwc's full logging, NVEGL_DEBUG, NVWSI_DEBUG,
# NVHOOK_SYNC_SUBMIT and NVHOOK_DISABLE (run on nvhost-compat) are passed
# on if set.
#
# Run labwc with the wlroots GLES2 renderer on the L4T blobs, in a session of its own
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
[arg("debug", long, value="true", help="Run labwc with full logging (-d)")]
[arg("seconds", long, help="Stop labwc after this many seconds, 0 for no limit (default: 0); being stopped counts as success")]
[arg("client", long, help="The client labwc runs, in ~/l4t (default: foot)")]
labwc host="" debug="false" seconds="0" client="foot": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    let dbg_env = [ NVEGL_DEBUG NVWSI_DEBUG NVHOOK_SYNC_SUBMIT NVHOOK_DISABLE ] | where { |v| ($env | get -o $v) != null } | each { |v| $"($v)=($env | get $v) " } | str join
    let flags = if {{ debug }} { "-d" } else { "" }
    let limit = if {{ seconds }} > 0 { "timeout {{ seconds }} " } else { "" }
    let cmd = $"cd l4t && mkdir -p labwc-empty && ($dbg_env)LIBSEAT_BACKEND=logind WLR_RENDERER=gles2 WLR_BACKENDS=drm,libinput XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=labwc:wlroots ($limit)labwc ($flags) -C $HOME/l4t/labwc-empty -S \"{{ client }}\"; rc=$?; [ $rc = 124 ] && exit 0; exit $rc"
    open --raw scripts/run-in-seat-session.sh | {{ ssh }} $root $"sh -s -- ($user) sh -c '($cmd)'"

# Shows an nvmap buffer on the screen through dma-buf export and Tegra DRM, in a
# logind session of its own like kmscube.
#
# Build the nvmap scanout test (static, nolibc) and run it on the device
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.162)")]
[arg("seconds", long, help="How long to show the buffer (default: 5)")]
nvhost-scanout host="" seconds="5":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { "{{ test_host }}" }
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    make -s -C external/linux O=build-headers {{ kernel_common_flags }} headers
    # -fno-builtin: no printf() to puts() rewrite, nolibc has no puts();
    # Tegra 2 has no NEON
    (clang --target=armv7a-linux-gnueabihf -mcpu=cortex-a9 -mfpu=vfpv3-d16 -Os -static -nostdlib -fno-stack-protector -fno-builtin -fuse-ld=lld -Wall
        -I external/linux/tools/include/nolibc -I external/linux/build-headers/usr/include -include nolibc.h
        nvhost-compat/test/scanout_test.c -o nvhost-compat/test/scanout_test)
    rsync -a --mkpath -e "{{ ssh }}" nvhost-compat/test/scanout_test $"($host):l4t/"
    let card = {{ ssh }} $root "ls /dev/dri/card* | head -n 1" | str trim
    open --raw scripts/run-in-seat-session.sh | {{ ssh }} $root $"sh -s -- ($user) sh -c 'exec l4t/scanout_test ($card) {{ seconds }}'"

# List new patches on a lore list touching given paths (default: linux-tegra, drivers/soc/tegra/pmc.c)
[positional-arguments]
lore-scan *args:
    nu scripts/lore-scan.nu "$@"
