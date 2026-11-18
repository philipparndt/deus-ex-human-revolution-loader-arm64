//! x86_64 interpreter vs JIT speed: recursive fib and a memory loop.
use dxcpu::x64::interp::Engine;
use dxcpu::x64::jit::JitEngine;
use dxcpu::x64::*;
use iced_x86::code_asm::*;

const STOP: u64 = 0xdead_0000;

fn main() {
    let buf = vec![0u8; 4 << 20];
    let base = (buf.as_ptr() as u64 + 0xfff) & !0xfff;
    let mut a = CodeAssembler::new(64).unwrap();
    let mut fib = a.create_label();
    let mut small = a.create_label();
    let mut lp = a.create_label();
    // fib(27) then a loop summing 1M qwords twice
    a.mov(rdi, 27u64).unwrap();
    a.call(fib).unwrap();
    a.mov(r12, rax).unwrap();
    a.mov(rcx, 0u64).unwrap();
    a.xor(eax, eax).unwrap();
    a.mov(rsi, base + 0x100000).unwrap();
    a.set_label(&mut lp).unwrap();
    a.mov(rdx, qword_ptr(rsi + rcx * 8)).unwrap();
    a.add(rax, rdx).unwrap();
    a.lea(rdx, qword_ptr(rax + rcx * 2 + 3)).unwrap();
    a.mov(qword_ptr(rsi + rcx * 8), rdx).unwrap();
    a.inc(rcx).unwrap();
    a.cmp(rcx, 300000).unwrap();
    a.jb(lp).unwrap();
    a.ret().unwrap();
    a.set_label(&mut fib).unwrap();
    a.cmp(rdi, 2).unwrap();
    a.jb(small).unwrap();
    a.push(rbx).unwrap();
    a.push(rdi).unwrap();
    a.dec(rdi).unwrap();
    a.call(fib).unwrap();
    a.mov(rbx, rax).unwrap();
    a.pop(rdi).unwrap();
    a.sub(rdi, 2).unwrap();
    a.call(fib).unwrap();
    a.add(rax, rbx).unwrap();
    a.pop(rbx).unwrap();
    a.ret().unwrap();
    a.set_label(&mut small).unwrap();
    a.mov(rax, rdi).unwrap();
    a.ret().unwrap();
    let bytes = a.assemble(base).unwrap();
    unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), base as *mut u8, bytes.len()) };
    let setup = || {
        let mut st = State::new();
        st.rip = base;
        st.gpr[RSP] = base + 0x3f0000;
        unsafe { *((base + 0x3f0000) as *mut u64) = STOP };
        unsafe { std::ptr::write_bytes((base + 0x100000) as *mut u8, 0, 0x280000) };
        st
    };
    let mut st = setup();
    let t = std::time::Instant::now();
    Engine::new(u64::MAX - 16, u64::MAX).run(&mut st, STOP);
    let ti = t.elapsed();
    let (ri, r12i) = (st.gpr[RAX], st.gpr[12]);
    let mut st = setup();
    let t = std::time::Instant::now();
    let e = JitEngine::new(u64::MAX - 16, u64::MAX).run(&mut st, STOP);
    let tj = t.elapsed();
    println!("interp {:?}  jit {:?}  speedup {:.1}x  (exit {:?}, results {} {})", ti, tj, ti.as_secs_f64() / tj.as_secs_f64(), e,
        if st.gpr[RAX] == ri { "ok" } else { "MISMATCH" }, if st.gpr[12] == r12i { "ok" } else { "MISMATCH" });
}
