// SPDX-License-Identifier: GPL-2.0-only
//! /dev/nvmap: memory handles, as Tegra DRM GEM objects. The ABI is the
//! downstream R16 kernel's, see nvhost-compat/nvmap_abi.h; "unsigned long"
//! fields are u32, the blobs being 32-bit.
//!
//! Handle values are process-wide IDs, so NVMAP_IOC_GET_ID returns the handle
//! itself, like the kernel module. Requested cache attributes are ignored: GEM
//! mappings are write-combined, which needs no cache maintenance.
//!
//! mmap() of /dev/nvmap only reserves address space; NVMAP_IOC_MMAP maps a
//! handle's GEM object over the reservation. The blobs map and unmap a
//! texture's whole handle for each upload, so an unmapped GEM mapping is
//! kept, see [`IdleMaps`].
//!
//! Like the kernel module, it also has NVMAP_IOC_SHARE and FROM_FD, dma-buf
//! export and import, for our libnvwsi.

use std::{
    collections::BTreeMap,
    ffi::c_int,
    os::fd::{BorrowedFd, IntoRawFd, RawFd},
    sync::{
        Arc, Mutex, OnceLock, Weak,
        atomic::{AtomicU32, Ordering},
    },
};

use bytemuck::Pod;
use rustix::{
    io::Errno,
    ioctl::{Opcode, opcode},
    mm::{self, MapFlags, ProtFlags},
    param::page_size,
};

use crate::{
    device::{Device, arg, stub, unknown_ioctl},
    drm::{Gem, Tegra},
    events,
};

mod abi {
    use bytemuck::{Pod, Zeroable};

    pub const HEAP_SYSMEM: u32 = 1 << 31;
    pub const HEAP_IOVMM: u32 = 1 << 30;
    pub const HEAP_CARVEOUT_GENERIC: u32 = 1 << 0;

    pub const PARAM_SIZE: u32 = 1;
    pub const PARAM_ALIGNMENT: u32 = 2;
    pub const PARAM_BASE: u32 = 3;
    pub const PARAM_HEAP: u32 = 4;

    pub const CACHE_OP_WB_INV: i32 = 2;

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct CreateHandle {
        /// key (CLAIM), id (FROM_ID, GET_ID) or size (CREATE)
        pub value: u32,
        pub handle: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct AllocHandle {
        pub handle: u32,
        pub heap_mask: u32,
        pub flags: u32,
        pub align: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct MapCaller {
        pub handle: u32,
        pub offset: u32,
        pub length: u32,
        pub flags: u32,
        pub addr: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct RwHandle {
        pub addr: u32,
        pub handle: u32,
        pub offset: u32,
        pub elem_size: u32,
        pub hmem_stride: u32,
        pub user_stride: u32,
        pub count: u32,
    }

    /// With count == 1, handles is the handle itself and the address is
    /// returned in addr; otherwise both point to arrays.
    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct PinHandle {
        pub handles: u32,
        pub addr: u32,
        pub count: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct HandleParam {
        pub handle: u32,
        pub param: u32,
        pub result: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Pod, Zeroable)]
    pub struct CacheOp {
        pub addr: u32,
        pub handle: u32,
        pub len: u32,
        pub op: i32,
    }
}

const MAGIC: u8 = b'N';
const CREATE: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 0);
const CLAIM: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 1);
const FROM_ID: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 2);
const ALLOC: Opcode = opcode::write::<abi::AllocHandle>(MAGIC, 3);
const FREE: Opcode = opcode::none(MAGIC, 4);
const MMAP: Opcode = opcode::read_write::<abi::MapCaller>(MAGIC, 5);
const WRITE: Opcode = opcode::write::<abi::RwHandle>(MAGIC, 6);
const READ: Opcode = opcode::write::<abi::RwHandle>(MAGIC, 7);
const PARAM: Opcode = opcode::read_write::<abi::HandleParam>(MAGIC, 8);
const PIN_MULT: Opcode = opcode::read_write::<abi::PinHandle>(MAGIC, 10);
const UNPIN_MULT: Opcode = opcode::write::<abi::PinHandle>(MAGIC, 11);
const CACHE: Opcode = opcode::write::<abi::CacheOp>(MAGIC, 12);
const GET_ID: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 13);
/// not in R16: a dma-buf of a handle, out in value
const SHARE: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 14);
/// not in R16: a handle of a dma-buf, in value
const FROM_FD: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 15);

/// Heaps a handle can be reported to come from, in order of preference.
const HEAPS: [u32; 3] = [
    abi::HEAP_CARVEOUT_GENERIC,
    abi::HEAP_IOVMM,
    abi::HEAP_SYSMEM,
];

/// Where fake pin addresses start, see [`Handle::pin_addr`]: past the end of
/// Tegra20's RAM, so they never are real ones.
const PIN_BASE: u32 = 0x4000_0000;

/// A handle's memory.
pub struct Memory {
    /// Taken by [`Drop`], see [`GemCache`].
    gem: std::mem::ManuallyDrop<Gem>,
    heap: u32,
    align: u32,
    /// Our own mapping for NVMAP_IOC_READ and WRITE, made at the first use.
    cpu: OnceLock<Mapping>,
}

impl Memory {
    pub fn gem(&self) -> &Gem {
        &self.gem
    }

    /// A copy of `words` words at `offset`, through our own mapping.
    pub fn words(&self, offset: u32, words: u32) -> Result<Vec<u32>, Errno> {
        let cpu = self.cpu()?;
        let end = (words as usize)
            .checked_mul(4)
            .and_then(|n| n.checked_add(offset as usize));
        if offset % 4 != 0 || end.is_none_or(|e| e > cpu.len) {
            return Err(Errno::INVAL);
        }
        let start = (cpu.addr + offset as usize) as *const u32;
        // SAFETY: within the mapping, checked above, aligned, and any bits
        // are a u32; the blob may still write it, which only races the copy
        Ok(unsafe { std::slice::from_raw_parts(start, words as usize) }.to_vec())
    }

    /// Moves the rows at `offset` from one pitch to a larger one, in place.
    pub fn repitch(&self, offset: u32, from: u32, to: u32, rows: u32) -> Result<(), Errno> {
        let cpu = self.cpu()?;
        let end = (rows as usize)
            .checked_mul(to as usize)
            .and_then(|n| n.checked_add(offset as usize));
        if from > to || end.is_none_or(|e| e > cpu.len) {
            return Err(Errno::INVAL);
        }
        let base = cpu.addr + offset as usize;
        // the last first: a row moves up, onto the old rows after it
        for y in (1..rows as usize).rev() {
            // SAFETY: both rows within the mapping, checked above; the
            // engine is done with it, the blob doesn't read it
            unsafe {
                std::ptr::copy(
                    (base + y * from as usize) as *const u8,
                    (base + y * to as usize) as *mut u8,
                    from as usize,
                )
            };
        }
        Ok(())
    }

    fn cpu(&self) -> Result<&Mapping, Errno> {
        self.cpu.get_or_try_init(|| Mapping::new(&self.gem))
    }
}

impl Drop for Memory {
    fn drop(&mut self) {
        // SAFETY: taken once, here, and not used after
        let gem = unsafe { std::mem::ManuallyDrop::take(&mut self.gem) };
        // they'd keep the memory allocated
        IdleMaps::forget_gem(gem.handle());
        GemCache::put(gem, std::mem::take(&mut self.cpu));
    }
}

/// Freed GEM objects of ours, to reuse for allocations of the same size:
/// creating one is a CMA allocation, which costs about as much as a frame's
/// worth of CPU when the blobs churn small buffers (vertices, indices).
/// One is reused only once the jobs queued before it was freed are done, and
/// cleared first, as a new one would be.
struct GemCache;

/// What the cache holds at most.
const GEM_CACHE_BYTES: usize = 8 << 20;
const GEM_CACHE_MAX_SIZE: usize = 1 << 20;

struct Cached {
    gem: Gem,
    cpu: OnceLock<Mapping>,
    /// The syncpoint values the jobs queued before it was freed end at.
    queued: Vec<(u32, u32)>,
}

static GEM_CACHE: Mutex<Vec<Cached>> = Mutex::new(Vec::new());

impl GemCache {
    fn put(gem: Gem, cpu: OnceLock<Mapping>) {
        if !gem.is_private() || gem.size() > GEM_CACHE_MAX_SIZE || blob_mapped(gem.handle()) {
            return;
        }
        let queued = crate::nvhost::queued();
        let mut cache = GEM_CACHE.lock().unwrap();
        cache.push(Cached { gem, cpu, queued });
        // the oldest go first
        let mut total: usize = cache.iter().map(|c| c.gem.size()).sum();
        while total > GEM_CACHE_BYTES {
            total -= cache.remove(0).gem.size();
        }
    }

    /// A free one of the size whose jobs are done, cleared.
    fn take(size: usize) -> Option<(Gem, OnceLock<Mapping>)> {
        let tegra = Tegra::get().ok()?;
        let mut cache = GEM_CACHE.lock().unwrap();
        let i = cache.iter().position(|c| {
            c.gem.size() == size
                && c.queued.iter().all(|&(id, value)| {
                    // wrapping: reached once less than half the range ahead
                    tegra
                        .syncpt_read(id)
                        .is_ok_and(|now| now.wrapping_sub(value) as i32 >= 0)
                })
        })?;
        let c = cache.remove(i);
        drop(cache);
        let mapping = c.cpu.get_or_try_init(|| Mapping::new(&c.gem)).ok()?;
        // SAFETY: our mapping of the whole object, no job uses it anymore
        unsafe { std::ptr::write_bytes(mapping.addr as *mut u8, 0, mapping.len) };
        Some((c.gem, c.cpu))
    }
}

/// A mapping of ours, unmapped on drop.
struct Mapping {
    addr: usize,
    len: usize,
}

impl Mapping {
    /// Of a whole GEM object, read and write.
    fn new(gem: &Gem) -> Result<Self, Errno> {
        // SAFETY: a new mapping, nothing else is at its address
        let addr = unsafe {
            mm::mmap(
                std::ptr::null_mut(),
                gem.size(),
                ProtFlags::READ | ProtFlags::WRITE,
                MapFlags::SHARED,
                gem.tegra(),
                gem.mmap_offset()?,
            )
        }?;
        Ok(Self {
            addr: addr as usize,
            len: gem.size(),
        })
    }
}

impl Drop for Mapping {
    fn drop(&mut self) {
        // SAFETY: nothing refers to it anymore
        let _ = unsafe { mm::munmap(self.addr as *mut _, self.len) };
    }
}

/// What we know of a texture's layout.
#[derive(PartialEq)]
enum Layout {
    /// Rendered at this pitch, not a power of two.
    Tight(u32),
    /// Sampled as mipmapped, every level a power of two wide, the base level
    /// this many pixels.
    Mipmapped(u32),
}

/// Whether a render target of this pitch in bytes can be the base level of
/// a mip chain this many pixels wide (a power of two): its width rounds up
/// to the chain's. The blob reuses memory for other textures and render
/// targets, which nvhook doesn't see, so a layout it remembers can be
/// another texture's: one that doesn't fit is stale.
// shortcut: a stale one that happens to fit is still taken for the same
// texture
pub fn fits_mip_chain(pitch: u32, width: u32) -> bool {
    let to = pitch.next_power_of_two();
    if width == 0 || !to.is_multiple_of(width) {
        return false;
    }
    let bpp = to / width;
    bpp.is_power_of_two() && bpp <= 16 && pitch.is_multiple_of(bpp) && pitch / bpp > width / 2
}

pub struct Handle {
    id: u32,
    /// As requested by CREATE.
    size: u32,
    memory: OnceLock<Memory>,
    pin_addr: OnceLock<u32>,
    /// The context and mapping [`Handle::real_addr`] got the address from.
    addr_mapping: OnceLock<(u32, u32)>,
    /// The layouts of the textures at offsets in it, see stream.rs.
    layouts: Mutex<BTreeMap<u32, Layout>>,
    /// The ends of the last jobs that used it, by syncpoint.
    busy: Mutex<BTreeMap<u32, u32>>,
}

impl Handle {
    pub fn id(&self) -> u32 {
        self.id
    }

    pub fn memory(&self) -> Option<&Memory> {
        self.memory.get()
    }

    /// A job that uses it ends when the syncpoint reaches the value.
    pub fn used(&self, syncpt: u32, value: u32) {
        self.busy.lock().unwrap().insert(syncpt, value);
    }

    /// Waits for the jobs that used it. The 3D blob reads back what it
    /// rendered, through a mapping it makes after the job, without waiting
    /// for the job when the syncpoint has passed the increments before the
    /// draw; downstream must have waited somewhere we don't see.
    // shortcut: waits at mappings and reads only; writes to memory in use
    // are the blob's to order, as for its vertex rings
    fn wait_idle(&self) {
        let busy = std::mem::take(&mut *self.busy.lock().unwrap());
        let Ok(tegra) = Tegra::get() else {
            return;
        };
        for (syncpt, value) in busy {
            let _ = tegra.syncpt_wait(syncpt, value, 2000);
        }
    }

    /// Up to n words of the memory at an offset, through our mapping.
    pub fn words(&self, offset: u32, n: usize) -> Vec<u32> {
        let Some(m) = self.cpu_map() else {
            return Vec::new();
        };
        let n = n.min((m.len.saturating_sub(offset as usize)) / 4);
        // SAFETY: within the mapping
        (0..n)
            .map(|i| unsafe {
                ((m.addr + offset as usize) as *const u32)
                    .add(i)
                    .read_volatile()
            })
            .collect()
    }

    fn cpu_map(&self) -> Option<&Mapping> {
        self.memory()?.cpu().ok()
    }

    /// Marks the texture at the offset as mipmapped, with a base level this
    /// many pixels wide. Returns the pitch it was rendered at before, if
    /// that wasn't a power of two.
    pub fn mark_mipmapped(&self, offset: u32, width: u32) -> Option<u32> {
        match self
            .layouts
            .lock()
            .unwrap()
            .insert(offset, Layout::Mipmapped(width))
        {
            Some(Layout::Tight(pitch)) => Some(pitch),
            _ => None,
        }
    }

    /// The base level's width of the mipmapped texture at the offset.
    pub fn mip_width(&self, offset: u32) -> Option<u32> {
        match self.layouts.lock().unwrap().get(&offset) {
            Some(Layout::Mipmapped(width)) => Some(*width),
            _ => None,
        }
    }

    /// A render target at the offset with that pitch. Unless it fits the
    /// mipmapped texture there, that one is gone: returns its width then.
    pub fn rendered(&self, offset: u32, pitch: u32) -> Option<u32> {
        let mut layouts = self.layouts.lock().unwrap();
        let stale = match layouts.get(&offset) {
            Some(Layout::Mipmapped(width)) if fits_mip_chain(pitch, *width) => return None,
            Some(Layout::Mipmapped(width)) => Some(*width),
            _ => None,
        };
        if pitch.is_power_of_two() {
            layouts.remove(&offset);
        } else {
            layouts.insert(offset, Layout::Tight(pitch));
        }
        stale
    }

    fn alloc_size(&self) -> usize {
        (self.size as usize).next_multiple_of(page_size())
    }

    /// What PIN_MULT and PARAM_BASE return. The real addresses are filled
    /// in by host1x through the relocations of submits, so the blobs get
    /// made-up unique ones, which the stream translator turns back into
    /// relocations through [`pinned`] where the blobs write them unrelocated.
    fn pin_addr(self: &Arc<Self>) -> u32 {
        static NEXT: AtomicU32 = AtomicU32::new(PIN_BASE);
        *self.pin_addr.get_or_init(|| {
            let size = self.alloc_size() as u32;
            let addr = self
                .real_addr(size)
                .unwrap_or_else(|| NEXT.fetch_add(size, Ordering::Relaxed));
            PINS.lock()
                .unwrap()
                .insert(addr, (size, Arc::downgrade(self)));
            addr
        })
    }
}

impl Handle {
    /// HORRIBLE WORKAROUND, to be deleted with the blobs: the memory's real
    /// address for the engines, from a mapping kept for it in a channel of
    /// our own, if the kernel tells it (external/linux's gnome-perf branch
    /// only) and it fits below the made-up ones.
    ///
    /// The 3D blob writes pin addresses into memory too: in command lists
    /// that gr3d's fragment sequencer fetches as it shades, nested in the
    /// ones stream.rs inlines, see [`GR3D_PSEQ_CMD`](crate::stream). Nothing
    /// relocates those, so with made-up addresses gr3d fetched past the end
    /// of RAM (tegra-mc fdcdrd EMEM decode errors) and drew without those
    /// constants and programs. With real ones the blob's memory is right as
    /// it is, and relocations of them through [`pinned`] give the same
    /// address. Without an IOMMU (Tegra20) it's a physical address, the same
    /// for every engine; the kernel's firewall doesn't isolate jobs there
    /// either, so this tells a process nothing it couldn't reach.
    fn real_addr(&self, size: u32) -> Option<u32> {
        static CONTEXT: OnceLock<Option<u32>> = OnceLock::new();
        const CLASS_GR2D: u32 = 0x51;
        let tegra = Tegra::get().ok()?;
        let context = (*CONTEXT.get_or_init(|| tegra.channel_open(CLASS_GR2D).ok().map(|c| c.0)))?;
        let gem = self.memory()?.gem().handle();
        let (mapping, iova) = tegra.channel_map_iova(context, gem).ok()?;
        match u32::try_from(iova) {
            Ok(addr) if addr != 0 && addr.checked_add(size).is_some_and(|end| end <= PIN_BASE) => {
                let _ = self.addr_mapping.set((context, mapping));
                Some(addr)
            }
            _ => {
                let _ = tegra.channel_unmap(context, mapping);
                None
            }
        }
    }
}

/// Handles by made-up pin address, and their sizes.
static PINS: Mutex<BTreeMap<u32, (u32, Weak<Handle>)>> = Mutex::new(BTreeMap::new());

/// The handle a made-up pin address is in, and the offset in it.
pub fn pinned(addr: u32) -> Option<(Arc<Handle>, u32)> {
    let pins = PINS.lock().unwrap();
    let (&start, (size, handle)) = pins.range(..=addr).next_back()?;
    (addr - start < *size).then(|| handle.upgrade().map(|h| (h, addr - start)))?
}

/// Every handle by ID, for FROM_ID and submits; clients hold the references.
static HANDLES: Mutex<BTreeMap<u32, Weak<Handle>>> = Mutex::new(BTreeMap::new());

/// A handle by ID, whoever owns it.
pub fn handle(id: u32) -> Option<Arc<Handle>> {
    HANDLES.lock().unwrap().get(&id).and_then(Weak::upgrade)
}

impl Drop for Handle {
    fn drop(&mut self) {
        // IDs and pin addresses aren't reused
        HANDLES.lock().unwrap().remove(&self.id);
        if let Some(addr) = self.pin_addr.get() {
            // a real address may be another handle's by now, of the same
            // memory, reused
            let mut pins = PINS.lock().unwrap();
            if pins
                .get(addr)
                .is_some_and(|(_, h)| std::ptr::eq(h.as_ptr(), self))
            {
                pins.remove(addr);
            }
        }
        if let Some(&(context, mapping)) = self.addr_mapping.get()
            && let Ok(tegra) = Tegra::get()
        {
            let _ = tegra.channel_unmap(context, mapping);
        }
    }
}

/// Address space reserved by mmap() of /dev/nvmap, by address: its length
/// and protection, for the handle NVMAP_IOC_MMAP maps there, and what is
/// mapped there already, if the reservation is a kept mapping.
static RESERVATIONS: Mutex<BTreeMap<usize, Reservation>> = Mutex::new(BTreeMap::new());

#[derive(Clone, Copy)]
struct Reservation {
    len: usize,
    prot: ProtFlags,
    mapped: Option<GemMap>,
}

/// A GEM object mapped at an address of the blobs': its handle and the
/// offset of the mapping in the DRM file.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
struct GemMap {
    gem: u32,
    offset: u64,
}

/// Forgets the reservations and mappings within an unmapped range.
pub fn munmapped(addr: usize, len: usize) {
    let outside = |&a: &usize| a < addr || a >= addr.saturating_add(len);
    RESERVATIONS.lock().unwrap().retain(|a, _| outside(a));
    BLOB_MAPS.lock().unwrap().retain(|a, _| outside(a));
    IDLE_MAPS.lock().unwrap().retain(|m| outside(&m.addr));
}

/// The blobs' mappings of GEM objects, by address. One still mapped isn't
/// reused, see [`GemCache`].
static BLOB_MAPS: Mutex<BTreeMap<usize, BlobMap>> = Mutex::new(BTreeMap::new());

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
struct BlobMap {
    map: GemMap,
    len: usize,
    prot: ProtFlags,
}

fn blob_mapped(gem: u32) -> bool {
    BLOB_MAPS.lock().unwrap().values().any(|m| m.map.gem == gem)
}

/// GEM mappings the blobs unmapped, kept for their next map of the same
/// handle: they map and unmap a texture's whole handle for each upload, and
/// a GEM mmap sets up all its page table entries at once, which munmap tears
/// down again. 325 of 2.7 MB took 120 ms when Plasma's launcher opened.
///
/// An mmap() of /dev/nvmap that reserves the same length and protection gets
/// the most recently kept one. If the blob then maps the same handle and
/// offset there, nothing is left to do; otherwise the handle it asks for is
/// mapped over it, as over any reservation. Kept mappings are unmapped when
/// their handle's memory is freed, and the least recently kept ones beyond
/// [`IDLE_MAPS_BYTES`].
struct IdleMaps;

/// At most this much address space is kept mapped, 32-bit as it is.
const IDLE_MAPS_BYTES: usize = 32 << 20;

#[derive(Clone, Copy, Debug)]
struct Idle {
    addr: usize,
    blob: BlobMap,
}

/// Least recently kept first.
static IDLE_MAPS: Mutex<Vec<Idle>> = Mutex::new(Vec::new());

impl IdleMaps {
    /// Keeps the blob's GEM mapping at `addr` instead of unmapping it, if
    /// it is exactly one.
    fn keep(addr: usize, len: usize) -> bool {
        let blob = {
            let mut maps = BLOB_MAPS.lock().unwrap();
            match maps.get(&addr) {
                Some(m) if m.len == len => maps.remove(&addr).unwrap(),
                _ => return false,
            }
        };
        RESERVATIONS.lock().unwrap().remove(&addr);
        let evicted = {
            let mut idle = IDLE_MAPS.lock().unwrap();
            idle.push(Idle { addr, blob });
            let mut total: usize = idle.iter().map(|m| m.blob.len).sum();
            let mut n = 0;
            while total > IDLE_MAPS_BYTES {
                total -= idle[n].blob.len;
                n += 1;
            }
            idle.drain(..n).collect::<Vec<_>>()
        };
        evicted.iter().for_each(Self::unmap);
        true
    }

    /// The most recently kept mapping of `len` bytes with `prot`, taken.
    fn take(len: usize, prot: ProtFlags) -> Option<Idle> {
        let mut idle = IDLE_MAPS.lock().unwrap();
        let i = idle
            .iter()
            .rposition(|m| m.blob.len == len && m.blob.prot == prot)?;
        Some(idle.remove(i))
    }

    /// Unmaps the kept mappings of a GEM object.
    fn forget_gem(gem: u32) {
        let gone: Vec<Idle> = {
            let mut idle = IDLE_MAPS.lock().unwrap();
            let (gone, kept) = idle.drain(..).partition(|m| m.blob.map.gem == gem);
            *idle = kept;
            gone
        };
        gone.iter().for_each(Self::unmap);
    }

    fn unmap(m: &Idle) {
        // SAFETY: ours: the blob unmapped it, and nothing else knows it
        let _ = unsafe { mm::munmap(m.addr as *mut _, m.blob.len) };
    }
}

/// Instead of munmap(): whether the range was a GEM mapping of the blobs',
/// which is kept for their next mmap() of /dev/nvmap.
pub fn keep_mapping(addr: usize, len: usize) -> bool {
    IdleMaps::keep(addr, len)
}

/// A handle without memory, for tests of the translation.
#[cfg(test)]
pub fn test_handle(size: u32) -> Arc<Handle> {
    let n = Nvmap::default();
    let id = n.new_handle(size, None);
    n.get(id).unwrap()
}

/// Makes the made-up pin addresses from `start` on, `size` bytes, point into
/// a handle, for tests of the translation.
#[cfg(test)]
pub fn test_pin(start: u32, size: u32, h: &Arc<Handle>) {
    PINS.lock()
        .unwrap()
        .insert(start, (size, Arc::downgrade(h)));
}

/// One per open file: its references to handles, counting duplicates.
#[derive(Default)]
pub struct Nvmap {
    refs: Mutex<BTreeMap<u32, (Arc<Handle>, u32)>>,
}

impl Nvmap {
    fn get(&self, id: u32) -> Option<Arc<Handle>> {
        self.refs.lock().unwrap().get(&id).map(|(h, _)| h.clone())
    }

    fn add_ref(&self, h: Arc<Handle>) {
        self.refs.lock().unwrap().entry(h.id).or_insert((h, 0)).1 += 1;
    }

    /// A new handle, with its memory if any, referenced by this client.
    fn new_handle(&self, size: u32, memory: Option<Memory>) -> u32 {
        static NEXT_ID: AtomicU32 = AtomicU32::new(1);
        let h = Arc::new(Handle {
            id: NEXT_ID.fetch_add(1, Ordering::Relaxed),
            size,
            memory: memory.map(OnceLock::from).unwrap_or_default(),
            pin_addr: OnceLock::new(),
            addr_mapping: OnceLock::new(),
            layouts: Mutex::default(),
            busy: Mutex::default(),
        });
        HANDLES.lock().unwrap().insert(h.id, Arc::downgrade(&h));
        let id = h.id;
        self.add_ref(h);
        id
    }

    fn create(&self, op: &mut abi::CreateHandle) -> Result<c_int, Errno> {
        if op.value == 0 {
            return Err(Errno::INVAL);
        }
        op.handle = self.new_handle(op.value, None);
        Ok(0)
    }

    fn share(&self, op: &mut abi::CreateHandle) -> Result<c_int, Errno> {
        let h = self.get(op.handle).ok_or(Errno::PERM)?;
        let mem = h.memory().ok_or(Errno::INVAL)?;
        let fd = mem.gem.export()?;
        op.value = fd.into_raw_fd() as u32;
        Ok(0)
    }

    /// Our own dma-bufs give the handle they were exported from.
    fn import_fd(&self, op: &mut abi::CreateHandle) -> Result<c_int, Errno> {
        // SAFETY: the caller's fd, for the duration of the call
        let fd = unsafe { BorrowedFd::borrow_raw(op.value as RawFd) };
        let tegra = Tegra::get()?;
        let gem = tegra.prime_import(fd)?;
        let existing = HANDLES
            .lock()
            .unwrap()
            .values()
            .filter_map(Weak::upgrade)
            .find(|h| h.memory().is_some_and(|m| m.gem.handle() == gem));
        if let Some(h) = existing {
            op.handle = h.id;
            self.add_ref(h);
            return Ok(0);
        }
        let size = rustix::fs::seek(fd, rustix::fs::SeekFrom::End(0))? as usize;
        let memory = Memory {
            gem: std::mem::ManuallyDrop::new(Gem::from_handle(tegra, gem, size)?),
            heap: abi::HEAP_IOVMM,
            align: page_size() as u32,
            cpu: OnceLock::new(),
        };
        op.handle = self.new_handle(u32::try_from(size).map_err(|_| Errno::INVAL)?, Some(memory));
        Ok(0)
    }

    fn dup_id(&self, op: &mut abi::CreateHandle) -> Result<c_int, Errno> {
        let h = handle(op.value).ok_or(Errno::PERM)?;
        if h.memory().is_none() {
            return Err(Errno::INVAL);
        }
        op.handle = h.id;
        self.add_ref(h);
        Ok(0)
    }

    fn get_id(&self, op: &mut abi::CreateHandle) -> Result<c_int, Errno> {
        op.value = self.get(op.handle).ok_or(Errno::PERM)?.id;
        Ok(0)
    }

    fn free(&self, id: u32) -> Result<c_int, Errno> {
        let mut refs = self.refs.lock().unwrap();
        if let Some((_, dupes)) = refs.get_mut(&id) {
            *dupes -= 1;
            if *dupes == 0 {
                refs.remove(&id);
            }
        }
        Ok(0)
    }

    fn alloc(&self, op: &abi::AllocHandle) -> Result<c_int, Errno> {
        if op.heap_mask == 0 || !(op.align == 0 || op.align.is_power_of_two()) {
            return Err(Errno::INVAL);
        }
        // the IRAM and VPR carveouts aren't provided
        let heap = HEAPS
            .iter()
            .map(|&h| op.heap_mask & h)
            .find(|&h| h != 0)
            .ok_or(Errno::NOMEM)?;
        let h = self.get(op.handle).ok_or(Errno::INVAL)?;
        h.memory.get_or_try_init(|| {
            let (gem, cpu) = match GemCache::take(h.alloc_size()) {
                Some(cached) => cached,
                None => (Tegra::get()?.gem_create(h.alloc_size())?, OnceLock::new()),
            };
            events::nvmap_alloc(h.id, h.size, gem.handle());
            // CMA aligns to the allocation's order, which covers sane alignments
            Ok::<_, Errno>(Memory {
                gem: std::mem::ManuallyDrop::new(gem),
                heap,
                align: op.align.max(page_size() as u32),
                cpu,
            })
        })?;
        Ok(0)
    }

    fn mmap_handle(&self, op: &abi::MapCaller) -> Result<c_int, Errno> {
        let h = self.get(op.handle).ok_or(Errno::PERM)?;
        // L4T rejects unallocated handles first
        let mem = h.memory().ok_or(Errno::FAULT)?;
        h.wait_idle();
        let (offset, length) = (op.offset as usize, op.length as usize);
        if offset % page_size() != 0 {
            return Err(Errno::FAULT);
        }
        if offset > mem.gem.size() || length > mem.gem.size() - offset {
            return Err(Errno::ADDRNOTAVAIL);
        }
        let addr = op.addr as usize;
        let res = match RESERVATIONS.lock().unwrap().get(&addr) {
            Some(&r) if r.len == length => r,
            _ => return Err(Errno::PERM),
        };
        let map = GemMap {
            gem: mem.gem.handle(),
            offset: mem.gem.mmap_offset()? + offset as u64,
        };
        // a kept mapping of the same may already be there
        if res.mapped != Some(map) {
            // SAFETY: replaces the blob's reservation, which only it uses
            unsafe {
                mm::mmap(
                    addr as *mut _,
                    length,
                    res.prot,
                    MapFlags::SHARED | MapFlags::FIXED,
                    mem.gem.tegra(),
                    map.offset,
                )
            }?;
            if let Some(r) = RESERVATIONS.lock().unwrap().get_mut(&addr) {
                r.mapped = Some(map);
            }
        }
        events::nvmap_mmap(h.id, length as u32, (res.mapped == Some(map)) as u32);
        BLOB_MAPS.lock().unwrap().insert(
            addr,
            BlobMap {
                map,
                len: length,
                prot: res.prot,
            },
        );
        Ok(0)
    }

    fn rw(&self, is_read: bool, op: &mut abi::RwHandle) -> Result<c_int, Errno> {
        if op.handle == 0 || op.addr == 0 || op.count == 0 || op.elem_size == 0 {
            return Err(Errno::INVAL);
        }
        let (elem, count) = (op.elem_size as usize, op.count as usize);
        // the last element must end within the handle
        let end = (op.hmem_stride as usize)
            .checked_mul(count - 1)
            .and_then(|e| e.checked_add(op.offset as usize))
            .and_then(|e| e.checked_add(elem))
            .ok_or(Errno::INVAL)?;
        let h = self.get(op.handle).ok_or(Errno::PERM)?;
        let mem = h.memory().ok_or(Errno::INVAL)?;
        if is_read {
            h.wait_idle();
        }
        if end > mem.gem.size() {
            return Err(Errno::INVAL);
        }
        let cpu = mem.cpu()?;
        for i in 0..count {
            let hmem = (cpu.addr + op.offset as usize + i * op.hmem_stride as usize) as *mut u8;
            let user = (op.addr as usize + i * op.user_stride as usize) as *mut u8;
            let (src, dst) = if is_read { (hmem, user) } else { (user, hmem) };
            // SAFETY: within the handle, checked above, and the blob's
            // buffer, which it sized for these strides
            unsafe { std::ptr::copy(src, dst, elem) };
        }
        op.count = (elem * count) as u32;
        Ok(0)
    }

    fn param(&self, op: &mut abi::HandleParam) -> Result<c_int, Errno> {
        let h = self.get(op.handle).ok_or(Errno::INVAL)?;
        let mem = h.memory();
        op.result = match op.param {
            abi::PARAM_SIZE => h.size,
            abi::PARAM_ALIGNMENT => mem.map_or(0, |m| m.align),
            // the 3D blob has the gr3d fragment sequencer fetch long
            // programs from memory at it, see stream.rs
            abi::PARAM_BASE => mem.map_or(u32::MAX, |_| h.pin_addr()),
            abi::PARAM_HEAP => mem.map_or(0, |m| m.heap),
            _ => return Err(Errno::INVAL),
        };
        Ok(0)
    }

    fn pin(&self, is_pin: bool, op: &mut abi::PinHandle) -> Result<c_int, Errno> {
        // memory never moves and the addresses are made up: pinning is a lookup
        let pin = |id: u32| -> Result<u32, Errno> {
            let h = self.get(id).ok_or(Errno::PERM)?;
            h.memory().ok_or(Errno::INVAL)?;
            Ok(h.pin_addr())
        };
        match op.count {
            0 => Err(Errno::INVAL),
            _ if !is_pin => Ok(0),
            1 => {
                op.addr = pin(op.handles)?;
                Ok(0)
            }
            n => {
                let ids = user_slice::<u32>(op.handles, n)?;
                let addrs = ids
                    .iter()
                    .map(|&id| pin(id))
                    .collect::<Result<Vec<_>, _>>()?;
                if op.addr != 0 {
                    user_slice::<u32>(op.addr, n)?.copy_from_slice(&addrs);
                }
                Ok(0)
            }
        }
    }

    fn cache(&self, op: &abi::CacheOp) -> Result<c_int, Errno> {
        if op.handle == 0 || op.addr == 0 || !(0..=abi::CACHE_OP_WB_INV).contains(&op.op) {
            return Err(Errno::INVAL);
        }
        self.get(op.handle).ok_or(Errno::FAULT)?;
        Ok(0)
    }
}

/// An array the blob passed by address.
fn user_slice<'a, T: Pod>(addr: u32, len: u32) -> Result<&'a mut [T], Errno> {
    let ptr = addr as usize as *mut T;
    if ptr.is_null() || !ptr.is_aligned() {
        return Err(Errno::FAULT);
    }
    // SAFETY: the blob passes arrays of the length it gives
    Ok(unsafe { std::slice::from_raw_parts_mut(ptr, len as usize) })
}

impl Device for Nvmap {
    fn name(&self) -> &str {
        "nvmap"
    }

    fn is_nvmap(&self) -> bool {
        true
    }

    fn ioctl(&self, request: Opcode, a: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CREATE => self.create(arg(a)?),
            CLAIM => stub(name, "CLAIM"),
            FROM_ID => self.dup_id(arg(a)?),
            ALLOC => self.alloc(arg(a)?),
            FREE => self.free(a as u32),
            MMAP => self.mmap_handle(arg(a)?),
            WRITE => self.rw(false, arg(a)?),
            READ => self.rw(true, arg(a)?),
            PARAM => self.param(arg(a)?),
            PIN_MULT => self.pin(true, arg(a)?),
            UNPIN_MULT => self.pin(false, arg(a)?),
            CACHE => self.cache(arg(a)?),
            GET_ID => self.get_id(arg(a)?),
            SHARE => self.share(arg(a)?),
            FROM_FD => self.import_fd(arg(a)?),
            _ => unknown_ioctl(name, request),
        }
    }

    /// Reserves address space for NVMAP_IOC_MMAP.
    fn mmap(
        &self,
        addr: usize,
        len: usize,
        prot: c_int,
        flags: c_int,
        offset: i64,
    ) -> Result<usize, Errno> {
        // the handle is mapped from the start of the reservation, and private
        // mappings would copy on write
        if offset != 0 || flags & libc::MAP_SHARED == 0 {
            return Err(Errno::INVAL);
        }
        let prot = ProtFlags::from_bits_retain(prot as u32);
        // a kept mapping, unless the blob wants an address of its own
        if addr == 0
            && flags & libc::MAP_FIXED == 0
            && let Some(m) = IdleMaps::take(len, prot)
        {
            let res = Reservation {
                len,
                prot,
                mapped: Some(m.blob.map),
            };
            RESERVATIONS.lock().unwrap().insert(m.addr, res);
            return Ok(m.addr);
        }
        // SAFETY: a new mapping, MAP_FIXED isn't passed on
        let addr = unsafe {
            mm::mmap_anonymous(
                addr as *mut _,
                len,
                ProtFlags::empty(),
                MapFlags::PRIVATE | MapFlags::NORESERVE,
            )
        }? as usize;
        let res = Reservation {
            len,
            prot,
            mapped: None,
        };
        RESERVATIONS.lock().unwrap().insert(addr, res);
        Ok(addr)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn idle_maps() {
        const LEN: usize = 16 << 20;
        let prot = ProtFlags::READ;
        let mapped = |addr: usize| {
            // SAFETY: only asks whether the range is mapped
            unsafe { libc::msync(addr as *mut _, 4096, libc::MS_ASYNC) == 0 }
        };
        let addrs: Vec<usize> = (0..3u32)
            .map(|i| {
                // SAFETY: a new mapping
                let addr = unsafe {
                    mm::mmap_anonymous(
                        std::ptr::null_mut(),
                        LEN,
                        prot,
                        MapFlags::PRIVATE | MapFlags::NORESERVE,
                    )
                }
                .unwrap() as usize;
                let map = GemMap {
                    gem: 9001 + i,
                    offset: 0,
                };
                BLOB_MAPS.lock().unwrap().insert(
                    addr,
                    BlobMap {
                        map,
                        len: LEN,
                        prot,
                    },
                );
                addr
            })
            .collect();
        // only an exact unmap of one is kept
        assert!(!keep_mapping(addrs[0], LEN / 2));
        assert!(keep_mapping(addrs[0], LEN));
        assert!(keep_mapping(addrs[1], LEN));
        assert!(!blob_mapped(9001));
        // beyond 32 MB the least recently kept goes
        assert!(keep_mapping(addrs[2], LEN));
        assert!(!mapped(addrs[0]));
        assert!(mapped(addrs[1]) && mapped(addrs[2]));
        // the most recently kept first, of the right length and protection
        assert!(IdleMaps::take(LEN, ProtFlags::READ | ProtFlags::WRITE).is_none());
        let m = IdleMaps::take(LEN, prot).unwrap();
        assert_eq!((m.addr, m.blob.map.gem), (addrs[2], 9003));
        // freeing a handle's memory unmaps its kept mappings
        IdleMaps::forget_gem(9002);
        assert!(!mapped(addrs[1]));
        assert!(IdleMaps::take(LEN, prot).is_none());
        // SAFETY: taken back above
        unsafe { mm::munmap(m.addr as *mut _, LEN) }.unwrap();
    }

    /// The values the blobs use, from the C header.
    #[test]
    fn opcodes() {
        assert_eq!(CREATE, 0xc0084e00);
        assert_eq!(ALLOC, 0x40104e03);
        assert_eq!(FREE, 0x4e04);
        assert_eq!(MMAP, 0xc0144e05);
        assert_eq!(GET_ID, 0xc0084e0d);
    }

    #[test]
    fn mip_chain_fit() {
        // a 300 pixel RGBA layer, mipmapped 512 wide
        assert!(fits_mip_chain(1200, 512));
        // already a power of two
        assert!(fits_mip_chain(2048, 512));
        // a 1280 pixel RGBA render target, then a 64 pixel glyph texture
        assert!(!fits_mip_chain(5120, 64));
        // a render target narrower than half the chain
        assert!(!fits_mip_chain(100, 512));
        assert!(!fits_mip_chain(0, 512));
        assert!(!fits_mip_chain(1200, 0));
    }
}
