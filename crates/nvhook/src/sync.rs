// SPDX-License-Identifier: GPL-2.0-only
//! Implicit sync of dma-bufs: their fences as sync_files, in and out
//! (include/uapi/linux/dma-buf.h, sync_file.h). Tegra DRM jobs don't fence
//! the buffers they use, so scanout and other drivers wouldn't wait for
//! them; nvhook does it for the buffers it shares, see nvhost's flush.

use std::os::fd::{AsRawFd, BorrowedFd, FromRawFd, OwnedFd};

use bytemuck::{Pod, Zeroable};
use rustix::{
    io::Errno,
    ioctl::{self, Opcode, Setter, Updater, opcode},
};

/// For a writer: every fence, readers' too.
pub const DMA_BUF_SYNC_WRITE: u32 = 2;

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable, Default)]
struct DmaBufSyncFile {
    flags: u32,
    fd: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable)]
struct SyncMergeData {
    name: [u8; 32],
    fd2: i32,
    fence: i32,
    flags: u32,
    pad: u32,
}

const DMA_BUF_IOCTL_EXPORT_SYNC_FILE: Opcode = opcode::read_write::<DmaBufSyncFile>(b'b', 2);
const DMA_BUF_IOCTL_IMPORT_SYNC_FILE: Opcode = opcode::write::<DmaBufSyncFile>(b'b', 3);
const SYNC_IOC_MERGE: Opcode = opcode::read_write::<SyncMergeData>(b'>', 3);

/// Takes over an fd the kernel just returned.
pub fn owned(fd: i32) -> Result<OwnedFd, Errno> {
    if fd < 0 {
        return Err(Errno::IO);
    }
    // SAFETY: a new fd, which nothing else owns
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

/// The fences a user of the dma-buf, `flags` says how, must wait for.
pub fn export(dmabuf: BorrowedFd<'_>, flags: u32) -> Result<OwnedFd, Errno> {
    let mut args = DmaBufSyncFile { flags, fd: -1 };
    // SAFETY: the ioctl takes and fills in this struct
    unsafe {
        ioctl::ioctl(
            dmabuf,
            Updater::<DMA_BUF_IOCTL_EXPORT_SYNC_FILE, _>::new(&mut args),
        )
    }?;
    owned(args.fd)
}

/// Adds a fence to the dma-buf, for a user `flags` says how.
pub fn import(dmabuf: BorrowedFd<'_>, fence: BorrowedFd<'_>, flags: u32) -> Result<(), Errno> {
    let args = DmaBufSyncFile {
        flags,
        fd: fence.as_raw_fd(),
    };
    // SAFETY: the ioctl reads this struct
    unsafe {
        ioctl::ioctl(
            dmabuf,
            Setter::<DMA_BUF_IOCTL_IMPORT_SYNC_FILE, _>::new(args),
        )
    }
}

/// A sync_file signalled once both are.
pub fn merge(a: BorrowedFd<'_>, b: BorrowedFd<'_>) -> Result<OwnedFd, Errno> {
    let mut args = SyncMergeData {
        name: [0; 32],
        fd2: b.as_raw_fd(),
        fence: -1,
        flags: 0,
        pad: 0,
    };
    args.name[..6].copy_from_slice(b"nvhook");
    // SAFETY: the ioctl takes and fills in this struct
    unsafe { ioctl::ioctl(a, Updater::<SYNC_IOC_MERGE, _>::new(&mut args)) }?;
    owned(args.fence)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// From the C headers.
    #[test]
    fn opcodes() {
        assert_eq!(DMA_BUF_IOCTL_EXPORT_SYNC_FILE, 0xc0086202);
        assert_eq!(DMA_BUF_IOCTL_IMPORT_SYNC_FILE, 0x40086203);
        assert_eq!(SYNC_IOC_MERGE, 0xc0303e03);
    }
}
