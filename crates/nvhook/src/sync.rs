// SPDX-License-Identifier: GPL-2.0-only
//! sync_files (include/uapi/linux/sync_file.h), for [`crate::explicit`].

use std::os::fd::{AsRawFd, BorrowedFd, FromRawFd, OwnedFd};

use bytemuck::{Pod, Zeroable};
use rustix::{
    io::Errno,
    ioctl::{self, Opcode, Updater, opcode},
};

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable)]
struct SyncMergeData {
    name: [u8; 32],
    fd2: i32,
    fence: i32,
    flags: u32,
    pad: u32,
}

const SYNC_IOC_MERGE: Opcode = opcode::read_write::<SyncMergeData>(b'>', 3);

/// Takes over an fd the kernel just returned.
pub fn owned(fd: i32) -> Result<OwnedFd, Errno> {
    if fd < 0 {
        return Err(Errno::IO);
    }
    // SAFETY: a new fd, which nothing else owns
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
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
        assert_eq!(SYNC_IOC_MERGE, 0xc0303e03);
    }
}
