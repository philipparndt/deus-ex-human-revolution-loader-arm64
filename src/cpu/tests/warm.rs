//! JIT warm start (dxcpu::warm): blocks a named engine translated are saved,
//! loaded in a later "run" and translated before the engine runs guest code;
//! the results stay those of the interpreter.

use dxcpu::interp::Engine;
use dxcpu::jit::JitEngine;
use dxcpu::mem;
use dxcpu::state::*;
use iced_x86::code_asm::*;

const CODE: u32 = 0x1000;
const STOP: u32 = 0x8000;
const DATA: u32 = 0x10000;
const STACK: u32 = 0x80000;

#[test]
fn warm_start_round_trip() {
    let mut a = CodeAssembler::new(32).unwrap();
    let mut f = a.create_label();
    let mut lp = a.create_label();
    let mut odd = a.create_label();
    let mut next = a.create_label();
    a.mov(ecx, 10).unwrap();
    a.set_label(&mut lp).unwrap();
    a.test(ecx, 1).unwrap();
    a.jne(odd).unwrap();
    a.call(f).unwrap();
    a.jmp(next).unwrap();
    a.set_label(&mut odd).unwrap();
    a.add(dword_ptr(ebx), ecx).unwrap();
    a.set_label(&mut next).unwrap();
    a.dec(ecx).unwrap();
    a.jne(lp).unwrap();
    a.jmp(STOP as u64).unwrap();
    a.set_label(&mut f).unwrap();
    a.add(esi, ecx).unwrap();
    a.ret().unwrap();
    let code = a.assemble(CODE as u64).unwrap();

    let mut m = vec![0u8; 1 << 20];
    m[CODE as usize..CODE as usize + code.len()].copy_from_slice(&code);
    mem::set_base(m.as_mut_ptr());
    extern "C" fn mapped(a: u32, n: u32) -> bool {
        a as u64 + n as u64 <= 1 << 20
    }
    mem::set_mapped_query(mapped);
    let dir = std::env::temp_dir().join(format!("dxcpu-warm-test-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let dir_s = dir.to_str().unwrap();
    let hi = CODE + code.len() as u32;
    let state = || {
        let mut st = CpuState::new();
        st.gpr[ESP] = STACK;
        st.gpr[EBX] = DATA;
        st.eip = CODE;
        st
    };
    let mut want = state();
    Engine::new(0xFFFF_0000, 0xFFFF_0010).run(&mut want, STOP);
    let mem_after = m[DATA as usize..DATA as usize + 4].to_vec();
    m[DATA as usize..DATA as usize + 4].fill(0);

    // first run: records
    assert_eq!(dxcpu::warm::init(dir_s, &[(CODE, hi)]), 0);
    let mut e1 = JitEngine::new(0xFFFF_0000, 0xFFFF_0010);
    e1.set_warm_name("T");
    let mut st = state();
    assert_eq!(e1.run(&mut st, STOP), Exit::Stop);
    assert_eq!(st.gpr, want.gpr);
    let n1 = e1.jit.translated;
    assert!(n1 >= 6);
    assert!(dxcpu::warm::save());

    // second run: everything translated ahead, then nothing new
    m[DATA as usize..DATA as usize + 4].fill(0);
    assert_eq!(dxcpu::warm::init(dir_s, &[(CODE, hi)]) as u64, n1);
    let mut e2 = JitEngine::new(0xFFFF_0000, 0xFFFF_0010);
    e2.set_warm_name("T");
    let mut st = state();
    assert_eq!(e2.run(&mut st, STOP), Exit::Stop);
    assert_eq!(st.gpr, want.gpr);
    assert_eq!(m[DATA as usize..DATA as usize + 4], mem_after[..]);
    assert_eq!(e2.jit.translated, n1);

    // other code (different hash): an empty cache
    m[hi as usize - 1] ^= 0xff;
    assert_eq!(dxcpu::warm::init(dir_s, &[(CODE, hi)]), 0);
    mem::set_base(std::ptr::null_mut());
    let _ = std::fs::remove_dir_all(&dir);
}
