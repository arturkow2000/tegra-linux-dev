// SPDX-License-Identifier: GPL-2.0-only
//! Explicit sync: the fences of the blobs' jobs as sync_files, and fences
//! the next jobs wait for, for the EGL proxy's EGL_ANDROID_native_fence_sync
//! and the headless libnvwsi's Wayland linux-drm-syncobj-v1.
//!
//! The blobs know a job's fence as its syncpoint and the value it ends at.
//! Each channel has a timeline syncobj, of which every job signals the next
//! point, and remembers which point its last jobs' values are. The fences
//! are per thread, as GL contexts are: the jobs a thread queued, and the
//! fences its next jobs wait for, whichever engine they're for.
//!
//! The C functions return a new fd or 0, or a negative errno.

use std::{
    cell::RefCell,
    collections::{BTreeMap, VecDeque},
    ffi::c_int,
    os::fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd},
    sync::{Arc, Mutex, OnceLock, Weak},
};

use rustix::io::Errno;

use crate::{
    drm::{Syncobj, Tegra, abi},
    sync,
};

/// How many of its last jobs a timeline remembers the points of. Fences of
/// older jobs are covered by the oldest one remembered.
const REMEMBERED: usize = 256;

/// A channel's jobs, as points of a timeline syncobj.
pub struct Timeline {
    syncobj: Syncobj,
    state: Mutex<Points>,
}

#[derive(Default)]
struct Points {
    /// The last point handed out.
    next: u64,
    /// The values the last jobs end at, and their points, oldest first.
    jobs: VecDeque<(u32, u64)>,
}

/// The timelines by their syncpoint.
static TIMELINES: Mutex<BTreeMap<u32, Weak<Timeline>>> = Mutex::new(BTreeMap::new());

// Threads may queue jobs while they exit, from the destructors of the
// blobs' thread locals, after these are gone: then they have no fences.
thread_local! {
    /// The last job this thread queued on each timeline, and its point.
    static LAST: RefCell<Vec<(Weak<Timeline>, u64)>> = const { RefCell::new(Vec::new()) };
    /// What this thread's next jobs wait for, until it's signalled.
    static WAITS: RefCell<Vec<OwnedFd>> = const { RefCell::new(Vec::new()) };
}

/// Whether the kernel has what explicit sync needs.
pub fn supported() -> bool {
    static SUPPORTED: OnceLock<bool> = OnceLock::new();
    *SUPPORTED.get_or_init(|| Tegra::get().is_ok_and(Tegra::has_timelines))
}

impl Timeline {
    /// The timeline of a channel's jobs on `syncpt`, if the channel can
    /// signal one.
    pub fn new(tegra: &'static Tegra, syncpt: u32, caps: u32) -> Option<Arc<Self>> {
        if caps & abi::CHANNEL_CAP_SYNCOBJS == 0 || !supported() {
            return None;
        }
        let tl = Arc::new(Self {
            syncobj: tegra.syncobj_create().ok()?,
            state: Mutex::default(),
        });
        let mut timelines = TIMELINES.lock().unwrap();
        timelines.retain(|_, t| t.strong_count() > 0);
        timelines.insert(syncpt, Arc::downgrade(&tl));
        Some(tl)
    }

    /// The point the next job signals, which [`Self::queued`] confirms.
    /// Jobs are queued one at a time, under their channel's lock.
    pub fn signal(&self) -> abi::SubmitSyncobj {
        let next = self.state.lock().unwrap().next + 1;
        abi::SubmitSyncobj {
            handle: self.syncobj.handle(),
            flags: 0,
            point: next,
        }
    }

    /// The job signalling `point` is queued, ending at `value`.
    pub fn queued(self: &Arc<Self>, point: u64, value: u32) {
        let mut state = self.state.lock().unwrap();
        state.next = point;
        if state.jobs.len() == REMEMBERED {
            state.jobs.pop_front();
        }
        state.jobs.push_back((value, point));
        drop(state);
        let _ = LAST.try_with(|last| {
            let mut last = last.borrow_mut();
            last.retain(|(t, _)| t.strong_count() > 0 && !std::ptr::eq(t.as_ptr(), &**self));
            last.push((Arc::downgrade(self), point));
        });
    }

    fn point(&self, value: u32) -> Result<u64, Errno> {
        self.state.lock().unwrap().point(value)
    }
}

impl Points {
    /// The point of the first job ending at `value` or later.
    fn point(&self, value: u32) -> Result<u64, Errno> {
        let &(last, _) = self.jobs.back().ok_or(Errno::INVAL)?;
        // not queued yet
        if (last.wrapping_sub(value) as i32) < 0 {
            return Err(Errno::INVAL);
        }
        let i = self
            .jobs
            .partition_point(|&(v, _)| (value.wrapping_sub(v) as i32) > 0);
        Ok(self.jobs[i].1)
    }
}

/// A sync_file that is signalled already.
fn signalled() -> Result<OwnedFd, Errno> {
    static SIGNALLED: OnceLock<Result<Syncobj, Errno>> = OnceLock::new();
    SIGNALLED
        .get_or_init(|| Tegra::get()?.syncobj_create_signaled(true))
        .as_ref()
        .map_err(|e| *e)?
        .export_sync_file()
}

/// The fence of the job ending at `value` on `syncpt`.
fn fence(syncpt: u32, value: u32) -> Result<OwnedFd, Errno> {
    let tl = TIMELINES
        .lock()
        .unwrap()
        .get(&syncpt)
        .and_then(Weak::upgrade)
        .ok_or(Errno::INVAL)?;
    tl.syncobj.export_point(tl.point(value)?)
}

/// The fence of this thread's jobs.
fn thread_fence() -> Result<OwnedFd, Errno> {
    let points: Vec<_> = LAST
        .try_with(|last| {
            last.borrow()
                .iter()
                .filter_map(|(t, p)| Some((t.upgrade()?, *p)))
                .collect()
        })
        .unwrap_or_default();
    let mut fence: Option<OwnedFd> = None;
    for (tl, point) in points {
        let f = tl.syncobj.export_point(point)?;
        fence = Some(match fence {
            Some(prev) => sync::merge(prev.as_fd(), f.as_fd())?,
            None => f,
        });
    }
    fence.map_or_else(signalled, Ok)
}

fn is_signalled(fence: BorrowedFd<'_>) -> bool {
    let mut pfd = libc::pollfd {
        fd: fence.as_raw_fd(),
        events: libc::POLLIN,
        revents: 0,
    };
    // SAFETY: one valid pollfd
    unsafe { libc::poll(&mut pfd, 1, 0) == 1 }
}

/// What this thread's next job must wait for, merged into one sync_file,
/// or None.
pub fn thread_waits() -> Result<Option<OwnedFd>, Errno> {
    WAITS
        .try_with(|waits| {
            let mut waits = waits.borrow_mut();
            waits.retain(|f| !is_signalled(f.as_fd()));
            let mut fence: Option<OwnedFd> = None;
            for f in waits.iter() {
                fence = Some(match fence {
                    Some(prev) => sync::merge(prev.as_fd(), f.as_fd())?,
                    None => f.try_clone().map_err(|_| Errno::NOMEM)?,
                });
            }
            Ok(fence)
        })
        .unwrap_or(Ok(None))
}

fn ret(r: Result<OwnedFd, Errno>) -> c_int {
    match r {
        Ok(fd) => std::os::fd::IntoRawFd::into_raw_fd(fd),
        Err(e) => -e.raw_os_error(),
    }
}

fn active() -> Result<(), Errno> {
    if crate::init::DISABLED.load(core::sync::atomic::Ordering::Relaxed) || !supported() {
        return Err(Errno::NOSYS);
    }
    Ok(())
}

/// 1 if the functions below work, 0 if they fail.
#[unsafe(no_mangle)]
pub extern "C" fn nvhook_explicit_sync() -> c_int {
    active().is_ok() as c_int
}

/// The Tegra DRM render node the jobs are queued on, for syncobjs of the
/// caller's. nvhook's, which the caller doesn't close.
#[unsafe(no_mangle)]
pub extern "C" fn nvhook_drm_fd() -> c_int {
    match active().and_then(|_| Tegra::get()) {
        Ok(tegra) => tegra.as_fd().as_raw_fd(),
        Err(e) => -e.raw_os_error(),
    }
}

/// A sync_file of the fence the blobs know as `syncpt` reaching `value`,
/// the end of one of the process's jobs.
#[unsafe(no_mangle)]
pub extern "C" fn nvhook_fence_sync_file(syncpt: u32, value: u32) -> c_int {
    ret(active().and_then(|_| fence(syncpt, value)))
}

/// A sync_file of the calling thread's jobs queued so far, a signalled one
/// if there are none.
#[unsafe(no_mangle)]
pub extern "C" fn nvhook_thread_fence() -> c_int {
    ret(active().and_then(|_| thread_fence()))
}

/// The calling thread's next jobs wait for the sync_file `fd`, which stays
/// the caller's.
#[unsafe(no_mangle)]
pub extern "C" fn nvhook_thread_wait(fd: c_int) -> c_int {
    let r = active().and_then(|_| {
        if fd < 0 {
            return Err(Errno::BADF);
        }
        // SAFETY: the caller's open fd, for the length of the call
        let fence = unsafe { BorrowedFd::borrow_raw(fd) };
        let fence = fence.try_clone_to_owned().map_err(|_| Errno::BADF)?;
        if !is_signalled(fence.as_fd()) {
            let _ = WAITS.try_with(|w| w.borrow_mut().push(fence));
        }
        Ok(())
    });
    match r {
        Ok(()) => 0,
        Err(e) => -e.raw_os_error(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn points(jobs: &[(u32, u64)]) -> Points {
        Points {
            next: jobs.last().map_or(0, |j| j.1),
            jobs: jobs.iter().copied().collect(),
        }
    }

    fn point(p: Points, value: u32) -> Result<u64, Errno> {
        p.point(value)
    }

    #[test]
    fn points_of_values() {
        let jobs = [(10, 1), (14, 2), (20, 3)];
        assert_eq!(point(points(&jobs), 14), Ok(2));
        assert_eq!(point(points(&jobs), 12), Ok(2));
        assert_eq!(point(points(&jobs), 3), Ok(1));
        assert_eq!(point(points(&jobs), 20), Ok(3));
        assert_eq!(point(points(&jobs), 21), Err(Errno::INVAL));
        // across the wrap
        let jobs = [(u32::MAX - 1, 7), (2, 8)];
        assert_eq!(point(points(&jobs), u32::MAX), Ok(8));
        assert_eq!(point(points(&jobs), 1), Ok(8));
        assert_eq!(point(points(&jobs), u32::MAX - 3), Ok(7));
    }
}
