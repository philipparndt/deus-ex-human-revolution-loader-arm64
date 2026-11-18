//! x86_64 -> AArch64 translator.
//!
//! Guest state while in translated code:
//! * rax..r15 live in host registers (GREG), the State pointer in x28;
//! * ZF/SF/OF are the host Z/N/V flags, the host C flag holds !CF (borrow
//!   sense, so cmp/sub/sbb map directly and x86 `be`/`a` are host `ls`/`hi`);
//! * PF is the parity of the low byte of x8 (PFR); AF is not tracked (0);
//! * everything else (xmm, mxcsr, x87, DF in flags) stays in State.
//!
//! Blocks are straight-line runs ending at a control transfer. Exits to a
//! known target leave through a patchable branch (chained to the target block
//! on first use); indirect exits go through a lookup table in translated code.
//! Instructions without a native translation call the interpreter (`helper`)
//! with the guest registers spilled to State.

use super::interp::{self, CODE_GEN, Engine, is_code};
use super::*;
use crate::a64::{Asm, Cond, Fixup};
use crate::codebuf::CodeBuf;
use crate::interp::Step;
use crate::state::Exit;
use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register, RflagsBits};
use std::cell::RefCell;
use std::collections::HashMap;
use std::mem::offset_of;
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};

#[path = "jit_sse.rs"]
mod sse;

/// Host registers of rax..r15.
const GREG: [u32; 16] = [9, 10, 11, 12, 13, 14, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27];
const ST: u32 = 28;
const PFR: u32 = 8;
const ZR: u32 = 31;
const T0: u32 = 0;
const T1: u32 = 1;
const T2: u32 = 2;
const T3: u32 = 3;
const T4: u32 = 4;
const T5: u32 = 5;
const T6: u32 = 6;
const T7: u32 = 7;
const TA: u32 = 16; // effective address
const TB: u32 = 17;

const O_GPR: u32 = offset_of!(State, gpr) as u32;
const O_RIP: u32 = offset_of!(State, rip) as u32;
const O_FLAGS: u32 = offset_of!(State, flags) as u32;
const O_FS: u32 = offset_of!(State, fs_base) as u32;
const O_GS: u32 = offset_of!(State, gs_base) as u32;
const O_PATCH: u32 = offset_of!(State, fault_addr) as u32;
const O_XMM: u32 = offset_of!(State, xmm) as u32;
const O_MXCSR: u32 = offset_of!(State, mxcsr) as u32;

/// Exit codes of translated code (enter's return value).
const X_LOOKUP: u32 = 0; // st.rip = next guest address
const X_PATCH: u32 = 1; // st.rip = target, st.fault_addr = branch to patch
const X_EXIT: u32 = 2; // + Exit (helper reported an exit)

/// Flags tracked natively.
const TR: u32 = RflagsBits::OF | RflagsBits::SF | RflagsBits::ZF | RflagsBits::CF | RflagsBits::PF;
const FCF: u32 = RflagsBits::CF;
const FPF: u32 = RflagsBits::PF;

const MAX_INSNS: usize = 96;
const CHUNK: usize = 128 << 20; // stays within b/bl range
const TABLE_BITS: u32 = 20;

// --- AArch64 encodings beyond a64.rs (sf = 64-bit) ------------------------------------------------

#[inline]
fn sfb(sf: bool) -> u32 {
    (sf as u32) << 31
}

const ADD: u32 = 0x0B00_0000;
const ADDS: u32 = 0x2B00_0000;
const SUB: u32 = 0x4B00_0000;
const SUBS: u32 = 0x6B00_0000;
const AND: u32 = 0x0A00_0000;
const ORR: u32 = 0x2A00_0000;
const EOR: u32 = 0x4A00_0000;
const ANDS: u32 = 0x6A00_0000;
const ORN: u32 = 0x2A20_0000;
const ADDI: u32 = 0x1100_0000;
const ADDSI: u32 = 0x3100_0000;
const SUBI: u32 = 0x5100_0000;
const SUBSI: u32 = 0x7100_0000;
const ANDI: u32 = 0x1200_0000;
const ORRI: u32 = 0x3200_0000;
const EORI: u32 = 0x5200_0000;
const ANDSI: u32 = 0x7200_0000;

/// Logical immediate field (N:immr:imms) for v, if encodable.
fn bitmask_imm(v: u64, sf: bool) -> Option<u32> {
    let v = if sf {
        v
    } else {
        let w = v & 0xffff_ffff;
        w | (w << 32)
    };
    if v == 0 || v == u64::MAX {
        return None;
    }
    let mut size = 64u32;
    while size > 2 {
        let half = size / 2;
        let m = (1u64 << half) - 1;
        if v & m != (v >> half) & m {
            break;
        }
        size = half;
    }
    let mask = if size == 64 { u64::MAX } else { (1u64 << size) - 1 };
    let elt = v & mask;
    let ones = elt.count_ones();
    let pat = (1u64 << ones) - 1;
    for r in 0..size {
        let rot = if r == 0 { elt } else { ((elt >> r) | (elt << (size - r))) & mask };
        if rot == pat {
            let immr = (size - r) % size;
            let imms = match size {
                64 | 32 => ones - 1,
                16 => 0x20 | (ones - 1),
                8 => 0x30 | (ones - 1),
                4 => 0x38 | (ones - 1),
                _ => 0x3c | (ones - 1),
            };
            let n = (size == 64) as u32;
            return Some((n << 22) | (immr << 16) | (imms << 10));
        }
    }
    None
}

fn cond_of(m: Mnemonic) -> Option<Cond> {
    use Mnemonic::*;
    Some(match m {
        Jo | Seto | Cmovo => Cond::Vs,
        Jno | Setno | Cmovno => Cond::Vc,
        Jb | Setb | Cmovb => Cond::Lo,
        Jae | Setae | Cmovae => Cond::Hs,
        Je | Sete | Cmove => Cond::Eq,
        Jne | Setne | Cmovne => Cond::Ne,
        Jbe | Setbe | Cmovbe => Cond::Ls,
        Ja | Seta | Cmova => Cond::Hi,
        Js | Sets | Cmovs => Cond::Mi,
        Jns | Setns | Cmovns => Cond::Pl,
        Jl | Setl | Cmovl => Cond::Lt,
        Jge | Setge | Cmovge => Cond::Ge,
        Jle | Setle | Cmovle => Cond::Le,
        Jg | Setg | Cmovg => Cond::Gt,
        _ => return None,
    })
}

fn gidx(r: Register) -> usize {
    (r.full_register() as usize).wrapping_sub(Register::RAX as usize)
}
fn is_gpr64_family(r: Register) -> bool {
    r.is_gpr() && gidx(r) < 16
}
fn hreg(r: Register) -> u32 {
    GREG[gidx(r)]
}
fn is_hi8(r: Register) -> bool {
    matches!(r, Register::AH | Register::BH | Register::CH | Register::DH)
}

/// Flags an instruction certainly overwrites (shifts by a count that may be 0 leave them alone).
fn kills(insn: &Instruction) -> u32 {
    use Mnemonic::*;
    match insn.mnemonic() {
        Shl | Shr | Sar | Sal | Rol | Ror | Rcl | Rcr | Shld | Shrd => {
            let ci = insn.op_count() - 1;
            if insn.op_kind(ci) == OpKind::Immediate8 {
                let mask = if op_size(insn, 0) == 8 { 63 } else { 31 };
                if insn.immediate(ci) as u32 & mask != 0 {
                    return insn.rflags_modified();
                }
                return 0;
            }
            if ci == 0 {
                return insn.rflags_modified(); // shift by 1
            }
            0
        }
        _ => insn.rflags_modified(),
    }
}

/// Tracked flags that instructions after insns[i] may read before overwriting.
fn live_after(insns: &[Instruction], i: usize) -> u32 {
    let mut need = TR;
    let mut live = 0;
    for j in insns.iter().skip(i + 1) {
        live |= j.rflags_read() & need;
        need &= !kills(j);
        if need == 0 {
            return live;
        }
    }
    live | need
}

use super::interp::op_size as op_size_bytes;
fn op_size(insn: &Instruction, i: u32) -> u32 {
    op_size_bytes(insn, i)
}

/// DX64_JIT_OFF=all or Mnemonic+Mnemonic: interpret these (bisecting translation bugs).
fn jit_off(m: Mnemonic) -> bool {
    static OFF: std::sync::OnceLock<(bool, Vec<String>)> = std::sync::OnceLock::new();
    let (all, list) = OFF.get_or_init(|| match std::env::var("DX64_JIT_OFF") {
        Ok(v) if v == "all" => (true, Vec::new()),
        Ok(v) => (false, v.split('+').map(|s| s.to_string()).collect()),
        Err(_) => (false, Vec::new()),
    });
    *all || (!list.is_empty() && list.iter().any(|x| *x == format!("{:?}", m)))
}

// --- shared state --------------------------------------------------------------------------------

/// Routine addresses within a code chunk.
#[derive(Clone, Copy)]
struct Routines {
    enter: usize,
    exit: usize,
    lookup: usize,
    exit_patch: usize,
    helper: usize,
}

struct Chunk {
    cb: CodeBuf,
    r: Routines,
}

struct Shared {
    chunks: Vec<Chunk>,
    map: AddrMap<u64>, // rip -> header [rip, code] (as published in the lookup table)
    generation: u64,
    insns: Vec<Box<[Instruction]>>,
}

static SHARED: Mutex<Option<Shared>> = Mutex::new(None);

/// TSO with RCpc loads (ldapr) and release stores (stlr) instead of ldr + dmb ishld
/// and dmb ishst + str for GPR accesses (DX64_TSO_RCPC=0 for the barriers).
fn tso_rcpc() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("DX64_TSO_RCPC").map(|v| v != "0").unwrap_or(true))
}

/// Direct host calls save only the guest registers the x86 ABI keeps across a
/// call and that live in host caller-saved registers (DX64_LEAN_DIRECT=0: all).
fn lean_direct() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("DX64_LEAN_DIRECT").map(|v| v != "0").unwrap_or(true))
}

/// Inline table probes at indirect jumps (DX64_NOINLINE_LOOKUP=1 turns them off).
fn inline_lookup() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("DX64_NOINLINE_LOOKUP").is_none())
}

// Translation statistics for the host profiler (DX64_PROF): blocks translated,
// nanoseconds spent translating, nanoseconds spent waiting for the SHARED lock.
static ST_BLOCKS: AtomicU64 = AtomicU64::new(0);
static ST_TR_NS: AtomicU64 = AtomicU64::new(0);
static ST_LOCK_NS: AtomicU64 = AtomicU64::new(0);
static ST_MAX_NS: AtomicU64 = AtomicU64::new(0);

/// Write "host_code rip" hex lines for every translated block to `path` (C string);
/// the host profiler calls it on request (DX64_JITDUMP). Block ends are implied
/// by the next block's start.
#[unsafe(no_mangle)]
pub extern "C" fn dx64_jit_dump(path: *const std::os::raw::c_char) -> i32 {
    use std::io::Write;
    let p = unsafe { std::ffi::CStr::from_ptr(path) }.to_string_lossy().into_owned();
    let pairs: Vec<(u64, u64)> = {
        let g = SHARED.lock().unwrap();
        let Some(s) = g.as_ref() else { return 0 };
        s.map.iter().map(|(&rip, &hdr)| (unsafe { *(hdr as *const u64).add(1) }, rip)).collect()
    };
    let Ok(f) = std::fs::File::create(&p) else { return -1 };
    let mut w = std::io::BufWriter::new(f);
    for (h, r) in &pairs {
        let _ = writeln!(w, "{:x} {:x}", h, r);
    }
    pairs.len() as i32
}

/// Guest rip of the translated block that contains host address `pc` (0 if none);
/// for the hang dump. Linear over the block map, only used on request.
#[unsafe(no_mangle)]
pub extern "C" fn dx64_jit_lookup(pc: u64) -> u64 {
    let g = match SHARED.try_lock() {
        Ok(g) => g,
        Err(_) => return 0, // a suspended thread may hold it
    };
    let Some(s) = g.as_ref() else { return 0 };
    let mut best = (0u64, 0u64);
    for (&rip, &hdr) in s.map.iter() {
        let h = unsafe { *(hdr as *const u64).add(1) };
        if h <= pc && h > best.0 {
            best = (h, rip);
        }
    }
    if pc - best.0 < 65536 { best.1 } else { 0 }
}

#[unsafe(no_mangle)]
pub extern "C" fn dx64_jit_stats(out: *mut u64) {
    unsafe {
        *out = ST_BLOCKS.load(Ordering::Relaxed);
        *out.add(1) = ST_TR_NS.load(Ordering::Relaxed);
        *out.add(2) = ST_LOCK_NS.load(Ordering::Relaxed);
        *out.add(3) = ST_MAX_NS.swap(0, Ordering::Relaxed);
    }
}

/// Multiplicative hasher for u64 keys (guest addresses): SipHash dominated block lookups.
#[derive(Default, Clone, Copy)]
struct AddrHasher(u64);
impl std::hash::Hasher for AddrHasher {
    fn finish(&self) -> u64 {
        self.0
    }
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.0 = (self.0.rotate_left(5) ^ b as u64).wrapping_mul(0x51_7cc1_b727_220a_95);
        }
    }
    fn write_u64(&mut self, v: u64) {
        self.0 = (v ^ (v >> 29)).wrapping_mul(0x9e37_79b9_7f4a_7c15);
    }
}
type AddrMap<V> = HashMap<u64, V, std::hash::BuildHasherDefault<AddrHasher>>;
static TABLE_PTR: AtomicU64 = AtomicU64::new(0);
/// Address of the bridge's tlv_get_addr special (inlined by the lookup routine).
pub static TLV_THUNK: AtomicU64 = AtomicU64::new(1);
/// The bridge's objc_msgSend special and the host's objc_msgSend.
pub static MSGSEND: AtomicU64 = AtomicU64::new(1);
pub static MSGSEND_HOST: AtomicU64 = AtomicU64::new(0);
/// (class, selector) pairs whose sends need only the generic argument mapping:
/// translated code calls the host objc_msgSend for them directly.
static OBJC_PTR: AtomicU64 = AtomicU64::new(0);
static OBJC_DUMMY: [u64; 2] = [1, 1];
fn objc_hash(cls: u64, sel: u64) -> usize {
    let x = cls ^ sel;
    ((x ^ (x >> 16)) & ((1 << TABLE_BITS) - 1)) as usize
}
pub fn add_objc_fast(cls: u64, sel: u64) {
    let mut g = SHARED.lock().unwrap();
    if g.is_none() {
        *g = Some(Shared::new());
    }
    let pair: &'static [u64; 2] = Box::leak(Box::new([cls, sel]));
    let p = OBJC_PTR.load(Ordering::Acquire) as *const AtomicU64;
    unsafe { &*p.add(objc_hash(cls, sel)) }.store(pair.as_ptr() as u64, Ordering::Release);
}

/// Host functions guest code may call directly (same hash as TABLE; 0 = empty).
static DIRECT_PTR: AtomicU64 = AtomicU64::new(0);

/// Allow direct calls from translated code to a host function whose calls need
/// nothing beyond the generic argument mapping (registered by the bridge).
pub fn add_direct(target: u64) {
    let mut g = SHARED.lock().unwrap();
    if g.is_none() {
        *g = Some(Shared::new());
    }
    let p = DIRECT_PTR.load(Ordering::Acquire) as *const AtomicU64;
    unsafe { &*p.add(table_hash(target)) }.store(target, Ordering::Release);
}
static DUMMY: [u64; 2] = [1, 0];
static ENTER: std::sync::OnceLock<usize> = std::sync::OnceLock::new();

fn table() -> &'static [AtomicU64] {
    let p = TABLE_PTR.load(Ordering::Acquire);
    unsafe { std::slice::from_raw_parts(p as *const AtomicU64, 1 << TABLE_BITS) }
}
fn table_hash(rip: u64) -> usize {
    ((rip ^ (rip >> 16)) & ((1 << TABLE_BITS) - 1)) as usize
}
fn table_clear() {
    for e in table() {
        e.store(DUMMY.as_ptr() as u64, Ordering::Relaxed);
    }
}

thread_local! {
    static HELPER_ENG: RefCell<Engine> = RefCell::new(Engine::new(0, 0));
}

/// Interpreter fallback for one instruction (called from the helper routine
/// with all guest registers and flags in State). 0 = next, 1 = jump (st.rip),
/// X_EXIT + exit otherwise.
/// DX64_HELPER_STATS=<seconds>: count interpreted instructions per mnemonic and
/// print the most frequent ones periodically (what to translate next).
static HSTATS: [AtomicU64; 2048] = [const { AtomicU64::new(0) }; 2048];
static HSTATS_ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
fn hstats_on() -> bool {
    *HSTATS_ON.get_or_init(|| {
        let Ok(v) = std::env::var("DX64_HELPER_STATS") else { return false };
        let secs: u64 = v.parse().unwrap_or(15);
        std::thread::spawn(move || {
            let mut prev = vec![0u64; 2048];
            loop {
                std::thread::sleep(std::time::Duration::from_secs(secs));
                let mut v: Vec<(u64, usize)> = (0..2048)
                    .map(|i| {
                        let n = HSTATS[i].load(Ordering::Relaxed);
                        let d = n - prev[i];
                        prev[i] = n;
                        (d, i)
                    })
                    .filter(|x| x.0 > 0)
                    .collect();
                v.sort_by(|a, b| b.cmp(a));
                let total: u64 = v.iter().map(|x| x.0).sum();
                let mut line = format!("[helper] {} interpreted:", total);
                for (n, i) in v.iter().take(40) {
                    let m: Mnemonic = unsafe { std::mem::transmute(*i as u16) };
                    line += &format!(" {:?}={}", m, n);
                }
                eprintln!("{}", line);
            }
        });
        true
    })
}

extern "C" fn helper(st: *mut State, insn: *const Instruction) -> u32 {
    let (st, insn) = unsafe { (&mut *st, &*insn) };
    if hstats_on() {
        if HSTATS[(insn.mnemonic() as usize) & 2047].fetch_add(1, Ordering::Relaxed) == 0 {
            use iced_x86::Formatter;
            let mut t = String::new();
            iced_x86::IntelFormatter::new().format(insn, &mut t);
            eprintln!("[helper] first {:?}: {} at {:#x}", insn.mnemonic(), t, insn.ip());
        }
    }
    // guest code can run from pthread TLS destructors after Rust's thread locals are gone
    let r = match HELPER_ENG.try_with(|e| interp::exec(&mut e.borrow_mut(), st, insn)) {
        Ok(r) => r,
        Err(_) => interp::exec(&mut Engine::new(0, 0), st, insn),
    };
    match r {
        Ok(Step::Next) => 0,
        Ok(Step::Jump) => 1,
        Err(e) => {
            st.fault_rip = insn.ip();
            st.rip = insn.ip();
            st.exit_reason = e as u32;
            X_EXIT + e as u32
        }
    }
}

// --- code emission -------------------------------------------------------------------------------

struct Em {
    a: Asm,
    base: usize,
}

impl Em {
    fn e(&mut self, w: u32) {
        self.a.emit(w)
    }
    fn here(&self) -> usize {
        self.base + self.a.pos() * 4
    }
    fn rr(&mut self, op: u32, sf: bool, rd: u32, rn: u32, rm: u32) {
        self.e(op | sfb(sf) | (rm << 16) | (rn << 5) | rd)
    }
    fn rr_sh(&mut self, op: u32, sf: bool, rd: u32, rn: u32, rm: u32, sht: u32, amt: u32) {
        self.e(op | sfb(sf) | (sht << 22) | (rm << 16) | (amt << 10) | (rn << 5) | rd)
    }
    fn ri(&mut self, op: u32, sf: bool, rd: u32, rn: u32, imm12: u32, sh12: bool) {
        self.e(op | sfb(sf) | ((sh12 as u32) << 22) | (imm12 << 10) | (rn << 5) | rd)
    }
    fn mov(&mut self, sf: bool, rd: u32, rm: u32) {
        self.rr(ORR, sf, rd, ZR, rm)
    }
    fn movi(&mut self, rd: u32, v: u64) {
        self.a.mov_x_imm(rd, v)
    }
    /// rd = rn + v (64-bit, no flags); rn may equal rd. Uses TB for large v.
    fn add_imm(&mut self, rd: u32, rn: u32, v: i64) {
        if v == 0 {
            if rd != rn {
                self.mov(true, rd, rn);
            }
            return;
        }
        let (op, u) = if v > 0 { (ADDI, v as u64) } else { (SUBI, v.unsigned_abs()) };
        if u < 4096 {
            self.ri(op, true, rd, rn, u as u32, false);
        } else if u & 0xfff == 0 && u < (1 << 24) {
            self.ri(op, true, rd, rn, (u >> 12) as u32, true);
        } else {
            self.movi(TB, v as u64);
            self.rr(ADD, true, rd, rn, TB);
        }
    }
    fn ubfm(&mut self, sf: bool, rd: u32, rn: u32, immr: u32, imms: u32) {
        self.e(0x5300_0000 | sfb(sf) | ((sf as u32) << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd)
    }
    fn sbfm(&mut self, sf: bool, rd: u32, rn: u32, immr: u32, imms: u32) {
        self.e(0x1300_0000 | sfb(sf) | ((sf as u32) << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd)
    }
    fn bfm(&mut self, sf: bool, rd: u32, rn: u32, immr: u32, imms: u32) {
        self.e(0x3300_0000 | sfb(sf) | ((sf as u32) << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd)
    }
    fn ubfx(&mut self, sf: bool, rd: u32, rn: u32, lsb: u32, width: u32) {
        self.ubfm(sf, rd, rn, lsb, lsb + width - 1)
    }
    fn sbfx(&mut self, sf: bool, rd: u32, rn: u32, lsb: u32, width: u32) {
        self.sbfm(sf, rd, rn, lsb, lsb + width - 1)
    }
    fn bfi(&mut self, rd: u32, rn: u32, lsb: u32, width: u32) {
        self.bfm(true, rd, rn, (64 - lsb) % 64, width - 1)
    }
    fn lsl(&mut self, sf: bool, rd: u32, rn: u32, sh: u32) {
        let n = if sf { 64 } else { 32 };
        self.ubfm(sf, rd, rn, (n - sh) % n, n - 1 - sh)
    }
    fn lsr(&mut self, sf: bool, rd: u32, rn: u32, sh: u32) {
        let n = if sf { 64 } else { 32 };
        self.ubfm(sf, rd, rn, sh, n - 1)
    }
    fn asr(&mut self, sf: bool, rd: u32, rn: u32, sh: u32) {
        let n = if sf { 64 } else { 32 };
        self.sbfm(sf, rd, rn, sh, n - 1)
    }
    fn shiftv(&mut self, op: u32, sf: bool, rd: u32, rn: u32, rm: u32) {
        self.e(0x1AC0_2000 | sfb(sf) | (rm << 16) | (op << 10) | (rn << 5) | rd)
    }
    fn madd(&mut self, sf: bool, rd: u32, rn: u32, rm: u32, ra: u32) {
        self.e(0x1B00_0000 | sfb(sf) | (rm << 16) | (ra << 10) | (rn << 5) | rd)
    }
    fn csel(&mut self, sf: bool, rd: u32, rn: u32, rm: u32, c: Cond) {
        self.e(0x1A80_0000 | sfb(sf) | (rm << 16) | ((c as u32) << 12) | (rn << 5) | rd)
    }
    fn cset(&mut self, rd: u32, c: Cond) {
        self.e(0x1A80_0400 | (ZR << 16) | ((c.invert() as u32) << 12) | (ZR << 5) | rd)
    }
    fn cfinv(&mut self) {
        self.e(0xD500_401F)
    }
    /// Copy bit 0 of xn into the host C flag.
    fn rmif_c(&mut self, xn: u32) {
        self.e(0xBA00_0400 | (63 << 15) | (xn << 5) | 2)
    }
    fn mrs_nzcv(&mut self, rt: u32) {
        self.e(0xD53B_4200 | rt)
    }
    fn msr_nzcv(&mut self, rt: u32) {
        self.e(0xD51B_4200 | rt)
    }
    /// ldr/str with unsigned scaled offset 0 (size 0..3 = 1..8 bytes).
    fn ldr(&mut self, size: u32, rt: u32, rn: u32, off: u32) {
        self.e(0x3940_0000 | (size << 30) | ((off >> size) << 10) | (rn << 5) | rt)
    }
    fn str(&mut self, size: u32, rt: u32, rn: u32, off: u32) {
        self.e(0x3900_0000 | (size << 30) | ((off >> size) << 10) | (rn << 5) | rt)
    }
    /// Sign-extending load to 64 bits (size 0..2).
    fn ldrs(&mut self, size: u32, rt: u32, rn: u32) {
        self.e(0x3980_0000 | (size << 30) | (rn << 5) | rt)
    }
    fn stp(&mut self, a: u32, b: u32, rn: u32, off: u32) {
        self.e(0xA900_0000 | (((off / 8) & 0x7f) << 15) | (b << 10) | (rn << 5) | a)
    }
    fn ldp(&mut self, a: u32, b: u32, rn: u32, off: u32) {
        self.e(0xA940_0000 | (((off / 8) & 0x7f) << 15) | (b << 10) | (rn << 5) | a)
    }
    /// str xt, [xn, #-8]!
    fn push_x(&mut self, rt: u32, rn: u32) {
        self.e(0xF800_0C00 | ((-8i32 as u32 & 0x1ff) << 12) | (rn << 5) | rt)
    }
    /// ldr xt, [xn], #8
    fn pop_x(&mut self, rt: u32, rn: u32) {
        self.e(0xF840_0400 | ((8 & 0x1ff) << 12) | (rn << 5) | rt)
    }
    fn dmb_ld(&mut self) {
        self.e(0xD503_39BF)
    }
    fn dmb_st(&mut self) {
        self.e(0xD503_3ABF)
    }
    /// LSE atomic (op: LDADD 0x0000, LDCLR 0x1000, LDEOR 0x2000, LDSET 0x3000, SWP 0x8000), acquire+release.
    fn atomic(&mut self, op: u32, size: u32, rs: u32, rt: u32, rn: u32) {
        self.e(0x38E0_0000 | op | (size << 30) | (rs << 16) | (rn << 5) | rt)
    }
    fn casal(&mut self, size: u32, rs: u32, rt: u32, rn: u32) {
        self.e(0x08E0_FC00 | (size << 30) | (rs << 16) | (rn << 5) | rt)
    }
    fn b_abs(&mut self, target: usize) {
        let off = (target as i64 - self.here() as i64) / 4;
        self.e(0x1400_0000 | (off as u32 & 0x03ff_ffff))
    }
    fn bl_abs(&mut self, target: usize) {
        let off = (target as i64 - self.here() as i64) / 4;
        self.e(0x9400_0000 | (off as u32 & 0x03ff_ffff))
    }
    /// adr rd, position (instruction index within this code)
    fn adr_pos(&mut self, rd: u32, pos: usize) {
        let off = (pos as i64 - self.a.pos() as i64) * 4;
        let o = off as u32;
        self.e(0x1000_0000 | ((o & 3) << 29) | (((o >> 2) & 0x7ffff) << 5) | rd)
    }
    /// x86 parity of the low byte of PFR: bit 0 of rd = 1 if odd (PF = 0).
    fn parity_odd(&mut self, rd: u32) {
        self.rr_sh(EOR, false, rd, PFR, PFR, 1, 4);
        self.rr_sh(EOR, false, rd, rd, rd, 1, 2);
        self.rr_sh(EOR, false, rd, rd, rd, 1, 1);
    }

    // Guest register file <-> State
    fn spill(&mut self) {
        for i in (0..16).step_by(2) {
            self.stp(GREG[i], GREG[i + 1], ST, O_GPR + i as u32 * 8);
        }
        // xmm0..15 = v16..v31 -> State.xmm (stp q)
        for k in 0..8u32 {
            let t = 16 + 2 * k;
            self.e(0xAD00_0000 | (((O_XMM + k * 32) / 16) << 15) | ((t + 1) << 10) | (ST << 5) | t);
        }
    }
    fn reload(&mut self) {
        for i in (0..16).step_by(2) {
            self.ldp(GREG[i], GREG[i + 1], ST, O_GPR + i as u32 * 8);
        }
        for k in 0..8u32 {
            let t = 16 + 2 * k;
            self.e(0xAD40_0000 | (((O_XMM + k * 32) / 16) << 15) | ((t + 1) << 10) | (ST << 5) | t);
        }
    }
    /// NZCV + PFR -> st.flags (uses x1..x5).
    fn flags_out(&mut self) {
        self.mrs_nzcv(1);
        self.ubfx(false, 2, 1, 29, 1);
        self.e(0x5200_0042); // eor w2, w2, #1 (CF = !C)
        self.ubfx(false, 3, 1, 30, 2); // Z, N
        self.rr_sh(ORR, false, 2, 2, 3, 0, 6);
        self.ubfx(false, 3, 1, 28, 1); // V
        self.rr_sh(ORR, false, 2, 2, 3, 0, 11);
        self.parity_odd(3);
        self.e(0x1200_0063); // and w3, w3, #1
        self.e(0x5200_0063); // eor w3, w3, #1
        self.rr_sh(ORR, false, 2, 2, 3, 0, 2);
        self.ldr(2, 4, ST, O_FLAGS);
        self.a.mov_w_imm(5, 0x8c5); // AF is left as it is
        self.rr(0x0A20_0000, false, 4, 4, 5); // bic
        self.rr(ORR, false, 4, 4, 2);
        self.str(2, 4, ST, O_FLAGS);
    }
    /// st.flags -> NZCV + PFR (uses x1..x3).
    fn flags_in(&mut self) {
        self.ldr(2, 1, ST, O_FLAGS);
        self.ubfx(false, 2, 1, 6, 2); // Z, N
        self.lsl(false, 2, 2, 30);
        self.ubfx(false, 3, 1, 0, 1);
        self.e(0x5200_0063); // eor w3, w3, #1
        self.rr_sh(ORR, false, 2, 2, 3, 0, 29);
        self.ubfx(false, 3, 1, 11, 1);
        self.rr_sh(ORR, false, 2, 2, 3, 0, 28);
        self.msr_nzcv(2);
        self.ubfx(false, PFR, 1, 2, 1);
        self.e(0x5200_0000 | (PFR << 5) | PFR); // eor w8, w8, #1
    }
}

/// Emit the shared routines at the start of a chunk.
fn build_routines(cb: &mut CodeBuf) -> Routines {
    let base = cb.next_addr();
    let mut m = Em { a: Asm::new(), base };
    let mut r = Routines { enter: 0, exit: 0, lookup: 0, exit_patch: 0, helper: 0 };

    // enter(st: x0, code: x1) -> w0
    r.enter = m.here();
    m.e(0xA9BA_7BFD); // stp x29, x30, [sp, #-96]!
    m.e(0x9100_03FD); // mov x29, sp
    m.stp(19, 20, 31, 16);
    m.stp(21, 22, 31, 32);
    m.stp(23, 24, 31, 48);
    m.stp(25, 26, 31, 64);
    m.stp(27, 28, 31, 80);
    m.mov(true, ST, 0);
    m.mov(true, TA, 1);
    m.reload();
    m.flags_in();
    m.e(0xD61F_0000 | (TA << 5)); // br x16

    // exit(w0 = code)
    r.exit = m.here();
    m.spill();
    m.flags_out();
    m.ldp(19, 20, 31, 16);
    m.ldp(21, 22, 31, 32);
    m.ldp(23, 24, 31, 48);
    m.ldp(25, 26, 31, 64);
    m.ldp(27, 28, 31, 80);
    m.e(0xA8C6_7BFD); // ldp x29, x30, [sp], #96
    m.e(0xD65F_03C0); // ret

    // lookup(x0 = guest target): no flags touched
    r.lookup = m.here();
    let lit_pos = m.a.pos();
    m.e(0x5800_0000 | 1); // ldr x1, table literal (patched below)
    m.rr_sh(EOR, true, 2, 0, 0, 1, 16);
    m.e(ANDI | sfb(true) | bitmask_imm((1 << TABLE_BITS) - 1, true).unwrap() | (2 << 5) | 2);
    m.e(0xF862_7823); // ldr x3, [x1, x2, lsl #3]
    m.ldp(4, 5, 3, 0); // x4 = rip, x5 = code
    m.rr(EOR, true, 4, 4, 0);
    let miss = m.a.emit_fixup19(0xB500_0000 | 4); // cbnz x4
    m.e(0xD61F_0000 | (5 << 5)); // br x5
    m.a.bind(miss);
    // a host function registered for direct calls (add_direct)?
    let dlit_pos = m.a.pos();
    m.e(0x5800_0000 | 1); // ldr x1, direct table literal
    m.e(0xF862_7823); // ldr x3, [x1, x2, lsl #3]
    m.rr(EOR, true, 3, 3, 0);
    let direct = m.a.emit_fixup19(0xB400_0000 | 3); // cbz x3
    // the bridge's tlv_get_addr thunk?
    let tlit_pos = m.a.pos();
    m.e(0x5800_0000 | 1); // ldr x1, &TLV_THUNK literal
    m.ldr(3, 1, 1, 0);
    m.rr(EOR, true, 1, 1, 0);
    let tlv = m.a.emit_fixup19(0xB400_0000 | 1); // cbz x1
    // objc_msgSend with a registered (class, selector)?
    let olit_pos = m.a.pos();
    m.e(0x5800_0000 | 1); // ldr x1, &MSGSEND literal
    m.ldr(3, 1, 1, 0);
    m.rr(EOR, true, 1, 1, 0);
    let objc = m.a.emit_fixup19(0xB400_0000 | 1); // cbz x1
    let slow = m.here();
    m.str(3, 0, ST, O_RIP);
    m.a.mov_w_imm(0, X_LOOKUP);
    m.b_abs(r.exit);

    // tlv_get_addr(rdi = {thunk, key, offset}): rax = pthread_getspecific(*key) + offset,
    // all other registers preserved; unallocated storage takes the bridge path.
    m.a.bind(tlv);
    let rdi = GREG[RDI];
    m.ldr(3, 1, rdi, 8);
    m.ldr(3, 1, 1, 0); // pthread key
    m.e(0xD53B_D060 | 2); // mrs x2, tpidrro_el0
    m.e(ANDI | sfb(true) | bitmask_imm(!7u64, true).unwrap() | (2 << 5) | 2);
    m.e(0xF861_7843); // ldr x3, [x2, x1, lsl #3]
    let off = (slow as i64 - m.here() as i64) / 4;
    m.e(0xB400_0000 | (((off as u32) & 0x7ffff) << 5) | 3); // cbz x3, slow
    m.ldr(3, 4, rdi, 16);
    m.rr(ADD, true, GREG[RAX], 3, 4);
    m.pop_x(T0, GREG[RSP]);
    m.b_abs(r.lookup);

    // objc fast send: receiver non-nil, not tagged; (isa, sel) in the table -> host objc_msgSend
    m.a.bind(objc);
    let rsi = GREG[RSI];
    let to_slow = |m: &mut Em, insn: u32| {
        let off = (slow as i64 - m.here() as i64) / 4;
        m.e(insn | (((off as u32) & 0x7ffff) << 5));
    };
    to_slow(&mut m, 0xB400_0000 | rdi); // cbz rdi, slow
    {
        let off = (slow as i64 - m.here() as i64) / 4;
        m.e(0xB7F8_0000 | (((off as u32) & 0x3fff) << 5) | rdi); // tbnz rdi, #63, slow
    }
    m.ldr(3, 1, rdi, 0);
    m.e(ANDI | sfb(true) | bitmask_imm(0x0000_000f_ffff_fff8, true).unwrap() | (1 << 5) | 1); // isa
    m.rr(EOR, true, 2, 1, rsi);
    m.rr_sh(EOR, true, 2, 2, 2, 1, 16);
    m.e(ANDI | sfb(true) | bitmask_imm((1 << TABLE_BITS) - 1, true).unwrap() | (2 << 5) | 2);
    let otab_pos = m.a.pos();
    m.e(0x5800_0000 | 3); // ldr x3, objc table literal
    m.e(0xF862_7863); // ldr x3, [x3, x2, lsl #3]
    m.ldp(4, 5, 3, 0);
    m.rr(EOR, true, 4, 4, 1);
    m.rr(EOR, true, 5, 5, rsi);
    m.rr(ORR, true, 4, 4, 5);
    to_slow(&mut m, 0xB500_0000 | 4); // cbnz x4, slow
    let mh_pos = m.a.pos();
    m.e(0x5800_0000); // ldr x0, &MSGSEND_HOST literal
    m.ldr(3, 0, 0, 0);
    let to_direct = m.a.b_fixup();

    // Direct host call (x0 = host function, guest return address at [rsp]): the
    // argument mapping of bridge_generic_call, then `ret` in the guest.
    m.a.bind(direct);
    m.a.bind(to_direct);
    let rsp = GREG[RSP];
    m.mov(true, TA, 0);
    // A host call is an x86 call: xmm registers and rax, rcx, rdx, rsi, rdi, r8-r11 are
    // not preserved for the caller. Guest registers in host callee-saved registers
    // (x19..x27) survive the call; only those in x9..x15 (rax..rsi) go to State,
    // where callbacks into the guest also find rsp.
    let lean = lean_direct();
    if lean {
        for i in (0..8).step_by(2) {
            m.stp(GREG[i], GREG[i + 1], ST, O_GPR + i as u32 * 8);
        }
    } else {
        m.spill();
    }
    for (i, g) in [RDI, RSI, RDX, RCX, 8, 9].into_iter().enumerate() {
        m.mov(true, i as u32, GREG[g]);
    }
    m.ldp(6, 7, rsp, 8);
    m.ri(SUBI, true, 31, 31, 64, false); // sub sp, sp, #64
    for k in 0..4u32 {
        m.ldp(TB, PFR, rsp, 24 + k * 16);
        m.stp(TB, PFR, 31, k * 16);
    }
    m.a.movz(true, PFR, 0, 0); // x8 = 0 (no indirect result)
    if lean {
        for k in 0..8u32 {
            m.e(0x4EA0_1C00 | ((16 + k) << 16) | ((16 + k) << 5) | k); // mov vk, v(16+k)
        }
    } else {
        for k in 0..4u32 {
            m.e(0xAD40_0000 | (((O_XMM + k * 32) / 16) << 15) | ((2 * k + 1) << 10) | (ST << 5) | (2 * k)); // ldp q
        }
    }
    m.e(0xD63F_0000 | (TA << 5)); // blr x16
    m.ri(ADDI, true, 31, 31, 64, false); // add sp, sp, #64
    if lean {
        m.e(0x4EA0_1C00 | (0 << 16) | (0 << 5) | 16); // mov v16, v0 (xmm0)
        m.e(0x4EA0_1C00 | (1 << 16) | (1 << 5) | 17); // mov v17, v1 (xmm1)
        for i in (0..8).step_by(2) {
            m.ldp(GREG[i], GREG[i + 1], ST, O_GPR + i as u32 * 8);
        }
    } else {
        m.e(0xAD00_0000 | ((O_XMM / 16) << 15) | (1 << 10) | (ST << 5)); // stp q0, q1, [x28, #xmm]
        m.reload();
    }
    m.mov(true, GREG[RAX], 0);
    m.mov(true, GREG[RDX], 1);
    m.pop_x(T0, rsp);
    m.b_abs(r.lookup);

    // exit_patch(x0 = target, x1 = branch site)
    r.exit_patch = m.here();
    m.str(3, 0, ST, O_RIP);
    m.str(3, 1, ST, O_PATCH);
    m.a.mov_w_imm(0, X_PATCH);
    m.b_abs(r.exit);

    // helper(x0 = &Instruction): interpreter fallback
    r.helper = m.here();
    m.e(0xA9BF_7BFD); // stp x29, x30, [sp, #-16]!
    m.e(0x9100_03FD); // mov x29, sp
    m.spill();
    m.mov(true, 6, 0);
    m.flags_out();
    m.mov(true, 1, 6);
    m.mov(true, 0, ST);
    let fn_lit = m.a.pos();
    m.e(0x5800_0000 | 2); // ldr x2, helper literal
    m.e(0xD63F_0000 | (2 << 5)); // blr x2
    m.mov(false, TB, 0);
    m.reload();
    m.flags_in();
    m.e(0xA8C1_7BFD); // ldp x29, x30, [sp], #16
    let nz = m.a.emit_fixup19(0x3500_0000 | TB); // cbnz w17
    m.e(0xD65F_03C0); // ret
    m.a.bind(nz);
    m.e(SUBI | (1 << 10) | (TB << 5) | 7); // sub w7, w17, #1
    let not_jump = m.a.emit_fixup19(0x3500_0000 | 7); // cbnz w7
    m.ldr(3, 0, ST, O_RIP);
    m.b_abs(r.lookup);
    m.a.bind(not_jump);
    m.mov(false, 0, TB);
    m.b_abs(r.exit);

    if std::env::var_os("DX64_ROUTINES").is_some() {
        eprintln!(
            "routines: enter +{:#x} exit +{:#x} lookup +{:#x} miss +{:#x} slow +{:#x} direct-call +{:#x} helper +{:#x} end +{:#x}",
            r.enter - base, r.exit - base, r.lookup - base, 0, slow - base, 0, r.helper - base, m.here() - base
        );
    }
    // literals (8-byte aligned)
    if m.a.pos() % 2 == 1 {
        m.e(0xD503_201F);
    }
    let lit_table = m.a.pos();
    let t = TABLE_PTR.load(Ordering::Relaxed);
    m.e(t as u32);
    m.e((t >> 32) as u32);
    let lit_helper = m.a.pos();
    let h = helper as *const () as usize as u64;
    m.e(h as u32);
    m.e((h >> 32) as u32);
    let lit_direct = m.a.pos();
    let d = DIRECT_PTR.load(Ordering::Relaxed);
    m.e(d as u32);
    m.e((d >> 32) as u32);
    let off = (lit_direct - dlit_pos) as u32;
    m.a.code[dlit_pos] |= (off & 0x7ffff) << 5;
    let lit_tlv = m.a.pos();
    let t = &TLV_THUNK as *const AtomicU64 as u64;
    m.e(t as u32);
    m.e((t >> 32) as u32);
    let off = (lit_tlv - tlit_pos) as u32;
    m.a.code[tlit_pos] |= (off & 0x7ffff) << 5;
    for (pos, val) in [
        (olit_pos, &MSGSEND as *const AtomicU64 as u64),
        (otab_pos, OBJC_PTR.load(Ordering::Relaxed)),
        (mh_pos, &MSGSEND_HOST as *const AtomicU64 as u64),
    ] {
        let lit = m.a.pos();
        m.e(val as u32);
        m.e((val >> 32) as u32);
        m.a.code[pos] |= (((lit - pos) as u32) & 0x7ffff) << 5;
    }
    let off = (lit_table - lit_pos) as u32;
    m.a.code[lit_pos] |= (off & 0x7ffff) << 5;
    let off = (lit_helper - fn_lit) as u32;
    m.a.code[fn_lit] |= (off & 0x7ffff) << 5;

    let p = cb.add(&m.a.code).expect("jit64: code buffer full") as usize;
    assert_eq!(p, base);
    r
}

// --- translator ----------------------------------------------------------------------------------

enum Src {
    Reg(u32),
    Imm(u64),
}

struct Tr<'a> {
    m: Em,
    r: Routines,
    /// (branch position, guest target) of exits to known targets
    exits: Vec<(Fixup, u64)>,
    /// misaligned atomic accesses branch here: interpret the instruction, then resume
    pending_slow: Vec<Fixup>,
    slows: Vec<(Fixup, *const Instruction, usize)>,
    /// 16-byte-crossing TSO accesses: (branch, store, size log2, rt, addr, signed, resume)
    ools: Vec<(Fixup, bool, u32, u32, u32, bool, usize)>,
    tso: bool,
    insns: &'a [Instruction],
}

impl<'a> Tr<'a> {
    fn e(&mut self, w: u32) {
        self.m.e(w)
    }

    // --- operands ---

    /// Memory operand translatable natively (64-bit addressing, GPR base/index or RIP).
    fn mem_ok(insn: &Instruction) -> bool {
        let b = insn.memory_base();
        let ix = insn.memory_index();
        let base_ok = b == Register::None || b == Register::RIP || (is_gpr64_family(b) && b.size() == 8);
        let idx_ok = ix == Register::None || (is_gpr64_family(ix) && ix.size() == 8);
        let seg = insn.segment_prefix();
        base_ok && idx_ok && matches!(seg, Register::None | Register::FS | Register::GS | Register::DS | Register::SS | Register::ES | Register::CS)
    }

    fn is_stack(insn: &Instruction) -> bool {
        matches!(insn.memory_base(), Register::RSP | Register::RBP) && insn.segment_prefix() == Register::None
    }

    /// Register holding the effective address (TA unless it is a plain base register).
    fn ea(&mut self, insn: &Instruction, with_seg: bool) -> u32 {
        let b = insn.memory_base();
        let ix = insn.memory_index();
        let disp = insn.memory_displacement64() as i64;
        let seg = if with_seg { insn.segment_prefix() } else { Register::None };
        let seg_off = match seg {
            Register::FS => Some(O_FS),
            Register::GS => Some(O_GS),
            _ => None,
        };
        if b == Register::RIP {
            self.m.movi(TA, disp as u64);
        } else {
            let mut cur = ZR;
            if b != Register::None {
                cur = hreg(b);
            }
            if ix != Register::None {
                let sh = insn.memory_index_scale().trailing_zeros();
                if cur == ZR {
                    self.m.lsl(true, TA, hreg(ix), sh);
                } else {
                    self.m.rr_sh(ADD, true, TA, cur, hreg(ix), 0, sh);
                }
                cur = TA;
            }
            if cur == ZR {
                self.m.movi(TA, disp as u64);
                cur = TA;
            } else if disp != 0 {
                self.m.add_imm(TA, cur, disp);
                cur = TA;
            }
            if seg_off.is_none() {
                return cur;
            }
            if cur != TA {
                self.m.mov(true, TA, cur);
            }
        }
        if let Some(o) = seg_off {
            self.m.ldr(3, TB, ST, o);
            self.m.rr(ADD, true, TA, TA, TB);
        }
        TA
    }

    /// Atomics need natural alignment on arm64: take the interpreter path otherwise.
    fn align_guard(&mut self, ad: u32, size: u32) {
        if size > 1 {
            self.e(ANDI | sfb(true) | bitmask_imm(size as u64 - 1, true).unwrap() | (ad << 5) | TB);
            let f = self.m.a.emit_fixup19(0xB500_0000 | TB); // cbnz x17
            self.pending_slow.push(f);
        }
    }

    /// ldapr / stlr fault on accesses crossing a 16-byte boundary (x86 allows them):
    /// those branch to an out-of-line plain access with barriers (see finish()).
    fn cross16_guard(&mut self, ad: u32, size: u32) -> Option<Fixup> {
        if size > 1 {
            self.m.add_imm(TB, ad, size as i64 - 1);
            self.m.rr(EOR, true, TB, TB, ad);
            Some(self.m.a.tbnz_w_fixup(TB, 4)) // bit 4 differs: crosses 16 bytes
        } else {
            None
        }
    }
    fn cross16_ool(&mut self, f: Option<Fixup>, store: bool, sz: u32, rt: u32, addr: u32, signed: bool) {
        if let Some(f) = f {
            let resume = self.m.a.pos();
            self.ools.push((f, store, sz, rt, addr, signed, resume));
        }
    }

    fn load(&mut self, size: u32, rt: u32, addr: u32, stack: bool) {
        self.load_x(size.trailing_zeros(), rt, addr, false, stack)
    }
    fn store(&mut self, size: u32, rt: u32, addr: u32, stack: bool) {
        if self.tso && !stack && tso_rcpc() {
            let f = self.cross16_guard(addr, size);
            // stlr (release): earlier loads and stores stay before it
            self.e(0x089F_FC00 | (size.trailing_zeros() << 30) | (addr << 5) | rt);
            self.cross16_ool(f, true, size.trailing_zeros(), rt, addr, false);
            return;
        }
        if self.tso && !stack {
            self.m.dmb_st();
        }
        self.m.str(size.trailing_zeros(), rt, addr, 0);
    }

    /// Guest load into rt from [addr] (size 1 << sz), sign-extended to 64 bits if `signed`;
    /// TSO-ordered unless `stack`.
    fn load_x(&mut self, sz: u32, rt: u32, addr: u32, signed: bool, stack: bool) {
        if self.tso && !stack && tso_rcpc() {
            let f = self.cross16_guard(addr, 1 << sz);
            // ldapr (RCpc acquire): later accesses stay after it
            self.e(0x38BF_C000 | (sz << 30) | (addr << 5) | rt);
            if signed && sz < 3 {
                let imms = (8u32 << sz) - 1;
                self.e(0x9340_0000 | (imms << 10) | (rt << 5) | rt); // sbfm x, x, #0, #imms
            }
            self.cross16_ool(f, false, sz, rt, addr, signed);
            return;
        }
        if signed && sz < 3 {
            self.m.ldrs(sz, rt, addr);
        } else {
            self.m.ldr(sz, rt, addr, 0);
        }
        if self.tso && !stack {
            self.m.dmb_ld();
        }
    }

    /// Value of a GPR operand: full host register for 4/8 bytes, extracted into tmp otherwise.
    fn rd_reg(&mut self, r: Register, tmp: u32) -> u32 {
        let h = hreg(r);
        match r.size() {
            8 | 4 => h,
            2 => {
                self.m.ubfx(false, tmp, h, 0, 16);
                tmp
            }
            _ => {
                self.m.ubfx(false, tmp, h, if is_hi8(r) { 8 } else { 0 }, 8);
                tmp
            }
        }
    }
    /// Write v to a GPR with x86 width semantics.
    fn wr_reg(&mut self, r: Register, v: u32) {
        let h = hreg(r);
        match r.size() {
            8 => {
                if v != h {
                    self.m.mov(true, h, v)
                }
            }
            4 => self.m.mov(false, h, v),
            2 => self.m.bfi(h, v, 0, 16),
            _ => self.m.bfi(h, v, if is_hi8(r) { 8 } else { 0 }, 8),
        }
    }

    fn gpr_op(insn: &Instruction, i: u32) -> bool {
        insn.op_kind(i) == OpKind::Register && is_gpr64_family(insn.op_register(i))
    }
    fn imm_op(insn: &Instruction, i: u32) -> bool {
        matches!(
            insn.op_kind(i),
            OpKind::Immediate8 | OpKind::Immediate16 | OpKind::Immediate32 | OpKind::Immediate64
                | OpKind::Immediate8to16 | OpKind::Immediate8to32 | OpKind::Immediate8to64 | OpKind::Immediate32to64
        )
    }
    fn mem_op(insn: &Instruction, i: u32) -> bool {
        insn.op_kind(i) == OpKind::Memory && Self::mem_ok(insn)
    }

    // --- exits ---

    fn exit_to(&mut self, target: u64) {
        let f = self.m.a.b_fixup();
        self.exits.push((f, target));
    }
    fn exit_reg(&mut self, r: u32) {
        if r != T0 {
            self.m.mov(true, T0, r);
        }
        if inline_lookup() {
            // The table probe of the lookup routine, inlined: each indirect jump,
            // call and return gets its own `br`, which the branch predictor can
            // learn per site (the routine's single `br` mispredicts constantly).
            let m = &mut self.m;
            m.movi(1, TABLE_PTR.load(Ordering::Relaxed));
            m.rr_sh(EOR, true, 2, 0, 0, 1, 16);
            m.e(ANDI | sfb(true) | bitmask_imm((1 << TABLE_BITS) - 1, true).unwrap() | (2 << 5) | 2);
            m.e(0xF862_7823); // ldr x3, [x1, x2, lsl #3]
            m.ldp(4, 5, 3, 0); // x4 = rip, x5 = code
            m.rr(EOR, true, 4, 4, 0);
            m.e(0xB500_0000 | (2 << 5) | 4); // cbnz x4, +8
            m.e(0xD61F_0000 | (5 << 5)); // br x5
        }
        self.m.b_abs(self.r.lookup);
    }

    fn call_helper(&mut self, insn: &Instruction) {
        self.m.movi(T0, insn as *const Instruction as u64);
        self.m.bl_abs(self.r.helper);
    }

    // --- arithmetic core ---

    /// a OP b with x86 flags (as requested by `live`) for Add/Sub/Cmp/And/Or/Xor/Test/Adc/Sbb.
    /// Size 4/8: result in rd (ZR allowed when not needed). Size 1/2: rd must be a temp; the
    /// result is returned unshifted in rd. Returns the register holding the result.
    fn arith(&mut self, m: Mnemonic, size: u32, a: u32, b: Src, rd: u32, live: u32) -> u32 {
        use Mnemonic::*;
        let flags = live != 0;
        if size >= 4 {
            let sf = size == 8;
            let mask = if sf { u64::MAX } else { 0xffff_ffff };
            let rd = if rd == ZR && live & FPF != 0 { T2 } else { rd };
            match m {
                Add | Sub | Cmp => {
                    let is_add = m == Add;
                    match b {
                        Src::Imm(v) if v & mask < 4096 => {
                            let op = match (is_add, flags) {
                                (true, true) => ADDSI,
                                (true, false) => ADDI,
                                (false, true) => SUBSI,
                                (false, false) => SUBI,
                            };
                            if rd == ZR && !flags {
                                return ZR;
                            }
                            self.m.ri(op, sf, rd, a, (v & mask) as u32, false);
                        }
                        _ => {
                            let br = self.src_reg(b, sf, T1);
                            let op = match (is_add, flags) {
                                (true, true) => ADDS,
                                (true, false) => ADD,
                                (false, true) => SUBS,
                                (false, false) => SUB,
                            };
                            self.m.rr(op, sf, rd, a, br);
                        }
                    }
                    if is_add && live & FCF != 0 {
                        self.m.cfinv();
                    }
                }
                And | Test | Or | Xor => {
                    let (op_r, op_i) = match m {
                        And | Test => (if flags { ANDS } else { AND }, if flags { ANDSI } else { ANDI }),
                        Or => (ORR, ORRI),
                        _ => (EOR, EORI),
                    };
                    // AND/ORR/EOR immediate with rd=31 would target sp
                    let rd2 = if rd == ZR && op_i != ANDSI { T2 } else { rd };
                    match b {
                        Src::Imm(v) if bitmask_imm(v & mask, sf).is_some() => {
                            let f = bitmask_imm(v & mask, sf).unwrap();
                            self.e(op_i | sfb(sf) | f | (a << 5) | rd2);
                        }
                        _ => {
                            let br = self.src_reg(b, sf, T1);
                            self.m.rr(op_r, sf, rd2, a, br);
                        }
                    }
                    if flags && !matches!(m, And | Test) {
                        self.m.rr(ANDS, sf, ZR, rd2, rd2);
                    }
                    if live & FCF != 0 {
                        self.m.cfinv();
                    }
                    if live & FPF != 0 {
                        self.m.mov(true, PFR, rd2);
                    }
                    return rd2;
                }
                Adc => {
                    let br = self.src_reg(b, sf, T1);
                    self.m.cfinv();
                    self.m.rr(if flags { 0x3A00_0000 } else { 0x1A00_0000 }, sf, rd, a, br);
                    if live & FCF != 0 {
                        self.m.cfinv();
                    }
                }
                Sbb => {
                    let br = self.src_reg(b, sf, T1);
                    self.m.rr(if flags { 0x7A00_0000 } else { 0x5A00_0000 }, sf, rd, a, br);
                }
                _ => unreachable!(),
            }
            if live & FPF != 0 {
                self.m.mov(true, PFR, rd);
            }
            return rd;
        }
        // 8/16-bit: operate on values shifted to the top of a w register
        let bits = size * 8;
        let sh = 32 - bits;
        if !flags {
            let br = self.src_reg(b, false, T1);
            let op = match m {
                Add => ADD,
                Sub | Cmp => SUB,
                And | Test => AND,
                Or => ORR,
                Xor => EOR,
                _ => unreachable!(),
            };
            self.m.rr(op, false, rd, a, br);
            return rd;
        }
        self.m.lsl(false, T3, a, sh);
        match b {
            Src::Imm(v) => self.m.a.mov_w_imm(T4, ((v as u32) << sh) as u32),
            Src::Reg(r) => self.m.lsl(false, T4, r, sh),
        }
        let op = match m {
            Add => ADDS,
            Sub | Cmp => SUBS,
            And | Test => ANDS,
            Or => ORR,
            Xor => EOR,
            _ => unreachable!(),
        };
        self.m.rr(op, false, T5, T3, T4);
        if matches!(m, Or | Xor) {
            self.m.rr(ANDS, false, ZR, T5, T5);
        }
        if live & FCF != 0 && matches!(m, Add | And | Test | Or | Xor) {
            self.m.cfinv();
        }
        self.m.lsr(false, rd, T5, sh);
        if live & FPF != 0 {
            self.m.mov(true, PFR, rd);
        }
        rd
    }

    fn src_reg(&mut self, b: Src, sf: bool, tmp: u32) -> u32 {
        match b {
            Src::Reg(r) => r,
            Src::Imm(v) => {
                let v = if sf { v } else { v & 0xffff_ffff };
                if v == 0 {
                    return ZR;
                }
                self.m.movi(tmp, v);
                tmp
            }
        }
    }

    fn imm_val(insn: &Instruction, i: u32, size: u32) -> u64 {
        let v = insn.immediate(i);
        if size >= 8 { v } else { v & ((1u64 << (size * 8)) - 1) }
    }

    // --- instruction translations; return false (emitting nothing) when not handled ---

    fn alu(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        let size = op_size(insn, 0);
        let dst_reg = Self::gpr_op(insn, 0);
        let dst_mem = Self::mem_op(insn, 0);
        if !(dst_reg || dst_mem) {
            return false;
        }
        if !(Self::gpr_op(insn, 1) || Self::imm_op(insn, 1) || Self::mem_op(insn, 1)) {
            return false;
        }
        if matches!(m, Adc | Sbb) && size < 4 {
            return false;
        }
        if insn.has_lock_prefix() {
            return self.alu_locked(insn, live);
        }
        let writes = !matches!(m, Cmp | Test);
        let stack = Self::is_stack(insn);
        let (a, addr) = if dst_mem {
            let ad = self.ea(insn, true);
            self.load(size, T0, ad, stack);
            (T0, ad)
        } else {
            (self.rd_reg(insn.op0_register(), T0), ZR)
        };
        let b = match insn.op1_kind() {
            OpKind::Register => Src::Reg(self.rd_reg(insn.op1_register(), T1)),
            OpKind::Memory => {
                let ad = self.ea(insn, true);
                self.load(size, T1, ad, stack);
                Src::Reg(T1)
            }
            _ => Src::Imm(Self::imm_val(insn, 1, size)),
        };
        let rd = if !writes {
            if size >= 4 { ZR } else { T2 }
        } else if dst_reg && size >= 4 {
            hreg(insn.op0_register())
        } else {
            T2
        };
        let res = self.arith(m, size, a, b, rd, live);
        if writes {
            if dst_mem {
                self.store(size, res, addr, stack);
            } else if size < 4 {
                self.wr_reg(insn.op0_register(), res);
            } else if size == 4 && res != hreg(insn.op0_register()) {
                self.wr_reg(insn.op0_register(), res);
            }
        }
        true
    }

    fn alu_locked(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        if !matches!(m, Add | Sub | And | Or | Xor) || insn.op0_kind() != OpKind::Memory {
            return false;
        }
        if insn.op1_kind() == OpKind::Memory {
            return false;
        }
        let size = op_size(insn, 0);
        let sz = size.trailing_zeros();
        let ad = self.ea(insn, true);
        let bv = match insn.op1_kind() {
            OpKind::Register => self.rd_reg(insn.op1_register(), T1),
            _ => {
                self.m.movi(T1, Self::imm_val(insn, 1, size));
                T1
            }
        };
        let (op, operand) = match m {
            Add => (0x0000, bv),
            Sub => {
                self.m.rr(SUB, true, T4, ZR, bv);
                (0x0000, T4)
            }
            And => {
                self.m.rr(ORN, true, T4, ZR, bv);
                (0x1000, T4)
            }
            Or => (0x3000, bv),
            _ => (0x2000, bv),
        };
        self.align_guard(ad, size);
        self.m.atomic(op, sz, operand, T0, ad);
        if live != 0 {
            let rd = if size >= 4 { ZR } else { T2 };
            let mm = if m == Sub { Cmp } else { m };
            self.arith(mm, size, T0, Src::Reg(bv), rd, live);
            if m == Sub && size >= 4 {
                // flags of old - b are those of the subtraction
            }
        }
        true
    }

    fn incdec(&mut self, insn: &Instruction, live: u32) -> bool {
        let m = insn.mnemonic();
        let size = op_size(insn, 0);
        let is_inc = m == Mnemonic::Inc;
        let dst_reg = Self::gpr_op(insn, 0);
        let dst_mem = Self::mem_op(insn, 0);
        if !(dst_reg || dst_mem) {
            return false;
        }
        if insn.has_lock_prefix() {
            if !dst_mem {
                return false;
            }
            let ad = self.ea(insn, true);
            if is_inc {
                self.m.a.mov_w_imm(T1, 1);
            } else {
                self.m.movi(T1, u64::MAX);
            }
            self.align_guard(ad, size);
            self.m.atomic(0, size.trailing_zeros(), T1, T0, ad);
            if live != 0 {
                self.incdec_flags(size, is_inc, T0, live, T2);
            }
            return true;
        }
        let stack = Self::is_stack(insn);
        let (a, addr) = if dst_mem {
            let ad = self.ea(insn, true);
            self.load(size, T0, ad, stack);
            (T0, ad)
        } else {
            (self.rd_reg(insn.op0_register(), T0), ZR)
        };
        let rd = if dst_reg && size >= 4 { hreg(insn.op0_register()) } else { T2 };
        let res = if live != 0 {
            self.incdec_flags(size, is_inc, a, live, rd)
        } else {
            let sf = size == 8;
            self.m.ri(if is_inc { ADDI } else { SUBI }, sf, rd, a, 1, false);
            rd
        };
        if dst_mem {
            self.store(size, res, addr, stack);
        } else if size < 4 || res != hreg(insn.op0_register()) {
            self.wr_reg(insn.op0_register(), res);
        }
        true
    }

    /// a +/- 1 with flags, CF preserved. Result in rd (unshifted).
    fn incdec_flags(&mut self, size: u32, is_inc: bool, a: u32, live: u32, rd: u32) -> u32 {
        let keep_c = live & FCF != 0;
        if keep_c {
            self.m.cset(T7, Cond::Hs);
        }
        let op = if is_inc { ADDSI } else { SUBSI };
        if size >= 4 {
            self.m.ri(op, size == 8, rd, a, 1, false);
        } else {
            let sh = 32 - size * 8;
            self.m.lsl(false, T3, a, sh);
            self.m.a.mov_w_imm(T4, 1 << sh);
            self.m.rr(if is_inc { ADDS } else { SUBS }, false, T5, T3, T4);
            self.m.lsr(false, rd, T5, sh);
        }
        if keep_c {
            self.m.rmif_c(T7);
        }
        if live & FPF != 0 {
            self.m.mov(true, PFR, rd);
        }
        rd
    }

    fn neg_not(&mut self, insn: &Instruction, live: u32) -> bool {
        let m = insn.mnemonic();
        let size = op_size(insn, 0);
        let dst_reg = Self::gpr_op(insn, 0);
        let dst_mem = Self::mem_op(insn, 0);
        if !(dst_reg || dst_mem) || insn.has_lock_prefix() {
            return false;
        }
        let stack = Self::is_stack(insn);
        let (a, addr) = if dst_mem {
            let ad = self.ea(insn, true);
            self.load(size, T0, ad, stack);
            (T0, ad)
        } else {
            (self.rd_reg(insn.op0_register(), T0), ZR)
        };
        let rd = if dst_reg && size >= 4 { hreg(insn.op0_register()) } else { T2 };
        let sf = size == 8;
        if m == Mnemonic::Not {
            if size >= 4 {
                self.m.rr(ORN, sf, rd, ZR, a);
            } else {
                self.m.a.mov_w_imm(T4, if size == 1 { 0xff } else { 0xffff });
                self.m.rr(EOR, false, rd, a, T4);
            }
        } else if size >= 4 {
            self.m.rr(if live != 0 { SUBS } else { SUB }, sf, rd, ZR, a);
            if live & FPF != 0 {
                self.m.mov(true, PFR, rd);
            }
        } else {
            let sh = 32 - size * 8;
            self.m.lsl(false, T3, a, sh);
            self.m.rr(if live != 0 { SUBS } else { SUB }, false, T5, ZR, T3);
            self.m.lsr(false, rd, T5, sh);
            if live & FPF != 0 {
                self.m.mov(true, PFR, rd);
            }
        }
        if dst_mem {
            self.store(size, rd, addr, stack);
        } else if size < 4 || rd != hreg(insn.op0_register()) {
            self.wr_reg(insn.op0_register(), rd);
        }
        true
    }

    fn mov(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if Self::gpr_op(insn, 0) {
            let d = insn.op0_register();
            match insn.op1_kind() {
                OpKind::Register => {
                    let s = insn.op1_register();
                    if !is_gpr64_family(s) {
                        return false;
                    }
                    if size >= 4 {
                        self.m.mov(size == 8, hreg(d), hreg(s));
                    } else {
                        let v = self.rd_reg(s, T0);
                        self.wr_reg(d, v);
                    }
                }
                OpKind::Memory => {
                    if !Self::mem_ok(insn) {
                        return false;
                    }
                    let ad = self.ea(insn, true);
                    let stack = Self::is_stack(insn);
                    if size >= 4 {
                        self.load(size, hreg(d), ad, stack);
                    } else {
                        self.load(size, T0, ad, stack);
                        self.wr_reg(d, T0);
                    }
                }
                _ => {
                    let v = Self::imm_val(insn, 1, size);
                    if size >= 4 {
                        self.m.movi(hreg(d), v);
                    } else {
                        self.m.movi(T0, v);
                        self.wr_reg(d, T0);
                    }
                }
            }
            return true;
        }
        if Self::mem_op(insn, 0) {
            let v = match insn.op1_kind() {
                OpKind::Register => {
                    let s = insn.op1_register();
                    if !is_gpr64_family(s) {
                        return false;
                    }
                    self.rd_reg(s, T0)
                }
                OpKind::Memory => return false,
                _ => {
                    let v = Self::imm_val(insn, 1, size);
                    if v == 0 {
                        ZR
                    } else {
                        self.m.movi(T0, v);
                        T0
                    }
                }
            };
            let ad = self.ea(insn, true);
            self.store(size, v, ad, Self::is_stack(insn));
            return true;
        }
        false
    }

    fn movx(&mut self, insn: &Instruction) -> bool {
        let m = insn.mnemonic();
        let signed = m != Mnemonic::Movzx;
        let dsize = op_size(insn, 0);
        let ssize = op_size(insn, 1);
        let ok = Self::gpr_op(insn, 0)
            && match m {
                Mnemonic::Movsxd => dsize == 8 && ssize == 4,
                _ => dsize >= 4 && ssize <= 2,
            };
        if !ok {
            return false;
        }
        let d = insn.op0_register();
        let v = match insn.op1_kind() {
            OpKind::Register => {
                let s = insn.op1_register();
                if !is_gpr64_family(s) {
                    return false;
                }
                let h = hreg(s);
                let lsb = if is_hi8(s) { 8 } else { 0 };
                let w = ssize * 8;
                if signed {
                    self.m.sbfx(true, T0, h, lsb, w);
                } else {
                    self.m.ubfx(true, T0, h, lsb, w);
                }
                T0
            }
            OpKind::Memory => {
                if !Self::mem_ok(insn) {
                    return false;
                }
                let ad = self.ea(insn, true);
                let sz = ssize.trailing_zeros();
                self.load_x(sz, T0, ad, signed && ssize < 8, Self::is_stack(insn));
                T0
            }
            _ => return false,
        };
        self.wr_reg(d, v);
        true
    }

    fn lea(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if !Self::gpr_op(insn, 0) || size < 4 || !Self::mem_ok(insn) {
            return false;
        }
        let ad = self.ea(insn, false);
        self.wr_reg(insn.op0_register(), ad);
        true
    }

    fn push(&mut self, insn: &Instruction) -> bool {
        if insn.stack_pointer_increment() != -8 {
            return false;
        }
        let rsp = GREG[RSP];
        let v = match insn.op0_kind() {
            OpKind::Register => {
                let r = insn.op0_register();
                if !is_gpr64_family(r) {
                    return false;
                }
                if hreg(r) == rsp {
                    self.m.mov(true, T0, rsp);
                    T0
                } else {
                    hreg(r)
                }
            }
            OpKind::Memory => {
                if !Self::mem_ok(insn) {
                    return false;
                }
                let ad = self.ea(insn, true);
                self.load(8, T0, ad, Self::is_stack(insn));
                T0
            }
            _ => {
                self.m.movi(T0, insn.immediate(0));
                T0
            }
        };
        self.m.push_x(v, rsp);
        true
    }

    fn pop(&mut self, insn: &Instruction) -> bool {
        if insn.stack_pointer_increment() != 8 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let rsp = GREG[RSP];
        let h = hreg(insn.op0_register());
        if h == rsp {
            self.m.pop_x(T0, rsp);
            self.m.mov(true, rsp, T0);
        } else {
            self.m.pop_x(h, rsp);
        }
        true
    }

    fn cmov(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        let Some(c) = cond_of(insn.mnemonic()) else { return false };
        if size < 4 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let s = match insn.op1_kind() {
            OpKind::Register if is_gpr64_family(insn.op1_register()) => hreg(insn.op1_register()),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, T0, ad, Self::is_stack(insn));
                T0
            }
            _ => return false,
        };
        let d = hreg(insn.op0_register());
        self.m.csel(size == 8, d, s, d, c);
        true
    }

    fn setcc(&mut self, insn: &Instruction) -> bool {
        let Some(c) = cond_of(insn.mnemonic()) else { return false };
        if Self::gpr_op(insn, 0) {
            self.m.cset(T0, c);
            self.wr_reg(insn.op0_register(), T0);
            return true;
        }
        if Self::mem_op(insn, 0) {
            self.m.cset(T0, c);
            let ad = self.ea(insn, true);
            self.store(1, T0, ad, Self::is_stack(insn));
            return true;
        }
        false
    }

    fn xchg(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if size < 4 {
            return false;
        }
        let sf = size == 8;
        if Self::gpr_op(insn, 0) && Self::gpr_op(insn, 1) {
            let (a, b) = (hreg(insn.op0_register()), hreg(insn.op1_register()));
            self.m.mov(true, T0, a);
            self.m.mov(sf, a, b);
            self.m.mov(sf, b, T0);
            return true;
        }
        let (mi, ri) = if insn.op0_kind() == OpKind::Memory { (0, 1) } else { (1, 0) };
        if insn.op_kind(mi) == OpKind::Memory && Self::mem_ok(insn) && Self::gpr_op(insn, ri) {
            let r = hreg(insn.op_register(ri));
            let ad = self.ea(insn, true);
            self.align_guard(ad, size);
            self.m.atomic(0x8000, size.trailing_zeros(), r, T0, ad);
            self.m.mov(sf, r, T0);
            return true;
        }
        false
    }

    fn xadd(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if !insn.has_lock_prefix() || insn.op0_kind() != OpKind::Memory || !Self::mem_ok(insn) || !Self::gpr_op(insn, 1) {
            return false;
        }
        let r = insn.op1_register();
        let bv = self.rd_reg(r, T1);
        let ad = self.ea(insn, true);
        self.align_guard(ad, size);
        self.m.atomic(0, size.trailing_zeros(), bv, T0, ad);
        if live != 0 {
            let rd = if size >= 4 { ZR } else { T2 };
            self.arith(Mnemonic::Add, size, T0, Src::Reg(bv), rd, live);
        }
        self.wr_reg(r, T0);
        true
    }

    fn cmpxchg(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if size < 4 || insn.op0_kind() != OpKind::Memory || !Self::mem_ok(insn) || !Self::gpr_op(insn, 1) {
            return false;
        }
        let sf = size == 8;
        let rax = GREG[RAX];
        let ad = self.ea(insn, true);
        let src = hreg(insn.op1_register());
        self.align_guard(ad, size);
        self.m.mov(true, T0, rax);
        self.m.casal(size.trailing_zeros(), T0, src, ad);
        // flags of cmp rax, old; rax = old on failure
        self.m.rr(SUBS, sf, if live & FPF != 0 { T2 } else { ZR }, rax, T0);
        if live & FPF != 0 {
            self.m.mov(true, PFR, T2);
        }
        if sf {
            self.m.mov(true, rax, T0); // equal: identical anyway
        } else {
            self.m.mov(false, T1, T0);
            self.m.csel(true, rax, rax, T1, Cond::Eq);
        }
        true
    }

    fn shift(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if live != 0 || size < 4 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let sf = size == 8;
        let d = hreg(insn.op0_register());
        let m = insn.mnemonic();
        let op = match m {
            Mnemonic::Shl | Mnemonic::Sal => 0,
            Mnemonic::Shr => 1,
            Mnemonic::Sar => 2,
            Mnemonic::Ror => 3,
            _ => return false,
        };
        if insn.op_count() == 1 {
            return false;
        }
        match insn.op1_kind() {
            OpKind::Immediate8 => {
                let n = (insn.immediate(1) as u32) & if sf { 63 } else { 31 };
                if n == 0 {
                    return false;
                }
                match op {
                    0 => self.m.lsl(sf, d, d, n),
                    1 => self.m.lsr(sf, d, d, n),
                    2 => self.m.asr(sf, d, d, n),
                    _ => {
                        // ror = extr d, d, d, #n
                        self.e(0x1380_0000 | sfb(sf) | ((sf as u32) << 22) | (d << 16) | (n << 10) | (d << 5) | d);
                    }
                }
            }
            OpKind::Register if insn.op1_register() == Register::CL => {
                self.m.shiftv(op, sf, d, d, GREG[RCX]);
            }
            _ => return false,
        }
        true
    }

    fn imul(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if live != 0 || size < 4 || insn.op_count() < 2 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let sf = size == 8;
        let a = match insn.op1_kind() {
            OpKind::Register if is_gpr64_family(insn.op1_register()) => hreg(insn.op1_register()),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, T0, ad, Self::is_stack(insn));
                T0
            }
            _ => return false,
        };
        let b = if insn.op_count() == 3 {
            self.m.movi(T1, insn.immediate(2));
            T1
        } else {
            hreg(insn.op0_register())
        };
        self.m.madd(sf, hreg(insn.op0_register()), a, b, ZR);
        true
    }

    fn translate_one(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        if jit_off(insn.mnemonic()) {
            return false;
        }
        match insn.mnemonic() {
            Nop | Endbr64 | Prefetchnta | Prefetcht0 | Prefetcht1 | Prefetcht2 | Prefetchw | Pause => true,
            Mov => self.mov(insn),
            Movzx | Movsx | Movsxd => self.movx(insn),
            Lea => self.lea(insn),
            Push => self.push(insn),
            Pop => self.pop(insn),
            Add | Sub | Cmp | And | Or | Xor | Test | Adc | Sbb => {
                self.alu(insn, live) || (matches!(insn.mnemonic(), Adc | Sbb) && self.adc_small(insn, live))
            }
            Inc | Dec => self.incdec(insn, live),
            Neg | Not => self.neg_not(insn, live),
            Cmovo | Cmovno | Cmovb | Cmovae | Cmove | Cmovne | Cmovbe | Cmova | Cmovs | Cmovns | Cmovl | Cmovge
            | Cmovle | Cmovg => self.cmov(insn) || self.cmov16(insn),
            Seto | Setno | Setb | Setae | Sete | Setne | Setbe | Seta | Sets | Setns | Setl | Setge | Setle | Setg => {
                self.setcc(insn)
            }
            Setp | Setnp => self.setp(insn),
            Xchg => self.xchg(insn),
            Xadd => self.xadd(insn, live),
            Cmpxchg => self.cmpxchg(insn, live),
            Shl | Sal | Shr | Sar => (live == 0 && self.shift(insn, live)) || self.shift_any(insn, live),
            Ror | Rol => self.shift(insn, live) || self.rotate(insn, live),
            Imul => self.imul(insn, live) || (live != 0 && self.imul_flags(insn)),
            Bswap => self.bswap(insn),
            Bt => self.bt(insn, live),
            Div | Idiv => self.div(insn),
            Crc32 => self.crc32(insn),
            Bsf | Bsr => self.bsf(insn),
            Cdqe => {
                self.m.sbfx(true, GREG[RAX], GREG[RAX], 0, 32);
                true
            }
            Cwde => {
                self.m.sbfx(false, GREG[RAX], GREG[RAX], 0, 16);
                true
            }
            Cdq => {
                self.m.asr(false, GREG[RDX], GREG[RAX], 31);
                true
            }
            Cqo => {
                self.m.asr(true, GREG[RDX], GREG[RAX], 63);
                true
            }
            Mfence | Lfence | Sfence => {
                self.e(0xD503_3BBF); // dmb ish
                true
            }
            Stmxcsr | Ldmxcsr if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                let stack = Self::is_stack(insn);
                if insn.mnemonic() == Stmxcsr {
                    self.m.ldr(2, T1, ST, O_MXCSR);
                    self.store(4, T1, ad, stack);
                } else {
                    self.load(4, T1, ad, stack);
                    self.m.str(2, T1, ST, O_MXCSR);
                }
                true
            }
            Mul => self.mul_wide(insn, live),
            _ => self.sse(insn, live),
        }
    }

    /// mul r/m32, r/m64 (rdx:rax = rax * src) when CF/OF are dead (the other flags are undefined).
    fn mul_wide(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if live & (FCF | RflagsBits::OF) != 0 || insn.op_count() != 1 || (size != 4 && size != 8) {
            return false;
        }
        let s = match insn.op0_kind() {
            OpKind::Register if Self::gpr_op(insn, 0) => hreg(insn.op0_register()),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, T1, ad, Self::is_stack(insn));
                T1
            }
            _ => return false,
        };
        let (rax, rdx) = (GREG[RAX], GREG[RDX]);
        if size == 8 {
            self.e(0x9BC0_7C00 | (s << 16) | (rax << 5) | T0); // umulh x0, rax, s
            self.e(0x9B00_7C00 | (s << 16) | (rax << 5) | rax); // mul rax, rax, s
            self.m.mov(true, rdx, T0);
        } else {
            self.e(0x9BA0_7C00 | (s << 16) | (rax << 5) | T0); // umull x0, wax, ws
            self.m.mov(false, rax, T0);
            self.m.lsr(true, rdx, T0, 32);
        }
        true
    }

    /// Control transfer at the end of a block. Returns false if not handled natively.
    fn branch(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        if jit_off(m) {
            return false;
        }
        let rsp = GREG[RSP];
        match m {
            Jmp => match insn.op0_kind() {
                OpKind::NearBranch64 => {
                    self.exit_to(insn.near_branch_target());
                    true
                }
                OpKind::Register if is_gpr64_family(insn.op0_register()) && insn.op0_register().size() == 8 => {
                    self.exit_reg(hreg(insn.op0_register()));
                    true
                }
                OpKind::Memory if Self::mem_ok(insn) && insn.memory_size().size() == 8 => {
                    let ad = self.ea(insn, true);
                    self.load(8, T0, ad, Self::is_stack(insn));
                    self.exit_reg(T0);
                    true
                }
                _ => false,
            },
            Call => {
                let target = match insn.op0_kind() {
                    OpKind::NearBranch64 => None,
                    OpKind::Register if is_gpr64_family(insn.op0_register()) && insn.op0_register().size() == 8 => {
                        self.m.mov(true, T0, hreg(insn.op0_register()));
                        Some(T0)
                    }
                    OpKind::Memory if Self::mem_ok(insn) && insn.memory_size().size() == 8 => {
                        let ad = self.ea(insn, true);
                        self.load(8, T0, ad, Self::is_stack(insn));
                        Some(T0)
                    }
                    _ => return false,
                };
                self.m.movi(T1, insn.next_ip());
                self.m.push_x(T1, rsp);
                match target {
                    None => self.exit_to(insn.near_branch_target()),
                    Some(r) => self.exit_reg(r),
                }
                true
            }
            Ret => {
                self.m.pop_x(T0, rsp);
                if insn.op_count() == 1 {
                    self.m.add_imm(rsp, rsp, insn.immediate16() as i64);
                }
                self.exit_reg(T0);
                true
            }
            _ => {
                if insn.op0_kind() != OpKind::NearBranch64 {
                    return false;
                }
                let target = insn.near_branch_target();
                if let Some(c) = cond_of(m) {
                    let taken = self.m.a.bcond_fixup(c);
                    self.exit_to(insn.next_ip());
                    self.m.a.bind(taken);
                    self.exit_to(target);
                    return true;
                }
                if matches!(m, Jp | Jnp) {
                    self.m.parity_odd(T0);
                    if m == Jp {
                        self.e(0x5200_0000); // eor w0, w0, #1 (bit 0 = PF)
                    }
                    let taken = self.m.a.tbnz_w_fixup(T0, 0);
                    self.exit_to(insn.next_ip());
                    self.m.a.bind(taken);
                    self.exit_to(target);
                    return true;
                }
                false
            }
        }
    }

    fn translate(&mut self) {
        let n = self.insns.len();
        let insns = self.insns;
        for i in 0..n {
            let insn = &insns[i];
            let last = i + 1 == n;
            let fc = insn.flow_control();
            if last && fc != FlowControl::Next {
                if !self.branch(insn) {
                    self.call_helper(insn);
                    self.exit_to(insn.next_ip());
                }
                return;
            }
            let live = live_after(insns, i);
            if !self.translate_one(insn, live) {
                self.call_helper(insn);
            }
            let resume = self.m.a.pos();
            for f in std::mem::take(&mut self.pending_slow) {
                self.slows.push((f, insn as *const Instruction, resume));
            }
        }
        let next = insns[n - 1].next_ip();
        self.exit_to(next);
    }

    /// Exit stubs for known targets: x0 = target, x1 = branch site, then exit_patch.
    fn finish(&mut self) {
        for (f, store, sz, rt, addr, signed, resume) in std::mem::take(&mut self.ools) {
            self.m.a.bind(f);
            if store {
                self.e(0xD503_3BBF); // dmb ish: earlier loads and stores first
                self.m.str(sz, rt, addr, 0);
            } else {
                if signed && sz < 3 {
                    self.m.ldrs(sz, rt, addr);
                } else {
                    self.m.ldr(sz, rt, addr, 0);
                }
                self.m.dmb_ld();
            }
            self.m.a.b_to(resume);
        }
        for (f, insn, resume) in std::mem::take(&mut self.slows) {
            self.m.a.bind(f);
            self.m.movi(T0, insn as u64);
            self.m.bl_abs(self.r.helper);
            self.m.a.b_to(resume);
        }
        let exits = std::mem::take(&mut self.exits);
        for (f, target) in exits {
            let site = f.position();
            self.m.a.bind(f);
            self.m.movi(T0, target);
            self.m.adr_pos(T1, site);
            self.m.b_abs(self.r.exit_patch);
        }
    }
}

/// Decode a block at rip; it ends before `stop` (the run's stop address).
fn decode_block(rip: u64, stop: u64) -> Vec<Instruction> {
    const PAGE: u64 = 0x4000;
    let mut insns = Vec::new();
    let mut ip = rip;
    while insns.len() < MAX_INSNS && (insns.is_empty() || ip != stop) {
        let room = PAGE - (ip % PAGE);
        let mut len = room.min(64) as usize;
        let mut insn;
        loop {
            let bytes = unsafe { std::slice::from_raw_parts(ip as *const u8, len) };
            let mut dec = Decoder::with_ip(64, bytes, ip, DecoderOptions::NONE);
            insn = dec.decode();
            if !insn.is_invalid() || len >= 32 {
                break;
            }
            len += 16;
        }
        insns.push(insn);
        ip = insn.next_ip();
        if insn.is_invalid() || insn.flow_control() != FlowControl::Next {
            break;
        }
    }
    insns
}

/// DX64_JITMAP=<file>: append "host_addr len guest_rip" (hex) for every translated block,
/// so host PC samples (macOS `sample`) can be mapped back to guest code.
fn jitmap_write(host: usize, len: usize, rip: u64) {
    use std::io::Write;
    static F: std::sync::OnceLock<Option<Mutex<std::fs::File>>> = std::sync::OnceLock::new();
    let f = F.get_or_init(|| {
        let p = std::env::var("DX64_JITMAP").ok()?;
        std::fs::File::create(p).ok().map(Mutex::new)
    });
    if let Some(f) = f {
        let _ = writeln!(f.lock().unwrap(), "{:x} {:x} {:x}", host, len, rip);
    }
}

impl Shared {
    fn new() -> Shared {
        let t: Vec<AtomicU64> = (0..1usize << TABLE_BITS).map(|_| AtomicU64::new(DUMMY.as_ptr() as u64)).collect();
        let t = Box::leak(t.into_boxed_slice());
        TABLE_PTR.store(t.as_ptr() as u64, Ordering::Release);
        let d: Vec<AtomicU64> = (0..1usize << TABLE_BITS).map(|_| AtomicU64::new(0)).collect();
        DIRECT_PTR.store(Box::leak(d.into_boxed_slice()).as_ptr() as u64, Ordering::Release);
        let o: Vec<AtomicU64> = (0..1usize << TABLE_BITS).map(|_| AtomicU64::new(OBJC_DUMMY.as_ptr() as u64)).collect();
        OBJC_PTR.store(Box::leak(o.into_boxed_slice()).as_ptr() as u64, Ordering::Release);
        let mut s = Shared { chunks: Vec::new(), map: AddrMap::default(), generation: 0, insns: Vec::new() };
        s.new_chunk();
        s
    }
    fn new_chunk(&mut self) {
        let mut cb = CodeBuf::new(CHUNK);
        let r = build_routines(&mut cb);
        self.chunks.push(Chunk { cb, r });
    }

    fn translate(&mut self, rip: u64, stop: u64) -> u64 {
        if let Some(&hdr) = self.map.get(&rip) {
            // re-publish (another block may have taken the slot) and return the header
            table()[table_hash(rip)].store(hdr, Ordering::Release);
            return hdr;
        }
        let insns = decode_block(rip, stop).into_boxed_slice();
        loop {
            let chunk = self.chunks.last_mut().unwrap();
            let base = chunk.cb.next_addr();
            let mut tr = Tr {
                m: Em { a: Asm::new(), base },
                r: chunk.r,
                exits: Vec::new(),
                pending_slow: Vec::new(),
                slows: Vec::new(),
                ools: Vec::new(),
                tso: crate::jit::tso_on(),
                insns: &insns,
            };
            tr.translate();
            tr.finish();
            if let Some(p) = chunk.cb.add(&tr.m.a.code) {
                let h = p as usize;
                debug_assert_eq!(h, base);
                jitmap_write(h, tr.m.a.code.len(), rip);
                if std::env::var_os("DX64_JIT_SHOW").is_some() {
                    // the translation as assembler input: `as` + `otool -tv` disassemble it
                    let mut t = format!("// block {:#x} ({} insns) at {:#x}\n", rip, insns.len(), h);
                    for w in tr.m.a.code.iter() {
                        t += &format!(".inst 0x{:08x}\n", w);
                    }
                    eprint!("{}", t);
                }
                let hdr: &'static [u64; 2] = Box::leak(Box::new([rip, h as u64]));
                let hdr = hdr.as_ptr() as u64;
                self.map.insert(rip, hdr);
                table()[table_hash(rip)].store(hdr, Ordering::Release);
                self.insns.push(insns);
                return hdr;
            }
            self.new_chunk();
        }
    }

    /// Point the branch at `site` to `target` when in range.
    fn patch(&mut self, site: usize, target: usize) {
        let off = (target as i64 - site as i64) / 4;
        if !(-(1 << 25)..(1 << 25)).contains(&off) {
            return;
        }
        for c in self.chunks.iter_mut() {
            if c.cb.contains(site as *const u8) {
                c.cb.patch(site as *mut u32, 0x1400_0000 | (off as u32 & 0x03ff_ffff));
                return;
            }
        }
    }
}

/// Per-thread x86_64 JIT engine.
pub struct JitEngine {
    pub stub_lo: u64,
    pub stub_hi: u64,
    seen_gen: u64,
    /// per-thread caches (valid for seen_gen): translated blocks and code/host classification
    local: AddrMap<u64>, // rip -> header [rip, code]
    host: AddrMap<bool>,
}

impl JitEngine {
    pub fn new(stub_lo: u64, stub_hi: u64) -> Self {
        let mut g = SHARED.lock().unwrap();
        if g.is_none() {
            *g = Some(Shared::new());
        }
        JitEngine { stub_lo, stub_hi, seen_gen: u64::MAX, local: AddrMap::default(), host: AddrMap::default() }
    }

    pub fn run(&mut self, st: &mut State, stop: u64) -> Exit {
        let mut site = 0usize;
        loop {
            let rip = st.rip;
            if rip == stop {
                return Exit::Stop;
            }
            // new code generation: flush the shared translations once, then the thread caches
            let g = CODE_GEN.load(Ordering::Acquire);
            if g != self.seen_gen {
                let mut sh = SHARED.lock().unwrap();
                let s = sh.as_mut().unwrap();
                if s.generation != g {
                    s.generation = g;
                    s.map.clear();
                    table_clear();
                }
                drop(sh);
                self.local.clear();
                self.host.clear();
                self.seen_gen = g;
                site = 0;
            }
            // fast paths: shared table (lock-free), then this thread's cache
            let mut fast = None;
            if site == 0 {
                let hdr = table()[table_hash(rip)].load(Ordering::Acquire) as *const u64;
                if unsafe { *hdr } == rip {
                    fast = Some(unsafe { *hdr.add(1) } as usize);
                } else {
                    if let Some(&h) = self.local.get(&rip) {
                        // evicted from the lookup table by a colliding block: put it back
                        table()[table_hash(rip)].store(h, Ordering::Release);
                        fast = Some(unsafe { *(h as *const u64).add(1) } as usize);
                    }
                }
            }
            if fast.is_none() {
                if rip >= self.stub_lo && rip < self.stub_hi {
                    return Exit::Stub;
                }
                let guest = match self.host.get(&rip) {
                    Some(&c) => c,
                    None => {
                        let c = is_code(rip);
                        self.host.insert(rip, c);
                        c
                    }
                };
                if !guest {
                    return Exit::Stub;
                }
            }
            let (enter, code) = if let (Some(code), Some(enter)) = (fast, ENTER.get()) {
                (*enter, code)
            } else {
                let t0 = std::time::Instant::now();
                let mut g = SHARED.lock().unwrap();
                let t1 = std::time::Instant::now();
                ST_LOCK_NS.fetch_add((t1 - t0).as_nanos() as u64, Ordering::Relaxed);
                let s = g.as_mut().unwrap();
                let g = CODE_GEN.load(Ordering::SeqCst);
                if g != s.generation {
                    s.generation = g;
                    s.map.clear();
                    table_clear();
                    site = 0;
                }
                let known = s.map.contains_key(&rip);
                let hdr = s.translate(rip, stop);
                if !known {
                    let d = t1.elapsed().as_nanos() as u64;
                    ST_BLOCKS.fetch_add(1, Ordering::Relaxed);
                    ST_TR_NS.fetch_add(d, Ordering::Relaxed);
                    ST_MAX_NS.fetch_max(d, Ordering::Relaxed);
                }
                let h = unsafe { *(hdr as *const u64).add(1) } as usize;
                if site != 0 {
                    s.patch(site, h);
                }
                let enter = s.chunks[0].r.enter;
                let _ = ENTER.set(enter);
                if s.generation == self.seen_gen {
                    self.local.insert(rip, hdr);
                }
                drop(g);
                (enter, h)
            };
            let f: extern "C" fn(*mut State, usize) -> u32 = unsafe { std::mem::transmute(enter) };
            let r = f(st as *mut State, code);
            site = 0;
            match r {
                X_LOOKUP => {}
                X_PATCH => site = st.fault_addr as usize,
                _ => {
                    let e = r - X_EXIT;
                    return match e {
                        0 => Exit::Stop,
                        1 => Exit::Stub,
                        2 => Exit::Fault,
                        3 => Exit::Unimplemented,
                        _ => Exit::Halt,
                    };
                }
            }
        }
    }
}
