//! Differential tester for the x86_64 core: random 64-bit instructions run in
//! Unicorn (reference, Haswell model) and in dxcpu's x64 interpreter; GPRs,
//! defined flags, xmm registers and memory are compared after each one.
//!
//!   cargo run --release --example difftest64 -- [int|sse] [iterations] [seed]
//!
//! dxcpu's x64 core uses host addresses directly, so Unicorn maps its own copy
//! of the test region at the address of dxcpu's buffer.

use dxcpu::state::{Exit, flags};
use dxcpu::x64::interp::Engine;
use dxcpu::x64::*;
use iced_x86::{
    Decoder, DecoderOptions, Formatter, Instruction, InstructionInfoFactory, IntelFormatter, Mnemonic, OpAccess,
    OpKind, Register, RflagsBits,
};
use std::ffi::c_void;

#[link(name = "unicorn")]
unsafe extern "C" {
    fn uc_open(arch: i32, mode: i32, uc: *mut *mut c_void) -> i32;
    fn uc_close(uc: *mut c_void) -> i32;
    fn uc_mem_map_ptr(uc: *mut c_void, addr: u64, size: usize, perms: u32, ptr: *mut c_void) -> i32;
    fn uc_reg_write(uc: *mut c_void, regid: i32, value: *const c_void) -> i32;
    fn uc_reg_read(uc: *mut c_void, regid: i32, value: *mut c_void) -> i32;
    fn uc_emu_start(uc: *mut c_void, begin: u64, until: u64, timeout: u64, count: usize) -> i32;
    fn uc_ctl(uc: *mut c_void, control: u32, ...) -> i32;
}

const UC_ARCH_X86: i32 = 4;
const UC_MODE_64: i32 = 8;
const UC_CTL_TB_REMOVE_CACHE_W: u32 = 1207959561;
const UC_CTL_CPU_MODEL_W: u32 = 1140850695;
const UC_CPU_X86_HASWELL: i32 = 19;
// rax rcx rdx rbx rsp rbp rsi rdi r8-r15
const UC_REGS: [i32; 16] = [35, 38, 40, 37, 44, 36, 43, 39, 106, 107, 108, 109, 110, 111, 112, 113];
const UC_RIP: i32 = 41;
const UC_RFLAGS: i32 = 253;
const UC_XMM0: i32 = 122;
const UC_MXCSR: i32 = 249;
const UC_FP0: i32 = 82; // FP0-7 hold the MMX registers in their mantissas
const NAMES: [&str; 16] =
    ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"];

const MEM_SIZE: usize = 1 << 20;
const CODE: u64 = 0x1000;
const DATA: u64 = 0x10000;
const DATA_SIZE: u64 = 0x1000;
const STACK: u64 = 0x80000;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Family {
    Int,
    Sse,
}

fn family_of(m: Mnemonic) -> Option<Family> {
    let s = format!("{:?}", m);
    use Mnemonic::*;
    if matches!(
        m,
        Mov | Movzx | Movsx | Movsxd | Lea | Push | Pop | Xchg | Xadd | Cmpxchg | Add | Adc | Sub | Sbb | And | Or
            | Xor | Cmp | Test | Inc | Dec | Neg | Not | Shl | Sal | Shr | Sar | Rol | Ror | Rcl | Rcr | Shld | Shrd
            | Mul | Imul | Div | Idiv | Bt | Bts | Btr | Btc | Bsf | Bsr | Bswap | Cbw | Cwde | Cdqe | Cwd | Cdq
            | Cqo | Clc | Stc | Cmc | Lahf | Sahf | Movsb | Movsw | Movsq | Stosb | Stosw | Stosd | Stosq | Lodsb
            | Lodsw | Lodsd | Lodsq | Cmpsb | Cmpsw | Cmpsq | Scasb | Scasw | Scasd | Scasq | Popcnt | Lzcnt
            | Tzcnt | Crc32
    ) || s.starts_with("Set")
        || s.starts_with("Cmov")
    {
        return Some(Family::Int);
    }
    if s.starts_with('F') {
        return None;
    }
    Some(Family::Sse)
}

fn acceptable(insn: &Instruction, fam: Family, info: &mut InstructionInfoFactory) -> bool {
    if insn.is_invalid() || insn.has_rep_prefix() || insn.has_repne_prefix() || insn.has_repe_prefix() {
        return false;
    }
    let m = insn.mnemonic();
    let code = format!("{:?}", insn.code());
    if code.contains("F6r1") || code.contains("F7r1") {
        return false; // undocumented TEST alias
    }
    for i in 0..insn.op_count() {
        if insn.op_kind(i) == OpKind::Register {
            let r = insn.op_register(i);
            if r.is_dr() || r.is_cr() || r.is_tr() || r.is_segment_register() {
                return false;
            }
        }
    }
    if family_of(m) != Some(fam) {
        return false;
    }
    // Unicorn bugs: legacy cmpps/pd/ss/sd with imm8 >= 8 raise #UD (hardware ignores
    // the upper bits); horizontal add/sub with the same source and destination
    // register compute in place.
    if matches!(m, Mnemonic::Cmpps | Mnemonic::Cmppd | Mnemonic::Cmpss | Mnemonic::Cmpsd)
        && insn.op_count() == 3 && insn.immediate8() >= 8
    {
        return false;
    }
    let sm = format!("{:?}", m);
    if (sm.starts_with("Phadd") || sm.starts_with("Phsub") || sm.starts_with("Hadd") || sm.starts_with("Hsub"))
        && insn.op0_kind() == OpKind::Register && insn.op1_kind() == OpKind::Register
        && insn.op0_register() == insn.op1_register()
    {
        return false;
    }
    // approximations: Unicorn computes exact results
    if matches!(m, Mnemonic::Rcpps | Mnemonic::Rcpss | Mnemonic::Rsqrtps | Mnemonic::Rsqrtss) {
        return false;
    }
    if matches!(m, Mnemonic::Pushfq | Mnemonic::Popfq | Mnemonic::Pushf | Mnemonic::Popf) {
        return false;
    }
    // Unicorn (QEMU) applies REX to lahf/sahf (spl instead of ah); hardware ignores it.
    if matches!(m, Mnemonic::Lahf | Mnemonic::Sahf) && insn.len() > 1 {
        return false;
    }
    if fam == Family::Sse {
        let vec = (0..insn.op_count())
            .any(|i| insn.op_kind(i) == OpKind::Register && (insn.op_register(i).is_xmm() || insn.op_register(i).is_mm()));
        // Unicorn applies REX.R/B to MMX register numbers (hardware ignores them).
        let mmx = (0..insn.op_count())
            .any(|i| insn.op_kind(i) == OpKind::Register && insn.op_register(i).is_mm());
        if mmx && has_rex(insn) {
            return false;
        }
        if !vec || code.starts_with("EVEX") || code.starts_with("VEX")
            || code.starts_with("XOP") || code.starts_with("Bnd") || code.contains("k1")
        {
            return false;
        }
    }
    for i in 0..insn.op_count() {
        match insn.op_kind(i) {
            OpKind::Memory => {
                if insn.memory_base() != Register::RBX
                    || insn.memory_index() != Register::None
                    || (insn.memory_displacement64() as i64).abs() > 1024
                    || !matches!(insn.segment_prefix(), Register::None | Register::DS | Register::SS | Register::ES)
                {
                    return false;
                }
            }
            OpKind::MemorySegRSI | OpKind::MemoryESRDI => {}
            OpKind::Register
            | OpKind::Immediate8
            | OpKind::Immediate16
            | OpKind::Immediate32
            | OpKind::Immediate64
            | OpKind::Immediate8to16
            | OpKind::Immediate8to32
            | OpKind::Immediate8to64
            | OpKind::Immediate32to64
            | OpKind::Immediate8_2nd => {}
            _ => return false,
        }
    }
    let ii = info.info(insn);
    for r in ii.used_registers() {
        let reg = r.register().full_register();
        let writes = !matches!(r.access(), OpAccess::Read | OpAccess::CondRead | OpAccess::None);
        if r.register().is_segment_register() {
            if writes {
                return false;
            }
            continue;
        }
        if writes && reg == Register::RBX {
            return false;
        }
        if writes && reg == Register::RSP && !matches!(m, Mnemonic::Push | Mnemonic::Pop) {
            return false;
        }
        if writes && matches!(reg, Register::RSI | Register::RDI) && !is_string(m) {
            return false;
        }
    }
    true
}

thread_local! {
    static BYTES: std::cell::RefCell<Vec<u8>> = const { std::cell::RefCell::new(Vec::new()) };
}
fn has_rex(insn: &Instruction) -> bool {
    // prefix bytes are everything before the first 0F opcode byte
    BYTES.with(|b| {
        let b = b.borrow();
        b[..insn.len()].iter().take_while(|&&x| x != 0x0f).any(|&x| (0x40..0x50).contains(&x))
    })
}

fn is_string(m: Mnemonic) -> bool {
    let s = format!("{:?}", m);
    ["Movs", "Stos", "Lods", "Cmps", "Scas"].iter().any(|p| s.starts_with(p)) && m != Mnemonic::Movsx
        && m != Mnemonic::Movsxd
}

fn undefined_flags(insn: &Instruction) -> u32 {
    let u = insn.rflags_undefined();
    let mut f = 0;
    if u & RflagsBits::CF != 0 { f |= flags::CF; }
    if u & RflagsBits::PF != 0 { f |= flags::PF; }
    if u & RflagsBits::AF != 0 { f |= flags::AF; }
    if u & RflagsBits::ZF != 0 { f |= flags::ZF; }
    if u & RflagsBits::SF != 0 { f |= flags::SF; }
    if u & RflagsBits::OF != 0 { f |= flags::OF; }
    if matches!(insn.mnemonic(), Mnemonic::Shl | Mnemonic::Sal | Mnemonic::Shr | Mnemonic::Sar | Mnemonic::Rol
        | Mnemonic::Ror | Mnemonic::Rcl | Mnemonic::Rcr | Mnemonic::Shld | Mnemonic::Shrd) {
        f |= flags::OF | flags::AF;
    }
    f
}

struct Uc(*mut c_void);
impl Drop for Uc {
    fn drop(&mut self) {
        unsafe { uc_close(self.0) };
    }
}
fn wreg(uc: &Uc, id: i32, v: u64) {
    unsafe { uc_reg_write(uc.0, id, &v as *const u64 as *const c_void) };
}
fn rreg(uc: &Uc, id: i32) -> u64 {
    let mut v = 0u64;
    unsafe { uc_reg_read(uc.0, id, &mut v as *mut u64 as *mut c_void) };
    v
}

fn region() -> &'static mut [u8] {
    let layout = std::alloc::Layout::from_size_align(MEM_SIZE, 0x10000).unwrap();
    unsafe { std::slice::from_raw_parts_mut(std::alloc::alloc_zeroed(layout), MEM_SIZE) }
}

/// `seq` mode: random instruction sequences with forward conditional jumps,
/// interpreter vs JIT (exercises flag liveness across instructions and blocks).
fn seq_main(iterations: usize, seed: u64) {
    let mut rng = Rng(seed | 1);
    let mem = region();
    let base = mem.as_ptr() as u64;
    let code = base + CODE;
    let mut info = InstructionInfoFactory::new();
    let mut fmt = IntelFormatter::new();
    let mut eng = Engine::new(u64::MAX - 0x10, u64::MAX);
    let mut jit = dxcpu::x64::jit::JitEngine::new(u64::MAX - 0x10, u64::MAX);
    let mut failures = 0;
    for it in 0..iterations {
        // pick instructions
        let n = 4 + rng.next() as usize % 24;
        let mut items: Vec<Vec<u8>> = Vec::new(); // instruction bytes; jcc placeholders are empty
        let mut jumps: Vec<(usize, u8, usize)> = Vec::new(); // (item index, cc, target item)
        while items.len() < n {
            if rng.next() % 4 == 0 && items.len() + 2 < n {
                let tgt = items.len() + 1 + rng.next() as usize % (n - items.len() - 1);
                jumps.push((items.len(), (rng.next() % 16) as u8, tgt));
                items.push(Vec::new());
                continue;
            }
            let mut bytes = [0u8; 16];
            for b in bytes.iter_mut() {
                *b = rng.next() as u8;
            }
            let mut dec = Decoder::with_ip(64, &bytes, code, DecoderOptions::NONE);
            let insn = dec.decode();
            if !acceptable(&insn, Family::Int, &mut info) || matches!(insn.mnemonic(), Mnemonic::Hlt | Mnemonic::Int | Mnemonic::Int1 | Mnemonic::Int3 | Mnemonic::Into | Mnemonic::Ud0 | Mnemonic::Ud1 | Mnemonic::Ud2 | Mnemonic::Syscall | Mnemonic::Cpuid | Mnemonic::Rdtsc | Mnemonic::Rdtscp | Mnemonic::Rdrand | Mnemonic::Rdseed | Mnemonic::Rdpid | Mnemonic::Lahf) {
                continue;
            }
            if insn.rflags_undefined() != 0 {
                continue; // undefined flags may legitimately differ
            }
            if insn.mnemonic() == Mnemonic::Pop && insn.op0_kind() == OpKind::Register && insn.op0_register().full_register() == Register::RSP {
                continue;
            }
            items.push(bytes[..insn.len()].to_vec());
        }
        // layout: jcc rel32 = 6 bytes
        let mut offs = Vec::new();
        let mut o = 0usize;
        for it in &items {
            offs.push(o);
            o += if it.is_empty() { 6 } else { it.len() };
        }
        offs.push(o);
        let mut prog = Vec::new();
        for (i, it) in items.iter().enumerate() {
            if it.is_empty() {
                let &(_, cc, t) = jumps.iter().find(|j| j.0 == i).unwrap();
                let rel = offs[t] as i64 - (offs[i] + 6) as i64;
                prog.extend_from_slice(&[0x0f, 0x80 | cc]);
                prog.extend_from_slice(&(rel as i32).to_le_bytes());
            } else {
                prog.extend_from_slice(it);
            }
        }
        let end = code + prog.len() as u64;
        mem[CODE as usize..CODE as usize + prog.len()].copy_from_slice(&prog);
        mem[CODE as usize + prog.len()] = 0xF4;
        mem[(STACK - 512) as usize..(STACK + 512) as usize].fill(0x5a);
        for i in 0..(DATA_SIZE as usize) {
            mem[DATA as usize + i] = rng.next() as u8;
        }
        let mut st = State::new();
        for i in 0..16 {
            st.gpr[i] = match rng.next() % 4 {
                0 => rng.next() % 64,
                1 => rng.next() as u32 as u64,
                _ => rng.next(),
            };
        }
        st.gpr[RBX] = base + DATA + 0x800;
        st.gpr[RSI] = base + DATA + 0x400;
        st.gpr[RDI] = base + DATA + 0xC00;
        st.gpr[RSP] = base + STACK;
        st.flags = 0x202 | (rng.next() as u32 & flags::ARITH);
        st.rip = code;
        let snapshot = mem.to_vec();
        let mut si = st;
        eng.flush();
        let ei = eng.run(&mut si, end);
        let mem_i = mem.to_vec();
        mem.copy_from_slice(&snapshot);
        let mut sj = st;
        dxcpu::x64::interp::invalidate_code();
        let ej = jit.run(&mut sj, end);
        let mut diffs = Vec::new();
        if ei != ej {
            diffs.push(format!("exit {:?} vs {:?}", ei, ej));
        } else if ei == Exit::Stop {
            for i in 0..16 {
                if si.gpr[i] != sj.gpr[i] {
                    diffs.push(format!("{}: interp {:#x} jit {:#x}", NAMES[i], si.gpr[i], sj.gpr[i]));
                }
            }
            const FL: u32 = 0x8c5;
            if (si.flags ^ sj.flags) & FL != 0 {
                diffs.push(format!("flags: interp {:#x} jit {:#x}", si.flags & FL, sj.flags & FL));
            }
            if mem_i[..] != mem[..] {
                diffs.push("memory differs".into());
            }
        }
        if !diffs.is_empty() {
            failures += 1;
            println!("MISMATCH in sequence {} (seed {}):", it, seed);
            let mut dec = Decoder::with_ip(64, &prog, code, DecoderOptions::NONE);
            for insn in &mut dec {
                let mut t = String::new();
                fmt.format(&insn, &mut t);
                println!("   +{:3x}  {}", insn.ip() - code, t);
            }
            println!("   in: gpr {:016x?} flags {:#x}", st.gpr, st.flags);
            for d in diffs {
                println!("   {}", d);
            }
            if failures >= 10 {
                break;
            }
        }
    }
    println!("{} sequences, {} mismatches", iterations, failures);
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.get(1).map(|s| s.as_str()) == Some("seq") {
        let iterations: usize = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(5000);
        let seed: u64 = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(0x1234_5678);
        return seq_main(iterations, seed);
    }
    let fam = match args.get(1).map(|s| s.as_str()) {
        Some("sse") => Family::Sse,
        _ => Family::Int,
    };
    let iterations: usize = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(20000);
    let seed: u64 = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(0x1234_5678);
    let mut rng = Rng(seed | 1);
    let mem_uc = region();
    let mem_ip = region();
    let base = mem_ip.as_ptr() as u64;

    let mut uc_raw = std::ptr::null_mut();
    unsafe {
        assert_eq!(uc_open(UC_ARCH_X86, UC_MODE_64, &mut uc_raw), 0);
        assert_eq!(uc_ctl(uc_raw, UC_CTL_CPU_MODEL_W, UC_CPU_X86_HASWELL), 0);
        assert_eq!(uc_mem_map_ptr(uc_raw, base, MEM_SIZE, 7, mem_uc.as_mut_ptr() as *mut c_void), 0);
    }
    let uc = Uc(uc_raw);
    let mut eng = Engine::new(u64::MAX - 0x10, u64::MAX);
    // DIFFTEST_JIT=1: test the JIT instead of the interpreter
    let use_jit = std::env::var("DIFFTEST_JIT").is_ok();
    let mut jit = dxcpu::x64::jit::JitEngine::new(u64::MAX - 0x10, u64::MAX);
    let mut info = InstructionInfoFactory::new();
    let mut fmt = IntelFormatter::new();
    let (mut tested, mut failures) = (0usize, 0usize);
    let mut per_mnemonic: std::collections::HashMap<String, (usize, usize)> = Default::default();
    let mut unimpl: std::collections::BTreeMap<String, usize> = Default::default();
    let code = base + CODE;

    while tested < iterations && failures < 40 {
        let mut bytes = [0u8; 16];
        for b in bytes.iter_mut() {
            *b = rng.next() as u8;
        }
        // Bias towards the 0F 38 / 0F 3A maps (SSSE3, SSE4.1/4.2) and REX.W forms,
        // which uniform random bytes almost never hit.
        if fam == Family::Sse && rng.next() % 2 == 0 {
            let mut i = 0;
            if rng.next() % 2 == 0 {
                bytes[i] = 0x66;
                i += 1;
            }
            if rng.next() % 3 == 0 {
                bytes[i] = 0x40 | (rng.next() as u8 & 0xf);
                i += 1;
            }
            bytes[i] = 0x0f;
            bytes[i + 1] = if rng.next() % 2 == 0 { 0x38 } else { 0x3a };
        } else if fam == Family::Sse && rng.next() % 4 == 0 {
            bytes[0] = [0x66, 0xf2, 0xf3][rng.next() as usize % 3];
            bytes[1] = 0x48 | (rng.next() as u8 & 7);
            bytes[2] = 0x0f;
        }
        BYTES.with(|b| *b.borrow_mut() = bytes.to_vec());
        let mut dec = Decoder::with_ip(64, &bytes, code, DecoderOptions::NONE);
        let insn = dec.decode();
        if !acceptable(&insn, fam, &mut info) {
            continue;
        }
        let len = insn.len();
        for m in [&mut *mem_uc, &mut *mem_ip] {
            m[CODE as usize..CODE as usize + len].copy_from_slice(&bytes[..len]);
            m[CODE as usize + len] = 0xF4;
            m[(STACK - 256) as usize..(STACK + 256) as usize].fill(0x5a);
        }
        for i in 0..(DATA_SIZE as usize) {
            let v = rng.next() as u8;
            mem_uc[DATA as usize + i] = v;
            mem_ip[DATA as usize + i] = v;
        }
        let mut st = State::new();
        for i in 0..16 {
            st.gpr[i] = match rng.next() % 4 {
                0 => rng.next() % 64,
                1 => rng.next() as u32 as u64,
                _ => rng.next(),
            };
        }
        st.gpr[RBX] = base + DATA + 0x800;
        st.gpr[RSI] = base + DATA + 0x400;
        st.gpr[RDI] = base + DATA + 0xC00;
        st.gpr[RSP] = base + STACK;
        st.flags = 0x202 | (rng.next() as u32 & flags::ARITH);
        st.rip = code;
        for x in st.xmm.iter_mut() {
            for b in x.iter_mut() {
                *b = rng.next() as u8;
            }
        }
        for i in 0..16 {
            wreg(&uc, UC_REGS[i], st.gpr[i]);
        }
        wreg(&uc, UC_RFLAGS, st.flags as u64);
        for i in 0..16 {
            unsafe { uc_reg_write(uc.0, UC_XMM0 + i as i32, st.xmm[i].as_ptr() as *const c_void) };
        }
        for i in 0..8 {
            st.mm[i] = rng.next();
            let mut fp = [0u8; 16];
            fp[..8].copy_from_slice(&st.mm[i].to_le_bytes());
            fp[8] = 0xff;
            fp[9] = 0xff;
            unsafe { uc_reg_write(uc.0, UC_FP0 + i as i32, fp.as_ptr() as *const c_void) };
        }
        wreg(&uc, UC_MXCSR, 0x1f80);
        let before = st;

        unsafe { uc_ctl(uc.0, UC_CTL_TB_REMOVE_CACHE_W, code, code + 32) };
        let uc_err = unsafe { uc_emu_start(uc.0, code, 0, 0, 1) };
        eng.flush();
        if std::env::var("DIFFTEST_TRACE").is_ok() {
            let mut t = String::new();
            fmt.format(&insn, &mut t);
            eprintln!("{} {:016x?} flags {:#x}", t, st.gpr, st.flags);
        }
        let exit = if use_jit {
            dxcpu::x64::interp::invalidate_code();
            jit.run(&mut st, code + len as u64)
        } else {
            eng.run(&mut st, code + len as u64)
        };
        if exit == Exit::Unimplemented {
            *unimpl.entry(format!("{:?}", insn.mnemonic())).or_default() += 1;
            continue;
        }
        tested += 1;
        let mut text = String::new();
        fmt.format(&insn, &mut text);
        let e = per_mnemonic.entry(format!("{:?}", insn.mnemonic())).or_default();
        e.0 += 1;

        let mut diffs = Vec::new();
        let urip = rreg(&uc, UC_RIP);
        // Unicorn reports #DE by leaving rip at the faulting instruction.
        let uc_fault = uc_err != 0 || urip == code;
        if uc_fault || exit != Exit::Stop {
            if !(uc_fault && exit == Exit::Fault) {
                diffs.push(format!("exit: unicorn err {} vs dxcpu {:?}", uc_err, exit));
            }
        } else {
            for i in 0..16 {
                let u = rreg(&uc, UC_REGS[i]);
                if u != st.gpr[i] {
                    diffs.push(format!("{}: unicorn {:#018x} dxcpu {:#018x}", NAMES[i], u, st.gpr[i]));
                }
            }
            if urip != st.rip {
                diffs.push(format!("rip: unicorn {:#x} dxcpu {:#x}", urip, st.rip));
            }
            let mut fmask = (flags::ARITH | flags::DF) & !undefined_flags(&insn);
            if use_jit {
                fmask &= !flags::AF; // the JIT does not track AF
            }
            let uf = rreg(&uc, UC_RFLAGS) as u32;
            if (uf ^ st.flags) & fmask != 0 {
                diffs.push(format!("rflags: unicorn {:#x} dxcpu {:#x} (mask {:#x})", uf & fmask, st.flags & fmask, fmask));
            }
            for i in 0..16 {
                let mut x = [0u8; 16];
                unsafe { uc_reg_read(uc.0, UC_XMM0 + i as i32, x.as_mut_ptr() as *mut c_void) };
                if x != st.xmm[i] {
                    diffs.push(format!("xmm{}: unicorn {:02x?} dxcpu {:02x?}", i, x, st.xmm[i]));
                }
            }
            for i in 0..8 {
                let mut fp = [0u8; 16];
                unsafe { uc_reg_read(uc.0, UC_FP0 + i as i32, fp.as_mut_ptr() as *mut c_void) };
                let u = u64::from_le_bytes(fp[..8].try_into().unwrap());
                if u != st.mm[i] {
                    diffs.push(format!("mm{}: unicorn {:#018x} dxcpu {:#018x}", i, u, st.mm[i]));
                }
            }
            let um = rreg(&uc, UC_MXCSR) as u32;
            if fam == Family::Sse && (um ^ st.mxcsr) & 0xffc0 != 0 {
                diffs.push(format!("mxcsr: unicorn {:#x} dxcpu {:#x}", um, st.mxcsr));
            }
            let d = DATA as usize..(DATA + DATA_SIZE) as usize;
            if mem_uc[d.clone()] != mem_ip[d] {
                diffs.push("data memory differs".into());
            }
            let s = (STACK - 64) as usize..(STACK + 64) as usize;
            if mem_uc[s.clone()] != mem_ip[s] {
                diffs.push("stack memory differs".into());
            }
        }
        if !diffs.is_empty() {
            failures += 1;
            e.1 += 1;
            println!("MISMATCH  {:<44} bytes {:02x?}", text, &bytes[..len]);
            println!("   in: gpr {:016x?} flags {:#x}", before.gpr, before.flags);
            for d in diffs {
                println!("   {}", d);
            }
        }
    }
    println!("\n{} instructions tested, {} mismatches", tested, failures);
    let mut bad: Vec<_> = per_mnemonic.iter().filter(|(_, v)| v.1 > 0).collect();
    bad.sort();
    for (m, (n, f)) in bad {
        println!("  {:<12} {}/{} failed", m, f, n);
    }
    if let Ok(f) = std::env::var("DIFFTEST_SHOW") {
        for name in f.split(',') {
            let v = per_mnemonic.get(name).copied().unwrap_or_default();
            println!("{}: {} tested, {} bad", name, v.0, v.1);
        }
    }
    if !unimpl.is_empty() {
        println!("unimplemented (skipped): {:?}", unimpl);
    }
}
