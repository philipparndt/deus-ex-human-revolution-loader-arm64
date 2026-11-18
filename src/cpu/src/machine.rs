//! Guest machine abstraction shared by the i386 core (`CpuState`, guest memory
//! in a 4 GB window) and the x86_64 core (`x64::State`, guest memory = host
//! memory). Instruction families that are identical in both modes (SSE/MMX)
//! are written once against this trait; monomorphization keeps the i386 path
//! as fast as before.

use crate::mem;
use crate::state::{CpuState, EDI, X87};
use iced_x86::{Instruction, OpKind, Register};

pub trait Machine {
    /// xmm registers (8 in i386 mode, 16 in x86_64 mode).
    fn xmm(&mut self) -> &mut [[u8; 16]];
    fn mm(&mut self) -> &mut [u64; 8];
    fn x87(&mut self) -> &mut X87;
    fn x87_ref(&self) -> &X87;
    /// An MMX instruction executes: x87 top = 0, all tags valid.
    fn mmx_enter(&mut self);
    fn mxcsr(&mut self) -> &mut u32;
    /// Low 32 bits of (e/r)flags.
    fn flags(&mut self) -> &mut u32;
    /// Effective address of the memory operand.
    fn ea(&self, insn: &Instruction) -> u64;
    /// General purpose (or segment) register, zero-extended.
    fn gpr(&self, r: Register) -> u64;
    /// Write a general purpose register with the mode's width semantics.
    fn set_gpr(&mut self, r: Register, v: u64);
    /// Record the address of a faulting access.
    fn set_fault_addr(&mut self, a: u64);
    /// Destination of maskmovq/maskmovdqu (ds:[(e/r)di]).
    fn maskmov_addr(&self, insn: &Instruction) -> u64;

    fn r8(&self, a: u64) -> u8;
    fn r16(&self, a: u64) -> u16;
    fn r32(&self, a: u64) -> u32;
    fn r64(&self, a: u64) -> u64;
    fn r128(&self, a: u64) -> [u8; 16];
    fn w8(&mut self, a: u64, v: u8);
    fn w16(&mut self, a: u64, v: u16);
    fn w32(&mut self, a: u64, v: u32);
    fn w64(&mut self, a: u64, v: u64);
    fn w128(&mut self, a: u64, v: [u8; 16]);
}

impl Machine for CpuState {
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
        &mut self.eflags
    }
    #[inline(always)]
    fn ea(&self, insn: &Instruction) -> u64 {
        crate::interp::ea(self, insn) as u64
    }
    #[inline(always)]
    fn gpr(&self, r: Register) -> u64 {
        crate::interp::read_reg(self, r) as u64
    }
    #[inline(always)]
    fn set_gpr(&mut self, r: Register, v: u64) {
        crate::interp::write_reg(self, r, v as u32)
    }
    fn set_fault_addr(&mut self, a: u64) {
        self.fault_addr = a as u32;
    }
    fn maskmov_addr(&self, insn: &Instruction) -> u64 {
        (if (0..insn.op_count()).any(|i| insn.op_kind(i) == OpKind::MemorySegDI) {
            self.gpr[EDI] & 0xffff
        } else {
            self.gpr[EDI]
        }) as u64
    }

    #[inline(always)]
    fn r8(&self, a: u64) -> u8 {
        mem::r8(a as u32)
    }
    #[inline(always)]
    fn r16(&self, a: u64) -> u16 {
        mem::r16(a as u32)
    }
    #[inline(always)]
    fn r32(&self, a: u64) -> u32 {
        mem::r32(a as u32)
    }
    #[inline(always)]
    fn r64(&self, a: u64) -> u64 {
        mem::r64(a as u32)
    }
    #[inline(always)]
    fn r128(&self, a: u64) -> [u8; 16] {
        mem::r128(a as u32)
    }
    #[inline(always)]
    fn w8(&mut self, a: u64, v: u8) {
        mem::w8(a as u32, v)
    }
    #[inline(always)]
    fn w16(&mut self, a: u64, v: u16) {
        mem::w16(a as u32, v)
    }
    #[inline(always)]
    fn w32(&mut self, a: u64, v: u32) {
        mem::w32(a as u32, v)
    }
    #[inline(always)]
    fn w64(&mut self, a: u64, v: u64) {
        mem::w64(a as u32, v)
    }
    #[inline(always)]
    fn w128(&mut self, a: u64, v: [u8; 16]) {
        mem::w128(a as u32, v)
    }
}
