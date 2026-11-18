//! C interface (see src/host/dxcpu.h).

use crate::interp::Engine as InterpEngine;
use crate::jit::JitEngine;
use crate::mem;
use crate::state::CpuState;
use iced_x86::{Decoder, DecoderOptions, Formatter, IntelFormatter};

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_set_guest_base(base: *mut u8) {
    mem::set_base(base);
}

/// Guest code at [addr, addr+len) may have changed (mprotect to executable,
/// munmap, mmap MAP_FIXED). Returns true if translations were invalidated.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_code_changed(addr: u32, len: u32) -> bool {
    crate::jit::code_changed(addr, len)
}

/// Host query "is [addr, addr+len) mapped guest memory" (speculative decoding).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_set_mapped_query(f: extern "C" fn(u32, u32) -> bool) {
    mem::set_mapped_query(f);
}

/// Execution engine: JIT by default, pure interpreter with DXCPU_INTERP=1.
pub enum Engine {
    Jit(JitEngine),
    Interp(InterpEngine),
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_engine_new(stub_lo: u32, stub_hi: u32) -> *mut Engine {
    if std::env::var_os("DXCPU_STATS").is_some() {
        crate::jit::STATS_ON.store(true, std::sync::atomic::Ordering::Relaxed);
    }
    let e = if std::env::var_os("DXCPU_INTERP").is_some() {
        Engine::Interp(InterpEngine::new(stub_lo, stub_hi))
    } else {
        Engine::Jit(JitEngine::new(stub_lo, stub_hi))
    };
    Box::into_raw(Box::new(e))
}

/// Value passed to the stub handler for calls from this engine.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_engine_set_user(eng: *mut Engine, user: usize) {
    if let Engine::Jit(j) = unsafe { &mut *eng } {
        j.user = user;
    }
}

/// Register a handler for host calls (see jit::StubHandler); NULL removes it.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_set_stub_handler(f: Option<crate::jit::StubHandler>) {
    crate::jit::STUB_HANDLER.store(f.map_or(0, |f| f as usize), std::sync::atomic::Ordering::Relaxed);
}

/// Cumulative JIT translation time (ns) and translated blocks, all threads.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_translate_stats(ns: *mut u64, blocks: *mut u64) {
    use std::sync::atomic::Ordering::Relaxed;
    crate::jit::TRANSLATE_TIMING.store(true, Relaxed);
    unsafe {
        *ns = crate::jit::TRANSLATE_NS.load(Relaxed);
        *blocks = crate::jit::TRANSLATE_BLOCKS.load(Relaxed);
    }
}

/// Warm start (see warm.rs): guest code ranges (n pairs lo, hi) whose
/// translated blocks are recorded per thread name, cache directory `dir`.
/// Returns the number of block addresses in the cache file.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_warm_init(dir: *const std::ffi::c_char, ranges: *const u32, n: u32) -> u32 {
    let dir = unsafe { std::ffi::CStr::from_ptr(dir) }.to_string_lossy();
    let r = unsafe { std::slice::from_raw_parts(ranges, 2 * n as usize) };
    let ranges: Vec<(u32, u32)> = r.chunks(2).map(|c| (c[0], c[1])).collect();
    crate::warm::init(&dir, &ranges) as u32
}

/// Record the engine's blocks under `name` (a thread name) and translate the
/// blocks recorded under it before (on the engine's thread, at its next dispatch).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_engine_warm(eng: *mut Engine, name: *const std::ffi::c_char) {
    let name = unsafe { std::ffi::CStr::from_ptr(name) }.to_string_lossy();
    if let Engine::Jit(j) = unsafe { &mut *eng } {
        j.set_warm_name(&name);
    }
}

/// Write the warm start cache file (if anything was added). Returns false on error.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_warm_save() -> bool {
    crate::warm::save()
}

/// Start recording host -> guest block addresses (for dxcpu_host_to_guest).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_block_map_on() {
    crate::jit::BLOCK_MAP_ON.store(true, std::sync::atomic::Ordering::Relaxed);
}

/// Guest eip of the translated block containing host address pc, 0 if none.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_host_to_guest(pc: usize) -> u32 {
    crate::jit::host_to_guest(pc)
}

/// Like dxcpu_host_to_guest, and the guest instruction at host pc into *insn.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_host_to_guest_insn(pc: usize, insn: *mut u32) -> u32 {
    let (block, at) = crate::jit::host_to_guest_insn(pc);
    unsafe { *insn = at };
    block
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_engine_flush(eng: *mut Engine) {
    match unsafe { &mut *eng } {
        Engine::Jit(j) => {
            let user = j.user;
            *j = JitEngine::new(j.jit.stub_lo, j.jit.stub_hi);
            j.user = user;
        }
        Engine::Interp(i) => i.flush(),
    }
}

/// Run until eip == stop or an exit; returns the Exit reason.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_run(eng: *mut Engine, st: *mut CpuState, stop: u32) -> u32 {
    let (eng, st) = unsafe { (&mut *eng, &mut *st) };
    let e = match eng {
        Engine::Jit(j) => j.run(st, stop),
        Engine::Interp(i) => i.run(st, stop),
    };
    st.exit_reason = e as u32;
    e as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_state_size() -> u32 {
    std::mem::size_of::<CpuState>() as u32
}

/// Disassemble the instruction at `addr` into buf (for diagnostics).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_disasm(addr: u32, buf: *mut u8, len: u32) -> u32 {
    let bytes = unsafe { std::slice::from_raw_parts(mem::ptr(addr), 16) };
    let mut dec = Decoder::with_ip(32, bytes, addr as u64, DecoderOptions::NONE);
    let insn = dec.decode();
    let mut out = String::new();
    IntelFormatter::new().format(&insn, &mut out);
    let n = out.len().min(len as usize - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(out.as_ptr(), buf, n);
        *buf.add(n) = 0;
    }
    insn.len() as u32
}

/// New zeroed CPU state (flat 32-bit user mode defaults).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_state_new() -> *mut CpuState {
    Box::into_raw(Box::new(CpuState::new()))
}

/// Register access by index: 0-7 = eax..edi, 8 = eip, 9 = eflags,
/// 10 = fault eip, 11 = fault address.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_get_reg(st: *const CpuState, idx: u32) -> u32 {
    let st = unsafe { &*st };
    match idx {
        0..=7 => st.gpr[idx as usize],
        8 => st.eip,
        9 => st.eflags,
        10 => st.fault_eip,
        11 => st.fault_addr,
        12 => st.fs_base,
        13 => st.gs_base,
        _ => 0,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_set_reg(st: *mut CpuState, idx: u32, v: u32) {
    let st = unsafe { &mut *st };
    match idx {
        0..=7 => st.gpr[idx as usize] = v,
        8 => st.eip = v,
        9 => st.eflags = v,
        12 => st.fs_base = v,
        13 => st.gs_base = v,
        _ => {}
    }
}

/// Push a value onto the x87 stack (float/double function results).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_x87_push(st: *mut CpuState, v: f64) {
    let x = unsafe { &mut (*st).x87 };
    x.top = (x.top + 7) & 7;
    x.st[x.top as usize] = v;
    x.empty &= !(1 << x.top);
}

/// Pop st(0).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_x87_pop(st: *mut CpuState) -> f64 {
    let x = unsafe { &mut (*st).x87 };
    let v = x.st[x.top as usize];
    x.empty |= 1 << x.top;
    x.top = (x.top + 1) & 7;
    v
}

/// Executed instruction count of this state (statistics).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_icount(st: *const CpuState) -> u64 {
    unsafe { (*st).icount }
}

/// Print JIT statistics (DXCPU_STATS=1): interpreter fallbacks per mnemonic.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_print_stats() {
    use std::sync::atomic::Ordering;
    if !crate::jit::STATS_ON.load(Ordering::Relaxed) {
        return;
    }
    let mut v: Vec<(u64, usize)> = crate::jit::FALLBACK_COUNT
        .iter()
        .enumerate()
        .map(|(i, c)| (c.swap(0, Ordering::Relaxed), i))
        .filter(|(c, _)| *c > 0)
        .collect();
    v.sort_by(|a, b| b.cmp(a));
    let total: u64 = v.iter().map(|(c, _)| c).sum();
    eprintln!(
        "dxcpu: {} dispatcher entries ({} host calls), {} interpreted instructions",
        crate::jit::DISPATCH_COUNT.swap(0, Ordering::Relaxed),
        crate::jit::HOST_CALL_COUNT.swap(0, Ordering::Relaxed),
        total
    );
    if let Some(m) = crate::jit::ADDR_COUNTS.lock().unwrap().take() {
        let mut a: Vec<(u64, u32)> = m.into_iter().map(|(k, c)| (c, k)).collect();
        a.sort_by(|x, y| y.cmp(x));
        for (c, ip) in a.iter().take(10) {
            eprintln!("  at {:#010x}: {}", ip, c);
        }
    }
    for (c, i) in v.iter().take(25) {
        let m: iced_x86::Mnemonic = unsafe { std::mem::transmute(*i as u16) };
        eprintln!("  fallback {:>12} x {:?}", c, m);
    }
}

/// Keep the arithmetic flags live at `ret` (see jit::RET_FLAGS_LIVE). Call
/// before the first translation.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_set_ret_flags_live(on: bool) {
    crate::jit::RET_FLAGS_LIVE.store(on, std::sync::atomic::Ordering::Relaxed);
}

/// Code in [lo, hi) is decoded and interpreted afresh every time it runs
/// (self-modifying code in writable sections, see jit::FRESH_RANGES).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu_add_fresh_range(lo: u32, hi: u32) {
    crate::jit::add_fresh_range(lo, hi);
}
