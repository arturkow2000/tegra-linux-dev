// SPDX-License-Identifier: GPL-2.0-only
//! Tegra DRM, through the render node: GEM objects, channels, syncpoints and
//! job submission of the staging UAPI (include/uapi/drm/tegra_drm.h). One
//! DRM file per process, shared by all emulated files, so GEM handles and
//! syncpoints are valid in every submit.
//!
//! Jobs go through the new channel UAPI: it takes gathers from memory, which
//! we rewrite, and relative syncpoint waits. The legacy SUBMIT's firewall
//! mismatches relocations of gathers that don't start their buffer.
//! Syncpoints are read, incremented and waited for with the legacy ioctls,
//! which take any syncpoint.

use std::{
    fs,
    num::NonZeroU32,
    os::{
        fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd},
        unix::ffi::OsStrExt,
    },
    sync::{
        Mutex, OnceLock,
        atomic::{AtomicU8, Ordering},
    },
};

use drm::{
    buffer,
    control::{Device as _, syncobj},
};
use rustix::{
    fs::{Mode, OFlags},
    io::Errno,
    ioctl::{self, Opcode, Updater, opcode},
};

use crate::events;

pub mod abi {
    use bytemuck::{Pod, Zeroable};

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct GemCreate {
        pub size: u64,
        pub flags: u32,
        pub handle: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct GemMmap {
        pub handle: u32,
        pub pad: u32,
        pub offset: u64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SyncptIncr {
        pub id: u32,
        pub pad: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SyncptWait {
        pub id: u32,
        pub thresh: u32,
        pub timeout: u32,
        pub value: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct ChannelOpen {
        pub host1x_class: u32,
        pub flags: u32,
        pub context: u32,
        pub version: u32,
        pub capabilities: u32,
        pub padding: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct ChannelClose {
        pub context: u32,
        pub padding: u32,
    }

    pub const CHANNEL_MAP_READ_WRITE: u32 = 3;

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct ChannelMap {
        pub context: u32,
        pub handle: u32,
        pub flags: u32,
        pub mapping: u32,
        /// HORRIBLE WORKAROUND, see [`super::Tegra::channel_map_iova`].
        pub iova: u64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct ChannelUnmap {
        pub context: u32,
        pub mapping: u32,
    }

    /// A relocation: the mapping's address plus target_offset, shifted, is
    /// written to the gather data at gather_offset_words.
    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SubmitBuf {
        pub mapping: u32,
        pub flags: u32,
        pub target_offset: u64,
        pub gather_offset_words: u32,
        pub shift: u32,
    }

    /// The job only reads the buffer of a [`SubmitBuf`], for the fences
    /// of shared ones.
    pub const SUBMIT_BUF_READ_ONLY: u32 = 1 << 1;

    pub const SUBMIT_CMD_GATHER_UPTR: u32 = 0;
    pub const SUBMIT_CMD_WAIT_SYNCPT: u32 = 1;
    pub const SUBMIT_CMD_WAIT_SYNCPT_RELATIVE: u32 = 2;

    /// For GATHER_UPTR, data[0] is the words, taken in order from the gather
    /// data. For the waits, the syncpoint and value.
    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SubmitCmd {
        pub kind: u32,
        pub flags: u32,
        pub data: [u32; 4],
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SubmitSyncpt {
        pub id: u32,
        pub flags: u32,
        pub increments: u32,
        pub value: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct ChannelSubmit {
        pub context: u32,
        pub num_bufs: u32,
        pub num_cmds: u32,
        pub gather_data_words: u32,
        pub bufs_ptr: u64,
        pub cmds_ptr: u64,
        pub gather_data_ptr: u64,
        pub syncobj_in: u32,
        pub syncobj_out: u32,
        pub syncpt: SubmitSyncpt,
        pub num_syncobj_waits: u32,
        pub num_syncobj_signals: u32,
        pub syncobj_waits_ptr: u64,
        pub syncobj_signals_ptr: u64,
    }

    /// DRM_TEGRA_CHANNEL_CAP_SYNCOBJS: the submit reads the syncobj arrays.
    pub const CHANNEL_CAP_SYNCOBJS: u32 = 1 << 1;

    /// A syncobj point a job waits for or signals, 0 for a binary syncobj.
    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SubmitSyncobj {
        pub handle: u32,
        pub flags: u32,
        pub point: u64,
    }

    /// DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE
    pub const SYNCOBJ_IMPORT_SYNC_FILE: u32 = 1;
    /// DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE and _TIMELINE
    pub const SYNCOBJ_EXPORT_SYNC_FILE: u32 = 1;
    pub const SYNCOBJ_EXPORT_TIMELINE: u32 = 2;

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SyncobjHandle {
        pub handle: u32,
        pub flags: u32,
        pub fd: i32,
        pub pad: u32,
        pub point: u64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable, Default)]
    pub struct SyncpointAllocate {
        pub id: u32,
        pub flags: u32,
    }

    /// Of [`SyncpointAllocate::flags`]: one bound to a hardware syncpoint
    /// only while in use, with an ID from the number of those up.
    pub const SYNCPOINT_VIRTUAL: u32 = 1 << 0;
}

const fn drm_iowr<T>(nr: u8) -> Opcode {
    // DRM_COMMAND_BASE
    opcode::read_write::<T>(b'd', 0x40 + nr)
}

const GEM_CREATE: Opcode = drm_iowr::<abi::GemCreate>(0x00);
const GEM_MMAP: Opcode = drm_iowr::<abi::GemMmap>(0x01);
const SYNCPT_INCR: Opcode = drm_iowr::<abi::SyncptIncr>(0x03);
const SYNCPT_WAIT: Opcode = drm_iowr::<abi::SyncptWait>(0x04);
const CHANNEL_OPEN: Opcode = drm_iowr::<abi::ChannelOpen>(0x10);
const CHANNEL_CLOSE: Opcode = drm_iowr::<abi::ChannelClose>(0x11);
const CHANNEL_MAP: Opcode = drm_iowr::<abi::ChannelMap>(0x12);
const CHANNEL_UNMAP: Opcode = drm_iowr::<abi::ChannelUnmap>(0x13);
const CHANNEL_SUBMIT: Opcode = drm_iowr::<abi::ChannelSubmit>(0x14);
const SYNCPOINT_ALLOCATE: Opcode = drm_iowr::<abi::SyncpointAllocate>(0x20);
const SYNCPOINT_FREE: Opcode = drm_iowr::<abi::SyncpointAllocate>(0x21);
/// DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, a core ioctl
const SYNCOBJ_FD_TO_HANDLE: Opcode = opcode::read_write::<abi::SyncobjHandle>(b'd', 0xc2);
/// DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, a core ioctl
const SYNCOBJ_HANDLE_TO_FD: Opcode = opcode::read_write::<abi::SyncobjHandle>(b'd', 0xc1);

/// DRM_TEGRA_NO_TIMEOUT
pub const NO_TIMEOUT: u32 = u32::MAX;

const READ_ONLY_UNKNOWN: u8 = 0;
const READ_ONLY_TAKEN: u8 = 1;
const READ_ONLY_REFUSED: u8 = 2;

fn strip_read_only(bufs: &[abi::SubmitBuf]) -> Vec<abi::SubmitBuf> {
    bufs.iter()
        .map(|b| abi::SubmitBuf {
            flags: b.flags & !abi::SUBMIT_BUF_READ_ONLY,
            ..*b
        })
        .collect()
}

pub struct Tegra {
    fd: OwnedFd,
}

impl AsFd for Tegra {
    fn as_fd(&self) -> BorrowedFd<'_> {
        self.fd.as_fd()
    }
}

impl drm::Device for Tegra {}
impl drm::control::Device for Tegra {}

fn errno(e: std::io::Error) -> Errno {
    Errno::from_io_error(&e).unwrap_or(Errno::IO)
}

impl Tegra {
    /// The process's Tegra DRM render node, opened at the first use.
    pub fn get() -> Result<&'static Self, Errno> {
        static TEGRA: OnceLock<Result<Tegra, Errno>> = OnceLock::new();
        TEGRA.get_or_init(Self::open).as_ref().map_err(|e| *e)
    }

    fn open() -> Result<Self, Errno> {
        let mut nodes: Vec<_> = fs::read_dir("/dev/dri")
            .map_err(errno)?
            .filter_map(|e| e.ok())
            .map(|e| e.path())
            .filter(|p| {
                p.file_name()
                    .is_some_and(|n| n.to_string_lossy().starts_with("renderD"))
            })
            .collect();
        nodes.sort();
        for path in nodes {
            let Ok(fd) = rustix::fs::open(&path, OFlags::RDWR | OFlags::CLOEXEC, Mode::empty())
            else {
                continue;
            };
            let tegra = Self { fd };
            if drm::Device::get_driver(&tegra).is_ok_and(|d| d.name() == "tegra") {
                events::drm_node(0, path.as_os_str().as_bytes());
                return Ok(tegra);
            }
        }
        events::drm_node(-Errno::NODEV.raw_os_error(), b"");
        Err(Errno::NODEV)
    }

    fn ioctl<const OP: Opcode, T>(&self, arg: &mut T) -> Result<(), Errno> {
        loop {
            // SAFETY: OP takes a T, read and written by the kernel
            match unsafe { ioctl::ioctl(&self.fd, Updater::<OP, T>::new(arg)) } {
                Err(Errno::INTR) => continue,
                r => return r,
            }
        }
    }

    /// A new GEM object of `size` bytes.
    pub fn gem_create(&'static self, size: usize) -> Result<Gem, Errno> {
        let mut args = abi::GemCreate {
            size: size as u64,
            ..Default::default()
        };
        self.ioctl::<GEM_CREATE, _>(&mut args)?;
        let handle = NonZeroU32::new(args.handle).ok_or(Errno::IO)?;
        track(handle.get());
        Ok(Gem {
            tegra: self,
            handle,
            size,
            private: true.into(),
        })
    }

    /// The syncpoint's value from the hardware, not the last one seen.
    pub fn syncpt_read(&self, id: u32) -> Result<u32, Errno> {
        // a wait that doesn't, it loads the value and returns it even when
        // the threshold isn't reached
        let mut args = abi::SyncptWait {
            id,
            thresh: 0,
            timeout: 0,
            value: 0,
        };
        match self.ioctl::<SYNCPT_WAIT, _>(&mut args) {
            Ok(()) | Err(Errno::AGAIN) => Ok(args.value),
            Err(e) => Err(e),
        }
    }

    pub fn syncpt_incr(&self, id: u32) -> Result<(), Errno> {
        self.ioctl::<SYNCPT_INCR, _>(&mut abi::SyncptIncr { id, pad: 0 })
    }

    /// Waits up to `timeout` ms (or [`NO_TIMEOUT`]) for the syncpoint to reach
    /// `thresh`, returns its value. EAGAIN on timeout.
    pub fn syncpt_wait(&self, id: u32, thresh: u32, timeout: u32) -> Result<u32, Errno> {
        let mut args = abi::SyncptWait {
            id,
            thresh,
            timeout,
            value: 0,
        };
        self.ioctl::<SYNCPT_WAIT, _>(&mut args)?;
        Ok(args.value)
    }

    /// A channel to the engine of host1x class `class`, as a context, and
    /// its capabilities.
    pub fn channel_open(&self, class: u32) -> Result<(u32, u32), Errno> {
        let mut args = abi::ChannelOpen {
            host1x_class: class,
            ..Default::default()
        };
        self.ioctl::<CHANNEL_OPEN, _>(&mut args)?;
        Ok((args.context, args.capabilities))
    }

    /// Whether syncobjs can be timelines.
    pub fn has_timelines(&self) -> bool {
        drm::Device::get_driver_capability(self, drm::DriverCapability::TimelineSyncObj)
            .is_ok_and(|v| v != 0)
    }

    pub fn channel_close(&self, context: u32) -> Result<(), Errno> {
        self.ioctl::<CHANNEL_CLOSE, _>(&mut abi::ChannelClose {
            context,
            padding: 0,
        })
    }

    /// Maps a GEM object for the channel's engine, returns the mapping.
    pub fn channel_map(&self, context: u32, gem: u32) -> Result<u32, Errno> {
        let mut args = abi::ChannelMap {
            context,
            handle: gem,
            flags: abi::CHANNEL_MAP_READ_WRITE,
            mapping: 0,
            iova: 0,
        };
        self.ioctl::<CHANNEL_MAP, _>(&mut args)?;
        Ok(args.mapping)
    }

    /// Like [`Self::channel_map`], also returning the engine's address of
    /// the memory, 0 from kernels that don't tell it.
    ///
    /// HORRIBLE WORKAROUND, see `Handle::real_addr` in nvmap.rs: only
    /// external/linux's gnome-perf branch returns it, for us.
    pub fn channel_map_iova(&self, context: u32, gem: u32) -> Result<(u32, u64), Errno> {
        let mut args = abi::ChannelMap {
            context,
            handle: gem,
            flags: abi::CHANNEL_MAP_READ_WRITE,
            mapping: 0,
            iova: 0,
        };
        self.ioctl::<CHANNEL_MAP, _>(&mut args)?;
        Ok((args.mapping, args.iova))
    }

    pub fn channel_unmap(&self, context: u32, mapping: u32) -> Result<(), Errno> {
        self.ioctl::<CHANNEL_UNMAP, _>(&mut abi::ChannelUnmap { context, mapping })
    }

    /// Queues a job incrementing `syncpt`, one of ours, by `increments`,
    /// after the fence of `syncobj_in`, signalling the `signals` points when
    /// done, on channels with [`abi::CHANNEL_CAP_SYNCOBJS`]. Returns the
    /// value it ends at.
    #[allow(clippy::too_many_arguments)]
    pub fn channel_submit(
        &self,
        context: u32,
        syncpt: u32,
        increments: u32,
        bufs: &[abi::SubmitBuf],
        cmds: &[abi::SubmitCmd],
        words: &[u32],
        syncobj_in: Option<&Syncobj>,
        signals: &[abi::SubmitSyncobj],
    ) -> Result<u32, Errno> {
        let mut args = abi::ChannelSubmit {
            context,
            num_bufs: bufs.len() as u32,
            num_cmds: cmds.len() as u32,
            gather_data_words: words.len() as u32,
            bufs_ptr: bufs.as_ptr() as u64,
            cmds_ptr: cmds.as_ptr() as u64,
            gather_data_ptr: words.as_ptr() as u64,
            syncobj_in: syncobj_in.map_or(0, Syncobj::handle),
            syncpt: abi::SubmitSyncpt {
                id: syncpt,
                increments,
                ..Default::default()
            },
            num_syncobj_signals: signals.len() as u32,
            syncobj_signals_ptr: signals.as_ptr() as u64,
            ..Default::default()
        };
        // Kernels without SUBMIT_BUF_READ_ONLY refuse it: then submit
        // without, from then on.
        static READ_ONLY: AtomicU8 = AtomicU8::new(READ_ONLY_UNKNOWN);
        let read_only = READ_ONLY.load(Ordering::Relaxed);
        let flagged = bufs
            .iter()
            .any(|b| b.flags & abi::SUBMIT_BUF_READ_ONLY != 0);
        let stripped: Vec<_>;
        if flagged && read_only == READ_ONLY_REFUSED {
            stripped = strip_read_only(bufs);
            args.bufs_ptr = stripped.as_ptr() as u64;
        }
        match self.ioctl::<CHANNEL_SUBMIT, _>(&mut args) {
            Err(Errno::INVAL) if flagged && read_only == READ_ONLY_UNKNOWN => {
                let stripped = strip_read_only(bufs);
                args.bufs_ptr = stripped.as_ptr() as u64;
                self.ioctl::<CHANNEL_SUBMIT, _>(&mut args)?;
                READ_ONLY.store(READ_ONLY_REFUSED, Ordering::Relaxed);
            }
            r => {
                r?;
                if flagged {
                    READ_ONLY.store(READ_ONLY_TAKEN, Ordering::Relaxed);
                }
            }
        }
        Ok(args.syncpt.value)
    }

    /// A syncobj, binary or a timeline, without a fence, or with a
    /// signalled one.
    pub fn syncobj_create(&'static self) -> Result<Syncobj, Errno> {
        self.syncobj_create_signaled(false)
    }

    pub fn syncobj_create_signaled(&'static self, signaled: bool) -> Result<Syncobj, Errno> {
        let handle = self.create_syncobj(signaled).map_err(errno)?;
        Ok(Syncobj {
            tegra: self,
            handle,
        })
    }

    /// The GEM handle of a dma-buf: an existing one if it's one of ours.
    pub fn prime_import(&self, fd: BorrowedFd<'_>) -> Result<u32, Errno> {
        Ok(self.prime_fd_to_buffer(fd).map_err(errno)?.into())
    }

    /// A client managed syncpoint, which only the CPU increments, freed with
    /// [`Self::syncpoint_free`] or the process.
    /// A virtual syncpoint where the kernel has them, else a hardware one:
    /// kernels before them ignore the flag, later ones without them refuse
    /// it.
    pub fn syncpoint_allocate(&self) -> Result<u32, Errno> {
        let mut args = abi::SyncpointAllocate {
            id: 0,
            flags: abi::SYNCPOINT_VIRTUAL,
        };
        match self.ioctl::<SYNCPOINT_ALLOCATE, _>(&mut args) {
            Err(Errno::OPNOTSUPP | Errno::INVAL) => {
                args = abi::SyncpointAllocate::default();
                self.ioctl::<SYNCPOINT_ALLOCATE, _>(&mut args)?;
            }
            r => r?,
        }
        Ok(args.id)
    }

    pub fn syncpoint_free(&self, id: u32) -> Result<(), Errno> {
        self.ioctl::<SYNCPOINT_FREE, _>(&mut abi::SyncpointAllocate { id, flags: 0 })
    }
}

/// A syncobj, destroyed on drop.
pub struct Syncobj {
    tegra: &'static Tegra,
    handle: syncobj::Handle,
}

impl Syncobj {
    pub fn handle(&self) -> u32 {
        self.handle.into()
    }

    /// Its fence, as a sync_file.
    pub fn export_sync_file(&self) -> Result<OwnedFd, Errno> {
        self.tegra.syncobj_to_fd(self.handle, true).map_err(errno)
    }

    /// The fence of a point of it as a timeline, as a sync_file.
    pub fn export_point(&self, point: u64) -> Result<OwnedFd, Errno> {
        let mut args = abi::SyncobjHandle {
            handle: self.handle(),
            flags: abi::SYNCOBJ_EXPORT_SYNC_FILE | abi::SYNCOBJ_EXPORT_TIMELINE,
            fd: -1,
            point,
            ..Default::default()
        };
        self.tegra.ioctl::<SYNCOBJ_HANDLE_TO_FD, _>(&mut args)?;
        crate::sync::owned(args.fd)
    }

    /// Replaces its fence with a sync_file's.
    pub fn import_sync_file(&self, fence: BorrowedFd<'_>) -> Result<(), Errno> {
        // drm's fd_to_syncobj() imports sync_files into new syncobjs only
        let mut args = abi::SyncobjHandle {
            handle: self.handle(),
            flags: abi::SYNCOBJ_IMPORT_SYNC_FILE,
            fd: fence.as_raw_fd(),
            ..Default::default()
        };
        self.tegra.ioctl::<SYNCOBJ_FD_TO_HANDLE, _>(&mut args)
    }
}

impl Drop for Syncobj {
    fn drop(&mut self) {
        let _ = self.tegra.destroy_syncobj(self.handle);
    }
}

/// A GEM object, closed on drop. Mappings of it keep the memory alive.
pub struct Gem {
    tegra: &'static Tegra,
    handle: NonZeroU32,
    size: usize,
    /// Ours alone: created here and never exported, so it may be reused.
    private: std::sync::atomic::AtomicBool,
}

impl Gem {
    /// Takes over a GEM handle, which nothing else must close.
    pub fn from_handle(tegra: &'static Tegra, handle: u32, size: usize) -> Result<Self, Errno> {
        let handle = NonZeroU32::new(handle).ok_or(Errno::INVAL)?;
        track(handle.get());
        Ok(Self {
            tegra,
            handle,
            size,
            private: false.into(),
        })
    }

    /// A dma-buf of it.
    pub fn export(&self) -> Result<OwnedFd, Errno> {
        self.private
            .store(false, std::sync::atomic::Ordering::Relaxed);
        let flags = (OFlags::CLOEXEC | OFlags::RDWR).bits();
        self.tegra
            .buffer_to_prime_fd(buffer::Handle::from(self.handle), flags)
            .map_err(errno)
    }

    pub fn handle(&self) -> u32 {
        self.handle.get()
    }

    /// Whether only we know it: created here and never exported.
    pub fn is_private(&self) -> bool {
        self.private.load(std::sync::atomic::Ordering::Relaxed)
    }

    pub fn size(&self) -> usize {
        self.size
    }

    /// The offset to mmap() it at on the DRM file.
    pub fn mmap_offset(&self) -> Result<u64, Errno> {
        let mut args = abi::GemMmap {
            handle: self.handle(),
            ..Default::default()
        };
        self.tegra.ioctl::<GEM_MMAP, _>(&mut args)?;
        Ok(args.offset)
    }

    pub fn tegra(&self) -> &'static Tegra {
        self.tegra
    }
}

/// TEMPORARY: the live GEM handles, to catch two objects sharing one.
static LIVE: Mutex<std::collections::BTreeSet<u32>> = Mutex::new(std::collections::BTreeSet::new());

fn track(handle: u32) {
    if !LIVE.lock().unwrap().insert(handle) {
        events::gem_alias(handle);
    }
}

impl Drop for Gem {
    fn drop(&mut self) {
        LIVE.lock().unwrap().remove(&self.handle.get());
        if let Err(e) = self.tegra.close_buffer(buffer::Handle::from(self.handle)) {
            events::gem_close(self.handle.get(), -e.raw_os_error().unwrap_or(libc::EIO));
        }
    }
}

/// Struct sizes the ioctl numbers encode, from the C header.
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn opcodes() {
        assert_eq!(GEM_CREATE, 0xc0106440);
        assert_eq!(CHANNEL_OPEN, 0xc0186450);
        assert_eq!(CHANNEL_SUBMIT, 0xc0586454);
        assert_eq!(SYNCOBJ_HANDLE_TO_FD, 0xc01864c1);
        assert_eq!(SYNCOBJ_FD_TO_HANDLE, 0xc01864c2);
        assert_eq!(SYNCPOINT_ALLOCATE, 0xc0086460);
    }
}
