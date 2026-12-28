// SPDX-License-Identifier: GPL-2.0-only
//! Installs the hooks: finds the NVIDIA libraries in the process and points
//! their GOT slots at our functions. Runs from the constructor: core and libc
//! only, no std.
//!
//! libnvrm and libnvrm_graphics open /dev/nvmap and /dev/nvhost-ctrl from
//! their constructors, which glibc may well run before ours: nothing orders
//! them, we're only a dependency of the EGL proxy. Their constructors then
//! just fail, and once hooked they are run again, see [`rerun_constructors`].

use core::{
    ffi::{CStr, c_char, c_int, c_void},
    mem::size_of,
    ops::Range,
    slice,
    sync::atomic::{AtomicBool, AtomicUsize, Ordering},
};

use ctor::ctor;
use goblin::{
    elf::{
        dynamic::{
            DT_INIT_ARRAY, DT_INIT_ARRAYSZ, DT_JMPREL, DT_PLTRELSZ, DT_REL, DT_RELSZ, DT_STRTAB,
            DT_SYMTAB,
        },
        reloc::{R_ARM_GLOB_DAT, R_ARM_JUMP_SLOT},
    },
    elf32::{
        reloc::{Rel, r_sym, r_type},
        sym::Sym,
    },
};

use crate::{
    dl::{self, PhdrInfo},
    events, hooks,
};

#[derive(Clone, Copy, PartialEq)]
enum Library {
    /// libnvrm.so
    Nvrm,
    /// libnvrm_graphics.so
    NvrmGraphics,
    /// libnvos.so
    Nvos,
}

impl Library {
    fn recognize(name: &[u8]) -> Option<Self> {
        let name = name.rsplit(|&c| c == b'/').next().unwrap_or(name);
        if name.starts_with(b"libnvrm.so") {
            Some(Self::Nvrm)
        } else if name.starts_with(b"libnvrm_graphics.so") {
            Some(Self::NvrmGraphics)
        } else if name.starts_with(b"libnvos.so") {
            Some(Self::Nvos)
        } else {
            None
        }
    }
}

/// Set by the hooks once libnvrm's constructor opened /dev/nvmap through them.
pub static NVRM_OPENED: AtomicBool = AtomicBool::new(false);
/// Set by the hooks once libnvrm_graphics's opened /dev/nvhost-ctrl.
pub static NVRM_GRAPHICS_OPENED: AtomicBool = AtomicBool::new(false);

/// A library the blobs load themselves may bring in libnvrm.
unsafe extern "C" fn hooked_dlopen(path: *const c_char, flags: c_int) -> *mut c_void {
    // libc's dlopen(), not one preloaded: apitrace's egltrace.so hands its
    // own handle to dlopen("libGLESv2.so.2") from anyone but libEGL, and
    // the blob's libEGL loads it through us
    type Dlopen = unsafe extern "C" fn(*const c_char, c_int) -> *mut c_void;
    static LIBC_DLOPEN: AtomicUsize = AtomicUsize::new(0);
    let mut next = LIBC_DLOPEN.load(Ordering::Relaxed);
    if next == 0 {
        // by version: a wrapper's is unversioned
        for version in [c"GLIBC_2.34", c"GLIBC_2.4"] {
            next = unsafe {
                libc::dlvsym(libc::RTLD_DEFAULT, c"dlopen".as_ptr(), version.as_ptr())
            } as usize;
            if next != 0 {
                break;
            }
        }
        if next == 0 {
            next = libc::dlopen as *const () as usize;
        }
        LIBC_DLOPEN.store(next, Ordering::Relaxed);
    }
    // SAFETY: dlopen's own type
    let dlopen = unsafe { core::mem::transmute::<usize, Dlopen>(next) };
    let h = unsafe { dlopen(path, flags) };
    install(true);
    h
}

/// Our replacement for an import of `library`. The fd calls of libnvrm and
/// libnvrm_graphics are emulated by [`hooks`], which only runs once they're
/// called, so taking their addresses here doesn't involve std.
fn hook_for(library: &Library, name: &[u8]) -> Option<usize> {
    let hook: *const () = match (library, name) {
        (Library::Nvos, b"dlopen") => hooked_dlopen as _,
        // NvOsFopen(), which libnvrm_graphics reads syncpoint maxima with
        (Library::Nvos, b"open") => hooks::open as _,
        (Library::Nvos, b"open64") => hooks::open64 as _,
        (Library::Nvos, b"read") => hooks::read as _,
        (Library::Nvos, b"close") => hooks::close as _,
        (Library::Nvos, _) => return None,
        (_, b"open") => hooks::open as _,
        (_, b"access") => hooks::access as _,
        (_, b"close") => hooks::close as _,
        (_, b"ioctl") => hooks::ioctl as _,
        (_, b"read") => hooks::read as _,
        (_, b"write") => hooks::write as _,
        (_, b"mmap") => hooks::mmap as _,
        (_, b"munmap") => hooks::munmap as _,
        _ => return None,
    };
    Some(hook as usize)
}

/// Points `slot` at `f`. A slot in the object's RELRO region is read-only, so
/// its page is made writable just for the store and then made read-only again.
/// Slots outside RELRO (lazy-binding .got.plt) are already writable and are
/// left alone.
unsafe fn patch_slot(slot: *mut usize, f: usize, relro: &Range<usize>) {
    unsafe {
        if *slot == f {
            return;
        }
        if !relro.contains(&(slot as usize)) {
            *slot = f;
            return;
        }
        // RELRO bounds are page aligned, so the whole page is RELRO
        let page = dl::page_size();
        let addr = (slot as usize & !(page - 1)) as *mut c_void;
        if libc::mprotect(addr, page, libc::PROT_READ | libc::PROT_WRITE) != 0 {
            return;
        }
        *slot = f;
        // the loader leaves RELRO as PROT_READ; failing to restore it would
        // leave the GOT writable
        if libc::mprotect(addr, page, libc::PROT_READ) != 0 {
            libc::abort();
        }
    }
}

unsafe fn patch_relocs(
    base: usize,
    relro: &Range<usize>,
    rels: &[Rel],
    syms: *const Sym,
    strs: *const c_char,
    library: &Library,
) {
    for r in rels {
        let ty = r_type(r.r_info);
        if ty != R_ARM_JUMP_SLOT && ty != R_ARM_GLOB_DAT {
            continue;
        }
        let sym = unsafe { &*syms.add(r_sym(r.r_info) as usize) };
        let name = unsafe { CStr::from_ptr(strs.add(sym.st_name as usize)) }.to_bytes();
        let slot = (base + r.r_offset as usize) as *mut usize;
        if let Some(hook) = hook_for(library, name) {
            if unsafe { *slot } != hook {
                events::hook(slot as u32, name);
            }
            unsafe { patch_slot(slot, hook, relro) };
        }
    }
}

/// A library's DT_INIT_ARRAY: its constructors, already relocated.
type InitArray = Option<&'static [unsafe extern "C" fn()]>;

/// Patches the object if it's one of the blobs, returns which and its
/// constructors.
fn patch_object(info: PhdrInfo) -> Option<(Library, InitArray)> {
    let library = Library::recognize(info.name().to_bytes())?;

    // d_ptr is already relocated by glibc, but an offset if smaller than the base
    let base = info.base();
    let addr = |p: u32| {
        let p = p as usize;
        if p < base { base + p } else { p }
    };
    let (mut jmprel, mut jmprelsz, mut rel, mut relsz) = (0, 0, 0, 0);
    let (mut syms, mut strs) = (0, 0);
    let (mut init_array, mut init_arraysz) = (0, 0);
    for d in info.dynamic() {
        match u64::from(d.d_tag) {
            DT_JMPREL => jmprel = addr(d.d_val),
            DT_PLTRELSZ => jmprelsz = d.d_val as usize,
            DT_REL => rel = addr(d.d_val),
            DT_RELSZ => relsz = d.d_val as usize,
            DT_SYMTAB => syms = addr(d.d_val),
            DT_STRTAB => strs = addr(d.d_val),
            DT_INIT_ARRAY => init_array = addr(d.d_val),
            DT_INIT_ARRAYSZ => init_arraysz = d.d_val as usize,
            _ => {}
        }
    }
    if syms == 0 || strs == 0 {
        return None;
    }
    let (syms, strs) = (syms as *const Sym, strs as *const c_char);
    let relro = info.relro();
    for (table, size) in [(jmprel, jmprelsz), (rel, relsz)] {
        if table != 0 {
            let rels =
                unsafe { slice::from_raw_parts(table as *const Rel, size / size_of::<Rel>()) };
            unsafe { patch_relocs(base, &relro, rels, syms, strs, &library) };
        }
    }
    // SAFETY: the loader relocated the array, which lives as long as the
    // library, and the blobs are never unloaded
    let init = (init_array != 0).then(|| unsafe {
        slice::from_raw_parts(
            init_array as *const unsafe extern "C" fn(),
            init_arraysz / size_of::<usize>(),
        )
    });
    Some((library, init))
}

/// Patches the blobs. With `rerun`, the caller knows that every constructor
/// has run, so those of libnvrm and libnvrm_graphics that didn't open their
/// device through the hooks are run again.
fn install(rerun: bool) {
    let (mut nvrm, mut nvrm_graphics) = (None, None);
    dl::iterate_phdrs(|info| match patch_object(info) {
        Some((Library::Nvrm, init)) => nvrm = init,
        Some((Library::NvrmGraphics, init)) => nvrm_graphics = init,
        _ => {}
    });
    // not from the dl_iterate_phdr() callback: the constructors may dlopen()
    if rerun {
        // libnvrm_graphics needs libnvrm initialized
        rerun_constructors("libnvrm", nvrm, &NVRM_OPENED, &NVRM_RERUN);
        rerun_constructors(
            "libnvrm_graphics",
            nvrm_graphics,
            &NVRM_GRAPHICS_OPENED,
            &NVRM_GRAPHICS_RERUN,
        );
    }
}

static NVRM_RERUN: AtomicBool = AtomicBool::new(false);
static NVRM_GRAPHICS_RERUN: AtomicBool = AtomicBool::new(false);

/// Runs a library's constructors again, once, if they ran without the
/// hooks: they then failed to open their device, and the library is still
/// uninitialized.
fn rerun_constructors(name: &str, init: InitArray, opened: &AtomicBool, rerun: &AtomicBool) {
    let Some(init) = init else {
        return;
    };
    if opened.load(Ordering::Acquire) || rerun.swap(true, Ordering::AcqRel) {
        return;
    }
    events::ctor_rerun(name.as_bytes());
    for f in init {
        // SAFETY: what the loader called, which takes no arguments here
        unsafe { f() };
    }
}

/// With NVHOOK_DISABLE set, nothing is hooked and [`crate::hooks`]' exported
/// functions pass through to libc: the blobs use the real devices, e.g. of
/// the nvhost-compat kernel module.
pub static DISABLED: AtomicBool = AtomicBool::new(false);

#[unsafe(no_mangle)]
pub extern "C" fn nvhook_install() {
    if !DISABLED.load(Ordering::Relaxed) {
        install(true);
    }
}

/// Patches only: the blobs' constructors may still be about to run.
#[ctor(unsafe)]
fn init() {
    events::init();
    // SAFETY: a constant name; constructors run before anything can setenv()
    if unsafe { !libc::getenv(c"NVHOOK_DISABLE".as_ptr()).is_null() } {
        DISABLED.store(true, Ordering::Relaxed);
        return;
    }
    install(false);
}

#[dtor::dtor(unsafe)]
fn fini() {
    events::fini();
}
