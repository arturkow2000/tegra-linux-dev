// SPDX-License-Identifier: GPL-2.0-only
//! Emulates the nvmap and nvhost devices for the NVIDIA libnvrm and
//! libnvrm_graphics only, by pointing their GOT slots for open(), ioctl() and
//! the other fd calls at ours, so nothing else in the process is affected.
//! /dev/nvmap and /dev/nvhost-{ctrl,gr2d,gr3d} open as emulated files, on
//! upstream Tegra DRM's render node (see `drm`), with the firewall in place:
//! command streams are rewritten for it (see `stream`). Other nvhost devices,
//! /dev/knvmap and /dev/ion don't exist for them.
//!
//! Libraries loaded later are covered too: libnvos's dlopen() is hooked to
//! reinstall afterwards, and the EGL proxy calls nvhook_install() after loading
//! the NVIDIA libEGL (which pulls in libnvrm). No application involvement.
//!
//! `init`, `dl` and `events` run from the constructor, before std is usable,
//! so they use only core, libc and no_std crates. Everything else runs when the blobs call a hook.
//!
//! 32-bit ARM glibc only, like the blobs.

#![feature(once_cell_try)]

mod device;
mod dl;
mod drm;
mod events;
mod explicit;
mod hooks;
mod init;
mod nvhost;
mod nvmap;
mod prof;
mod stream;
mod sync;
