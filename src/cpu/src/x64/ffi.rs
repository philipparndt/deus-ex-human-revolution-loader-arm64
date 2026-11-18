//! C interface of the x86_64 core (see src/host64/x64.h).

use super::interp::{Engine, add_code_range, is_code};
use super::jit::JitEngine;

/// Per-thread CPU: the JIT, or the interpreter with DX64_INTERP=1 (and while a
/// write watch is active).
pub struct Cpu64 {
    interp: Engine,
    jit: Option<JitEngine>,
}
use super::State;
use iced_x86::{Decoder, DecoderOptions, Formatter, IntelFormatter};

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_engine_new() -> *mut Cpu64 {
    let jit = if std::env::var("DX64_INTERP").is_ok() { None } else { Some(JitEngine::new(0, 0)) };
    Box::into_raw(Box::new(Cpu64 { interp: Engine::new(0, 0), jit }))
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_engine_free(e: *mut Cpu64) {
    if !e.is_null() {
        drop(unsafe { Box::from_raw(e) });
    }
}

/// Run until rip == stop or an exit (Exit as u32; Stub = rip is a host function).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_run(e: *mut Cpu64, st: *mut State, stop: u64) -> u32 {
    let (e, st) = unsafe { (&mut *e, &mut *st) };
    match e.jit.as_mut() {
        Some(j) if super::WATCH.load(std::sync::atomic::Ordering::Relaxed) == 0 => j.run(st, stop) as u32,
        _ => e.interp.run(st, stop) as u32,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_flush(e: *mut Cpu64) {
    unsafe { &mut *e }.interp.flush();
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_add_code(lo: u64, hi: u64) {
    add_code_range(lo, hi);
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_is_code(a: u64) -> bool {
    is_code(a)
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_state_size() -> usize {
    std::mem::size_of::<State>()
}

/// Disassemble one instruction at `addr` into buf; returns its length.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_disasm(addr: u64, buf: *mut u8, len: usize) -> u32 {
    let bytes = unsafe { std::slice::from_raw_parts(addr as *const u8, 16) };
    let mut dec = Decoder::with_ip(64, bytes, addr, DecoderOptions::NONE);
    let insn = dec.decode();
    let mut s = String::new();
    IntelFormatter::new().format(&insn, &mut s);
    let n = s.len().min(len.saturating_sub(1));
    unsafe {
        std::ptr::copy_nonoverlapping(s.as_ptr(), buf, n);
        *buf.add(n) = 0;
    }
    insn.len() as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_set_watch(a: u64) {
    super::WATCH.store(a, std::sync::atomic::Ordering::Relaxed);
}

#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_watch2() -> u64 {
    super::WATCH2.load(std::sync::atomic::Ordering::Relaxed)
}

/// The bridge found `target` to be a plain host function (generic argument
/// mapping): translated code may call it directly from now on.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_host_direct(target: u64) {
    super::jit::add_direct(target);
}

/// Address guest code calls for thread-local variables (tlv_get_addr special).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_set_tlv_thunk(addr: u64) {
    super::jit::TLV_THUNK.store(addr, std::sync::atomic::Ordering::Release);
}

/// The bridge's objc_msgSend special and the host objc_msgSend (fast sends).
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_set_objc(special: u64, host: u64) {
    super::jit::MSGSEND.store(special, std::sync::atomic::Ordering::Release);
    super::jit::MSGSEND_HOST.store(host, std::sync::atomic::Ordering::Release);
}

/// Sends of `sel` to instances of `cls` need only the generic argument mapping.
#[unsafe(no_mangle)]
pub extern "C" fn dxcpu64_objc_fast(cls: u64, sel: u64) {
    super::jit::add_objc_fast(cls, sel);
}
