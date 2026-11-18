//! Reference interpreter for x86_64 user-mode code: integer core here, SSE/MMX
//! shared with the i386 core (sse.rs via machine::Machine).

use super::*;
use crate::interp::{ExecResult, Step};
use crate::state::Exit;
use crate::state::flags::*;
use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register};
use std::collections::HashMap;
use std::rc::Rc;

pub struct Block {
    pub insns: Vec<Instruction>,
}

/// Per-thread engine: decoded block cache plus the host stub range.
pub struct Engine {
    blocks: HashMap<u64, Rc<Block>>,
    code_gen: u64,
    pub stub_lo: u64,
    pub stub_hi: u64,
    pub tsc: u64,
}

const PAGE: u64 = 0x4000;

/// Guest code ranges (loaded x86_64 images). Execution outside them leaves the
/// engine with Exit::Stub (a call into the host). Empty = everything is guest.
static CODE: std::sync::RwLock<Vec<(u64, u64)>> = std::sync::RwLock::new(Vec::new());

/// Bumped when guest code may have changed (new executable mapping); engines
/// drop their decoded blocks when they see a new generation.
pub static CODE_GEN: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

pub fn add_code_range(lo: u64, hi: u64) {
    let mut c = CODE.write().unwrap();
    if !c.iter().any(|&(l, h)| lo >= l && hi <= h) {
        c.push((lo, hi));
    }
    CODE_GEN.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
}

/// Drop all translations and decoded blocks (guest code was rewritten).
pub fn invalidate_code() {
    CODE_GEN.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
}

pub fn is_code(a: u64) -> bool {
    let c = CODE.read().unwrap();
    c.is_empty() || c.iter().any(|&(lo, hi)| a >= lo && a < hi)
}
const MAX_BLOCK: usize = 64;

impl Engine {
    pub fn new(stub_lo: u64, stub_hi: u64) -> Self {
        Engine { blocks: HashMap::new(), code_gen: 0, stub_lo, stub_hi, tsc: 0 }
    }

    pub fn flush(&mut self) {
        self.blocks.clear();
    }

    fn decode_block(&self, rip: u64) -> Block {
        let mut insns = Vec::new();
        let mut ip = rip;
        while insns.len() < MAX_BLOCK {
            // Read to the end of the page; extend only for an instruction that
            // straddles the boundary (the next page may be unmapped).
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
        Block { insns }
    }

    fn block(&mut self, rip: u64) -> Rc<Block> {
        if let Some(b) = self.blocks.get(&rip) {
            return b.clone();
        }
        let b = Rc::new(self.decode_block(rip));
        self.blocks.insert(rip, b.clone());
        b
    }

    /// Run until rip == stop, rip enters the stub range, or an exit occurs.
    pub fn run(&mut self, st: &mut State, stop: u64) -> Exit {
        let g = CODE_GEN.load(std::sync::atomic::Ordering::Relaxed);
        if g != self.code_gen {
            self.blocks.clear();
            self.code_gen = g;
        }
        loop {
            let rip = st.rip;
            if rip == stop {
                return Exit::Stop;
            }
            if rip >= self.stub_lo && rip < self.stub_hi {
                return Exit::Stub;
            }
            let b = match self.blocks.get(&rip) {
                Some(b) => b.clone(),
                None => {
                    if !is_code(rip) {
                        return Exit::Stub; // host function: the caller dispatches
                    }
                    self.block(rip)
                }
            };
            let watching = super::WATCH.load(std::sync::atomic::Ordering::Relaxed) != 0;
            for insn in b.insns.iter() {
                st.icount += 1;
                if watching {
                    super::WATCH_RIP.store(insn.ip(), std::sync::atomic::Ordering::Relaxed);
                }
                match exec(self, st, insn) {
                    Ok(Step::Next) => {
                        st.rip = insn.next_ip();
                        if st.rip == stop {
                            return Exit::Stop;
                        }
                    }
                    Ok(Step::Jump) => break,
                    Err(e) => {
                        st.fault_rip = insn.ip();
                        st.rip = insn.ip();
                        st.exit_reason = e as u32;
                        return e;
                    }
                }
            }
        }
    }
}

// --- operands ----------------------------------------------------------------------------------

#[inline]
pub fn op_size(insn: &Instruction, i: u32) -> u32 {
    match insn.op_kind(i) {
        OpKind::Register => insn.op_register(i).size() as u32,
        OpKind::Memory => insn.memory_size().size() as u32,
        OpKind::Immediate8 => 1,
        OpKind::Immediate16 => 2,
        _ => {
            if i > 0 { op_size(insn, 0) } else { 8 }
        }
    }
}

#[inline]
pub fn read_op(st: &State, insn: &Instruction, i: u32) -> u64 {
    match insn.op_kind(i) {
        OpKind::Register => st.reg(insn.op_register(i)),
        OpKind::Memory => rdn(st.ea(insn), insn.memory_size().size() as u32),
        _ => insn.immediate(i),
    }
}

#[inline]
pub fn write_op(st: &mut State, insn: &Instruction, i: u32, v: u64) {
    match insn.op_kind(i) {
        OpKind::Register => st.set_reg(insn.op_register(i), v),
        OpKind::Memory => wrn(st.ea(insn), insn.memory_size().size() as u32, v),
        _ => {}
    }
}

#[inline]
fn mask(size: u32) -> u64 {
    if size >= 8 { u64::MAX } else { (1u64 << (size * 8)) - 1 }
}
#[inline]
fn sign_bit(size: u32) -> u64 {
    1u64 << (size * 8 - 1)
}
#[inline]
fn sx(size: u32, v: u64) -> i64 {
    match size {
        1 => v as u8 as i8 as i64,
        2 => v as u16 as i16 as i64,
        4 => v as u32 as i32 as i64,
        _ => v as i64,
    }
}

fn push(st: &mut State, v: u64) {
    st.gpr[RSP] = st.gpr[RSP].wrapping_sub(8);
    wr(st.gpr[RSP], v);
}
fn pop(st: &mut State) -> u64 {
    let v: u64 = rd(st.gpr[RSP]);
    st.gpr[RSP] = st.gpr[RSP].wrapping_add(8);
    v
}

// --- flags -------------------------------------------------------------------------------------

#[inline]
fn parity(v: u64) -> u32 {
    if (v as u8).count_ones() % 2 == 0 { PF } else { 0 }
}
#[inline]
fn szp(size: u32, r: u64) -> u32 {
    let r = r & mask(size);
    (if r == 0 { ZF } else { 0 }) | (if r & sign_bit(size) != 0 { SF } else { 0 }) | parity(r)
}
#[inline]
fn set_flags(st: &mut State, which: u32, values: u32) {
    st.flags = (st.flags & !which) | (values & which);
}

pub fn add_flags(size: u32, a: u64, b: u64, c: u64) -> (u64, u32) {
    let m = mask(size);
    let (a, b) = (a & m, b & m);
    let wide = a as u128 + b as u128 + c as u128;
    let r = (wide as u64) & m;
    let mut f = szp(size, r);
    if wide > m as u128 {
        f |= CF;
    }
    if ((a ^ r) & (b ^ r)) & sign_bit(size) != 0 {
        f |= OF;
    }
    if (a ^ b ^ r) & 0x10 != 0 {
        f |= AF;
    }
    (r, f)
}

pub fn sub_flags(size: u32, a: u64, b: u64, c: u64) -> (u64, u32) {
    let m = mask(size);
    let (a, b) = (a & m, b & m);
    let r = a.wrapping_sub(b).wrapping_sub(c) & m;
    let mut f = szp(size, r);
    if (b as u128 + c as u128) > a as u128 {
        f |= CF;
    }
    if ((a ^ b) & (a ^ r)) & sign_bit(size) != 0 {
        f |= OF;
    }
    if (a ^ b ^ r) & 0x10 != 0 {
        f |= AF;
    }
    (r, f)
}

pub fn cond(flags: u32, m: Mnemonic) -> bool {
    let cf = flags & CF != 0;
    let zf = flags & ZF != 0;
    let sf = flags & SF != 0;
    let of = flags & OF != 0;
    let pf = flags & PF != 0;
    use Mnemonic::*;
    match m {
        Jo | Seto | Cmovo => of,
        Jno | Setno | Cmovno => !of,
        Jb | Setb | Cmovb => cf,
        Jae | Setae | Cmovae => !cf,
        Je | Sete | Cmove => zf,
        Jne | Setne | Cmovne => !zf,
        Jbe | Setbe | Cmovbe => cf || zf,
        Ja | Seta | Cmova => !cf && !zf,
        Js | Sets | Cmovs => sf,
        Jns | Setns | Cmovns => !sf,
        Jp | Setp | Cmovp => pf,
        Jnp | Setnp | Cmovnp => !pf,
        Jl | Setl | Cmovl => sf != of,
        Jge | Setge | Cmovge => sf == of,
        Jle | Setle | Cmovle => zf || sf != of,
        Jg | Setg | Cmovg => !zf && sf == of,
        _ => false,
    }
}

// --- instruction groups ------------------------------------------------------------------------

/// Read-modify-write on operand 0, atomically for locked memory operands and xchg.
fn rmw(st: &mut State, insn: &Instruction, f: &mut dyn FnMut(u64) -> u64) -> u64 {
    if insn.op0_kind() == OpKind::Memory {
        let a = st.ea(insn);
        let size = insn.memory_size().size() as u32;
        if insn.has_lock_prefix() || insn.mnemonic() == Mnemonic::Xchg {
            return atomic_rmw(a, size, f);
        }
        let old = rdn(a, size);
        wrn(a, size, f(old));
        old
    } else {
        let r = insn.op0_register();
        let old = st.reg(r);
        let new = f(old);
        st.set_reg(r, new);
        old
    }
}

fn alu(st: &mut State, insn: &Instruction) {
    let size = op_size(insn, 0);
    let b = read_op(st, insn, 1);
    let carry = (st.flags & CF) as u64;
    let m = insn.mnemonic();
    let mut flags = 0;
    let store = !matches!(m, Mnemonic::Cmp | Mnemonic::Test);
    let mut compute = |a: u64| -> u64 {
        let (r, f) = match m {
            Mnemonic::Add => add_flags(size, a, b, 0),
            Mnemonic::Adc => add_flags(size, a, b, carry),
            Mnemonic::Sub | Mnemonic::Cmp => sub_flags(size, a, b, 0),
            Mnemonic::Sbb => sub_flags(size, a, b, carry),
            Mnemonic::And | Mnemonic::Test => {
                let r = a & b & mask(size);
                (r, szp(size, r))
            }
            Mnemonic::Or => {
                let r = (a | b) & mask(size);
                (r, szp(size, r))
            }
            Mnemonic::Xor => {
                let r = (a ^ b) & mask(size);
                (r, szp(size, r))
            }
            _ => unreachable!(),
        };
        flags = f;
        if store { r } else { a }
    };
    if store {
        rmw(st, insn, &mut compute);
    } else {
        let a = read_op(st, insn, 0);
        compute(a);
    }
    set_flags(st, ARITH, flags);
}

fn shift(st: &mut State, insn: &Instruction) -> ExecResult {
    let size = op_size(insn, 0);
    let bits = size * 8;
    let cmask = if size == 8 { 0x3f } else { 0x1f };
    let count = if insn.op_count() > 1 { (read_op(st, insn, 1) & cmask) as u32 } else { 1 };
    if count == 0 {
        // No flag change, but a 32-bit register destination is still zero-extended.
        if size == 4 && insn.op0_kind() == OpKind::Register {
            let v = read_op(st, insn, 0);
            write_op(st, insn, 0, v);
        }
        return Ok(Step::Next);
    }
    let m = mask(size);
    let a = read_op(st, insn, 0) & m;
    let cf_in = st.flags & CF != 0;
    let mn = insn.mnemonic();
    let (r, cf, of): (u64, bool, bool) = match mn {
        Mnemonic::Shl | Mnemonic::Sal => {
            let wide = (a as u128) << count;
            let r = (wide as u64) & m;
            let cf = (wide >> bits) & 1 != 0;
            (r, cf, ((r & sign_bit(size)) != 0) != cf)
        }
        Mnemonic::Shr => {
            let r = (a >> count) & m;
            (r, (a >> (count - 1)) & 1 != 0, a & sign_bit(size) != 0)
        }
        Mnemonic::Sar => {
            let s = sx(size, a);
            ((s >> count.min(63)) as u64 & m, ((s >> (count - 1).min(63)) & 1) != 0, false)
        }
        Mnemonic::Rol | Mnemonic::Ror => {
            let c = count % bits;
            let r = if c == 0 {
                a
            } else if mn == Mnemonic::Rol {
                ((a << c) | (a >> (bits - c))) & m
            } else {
                ((a >> c) | (a << (bits - c))) & m
            };
            let (cf, of) = if mn == Mnemonic::Rol {
                let cf = r & 1 != 0;
                (cf, ((r & sign_bit(size)) != 0) != cf)
            } else {
                (r & sign_bit(size) != 0, ((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1 != 0)
            };
            write_op(st, insn, 0, r);
            set_flags(st, CF | OF, (if cf { CF } else { 0 }) | (if of { OF } else { 0 }));
            return Ok(Step::Next);
        }
        Mnemonic::Rcl | Mnemonic::Rcr => {
            let w = bits + 1;
            let c = count % w;
            let mut v = a as u128 | ((cf_in as u128) << bits);
            let wm = (1u128 << w) - 1;
            if c != 0 {
                v = if mn == Mnemonic::Rcl {
                    ((v << c) | (v >> (w - c))) & wm
                } else {
                    ((v >> c) | (v << (w - c))) & wm
                };
            }
            let res = (v as u64) & m;
            let cfo = (v >> bits) & 1 != 0;
            let ofo = if mn == Mnemonic::Rcl {
                ((res & sign_bit(size)) != 0) != cfo
            } else {
                ((res >> (bits - 1)) ^ (res >> (bits - 2))) & 1 != 0
            };
            write_op(st, insn, 0, res);
            set_flags(st, CF | OF, (if cfo { CF } else { 0 }) | (if ofo { OF } else { 0 }));
            return Ok(Step::Next);
        }
        _ => return Err(Exit::Unimplemented),
    };
    write_op(st, insn, 0, r);
    let f = szp(size, r) | (if cf { CF } else { 0 }) | (if of { OF } else { 0 });
    set_flags(st, ARITH, f);
    Ok(Step::Next)
}

fn shld_shrd(st: &mut State, insn: &Instruction) {
    let size = op_size(insn, 0);
    let bits = size * 8;
    let cmask = if size == 8 { 0x3f } else { 0x1f };
    let count = (read_op(st, insn, 2) & cmask) as u32;
    if count == 0 {
        if size == 4 && insn.op0_kind() == OpKind::Register {
            let v = read_op(st, insn, 0);
            write_op(st, insn, 0, v);
        }
        return;
    }
    let a = read_op(st, insn, 0) as u128;
    let b = read_op(st, insn, 1) as u128;
    let m = mask(size) as u128;
    // 16-bit operands with count > 16 are undefined; the result follows the
    // usual 32-bit-wide hardware behaviour closely enough for compiled code.
    let (r, cf) = if insn.mnemonic() == Mnemonic::Shld {
        let wide = (a << bits) | b;
        let res = ((wide << count) >> bits) & m;
        (res, (a >> (bits - count.min(bits))) & 1 != 0)
    } else {
        let wide = (b << bits) | a;
        let res = (wide >> count) & m;
        (res, (a >> (count - 1)) & 1 != 0)
    };
    let r = r as u64;
    let of = ((r ^ (a as u64)) & sign_bit(size)) != 0;
    write_op(st, insn, 0, r);
    let f = szp(size, r) | (if cf { CF } else { 0 }) | (if of { OF } else { 0 });
    set_flags(st, ARITH, f);
}

fn acc_regs(size: u32) -> (Register, Register) {
    match size {
        1 => (Register::AL, Register::AH),
        2 => (Register::AX, Register::DX),
        4 => (Register::EAX, Register::EDX),
        _ => (Register::RAX, Register::RDX),
    }
}

fn mul_div(st: &mut State, insn: &Instruction) -> ExecResult {
    let size = op_size(insn, 0);
    let bits = size * 8;
    let m = insn.mnemonic();
    if m == Mnemonic::Imul && insn.op_count() >= 2 {
        let (a, b) = if insn.op_count() == 3 {
            (read_op(st, insn, 1), insn.immediate(2))
        } else {
            (read_op(st, insn, 0), read_op(st, insn, 1))
        };
        let wide = sx(size, a) as i128 * sx(size, b) as i128;
        let r = (wide as u64) & mask(size);
        let fits = sx(size, r) as i128 == wide;
        write_op(st, insn, 0, r);
        set_flags(st, ARITH, szp(size, r) | (if fits { 0 } else { CF | OF }));
        return Ok(Step::Next);
    }
    let src = read_op(st, insn, 0) & mask(size);
    let (lo_r, hi_r) = acc_regs(size);
    let a = st.reg(lo_r);
    match m {
        Mnemonic::Mul | Mnemonic::Imul => {
            let (lo, hi, overflow) = if m == Mnemonic::Mul {
                let wide = a as u128 * src as u128;
                let hi = (wide >> bits) as u64 & mask(size);
                (wide as u64 & mask(size), hi, hi != 0)
            } else {
                let wide = sx(size, a) as i128 * sx(size, src) as i128;
                let lo = wide as u64 & mask(size);
                (lo, (wide >> bits) as u64 & mask(size), sx(size, lo) as i128 != wide)
            };
            if size == 1 {
                st.set_reg(Register::AX, lo | (hi << 8));
            } else {
                st.set_reg(lo_r, lo);
                st.set_reg(hi_r, hi);
            }
            set_flags(st, ARITH, szp(size, lo) | (if overflow { CF | OF } else { 0 }));
        }
        Mnemonic::Div => {
            if src == 0 {
                return Err(Exit::Fault);
            }
            let n: u128 = if size == 1 {
                st.reg(Register::AX) as u128
            } else {
                ((st.reg(hi_r) as u128) << bits) | a as u128
            };
            let q = n / src as u128;
            let r = n % src as u128;
            if q > mask(size) as u128 {
                return Err(Exit::Fault);
            }
            store_divres(st, size, q as u64, r as u64);
        }
        Mnemonic::Idiv => {
            let d = sx(size, src) as i128;
            if d == 0 {
                return Err(Exit::Fault);
            }
            let n: i128 = if size == 1 {
                st.reg(Register::AX) as u16 as i16 as i128
            } else {
                let raw = ((st.reg(hi_r) as u128) << bits) | a as u128;
                // sign-extend the 2*bits wide dividend
                let sh = 128 - 2 * bits;
                ((raw << sh) as i128) >> sh
            };
            let q = n.wrapping_div(d);
            let r = n.wrapping_rem(d);
            let lim = (sign_bit(size) as i128) - 1;
            if q > lim || q < -lim - 1 {
                return Err(Exit::Fault);
            }
            store_divres(st, size, q as u64 & mask(size), r as u64 & mask(size));
        }
        _ => return Err(Exit::Unimplemented),
    }
    Ok(Step::Next)
}

fn store_divres(st: &mut State, size: u32, q: u64, r: u64) {
    if size == 1 {
        st.set_reg(Register::AX, (q & 0xff) | ((r & 0xff) << 8));
    } else {
        let (lo_r, hi_r) = acc_regs(size);
        st.set_reg(lo_r, q);
        st.set_reg(hi_r, r);
    }
}

fn bit_op(st: &mut State, insn: &Instruction) {
    let size = op_size(insn, 0);
    let bitoff = read_op(st, insn, 1);
    // Register bit offsets address memory beyond the operand (signed); immediates wrap.
    let (addr, bit) = if insn.op0_kind() == OpKind::Memory && insn.op1_kind() == OpKind::Register {
        let off = sx(size, bitoff);
        let bytes = off.div_euclid(size as i64 * 8) * size as i64;
        (Some(st.ea(insn).wrapping_add(bytes as u64)), off.rem_euclid(size as i64 * 8) as u32)
    } else if insn.op0_kind() == OpKind::Memory {
        (Some(st.ea(insn)), (bitoff as u32) & (size * 8 - 1))
    } else {
        (None, (bitoff as u32) & (size * 8 - 1))
    };
    let v = match addr {
        Some(a) => rdn(a, size),
        None => read_op(st, insn, 0),
    };
    let cf = (v >> bit) & 1 != 0;
    let mn = insn.mnemonic();
    let apply = move |old: u64| match mn {
        Mnemonic::Bts => old | (1 << bit),
        Mnemonic::Btr => old & !(1 << bit),
        _ => old ^ (1 << bit),
    };
    if mn != Mnemonic::Bt {
        match addr {
            Some(a) if insn.has_lock_prefix() => {
                atomic_rmw(a, size, &mut |old| apply(old));
            }
            Some(a) => wrn(a, size, apply(v)),
            None => write_op(st, insn, 0, apply(v)),
        }
    }
    set_flags(st, CF, if cf { CF } else { 0 });
}

fn string_size(m: Mnemonic) -> u32 {
    use Mnemonic::*;
    match m {
        Movsb | Stosb | Lodsb | Cmpsb | Scasb => 1,
        Movsw | Stosw | Lodsw | Cmpsw | Scasw => 2,
        Movsd | Stosd | Lodsd | Cmpsd | Scasd => 4,
        _ => 8,
    }
}

fn string_op(st: &mut State, insn: &Instruction) -> ExecResult {
    if (0..insn.op_count()).any(|i| matches!(insn.op_kind(i), OpKind::MemorySegESI | OpKind::MemoryESEDI)) {
        return Err(Exit::Unimplemented); // 32-bit address size: not emitted by compilers
    }
    let m = insn.mnemonic();
    let size = string_size(m);
    let step = if st.flags & DF != 0 { (size as i64).wrapping_neg() as u64 } else { size as u64 };
    let rep = insn.has_rep_prefix() || insn.has_repe_prefix() || insn.has_repne_prefix();
    let acc = acc_regs(size).0;
    use Mnemonic::*;
    if rep && st.flags & DF == 0 && bulk_string_op(st, m, size) {
        return Ok(Step::Next);
    }
    loop {
        if rep && st.gpr[RCX] == 0 {
            break;
        }
        match m {
            Movsb | Movsw | Movsd | Movsq => {
                let v = rdn(st.gpr[RSI], size);
                wrn(st.gpr[RDI], size, v);
                st.gpr[RSI] = st.gpr[RSI].wrapping_add(step);
                st.gpr[RDI] = st.gpr[RDI].wrapping_add(step);
            }
            Stosb | Stosw | Stosd | Stosq => {
                wrn(st.gpr[RDI], size, st.gpr[RAX]);
                st.gpr[RDI] = st.gpr[RDI].wrapping_add(step);
            }
            Lodsb | Lodsw | Lodsd | Lodsq => {
                let v = rdn(st.gpr[RSI], size);
                st.set_reg(acc, v);
                st.gpr[RSI] = st.gpr[RSI].wrapping_add(step);
            }
            Cmpsb | Cmpsw | Cmpsd | Cmpsq => {
                let a = rdn(st.gpr[RSI], size);
                let b = rdn(st.gpr[RDI], size);
                let (_, f) = sub_flags(size, a, b, 0);
                set_flags(st, ARITH, f);
                st.gpr[RSI] = st.gpr[RSI].wrapping_add(step);
                st.gpr[RDI] = st.gpr[RDI].wrapping_add(step);
            }
            Scasb | Scasw | Scasd | Scasq => {
                let b = rdn(st.gpr[RDI], size);
                let (_, f) = sub_flags(size, st.gpr[RAX], b, 0);
                set_flags(st, ARITH, f);
                st.gpr[RDI] = st.gpr[RDI].wrapping_add(step);
            }
            _ => return Err(Exit::Unimplemented),
        }
        if !rep {
            break;
        }
        st.gpr[RCX] = st.gpr[RCX].wrapping_sub(1);
        if matches!(m, Cmpsb | Cmpsw | Cmpsd | Cmpsq | Scasb | Scasw | Scasd | Scasq) {
            let zf = st.flags & ZF != 0;
            if (insn.has_repe_prefix() && !zf) || (insn.has_repne_prefix() && zf) {
                break;
            }
        }
    }
    Ok(Step::Next)
}

/// Forward `rep movs`/`rep stos` as one host copy/fill. False when the element
/// loop must run (forward-overlapping move: x86 replicates the pattern).
fn bulk_string_op(st: &mut State, m: Mnemonic, size: u32) -> bool {
    use Mnemonic::*;
    let is_movs = matches!(m, Movsb | Movsw | Movsd | Movsq);
    let is_stos = matches!(m, Stosb | Stosw | Stosd | Stosq);
    if !(is_movs || is_stos) {
        return false;
    }
    let Some(n) = st.gpr[RCX].checked_mul(size as u64) else { return false };
    let (dst, src) = (st.gpr[RDI], st.gpr[RSI]);
    if n == 0 || dst.checked_add(n).is_none() || (is_movs && src.checked_add(n).is_none()) {
        return false;
    }
    if is_movs && dst > src && dst < src + n {
        return false;
    }
    let tso = crate::mem::TSO.load(Ordering::Relaxed);
    if tso {
        std::sync::atomic::fence(Ordering::SeqCst);
    }
    unsafe {
        let d = dst as *mut u8;
        if is_movs {
            std::ptr::copy(src as *const u8, d, n as usize);
            st.gpr[RSI] = src + n;
        } else if size == 1 {
            std::ptr::write_bytes(d, st.gpr[RAX] as u8, n as usize);
        } else {
            let v = st.gpr[RAX].to_le_bytes();
            for i in 0..(n as usize / size as usize) {
                std::ptr::copy_nonoverlapping(v.as_ptr(), d.add(size as usize * i), size as usize);
            }
        }
    }
    if tso {
        std::sync::atomic::fence(Ordering::SeqCst);
    }
    st.gpr[RDI] = dst + n;
    st.gpr[RCX] = 0;
    true
}

/// CPU model: Intel, SSE through SSE4.2, POPCNT, CMPXCHG16B, LAHF/SAHF in
/// 64-bit mode, LZCNT. No AVX/OSXSAVE (code paths behind cpuid stay on SSE).
fn cpuid(st: &mut State) {
    let leaf = st.gpr[RAX] as u32;
    let sub = st.gpr[RCX] as u32;
    let (a, b, c, d): (u32, u32, u32, u32) = match leaf {
        0 => (0xd, 0x756e_6547, 0x6c65_746e, 0x4965_6e69), // "GenuineIntel"
        1 => {
            // ecx: SSE3, PCLMUL=no, SSSE3, CX16, SSE4.1, SSE4.2, POPCNT
            let ecx = 1 | (1 << 9) | (1 << 13) | (1 << 19) | (1 << 20) | (1 << 23);
            // edx: FPU TSC CX8 CMOV MMX FXSR SSE SSE2 (+ PSE, MSR, PAE, MCE, APIC, SEP, MTRR, PGE, MCA, PAT, CLFSH)
            let edx = 0x0780_8111 | (1 << 4) | (1 << 15) | (1 << 19) | (1 << 23) | (1 << 24) | (1 << 25) | (1 << 26)
                | 0x0000_6be8;
            (0x0002_06c2, 0x0000_0800, ecx, edx) // Westmere-class family 6
        }
        2 => (0x0055_0301, 0, 0, 0x0007_0000),
        4 => match sub {
            0 => (0x1c00_4121, 0x01c0_003f, 0x3f, 0),
            1 => (0x1c00_4122, 0x01c0_003f, 0x3f, 0),
            2 => (0x1c00_4143, 0x01c0_003f, 0x1ff, 0),
            3 => (0x1c03_c163, 0x02c0_003f, 0x1fff, 6),
            _ => (0, 0, 0, 0),
        },
        7 => (0, 0, 0, 0),
        0xd => (0, 0, 0, 0),
        0x8000_0000 => (0x8000_0008, 0, 0, 0),
        // LAHF/SAHF in 64-bit mode, LZCNT (ABM) / SYSCALL, NX, RDTSCP=no, LM
        0x8000_0001 => (0, 0, 1 | (1 << 5), (1 << 11) | (1 << 20) | (1 << 29)),
        0x8000_0002..=0x8000_0004 => {
            let brand = b"Intel(R) Core(TM) i7 CPU (dxhost)               \0";
            let off = ((leaf - 0x8000_0002) * 16) as usize;
            let w = |i: usize| u32::from_le_bytes([brand[off + i], brand[off + i + 1], brand[off + i + 2], brand[off + i + 3]]);
            (w(0), w(4), w(8), w(12))
        }
        0x8000_0006 => (0, 0, 0x0100_6040, 0),
        0x8000_0007 => (0, 0, 0, 1 << 8), // invariant TSC
        0x8000_0008 => (0x3030, 0, 0, 0),
        _ => (0, 0, 0, 0),
    };
    st.gpr[RAX] = a as u64;
    st.gpr[RBX] = b as u64;
    st.gpr[RCX] = c as u64;
    st.gpr[RDX] = d as u64;
}

/// CRC-32C (Castagnoli, reflected), as the SSE4.2 crc32 instruction.
fn crc32c(mut crc: u32, v: u64, bytes: u32) -> u32 {
    for i in 0..bytes {
        crc ^= ((v >> (8 * i)) & 0xff) as u32;
        for _ in 0..8 {
            crc = if crc & 1 != 0 { (crc >> 1) ^ 0x82f6_3b78 } else { crc >> 1 };
        }
    }
    crc
}

fn is_string_form(insn: &Instruction) -> bool {
    insn.op_count() == 0
        || matches!(
            insn.op0_kind(),
            OpKind::MemoryESRDI | OpKind::MemorySegRSI | OpKind::MemoryESEDI | OpKind::MemorySegESI
        )
        || matches!(insn.op1_kind(), OpKind::MemorySegRSI | OpKind::MemoryESRDI | OpKind::MemorySegESI | OpKind::MemoryESEDI)
}

fn branch_or_read(st: &State, insn: &Instruction) -> u64 {
    match insn.op0_kind() {
        OpKind::NearBranch64 | OpKind::NearBranch32 | OpKind::NearBranch16 => insn.near_branch_target(),
        _ => read_op(st, insn, 0),
    }
}

pub fn exec(eng: &mut Engine, st: &mut State, insn: &Instruction) -> ExecResult {
    use Mnemonic::*;
    let m = insn.mnemonic();
    match m {
        Nop | Pause | Lfence | Sfence | Mfence | Prefetchnta | Prefetcht0 | Prefetcht1 | Prefetcht2 | Prefetchw
        | Emms | Wait | Endbr64 => {
            if m == Emms {
                st.x87.empty = 0xff;
            }
            if m == Mfence {
                std::sync::atomic::fence(Ordering::SeqCst);
            }
        }
        Mov | Movzx => {
            let v = read_op(st, insn, 1);
            write_op(st, insn, 0, v);
        }
        Movsx | Movsxd => {
            let v = sx(op_size(insn, 1), read_op(st, insn, 1)) as u64;
            write_op(st, insn, 0, v);
        }
        Lea => {
            let a = st.ea(insn);
            write_op(st, insn, 0, a);
        }
        Push => {
            let v = read_op(st, insn, 0);
            if insn.stack_pointer_increment() == -2 {
                st.gpr[RSP] = st.gpr[RSP].wrapping_sub(2);
                wr(st.gpr[RSP], v as u16);
            } else {
                push(st, v);
            }
        }
        Pop => {
            if insn.stack_pointer_increment() == 2 {
                let v: u16 = rd(st.gpr[RSP]);
                st.gpr[RSP] = st.gpr[RSP].wrapping_add(2);
                write_op(st, insn, 0, v as u64);
            } else {
                let v = pop(st);
                write_op(st, insn, 0, v); // pop [rsp+x] uses rsp after the increment
            }
        }
        Pushfq | Pushf => {
            let v = ((st.flags & 0x00fc_0fd5) | 2) as u64;
            if m == Pushf {
                st.gpr[RSP] = st.gpr[RSP].wrapping_sub(2);
                wr(st.gpr[RSP], v as u16);
            } else {
                push(st, v);
            }
        }
        Popfq | Popf => {
            let v = if m == Popf {
                let v: u16 = rd(st.gpr[RSP]);
                st.gpr[RSP] = st.gpr[RSP].wrapping_add(2);
                v as u32 | (st.flags & 0xffff_0000)
            } else {
                pop(st) as u32
            };
            st.flags = (st.flags & !0x0024_4dd5) | (v & 0x0024_4dd5) | 2;
        }
        Lahf => {
            let ah = (st.flags & (SF | ZF | AF | PF | CF)) | 2;
            st.set_reg(Register::AH, ah as u64);
        }
        Sahf => {
            let ah = st.reg(Register::AH) as u32;
            set_flags(st, SF | ZF | AF | PF | CF, ah);
        }
        Xchg => {
            let b = read_op(st, insn, 1);
            let old = rmw(st, insn, &mut |_| b);
            write_op(st, insn, 1, old);
        }
        Xadd => {
            let size = op_size(insn, 0);
            let b = read_op(st, insn, 1);
            let mut fl = 0;
            let old = rmw(st, insn, &mut |a| {
                let (r, f) = add_flags(size, a, b, 0);
                fl = f;
                r
            });
            write_op(st, insn, 1, old);
            set_flags(st, ARITH, fl);
        }
        Cmpxchg => {
            let size = op_size(insn, 0);
            let acc_r = acc_regs(size).0;
            let acc = st.reg(acc_r);
            let new = read_op(st, insn, 1);
            let mut swapped = false;
            let old = rmw(st, insn, &mut |cur| {
                swapped = cur & mask(size) == acc;
                if swapped { new } else { cur }
            });
            let (_, f) = sub_flags(size, acc, old, 0);
            set_flags(st, ARITH, f);
            if !swapped {
                st.set_reg(acc_r, old);
            }
        }
        Cmpxchg8b => {
            let a = st.ea(insn);
            let expected = ((st.gpr[RDX] as u32 as u64) << 32) | st.gpr[RAX] as u32 as u64;
            let new = ((st.gpr[RCX] as u32 as u64) << 32) | st.gpr[RBX] as u32 as u64;
            let mut ok = false;
            let old = atomic_rmw(a, 8, &mut |cur| {
                ok = cur == expected;
                if ok { new } else { cur }
            });
            if ok {
                st.flags |= ZF;
            } else {
                st.flags &= !ZF;
                st.gpr[RAX] = old & 0xffff_ffff;
                st.gpr[RDX] = old >> 32;
            }
        }
        Cmpxchg16b => {
            let a = st.ea(insn);
            if a % 16 != 0 {
                return Err(Exit::Fault); // #GP on a misaligned operand
            }
            let expected = ((st.gpr[RDX] as u128) << 64) | st.gpr[RAX] as u128;
            let new = ((st.gpr[RCX] as u128) << 64) | st.gpr[RBX] as u128;
            let old = atomic_cas128(a, expected, new);
            if old == expected {
                st.flags |= ZF;
            } else {
                st.flags &= !ZF;
                st.gpr[RAX] = old as u64;
                st.gpr[RDX] = (old >> 64) as u64;
            }
        }
        Add | Adc | Sub | Sbb | And | Or | Xor | Cmp | Test => alu(st, insn),
        Inc | Dec => {
            let size = op_size(insn, 0);
            let mut fl = 0;
            rmw(st, insn, &mut |a| {
                let (r, f) = if m == Inc { add_flags(size, a, 1, 0) } else { sub_flags(size, a, 1, 0) };
                fl = f;
                r
            });
            set_flags(st, ARITH & !CF, fl);
        }
        Neg => {
            let size = op_size(insn, 0);
            let mut fl = 0;
            rmw(st, insn, &mut |a| {
                let (r, f) = sub_flags(size, 0, a, 0);
                fl = f;
                r
            });
            set_flags(st, ARITH, fl);
        }
        Not => {
            let size = op_size(insn, 0);
            rmw(st, insn, &mut |a| !a & mask(size));
        }
        Shl | Sal | Shr | Sar | Rol | Ror | Rcl | Rcr => return shift(st, insn),
        Shld | Shrd => shld_shrd(st, insn),
        Mul | Imul | Div | Idiv => return mul_div(st, insn),
        Bt | Bts | Btr | Btc => bit_op(st, insn),
        Bsf | Bsr => {
            let size = op_size(insn, 0);
            let v = read_op(st, insn, 1) & mask(size);
            if v == 0 {
                st.flags |= ZF;
            } else {
                st.flags &= !ZF;
                let r = if m == Bsf { v.trailing_zeros() } else { 63 - v.leading_zeros() } as u64;
                write_op(st, insn, 0, r);
            }
        }
        Tzcnt | Lzcnt | Popcnt => {
            let size = op_size(insn, 0);
            let v = read_op(st, insn, 1) & mask(size);
            let bits = size * 8;
            let r = match m {
                Tzcnt => if v == 0 { bits } else { v.trailing_zeros() },
                Lzcnt => if v == 0 { bits } else { v.leading_zeros() - (64 - bits) },
                _ => v.count_ones(),
            } as u64;
            write_op(st, insn, 0, r);
            let f = if m == Popcnt {
                if v == 0 { ZF } else { 0 }
            } else {
                (if r == 0 { ZF } else { 0 }) | (if v == 0 { CF } else { 0 })
            };
            set_flags(st, ARITH, f);
        }
        Crc32 => {
            let crc = st.reg(insn.op0_register()) as u32;
            let n = op_size(insn, 1);
            let v = read_op(st, insn, 1);
            st.set_reg(insn.op0_register(), crc32c(crc, v, n) as u64);
        }
        Bswap => {
            let size = op_size(insn, 0);
            let v = read_op(st, insn, 0);
            let r = if size == 8 { v.swap_bytes() } else { (v as u32).swap_bytes() as u64 };
            write_op(st, insn, 0, r);
        }
        Cbw => {
            let v = st.gpr[RAX] as u8 as i8 as i16 as u16 as u64;
            st.set_reg(Register::AX, v);
        }
        Cwde => st.set_reg(Register::EAX, st.gpr[RAX] as u16 as i16 as i32 as u32 as u64),
        Cdqe => st.gpr[RAX] = st.gpr[RAX] as u32 as i32 as i64 as u64,
        Cwd => {
            let v = if st.gpr[RAX] & 0x8000 != 0 { 0xffff } else { 0 };
            st.set_reg(Register::DX, v);
        }
        Cdq => st.gpr[RDX] = if st.gpr[RAX] & 0x8000_0000 != 0 { 0xffff_ffff } else { 0 },
        Cqo => st.gpr[RDX] = if (st.gpr[RAX] as i64) < 0 { u64::MAX } else { 0 },
        Clc => st.flags &= !CF,
        Stc => st.flags |= CF,
        Cmc => st.flags ^= CF,
        Cld => st.flags &= !DF,
        Std => st.flags |= DF,
        Seto | Setno | Setb | Setae | Sete | Setne | Setbe | Seta | Sets | Setns | Setp | Setnp | Setl | Setge
        | Setle | Setg => {
            let v = cond(st.flags, m) as u64;
            write_op(st, insn, 0, v);
        }
        Cmovo | Cmovno | Cmovb | Cmovae | Cmove | Cmovne | Cmovbe | Cmova | Cmovs | Cmovns | Cmovp | Cmovnp
        | Cmovl | Cmovge | Cmovle | Cmovg => {
            let v = read_op(st, insn, 1); // memory is read even if not taken
            if cond(st.flags, m) {
                write_op(st, insn, 0, v);
            } else if op_size(insn, 0) == 4 {
                // 32-bit cmov zero-extends the destination either way
                let d = read_op(st, insn, 0);
                write_op(st, insn, 0, d);
            }
        }
        Jo | Jno | Jb | Jae | Je | Jne | Jbe | Ja | Js | Jns | Jp | Jnp | Jl | Jge | Jle | Jg => {
            st.rip = if cond(st.flags, m) { insn.near_branch_target() } else { insn.next_ip() };
            return Ok(Step::Jump);
        }
        Jrcxz | Jecxz => {
            let c = if m == Jrcxz { st.gpr[RCX] } else { st.gpr[RCX] & 0xffff_ffff };
            st.rip = if c == 0 { insn.near_branch_target() } else { insn.next_ip() };
            return Ok(Step::Jump);
        }
        Loop | Loope | Loopne => {
            st.gpr[RCX] = st.gpr[RCX].wrapping_sub(1);
            let zf = st.flags & ZF != 0;
            let take = st.gpr[RCX] != 0
                && match m {
                    Loope => zf,
                    Loopne => !zf,
                    _ => true,
                };
            st.rip = if take { insn.near_branch_target() } else { insn.next_ip() };
            return Ok(Step::Jump);
        }
        Jmp => {
            st.rip = branch_or_read(st, insn);
            return Ok(Step::Jump);
        }
        Call => {
            let target = branch_or_read(st, insn);
            push(st, insn.next_ip());
            st.rip = target;
            return Ok(Step::Jump);
        }
        Ret => {
            let ret = pop(st);
            if insn.op_count() > 0 {
                st.gpr[RSP] = st.gpr[RSP].wrapping_add(insn.immediate16() as u64);
            }
            st.rip = ret;
            return Ok(Step::Jump);
        }
        Leave => {
            st.gpr[RSP] = st.gpr[RBP];
            st.gpr[RBP] = pop(st);
        }
        Enter => {
            let size = insn.immediate16() as u64;
            let level = insn.immediate8_2nd() as u64 & 0x1f;
            push(st, st.gpr[RBP]);
            let frame = st.gpr[RSP];
            for i in 1..level {
                let v: u64 = rd(st.gpr[RBP].wrapping_sub(8 * i));
                push(st, v);
            }
            if level > 0 {
                push(st, frame);
            }
            st.gpr[RBP] = frame;
            st.gpr[RSP] = st.gpr[RSP].wrapping_sub(size);
        }
        Movsb | Movsw | Movsd | Movsq | Stosb | Stosw | Stosd | Stosq | Lodsb | Lodsw | Lodsd | Lodsq | Cmpsb
        | Cmpsw | Cmpsd | Cmpsq | Scasb | Scasw | Scasd | Scasq
            if is_string_form(insn) =>
        {
            return string_op(st, insn);
        }
        Cpuid => cpuid(st),
        Rdtsc => {
            eng.tsc = eng.tsc.wrapping_add(1);
            let t = crate::interp::host_ticks().wrapping_add(eng.tsc);
            st.gpr[RAX] = t & 0xffff_ffff;
            st.gpr[RDX] = t >> 32;
        }
        Xgetbv => {
            // Only reached if guest code ignores OSXSAVE: x87 + SSE state enabled.
            st.gpr[RAX] = 3;
            st.gpr[RDX] = 0;
        }
        Int3 | Hlt | Ud2 | Int | Syscall => return Err(Exit::Halt),
        Xlatb => {
            let a = st.gpr[RBX].wrapping_add(st.gpr[RAX] & 0xff);
            let v: u8 = rd(a);
            st.set_reg(Register::AL, v as u64);
        }
        _ => {
            if let Some(r) = crate::fpu::exec(st, insn) {
                return r;
            }
            if let Some(r) = crate::sse::exec(st, insn) {
                return r;
            }
            return Err(Exit::Unimplemented);
        }
    }
    Ok(Step::Next)
}
