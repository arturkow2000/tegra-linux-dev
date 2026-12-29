// SPDX-License-Identifier: GPL-2.0-only
//! nvhook's trace events: user_events tracepoints with typed fields, named
//! `user_events:nvhook_<event>`, for ftrace, perf, eBPF or anything else
//! that reads trace events, which all decode them from the event's format.
//! Cheap while nothing listens: a load and a branch.
//!
//! Core only: registered from the constructor, unregistered by the
//! destructor, as the kernel writes their enable state into our memory.
//! They need CONFIG_USER_EVENTS and write access to
//! tracing/user_events_data, without them they stay disabled.
//!
//! Fields are `u32`, `s32` (errors are negative errnos, `-1` is none) or
//! `str`, a `__rel_loc char[]`.

use core::{ffi::CStr, pin::Pin};

use tracepoint::{EventDataDescriptor, TracepointState};

/// A field's value, in the order of the event's definition.
pub enum Field<'a> {
    U32(u32),
    S32(i32),
    Str(&'a [u8]),
}

/// The most fields an event has.
const MAX_FIELDS: usize = 8;

pub struct Event {
    state: TracepointState,
    def: &'static CStr,
}

impl Event {
    const fn new(def: &'static CStr) -> Self {
        Self {
            state: TracepointState::new(0),
            def,
        }
    }

    fn enabled(&self) -> bool {
        self.state.enabled()
    }

    /// The fields, all 4 bytes, then the strings each `__rel_loc` points
    /// to: its length with the NUL in the high half, the offset from the
    /// field's end in the low one.
    fn write(&self, fields: &[Field]) {
        debug_assert!(fields.len() <= MAX_FIELDS);
        let mut fixed = [0u8; 4 * MAX_FIELDS];
        let fixed_len = 4 * fields.len();
        let mut data = [const { EventDataDescriptor::zero() }; 2 + 2 * MAX_FIELDS];
        let mut n = 2;
        let mut strings = 0;
        for (i, f) in fields.iter().enumerate() {
            let value = match *f {
                Field::U32(v) => v,
                Field::S32(v) => v as u32,
                Field::Str(s) => {
                    let s = &s[..s.len().min(0xfffe)];
                    let offset = fixed_len - 4 * (i + 1) + strings;
                    strings += s.len() + 1;
                    data[n] = EventDataDescriptor::from_bytes(s);
                    data[n + 1] = EventDataDescriptor::from_bytes(b"\0");
                    n += 2;
                    ((s.len() as u32 + 1) << 16) | offset as u32
                }
            };
            fixed[4 * i..][..4].copy_from_slice(&value.to_ne_bytes());
        }
        data[1] = EventDataDescriptor::from_bytes(&fixed[..fixed_len]);
        let _ = self.state.write(&mut data[..n]);
    }
}

macro_rules! events {
    (@ty u32) => { u32 };
    (@ty s32) => { i32 };
    (@ty str) => { &[u8] };
    (@field u32, $v:expr) => { Field::U32($v) };
    (@field s32, $v:expr) => { Field::S32($v) };
    (@field str, $v:expr) => { Field::Str($v) };
    (@def u32, $f:ident) => { concat!("u32 ", stringify!($f)) };
    (@def s32, $f:ident) => { concat!("s32 ", stringify!($f)) };
    (@def str, $f:ident) => { concat!("__rel_loc char[] ", stringify!($f)) };
    ($(
        $(#[$doc:meta])*
        $name:ident($first:ident: $fty:ident $(, $field:ident: $ty:ident)* $(,)?);
    )*) => {
        #[allow(non_upper_case_globals)]
        mod event {
            use super::Event;
            $(
                pub static $name: Event = Event::new(
                    match core::ffi::CStr::from_bytes_with_nul(concat!(
                        "nvhook_", stringify!($name), " ",
                        events!(@def $fty, $first),
                        $("; ", events!(@def $ty, $field),)*
                        "\0"
                    ).as_bytes()) {
                        Ok(def) => def,
                        Err(_) => panic!(),
                    },
                );
            )*
        }

        static ALL: &[&Event] = &[$(&event::$name),*];

        $(
            $(#[$doc])*
            pub fn $name($first: events!(@ty $fty) $(, $field: events!(@ty $ty))*) {
                if event::$name.enabled() {
                    event::$name.write(&[events!(@field $fty, $first) $(, events!(@field $ty, $field))*]);
                }
            }
        )*
    };
}

events! {
    /// A GOT slot of a blob pointed at our hook.
    hook(slot: u32, symbol: str);
    /// A blob's constructors run again, as they ran before the hooks.
    ctor_rerun(library: str);
    /// An emulated or hidden device file opened: the fd, or -1 and the error.
    open(fd: s32, error: s32, flags: u32, path: str);
    /// The Tegra DRM render node, or the error if there is none.
    drm_node(error: s32, path: str);
    /// Closing a GEM object failed.
    gem_close(gem: u32, error: s32);
    /// An nvmap handle got its memory.
    nvmap_alloc(handle: u32, size: u32, gem: u32);
    /// NVMAP_IOC_MMAP mapped a handle; kept is 1 if a kept mapping of it
    /// was there already.
    nvmap_mmap(handle: u32, length: u32, kept: u32);
    /// An operation of an emulated device that isn't emulated yet.
    unimplemented(device: str, operation: str);
    /// An ioctl an emulated device doesn't know.
    unknown_ioctl(request: u32, device: str);
    /// A command stream writes an address register with an immediate.
    stream_imm_address(class: u32, reg: u32, value: u32);
    /// A command stream has an opcode we can't translate.
    stream_opcode(class: u32, word: u32);
    /// A command stream's opcode needs more words than its gather has.
    stream_overrun(word: u32);
    /// A command stream writes an address of no handle to a register.
    stream_address(class: u32, reg: u32, address: u32);
    /// A gr3d fragment sequencer fetch of a command list, of n words at a
    /// handle's offset, inlined into the job.
    pseq_inline(handle: u32, offset: u32, n: u32);
    /// A command stream waits relative to its job for another syncpoint.
    stream_relative_wait(syncpt: u32);
    /// A command stream has a host1x class method we can't translate.
    stream_host1x_method(reg: u32, data: u32);
    /// A channel opened; syncpt1 is the 2D one's second syncpoint, or -1.
    channel_open(class: u32, context: u32, syncpt: u32, syncpt1: s32);
    /// A channel got a syncpoint not below the 2D channels' second one,
    /// which the blobs can't tell apart; refused.
    channel_syncpt_order(class: u32, syncpt: u32, syncpt1: u32);
    /// The 2D channels' second syncpoint, which isn't a hardware one, was
    /// read, incremented or waited for.
    syncpt1_used(op: str);
    /// SET_NVMAP_FD of an fd that isn't /dev/nvmap.
    channel_nvmap_fd(class: u32, fd: u32);
    /// A submit started before the previous one was complete.
    submit_out_of_sync(class: u32);
    /// A submit started (SUBMIT_EXT).
    submit(class: u32, version: u32, syncpt: u32, incrs: u32, cmdbufs: u32, relocs: u32, waitchks: u32);
    /// A write() with more than the submit announced.
    submit_overflow(class: u32);
    /// A FLUSH without a complete submit.
    flush_out_of_sync(class: u32);
    /// A submit's command streams can't be translated, see the stream_*
    /// events.
    flush_translate(class: u32);
    /// Tegra DRM rejected a job.
    flush_error(class: u32, error: s32);
    /// TEMPORARY: a submit's handle, or its command buffer, is unusable.
    flush_handle(handle: u32, offset: u32, error: s32);
    /// TEMPORARY: an address register relocated to a handle, and its size.
    reloc(class: u32, reg: u32, handle: u32, offset: u32, size: u32);
    /// TEMPORARY: a relocation past the end of its handle, the submit is
    /// rejected.
    reloc_bounds(handle: u32, offset: u32, size: u32);
    /// TEMPORARY: two live GEM objects with the same handle.
    gem_alias(gem: u32);
    /// A render target's pitch rounded up to a power of two: the base level
    /// of a mipmapped texture, which the 3D blob renders at its tight pitch.
    mip_pitch(handle: u32, offset: u32, pitch: u32, fixed: u32);
    /// The base level of a mipmapped texture, rendered at its tight pitch
    /// before the blob sampled it as mipmapped, laid out again.
    mip_repitch(handle: u32, offset: u32, from: u32, to: u32, rows: u32);
    /// A layout remembered at a texture's address doesn't fit what's there
    /// now, a render target of that pitch or a mipmapped texture of that
    /// width: the blob reused the memory, it's forgotten.
    mip_stale(handle: u32, offset: u32, pitch: u32, width: u32);
    /// Laying out a mipmapped texture again failed.
    mip_repitch_error(handle: u32, error: s32);
    /// A job queued, ending at fence.
    flush(class: u32, syncpt: u32, fence: u32);
    /// Getting the fences a job waits for (see `explicit`) failed, it
    /// doesn't wait for them.
    sync_in_error(class: u32, error: s32);
}

pub fn init() {
    for e in ALL {
        // SAFETY: unregistered by fini() before the library is unloaded
        unsafe { Pin::static_ref(&e.state).register(e.def) };
    }
}

pub fn fini() {
    for e in ALL {
        e.state.unregister();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn definitions() {
        assert_eq!(
            event::hook.def,
            c"nvhook_hook u32 slot; __rel_loc char[] symbol"
        );
        assert_eq!(
            event::flush.def,
            c"nvhook_flush u32 class; u32 syncpt; u32 fence"
        );
    }
}
