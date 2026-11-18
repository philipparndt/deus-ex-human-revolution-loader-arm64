//! x86_64 interpreter: hand-written programs with known results (complements
//! the random single-instruction difftest64 against Unicorn).

use dxcpu::state::Exit;
use dxcpu::x64::interp::Engine;
use dxcpu::x64::*;
use iced_x86::code_asm::*;

const STOP: u64 = 0xdead_0000;

struct Mem {
    buf: Vec<u8>,
}
impl Mem {
    fn new() -> Mem {
        Mem { buf: vec![0u8; 1 << 20] }
    }
    fn base(&self) -> u64 {
        (self.buf.as_ptr() as u64 + 0xfff) & !0xfff
    }
    fn code(&self) -> u64 {
        self.base()
    }
    fn data(&self) -> u64 {
        self.base() + 0x10000
    }
    fn stack(&self) -> u64 {
        self.base() + 0x80000
    }
}

/// Assemble at the code address; the program ends with `ret` to STOP. Runs in
/// the interpreter and in the JIT (from the same initial memory) and checks
/// that both agree; returns the JIT's result.
fn run(f: impl FnOnce(&mut CodeAssembler, &Mem) -> Result<(), IcedError>, init: impl FnOnce(&mut State, &Mem)) -> (State, Mem) {
    let m = Mem::new();
    let mut a = CodeAssembler::new(64).unwrap();
    f(&mut a, &m).unwrap();
    a.ret().unwrap();
    let bytes = a.assemble(m.code()).unwrap();
    unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), m.code() as *mut u8, bytes.len()) };
    let mut init_st = State::new();
    init_st.rip = m.code();
    init_st.gpr[RSP] = m.stack() - 8;
    unsafe { *((m.stack() - 8) as *mut u64) = STOP };
    init(&mut init_st, &m);
    let snapshot = m.buf.clone();
    let region = || unsafe { std::slice::from_raw_parts_mut(m.buf.as_ptr() as *mut u8, m.buf.len()) };

    let mut s_int = init_st;
    let exit = Engine::new(u64::MAX - 16, u64::MAX).run(&mut s_int, STOP);
    assert_eq!(exit, Exit::Stop, "interpreter exit at rip {:#x}", s_int.fault_rip);
    let mem_i = m.buf.clone();

    region().copy_from_slice(&snapshot);
    dxcpu::x64::interp::invalidate_code();
    let mut s_jit = init_st;
    let exit = dxcpu::x64::jit::JitEngine::new(u64::MAX - 16, u64::MAX).run(&mut s_jit, STOP);
    assert_eq!(exit, Exit::Stop, "jit exit at rip {:#x}", s_jit.fault_rip);
    assert_eq!(s_int.gpr, s_jit.gpr, "gpr (interpreter vs jit)");
    const FL: u32 = 0x8c5; // CF PF ZF SF OF
    assert_eq!(s_int.flags & FL, s_jit.flags & FL, "flags (interpreter vs jit)");
    assert_eq!(s_int.xmm, s_jit.xmm, "xmm (interpreter vs jit)");
    assert!(mem_i == m.buf, "memory (interpreter vs jit)");
    (s_jit, m)
}

#[test]
fn recursive_fib_with_calls() {
    // fib(n) = n < 2 ? n : fib(n-1) + fib(n-2), SysV style (rdi in, rax out)
    let (st, _) = run(
        |a, _| {
            let mut fib = a.create_label();
            let mut small = a.create_label();
            a.mov(rdi, 20u64)?;
            a.call(fib)?;
            a.ret()?;
            a.set_label(&mut fib)?;
            a.cmp(rdi, 2)?;
            a.jb(small)?;
            a.push(rbx)?;
            a.push(rdi)?;
            a.dec(rdi)?;
            a.call(fib)?;
            a.mov(rbx, rax)?;
            a.pop(rdi)?;
            a.sub(rdi, 2)?;
            a.call(fib)?;
            a.add(rax, rbx)?;
            a.pop(rbx)?;
            a.ret()?;
            a.set_label(&mut small)?;
            a.mov(rax, rdi)?;
            a.ret()
        },
        |_, _| {},
    );
    assert_eq!(st.gpr[RAX], 6765);
}

#[test]
fn rip_relative_and_extended_registers() {
    let (st, _) = run(
        |a, _| {
            let mut val = a.create_label();
            let mut done = a.create_label();
            a.mov(r12, qword_ptr(val))?;
            a.lea(r13, qword_ptr(val))?;
            a.mov(r14d, 0xffff_ffffu32)?; // 32-bit write zero-extends
            a.mov(r15, -1i64)?;
            a.mov(r15b, 0x12)?; // 8-bit write merges
            a.mov(sil, 0x34)?; // REX byte register
            a.jmp(done)?;
            a.set_label(&mut val)?;
            a.dq(&[0x1122_3344_5566_7788])?;
            a.set_label(&mut done)?;
            a.mov(rax, r13)?;
            a.zero_bytes()
        },
        |st, _| st.gpr[RSI] = 0xaaaa_aaaa_aaaa_aaaa,
    );
    assert_eq!(st.gpr[12], 0x1122_3344_5566_7788);
    assert_eq!(unsafe { *(st.gpr[13] as *const u64) }, 0x1122_3344_5566_7788);
    assert_eq!(st.gpr[14], 0xffff_ffff);
    assert_eq!(st.gpr[15], 0xffff_ffff_ffff_ff12);
    assert_eq!(st.gpr[RSI], 0xaaaa_aaaa_aaaa_aa34);
}

#[test]
fn wide_mul_div() {
    let (st, _) = run(
        |a, _| {
            a.mov(rax, 0xffff_ffff_ffff_ffffu64)?;
            a.mov(rcx, 0xffff_ffff_ffff_fffeu64)?;
            a.mul(rcx)?; // rdx:rax = (2^64-1)(2^64-2)
            a.mov(r8, rax)?;
            a.mov(r9, rdx)?;
            a.mov(rcx, 0xffff_ffff_ffff_ffffu64)?;
            a.div(rcx)?; // back to 2^64-2, remainder 0
            a.mov(r10, rax)?;
            a.mov(r11, rdx)?;
            a.mov(rax, -7i64)?;
            a.cqo()?;
            a.mov(rcx, 2u64)?;
            a.idiv(rcx)?; // -3 rem -1
            a.test(r8, r8)?; // flags after mul/div are undefined: end with defined ones
            a.zero_bytes()
        },
        |_, _| {},
    );
    assert_eq!(st.gpr[8], 2);
    assert_eq!(st.gpr[9], 0xffff_ffff_ffff_fffd);
    assert_eq!(st.gpr[10], 0xffff_ffff_ffff_fffe);
    assert_eq!(st.gpr[11], 0);
    assert_eq!(st.gpr[RAX] as i64, -3);
    assert_eq!(st.gpr[RDX] as i64, -1);
}

#[test]
fn crc32c_check_value() {
    // CRC-32C("123456789") = 0xE3069283 (init ~0, final xor ~0)
    let (st, m) = run(
        |a, m| {
            let mut lp = a.create_label();
            a.mov(eax, -1i32)?;
            a.mov(rsi, m.data())?;
            a.mov(ecx, 9u32)?;
            a.set_label(&mut lp)?;
            a.crc32(eax, byte_ptr(rsi))?;
            a.inc(rsi)?;
            a.dec(ecx)?;
            a.jnz(lp)?;
            a.not(eax)?;
            a.zero_bytes()
        },
        |_, m| unsafe { std::ptr::copy_nonoverlapping(b"123456789".as_ptr(), m.data() as *mut u8, 9) },
    );
    let _ = m;
    assert_eq!(st.gpr[RAX] as u32, 0xE306_9283);
}

#[test]
fn cmpxchg16b_and_lock_xadd() {
    let (st, m) = run(
        |a, m| {
            a.mov(rdi, m.data())?;
            a.mov(rax, 1u64)?;
            a.mov(rdx, 2u64)?;
            a.mov(rbx, 3u64)?;
            a.mov(rcx, 4u64)?;
            a.lock().cmpxchg16b(xmmword_ptr(rdi))?; // matches: store 3,4
            a.setz(r8b)?;
            a.lock().cmpxchg16b(xmmword_ptr(rdi))?; // now fails: rdx:rax = 4:3
            a.setz(r9b)?;
            a.mov(r10, 5u64)?;
            a.lock().xadd(qword_ptr(rdi + 16), r10)?;
            a.zero_bytes()
        },
        |st, m| unsafe {
            *(m.data() as *mut u64) = 1;
            *((m.data() + 8) as *mut u64) = 2;
            *((m.data() + 16) as *mut u64) = 100;
            st.gpr[8] = 0;
            st.gpr[9] = 0;
        },
    );
    assert_eq!(st.gpr[8] & 0xff, 1);
    assert_eq!(st.gpr[9] & 0xff, 0);
    assert_eq!((st.gpr[RAX], st.gpr[RDX]), (3, 4));
    assert_eq!(st.gpr[10], 100);
    assert_eq!(unsafe { *((m.data() + 16) as *const u64) }, 105);
}

#[test]
fn rep_movsq_stosb_and_bsr_tzcnt() {
    let (st, m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.mov(rdi, m.data() + 0x100)?;
            a.mov(rcx, 4u64)?;
            a.rep().movsq()?;
            a.mov(rdi, m.data() + 0x200)?;
            a.mov(al, 0x5au32)?;
            a.mov(rcx, 7u64)?;
            a.rep().stosb()?;
            a.mov(rdx, 0x0100_0000_0000_0000u64)?;
            a.bsr(r8, rdx)?;
            a.tzcnt(r9, rdx)?;
            a.xor(edx, edx)?;
            a.tzcnt(r10, rdx)?; // 64, CF=1
            a.setc(r12b)?;
            a.mov(rsi, m.data())?;
            a.popcnt(r11, qword_ptr(rsi))?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            for i in 0..4u64 {
                *((m.data() + 8 * i) as *mut u64) = 0x0101_0101 * (i + 1);
            }
        },
    );
    for i in 0..4u64 {
        assert_eq!(unsafe { *((m.data() + 0x100 + 8 * i) as *const u64) }, 0x0101_0101 * (i + 1));
    }
    assert_eq!(unsafe { std::slice::from_raw_parts((m.data() + 0x200) as *const u8, 8) }, &[0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0x5a, 0]);
    assert_eq!(st.gpr[8], 56);
    assert_eq!(st.gpr[9], 56);
    assert_eq!(st.gpr[10], 64);
    assert_eq!(st.gpr[12] & 0xff, 1);
    assert_eq!(st.gpr[11], 4);
}

#[test]
fn sse_64bit_conversions_and_sse41() {
    let (st, _) = run(
        |a, _| {
            a.mov(rax, 0x7fff_ffff_ffff_ffffu64)?;
            a.cvtsi2sd(xmm8, rax)?; // 2^63 after rounding
            a.cvttsd2si(rbx, xmm8)?; // out of range: indefinite
            a.mov(rax, -5_000_000_000i64)?;
            a.cvtsi2ss(xmm9, rax)?;
            a.cvttss2si(rcx, xmm9)?;
            // insertps / dpps / roundps / pextrq
            a.mov(rax, 0x4040_0000_3f80_0000u64)?; // [1.0, 3.0]
            a.movq(xmm10, rax)?;
            a.insertps(xmm10, xmm10, 0b01_10_0000)?; // lane1 (3.0) -> lane2
            a.movaps(xmm11, xmm10)?;
            a.dpps(xmm11, xmm10, 0xf1)?; // 1+9+9+0 = 19 in lane 0
            a.movd(edx, xmm11)?;
            a.mov(rax, 0x3fc0_0000_bfc0_0000u64)?; // [-1.5, 1.5]
            a.movq(xmm12, rax)?;
            a.roundps(xmm12, xmm12, 1)?; // floor -> [-2, 1]
            a.pextrq(r8, xmm12, 0)?;
            a.zero_bytes()
        },
        |_, _| {},
    );
    assert_eq!(st.gpr[RBX], 0x8000_0000_0000_0000);
    assert_eq!(st.gpr[RCX] as i64, -5_000_000_000);
    assert_eq!(f32::from_bits(st.gpr[RDX] as u32), 19.0);
    assert_eq!(st.gpr[8], ((1.0f32.to_bits() as u64) << 32) | (-2.0f32).to_bits() as u64);
}

#[test]
fn x87_long_double_roundtrip() {
    let (st, m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.fld(qword_ptr(rsi))?;
            a.fld1()?;
            a.faddp(st1, st0)?;
            a.fstp(tword_ptr(rsi + 16))?;
            a.fld(tword_ptr(rsi + 16))?;
            a.fstp(qword_ptr(rsi + 32))?;
            a.zero_bytes()
        },
        |_, m| unsafe { *(m.data() as *mut f64) = 2.5 },
    );
    let _ = st;
    assert_eq!(unsafe { *((m.data() + 32) as *const f64) }, 3.5);
}

#[test]
fn movmsk_and_sse41_lanes() {
    let (st, _m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.movups(xmm1, xmmword_ptr(rsi))?;
            a.movmskps(eax, xmm1)?;
            a.movmskpd(r9d, xmm1)?;
            a.movups(xmm2, xmmword_ptr(rsi + 16))?;
            a.insertps(xmm2, xmm1, 0b11_01_0100)?; // lane 1 <- xmm1[3], zero lane 2
            a.extractps(ecx, xmm2, 1)?;
            a.extractps(edx, xmm2, 2)?;
            a.haddps(xmm1, xmm1)?;
            a.movq(r8, xmm1)?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            let f = m.data() as *mut f32;
            for (i, v) in [-1.0f32, 2.0, 3.0, -4.0, 10.0, 20.0, 30.0, 40.0].iter().enumerate() {
                *f.add(i) = *v;
            }
        },
    );
    assert_eq!(st.gpr[0], 0b1001); // signs of -1, 2, 3, -4
    assert_eq!(st.gpr[9], 0b10); // sign bits of the two doubles' high dwords (2.0, -4.0)
    assert_eq!(st.gpr[1], (-4.0f32).to_bits() as u64);
    assert_eq!(st.gpr[2], 0);
    assert_eq!(st.gpr[8], (((-1.0f32).to_bits() as u64) << 32) | 1.0f32.to_bits() as u64);
}

#[test]
fn native_div_crc32_bsf() {
    let (st, m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            // unsigned 64 and 32, signed 64 and 32, memory divisor, then the slow paths
            a.mov(rax, 1_000_000_007u64)?;
            a.xor(edx, edx)?;
            a.mov(rcx, 97u64)?;
            a.div(rcx)?;
            a.mov(r8, rax)?;
            a.mov(r9, rdx)?;
            a.mov(eax, 0xffff_fff0u32)?;
            a.xor(edx, edx)?;
            a.div(dword_ptr(rsi))?; // / 7
            a.mov(r10, rax)?;
            a.mov(r11, rdx)?;
            a.mov(rax, -1_000_003i64)?;
            a.cqo()?;
            a.mov(rcx, 10u64)?;
            a.idiv(rcx)?;
            a.mov(r12, rax)?;
            a.mov(r13, rdx)?;
            a.mov(eax, -77i32)?;
            a.cdq()?;
            a.mov(ecx, -5i32)?;
            a.idiv(ecx)?;
            a.mov(r14, rax)?;
            a.mov(r15, rdx)?;
            // 128-bit dividend (slow path)
            a.mov(rax, 5u64)?;
            a.mov(edx, 3)?;
            a.mov(rcx, 0x1_0000_0000u64)?;
            a.div(rcx)?;
            a.mov(qword_ptr(rsi + 8), rax)?;
            a.mov(qword_ptr(rsi + 16), rdx)?;
            // crc32c of "123456789" = 0xe3069283 (with the usual ~ pre/post)
            a.mov(ebx, 0xffff_ffffu32)?;
            a.mov(rdi, rsi)?;
            a.add(rdi, 32)?;
            a.crc32(ebx, byte_ptr(rdi))?;
            a.crc32(ebx, word_ptr(rdi + 1))?;
            a.crc32(ebx, dword_ptr(rdi + 3))?;
            a.mov(cl, byte_ptr(rdi + 7))?;
            a.crc32(ebx, cl)?;
            a.crc32(ebx, byte_ptr(rdi + 8))?;
            a.not(ebx)?;
            // 64-bit form: 8 zero bytes after the value
            a.mov(edx, 0x1234_5678)?;
            a.xor(ecx, ecx)?;
            a.crc32(rdx, rcx)?;
            a.mov(qword_ptr(rsi + 72), rdx)?;
            // bsf/bsr, including a zero source (destination unchanged)
            a.mov(rcx, 0x0000_0100_0000_8000u64)?;
            a.bsf(rax, rcx)?;
            a.bsr(rdx, rcx)?;
            a.mov(qword_ptr(rsi + 40), rax)?;
            a.mov(qword_ptr(rsi + 48), rdx)?;
            a.mov(rax, 0x1234u64)?;
            a.xor(ecx, ecx)?;
            a.bsf(rax, rcx)?;
            a.mov(qword_ptr(rsi + 56), rax)?;
            a.mov(edx, 0x10)?;
            a.bsr(edx, edx)?;
            a.mov(qword_ptr(rsi + 64), rdx)?;
            a.xor(eax, eax)?; // define flags
            a.zero_bytes()
        },
        |_, m| unsafe {
            *(m.data() as *mut u32) = 7;
            std::ptr::copy_nonoverlapping(b"123456789".as_ptr(), (m.data() + 32) as *mut u8, 9);
        },
    );
    let q = |o: u64| unsafe { *((m.data() + o) as *const u64) };
    assert_eq!((st.gpr[8], st.gpr[9]), (1_000_000_007 / 97, 1_000_000_007 % 97));
    assert_eq!((st.gpr[10], st.gpr[11]), (0xffff_fff0 / 7, 0xffff_fff0 % 7));
    assert_eq!((st.gpr[12] as i64, st.gpr[13] as i64), (-100_000, -3));
    assert_eq!((st.gpr[14], st.gpr[15]), (15, (-2i32) as u32 as u64));
    assert_eq!((q(8), q(16)), (3 << 32, 5));
    assert_eq!(st.gpr[3], 0xe306_9283);
    assert_eq!((q(40), q(48), q(56), q(64)), (15, 40, 0x1234, 4));
    let mut c = 0x1234_5678u32; // bitwise crc32c of 8 zero bytes
    for _ in 0..64 {
        c = if c & 1 != 0 { (c >> 1) ^ 0x82f6_3b78 } else { c >> 1 };
    }
    assert_eq!(q(72), c as u64);
}

/// xmm registers pinned in host vector registers: scalar chains, lane moves to and
/// from GPRs and memory, high registers, and an interpreted instruction in between
/// (helper spill/reload).
#[test]
fn pinned_xmm_registers() {
    let (st, _m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.movups(xmm0, xmmword_ptr(rsi))?;
            a.movups(xmm15, xmmword_ptr(rsi + 16))?;
            a.movss(xmm9, dword_ptr(rsi + 4))?;
            a.movaps(xmm3, xmm0)?;
            a.subss(xmm3, xmm15)?;
            a.mulss(xmm3, dword_ptr(rsi + 8))?;
            a.addss(xmm9, xmm3)?;
            a.movss(dword_ptr(rsi + 32), xmm9)?;
            a.movss(xmm12, xmm9)?;
            a.rsqrtss(xmm14, xmm15)?; // interpreted
            a.addsd(xmm12, xmm0)?;
            a.movd(eax, xmm9)?;
            a.movq(rcx, xmm15)?;
            a.movq(xmm11, xmm0)?;
            a.pextrd(edx, xmm15, 3)?;
            a.pextrq(r8, xmm0, 1)?;
            a.pinsrd(xmm0, eax, 2)?;
            a.pinsrq(xmm15, rcx, 1)?;
            a.pextrd(dword_ptr(rsi + 36), xmm0, 2)?;
            a.movhps(qword_ptr(rsi + 40), xmm15)?;
            a.movlps(qword_ptr(rsi + 48), xmm9)?;
            a.movmskps(r9d, xmm15)?;
            a.movmskpd(r10d, xmm0)?;
            a.ucomiss(xmm9, xmm3)?;
            a.seta(r11b)?;
            a.cvtss2sd(xmm13, xmm9)?;
            a.cvttss2si(r12, xmm9)?;
            a.cvtsd2ss(xmm10, xmm13)?;
            a.movd(xmm8, r12d)?;
            a.movq(qword_ptr(rsi + 56), xmm13)?;
            a.movd(dword_ptr(rsi + 64), xmm10)?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            let f = m.data() as *mut f32;
            for (i, v) in [1.5f32, -2.25, 3.0, 4.0, 10.0, -20.5, 30.0, -40.0].iter().enumerate() {
                *f.add(i) = *v;
            }
        },
    );
    assert_eq!(st.gpr[9], 0b1010);
}

/// Loads and stores through the TSO paths (ldapr/stlr): sign/zero extension of
/// narrow loads, read-modify-write on memory of every size.
#[test]
fn tso_memory_paths() {
    let (st, m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.movsx(rax, byte_ptr(rsi))?;
            a.movsx(rcx, word_ptr(rsi + 2))?;
            a.movsxd(rdx, dword_ptr(rsi + 4))?;
            a.movzx(r8d, byte_ptr(rsi + 1))?;
            a.movzx(r9d, word_ptr(rsi + 2))?;
            a.mov(r10d, dword_ptr(rsi + 4))?;
            a.mov(r11, qword_ptr(rsi + 8))?;
            a.add(byte_ptr(rsi + 16), 0x7f)?;
            a.sub(word_ptr(rsi + 18), cx)?;
            a.xor(dword_ptr(rsi + 20), r10d)?;
            a.add(qword_ptr(rsi + 24), rax)?;
            a.mov(byte_ptr(rsi + 32), al)?;
            a.mov(word_ptr(rsi + 34), cx)?;
            a.mov(dword_ptr(rsi + 36), edx)?;
            a.mov(qword_ptr(rsi + 40), r11)?;
            a.cmp(byte_ptr(rsi + 16), 0x10)?;
            a.setl(r12b)?;
            // accesses crossing a 16-byte boundary (ldapr / stlr would fault)
            a.mov(r13, qword_ptr(rsi + 13))?;
            a.movsx(r14, word_ptr(rsi + 47))?;
            a.add(dword_ptr(rsi + 30), r13d)?;
            a.mov(qword_ptr(rsi + 60), r13)?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            let p = m.data() as *mut u8;
            for (i, b) in [0x85u8, 0x7f, 0x34, 0x92, 0x01, 0x00, 0x00, 0x80, 1, 2, 3, 4, 5, 6, 7, 0x88].iter().enumerate() {
                *p.add(i) = *b;
            }
            for i in 16..32 {
                *p.add(i) = (i * 37) as u8;
            }
        },
    );
    assert_eq!(st.gpr[0] as i64, 0x85u8 as i8 as i64);
    assert_eq!(st.gpr[1] as i64, 0x9234u16 as i16 as i64);
    assert_eq!(st.gpr[2] as i64, 0x8000_0001u32 as i32 as i64);
    let _ = m;
}

/// sqrt / rsqrt / rcp (packed and scalar) translated natively.
#[test]
fn sqrt_rsqrt_rcp() {
    let (st, _m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.movups(xmm1, xmmword_ptr(rsi))?;
            a.movups(xmm2, xmmword_ptr(rsi + 16))?;
            a.sqrtps(xmm3, xmm1)?;
            a.rsqrtps(xmm4, xmm1)?;
            a.rcpps(xmm5, xmm2)?;
            a.movaps(xmm6, xmm2)?;
            a.sqrtss(xmm6, xmm1)?;
            a.movaps(xmm7, xmm2)?;
            a.rsqrtss(xmm7, dword_ptr(rsi + 4))?;
            a.movaps(xmm8, xmm1)?;
            a.rcpss(xmm8, xmm2)?;
            a.sqrtsd(xmm9, xmm1)?;
            a.sqrtpd(xmm10, xmm2)?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            let f = m.data() as *mut f32;
            for (i, v) in [2.0f32, 9.0, 0.0, 4.0, 3.0, 0.5, 7.25, 1e6].iter().enumerate() {
                *f.add(i) = *v;
            }
        },
    );
    let lane = |x: usize, i: usize| f32::from_le_bytes(st.xmm[x][4 * i..4 * i + 4].try_into().unwrap());
    assert_eq!(lane(3, 1), 3.0);
    assert!((lane(4, 0) - 0.70710677).abs() < 1e-6);
    assert!(lane(4, 2).is_infinite());
    assert!((lane(5, 0) - 1.0 / 3.0).abs() < 1e-6);
}

/// rol/ror by cl (flags dead afterwards), counts 0, in range and above the size.
#[test]
fn rotate_by_cl() {
    let (st, _m) = run(
        |a, _m| {
            a.mov(rax, 0x8123_4567_89ab_cdefu64)?;
            a.mov(rbx, rax)?;
            a.mov(rdx, rax)?;
            a.mov(r8, rax)?;
            a.mov(r9, rax)?;
            a.mov(r10, rax)?;
            a.mov(ecx, 5)?;
            a.rol(edx, cl)?;
            a.ror(rbx, cl)?;
            a.mov(ecx, 37)?;
            a.rol(r8, cl)?;
            a.ror(r9d, cl)?;
            a.mov(ecx, 0)?;
            a.rol(r10d, cl)?;
            a.add(rax, 1)?;
            a.zero_bytes()
        },
        |_, _| {},
    );
    assert_eq!(st.gpr[2], 0x89ab_cdefu32.rotate_left(5) as u64);
    assert_eq!(st.gpr[8], 0x8123_4567_89ab_cdefu64.rotate_left(37));
}

/// mul r64 / r32 / m64 (flags dead), mfence, stmxcsr/ldmxcsr.
#[test]
fn wide_mul_fence_mxcsr() {
    let (st, _m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.mov(rax, 0xfedc_ba98_7654_3210u64)?;
            a.mov(rcx, 0x1234_5678_9abc_def1u64)?;
            a.mul(rcx)?;
            a.mov(r8, rax)?;
            a.mov(r9, rdx)?;
            a.mov(eax, 0xffff_fff1u32)?;
            a.mov(ebx, 0x8000_0003u32)?;
            a.mul(ebx)?;
            a.mov(r10, rax)?;
            a.mov(r11, rdx)?;
            a.mov(qword_ptr(rsi), rcx)?;
            a.mov(rax, rcx)?;
            a.mul(qword_ptr(rsi))?;
            a.mov(rdx, rdx)?;
            a.mfence()?;
            a.stmxcsr(dword_ptr(rsi + 8))?;
            a.mov(dword_ptr(rsi + 12), 0x1fa0)?;
            a.ldmxcsr(dword_ptr(rsi + 12))?;
            a.stmxcsr(dword_ptr(rsi + 16))?;
            a.mov(r12d, dword_ptr(rsi + 16))?;
            a.ldmxcsr(dword_ptr(rsi + 8))?;
            a.add(rax, 1)?;
            a.zero_bytes()
        },
        |_, _| {},
    );
    let p = 0xfedc_ba98_7654_3210u128 * 0x1234_5678_9abc_def1u128;
    assert_eq!(st.gpr[8], p as u64);
    assert_eq!(st.gpr[9], (p >> 64) as u64);
    assert_eq!(st.gpr[12], 0x1fa0);
}

/// pmuludq, addsubps/pd, cvtps2pd, roundss/sd, pmovmskb, pinsrb, shifts by xmm/memory count.
#[test]
fn sse_misc_native() {
    let (_st, _m) = run(
        |a, m| {
            a.mov(rsi, m.data())?;
            a.movups(xmm0, xmmword_ptr(rsi))?;
            a.movups(xmm1, xmmword_ptr(rsi + 16))?;
            a.movaps(xmm2, xmm0)?;
            a.pmuludq(xmm2, xmm1)?;
            a.movaps(xmm3, xmm0)?;
            a.addsubps(xmm3, xmm1)?;
            a.movaps(xmm4, xmm0)?;
            a.addsubpd(xmm4, xmm1)?;
            a.cvtps2pd(xmm5, xmm0)?;
            a.cvtps2pd(xmm6, qword_ptr(rsi + 20))?;
            a.movaps(xmm7, xmm1)?;
            a.roundss(xmm7, xmm0, 1)?;
            a.movaps(xmm8, xmm1)?;
            a.roundss(xmm8, dword_ptr(rsi + 4), 2)?;
            a.roundsd(xmm9, xmm1, 3)?;
            a.roundss(xmm10, xmm1, 0)?;
            a.pmovmskb(eax, xmm0)?;
            a.pmovmskb(r8d, xmm1)?;
            a.mov(ecx, 0x1ab)?;
            a.pinsrb(xmm1, ecx, 5)?;
            a.pinsrb(xmm1, byte_ptr(rsi + 3), 15)?;
            a.mov(qword_ptr(rsi + 32), 3)?;
            a.mov(qword_ptr(rsi + 40), 0)?;
            a.mov(qword_ptr(rsi + 48), 100)?;
            a.movups(xmm11, xmmword_ptr(rsi + 32))?;
            a.movups(xmm12, xmmword_ptr(rsi + 48))?;
            a.movaps(xmm13, xmm0)?;
            a.psrlq(xmm13, xmm11)?;
            a.movaps(xmm14, xmm0)?;
            a.psrad(xmm14, xmm11)?;
            a.movaps(xmm15, xmm0)?;
            a.psllw(xmm15, xmmword_ptr(rsi + 32))?;
            a.psrld(xmm2, xmm12)?;
            a.psraw(xmm3, xmm12)?;
            a.psllq(xmm4, xmm12)?;
            a.zero_bytes()
        },
        |_, m| unsafe {
            let f = m.data() as *mut f32;
            for (i, v) in [-2.5f32, 9.75, -0.0, 1.5, 3.25, -7.5, 0.5, 1e6].iter().enumerate() {
                *f.add(i) = *v;
            }
        },
    );
}
