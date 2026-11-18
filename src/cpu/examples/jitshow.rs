//! Prints the JIT translation of a small loop (DX64_JIT_SHOW format) for inspection:
//!   DX64_JIT_SHOW=1 cargo run --release --example jitshow 2> out.s; as out.s -o o && otool -tv o
use dxcpu::x64::jit::JitEngine;
use dxcpu::x64::*;
use iced_x86::code_asm::*;

const STOP: u64 = 0xdead_0000;

fn main() {
    let buf = vec![0u8; 1 << 20];
    let base = (buf.as_ptr() as u64 + 0xfff) & !0xfff;
    let mut a = CodeAssembler::new(64).unwrap();
    let mut lp = a.create_label();
    // FMOD's int16 -> float loop
    a.mov(rdx, base + 0x10000).unwrap();
    a.mov(rcx, base + 0x40000).unwrap();
    a.mov(eax, 0).unwrap();
    a.mov(r14d, 1000).unwrap();
    a.mov(ebx, 0x3800_0000).unwrap();
    a.movd(xmm0, ebx).unwrap();
    a.set_label(&mut lp).unwrap();
    a.mov(ebx, eax).unwrap();
    a.movsx(ebx, word_ptr(rdx + rbx * 2)).unwrap();
    a.xorps(xmm1, xmm1).unwrap();
    a.cvtsi2ss(xmm1, ebx).unwrap();
    a.mulss(xmm1, xmm0).unwrap();
    a.movss(dword_ptr(rcx), xmm1).unwrap();
    a.add(rcx, 4).unwrap();
    a.inc(eax).unwrap();
    a.dec(r14d).unwrap();
    a.jne(lp).unwrap();
    a.ret().unwrap();
    let code = a.assemble(base).unwrap();
    unsafe { std::ptr::copy_nonoverlapping(code.as_ptr(), base as *mut u8, code.len()) };
    let mut st = State::new();
    st.rip = base;
    st.gpr[RSP] = base + 0x80000;
    unsafe { *((base + 0x80000) as *mut u64) = STOP };
    let e = JitEngine::new(u64::MAX - 16, u64::MAX).run(&mut st, STOP);
    eprintln!("// exit {:?}", e);
}
