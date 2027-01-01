// SPDX-License-Identifier: GPL-2.0-only
//! /dev/nvhost-ctrl (syncpoints) and the /dev/nvhost-gr2d and gr3d channels
//! (command submission), on Tegra DRM's staging UAPI. The ABI is the
//! downstream R16 kernel's, see nvhost-compat/nvhost_abi.h.
//!
//! Channels have syncpoints of their own, allocated from Tegra DRM, and wait
//! bases that only exist for [`crate::stream`] to translate.

use std::{
    collections::BTreeMap,
    ffi::c_int,
    os::fd::AsFd,
    sync::{
        Arc, Mutex, OnceLock, Weak,
        atomic::{AtomicU32, Ordering},
    },
};

use bytemuck::Pod;
use rustix::{
    io::Errno,
    ioctl::{Opcode, opcode},
};

use crate::{
    device::{Device, arg, stub, unknown_ioctl},
    drm::{self, Gem, Syncobj, Tegra},
    events,
    explicit::{self, Timeline},
    hooks,
    nvmap::{self, Handle},
    stream::{Cmd, Gather, MipPitch, Relocs, Target, Translator},
};

mod abi {
    use bytemuck::{Pod, Zeroable};

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct GetParam {
        pub value: u32,
    }

    /// SUBMIT_EXT; write() then takes the cmdbufs, relocs, waitchks and,
    /// from version 2, reloc shifts.
    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SubmitHdrExt {
        pub syncpt_id: u32,
        pub syncpt_incrs: u32,
        pub num_cmdbufs: u32,
        pub num_relocs: u32,
        pub submit_version: u32,
        pub num_waitchks: u32,
        pub waitchk_mask: u32,
        pub pad: [u32; 5],
    }

    pub const SUBMIT_VERSION_V2: u32 = 2;

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct Cmdbuf {
        pub mem: u32,
        pub offset: u32,
        pub words: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct Reloc {
        pub cmdbuf_mem: u32,
        pub cmdbuf_offset: u32,
        pub target: u32,
        pub target_offset: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct RelocShift {
        pub shift: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct Waitchk {
        pub mem: u32,
        pub offset: u32,
        pub syncpt_id: u32,
        pub thresh: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SetNvmapFd {
        pub fd: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct Read3dReg {
        pub offset: u32,
        pub value: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct ClkRate {
        pub rate: u64,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SetTimeout {
        pub timeout: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SetPriority {
        pub priority: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SyncptRead {
        pub id: u32,
        pub value: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SyncptIncr {
        pub id: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SyncptWait {
        pub id: u32,
        pub thresh: u32,
        pub timeout: i32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct SyncptWaitex {
        pub id: u32,
        pub thresh: u32,
        pub timeout: i32,
        pub value: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct ModuleMutex {
        pub id: u32,
        pub lock: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct ModuleRegrdwr {
        pub id: u32,
        pub num_offsets: u32,
        pub block_size: u32,
        pub offsets: u32,
        pub values: u32,
        pub write: u32,
    }
}

const MAGIC: u8 = b'H';

const CTRL_SYNCPT_READ: Opcode = opcode::read_write::<abi::SyncptRead>(MAGIC, 1);
const CTRL_SYNCPT_INCR: Opcode = opcode::write::<abi::SyncptIncr>(MAGIC, 2);
const CTRL_SYNCPT_WAIT: Opcode = opcode::write::<abi::SyncptWait>(MAGIC, 3);
const CTRL_MODULE_MUTEX: Opcode = opcode::read_write::<abi::ModuleMutex>(MAGIC, 4);
const CTRL_MODULE_REGRDWR: Opcode = opcode::read_write::<abi::ModuleRegrdwr>(MAGIC, 5);
const CTRL_SYNCPT_WAITEX: Opcode = opcode::read_write::<abi::SyncptWaitex>(MAGIC, 6);
const CTRL_GET_VERSION: Opcode = opcode::read::<abi::GetParam>(MAGIC, 7);

const CHANNEL_FLUSH: Opcode = opcode::read::<abi::GetParam>(MAGIC, 1);
const CHANNEL_GET_SYNCPOINTS: Opcode = opcode::read::<abi::GetParam>(MAGIC, 2);
const CHANNEL_GET_WAITBASES: Opcode = opcode::read::<abi::GetParam>(MAGIC, 3);
const CHANNEL_GET_MODMUTEXES: Opcode = opcode::read::<abi::GetParam>(MAGIC, 4);
const CHANNEL_SET_NVMAP_FD: Opcode = opcode::write::<abi::SetNvmapFd>(MAGIC, 5);
const CHANNEL_NULL_KICKOFF: Opcode = opcode::read::<abi::GetParam>(MAGIC, 6);
const CHANNEL_SUBMIT_EXT: Opcode = opcode::write::<abi::SubmitHdrExt>(MAGIC, 7);
const CHANNEL_READ_3D_REG: Opcode = opcode::read_write::<abi::Read3dReg>(MAGIC, 8);
const CHANNEL_GET_CLK_RATE: Opcode = opcode::read::<abi::ClkRate>(MAGIC, 9);
const CHANNEL_SET_CLK_RATE: Opcode = opcode::write::<abi::ClkRate>(MAGIC, 10);
const CHANNEL_SET_TIMEOUT: Opcode = opcode::write::<abi::SetTimeout>(MAGIC, 11);
const CHANNEL_GET_TIMEDOUT: Opcode = opcode::read::<abi::GetParam>(MAGIC, 12);
const CHANNEL_SET_PRIORITY: Opcode = opcode::write::<abi::SetPriority>(MAGIC, 13);

/// The highest value queued for each syncpoint we incremented: by jobs, or
/// by the CPU for client managed ones. Downstream exposed it in sysfs.
static MAXES: Mutex<BTreeMap<u32, u32>> = Mutex::new(BTreeMap::new());

/// Whether a relocation's offset, signed, doesn't start past the end of
/// its buffer of `size` bytes. A negative one can't be checked: how far
/// the engine fetches from the base depends on the draw.
fn reloc_in_bounds(offset: u32, size: usize) -> bool {
    (offset as i32) < 0 || (offset as usize) < size
}

/// Says why a job was dropped at flush, on stderr: the blobs only log the
/// errno, and don't recover. The first ten times, then at powers of two.
fn flush_failed(what: std::fmt::Arguments) {
    static FAILED: AtomicU32 = AtomicU32::new(0);
    let n = FAILED.fetch_add(1, Ordering::Relaxed) + 1;
    if n <= 10 || n.is_power_of_two() {
        eprintln!("nvhook: flush failed ({n} so far): {what}");
    }
}

/// The second syncpoint the 2D channels report, like downstream's 2D_1. The
/// blobs never use it: it stayed at 0 in every process, while taking one of
/// Tegra20's 32 syncpoints for each GL context, a third of them. So it is
/// not a hardware one: CTRL reads, increments and waits of this id are
/// served from [`SYNCPT1_VALUE`], and no channel gets the real one.
const SYNCPT1: u32 = 31;
static SYNCPT1_VALUE: AtomicU32 = AtomicU32::new(0);

/// The kernel's syncpoint IDs by the blobs', which keep them in a 32-bit
/// mask, 0 for none: virtual syncpoints have IDs from 32 up. A blob ID is
/// the kernel's where it can be, for hardware syncpoints.
static BLOB_SYNCPTS: [AtomicU32; SYNCPT1 as usize] =
    [const { AtomicU32::new(0) }; SYNCPT1 as usize];

/// The kernel's syncpoint ID for the blobs' `id`: unchanged if none of our
/// channels has it.
pub fn kernel_syncpt(id: u32) -> u32 {
    match BLOB_SYNCPTS
        .get(id as usize)
        .map(|k| k.load(Ordering::Relaxed))
    {
        Some(k) if k != 0 => k,
        _ => id,
    }
}

/// A blob ID for the kernel's syncpoint `kernel`, below [`SYNCPT1`].
fn blob_syncpt_alloc(kernel: u32) -> Option<u32> {
    let take = |id: u32| {
        BLOB_SYNCPTS[id as usize]
            .compare_exchange(0, kernel, Ordering::Relaxed, Ordering::Relaxed)
            .is_ok()
    };
    if kernel < SYNCPT1 && take(kernel) {
        return Some(kernel);
    }
    // 0 is the kernel's
    (1..SYNCPT1).find(|&id| take(id))
}

fn blob_syncpt_free(id: u32) {
    BLOB_SYNCPTS[id as usize].store(0, Ordering::Relaxed);
}

/// Whether a wait for `thresh` is done at `value`, wrapping like host1x.
fn syncpt_reached(value: u32, thresh: u32) -> bool {
    value.wrapping_sub(thresh) as i32 >= 0
}

fn set_max(id: u32, value: u32) {
    MAXES.lock().unwrap().insert(id, value);
}

/// The values every syncpoint we incremented is queued to reach: once they
/// are, the jobs queued so far are done.
pub fn queued() -> Vec<(u32, u32)> {
    MAXES
        .lock()
        .unwrap()
        .iter()
        .map(|(&id, &v)| (id, v))
        .collect()
}

/// /sys/bus/nvhost/devices/host1x/syncpt/<id>/max, its value when opened.
pub struct SyncptMax {
    text: Vec<u8>,
    pos: Mutex<usize>,
}

impl SyncptMax {
    pub fn open(id: u32) -> Result<Self, Errno> {
        let kernel = if id == SYNCPT1 { id } else { kernel_syncpt(id) };
        let max = MAXES.lock().unwrap().get(&kernel).copied();
        // never incremented by us, it's at its max
        let max = match max {
            Some(max) => max,
            None if id == SYNCPT1 => SYNCPT1_VALUE.load(Ordering::Relaxed),
            None => Tegra::get()?.syncpt_read(kernel)?,
        };
        Ok(Self {
            text: format!("{max}\n").into_bytes(),
            pos: Mutex::new(0),
        })
    }
}

impl Device for SyncptMax {
    fn name(&self) -> &str {
        "syncpt max"
    }

    fn read(&self, buf: &mut [u8]) -> Result<usize, Errno> {
        let mut pos = self.pos.lock().unwrap();
        let rest = &self.text[*pos..];
        let n = rest.len().min(buf.len());
        buf[..n].copy_from_slice(&rest[..n]);
        *pos += n;
        Ok(n)
    }
}

/// /dev/nvhost-ctrl. Syncpoints are global, any can be read and waited for.
pub struct Ctrl {
    tegra: &'static Tegra,
}

impl Ctrl {
    pub fn open() -> Result<Self, Errno> {
        Ok(Self {
            tegra: Tegra::get()?,
        })
    }

    /// The timeout is in ms, negative waits forever and 0 only checks.
    /// EAGAIN on timeout. SYNCPT_WAIT shares the layout, without the value.
    fn waitex(&self, args: &mut abi::SyncptWaitex) -> Result<c_int, Errno> {
        let timeout = u32::try_from(args.timeout).unwrap_or(drm::NO_TIMEOUT);
        let r = if args.id == SYNCPT1 {
            // only the CPU increments it, a wait that isn't done never is
            let value = SYNCPT1_VALUE.load(Ordering::Relaxed);
            events::syncpt1_used(b"wait");
            if syncpt_reached(value, args.thresh) {
                Ok(value)
            } else {
                Err(Errno::AGAIN)
            }
        } else {
            self.tegra
                .syncpt_wait(kernel_syncpt(args.id), args.thresh, timeout)
        };
        args.value = r?;
        Ok(0)
    }
}

impl Device for Ctrl {
    fn name(&self) -> &str {
        "nvhost-ctrl"
    }

    fn ioctl(&self, request: Opcode, a: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CTRL_SYNCPT_READ => {
                let args: &mut abi::SyncptRead = arg(a)?;
                args.value = if args.id == SYNCPT1 {
                    events::syncpt1_used(b"read");
                    SYNCPT1_VALUE.load(Ordering::Relaxed)
                } else {
                    self.tegra.syncpt_read(kernel_syncpt(args.id))?
                };
                Ok(0)
            }
            CTRL_SYNCPT_INCR => {
                let args: &mut abi::SyncptIncr = arg(a)?;
                if args.id == SYNCPT1 {
                    events::syncpt1_used(b"incr");
                    let value = SYNCPT1_VALUE.fetch_add(1, Ordering::Relaxed);
                    set_max(SYNCPT1, value.wrapping_add(1));
                    return Ok(0);
                }
                // the max follows, like downstream's for client managed ones
                let id = kernel_syncpt(args.id);
                let mut maxes = MAXES.lock().unwrap();
                self.tegra.syncpt_incr(id)?;
                if let Some(max) = maxes.get_mut(&id) {
                    *max = max.wrapping_add(1);
                } else {
                    maxes.insert(id, self.tegra.syncpt_read(id)?);
                }
                Ok(0)
            }
            CTRL_SYNCPT_WAIT => {
                let args: &mut abi::SyncptWait = arg(a)?;
                let mut ex = abi::SyncptWaitex {
                    id: args.id,
                    thresh: args.thresh,
                    timeout: args.timeout,
                    value: 0,
                };
                self.waitex(&mut ex)
            }
            CTRL_SYNCPT_WAITEX => self.waitex(arg(a)?),
            CTRL_MODULE_MUTEX => stub(name, "MODULE_MUTEX"),
            CTRL_MODULE_REGRDWR => stub(name, "MODULE_REGRDWR"),
            CTRL_GET_VERSION => {
                arg::<abi::GetParam>(a)?.value = abi::SUBMIT_VERSION_V2;
                Ok(0)
            }
            _ => unknown_ioctl(name, request),
        }
    }
}

/// The engines with channels.
#[derive(Clone, Copy)]
pub enum Engine {
    Gr2d,
    Gr3d,
}

impl Engine {
    fn name(self) -> &'static str {
        match self {
            Self::Gr2d => "nvhost-gr2d",
            Self::Gr3d => "nvhost-gr3d",
        }
    }

    /// The host1x class, which Tegra DRM opens channels by.
    fn class(self) -> u32 {
        match self {
            Self::Gr2d => 0x51,
            Self::Gr3d => 0x60,
        }
    }

    /// The wait base the blobs get, never 0, which they take for none.
    /// Translated away, see [`crate::stream`].
    fn wait_base(self) -> u32 {
        match self {
            Self::Gr2d => 2,
            Self::Gr3d => 1,
        }
    }
}

/// A submit being received: the header from SUBMIT_EXT, then the arrays it
/// announced, filled by write().
struct Submit {
    hdr: abi::SubmitHdrExt,
    cmdbufs: Vec<abi::Cmdbuf>,
    relocs: Vec<abi::Reloc>,
    waitchks: Vec<abi::Waitchk>,
    shifts: Vec<abi::RelocShift>,
    num_shifts: usize,
}

impl Submit {
    fn complete(&self) -> bool {
        self.cmdbufs.len() == self.hdr.num_cmdbufs as usize
            && self.relocs.len() == self.hdr.num_relocs as usize
            && self.waitchks.len() == self.hdr.num_waitchks as usize
            && self.shifts.len() == self.num_shifts
    }

    /// Takes as many whole entries as `buf` has and the array still expects.
    fn fill<T: Pod>(array: &mut Vec<T>, total: usize, buf: &mut &[u8]) -> usize {
        let size = size_of::<T>();
        let n = (buf.len() / size).min(total - array.len());
        let (taken, rest) = buf.split_at(n * size);
        array.extend(
            taken
                .chunks_exact(size)
                .map(bytemuck::pod_read_unaligned::<T>),
        );
        *buf = rest;
        n
    }

    /// Takes entries in order: cmdbufs, relocs, waitchks, then reloc shifts
    /// for V2. Returns the bytes taken, a trailing partial entry isn't.
    fn write(&mut self, mut buf: &[u8]) -> Result<usize, Errno> {
        let len = buf.len();
        while !buf.is_empty() {
            let taken = if self.cmdbufs.len() < self.hdr.num_cmdbufs as usize {
                Self::fill(&mut self.cmdbufs, self.hdr.num_cmdbufs as usize, &mut buf)
            } else if self.relocs.len() < self.hdr.num_relocs as usize {
                Self::fill(&mut self.relocs, self.hdr.num_relocs as usize, &mut buf)
            } else if self.waitchks.len() < self.hdr.num_waitchks as usize {
                Self::fill(&mut self.waitchks, self.hdr.num_waitchks as usize, &mut buf)
            } else if self.shifts.len() < self.num_shifts {
                Self::fill(&mut self.shifts, self.num_shifts, &mut buf)
            } else {
                // more than the header announced
                return Err(Errno::IO);
            };
            if taken == 0 {
                break;
            }
        }
        Ok(len - buf.len())
    }
}

#[derive(Default)]
struct State {
    nvmap_set: bool,
    submit: Option<Submit>,
    /// Handles mapped for the engine, unmapped once freed.
    mappings: BTreeMap<u32, (Weak<Handle>, u32)>,
    /// The engine's render targets, see [`MipPitch`].
    mip: MipPitch,
    /// The syncpoint and value the last job ends at.
    last: Option<(u32, u32)>,
}

/// A channel of an engine, /dev/nvhost-gr2d or /dev/nvhost-gr3d, one per
/// open. Submits are a SUBMIT_EXT ioctl, write() of its payload and FLUSH.
pub struct Channel {
    engine: Engine,
    tegra: &'static Tegra,
    context: u32,
    /// The job syncpoint, and the blobs' ID for it, see [`kernel_syncpt`].
    /// The 2D blobs want a second one, like downstream's 2D_1, which they
    /// get as [`SYNCPT1`].
    syncpt: u32,
    blob_syncpt: u32,
    /// What address 0 is relocated to, see [`crate::stream`], and its
    /// mapping. Made at the first use.
    scratch: OnceLock<(Gem, u32)>,
    /// What a job waits for, see [`Self::wait_for`].
    sync_in: Syncobj,
    /// The jobs as points, for explicit sync, if the kernel has it.
    timeline: Option<Arc<Timeline>>,
    state: Mutex<State>,
}

impl Channel {
    pub fn open(engine: Engine) -> Result<Self, Errno> {
        let tegra = Tegra::get()?;
        let (context, caps) = tegra.channel_open(engine.class())?;
        let cleanup = |e: Errno| {
            let _ = tegra.channel_close(context);
            e
        };
        let syncpt = tegra.syncpoint_allocate().map_err(cleanup)?;
        // below SYNCPT1: the blobs take the lower bit for the job syncpoint
        let Some(blob_syncpt) = blob_syncpt_alloc(syncpt) else {
            events::channel_syncpt_order(engine.class(), syncpt, SYNCPT1);
            let _ = tegra.syncpoint_free(syncpt);
            return Err(cleanup(Errno::BUSY));
        };
        // from here on, drop cleans up
        let owned = || tegra.syncobj_create();
        let channel = |sync_in| Self {
            engine,
            tegra,
            context,
            syncpt,
            blob_syncpt,
            scratch: OnceLock::new(),
            sync_in,
            timeline: Timeline::new(tegra, syncpt, caps),
            state: Mutex::default(),
        };
        let owned = match owned() {
            Ok(owned) => owned,
            Err(e) => {
                let _ = tegra.channel_close(context);
                let _ = tegra.syncpoint_free(syncpt);
                blob_syncpt_free(blob_syncpt);
                return Err(e);
            }
        };
        let channel = channel(owned);
        events::channel_open(
            engine.class(),
            context,
            syncpt,
            match engine {
                Engine::Gr2d => SYNCPT1 as i32,
                Engine::Gr3d => -1,
            },
        );
        Ok(channel)
    }

    /// The scratch buffer's mapping.
    ///
    /// The blobs write address 0 for buffers they don't use, which the
    /// firewall rejects, and which would be physical address 0 without it,
    /// where the kernel's page tables are. Their address registers point at a
    /// page of its own instead. The engine doesn't know a buffer's size: if
    /// it writes such a buffer after all, e.g. a render target the blobs left
    /// at 0, it overruns the page into the memory after it, like any
    /// unchecked command stream can.
    // shortcut: unverified, which writes and how large; a 2048x2048 render
    // target at 4 bytes per pixel would need 16 MiB, too much contiguous
    // memory for every channel
    fn scratch(&self) -> Result<u32, Errno> {
        const SCRATCH_SIZE: usize = 4096;
        let (_, mapping) = self.scratch.get_or_try_init(|| {
            let gem = self.tegra.gem_create(SCRATCH_SIZE)?;
            let mapping = self.tegra.channel_map(self.context, gem.handle())?;
            Ok::<_, Errno>((gem, mapping))
        })?;
        Ok(*mapping)
    }

    /// Of the blobs' IDs.
    fn owns_syncpt(&self, id: u32) -> bool {
        id == self.blob_syncpt
    }

    fn get_syncpoints(&self, args: &mut abi::GetParam) -> Result<c_int, Errno> {
        // a 32-bit mask, enough for Tegra20 and Tegra30
        let bit = |id: u32| 1u32.checked_shl(id).ok_or(Errno::INVAL);
        // the blobs take the lowest bit for the syncpoint with the wait base,
        // which open made sure syncpt is
        let syncpt1 = match self.engine {
            Engine::Gr2d => bit(SYNCPT1)?,
            Engine::Gr3d => 0,
        };
        args.value = bit(self.blob_syncpt)? | syncpt1;
        Ok(0)
    }

    fn set_nvmap_fd(&self, args: &abi::SetNvmapFd) -> Result<c_int, Errno> {
        let is_nvmap = hooks::device(args.fd as c_int).is_some_and(|d| d.is_nvmap());
        if !is_nvmap {
            events::channel_nvmap_fd(self.engine.class(), args.fd);
            return Err(Errno::BADF);
        }
        self.state.lock().unwrap().nvmap_set = true;
        Ok(0)
    }

    fn submit_ext(&self, hdr: &abi::SubmitHdrExt) -> Result<c_int, Errno> {
        let mut state = self.state.lock().unwrap();
        // a complete but unflushed submit is replaced, like downstream
        if state.submit.take().is_some_and(|s| !s.complete()) {
            events::submit_out_of_sync(self.engine.class());
            return Err(Errno::IO);
        }
        if hdr.submit_version > abi::SUBMIT_VERSION_V2 {
            return Err(Errno::INVAL);
        }
        if hdr.num_cmdbufs == 0 || !self.owns_syncpt(hdr.syncpt_id) {
            return Err(Errno::IO);
        }
        if !state.nvmap_set {
            return Err(Errno::FAULT);
        }
        events::submit(
            self.engine.class(),
            hdr.submit_version,
            hdr.syncpt_id,
            hdr.syncpt_incrs,
            hdr.num_cmdbufs,
            hdr.num_relocs,
            hdr.num_waitchks,
        );
        state.submit = Some(Submit {
            hdr: *hdr,
            cmdbufs: Vec::new(),
            relocs: Vec::new(),
            waitchks: Vec::new(),
            shifts: Vec::new(),
            num_shifts: if hdr.submit_version >= abi::SUBMIT_VERSION_V2 {
                hdr.num_relocs as usize
            } else {
                0
            },
        });
        Ok(0)
    }

    /// The blobs' gathers, with their relocations by word.
    fn gathers(submit: &Submit) -> Result<Vec<(Vec<u32>, Relocs)>, Errno> {
        let handle = |id: u32, role: &str, offset: u32| match nvmap::handle(id) {
            Some(h) if h.memory().is_some() => Ok(h),
            h => {
                let why = if h.is_some() { "has no memory" } else { "is gone" };
                flush_failed(format_args!("{role} handle {id:#x}+{offset:#x} {why}"));
                events::flush_handle(id, offset, -libc::ENOENT);
                Err(Errno::NOENT)
            }
        };
        let mut gathers = submit
            .cmdbufs
            .iter()
            .map(|c| {
                let h = handle(c.mem, "gather", c.offset)?;
                Ok((
                    h.memory()
                        .unwrap()
                        .words(c.offset, c.words)
                        // TEMPORARY: debugging black frames
                        .inspect_err(|e| {
                            flush_failed(format_args!(
                                "gather {:#x}+{:#x}, {} words: {e:?}",
                                c.mem, c.offset, c.words
                            ));
                            events::flush_handle(c.mem, c.offset, -e.raw_os_error())
                        })?,
                    BTreeMap::new(),
                ))
            })
            .collect::<Result<Vec<_>, Errno>>()?;
        for (i, r) in submit.relocs.iter().enumerate() {
            // the gather the word is in, several may share a buffer
            let (g, c) = submit
                .cmdbufs
                .iter()
                .enumerate()
                .find(|(_, c)| {
                    c.mem == r.cmdbuf_mem
                        && r.cmdbuf_offset >= c.offset
                        && (r.cmdbuf_offset - c.offset) / 4 < c.words
                })
                .ok_or(Errno::INVAL)
                // TEMPORARY: debugging black frames
                .inspect_err(|_| {
                    flush_failed(format_args!(
                        "reloc at {:#x}+{:#x} is in no gather",
                        r.cmdbuf_mem, r.cmdbuf_offset
                    ));
                    events::flush_handle(r.cmdbuf_mem, r.cmdbuf_offset, -libc::EINVAL)
                })?;
            let word = ((r.cmdbuf_offset - c.offset) / 4) as usize;
            let shift = submit.shifts.get(i).map_or(0, |s| s.shift);
            let target = handle(r.target, "reloc target", r.target_offset)?;
            // TEMPORARY: neither the firewall nor host1x checks it.
            // The offset is signed: for glDrawArrays(first, ...) the blob
            // copies only the vertices drawn and moves an attribute's base
            // back by first * stride, which can put it before the buffer.
            // The engine fetches from first on, so only refuse a base past
            // the end. host1x adds it with 32-bit wraparound.
            let size = target.memory().unwrap().gem().size();
            if !reloc_in_bounds(r.target_offset, size) {
                flush_failed(format_args!(
                    "reloc target {:#x}+{:#x} is past its end, {size:#x}",
                    r.target, r.target_offset
                ));
                events::reloc_bounds(r.target, r.target_offset, size as u32);
                return Err(Errno::INVAL);
            }
            gathers[g].1.insert(word, (target, r.target_offset, shift));
        }
        Ok(gathers)
    }

    /// The engine's mapping of a handle, made at its first use.
    fn mapping(
        &self,
        mappings: &mut BTreeMap<u32, (Weak<Handle>, u32)>,
        h: &Arc<Handle>,
    ) -> Result<u32, Errno> {
        if let Some((_, m)) = mappings.get(&h.id()).filter(|(w, _)| w.strong_count() > 0) {
            return Ok(*m);
        }
        let gem = h.memory().ok_or(Errno::INVAL)?.gem().handle();
        let m = self.tegra.channel_map(self.context, gem)?;
        mappings.insert(h.id(), (Arc::downgrade(h), m));
        Ok(m)
    }

    /// The syncobj with the fences a job must wait for, the calling
    /// thread's (see [`explicit`]), or None. Sync is explicit: nothing waits
    /// for the fences of shared buffers, or adds the job's to them.
    fn wait_for(&self) -> Result<Option<&Syncobj>, Errno> {
        let Some(fence) = explicit::thread_waits()? else {
            return Ok(None);
        };
        self.sync_in.import_sync_file(fence.as_fd())?;
        Ok(Some(&self.sync_in))
    }

    /// Queues the received submit as a Tegra DRM job, its streams translated
    /// by [`crate::stream`], returns the syncpoint value it ends at as the fence.
    /// Waitchks are dropped: they only turned waits for expired thresholds
    /// into no-ops, which the waits are anyway.
    fn flush(&self, args: &mut abi::GetParam) -> Result<c_int, Errno> {
        let class = self.engine.class();
        let mut state = self.state.lock().unwrap();
        // the submit is consumed whether it works or not
        let Some(submit) = state.submit.take().filter(Submit::complete) else {
            events::flush_out_of_sync(class);
            return Err(Errno::FAULT);
        };
        let gathers = Self::gathers(&submit)?;
        // the kernel's ID, submit_ext checked it is ours
        let syncpt = self.syncpt;
        let start = match state.last {
            Some((id, value)) if id == syncpt => value,
            _ => self.tegra.syncpt_read(syncpt)?,
        };
        let tr = Translator {
            class: self.engine.class(),
            syncpt,
            base: self.engine.wait_base(),
            start,
        };
        let job = tr
            .translate(
                &gathers
                    .iter()
                    .map(|(w, r)| Gather {
                        words: w,
                        relocs: r,
                    })
                    .collect::<Vec<_>>(),
                &mut state.mip,
            )
            .inspect_err(|_| events::flush_translate(class))?;

        // textures rendered by earlier jobs, see [`MipPitch`]
        if !job.repitch.is_empty() {
            if let Some((syncpt, value)) = state.last {
                let _ = self.tegra.syncpt_wait(syncpt, value, 2000);
            }
            for r in &job.repitch {
                let done = r
                    .handle
                    .memory()
                    .ok_or(Errno::INVAL)
                    .and_then(|m| m.repitch(r.offset, r.from, r.to, r.rows));
                if let Err(e) = done {
                    events::mip_repitch_error(r.handle.id(), -e.raw_os_error());
                }
            }
        }

        let bufs = job
            .relocs
            .iter()
            .map(|r| {
                let mapping = match &r.target {
                    Target::Handle(h) => self.mapping(&mut state.mappings, h)?,
                    Target::Scratch => self.scratch()?,
                };
                Ok(drm::abi::SubmitBuf {
                    mapping,
                    flags: if r.read_only {
                        drm::abi::SUBMIT_BUF_READ_ONLY
                    } else {
                        0
                    },
                    target_offset: r.offset.into(),
                    gather_offset_words: r.word,
                    shift: r.shift,
                })
            })
            .collect::<Result<Vec<_>, Errno>>()?;
        let cmds: Vec<_> = job
            .cmds
            .iter()
            .map(|c| {
                let (kind, data) = match *c {
                    Cmd::Gather(words) => (drm::abi::SUBMIT_CMD_GATHER_UPTR, [words, 0, 0, 0]),
                    Cmd::Wait { syncpt, value } => {
                        (drm::abi::SUBMIT_CMD_WAIT_SYNCPT, [syncpt, value, 0, 0])
                    }
                    Cmd::WaitRelative { syncpt, value } => (
                        drm::abi::SUBMIT_CMD_WAIT_SYNCPT_RELATIVE,
                        [syncpt, value, 0, 0],
                    ),
                };
                drm::abi::SubmitCmd {
                    kind,
                    flags: 0,
                    data,
                }
            })
            .collect();
        let sync_in = self.wait_for().unwrap_or_else(|e| {
            // shortcut: runs unsynchronized
            events::sync_in_error(class, -e.raw_os_error());
            None
        });
        // the timeline is of the channel's job syncpoint
        let signal = self
            .timeline
            .as_ref()
            .filter(|_| syncpt == self.syncpt)
            .map(|tl| tl.signal());
        // a job too big for one of the kernel goes as several in a row: the
        // first waits for sync_in, the last signals
        let total = submit.hdr.syncpt_incrs + job.incrs;
        let parts = job.parts.len() + 1;
        let (mut cmd0, mut word0, mut part_incrs) = (0, 0, 0);
        for n in 0..parts {
            let (cmd1, incrs) = match job.parts.get(n) {
                Some(p) => (p.cmds, p.incrs),
                None => (cmds.len(), total.saturating_sub(part_incrs)),
            };
            let word1 = word0
                + job.cmds[cmd0..cmd1]
                    .iter()
                    .map(|c| match *c {
                        Cmd::Gather(n) => n,
                        _ => 0,
                    })
                    .sum::<u32>();
            let part_bufs: Vec<_> = if parts == 1 {
                bufs.clone()
            } else {
                bufs.iter()
                    .filter(|b| (word0..word1).contains(&b.gather_offset_words))
                    .map(|b| drm::abi::SubmitBuf {
                        gather_offset_words: b.gather_offset_words - word0,
                        ..*b
                    })
                    .collect()
            };
            let last = n + 1 == parts;
            let done = self
                .tegra
                .channel_submit(
                    self.context,
                    syncpt,
                    incrs,
                    &part_bufs,
                    &cmds[cmd0..cmd1],
                    &job.words[word0 as usize..word1 as usize],
                    if n == 0 { sync_in } else { None },
                    if last { signal.as_slice() } else { &[] },
                )
                .inspect_err(|e| events::flush_error(class, -e.raw_os_error()));
            args.value = match done {
                Ok(fence) => fence,
                // the parts before queued: jobs start after them
                Err(e) if n > 0 => {
                    state.last = Some((syncpt, args.value));
                    return Err(e);
                }
                Err(e) => return Err(e),
            };
            (cmd0, word0, part_incrs) = (cmd1, word1, part_incrs + incrs);
        }
        if let (Some(tl), Some(signal)) = (&self.timeline, signal) {
            tl.queued(signal.point, args.value);
        }
        events::flush(class, syncpt, args.value);
        if !job.draws.is_empty() {
            crate::prof::submitted(args.value, &job.draws);
        }
        for r in &job.relocs {
            if let Target::Handle(h) = &r.target {
                h.used(syncpt, args.value);
            }
        }
        state.last = Some((syncpt, args.value));
        set_max(syncpt, args.value);
        // TEMPORARY: NVHOOK_SYNC_SUBMIT=1 finishes every job before returning,
        // to tell sync problems from wrong rendering
        static SYNC_SUBMIT: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
        if *SYNC_SUBMIT.get_or_init(|| std::env::var_os("NVHOOK_SYNC_SUBMIT").is_some()) {
            let _ = self.tegra.syncpt_wait(syncpt, args.value, 2000);
        }

        // jobs hold the mappings they use
        state.mappings.retain(|_, (h, m)| {
            h.strong_count() > 0 || {
                let _ = self.tegra.channel_unmap(self.context, *m);
                false
            }
        });
        Ok(0)
    }
}

impl Drop for Channel {
    fn drop(&mut self) {
        // mappings go with the channel
        let _ = self.tegra.channel_close(self.context);
        let _ = self.tegra.syncpoint_free(self.syncpt);
        blob_syncpt_free(self.blob_syncpt);
    }
}

impl Device for Channel {
    fn name(&self) -> &str {
        self.engine.name()
    }

    fn ioctl(&self, request: Opcode, a: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CHANNEL_FLUSH => self.flush(arg(a)?),
            CHANNEL_GET_SYNCPOINTS => self.get_syncpoints(arg(a)?),
            CHANNEL_GET_WAITBASES => {
                arg::<abi::GetParam>(a)?.value = 1 << self.engine.wait_base();
                Ok(0)
            }
            CHANNEL_GET_MODMUTEXES => stub(name, "GET_MODMUTEXES"),
            CHANNEL_SET_NVMAP_FD => self.set_nvmap_fd(arg(a)?),
            CHANNEL_NULL_KICKOFF => stub(name, "NULL_KICKOFF"),
            CHANNEL_SUBMIT_EXT => self.submit_ext(arg(a)?),
            CHANNEL_READ_3D_REG => stub(name, "READ_3D_REG"),
            CHANNEL_GET_CLK_RATE => stub(name, "GET_CLK_RATE"),
            CHANNEL_SET_CLK_RATE => stub(name, "SET_CLK_RATE"),
            // Tegra DRM jobs have their own timeout and no priorities
            // shortcut: accepted and ignored, map them if the channel UAPI
            // ever gets them
            CHANNEL_SET_TIMEOUT | CHANNEL_SET_PRIORITY => Ok(0),
            // shortcut: never, timed out jobs are only in the kernel log
            CHANNEL_GET_TIMEDOUT => {
                arg::<abi::GetParam>(a)?.value = 0;
                Ok(0)
            }
            _ => unknown_ioctl(name, request),
        }
    }

    fn write(&self, buf: &[u8]) -> Result<usize, Errno> {
        let mut state = self.state.lock().unwrap();
        let result = state.submit.as_mut().ok_or(Errno::IO)?.write(buf);
        if result.is_err() {
            events::submit_overflow(self.engine.class());
            state.submit = None;
        }
        result
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reloc_bounds() {
        // glDrawArrays(first = 24) with 16-byte vertices at a ring's start
        assert!(reloc_in_bounds(-384i32 as u32, 0xc000));
        assert!(reloc_in_bounds(0, 0xc000));
        assert!(reloc_in_bounds(0xbffc, 0xc000));
        assert!(!reloc_in_bounds(0xc000, 0xc000));
        assert!(!reloc_in_bounds(0x7fff_ffff, 0xc000));
    }

    /// The values the blobs use, from the C header.
    #[test]
    fn opcodes() {
        assert_eq!(CTRL_SYNCPT_WAITEX, 0xc0104806);
        assert_eq!(CHANNEL_SUBMIT_EXT, 0x40304807);
        assert_eq!(CHANNEL_GET_CLK_RATE, 0x80084809);
    }
}
