//! x86_64 user-mode core (for 64-bit Mach-O guests such as Mankind Divided).
//!
//! Unlike the i386 core the guest shares the host's address space: a guest
//! pointer is a host pointer, so loads and stores go straight to memory and
//! data structures need no conversion. Mode-independent instruction families
//! (SSE/MMX) are shared with the i386 core through `machine::Machine`.

pub mod ffi;
pub mod interp;
pub mod jit;

use crate::machine::Machine;
use crate::state::X87;
use iced_x86::{Instruction, Mnemonic, Register};
use std::sync::atomic::Ordering;

pub const RAX: usize = 0;
pub const RCX: usize = 1;
pub const RDX: usize = 2;
pub const RBX: usize = 3;
pub const RSP: usize = 4;
pub const RBP: usize = 5;
pub const RSI: usize = 6;
pub const RDI: usize = 7;

/// Guest register file (shared with C as `struct dxcpu64_state`).
#[repr(C, align(16))]
#[derive(Clone, Copy)]
pub struct State {
    pub gpr: [u64; 16],
    pub rip: u64,
    /// rflags (the upper half is always zero in user mode).
    pub flags: u32,
    pub mxcsr: u32,
    pub xmm: [[u8; 16]; 16],
    pub fs_base: u64,
    pub gs_base: u64,
    /// Exit information (filled when run returns).
    pub exit_reason: u32,
    pub pad: u32,
    pub fault_addr: u64,
    pub fault_rip: u64,
    /// Executed instruction counter (statistics).
    pub icount: u64,
    pub mm: [u64; 8],
    pub x87: X87,
}

impl State {
    pub fn new() -> Self {
        State {
            gpr: [0; 16],
            rip: 0,
            flags: 0x202,
            mxcsr: 0x1f80,
            xmm: [[0; 16]; 16],
            fs_base: 0,
            gs_base: 0,
            exit_reason: 0,
            pad: 0,
            fault_addr: 0,
            fault_rip: 0,
            icount: 0,
            mm: [0; 8],
            x87: X87 { st: [0.0; 8], top: 0, empty: 0xff, cw: 0x37f, sw: 0 },
        }
    }

    /// General purpose register (any width; ah-bh are bits 8-15), zero-extended.
    #[inline]
    pub fn reg(&self, r: Register) -> u64 {
        let full = r.full_register();
        let i = (full as usize).wrapping_sub(Register::RAX as usize);
        if i >= 16 {
            return match r {
                Register::RIP => 0,
                Register::CS => 0x2b,
                Register::SS | Register::DS | Register::ES | Register::FS | Register::GS => 0,
                _ => 0,
            };
        }
        let v = self.gpr[i];
        match r.size() {
            8 => v,
            4 => v & 0xffff_ffff,
            2 => v & 0xffff,
            _ => {
                if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) {
                    (v >> 8) & 0xff
                } else {
                    v & 0xff
                }
            }
        }
    }

    /// Write a general purpose register: 32-bit writes zero the upper half,
    /// 8/16-bit writes merge.
    #[inline]
    pub fn set_reg(&mut self, r: Register, v: u64) {
        let i = (r.full_register() as usize).wrapping_sub(Register::RAX as usize);
        if i >= 16 {
            return; // segment register writes are ignored (flat model)
        }
        let g = &mut self.gpr[i];
        match r.size() {
            8 => *g = v,
            4 => *g = v & 0xffff_ffff,
            2 => *g = (*g & !0xffff) | (v & 0xffff),
            _ => {
                if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) {
                    *g = (*g & !0xff00) | ((v & 0xff) << 8);
                } else {
                    *g = (*g & !0xff) | (v & 0xff);
                }
            }
        }
    }

    /// Effective address of the memory operand (RIP-relative operands carry the
    /// absolute address in the displacement).
    #[inline]
    pub fn ea(&self, insn: &Instruction) -> u64 {
        let mut a = insn.memory_displacement64();
        let base = insn.memory_base();
        let mut a32 = false;
        if base != Register::None && base != Register::RIP && base != Register::EIP {
            a = a.wrapping_add(self.reg(base));
            a32 = base.size() == 4;
        } else if base == Register::EIP {
            a32 = true;
        }
        let index = insn.memory_index();
        if index != Register::None {
            a = a.wrapping_add(self.reg(index).wrapping_mul(insn.memory_index_scale() as u64));
            a32 |= index.size() == 4;
        }
        if a32 {
            a &= 0xffff_ffff; // 0x67 address-size prefix
        }
        if insn.mnemonic() != Mnemonic::Lea {
            match insn.segment_prefix() {
                Register::FS => a = a.wrapping_add(self.fs_base),
                Register::GS => a = a.wrapping_add(self.gs_base),
                _ => {}
            }
        }
        a
    }
}

impl Default for State {
    fn default() -> Self {
        Self::new()
    }
}

// --- memory: guest address = host address -------------------------------------------------------

#[inline(always)]
fn tso_load() {
    if crate::mem::TSO.load(Ordering::Relaxed) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            std::arch::asm!("dmb ishld", options(nostack, preserves_flags))
        };
        #[cfg(not(target_arch = "aarch64"))]
        std::sync::atomic::fence(Ordering::Acquire);
    }
}
#[inline(always)]
fn tso_store() {
    if crate::mem::TSO.load(Ordering::Relaxed) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            std::arch::asm!("dmb ishst", options(nostack, preserves_flags))
        };
        #[cfg(not(target_arch = "aarch64"))]
        std::sync::atomic::fence(Ordering::Release);
    }
}

#[inline(always)]
pub fn rd<T: Copy>(a: u64) -> T {
    let v = unsafe { (a as *const T).read_unaligned() };
    tso_load();
    v
}
/// Debug write watch (DX64_WATCH): [WATCH, WATCH+8) is reported; a write of a
/// value to it also arms WATCH2 on that value (follow a pointer to an object).
pub static WATCH: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
pub static WATCH2: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
pub static WATCH_RIP: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

#[cold]
fn watch_hit(a: u64, size: u64, v: u64) {
    let w1 = WATCH.load(Ordering::Relaxed);
    let rip = WATCH_RIP.load(Ordering::Relaxed);
    if a < w1 + 8 && w1 < a + size {
        eprintln!("[watch] write {:#x} <- {:#x} (size {}) at rip {:#x}", a, v, size, rip);
        if a == w1 && size == 8 {
            WATCH2.store(v, Ordering::Relaxed);
        }
    }
    let w2 = WATCH2.load(Ordering::Relaxed);
    if w2 != 0 && a < w2 + 8 && w2 < a + size {
        eprintln!("[watch2] write {:#x} <- {:#x} (size {}) at rip {:#x}", a, v, size, rip);
    }
}

#[inline(always)]
pub fn wr<T: Copy>(a: u64, v: T) {
    tso_store();
    if WATCH.load(Ordering::Relaxed) != 0 {
        let mut x = 0u64;
        let n = std::mem::size_of::<T>().min(8);
        unsafe { std::ptr::copy_nonoverlapping(&v as *const T as *const u8, &mut x as *mut u64 as *mut u8, n) };
        watch_hit(a, std::mem::size_of::<T>() as u64, x);
    }
    unsafe { (a as *mut T).write_unaligned(v) }
}

/// Read `size` bytes (1, 2, 4 or 8) zero-extended.
#[inline(always)]
pub fn rdn(a: u64, size: u32) -> u64 {
    match size {
        1 => rd::<u8>(a) as u64,
        2 => rd::<u16>(a) as u64,
        4 => rd::<u32>(a) as u64,
        _ => rd::<u64>(a),
    }
}
#[inline(always)]
pub fn wrn(a: u64, size: u32, v: u64) {
    match size {
        1 => wr(a, v as u8),
        2 => wr(a, v as u16),
        4 => wr(a, v as u32),
        _ => wr(a, v),
    }
}

/// Atomic read-modify-write (lock prefix, xchg with memory). Misaligned
/// accesses fall back to a plain read and write.
pub fn atomic_rmw(a: u64, size: u32, f: &mut dyn FnMut(u64) -> u64) -> u64 {
    use std::sync::atomic::{AtomicU8, AtomicU16, AtomicU32, AtomicU64};
    macro_rules! cas_loop {
        ($t:ty, $at:ty) => {{
            let at = unsafe { &*(a as *const $at) };
            let mut old = at.load(Ordering::SeqCst);
            loop {
                let new = f(old as u64) as $t;
                match at.compare_exchange_weak(old, new, Ordering::SeqCst, Ordering::SeqCst) {
                    Ok(_) => return old as u64,
                    Err(cur) => old = cur,
                }
            }
        }};
    }
    if a % size as u64 == 0 {
        match size {
            1 => cas_loop!(u8, AtomicU8),
            2 => cas_loop!(u16, AtomicU16),
            4 => cas_loop!(u32, AtomicU32),
            _ => cas_loop!(u64, AtomicU64),
        }
    }
    let old = rdn(a, size);
    wrn(a, size, f(old));
    old
}

/// Atomic 128-bit compare-exchange (cmpxchg16b, 16-byte aligned operand).
/// Returns the old value; success = old == expected.
pub fn atomic_cas128(a: u64, expected: u128, new: u128) -> u128 {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        let mut lo = expected as u64;
        let mut hi = (expected >> 64) as u64;
        std::arch::asm!(
            "caspal x0, x1, x2, x3, [x4]",
            inout("x0") lo,
            inout("x1") hi,
            in("x2") new as u64,
            in("x3") (new >> 64) as u64,
            in("x4") a,
            options(nostack, preserves_flags)
        );
        ((hi as u128) << 64) | lo as u128
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        static LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
        let _g = LOCK.lock().unwrap();
        let old: u128 = rd(a);
        if old == expected {
            wr(a, new);
        }
        old
    }
}

impl Machine for State {
    #[inline(always)]
    fn xmm(&mut self) -> &mut [[u8; 16]] {
        &mut self.xmm
    }
    #[inline(always)]
    fn mm(&mut self) -> &mut [u64; 8] {
        &mut self.mm
    }
    #[inline(always)]
    fn x87(&mut self) -> &mut X87 {
        &mut self.x87
    }
    #[inline(always)]
    fn x87_ref(&self) -> &X87 {
        &self.x87
    }
    #[inline(always)]
    fn mmx_enter(&mut self) {
        self.x87.top = 0;
        self.x87.empty = 0;
    }
    #[inline(always)]
    fn mxcsr(&mut self) -> &mut u32 {
        &mut self.mxcsr
    }
    #[inline(always)]
    fn flags(&mut self) -> &mut u32 {
        &mut self.flags
    }
    #[inline(always)]
    fn ea(&self, insn: &Instruction) -> u64 {
        State::ea(self, insn)
    }
    #[inline(always)]
    fn gpr(&self, r: Register) -> u64 {
        self.reg(r)
    }
    #[inline(always)]
    fn set_gpr(&mut self, r: Register, v: u64) {
        self.set_reg(r, v)
    }
    fn set_fault_addr(&mut self, a: u64) {
        self.fault_addr = a;
    }
    fn maskmov_addr(&self, insn: &Instruction) -> u64 {
        let edi = (0..insn.op_count()).any(|i| insn.op_kind(i) == iced_x86::OpKind::MemorySegEDI);
        if edi { self.gpr[RDI] & 0xffff_ffff } else { self.gpr[RDI] }
    }
    #[inline(always)]
    fn r8(&self, a: u64) -> u8 {
        rd(a)
    }
    #[inline(always)]
    fn r16(&self, a: u64) -> u16 {
        rd(a)
    }
    #[inline(always)]
    fn r32(&self, a: u64) -> u32 {
        rd(a)
    }
    #[inline(always)]
    fn r64(&self, a: u64) -> u64 {
        rd(a)
    }
    #[inline(always)]
    fn r128(&self, a: u64) -> [u8; 16] {
        rd(a)
    }
    #[inline(always)]
    fn w8(&mut self, a: u64, v: u8) {
        wr(a, v)
    }
    #[inline(always)]
    fn w16(&mut self, a: u64, v: u16) {
        wr(a, v)
    }
    #[inline(always)]
    fn w32(&mut self, a: u64, v: u32) {
        wr(a, v)
    }
    #[inline(always)]
    fn w64(&mut self, a: u64, v: u64) {
        wr(a, v)
    }
    #[inline(always)]
    fn w128(&mut self, a: u64, v: [u8; 16]) {
        wr(a, v)
    }
}
