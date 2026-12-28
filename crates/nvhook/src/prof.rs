// SPDX-License-Identifier: GPL-2.0-only
//! NVHOOK_PROF=FILE: the GPU time of every gr3d draw.
//!
//! The stream translator follows each draw with an OP_DONE increment of a
//! syncpoint of our own, which the blobs and their fences know nothing of,
//! and describes the draw: what it renders to, samples and uploads. After
//! the submit, FILE gets a line per draw with the value the syncpoint
//! reaches once the draw is done. Polling the syncpoint (egl-headless'
//! spoll) gives the times the values are reached, so a draw's GPU time is
//! the gap to the value before it.
//!
//! FILE starts with `syncpt ID VALUE`, then per job `job FENCE` and per
//! draw `d VALUE DESCRIPTION`.

use std::{
    fs::File,
    io::{BufWriter, Write},
    sync::{
        Mutex, OnceLock,
        atomic::{AtomicU32, Ordering},
    },
};

use crate::drm::Tegra;

struct Prof {
    syncpt: u32,
    /// The value after the last increment handed out.
    value: AtomicU32,
    out: Mutex<BufWriter<File>>,
}

static PROF: OnceLock<Option<Prof>> = OnceLock::new();

fn get() -> Option<&'static Prof> {
    PROF.get_or_init(|| {
        let path = std::env::var_os("NVHOOK_PROF")?;
        let tegra = Tegra::get().ok()?;
        let syncpt = tegra.syncpoint_allocate().ok()?;
        let value = tegra.syncpt_read(syncpt).ok()?;
        let path = format!("{}.{}", path.to_string_lossy(), std::process::id());
        let mut out = BufWriter::new(File::create(path).ok()?);
        writeln!(out, "syncpt {syncpt} {value}").ok()?;
        Some(Prof {
            syncpt,
            value: AtomicU32::new(value),
            out: Mutex::new(out),
        })
    })
    .as_ref()
}

/// The syncpoint draws are followed by increments of, if profiling.
pub fn syncpt() -> Option<u32> {
    get().map(|p| p.syncpt)
}

/// A job with these draws, each followed by an increment, was submitted.
pub fn submitted(fence: u32, draws: &[String]) {
    let Some(p) = get() else {
        return;
    };
    let first = p.value.fetch_add(draws.len() as u32, Ordering::Relaxed);
    let mut out = p.out.lock().unwrap();
    let _ = writeln!(out, "job {fence}");
    for (i, d) in draws.iter().enumerate() {
        let _ = writeln!(out, "d {} {d}", first.wrapping_add(i as u32 + 1));
    }
    let _ = out.flush();
}
