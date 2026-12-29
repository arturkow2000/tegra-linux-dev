#!/usr/bin/env nu
# Deploy the kernel built in external/linux to the device as a test kernel.
#
# The device boots with systemd-boot from the ESP (/efi), which also reads
# the entries ostree writes to the XBOOTLDR partition (/boot). This script never
# touches the ostree entries. Instead it adds a separate entry on the ESP that
# boots the new kernel with the same command line (and ostree deployment) as the
# default ostree entry, and makes it the default in the ESP's loader.conf. The
# ostree entries stay in the boot menu for manual selection.
#
# Test kernels live in slots. The default slot is the entry "tegra-test",
# `--slot NAME` uses "tegra-test-NAME" instead (e.g. a debug kernel next to the
# normal one). Every run replaces the previous test kernel of its slot: the ESP
# entry, its files and the kernel modules installed for its previous release,
# unless another slot still uses that release. Other slots are left alone.
#
# Modules are installed to /usr/lib/modules/<release> of the booted deployment,
# which therefore has to be writable (`ostree admin unlock --hotfix`). The
# initramfs is the stock ostree initramfs with a second archive appended that
# holds the new kernel's versions of the modules contained in the stock one
# (plus their dependencies), so no initramfs tooling is needed on the device.
#
# All logic runs on this machine. The device only gets single commands over a
# shared SSH connection.

const repo_dir = path self | path dirname | path dirname

# Paths on the device are plain Unix path strings, paths on this machine are
# built with the `path` commands, so that the script also works on hosts with a
# different path separator.
const entry_prefix = "tegra-test"
const esp = "/efi"
# The device's key for root, gitignored; ssh's own keys are used without it.
const ssh_key = path self | path dirname | path join maia_ed25519
const default_host = "root@192.168.0.162"
const loader_conf = $"($esp)/loader/loader.conf"
const make_args = [ARCH=arm LLVM=1 HOSTCC=x86_64-unknown-linux-gnu-clang]

use std/log

# Joins a relative Unix path (e.g. from modules.dep or an archive listing) to a
# local directory.
def local-join [rel: string]: string -> string { path join ...($rel | split row '/') }

# ESP directory holding the files of the slot's entry.
def esp-dir [ctx: record]: nothing -> string { $"($esp)/($ctx.entry)" }

# Boot loader entry of the slot.
def esp-entry [ctx: record]: nothing -> string { $"($esp)/loader/entries/($ctx.entry).conf" }

# --- Running commands --------------------------------------------------------

# Quotes a string for the remote shell.
def sh-quote []: string -> string { $"'($in | str replace -a "'" "'\\''")'" }

def ssh-opts [host: string]: nothing -> list<string> {
    let socket = $env.XDG_RUNTIME_DIR? | default $nu.temp-dir
        | path join $"deploy-kernel-($host | str replace -ar '[@:]' '_').sock"
    [
        -o ControlMaster=auto
        -o $"ControlPath=($socket)"
        -o ControlPersist=2m
        -o StrictHostKeyChecking=no
        -o BatchMode=yes
        ...(if ($ssh_key | path exists) { [-o IdentitiesOnly=yes -i $ssh_key] } else { [] })
    ]
}

# Runs a command on the device and returns its trimmed output. Arguments are
# quoted for the remote shell, so they arrive verbatim.
def --wrapped remote [ctx: record, ...args: string]: any -> string {
    let command = $args | each { sh-quote } | str join ' '
    ^ssh ...(ssh-opts $ctx.host) $ctx.host $command | str trim
}

def --wrapped remote-ok? [ctx: record, ...args: string]: nothing -> bool {
    let command = $args | each { sh-quote } | str join ' '
    (^ssh ...(ssh-opts $ctx.host) $ctx.host $command | complete).exit_code == 0
}

# Writes the input to a file on the device.
def remote-save [ctx: record, path: string] {
    $in | ^ssh ...(ssh-opts $ctx.host) $ctx.host $"cat > ($path | sh-quote)"
}

def --wrapped rsync [ctx: record, ...args: string] {
    ^rsync -e (['ssh' ...(ssh-opts $ctx.host)] | str join ' ') ...$args
}

def --wrapped kmake [ctx: record, ...args: string]: nothing -> string {
    ^make -s -C $ctx.src $"O=($ctx.out)" ...$make_args ...$args | str trim
}

# --- Incremental uploads -----------------------------------------------------
#
# Every run regenerates the modules, the initramfs etc. with new timestamps, so
# rsync's quick check (size and mtime) would consider every file changed. The
# script therefore keeps a local copy ("mirror") of what it last deployed to the
# device. New files are synced into the mirror by content, which leaves files
# whose content didn't change (and their timestamps) alone. The mirror is then
# uploaded with timestamps preserved, so unchanged files are skipped by the
# quick check without reading them on the device.

def mirror-dir [ctx: record, ...parts: string]: nothing -> string {
    $nu.cache-dir | path join deploy-kernel mirror ($ctx.host | str replace -ar '[@:/\\]' '_') $ctx.entry ...$parts
}

# Syncs the contents of directory `src` into `dst` by content.
def --wrapped sync-by-content [src: string, dst: string, ...args: string] {
    mkdir $dst
    ^rsync -rlc --delete ...$args ($src | path join .) $dst
}

# Uploads the contents of local directory `src` to directory `dst` on the
# device and returns the list of changes (empty if nothing changed).
def --wrapped upload [ctx: record, src: string, dst: string, ...args: string]: nothing -> list<string> {
    # -O: directory timestamps change on the device (e.g. by depmod), ignore them.
    rsync $ctx -rltO --delete --itemize-changes ...$args ($src | path join .) $"($ctx.host):($dst)/"
    | lines
    | compact -e
}

# --- Kernel modules ----------------------------------------------------------

# The kernel configuration of the build as a record.
def kconfig [ctx: record]: nothing -> record {
    open --raw ($ctx.out | path join include config auto.conf)
    | lines
    | parse -r '^(?<key>CONFIG_\w+)=(?<value>.*)$'
    | reduce -f {} {|it, acc| $acc | insert $it.key ($it.value | str trim -c '"') }
}

def mtime []: string -> datetime { ls $in | get 0.modified }

# Installs the modules of the build into `dst` the way `make modules_install
# INSTALL_MOD_STRIP=1` does (copy, strip debug info, sign, compress), but only
# processes modules whose .ko in the build directory is newer than the installed
# copy. modules_install always reinstalls (and re-signs and recompresses) all of
# them, which takes minutes. Unchanged modules keep their file and timestamp, so
# they aren't uploaded again either. Returns the number of installed modules.
def install-modules [ctx: record, dst: string]: nothing -> int {
    let conf = kconfig $ctx
    if $conf.CONFIG_MODULE_COMPRESS_ZSTD? != y or $conf.CONFIG_MODULE_COMPRESS_ALL? != y {
        error make {msg: "only zstd-compressed modules are supported (CONFIG_MODULE_COMPRESS_ZSTD and _ALL)"}
    }
    let sign = $conf.CONFIG_MODULE_SIG_ALL? == y
    let sign_file = $ctx.out | path join scripts sign-file
    let x509 = $ctx.out | path join certs signing_key.x509
    # Relative key paths are relative to the build directory, like in Makefile.modinst.
    let key = $conf.CONFIG_MODULE_SIG_KEY? | default ''
    let key = if ($key | str starts-with 'pkcs11:') or ($key | path type) == file { $key } else { $ctx.out | local-join $key }
    # A new signing key invalidates all signatures.
    let valid_after = if $sign { $x509 | mtime } else { 0 | into datetime }

    let order = open --raw ($ctx.out | path join modules.order) | lines | compact -e | each { str replace -r '\.o$' '.ko' }
    let kernel_dir = $dst | path join kernel
    let installed = $order | par-each {|rel|
        let src = $ctx.out | local-join $rel
        let target = $kernel_dir | local-join $"($rel).zst"
        let built = $src | mtime
        let up_to_date = ($target | path exists) and ($target | mtime) > $built and ($target | mtime) > $valid_after
        if not $up_to_date {
            let tmp = $kernel_dir | local-join $rel
            mkdir ($tmp | path dirname)
            # Not `cp`: inside par-each it leaves truncated copies behind.
            open --raw $src | save -f $tmp
            ^llvm-strip --strip-debug $tmp
            if $sign { ^$sign_file $conf.CONFIG_MODULE_SIG_HASH $key $x509 $tmp }
            ^zstd --rm -f -q $tmp
            $rel
        }
    } | compact

    # Remove modules that are no longer built.
    let expected = $order | each { $"($in).zst" }
    glob $"($kernel_dir)/**/*.ko*"
    | where ($it | path relative-to $kernel_dir | path split | str join '/') not-in $expected
    | each { rm $in }
    | ignore

    # Module lists, rewritten only when their content changes.
    [{name: modules.order, content: ($order | each { $"kernel/($in)\n" } | str join)}]
    | append ([modules.builtin modules.builtin.modinfo modules.builtin.ranges]
        | where ($ctx.out | path join $it | path exists)
        | each {|name| {name: $name, content: (open --raw ($ctx.out | path join $name))} })
    | each {|m|
        let file = $dst | path join $m.name
        if not ($file | path exists) or (open --raw $file) != $m.content { $m.content | save -f $file }
    }
    | ignore

    $installed | length
}

# --- Device state ------------------------------------------------------------

# Parses a boot loader entry into a record of the first value of each key.
def parse-conf []: string -> record {
    lines
    | parse -r '^\s*(?<key>\S+)\s+(?<value>.*)$'
    | uniq-by key
    | reduce -f {} {|it, acc| $acc | insert $it.key ($it.value | str trim) }
}

# The image's entries log root in on every console with this credential. The
# image now keeps it for the serial consoles in /etc/credstore, so a test
# kernel leaves it out, or it also logs root in on tty1-6.
def drop-autologin []: string -> string {
    split row ' ' | where {|a| not ($a starts-with 'systemd.set_credential=agetty.autologin:') } | str join ' '
}

def cmdline-arg [arg: string]: string -> any {
    split row -r '\s+' | parse $"($arg)={value}" | get -o 0.value
}

# The ostree entry systemd-boot picks by default: the highest version.
def default-ostree-entry [ctx: record]: nothing -> record {
    remote $ctx ls -1 /boot/loader/entries/
    | lines
    | where $it =~ '^ostree-.*\.conf$'
    | each {|name|
        let file = $"/boot/loader/entries/($name)"
        remote $ctx cat $file | parse-conf | insert file $file
    }
    | where ($it.version? | default '') =~ '^\d+$'
    | sort-by { $in.version | into int }
    | last
}

# Kernel releases of the ostree kernels, whose modules must never be removed.
def stock-releases [ctx: record]: nothing -> list<string> {
    remote $ctx sh -c 'ls -1 /boot/ostree/*/' | lines | parse 'vmlinuz-{release}' | get release
}

def check-device [ctx: record, entry: record] {
    let target = $entry.options | cmdline-arg ostree
    let booted = remote $ctx cat /proc/cmdline | cmdline-arg ostree
    if $target == null { error make {msg: $"($entry.file) has no ostree= argument"} }
    let resolve = {|p| remote $ctx readlink -f $"/sysroot($p)" }
    if (do $resolve $target) != (do $resolve $booted) {
        error make {msg: $"the default ostree entry ($entry.file) doesn't boot the booted deployment, boot it first"}
    }
    let probe = "/usr/lib/modules/.deploy-kernel-probe"
    if not (remote-ok? $ctx touch $probe) {
        error make {msg: "/usr is read-only, run 'ostree admin unlock --hotfix' and reboot"}
    }
    remote $ctx rm -f $probe | ignore
}

# Kernel releases of the test kernels in all slots except this one.
def other-slot-releases [ctx: record]: nothing -> list<string> {
    let script = (
        'for f in ' + $esp + '/' + $entry_prefix + '/kernelrelease ' + $esp + '/' + $entry_prefix + '-*/kernelrelease; do '
        + '[ -r "$f" ] && printf "%s %s\n" "$f" "$(cat "$f")"; done; true'
    )
    remote $ctx sh -c $script
    | lines
    | parse '{file} {release}'
    | where ($it.file | path dirname | path basename) != $ctx.entry
    | get release
}

# Removes the modules of the slot's previously deployed test kernel unless they
# are still needed.
def remove-old-modules [ctx: record, keep?: string] {
    let file = $"(esp-dir $ctx)/kernelrelease"
    if not (remote-ok? $ctx test -r $file) { return }
    let old = remote $ctx cat $file
    let in_use = stock-releases $ctx | append (other-slot-releases $ctx)
    if ($old | is-not-empty) and $old != $keep and $old not-in $in_use {
        log info $"removing modules of previous test kernel ($old)"
        remote $ctx rm -rf $"/usr/lib/modules/($old)" | ignore
    }
}

def set-loader-default [ctx: record, value?: string] {
    let current = if (remote-ok? $ctx test -e $loader_conf) { remote $ctx cat $loader_conf } else { '' }
    $current
    | lines
    | where $it !~ '^\s*default\s'
    | append (if $value != null { [$"default ($value)"] } else { [] })
    | str join "\n"
    | $in + "\n"
    | remote-save $ctx $"($loader_conf).new"
    remote $ctx mv -f $"($loader_conf).new" $loader_conf | ignore
}

# --- Initramfs ---------------------------------------------------------------

# Module name as used by modprobe: no directory, no extension, '_' for '-'.
def module-name []: string -> string {
    path basename | str replace -r '\.ko(\.[a-z0-9]+)?$' '' | str replace -a '-' '_'
}

# modules.dep as a record from module path to the paths of its dependencies.
def parse-modules-dep []: string -> record {
    lines
    | parse -r '^(?<path>[^:]+):\s*(?<deps>.*)$'
    | reduce -f {} {|it, acc| $acc | insert $it.path ($it.deps | split row ' ' | compact -e) }
}

def closure [deps: record, roots: list<string>]: nothing -> list<string> {
    mut todo = $roots
    mut seen = []
    while ($todo | is-not-empty) {
        let p = $todo | last
        $todo = $todo | drop
        if $p not-in $seen {
            $seen = $seen | append $p
            $todo = $todo | append ($deps | get -o $p | default [])
        }
    }
    $seen
}

# Fetches the stock initramfs once and caches it by checksum.
def fetch-base-initramfs [ctx: record, path: string]: nothing -> string {
    let sha = remote $ctx sha256sum $path | split row ' ' | first
    let cache = $nu.cache-dir | path join deploy-kernel
    let file = $cache | path join $"initramfs-($sha).img"
    if not ($file | path exists) {
        log info $"fetching stock initramfs ($path)"
        mkdir $cache
        ^ssh ...(ssh-opts $ctx.host) $ctx.host cat ($path | sh-quote) | save -f $"($file).tmp"
        mv $"($file).tmp" $file
    }
    $file
}

# Appends an archive with the new kernel's versions of the modules contained in
# the stock initramfs (and their dependencies) to the stock initramfs.
def build-initramfs [base: string, moddir: string, kver: string, work: string]: nothing -> string {
    let listing = ^zstd -dcq $base | ^cpio -it --quiet | lines
    let prefix = $listing | parse -r '^(?<p>.*modules)/[^/]+/kernel/' | get -o 0.p | default usr/lib/modules
    let wanted = $listing | where $it =~ '/kernel/.*\.ko' | each { module-name } | uniq
    let deps = open --raw ($moddir | path join modules.dep) | parse-modules-dep
    let by_name = $deps | columns | reduce -f {} {|p, acc| $acc | upsert ($p | module-name) $p }
    let builtin = open --raw ($moddir | path join modules.builtin) | lines | each { module-name }

    $wanted
    | where $it not-in $by_name and $it not-in $builtin
    | sort
    | each { log warning $"module ($in) not found in the new kernel" }

    let selected = closure $deps ($wanted | each {|w| $by_name | get -o $w } | compact)
    let root = $work | path join root
    let dest = $root | local-join $"($prefix)/($kver)"
    let metadata = ls $moddir | get name | each { path basename } | where $it starts-with 'modules.'
    for rel in ($selected | append $metadata) {
        let target = $dest | local-join $rel
        mkdir ($target | path dirname)
        cp --preserve [timestamps] ($moddir | local-join $rel) $target
    }

    # Make the archive reproducible, so that unchanged modules produce an
    # identical image that doesn't need to be uploaded again: file timestamps
    # come from the mirror, directories get a fixed one, and cpio doesn't store
    # inode and device numbers.
    glob $"($root)/**" | where ($it | path type) == dir | each { touch -t (0 | into datetime) $in } | ignore

    let extra = $work | path join modules.cpio.zst
    let image = $work | path join initramfs.img
    do {
        cd $root
        # Names inside the archive always use '/'.
        glob ** | each { path relative-to $root | path split | str join '/' } | sort | str join "\n"
        | ^cpio -o -H newc -R 0:0 --reproducible --quiet | ^zstd -q -15 | save -f $extra
    }
    ^cat $base $extra | save -f $image
    log info $"initramfs: ($selected | length) modules appended to the stock image"
    $image
}

# --- Commands ----------------------------------------------------------------

def remove-test-kernel [ctx: record] {
    log info $"removing test kernel ($ctx.entry) from ($ctx.host)"
    remove-old-modules $ctx
    remote $ctx rm -rf (esp-dir $ctx) (esp-entry $ctx) | ignore
    let was_default = remote $ctx cat $loader_conf | lines | any { $in =~ $'^\s*default\s+($ctx.entry)\.conf\s*$' }
    if $was_default { set-loader-default $ctx }
    remote $ctx sync | ignore
    log info (if $was_default { "done, the default ostree entry will be booted" } else { "done" })
}

def deploy [ctx: record, work: string] {
    let zimage = $ctx.out | path join arch arm boot zImage
    if not ($zimage | path exists) { error make {msg: $"($zimage) not found, build the kernel first"} }
    let kver = kmake $ctx kernelrelease
    # systemd-boot installs the DTB and lets U-Boot apply its fixups to it
    # (EFI_DT_FIXUP_PROTOCOL). Without one, the kernel gets U-Boot's built-in DTB.
    let dtb = if $ctx.dtb != null {
        let file = $ctx.out | path join arch arm boot dts nvidia $"($ctx.dtb | str replace -r '\.dtb$' '').dtb"
        if not ($file | path exists) { error make {msg: $"($file) not found"} }
        $file
    }

    log info $"deploying kernel ($kver) to ($ctx.host) as ($ctx.entry)"
    let base_entry = default-ostree-entry $ctx
    if $base_entry == null { error make {msg: "no ostree boot entries found"} }
    check-device $ctx $base_entry
    # Slots with the same release would share (and overwrite) one module directory.
    if $kver in (other-slot-releases $ctx) {
        error make {msg: $"another slot already holds release ($kver), use a different CONFIG_LOCALVERSION or remove that slot"}
    }
    log info $"using command line of ($base_entry.file) \(($base_entry.title)\)"

    # Modules are installed straight into the mirror. Only the mirror of the
    # release being deployed is kept.
    let moddir = mirror-dir $ctx modules $kver
    mkdir $moddir
    ls ($moddir | path dirname) | where name != $moddir | each { rm -rf $in.name } | ignore
    let installed = install-modules $ctx $moddir
    log info $"installed ($installed) changed modules"

    let remote_moddir = $"/usr/lib/modules/($kver)"
    let changes = upload $ctx $moddir $remote_moddir
    if ($changes | is-empty) and (remote-ok? $ctx test -e $"($remote_moddir)/modules.dep") {
        log info $"modules in ($remote_moddir) are up to date"
    } else {
        log info $"updated ($changes | length) entries in ($remote_moddir), running depmod"
        remote $ctx depmod -a $kver | ignore
        # Bring the generated module index back (with its timestamps, so it isn't
        # uploaded again next time), it's needed for the initramfs.
        rsync $ctx -rt --include=modules.* --exclude=* $"($ctx.host):($remote_moddir)/" $moddir
    }

    log info "building initramfs"
    let base = fetch-base-initramfs $ctx $"/boot($base_entry.initrd)"
    let image = build-initramfs $base $moddir $kver $work

    # Files that go to the entry's directory on the ESP.
    let esp_files = $work | path join esp
    mkdir $esp_files
    cp $zimage $image $esp_files
    if $dtb != null { cp $dtb $esp_files }
    $"($kver)\n" | save -f ($esp_files | path join kernelrelease)

    # Remove the previous test kernel's modules before its kernelrelease file on
    # the ESP gets replaced.
    remove-old-modules $ctx $kver

    log info "installing kernel, initramfs and boot entry on the ESP"
    let esp_mirror = mirror-dir $ctx esp
    sync-by-content $esp_files $esp_mirror
    # FAT stores timestamps with a 2 second resolution.
    let esp_dir = esp-dir $ctx
    let changes = upload $ctx $esp_mirror $esp_dir --modify-window=1
    log info (if ($changes | is-empty) { $"($esp_dir) is up to date" } else { $"updated ($changes | length) entries in ($esp_dir)" })

    let esp_entry = esp-entry $ctx
    remote $ctx mkdir -p $"($esp)/loader/entries" | ignore
    [
        $"title Test kernel ($kver) \(($base_entry.title)\)"
        $"linux /($ctx.entry)/zImage"
        $"initrd /($ctx.entry)/initramfs.img"
        ...(if $dtb != null { [$"devicetree /($ctx.entry)/($dtb | path basename)"] } else { [] })
        ([options ($base_entry.options | drop-autologin) $ctx.append] | compact | str join ' ')
    ] | str join "\n" | $in + "\n" | remote-save $ctx $"($esp_entry).new"
    remote $ctx mv -f $"($esp_entry).new" $esp_entry | ignore
    if not $ctx.no_default { set-loader-default $ctx $"($ctx.entry).conf" }
    remote $ctx sync | ignore

    log info $"done: ($ctx.entry).conf boots ($kver)(if $ctx.no_default { "" } else { " by default" })"
    log info "the ostree entries are still available in the boot menu"
}

# Reboots the device. The reboot is started in the background, so that the SSH
# command returns before the connection goes away.
def reboot-device [ctx: record] {
    log info $"rebooting ($ctx.host)"
    remote $ctx sh -c 'nohup sh -c "sleep 1; systemctl reboot" >/dev/null 2>&1 &' | ignore
    # Don't leave the shared connection around for the next run, it's dead now.
    ^ssh ...(ssh-opts $ctx.host) -O exit $ctx.host | complete | ignore
}

# Deploy the kernel built in external/linux to the device as the default boot
# entry, keeping the ostree entries.
def main [
    --host: string     # Device to deploy to (default: $TEGRA_HOST or root@192.168.0.162)
    --src: string      # Kernel source tree (default: $KERNEL_SRC or external/linux)
    --out: string      # Kernel build directory (default: $KERNEL_OUT or SRC/build)
    --append: string   # Extra kernel command line arguments
    --dtb: string = "tegra20-asus-tf101" # DTB from arch/arm/boot/dts/nvidia/ in the build to boot with
    --firmware-dtb     # Boot with U-Boot's built-in DTB instead of --dtb
    --slot: string     # Test kernel slot to deploy to or remove (entry tegra-test-SLOT, default: tegra-test)
    --no-default       # Don't make the entry the default
    --remove           # Remove the slot's test kernel
    --reboot           # Reboot the device afterwards
] {
    if $slot != null and $slot !~ '^[A-Za-z0-9_-]+$' {
        error make {msg: $"invalid slot name '($slot)', use letters, digits, '-' and '_'"}
    }
    let src = $src | default ($env.KERNEL_SRC? | default ($repo_dir | path join external linux))
    let ctx = {
        entry: (if $slot == null { $entry_prefix } else { $"($entry_prefix)-($slot)" })
        host: ($host | default ($env.TEGRA_HOST? | default $default_host))
        src: $src
        out: ($out | default ($env.KERNEL_OUT? | default ($src | path join build)))
        append: $append
        dtb: (if $firmware_dtb { null } else { $dtb })
        no_default: $no_default
    }

    if $remove {
        remove-test-kernel $ctx
    } else {
        let work = mktemp -d --tmpdir deploy-kernel-XXXXXXXX
        let result = try { deploy $ctx $work; null } catch {|err| $err }
        rm -rf $work
        if $result != null { error make {msg: $result.msg} }
    }

    if $reboot { reboot-device $ctx }
}
