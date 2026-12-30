// SPDX-License-Identifier: GPL-2.0-only
//! Rewrites the blobs' command streams into what Tegra DRM's firewall
//! accepts, for the channel UAPI:
//!
//! - host1x class methods, which the firewall rejects, are taken out and
//!   their syncpoint waits become submit commands; the wait base the blobs
//!   use is only ours, it's the job's start like downstream's synced base,
//!   until loaded;
//! - module locks, which the firewall rejects too, are dropped: Tegra DRM
//!   has one channel per engine, whose jobs don't interleave;
//! - every address register write must be relocated: the blobs' relocations
//!   are kept, made-up pin addresses become relocations to their handle and
//!   address 0 (state resets) one to a scratch buffer;
//! - the 3D blob renders into the base level of a mipmapped texture at its
//!   tight pitch, which the sampler doesn't use, see [`MipPitch`].

use std::{
    collections::BTreeMap,
    sync::{Arc, Weak},
};

use rustix::io::Errno;

use crate::{
    events, nvhost,
    nvmap::{self, Handle},
    prof,
};

const CLASS_HOST1X: u32 = 0x01;
const CLASS_GR2D: u32 = 0x51;
const CLASS_GR2D_SB: u32 = 0x52;
const CLASS_GR3D: u32 = 0x60;

/// host1x class methods
const HOST1X_WAIT_SYNCPT: u32 = 0x08;
const HOST1X_WAIT_SYNCPT_BASE: u32 = 0x09;
const HOST1X_LOAD_SYNCPT_BASE: u32 = 0x0b;
const HOST1X_INCR_SYNCPT_BASE: u32 = 0x0c;

/// gr3d's render targets' addresses and parameters, with the pitch in bytes
/// at bit 8, one register each of 16
const GR3D_RT_ADDR: u32 = 0xe00;
const GR3D_RT_PARAMS: u32 = 0xe10;
const GR3D_RT_PITCH_SHIFT: u32 = 8;
const GR3D_RT_PITCH_MASK: u32 = 0xffff;
/// gr3d's texture units' addresses, one register each of 16, and
/// descriptors, two each: the second has the size, as is or, when bit 7 is
/// clear, as log2 for mipmaps, the height's at bit 24 and the width's at
/// bit 28
const GR3D_TEX_ADDR: u32 = 0x710;
/// gr3d's fragment constants.
const GR3D_FP_CONST: u32 = 0x820;
const GR3D_TEX_DESC: u32 = 0x720;
const GR3D_TEX_NPOT: u32 = 1 << 7;
const GR3D_TEX_LOG2_HEIGHT_SHIFT: u32 = 24;
const GR3D_TEX_LOG2_WIDTH_SHIFT: u32 = 28;
/// gr3d's fragment sequencer commands, which it repeats as it shades. Those
/// with 1 at the top nibble execute commands from memory, a number at the
/// bottom, at the address in the next register, like a gather: the 3D blob
/// has them for programs too long to upload inline, to upload them a part at
/// a time, and sets them through such a fetch of a list of them, with the
/// addresses as NVMAP_IOC_PARAM gave them, unrelocated, also in the list.
const GR3D_PSEQ_CMD: std::ops::Range<u32> = 0x520..0x540;
const GR3D_PSEQ_FETCH: u32 = 1;
/// Those with 0 at the top nibble and a number at the bottom execute
/// commands from memory too, the 3D blob's for the constants of each part.
const GR3D_PSEQ_LOAD: u32 = 0;

/// Whether a fragment sequencer command has an address in the next register.
fn pseq_takes_addr(cmd: u32) -> bool {
    match cmd >> 28 {
        GR3D_PSEQ_FETCH => true,
        GR3D_PSEQ_LOAD => cmd & 0xffff != 0,
        _ => false,
    }
}
/// The longest command list fetched that [`State::inline_fetch`] inlines.
const GR3D_PSEQ_LIST_MAX: usize = 64;
/// gr3d's register the blob writes after the sequencer's commands.
const GR3D_PSEQ_END: u32 = 0x503;

/// Whether words fetched by the fragment sequencer only set its commands.
/// Whether gr3d's register holds state the engine shades with: programs,
/// sequencer commands, constants and texture units, see
/// [`State::drain_after_draw`].
fn is_shading_state(reg: u32) -> bool {
    matches!(
        reg,
        // vertex program upload
        0x206 | 0x208
        // fragment program uploads
        | 0x541 | 0x601 | 0x604 | 0x701 | 0x801 | 0x804 | 0x806 | 0x901
    ) || GR3D_PSEQ_CMD.contains(&reg)
        || (GR3D_FP_CONST..GR3D_FP_CONST + 0x40).contains(&reg)
        || (GR3D_TEX_ADDR..GR3D_TEX_DESC + 0x20).contains(&reg)
}

fn is_pseq_list(w: &[u32]) -> bool {
    let mut i = 0;
    while i < w.len() {
        let (op, reg, n) = (w[i] >> 28, (w[i] >> 16) & 0xfff, w[i] & 0xffff);
        let ok = |r: u32| GR3D_PSEQ_CMD.contains(&r) || r == GR3D_PSEQ_END;
        i += 1 + match op {
            1 if (reg..reg + n).all(ok) => n as usize,
            2 if ok(reg) => n as usize,
            _ => return false,
        };
    }
    i == w.len()
}

/// The address registers of a class, as Tegra DRM's gr2d.c and gr3d.c know.
const fn is_addr_reg(class: u32, reg: u32) -> bool {
    match class {
        CLASS_GR2D | CLASS_GR2D_SB => {
            matches!(
                reg,
                0x1a | 0x1b | 0x26 | 0x2b | 0x2c | 0x2d | 0x31 | 0x32 | 0x47..=0x4c
            )
        }
        CLASS_GR3D => {
            matches!(reg, 0x100..0x120) && reg % 2 == 0
                || matches!(reg, 0x121 | 0x415 | 0x417 | 0x419 | 0x904 | 0xe2a)
                || matches!(reg, 0x710..0x720 | 0xe00..0xe10 | 0xe30..0xe40 | 0xe50..0xe70)
        }
        _ => false,
    }
}

/// Whether a register's data words need [`State::data`] one at a time:
/// the job's syncpoint increments, addresses, the fragment sequencer's
/// commands and what [`MipPitch`] follows. The others are copied as they
/// are, a bulk of them at once.
fn is_word_reg(class: u32, reg: u32) -> bool {
    /// Of gr3d and gr2d, a bit per register.
    const TABLES: [[u32; 128]; 2] = {
        let mut t = [[0u32; 128]; 2];
        let mut reg = 0;
        while reg < 4096 {
            let (i, bit) = (reg as usize / 32, 1 << (reg % 32));
            if reg == 0 || is_addr_reg(CLASS_GR3D, reg) || is_gr3d_word_reg(reg) {
                t[0][i] |= bit;
            }
            if reg == 0 || is_addr_reg(CLASS_GR2D, reg) {
                t[1][i] |= bit;
            }
            reg += 1;
        }
        t
    };
    let t = match class {
        CLASS_GR3D => &TABLES[0],
        CLASS_GR2D | CLASS_GR2D_SB => &TABLES[1],
        // unknown classes: as before, a word at a time
        _ => return true,
    };
    // registers have 12 bits
    t[(reg as usize / 32) % 128] >> (reg % 32) & 1 != 0
}

const fn is_gr3d_word_reg(reg: u32) -> bool {
    (reg >= GR3D_PSEQ_CMD.start && reg < GR3D_PSEQ_CMD.end)
        || (reg >= GR3D_RT_ADDR && reg < GR3D_RT_PARAMS + 16)
        || (reg >= GR3D_TEX_ADDR && reg < GR3D_TEX_DESC + 32)
}

/// The registers an opcode's data words go to, in order.
#[derive(Clone, Copy)]
struct Regs {
    reg: u32,
    len: usize,
    /// Of SETCLASS and MASK: which registers from reg on.
    mask: Option<u32>,
    incr: bool,
}

impl Regs {
    /// Whether any is, testing a NONINCR's register once.
    fn any(self, f: impl Fn(u32) -> bool) -> bool {
        match self.mask {
            None if !self.incr => self.len > 0 && f(self.reg),
            _ => self.iter().any(f),
        }
    }

    fn iter(self) -> impl Iterator<Item = u32> {
        let mut mask = self.mask.unwrap_or(0);
        (0..self.len as u32).map(move |k| match self.mask {
            Some(_) => {
                let b = mask.trailing_zeros();
                mask &= mask - 1;
                self.reg + b
            }
            None if self.incr => self.reg + k,
            None => self.reg,
        })
    }
}

/// Where an address points.
pub enum Target {
    Handle(Arc<Handle>),
    /// The channel's scratch buffer.
    Scratch,
}

pub struct Reloc {
    pub target: Target,
    pub offset: u32,
    pub shift: u32,
    /// Where to write it in [`Job::words`].
    pub word: u32,
    /// The job only reads there: gr3d's vertex attributes, indices,
    /// textures and fragment sequencer commands.
    pub read_only: bool,
}

pub enum Cmd {
    /// The next this many words.
    Gather(u32),
    Wait {
        syncpt: u32,
        value: u32,
    },
    /// For the job's syncpoint, relative to its value at the start.
    WaitRelative {
        syncpt: u32,
        value: u32,
    },
}

/// The base level of a mipmapped texture rendered at its tight pitch
/// before, to lay out again before the job runs, see [`MipPitch`].
pub struct Repitch {
    pub handle: Arc<Handle>,
    pub offset: u32,
    pub from: u32,
    pub to: u32,
    pub rows: u32,
}

#[derive(Default)]
pub struct Job {
    pub words: Vec<u32>,
    pub cmds: Vec<Cmd>,
    pub relocs: Vec<Reloc>,
    pub repitch: Vec<Repitch>,
    /// Increments of the job's syncpoint added to the blob's, see
    /// [`State::drain_after_draw`].
    pub incrs: u32,
    /// Descriptions of the draws, each followed by an increment of
    /// [`prof::syncpt`].
    pub draws: Vec<String>,
    /// Where the job splits into jobs of the kernel, too big for one: all
    /// but the last, see [`State::push_cmd`].
    pub parts: Vec<Part>,
}

/// A job of the kernel that a [`Job`] starts with, or that follows the one
/// before: its commands end at `cmds`, and it increments the job's syncpoint
/// `incrs` times.
#[derive(Debug, PartialEq)]
pub struct Part {
    pub cmds: usize,
    pub incrs: u32,
}

/// The blobs' relocations of a gather by word: target, offset and shift.
pub type Relocs = BTreeMap<usize, (Arc<Handle>, u32, u32)>;

/// One of the blobs' gathers.
pub struct Gather<'a> {
    pub words: &'a [u32],
    pub relocs: &'a Relocs,
}

pub struct Translator {
    /// The engine's class, which jobs start in.
    pub class: u32,
    /// The job's syncpoint and the wait base we told the blobs about.
    pub syncpt: u32,
    pub base: u32,
    /// The value the job's syncpoint is at before the job.
    pub start: u32,
}

impl Translator {
    /// Of a channel, whose engine has what its jobs wrote in mip.
    pub fn translate(&self, gathers: &[Gather], mip: &mut MipPitch) -> Result<Job, Errno> {
        let mut t = State {
            job: Job::default(),
            class: self.class,
            start: 0,
            base: Base::Relative(0),
            tr: self,
            mip,
            pseq_addr: None,
            pseq_inlining: false,
            prof: (self.class == CLASS_GR3D).then(prof::syncpt).flatten(),
            draw: DrawState::default(),
            drawn: false,
            incrs: 0,
            slots: 0,
            part_incrs: 0,
        };
        for g in gathers {
            t.gather(g)?;
        }
        // the job ended where a part did
        if t.job
            .parts
            .last()
            .is_some_and(|p| p.cmds == t.job.cmds.len())
        {
            t.job.parts.pop();
        }
        Ok(t.job)
    }
}

/// The wait base's value.
#[derive(Clone, Copy)]
enum Base {
    /// From the job's start, where host1x would have synced it.
    Relative(u32),
    /// Loaded by the stream.
    Absolute(u32),
}

impl Base {
    fn add(self, n: u32) -> Self {
        match self {
            Self::Relative(v) => Self::Relative(v.wrapping_add(n)),
            Self::Absolute(v) => Self::Absolute(v.wrapping_add(n)),
        }
    }
}

struct State<'a> {
    job: Job,
    class: u32,
    /// Where the current gather starts in the words.
    start: usize,
    base: Base,
    tr: &'a Translator,
    mip: &'a mut MipPitch,
    /// The register of a fragment program fetch's address, see
    /// [`GR3D_PSEQ_CMD`].
    pseq_addr: Option<u32>,
    /// In a command list inlined, see [`State::inline_fetch`].
    pseq_inlining: bool,
    /// The syncpoint to follow draws with increments of, see [`prof`].
    prof: Option<u32>,
    draw: DrawState,
    /// Whether the engine may still be shading a draw, see
    /// [`State::drain_after_draw`].
    drawn: bool,
    /// The blob's increments of the job's syncpoint so far.
    incrs: u32,
    /// The push buffer slots of the part's commands, see
    /// [`State::push_cmd`].
    slots: u32,
    /// The increments of the job's syncpoint before the part.
    part_incrs: u32,
}

/// How many slots of host1x's push buffer a job may take (511, less one),
/// less what the kernel adds: serialization, wait base and class (3), a
/// context switch (5) and padding (1). A kernel wait takes two, a gather
/// one.
const JOB_SLOTS: u32 = 510 - 3 - 5 - 1;

/// What the next draw uses, for [`prof`].
#[derive(Default)]
struct DrawState {
    /// Render targets and textures by register, as `handle+offset/size`.
    targets: BTreeMap<u32, String>,
    /// Texture descriptors by register.
    descs: BTreeMap<u32, u32>,
    /// Fragment and vertex program words uploaded since the last draw.
    uploads: u32,
    /// Fragment sequencer fetches since the last draw.
    fetches: u32,
    /// The draw registers written, with their values.
    regs: Vec<(u32, u32)>,
    params: u32,
}

/// gr3d's registers that start a draw, and the draw parameters before.
const GR3D_DRAW: std::ops::RangeInclusive<u32> = 0x122..=0x123;
const GR3D_DRAW_PARAMS: u32 = 0x120;

/// Mipmapped textures are laid out with every level a power of two wide
/// (GL_NV_texture_npot_2D_mipmap), as the sampler finds them from their
/// size's log2. When their base level is a render target, the 3D blob still
/// gives it its tight pitch: a Qt Quick layer with mipmaps, of a width not a
/// power of two, comes out sheared once its mipmaps exist. The blob's
/// mipmap generation samples the base level as mipmapped, so the handle
/// remembers where that was, and render targets there get their pitch
/// rounded up. A channel's registers outlive its jobs, so this keeps what
/// the blob and the engine have in its render targets' registers, and
/// writes them where they part, after an address write of a job.
///
/// The first draws into a new mip chain, before the blob sampled it, are at
/// the tight pitch: a texture sampled as mipmapped for the first time after
/// being rendered so is laid out again, once the engine is done with it.
#[derive(Default)]
pub struct MipPitch {
    /// Of each render target: its address, what the blob wrote to its
    /// parameters and what the engine has.
    rt_addr: [Option<(Weak<Handle>, u32)>; 16],
    rt_blob: [u32; 16],
    rt_engine: [u32; 16],
    /// Of each texture unit: its size.
    tex_size: [u32; 16],
    /// Parameters to write after the opcode.
    pending: Vec<(u32, u32)>,
}

impl MipPitch {
    /// What the engine should have in a render target's parameters.
    fn params(&self, n: usize) -> u32 {
        let blob = self.rt_blob[n];
        let pitch = (blob >> GR3D_RT_PITCH_SHIFT) & GR3D_RT_PITCH_MASK;
        let Some((h, offset)) = &self.rt_addr[n] else {
            return blob;
        };
        let Some(h) = h.upgrade() else {
            return blob;
        };
        match h.mip_width(*offset) {
            Some(width) if nvmap::fits_mip_chain(pitch, width) => {}
            _ => return blob,
        }
        let fixed = pitch.next_power_of_two();
        if pitch == 0 || fixed == pitch || fixed > GR3D_RT_PITCH_MASK {
            return blob;
        }
        events::mip_pitch(h.id(), *offset, pitch, fixed);
        blob & !(GR3D_RT_PITCH_MASK << GR3D_RT_PITCH_SHIFT) | fixed << GR3D_RT_PITCH_SHIFT
    }

    /// A gr3d register write, by an immediate or of a word, and of what
    /// address if it's one. Returns the data to write instead.
    fn write(
        &mut self,
        job: &mut Job,
        reg: u32,
        data: u32,
        imm: bool,
        addr: Option<(&Arc<Handle>, u32)>,
    ) -> u32 {
        let n = (reg & 0xf) as usize;
        match reg {
            _ if (GR3D_RT_PARAMS..GR3D_RT_PARAMS + 16).contains(&reg) => {
                self.rt_blob[n] = data;
                let params = self.params(n);
                if imm && params != data {
                    // an immediate has no room for the pitch
                    self.rt_engine[n] = data;
                    self.pending.push((reg, params));
                    return data;
                }
                self.rt_engine[n] = params;
                return params;
            }
            _ if (GR3D_RT_ADDR..GR3D_RT_ADDR + 16).contains(&reg) => {
                self.rt_addr[n] = addr.map(|(h, offset)| (Arc::downgrade(h), offset));
                // the blob writes the parameters first
                if let Some((h, offset)) = addr {
                    let pitch = (self.rt_blob[n] >> GR3D_RT_PITCH_SHIFT) & GR3D_RT_PITCH_MASK;
                    if let Some(width) = h.rendered(offset, pitch) {
                        events::mip_stale(h.id(), offset, pitch, width);
                    }
                }
                let params = self.params(n);
                if params != self.rt_engine[n] {
                    self.pending.push((GR3D_RT_PARAMS + n as u32, params));
                }
            }
            _ if (GR3D_TEX_DESC..GR3D_TEX_DESC + 32).contains(&reg) && reg % 2 == 1 => {
                self.tex_size[((reg - GR3D_TEX_DESC) / 2) as usize] = data;
            }
            _ if (GR3D_TEX_ADDR..GR3D_TEX_ADDR + 16).contains(&reg) => {
                let size = self.tex_size[n];
                let width = 1 << (size >> GR3D_TEX_LOG2_WIDTH_SHIFT & 0xf);
                if let Some((h, offset)) = addr
                    && size != 0
                    && size & GR3D_TEX_NPOT == 0
                    && let Some(from) = h.mark_mipmapped(offset, width)
                {
                    if !nvmap::fits_mip_chain(from, width) {
                        // another texture's render target was there
                        events::mip_stale(h.id(), offset, from, width);
                        return data;
                    }
                    let to = from.next_power_of_two();
                    let rows = 1 << (size >> GR3D_TEX_LOG2_HEIGHT_SHIFT & 0xf);
                    events::mip_repitch(h.id(), offset, from, to, rows);
                    job.repitch.push(Repitch {
                        handle: h.clone(),
                        offset,
                        from,
                        to,
                        rows,
                    });
                }
            }
            _ => {}
        }
        data
    }

    /// Writes the pending parameters, once the opcode is done.
    fn flush(&mut self, words: &mut Vec<u32>) {
        for (reg, params) in self.pending.drain(..) {
            // INCR of one
            words.extend([0x1000_0001 | reg << 16, params]);
            self.rt_engine[(reg & 0xf) as usize] = params;
        }
    }
}

impl State<'_> {
    fn end_gather(&mut self) {
        let n = self.job.words.len() - self.start;
        if n > 0 {
            self.start = self.job.words.len();
            self.push_cmd(Cmd::Gather(n as u32));
        }
        self.start = self.job.words.len();
    }

    /// The increments of the job's syncpoint so far, the blob's and ours.
    fn all_incrs(&self) -> u32 {
        self.incrs + self.job.incrs
    }

    /// Adds a command, a relative wait's value from the job's start. Splits
    /// a 3D job that would not fit into host1x's push buffer: the 3D
    /// engine's state stays (the kernel switches contexts, if another ran
    /// in between). As the kernel counts a job done when its increments
    /// are, each but the last part ends with one of the engine idle.
    fn push_cmd(&mut self, cmd: Cmd) {
        let cmd = match cmd {
            Cmd::WaitRelative { syncpt, value } => match value.checked_sub(self.part_incrs) {
                Some(v) if v > 0 => Cmd::WaitRelative { syncpt, value: v },
                // for an earlier part
                _ => Cmd::Wait {
                    syncpt,
                    value: self.tr.start.wrapping_add(value),
                },
            },
            c => c,
        };
        self.slots += match cmd {
            Cmd::Gather(_) => 1,
            _ => 2,
        };
        self.job.cmds.push(cmd);
        // room for a wait, the gather after it and the part's last
        if self.tr.class != CLASS_GR3D || self.slots + 4 <= JOB_SLOTS {
            return;
        }
        // nothing in a gather yet: the cmds hold all words
        debug_assert_eq!(self.start, self.job.words.len());
        // OP_DONE, in the engine's class, which the kernel's waits go back to
        self.job
            .words
            .extend([0x2000_0001, 1 << 8 | self.tr.syncpt]);
        self.job.incrs += 1;
        self.start = self.job.words.len();
        self.job.cmds.push(Cmd::Gather(2));
        self.job.parts.push(Part {
            cmds: self.job.cmds.len(),
            incrs: self.all_incrs() - self.part_incrs,
        });
        self.part_incrs = self.all_incrs();
        self.slots = 0;
    }

    fn gather(&mut self, g: &Gather) -> Result<(), Errno> {
        self.words(g.words, g.relocs)?;
        // a gather of the job holds at most 16383 words, as do the blobs'
        self.end_gather();
        Ok(())
    }

    /// The words of a gather, or of a command list it fetches.
    fn words(&mut self, w: &[u32], relocs: &Relocs) -> Result<(), Errno> {
        self.job.words.reserve(w.len());
        // the next relocation's word, in order
        let mut next_reloc = relocs.keys().copied().peekable();
        let mut i = 0;
        while i < w.len() {
            let word = w[i];
            let op = word >> 28;
            let reg = (word >> 16) & 0xfff;
            i += 1;
            // the registers the opcode's data words go to
            let masked = |mask: u32| Regs {
                reg,
                len: mask.count_ones() as usize,
                mask: Some(mask),
                incr: false,
            };
            let regs = match op {
                // SETCLASS
                0 => {
                    let class = (word >> 6) & 0x3ff;
                    if class == CLASS_HOST1X {
                        self.end_gather();
                    } else if self.class == CLASS_HOST1X {
                        self.start = self.job.words.len();
                    }
                    self.class = class;
                    masked(word & 0x3f)
                }
                // INCR, NONINCR
                1 | 2 => Regs {
                    reg,
                    len: (word & 0xffff) as usize,
                    mask: None,
                    incr: op == 1,
                },
                // MASK
                3 => masked(word & 0xffff),
                // IMM: the data is in the opcode
                4 => {
                    if self.class == CLASS_HOST1X {
                        self.host1x(reg, word & 0xffff)?;
                    } else if is_addr_reg(self.class, reg) {
                        events::stream_imm_address(self.class, reg, word & 0xffff);
                        return Err(Errno::INVAL);
                    } else {
                        let imm = self.count_incr(reg, word & 0xffff);
                        let word = word & !0xffff | imm;
                        self.job.words.push(word);
                        if self.class == CLASS_GR3D {
                            self.mip
                                .write(&mut self.job, reg, word & 0xffff, true, None);
                            self.mip.flush(&mut self.job.words);
                        }
                        self.note(reg, word & 0xffff, None);
                        if !self.draw.regs.is_empty() {
                            self.end_draw();
                        }
                    }
                    continue;
                }
                // EXTEND: module locks
                14 => continue,
                _ => {
                    events::stream_opcode(self.class, word);
                    return Err(Errno::INVAL);
                }
            };
            let n = regs.len;
            if i + n > w.len() {
                events::stream_overrun(word);
                return Err(Errno::INVAL);
            }
            let data = &w[i..i + n];
            if self.class == CLASS_HOST1X {
                for (r, &data) in regs.iter().zip(data) {
                    self.host1x(r, data)?;
                }
            } else if self.class == CLASS_GR3D
                && op == 1
                && regs
                    .iter()
                    .zip(data)
                    .any(|(r, d)| GR3D_PSEQ_CMD.contains(&r) && d >> 28 == GR3D_PSEQ_FETCH)
            {
                // a register at a time, for fetches of command lists to go
                let regs: Vec<u32> = regs.iter().collect();
                let mut k = 0;
                while k < regs.len() {
                    let (r, data) = (regs[k], w[i + k]);
                    if k + 1 < regs.len()
                        && self.inline_fetch(r, data, w[i + k + 1], relocs.get(&(i + k + 1)))?
                    {
                        k += 2;
                        continue;
                    }
                    self.job.words.push(0x1000_0001 | r << 16);
                    self.data(r, data, relocs.get(&(i + k)))?;
                    k += 1;
                }
                self.mip.flush(&mut self.job.words);
            } else {
                if self.class == CLASS_GR3D && regs.any(is_shading_state) {
                    self.drain_after_draw();
                }
                self.job.words.push(word);
                // the data as it is, unless a word needs more
                while next_reloc.next_if(|&r| r < i).is_some() {}
                let by_word = self.prof.is_some()
                    || self.pseq_addr.is_some()
                    || next_reloc.peek().is_some_and(|&r| r < i + n)
                    || regs.any(|r| is_word_reg(self.class, r));
                if by_word {
                    for (k, (r, &data)) in regs.iter().zip(data).enumerate() {
                        self.data(r, data, relocs.get(&(i + k)))?;
                    }
                    self.mip.flush(&mut self.job.words);
                } else {
                    self.job.words.extend_from_slice(data);
                }
            }
            if self.class == CLASS_GR3D && regs.any(|r| GR3D_DRAW.contains(&r)) {
                self.drawn = true;
            }
            i += n;
            if !self.draw.regs.is_empty() {
                self.end_draw();
            }
        }
        Ok(())
    }

    /// Counts the blob's increments of the job's syncpoint, register 0 of
    /// the engines' classes, and gives the kernel's syncpoint ID for the
    /// blob's of such data.
    fn count_incr(&mut self, reg: u32, data: u32) -> u32 {
        if reg != 0 || self.class == CLASS_HOST1X {
            return data;
        }
        // INCR_SYNCPT has it in bits 7:0
        let data = data & !0xff | nvhost::kernel_syncpt(data & 0xff) & 0xff;
        if data & 0xff == self.tr.syncpt {
            self.incrs += 1;
        }
        data
    }

    /// Before shading state changes after a draw, unless the blob waited
    /// since: waits until the engine is done with the draw.
    ///
    /// The 3D engine applies programs, sequencer commands, constants and
    /// texture bindings as they come, while the last fragments of the draw
    /// before may still be shading: those then use the next draw's. The
    /// blob waits for its own increment first, mostly, but not always: GTK's
    /// icons and glyphs then had their last columns from the next texture.
    fn drain_after_draw(&mut self) {
        if !self.drawn {
            return;
        }
        self.drawn = false;
        // OP_DONE of the job's syncpoint, in the engine's class, and a wait
        // for it, through the kernel as the blob's relative waits
        self.job
            .words
            .extend([0x2000_0001, 1 << 8 | self.tr.syncpt]);
        self.job.incrs += 1;
        self.end_gather();
        self.push_cmd(Cmd::WaitRelative {
            syncpt: self.tr.syncpt,
            value: self.all_incrs(),
        });
    }

    /// Follows a draw with an increment of the profiling syncpoint, and
    /// describes it.
    fn end_draw(&mut self) {
        let Some(syncpt) = self.prof else {
            return;
        };
        // OP_DONE, in the engine's class
        self.job.words.extend([0x2000_0001, 1 << 8 | syncpt]);
        let d = std::mem::take(&mut self.draw.regs);
        let mut s = String::new();
        use std::fmt::Write;
        for (r, v) in &d {
            let _ = write!(s, "r{r:x}={v:x} ");
        }
        let _ = write!(
            s,
            "p={:x} up={} fetch={}",
            self.draw.params, self.draw.uploads, self.draw.fetches
        );
        for (r, t) in &self.draw.targets {
            let _ = write!(s, " {r:x}={t}");
            if (GR3D_TEX_ADDR..GR3D_TEX_ADDR + 16).contains(r) {
                let n = r - GR3D_TEX_ADDR;
                let d0 = self
                    .draw
                    .descs
                    .get(&(GR3D_TEX_DESC + 2 * n))
                    .copied()
                    .unwrap_or(0);
                let d1 = self
                    .draw
                    .descs
                    .get(&(GR3D_TEX_DESC + 2 * n + 1))
                    .copied()
                    .unwrap_or(0);
                let _ = write!(s, ":{d0:x}:{d1:x}");
            }
        }
        self.draw.uploads = 0;
        self.draw.fetches = 0;
        self.job.draws.push(s);
    }

    /// For [`prof`]: what a register write tells about the next draw.
    fn note(&mut self, reg: u32, data: u32, target: Option<String>) {
        if self.prof.is_none() || self.class != CLASS_GR3D {
            return;
        }
        match reg {
            r if GR3D_DRAW.contains(&r) => self.draw.regs.push((r, data)),
            GR3D_DRAW_PARAMS => self.draw.params = data,
            0x541 | 0x601 | 0x604 | 0x701 | 0x801 | 0x804 | 0x806 | 0x901 | 0x206 => {
                self.draw.uploads += 1
            }
            r if GR3D_PSEQ_CMD.contains(&r) && pseq_takes_addr(data) => self.draw.fetches += 1,
            r if (GR3D_TEX_DESC..GR3D_TEX_DESC + 32).contains(&r) => {
                self.draw.descs.insert(r, data);
            }
            r if (GR3D_TEX_ADDR..GR3D_TEX_ADDR + 16).contains(&r)
                || (GR3D_RT_ADDR..GR3D_RT_ADDR + 16).contains(&r) =>
            {
                match target {
                    Some(t) => self.draw.targets.insert(r, t),
                    None => self.draw.targets.remove(&r),
                };
            }
            _ => {}
        }
    }

    /// For a fragment sequencer fetch of a command list, which sets the
    /// sequencer's commands from memory, the list in its place: the
    /// addresses of the program fetches in it, which the sequencer repeats,
    /// are then in the job, where host1x relocates them.
    fn inline_fetch(
        &mut self,
        reg: u32,
        cmd: u32,
        addr: u32,
        reloc: Option<&(Arc<Handle>, u32, u32)>,
    ) -> Result<bool, Errno> {
        if self.pseq_inlining || !GR3D_PSEQ_CMD.contains(&reg) || cmd >> 28 != GR3D_PSEQ_FETCH {
            return Ok(false);
        }
        let n = (cmd & 0xffff) as usize;
        let target = match reloc {
            Some((h, offset, 0)) => Some((h.clone(), *offset)),
            Some(_) => None,
            None => nvmap::pinned(addr),
        };
        let Some((h, offset)) = target.filter(|_| n <= GR3D_PSEQ_LIST_MAX) else {
            return Ok(false);
        };
        let list = h.words(offset, n);
        if list.len() != n || !is_pseq_list(&list) {
            return Ok(false);
        }
        events::pseq_inline(h.id(), offset, n as u32);
        // inlined, the sequencer's commands no longer wait for the draws
        // before, as a fetch does
        self.drain_after_draw();
        self.pseq_inlining = true;
        let r = self.words(&list, &Relocs::new());
        self.pseq_inlining = false;
        r.map(|()| true)
    }

    /// A data word of a register of the engine.
    fn data(
        &mut self,
        reg: u32,
        data: u32,
        reloc: Option<&(Arc<Handle>, u32, u32)>,
    ) -> Result<(), Errno> {
        let word = self.job.words.len() as u32;
        let data = self.count_incr(reg, data);
        let is_pseq_addr = self.class == CLASS_GR3D && self.pseq_addr.take() == Some(reg);
        let is_addr = is_addr_reg(self.class, reg) || is_pseq_addr;
        let read_only =
            is_pseq_addr || self.class == CLASS_GR3D && matches!(reg, 0x100..=0x121 | 0x710..0x720);
        if self.class == CLASS_GR3D && GR3D_PSEQ_CMD.contains(&reg) && pseq_takes_addr(data) {
            self.pseq_addr = Some(reg + 1);
        }
        let reloc = match reloc {
            Some((h, offset, shift)) => Some({
                // TEMPORARY: debugging memory corruption
                let size = h.memory().map_or(0, |m| m.gem().size() as u32);
                events::reloc(self.class, reg, h.id(), *offset, size);
                Reloc {
                    target: Target::Handle(h.clone()),
                    offset: *offset,
                    shift: *shift,
                    word,
                    read_only,
                }
            }),
            None if !is_addr => None,
            None if data == 0 => Some(Reloc {
                target: Target::Scratch,
                offset: 0,
                shift: 0,
                word,
                read_only,
            }),
            None => match nvmap::pinned(data) {
                Some((h, offset)) => Some(Reloc {
                    target: Target::Handle(h),
                    offset,
                    shift: 0,
                    word,
                    read_only,
                }),
                None => {
                    events::stream_address(self.class, reg, data);
                    return Err(Errno::INVAL);
                }
            },
        };
        let data = if self.class == CLASS_GR3D {
            let addr = reloc.as_ref().and_then(|r| match &r.target {
                Target::Handle(h) => Some((h, r.offset)),
                Target::Scratch => None,
            });
            self.mip.write(&mut self.job, reg, data, false, addr)
        } else {
            data
        };
        if self.prof.is_some() {
            let target = reloc.as_ref().map(|r| match &r.target {
                Target::Handle(h) => format!(
                    "{}+{:#x}/{}",
                    h.id(),
                    r.offset,
                    h.memory().map_or(0, |m| m.gem().size())
                ),
                Target::Scratch => "scratch".into(),
            });
            self.note(reg, data, target);
        }
        self.job.words.push(data);
        self.job.relocs.extend(reloc);
        Ok(())
    }

    /// An absolute wait's value, counting our increments of the job's
    /// syncpoint when it waits for one of the blob's in the job. Of the
    /// bits in mask.
    fn absolute(&mut self, syncpt: u32, value: u32, mask: u32) -> u32 {
        let ahead = value.wrapping_sub(self.tr.start) & mask;
        if syncpt == self.tr.syncpt && (1..=self.incrs).contains(&ahead) {
            self.drawn = false;
            value.wrapping_add(self.job.incrs) & mask
        } else {
            value
        }
    }

    /// A host1x class method, taken out of the stream.
    fn host1x(&mut self, reg: u32, data: u32) -> Result<(), Errno> {
        // a syncpoint ID for waits, a wait base ID for the base methods
        let base = data >> 24;
        let syncpt = nvhost::kernel_syncpt(base);
        match reg {
            HOST1X_WAIT_SYNCPT => {
                let value = self.absolute(syncpt, data & 0xff_ffff, 0xff_ffff);
                self.push_cmd(Cmd::Wait { syncpt, value })
            }
            HOST1X_WAIT_SYNCPT_BASE if (data >> 16) & 0xff == self.tr.base => {
                match self.base.add(data & 0xffff) {
                    // relative waits are for the job's syncpoint only
                    Base::Relative(value) if syncpt == self.tr.syncpt => {
                        self.drawn = false;
                        self.push_cmd(Cmd::WaitRelative {
                            syncpt,
                            // counting our increments before
                            value: value.wrapping_add(self.job.incrs),
                        })
                    }
                    Base::Absolute(value) => {
                        let value = self.absolute(syncpt, value, u32::MAX);
                        self.push_cmd(Cmd::Wait { syncpt, value })
                    }
                    Base::Relative(_) => {
                        events::stream_relative_wait(syncpt);
                        return Err(Errno::INVAL);
                    }
                }
            }
            // the base is the first byte for these
            HOST1X_INCR_SYNCPT_BASE if base == self.tr.base => {
                self.base = self.base.add(data & 0xff_ffff)
            }
            HOST1X_LOAD_SYNCPT_BASE if base == self.tr.base => {
                self.base = Base::Absolute(data & 0xff_ffff)
            }
            _ => {
                events::stream_host1x_method(reg, data);
                return Err(Errno::INVAL);
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// NVHOOK_BENCH=DIR: translates the blobs' gathers dumped there (the
    /// *-rawN-CLASS.txt of NVHOOK_DUMP_DIR) NVHOOK_BENCH_ROUNDS times, and
    /// prints the time and a hash of the jobs, which a change of speed only
    /// must leave alone. Handles have no memory.
    #[test]
    #[ignore]
    fn bench() {
        use std::hash::{DefaultHasher, Hash, Hasher};
        let Some(dir) = std::env::var_os("NVHOOK_BENCH") else {
            return;
        };
        let rounds: usize = std::env::var("NVHOOK_BENCH_ROUNDS")
            .ok()
            .and_then(|s| s.parse().ok())
            .unwrap_or(5);
        let mut names: Vec<_> = std::fs::read_dir(&dir)
            .unwrap()
            .map(|e| e.unwrap().path())
            .filter(|p| p.to_string_lossy().contains("-raw"))
            .collect();
        names.sort();
        let mut handles: BTreeMap<u32, Arc<Handle>> = BTreeMap::new();
        // unrelocated addresses are made-up pin addresses, of any handle
        let pinned = nvmap::test_handle(1 << 20);
        nvmap::test_pin(0x4000_0000, 0x4000_0000, &pinned);
        // per submit: class, and the gathers' words and relocations
        type Submit = (u32, Vec<(Vec<u32>, Relocs)>);
        let submits: Vec<Submit> = names
            .iter()
            .map(|p| {
                let name = p.file_stem().unwrap().to_string_lossy().into_owned();
                let class = u32::from_str_radix(name.rsplit('-').next().unwrap(), 16).unwrap();
                let mut gathers: Vec<(Vec<u32>, Relocs)> = Vec::new();
                for line in std::fs::read_to_string(p).unwrap().lines() {
                    if line.starts_with('#') {
                        gathers.push(Default::default());
                        continue;
                    }
                    let (w, r) = gathers.last_mut().unwrap();
                    let (word, reloc) = line
                        .split_once('@')
                        .map_or((line, None), |(a, b)| (a, Some(b)));
                    if let Some(r2) = reloc {
                        let (h, o) = r2.split_once('+').unwrap();
                        let id: u32 = h.parse().unwrap();
                        let o = u32::from_str_radix(o.trim_start_matches("0x"), 16).unwrap();
                        let h = handles
                            .entry(id)
                            .or_insert_with(|| nvmap::test_handle(1 << 20));
                        r.insert(w.len(), (h.clone(), o, 0));
                    }
                    w.push(u32::from_str_radix(word, 16).unwrap());
                }
                (class, gathers)
            })
            .collect();
        // the job's syncpoint and wait base, from the blob's first wait on
        // the base: host1x's WAIT_SYNCPT_BASE, of one word
        let ids: Vec<(u32, u32)> = submits
            .iter()
            .map(|(_, g)| {
                let w: Vec<u32> = g.iter().flat_map(|(w, _)| w.iter().copied()).collect();
                w.windows(2)
                    .find(|p| p[0] & 0x0fff_ffff == 0x0009_0001 && matches!(p[0] >> 28, 1 | 2))
                    .map_or((8, 0), |p| (p[1] >> 24, p[1] >> 16 & 0xff))
            })
            .collect();
        let words: usize = submits
            .iter()
            .flat_map(|(_, g)| g.iter().map(|(w, _)| w.len()))
            .sum();
        let mut hash = DefaultHasher::new();
        let mut errors = 0;
        let t = std::time::Instant::now();
        for round in 0..rounds {
            let mut mips: BTreeMap<u32, MipPitch> = BTreeMap::new();
            for (i, (class, gathers)) in submits.iter().enumerate() {
                let tr = Translator {
                    class: *class,
                    syncpt: ids[i].0,
                    base: ids[i].1,
                    start: 100,
                };
                let g: Vec<Gather> = gathers
                    .iter()
                    .map(|(words, relocs)| Gather { words, relocs })
                    .collect();
                let job = tr.translate(&g, mips.entry(*class).or_default());
                if round > 0 {
                    continue;
                }
                match job {
                    Ok(job) => {
                        job.words.hash(&mut hash);
                        for r in &job.relocs {
                            let t = match &r.target {
                                Target::Handle(h) => h.id(),
                                Target::Scratch => 0,
                            };
                            (t, r.offset, r.shift, r.word).hash(&mut hash);
                        }
                        for c in &job.cmds {
                            match *c {
                                Cmd::Gather(n) => (0, n, 0),
                                Cmd::Wait { syncpt, value } => (1, syncpt, value),
                                Cmd::WaitRelative { syncpt, value } => (2, syncpt, value),
                            }
                            .hash(&mut hash);
                        }
                        for p in &job.parts {
                            (p.cmds, p.incrs).hash(&mut hash);
                        }
                        (job.incrs, job.repitch.len()).hash(&mut hash);
                    }
                    Err(e) => {
                        if errors < 3 {
                            eprintln!("submit {i}: {e:?}");
                        }
                        errors += 1;
                        e.raw_os_error().hash(&mut hash);
                    }
                }
            }
        }
        let per = t.elapsed() / rounds as u32;
        println!(
            "{} submits, {words} words, {errors} errors: {per:?} per round, {:.1} ns per word, hash {:016x}",
            submits.len(),
            per.as_nanos() as f64 / words as f64,
            hash.finish()
        );
    }

    /// The 3D blob's list of fragment sequencer commands for a program of
    /// 64 and 16 instructions, as it fetches it, and a program part.
    #[test]
    fn pseq_list() {
        let list = [
            0x1520_000a,
            0x1000_032a,
            0x4001_0010,
            0x2000_2040,
            0,
            0x1000_0100,
            0x4001_0cc8,
            0x2000_4010,
            0,
            0x4000_001c,
            0,
            0x1503_0001,
            0,
        ];
        assert!(is_pseq_list(&list));
        assert!(!is_pseq_list(&list[..12]));
        assert!(!is_pseq_list(&[0x1e22_0001, 0, 0x1603_0001, 0]));
    }

    /// The end of the blob's 3D context setup: a syncpoint increment once
    /// done, a wait for it through the base in host1x class, and back.
    #[test]
    fn host1x_wait_base() {
        let words = [
            0x0000_1800, // SETCLASS gr3d
            0x2000_0001, // NONINCR INCR_SYNCPT
            0x0000_0202, // op done, syncpoint 2
            0x0000_0040, // SETCLASS host1x
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0201_0001, // syncpoint 2, base 1, offset 1
            0x0000_1800, // SETCLASS gr3d
            0x1100_0001, // INCR 0x100, an address
            0x0000_0000,
        ];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
            start: 0,
        };
        let job = tr
            .translate(
                &[Gather {
                    words: &words,
                    relocs: &BTreeMap::new(),
                }],
                &mut MipPitch::default(),
            )
            .unwrap();
        assert_eq!(
            job.words,
            [0x1800, 0x2000_0001, 0x202, 0x1800, 0x1100_0001, 0]
        );
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Gather(3),
                Cmd::WaitRelative {
                    syncpt: 2,
                    value: 1
                },
                Cmd::Gather(3)
            ]
        ));
        assert!(matches!(
            job.relocs[..],
            [Reloc {
                target: Target::Scratch,
                word: 5,
                ..
            }]
        ));
    }

    /// Module locks go, a loaded base makes waits absolute.
    #[test]
    fn mlock_and_load_base() {
        let words = [
            0xe000_0001, // ACQUIRE_MLOCK 1
            0x0000_0040, // SETCLASS host1x
            0x200b_0001, // NONINCR LOAD_SYNCPT_BASE
            0x0100_0010, // base 1 = 16
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0701_0002, // syncpoint 7, base 1, offset 2
            0x0000_1800, // SETCLASS gr3d
            0xe100_0001, // RELEASE_MLOCK 1
        ];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
            start: 0,
        };
        let job = tr
            .translate(
                &[Gather {
                    words: &words,
                    relocs: &BTreeMap::new(),
                }],
                &mut MipPitch::default(),
            )
            .unwrap();
        assert_eq!(job.words, [0x1800]);
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Wait {
                    syncpt: 7,
                    value: 18
                },
                Cmd::Gather(1)
            ]
        ));
    }

    /// An incremented base keeps waits relative: labwc's draws, which hung
    /// the engine once their second wait passed at once.
    #[test]
    fn incr_base() {
        let words = [
            0x0000_0040, // SETCLASS host1x
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0501_0005, // syncpoint 5, base 1, offset 5
            0x200c_0001, // NONINCR INCR_SYNCPT_BASE
            0x0100_0005, // base 1 += 5
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0501_0001, // syncpoint 5, base 1, offset 1
            0x0000_1800, // SETCLASS gr3d
        ];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 5,
            base: 1,
            start: 0,
        };
        let job = tr
            .translate(
                &[Gather {
                    words: &words,
                    relocs: &BTreeMap::new(),
                }],
                &mut MipPitch::default(),
            )
            .unwrap();
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::WaitRelative {
                    syncpt: 5,
                    value: 5
                },
                Cmd::WaitRelative {
                    syncpt: 5,
                    value: 6
                },
                Cmd::Gather(1)
            ]
        ));
    }

    fn translate_gr3d(words: &[u32]) -> Job {
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
            start: 0,
        };
        tr.translate(
            &[Gather {
                words,
                relocs: &BTreeMap::new(),
            }],
            &mut MipPitch::default(),
        )
        .unwrap()
    }

    /// A program upload after a draw waits for the draw to be done.
    #[test]
    fn drain_after_draw() {
        let job = translate_gr3d(&[
            0x0000_1800, // SETCLASS gr3d
            0x1122_0002, // INCR draw
            0xcc00_0000,
            0x0050_0000,
            0x1206_0001, // INCR vertex program upload
            0x1234_5678,
            0x1206_0001, // and more of it, not waiting again
            0x1234_5678,
        ]);
        assert_eq!(
            job.words,
            [
                0x1800,
                0x1122_0002,
                0xcc00_0000,
                0x0050_0000,
                0x2000_0001, // NONINCR INCR_SYNCPT
                0x0000_0102, // op done, syncpoint 2
                0x1206_0001,
                0x1234_5678,
                0x1206_0001,
                0x1234_5678,
            ]
        );
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Gather(6),
                Cmd::WaitRelative {
                    syncpt: 2,
                    value: 1
                },
                Cmd::Gather(4)
            ]
        ));
        assert_eq!(job.incrs, 1);
    }

    /// A job with more waits than host1x's push buffer holds splits into
    /// parts that do fit, each ending with an increment, their relative
    /// waits from the part's start.
    #[test]
    fn split_job() {
        let mut words = vec![0x0000_1800];
        for _ in 0..200 {
            // a draw, and a program upload that waits for it
            words.extend([
                0x1122_0002,
                0xcc00_0000,
                0x0050_0000,
                0x1206_0001,
                0x1234_5678,
            ]);
        }
        let job = translate_gr3d(&words);
        // all but the last part
        assert_eq!(job.parts.len(), 1);
        // the drains', and the parts' last
        assert_eq!(job.incrs, 200 + job.parts.len() as u32);
        let mut cmd0 = 0;
        let mut incrs = 0;
        let ends = job.parts.iter().map(|p| (p.cmds, Some(p.incrs)));
        for (cmd1, part) in ends.chain([(job.cmds.len(), None)]) {
            let cmds = &job.cmds[cmd0..cmd1];
            let slots: u32 = cmds
                .iter()
                .map(|c| if let Cmd::Gather(_) = c { 1 } else { 2 })
                .sum();
            assert!(slots <= JOB_SLOTS);
            // a wait for each increment of the part so far
            let mut part_incrs = 0;
            for c in cmds {
                if let Cmd::WaitRelative { syncpt: 2, value } = *c {
                    part_incrs += 1;
                    assert_eq!(value, part_incrs);
                }
            }
            if let Some(n) = part {
                // and the last one's, which isn't waited for
                assert_eq!(n, part_incrs + 1);
                assert!(matches!(cmds.last(), Some(Cmd::Gather(2))));
            }
            incrs += part.unwrap_or(part_incrs);
            cmd0 = cmd1;
        }
        assert_eq!(incrs, job.incrs);
    }

    /// No wait is added where the blob waits itself, and the blob's waits
    /// count the increments added before.
    #[test]
    fn drain_and_blob_waits() {
        let job = translate_gr3d(&[
            0x0000_1800, // SETCLASS gr3d
            0x1122_0002, // INCR draw
            0xcc00_0000,
            0x0050_0000,
            0x1206_0001, // INCR vertex program upload: drained
            0x1234_5678,
            0x1122_0002, // INCR draw
            0xcc00_0000,
            0x0050_0000,
            0x2000_0001, // NONINCR INCR_SYNCPT
            0x0000_0202, // rd done, syncpoint 2: the blob's first
            0x0000_0040, // SETCLASS host1x
            0x2009_0001, // NONINCR WAIT_SYNCPT_BASE
            0x0201_0001, // syncpoint 2, base 1, offset 1
            0x0000_1800, // SETCLASS gr3d
            0x1206_0001, // INCR vertex program upload: the blob waited
            0x1234_5678,
        ]);
        assert!(matches!(
            job.cmds[..],
            [
                Cmd::Gather(6),
                Cmd::WaitRelative {
                    syncpt: 2,
                    value: 1
                },
                Cmd::Gather(_),
                Cmd::WaitRelative {
                    syncpt: 2,
                    value: 2
                },
                Cmd::Gather(_)
            ]
        ));
        assert_eq!(job.incrs, 1);
    }

    #[test]
    fn unrelocated_address() {
        let words = [0x1100_0001, 0x1234_5000];
        let tr = Translator {
            class: CLASS_GR3D,
            syncpt: 2,
            base: 1,
            start: 0,
        };
        assert!(
            tr.translate(
                &[Gather {
                    words: &words,
                    relocs: &BTreeMap::new()
                }],
                &mut MipPitch::default()
            )
            .is_err()
        );
    }
}
