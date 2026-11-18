//! Native translations of SSE/SSE2 (and a few hot GPR instructions whose flag
//! behaviour needs more than the core ALU path). xmm registers stay in State:
//! every instruction loads its operands into v0..v7, computes, and stores the
//! result back. NZCV is left alone except where x86 defines flags.

use super::*;

const V0: u32 = 0;
const V1: u32 = 1;
const V2: u32 = 2;
const V3: u32 = 3;
const V4: u32 = 4;
const V5: u32 = 5;
const V6: u32 = 6;
const V7: u32 = 7;

const B: u32 = 0; // element sizes
const H: u32 = 1;
const S: u32 = 2;
const D: u32 = 3;

fn xmm_idx(r: Register) -> Option<u32> {
    if r.is_xmm() {
        let i = r as u32 - Register::XMM0 as u32;
        if i < 16 {
            return Some(i);
        }
    }
    None
}
/// First host vector register of the guest xmm file (xmm i = v(XV + i)).
pub(super) const XV: u32 = 16;

impl<'a> Tr<'a> {
    fn is_x(insn: &Instruction, i: u32) -> bool {
        insn.op_kind(i) == OpKind::Register && xmm_idx(insn.op_register(i)).is_some()
    }
    fn xi(insn: &Instruction, i: u32) -> u32 {
        xmm_idx(insn.op_register(i)).unwrap()
    }
    /// Operand is an xmm register or a translatable memory operand.
    fn xm(insn: &Instruction, i: u32) -> bool {
        Self::is_x(insn, i) || (insn.op_kind(i) == OpKind::Memory && Self::mem_ok(insn))
    }

    // Guest xmm registers live in v16..v31 (spilled to State by spill()).
    fn ldq(&mut self, v: u32, x: u32) {
        self.vmov(v, XV + x);
    }
    fn stq(&mut self, v: u32, x: u32) {
        self.vmov(XV + x, v);
    }
    /// mov vd.16b, vn.16b
    fn vmov(&mut self, d: u32, n: u32) {
        if d != n {
            self.e(0x4EA0_1C00 | (n << 16) | (n << 5) | d);
        }
    }
    /// Low `bytes` of guest xmm x -> vector v, rest zeroed (like a narrow load).
    fn ldx(&mut self, bytes: u32, v: u32, x: u32) {
        let n = XV + x;
        match bytes {
            4 => self.e(0x1E20_4000 | (n << 5) | v), // fmov s, s
            8 => self.e(0x1E60_4000 | (n << 5) | v), // fmov d, d
            _ => self.vmov(v, n),
        }
    }
    /// Element at byte offset `off` (size 1 << lg, 4 or 8) of guest xmm x: dup to scalar v.
    fn ldx_lane(&mut self, lg: u32, v: u32, x: u32, off: u32) {
        let lane = off >> lg;
        let imm5 = if lg == 3 { (lane << 4) | 8 } else { (lane << 3) | 4 };
        self.e(0x5E00_0400 | (imm5 << 16) | ((XV + x) << 5) | v); // dup s/d, vn.t[lane]
    }
    /// umov w/x rt, guest xmm x element at byte offset `off` (size 1 << lg, 4 or 8)
    fn x_to_gpr(&mut self, lg: u32, rt: u32, x: u32, off: u32) {
        let lane = off >> lg;
        if lg == 3 {
            self.e(0x4E00_3C00 | (((lane << 4) | 8) << 16) | ((XV + x) << 5) | rt);
        } else {
            self.e(0x0E00_3C00 | (((lane << 3) | 4) << 16) | ((XV + x) << 5) | rt);
        }
    }
    /// ins guest xmm x element at byte offset `off` (size 1 << lg), wn/xn
    fn gpr_to_x(&mut self, lg: u32, rn: u32, x: u32, off: u32) {
        let lane = off >> lg;
        let imm5 = if lg == 3 { (lane << 4) | 8 } else { (lane << 3) | 4 };
        self.e(0x4E00_1C00 | (imm5 << 16) | (rn << 5) | (XV + x));
    }
    /// ldr s/d/q vt, [xn, #off] (bytes 4, 8, 16)
    fn ldv(&mut self, bytes: u32, v: u32, xn: u32, off: u32) {
        match bytes {
            4 => self.e(0xBD40_0000 | ((off / 4) << 10) | (xn << 5) | v),
            8 => self.e(0xFD40_0000 | ((off / 8) << 10) | (xn << 5) | v),
            _ => self.m.a.ldr_q_imm(v, xn, off),
        }
    }
    fn stv(&mut self, bytes: u32, v: u32, xn: u32, off: u32) {
        match bytes {
            4 => self.e(0xBD00_0000 | ((off / 4) << 10) | (xn << 5) | v),
            8 => self.e(0xFD00_0000 | ((off / 8) << 10) | (xn << 5) | v),
            _ => self.m.a.str_q_imm(v, xn, off),
        }
    }
    /// Guest memory operand -> vector register (narrow loads zero the rest).
    fn ldmem(&mut self, insn: &Instruction, bytes: u32, v: u32) {
        let ad = self.ea(insn, true);
        self.ldv(bytes, v, ad, 0);
        if self.tso && !Self::is_stack(insn) {
            self.m.dmb_ld();
        }
    }
    fn stmem(&mut self, insn: &Instruction, bytes: u32, v: u32) {
        let ad = self.ea(insn, true);
        if self.tso && !Self::is_stack(insn) {
            self.m.dmb_st();
        }
        self.stv(bytes, v, ad, 0);
    }
    /// Operand i (xmm or memory of `bytes`) -> v.
    fn src(&mut self, insn: &Instruction, i: u32, bytes: u32, v: u32) {
        if Self::is_x(insn, i) {
            self.ldq(v, Self::xi(insn, i));
        } else {
            self.ldmem(insn, bytes, v);
        }
    }

    // vector encodings not in a64.rs
    fn v3(&mut self, u: u32, size: u32, opcode: u32, d: u32, n: u32, m: u32) {
        self.m.a.v3(1, u, size, opcode, d, n, m)
    }
    fn ins(&mut self, sz: u32, d: u32, i: u32, n: u32, j: u32) {
        self.m.a.ins_elem(sz, d, i, n, j)
    }
    /// ushll/sshll(2) vd, vn, #0 (widen element size sz -> sz+1)
    fn xtl(&mut self, upper: bool, signed: bool, sz: u32, d: u32, n: u32) {
        self.m.a.vshift(upper as u32, (!signed) as u32, 8 << sz, 0x14, d, n)
    }

    /// Packed dst = dst OP src (both full xmm): the emit closure gets (d, n = dst, m = src).
    fn packed(&mut self, insn: &Instruction, f: impl FnOnce(&mut Self, u32, u32, u32)) -> bool {
        if !Self::is_x(insn, 0) || !Self::xm(insn, 1) || insn.op_count() != 2 {
            return false;
        }
        // operands straight from the pinned registers; the result goes through v2
        // (closures may read n / s after writing d)
        let d = Self::xi(insn, 0);
        let s = if Self::is_x(insn, 1) {
            XV + Self::xi(insn, 1)
        } else {
            self.ldmem(insn, 16, V1);
            V1
        };
        f(self, V2, XV + d, s);
        self.stq(V2, d);
        true
    }

    /// Scalar float dst.lane0 = dst OP src (dbl: 64-bit lane).
    fn scalar(&mut self, insn: &Instruction, dbl: bool, f: impl FnOnce(&mut Self, u32, u32, u32)) -> bool {
        if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
            return false;
        }
        let d = Self::xi(insn, 0);
        let bytes = if dbl { 8 } else { 4 };
        // lane 0 of the pinned registers is all the op reads
        let s = if Self::is_x(insn, 1) {
            XV + Self::xi(insn, 1)
        } else {
            self.ldmem(insn, bytes, V1);
            V1
        };
        f(self, V2, XV + d, s);
        self.ins(if dbl { D } else { S }, XV + d, 0, V2, 0);
        true
    }

    fn fp_scalar_op(&mut self, dbl: bool, op: Mnemonic, d: u32, n: u32, m: u32) {
        use Mnemonic::*;
        let a = &mut self.m.a;
        match op {
            Addss | Addsd => a.fadd_s(dbl, d, n, m),
            Subss | Subsd => a.fsub_s(dbl, d, n, m),
            Mulss | Mulsd => a.fmul_s(dbl, d, n, m),
            Divss | Divsd => a.fdiv_s(dbl, d, n, m),
            _ => a.fsqrt_s(dbl, d, m),
        }
    }

    fn mov128(&mut self, insn: &Instruction) -> bool {
        if Self::is_x(insn, 0) && Self::xm(insn, 1) {
            self.src(insn, 1, 16, XV + Self::xi(insn, 0));
            return true;
        }
        if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) && Self::is_x(insn, 1) {
            self.stmem(insn, 16, XV + Self::xi(insn, 1));
            return true;
        }
        false
    }

    /// movss / movsd (SSE forms)
    fn movs(&mut self, insn: &Instruction, bytes: u32) -> bool {
        let sz = if bytes == 8 { D } else { S };
        if Self::is_x(insn, 0) && Self::is_x(insn, 1) {
            self.ins(sz, XV + Self::xi(insn, 0), 0, XV + Self::xi(insn, 1), 0);
            return true;
        }
        if Self::is_x(insn, 0) && insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) {
            self.ldmem(insn, bytes, XV + Self::xi(insn, 0)); // narrow load zeroes the rest
            return true;
        }
        if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) && Self::is_x(insn, 1) {
            self.stmem(insn, bytes, XV + Self::xi(insn, 1)); // str s/d: lane 0
            return true;
        }
        false
    }

    /// movd / movq between xmm, GPR and memory
    fn movdq(&mut self, insn: &Instruction, bytes: u32) -> bool {
        let gpr = |i: u32| Self::gpr_op(insn, i) && insn.op_register(i).size() as u32 == bytes;
        if Self::is_x(insn, 0) {
            let d = Self::xi(insn, 0);
            if gpr(1) {
                let h = hreg(insn.op1_register());
                // fmov s0, w / fmov d0, x (zeroes the rest)
                self.e(if bytes == 8 { 0x9E67_0000 } else { 0x1E27_0000 } | (h << 5) | V0);
            } else if Self::is_x(insn, 1) {
                self.ldx(bytes, V0, Self::xi(insn, 1));
            } else if insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) {
                self.ldmem(insn, bytes, V0);
            } else {
                return false;
            }
            self.stq(V0, d);
            return true;
        }
        if !Self::is_x(insn, 1) {
            return false;
        }
        let s = Self::xi(insn, 1);
        if gpr(0) {
            let h = hreg(insn.op0_register());
            self.x_to_gpr(bytes.trailing_zeros(), h, s, 0); // umov w zero-extends
            return true;
        }
        if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) {
            self.ldx(bytes, V0, s);
            self.stmem(insn, bytes, V0);
            return true;
        }
        false
    }

    /// movhps/movlps/movhpd/movlpd/movhlps/movlhps
    fn movhl(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        let high = matches!(m, Movhps | Movhpd | Movlhps);
        if Self::is_x(insn, 0) {
            let d = Self::xi(insn, 0);
            self.ldq(V0, d);
            match m {
                Movhlps if Self::is_x(insn, 1) => {
                    self.ldq(V1, Self::xi(insn, 1));
                    self.ins(D, V0, 0, V1, 1);
                }
                Movlhps if Self::is_x(insn, 1) => {
                    self.ldq(V1, Self::xi(insn, 1));
                    self.ins(D, V0, 1, V1, 0);
                }
                Movhps | Movhpd | Movlps | Movlpd if insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) => {
                    self.ldmem(insn, 8, V1);
                    self.ins(D, V0, high as u32, V1, 0);
                }
                _ => return false,
            }
            self.stq(V0, d);
            return true;
        }
        if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) && Self::is_x(insn, 1) && matches!(m, Movhps | Movhpd | Movlps | Movlpd) {
            self.ldx_lane(3, V0, Self::xi(insn, 1), if high { 8 } else { 0 });
            self.stmem(insn, 8, V0);
            return true;
        }
        false
    }

    fn shift_imm(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        if !Self::is_x(insn, 0) || insn.op1_kind() != OpKind::Immediate8 {
            return false;
        }
        let d = Self::xi(insn, 0);
        let n = insn.immediate(1) as u32;
        let m = insn.mnemonic();
        self.ldq(V0, d);
        match m {
            Psrldq | Pslldq => {
                if n >= 16 {
                    self.m.a.vzero(V2);
                } else if n == 0 {
                    return {
                        self.stq(V0, d);
                        true
                    };
                } else {
                    self.m.a.vzero(V1);
                    if m == Psrldq {
                        self.m.a.ext16(V2, V0, V1, n);
                    } else {
                        self.m.a.ext16(V2, V1, V0, 16 - n);
                    }
                }
            }
            _ => {
                let (sz, kind) = match m {
                    Psrlw => (H, 0),
                    Psrld => (S, 0),
                    Psrlq => (D, 0),
                    Psraw => (H, 1),
                    Psrad => (S, 1),
                    Psllw => (H, 2),
                    Pslld => (S, 2),
                    _ => (D, 2),
                };
                let esize = 8 << sz;
                if n == 0 {
                    self.m.a.vmov(V2, V0);
                } else if kind == 1 {
                    self.m.a.vsshr(sz, V2, V0, n.min(esize));
                } else if n >= esize {
                    self.m.a.vzero(V2);
                } else if kind == 0 {
                    self.m.a.vushr(sz, V2, V0, n);
                } else {
                    self.m.a.vshl(sz, V2, V0, n);
                }
            }
        }
        self.stq(V2, d);
        true
    }

    fn shuffle(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        if !Self::is_x(insn, 0) || !Self::xm(insn, 1) || insn.op_count() != 3 {
            return false;
        }
        let imm = insn.immediate(2) as u32;
        let d = Self::xi(insn, 0);
        match insn.mnemonic() {
            Pshufd => {
                self.src(insn, 1, 16, V1);
                for i in 0..4 {
                    self.ins(S, V2, i, V1, (imm >> (2 * i)) & 3);
                }
            }
            Pshuflw | Pshufhw => {
                self.src(insn, 1, 16, V1);
                self.m.a.vmov(V2, V1);
                let base = if insn.mnemonic() == Pshufhw { 4 } else { 0 };
                for i in 0..4 {
                    self.ins(H, V2, base + i, V1, base + ((imm >> (2 * i)) & 3));
                }
            }
            Shufps => {
                self.ldq(V0, d);
                self.src(insn, 1, 16, V1);
                self.ins(S, V2, 0, V0, imm & 3);
                self.ins(S, V2, 1, V0, (imm >> 2) & 3);
                self.ins(S, V2, 2, V1, (imm >> 4) & 3);
                self.ins(S, V2, 3, V1, (imm >> 6) & 3);
            }
            Shufpd => {
                self.ldq(V0, d);
                self.src(insn, 1, 16, V1);
                self.ins(D, V2, 0, V0, imm & 1);
                self.ins(D, V2, 1, V1, (imm >> 1) & 1);
            }
            _ => return false,
        }
        self.stq(V2, d);
        true
    }

    /// cvtsi2ss/sd, cvt(t)ss2si/sd2si, cvtss2sd, cvtsd2ss
    fn cvt_scalar(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        match m {
            Cvtsi2ss | Cvtsi2sd => {
                if !Self::is_x(insn, 0) {
                    return false;
                }
                let dbl = m == Cvtsi2sd;
                let size = op_size(insn, 1);
                let g = match insn.op1_kind() {
                    OpKind::Register if Self::gpr_op(insn, 1) => hreg(insn.op1_register()),
                    OpKind::Memory if Self::mem_ok(insn) => {
                        let ad = self.ea(insn, true);
                        self.load(size, T0, ad, Self::is_stack(insn));
                        T0
                    }
                    _ => return false,
                };
                let d = Self::xi(insn, 0);
                // scvtf s1/d1, w/x
                self.e(0x1E22_0000 | sfb(size == 8) | ((dbl as u32) << 22) | (g << 5) | V1);
                self.ins(if dbl { D } else { S }, XV + d, 0, V1, 0);
                true
            }
            Cvttss2si | Cvttsd2si | Cvtss2si | Cvtsd2si => {
                if !Self::gpr_op(insn, 0) || !Self::xm(insn, 1) {
                    return false;
                }
                let dbl = matches!(m, Cvttsd2si | Cvtsd2si);
                let size = op_size(insn, 0);
                let bytes = if dbl { 8 } else { 4 };
                if Self::is_x(insn, 1) {
                    self.ldx(bytes, V1, Self::xi(insn, 1));
                } else {
                    self.ldmem(insn, bytes, V1);
                }
                let h = hreg(insn.op0_register());
                // fcvtzs / fcvtns x6 (round to nearest even: mxcsr default), 64-bit
                let op = if matches!(m, Cvttss2si | Cvttsd2si) { 0x1E38_0000 } else { 0x1E20_0000 };
                self.e(op | sfb(true) | ((dbl as u32) << 22) | (V1 << 5) | T6);
                // x86 returns the "integer indefinite" (MIN) for NaN and out-of-range values,
                // arm64 saturates (NaN -> 0)
                self.m.mrs_nzcv(T5);
                self.m.a.fcmp_s(dbl, V1, V1);
                self.m.cset(T4, Cond::Vs);
                if size == 8 {
                    self.m.movi(T3, i64::MAX as u64);
                    self.m.rr(SUBS, true, ZR, T6, T3);
                } else {
                    self.e(0xEB20_C000 | (T6 << 16) | (T6 << 5) | ZR); // cmp x6, w6, sxtw
                }
                self.m.cset(T7, if size == 8 { Cond::Eq } else { Cond::Ne });
                self.m.rr(ORR, false, T4, T4, T7);
                self.m.movi(T3, if size == 8 { 1u64 << 63 } else { 0x8000_0000 });
                self.m.ri(SUBSI, false, ZR, T4, 0, false); // cmp w4, #0
                self.m.csel(size == 8, h, T3, T6, Cond::Ne);
                self.m.msr_nzcv(T5);
                true
            }
            _ => false,
        }
    }

    /// ucomiss/comiss/ucomisd/comisd: ZF, PF, CF from the comparison, OF = SF = 0.
    fn ucomis(&mut self, insn: &Instruction, live: u32) -> bool {
        if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
            return false;
        }
        let dbl = matches!(insn.mnemonic(), Mnemonic::Ucomisd | Mnemonic::Comisd);
        let bytes = if dbl { 8 } else { 4 };
        if live == 0 {
            return true;
        }
        self.ldx(bytes, V0, Self::xi(insn, 0));
        if Self::is_x(insn, 1) {
            self.ldx(bytes, V1, Self::xi(insn, 1));
        } else {
            self.ldmem(insn, bytes, V1);
        }
        self.m.a.fcmp_s(dbl, V0, V1);
        self.m.cset(T0, Cond::Vs); // unordered
        self.m.cset(T1, Cond::Mi); // less
        self.m.cset(T2, Cond::Eq); // equal
        self.m.rr(ORR, false, T2, T2, T0); // ZF
        self.m.rr(ORR, false, T1, T1, T0); // CF
        self.e(0x5200_0000 | (T1 << 5) | T1); // eor w1, w1, #1 (host C = !CF)
        self.m.lsl(false, T2, T2, 30);
        self.m.rr_sh(ORR, false, T2, T2, T1, 0, 29);
        self.m.msr_nzcv(T2);
        if live & FPF != 0 {
            self.e(0x5200_0000 | (T0 << 5) | PFR); // pf result: 0 (PF = 1) when unordered
        }
        true
    }

    /// The SSE/SSE2 subset translated natively.
    pub(super) fn sse(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        // only legacy-encoded SSE (no VEX/EVEX) with xmm registers
        if insn.encoding() != iced_x86::EncodingKind::Legacy {
            return false;
        }
        for i in 0..insn.op_count() {
            if insn.op_kind(i) == OpKind::Register {
                let r = insn.op_register(i);
                if r.is_mm() || (r.is_vector_register() && xmm_idx(r).is_none()) {
                    return false;
                }
            }
        }
        let m = insn.mnemonic();
        if matches!(m, Xorps | Xorpd | Pxor) && Self::is_x(insn, 0) && Self::is_x(insn, 1) && Self::xi(insn, 0) == Self::xi(insn, 1) {
            self.e(0x6F00_E400 | (XV + Self::xi(insn, 0))); // movi v.2d, #0
            return true;
        }
        match m {
            Movaps | Movups | Movapd | Movupd | Movdqa | Movdqu | Lddqu => self.mov128(insn),
            Movss => self.movs(insn, 4),
            Movsd if Self::is_x(insn, 0) || Self::is_x(insn, 1) => self.movs(insn, 8),
            Movq => self.movdq(insn, 8),
            Movd => self.movdq(insn, 4),
            Movhps | Movhpd | Movlps | Movlpd | Movhlps | Movlhps => self.movhl(insn),

            Addss | Subss | Mulss | Divss => self.scalar(insn, false, |t, d, n, s| t.fp_scalar_op(false, m, d, n, s)),
            Addsd | Subsd | Mulsd | Divsd => self.scalar(insn, true, |t, d, n, s| t.fp_scalar_op(true, m, d, n, s)),

            Sqrtss | Sqrtsd => {
                let dbl = m == Sqrtsd;
                self.scalar(insn, dbl, |t, d, _n, s| t.m.a.fsqrt_s(dbl, d, s))
            }
            Sqrtps | Sqrtpd => {
                let dbl = m == Sqrtpd;
                self.packed(insn, |t, d, _n, s| t.m.a.fsqrt_v(dbl, d, s))
            }
            // exact 1/sqrt and 1/x (x86 gives ~12-bit approximations; the interpreter is exact too)
            Rsqrtps => self.packed(insn, |t, d, _n, s| {
                t.m.a.fsqrt_v(false, V3, s);
                t.e(0x4F03_F600 | V4); // fmov v4.4s, #1.0
                t.m.a.fdiv_v(false, d, V4, V3);
            }),
            Rcpps => self.packed(insn, |t, d, _n, s| {
                t.e(0x4F03_F600 | V4);
                t.m.a.fdiv_v(false, d, V4, s);
            }),
            Rsqrtss => self.scalar(insn, false, |t, d, _n, s| {
                t.m.a.fsqrt_s(false, V3, s);
                t.e(0x1E2E_1000 | V4); // fmov s4, #1.0
                t.m.a.fdiv_s(false, d, V4, V3);
            }),
            Rcpss => self.scalar(insn, false, |t, d, _n, s| {
                t.e(0x1E2E_1000 | V4);
                t.m.a.fdiv_s(false, d, V4, s);
            }),
            Pmuludq => self.packed(insn, |t, d, n, s| {
                t.e(0x0EA1_2800 | (n << 5) | V3); // xtn v3.2s, n.2d (low dwords)
                t.e(0x0EA1_2800 | (s << 5) | V4);
                t.m.a.vmull(false, true, S, d, V3, V4); // umull .2d
            }),
            Addsubps | Addsubpd => {
                let dbl = m == Addsubpd;
                self.packed(insn, |t, d, n, s| {
                    t.m.a.fadd_v(dbl, V3, n, s);
                    t.m.a.fsub_v(dbl, V4, n, s);
                    // odd lanes from the sum: mask 0xffffffff00000000 (ps) / high qword (pd)
                    if dbl {
                        t.m.a.vmov(V5, V4);
                        t.ins(D, V5, 1, V3, 1);
                    } else {
                        t.e(0x6F07_E600 | V5); // movi v5.2d, #0xffffffff00000000
                        t.m.a.vbsl(V5, V3, V4);
                    }
                    t.m.a.vmov(d, V5);
                })
            }
            Cvtps2pd => {
                if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
                    return false;
                }
                if Self::is_x(insn, 1) {
                    self.ldq(V1, Self::xi(insn, 1));
                } else {
                    self.ldmem(insn, 8, V1);
                }
                self.e(0x0E61_7800 | (V1 << 5) | V2); // fcvtl v2.2d, v1.2s
                self.stq(V2, Self::xi(insn, 0));
                true
            }
            Roundss | Roundsd if insn.op_count() == 3 => {
                let dbl = m == Roundsd;
                let imm = insn.immediate(2) as u32;
                // imm bit 2: MXCSR mode (round to nearest here, like the rest of the JIT)
                let op = if imm & 4 != 0 { 0x1E24_4000 } else { [0x1E24_4000, 0x1E25_4000, 0x1E24_C000, 0x1E25_C000][(imm & 3) as usize] };
                self.scalar(insn, dbl, |t, d, _n, s| t.e(op | ((dbl as u32) << 22) | (s << 5) | d))
            }
            Pmovmskb => {
                if !Self::gpr_op(insn, 0) || !Self::is_x(insn, 1) {
                    return false;
                }
                let h = hreg(insn.op0_register());
                self.ldq(V1, Self::xi(insn, 1));
                self.e(0x6F09_0400 | (V1 << 5) | V3); // ushr v3.16b, v1.16b, #7
                self.e(0x6F19_1400 | (V3 << 5) | V3); // usra v3.8h, v3.8h, #7
                self.e(0x6F32_1400 | (V3 << 5) | V3); // usra v3.4s, v3.4s, #14
                self.e(0x6F64_1400 | (V3 << 5) | V3); // usra v3.2d, v3.2d, #28
                self.e(0x0E01_3C00 | (V3 << 5) | h); // umov w, v3.b[0]
                self.e(0x0E11_3C00 | (V3 << 5) | TB); // umov w17, v3.b[8]
                self.m.rr_sh(ORR, false, h, h, TB, 0, 8);
                true
            }
            Pinsrb if insn.op_count() == 3 && Self::is_x(insn, 0) => {
                let lane = insn.immediate(2) as u32 & 15;
                let d = Self::xi(insn, 0);
                let r = if Self::gpr_op(insn, 1) {
                    hreg(insn.op1_register())
                } else if insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) {
                    let ad = self.ea(insn, true);
                    self.load(1, TB, ad, Self::is_stack(insn));
                    TB
                } else {
                    return false;
                };
                self.e(0x4E00_1C00 | (((lane << 1) | 1) << 16) | (r << 5) | (XV + d)); // ins v.b[lane], w
                true
            }
            Psrlw | Psrld | Psrlq | Psraw | Psrad | Psllw | Pslld | Psllq if insn.op1_kind() != OpKind::Immediate8 => {
                if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
                    return false;
                }
                let (sz, bits) = match m {
                    Psrlw | Psraw | Psllw => (H, 16),
                    Psrld | Psrad | Pslld => (S, 32),
                    _ => (D, 64),
                };
                // count: low qword of the source, clamped to the element size (vector ops:
                // NZCV holds guest flags)
                if Self::is_x(insn, 1) {
                    self.ldq(V3, Self::xi(insn, 1));
                } else {
                    self.ldmem(insn, 8, V3);
                }
                self.e(0x4E08_0400 | (V3 << 5) | V3); // dup v3.2d, v3.d[0]
                self.m.movi(TB, bits);
                self.e(0x4E08_0C00 | (TB << 5) | V4); // dup v4.2d, x17
                self.e(0x6EE0_3400 | (V4 << 16) | (V3 << 5) | V5); // cmhi v5.2d, v3, v4
                self.m.a.vbsl(V5, V4, V3); // v5 = count > bits ? bits : count
                if !matches!(m, Psllw | Pslld | Psllq) {
                    self.e(0x6EE0_B800 | (V5 << 5) | V5); // neg v5.2d: right shift
                }
                match sz {
                    H => self.e(0x4E02_0400 | (V5 << 5) | V5), // dup v5.8h, v5.h[0]
                    S => self.e(0x4E04_0400 | (V5 << 5) | V5), // dup v5.4s, v5.s[0]
                    _ => {}
                }
                let d = Self::xi(insn, 0);
                self.ldq(V0, d);
                let u = !matches!(m, Psraw | Psrad) as u32;
                self.v3(u, sz, 0x08, V2, V0, V5); // ushl / sshl
                self.stq(V2, d);
                true
            }
            Addps | Addpd => self.packed(insn, |t, d, n, s| t.m.a.fadd_v(m == Addpd, d, n, s)),
            Subps | Subpd => self.packed(insn, |t, d, n, s| t.m.a.fsub_v(m == Subpd, d, n, s)),
            Mulps | Mulpd => self.packed(insn, |t, d, n, s| t.m.a.fmul_v(m == Mulpd, d, n, s)),
            Divps | Divpd => self.packed(insn, |t, d, n, s| t.m.a.fdiv_v(m == Divpd, d, n, s)),
            Andps | Andpd | Pand => self.packed(insn, |t, d, n, s| t.m.a.vand(d, n, s)),
            Andnps | Andnpd | Pandn => self.packed(insn, |t, d, n, s| t.m.a.vbic(d, s, n)),
            Orps | Orpd | Por => self.packed(insn, |t, d, n, s| t.m.a.vorr(d, n, s)),
            Xorps | Xorpd | Pxor => self.packed(insn, |t, d, n, s| t.m.a.veor(d, n, s)),

            Paddb | Paddw | Paddd | Paddq | Psubb | Psubw | Psubd | Psubq => {
                let sz = match m {
                    Paddb | Psubb => B,
                    Paddw | Psubw => H,
                    Paddd | Psubd => S,
                    _ => D,
                };
                let sub = matches!(m, Psubb | Psubw | Psubd | Psubq);
                self.packed(insn, |t, d, n, s| if sub { t.m.a.vsub(sz, d, n, s) } else { t.m.a.vadd(sz, d, n, s) })
            }
            Paddsb | Paddsw | Paddusb | Paddusw | Psubsb | Psubsw | Psubusb | Psubusw => {
                let sz = if matches!(m, Paddsb | Paddusb | Psubsb | Psubusb) { B } else { H };
                let u = matches!(m, Paddusb | Paddusw | Psubusb | Psubusw) as u32;
                let op = if matches!(m, Paddsb | Paddsw | Paddusb | Paddusw) { 0x01 } else { 0x05 };
                self.packed(insn, |t, d, n, s| t.v3(u, sz, op, d, n, s))
            }
            Pcmpeqb | Pcmpeqw | Pcmpeqd => {
                let sz = match m {
                    Pcmpeqb => B,
                    Pcmpeqw => H,
                    _ => S,
                };
                self.packed(insn, |t, d, n, s| t.m.a.vcmeq(sz, d, n, s))
            }
            Pcmpgtb | Pcmpgtw | Pcmpgtd => {
                let sz = match m {
                    Pcmpgtb => B,
                    Pcmpgtw => H,
                    _ => S,
                };
                self.packed(insn, |t, d, n, s| t.m.a.vcmgt(sz, d, n, s))
            }
            Pmaxub => self.packed(insn, |t, d, n, s| t.v3(1, B, 0x0c, d, n, s)),
            Pminub => self.packed(insn, |t, d, n, s| t.v3(1, B, 0x0d, d, n, s)),
            Pmaxsw => self.packed(insn, |t, d, n, s| t.v3(0, H, 0x0c, d, n, s)),
            Pminsw => self.packed(insn, |t, d, n, s| t.v3(0, H, 0x0d, d, n, s)),
            Pavgb => self.packed(insn, |t, d, n, s| t.v3(1, B, 0x02, d, n, s)),
            Pavgw => self.packed(insn, |t, d, n, s| t.v3(1, H, 0x02, d, n, s)),
            Pmullw => self.packed(insn, |t, d, n, s| t.m.a.vmul(H, d, n, s)),
            Pmulld => self.packed(insn, |t, d, n, s| t.m.a.vmul(S, d, n, s)),
            Pmulhw | Pmulhuw => {
                let u = m == Pmulhuw;
                self.packed(insn, |t, d, n, s| {
                    t.m.a.vmull(false, u, H, V3, n, s);
                    t.m.a.vmull(true, u, H, V4, n, s);
                    t.m.a.vperm(5, H, d, V3, V4); // uzp2: high halves
                })
            }
            Pmaddwd => self.packed(insn, |t, d, n, s| {
                t.m.a.vmull(false, false, H, V3, n, s);
                t.m.a.vmull(true, false, H, V4, n, s);
                t.m.a.vaddp(S, d, V3, V4);
            }),
            Pmaddubsw => self.packed(insn, |t, d, n, s| {
                t.xtl(false, false, B, V3, n); // dst bytes unsigned
                t.xtl(false, true, B, V4, s); // src bytes signed
                t.m.a.vmul(H, V3, V3, V4);
                t.xtl(true, false, B, V5, n);
                t.xtl(true, true, B, V6, s);
                t.m.a.vmul(H, V5, V5, V6);
                t.m.a.vperm(1, H, V6, V3, V5); // even products
                t.m.a.vperm(5, H, V7, V3, V5); // odd products
                t.v3(0, H, 0x01, d, V6, V7); // sqadd
            }),
            Punpcklbw | Punpcklwd | Punpckldq | Punpcklqdq | Punpckhbw | Punpckhwd | Punpckhdq | Punpckhqdq
            | Unpcklps | Unpckhps | Unpcklpd | Unpckhpd => {
                let sz = match m {
                    Punpcklbw | Punpckhbw => B,
                    Punpcklwd | Punpckhwd => H,
                    Punpckldq | Punpckhdq | Unpcklps | Unpckhps => S,
                    _ => D,
                };
                let hi = matches!(m, Punpckhbw | Punpckhwd | Punpckhdq | Punpckhqdq | Unpckhps | Unpckhpd);
                self.packed(insn, |t, d, n, s| t.m.a.vperm(if hi { 7 } else { 3 }, sz, d, n, s))
            }
            Packsswb | Packssdw | Packuswb | Packusdw => {
                let sz = if matches!(m, Packsswb | Packuswb) { B } else { H };
                let unsigned = matches!(m, Packuswb | Packusdw);
                self.packed(insn, |t, d, n, s| {
                    if unsigned {
                        t.m.a.sqxtun(false, sz, d, n);
                        t.m.a.sqxtun(true, sz, d, s);
                    } else {
                        t.m.a.sqxtn(false, sz, d, n);
                        t.m.a.sqxtn(true, sz, d, s);
                    }
                })
            }
            Psrlw | Psrld | Psrlq | Psraw | Psrad | Psllw | Pslld | Psllq | Psrldq | Pslldq => self.shift_imm(insn),
            Pshufd | Pshuflw | Pshufhw | Shufps | Shufpd => self.shuffle(insn),
            Palignr => {
                if !Self::is_x(insn, 0) || !Self::xm(insn, 1) || insn.op_count() != 3 {
                    return false;
                }
                let n = insn.immediate(2) as u32;
                let d = Self::xi(insn, 0);
                self.ldq(V0, d);
                self.src(insn, 1, 16, V1);
                // (dst:src) >> 8n bytes
                if n < 16 {
                    if n == 0 {
                        self.m.a.vmov(V2, V1);
                    } else {
                        self.m.a.ext16(V2, V1, V0, n);
                    }
                } else if n < 32 {
                    self.m.a.vzero(V3);
                    if n == 16 {
                        self.m.a.vmov(V2, V0);
                    } else {
                        self.m.a.ext16(V2, V0, V3, n - 16);
                    }
                } else {
                    self.m.a.vzero(V2);
                }
                self.stq(V2, d);
                true
            }
            Pmulhrsw => self.packed(insn, |t, d, n, s| t.v3(1, H, 0x16, d, n, s)), // sqrdmulh
            Psadbw => self.packed(insn, |t, d, n, s| {
                t.v3(1, B, 0x0e, V3, n, s); // uabd
                t.m.a.v2misc(1, 1, B, 0x02, V3, V3); // uaddlp .8h
                t.m.a.v2misc(1, 1, H, 0x02, V3, V3); // uaddlp .4s
                t.m.a.v2misc(1, 1, S, 0x02, d, V3); // uaddlp .2d
            }),
            Movshdup => self.packed(insn, |t, d, _n, s| t.m.a.vperm(6, S, d, s, s)), // trn2
            Movsldup => self.packed(insn, |t, d, _n, s| t.m.a.vperm(2, S, d, s, s)), // trn1
            Maxps | Minps | Maxpd | Minpd => {
                let dbl = matches!(m, Maxpd | Minpd);
                let max = matches!(m, Maxps | Maxpd);
                self.packed(insn, |t, d, n, s| t.minmax(dbl, max, d, n, s))
            }
            Maxss | Minss | Maxsd | Minsd => {
                let dbl = matches!(m, Maxsd | Minsd);
                let max = matches!(m, Maxss | Maxsd);
                self.scalar(insn, dbl, |t, d, n, s| t.minmax(dbl, max, d, n, s))
            }
            Cmpss | Cmpsd | Cmpps | Cmppd => {
                if insn.op_count() != 3 {
                    return false;
                }
                let dbl = matches!(m, Cmpsd | Cmppd);
                let pred = insn.immediate(2) as u32 & 7;
                if matches!(m, Cmpss | Cmpsd) {
                    // scalar(): needs op count 2 semantics; operands 0/1 are the same
                    self.scalar(insn, dbl, |t, d, n, s| t.fcmp_pred(dbl, pred, d, n, s))
                } else {
                    if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
                        return false;
                    }
                    let dx = Self::xi(insn, 0);
                    self.ldq(V0, dx);
                    self.src(insn, 1, 16, V1);
                    self.fcmp_pred(dbl, pred, V2, V0, V1);
                    self.stq(V2, dx);
                    true
                }
            }
            Cvtdq2ps => self.packed(insn, |t, d, _n, s| t.m.a.scvtf_v(false, d, s)),
            Cvttps2dq => self.packed(insn, |t, d, _n, s| {
                t.m.a.fcvtzs_4s(V3, s);
                // lanes that saturated to MAX (overflow) or came from NaN -> 0x80000000
                t.m.a.movi_4s(V4, 0x80, 24);
                t.m.a.vnot(V5, V4); // 0x7fffffff
                t.m.a.vcmeq(S, V5, V3, V5);
                t.m.a.fcmeq_v(false, V6, s, s);
                t.m.a.vnot(V6, V6);
                t.m.a.vorr(V5, V5, V6);
                t.m.a.vbsl(V5, V4, V3); // V5 = mask ? MIN : r
                t.m.a.vmov(d, V5);
            }),
            Cvtsi2ss | Cvtsi2sd | Cvttss2si | Cvttsd2si | Cvtss2si | Cvtsd2si => self.cvt_scalar(insn),
            Cvtss2sd | Cvtsd2ss => self.cvt_widen(insn),
            Ucomiss | Comiss | Ucomisd | Comisd => self.ucomis(insn, live),
            Pshufb => self.packed(insn, |t, d, n, s| {
                t.e(0x4F04_E5E0 | V3); // movi v3.16b, #0x8f
                t.m.a.vand(V3, s, V3); // index, >= 16 when bit 7 set (tbl -> 0)
                t.e(0x4E00_0000 | (V3 << 16) | (n << 5) | d); // tbl vd.16b, {vn.16b}, v3.16b
            }),
            Haddps | Haddpd => self.packed(insn, |t, d, n, s| t.v3(1, (m == Haddpd) as u32, 0x1a, d, n, s)), // faddp
            Hsubps | Hsubpd => {
                let sz = if m == Hsubpd { D } else { S };
                self.packed(insn, |t, d, n, s| {
                    t.m.a.vperm(1, sz, V3, n, s); // uzp1: even lanes
                    t.m.a.vperm(5, sz, V4, n, s); // uzp2: odd lanes
                    t.m.a.fsub_v(sz == D, d, V3, V4);
                })
            }
            Insertps | Blendps | Blendpd | Pblendw | Extractps | Pextrd | Pextrq | Pinsrd | Pinsrq | Movmskps
            | Movmskpd | Pmovzxbw | Pmovzxbd | Pmovzxbq | Pmovzxwd | Pmovzxwq | Pmovzxdq | Pmovsxbw | Pmovsxbd
            | Pmovsxbq | Pmovsxwd | Pmovsxwq | Pmovsxdq => self.sse41(insn),
            _ => false,
        }
    }

    /// SSE4.1 lane moves: insertps, blends, extract/insert, movmsk, pmovzx/sx.
    fn sse41(&mut self, insn: &Instruction) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        match m {
            Insertps => {
                if !Self::is_x(insn, 0) || !Self::xm(insn, 1) || insn.op_count() != 3 {
                    return false;
                }
                let imm = insn.immediate(2) as u32;
                let d = Self::xi(insn, 0);
                self.ldq(V0, d);
                let sl = if Self::is_x(insn, 1) {
                    self.ldq(V1, Self::xi(insn, 1));
                    imm >> 6
                } else {
                    self.ldmem(insn, 4, V1);
                    0
                };
                self.ins(S, V0, (imm >> 4) & 3, V1, sl);
                if imm & 15 != 0 {
                    self.m.a.vzero(V3);
                    for i in 0..4 {
                        if imm & (1 << i) != 0 {
                            self.ins(S, V0, i, V3, 0);
                        }
                    }
                }
                self.stq(V0, d);
                true
            }
            Blendps | Blendpd | Pblendw => {
                if !Self::is_x(insn, 0) || !Self::xm(insn, 1) || insn.op_count() != 3 {
                    return false;
                }
                let imm = insn.immediate(2) as u32;
                let (sz, lanes) = match m {
                    Blendps => (S, 4),
                    Blendpd => (D, 2),
                    _ => (H, 8),
                };
                let d = Self::xi(insn, 0);
                if imm & ((1 << lanes) - 1) == 0 {
                    return true; // nothing taken from src (a memory source is still not touched)
                }
                self.ldq(V0, d);
                self.src(insn, 1, 16, V1);
                for i in 0..lanes {
                    if imm & (1 << i) != 0 {
                        self.ins(sz, V0, i, V1, i);
                    }
                }
                self.stq(V0, d);
                true
            }
            Extractps | Pextrd | Pextrq => {
                if !Self::is_x(insn, 1) || insn.op_count() != 3 {
                    return false;
                }
                let q = m == Pextrq;
                let bytes = if q { 8 } else { 4 };
                let lane = insn.immediate(2) as u32 & if q { 1 } else { 3 };
                let xs = Self::xi(insn, 1);
                let off = lane * bytes;
                if Self::gpr_op(insn, 0) {
                    let sz = insn.op0_register().size() as u32;
                    if sz != bytes && !(m == Extractps && sz == 8) {
                        return false;
                    }
                    self.x_to_gpr(if q { 3 } else { 2 }, hreg(insn.op0_register()), xs, off);
                    return true;
                }
                if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) {
                    self.ldx_lane(if q { 3 } else { 2 }, V0, xs, off);
                    self.stmem(insn, bytes, V0);
                    return true;
                }
                false
            }
            Pinsrd | Pinsrq => {
                if !Self::is_x(insn, 0) || insn.op_count() != 3 {
                    return false;
                }
                let q = m == Pinsrq;
                let bytes = if q { 8 } else { 4 };
                let lane = insn.immediate(2) as u32 & if q { 1 } else { 3 };
                let d = Self::xi(insn, 0);
                if Self::gpr_op(insn, 1) && insn.op1_register().size() as u32 == bytes {
                    self.gpr_to_x(if q { 3 } else { 2 }, hreg(insn.op1_register()), d, lane * bytes);
                    return true;
                }
                if insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) {
                    self.ldq(V0, d);
                    self.ldmem(insn, bytes, V1);
                    self.ins(if q { D } else { S }, V0, lane, V1, 0);
                    self.stq(V0, d);
                    return true;
                }
                false
            }
            Movmskps | Movmskpd => {
                if !Self::gpr_op(insn, 0) || !Self::is_x(insn, 1) {
                    return false;
                }
                let h = hreg(insn.op0_register());
                let xs = Self::xi(insn, 1);
                let (lanes, step, top) = if m == Movmskps { (4, 4, 0) } else { (2, 8, 4) };
                for i in 0..lanes {
                    self.x_to_gpr(2, TB, xs, i * step + top);
                    if i == 0 {
                        self.m.lsr(false, h, TB, 31);
                    } else {
                        self.m.lsr(false, TB, TB, 31);
                        self.m.rr_sh(ORR, false, h, h, TB, 0, i);
                    }
                }
                true
            }
            _ => {
                // pmovzx/pmovsx: (source element size, widening steps)
                let (sz, steps) = match m {
                    Pmovzxbw | Pmovsxbw => (B, 1),
                    Pmovzxbd | Pmovsxbd => (B, 2),
                    Pmovzxbq | Pmovsxbq => (B, 3),
                    Pmovzxwd | Pmovsxwd => (H, 1),
                    Pmovzxwq | Pmovsxwq => (H, 2),
                    _ => (S, 1),
                };
                let signed = matches!(m, Pmovsxbw | Pmovsxbd | Pmovsxbq | Pmovsxwd | Pmovsxwq | Pmovsxdq);
                let bytes = 8 >> (steps - 1);
                if !Self::is_x(insn, 0) {
                    return false;
                }
                if Self::is_x(insn, 1) {
                    self.ldq(V1, Self::xi(insn, 1));
                } else if insn.op1_kind() == OpKind::Memory && Self::mem_ok(insn) && bytes >= 4 {
                    self.ldmem(insn, bytes, V1);
                } else {
                    return false;
                }
                for k in 0..steps {
                    self.xtl(false, signed, sz + k, V1, V1);
                }
                self.stq(V1, Self::xi(insn, 0));
                true
            }
        }
    }

    /// x86 max/min: a > b ? a : b (max) / a < b ? a : b (min); the second operand on NaN or equality.
    fn minmax(&mut self, dbl: bool, max: bool, d: u32, a: u32, b: u32) {
        if max {
            self.m.a.fcmgt_v(dbl, V6, a, b);
        } else {
            self.m.a.fcmgt_v(dbl, V6, b, a);
        }
        self.m.a.vbsl(V6, a, b);
        self.m.a.vmov(d, V6);
    }

    /// cmpps predicate: all-ones lanes where true.
    fn fcmp_pred(&mut self, dbl: bool, pred: u32, d: u32, a: u32, b: u32) {
        let x = &mut self.m.a;
        match pred & 3 {
            0 => x.fcmeq_v(dbl, d, a, b),
            1 => x.fcmgt_v(dbl, d, b, a), // lt
            2 => x.fcmge_v(dbl, d, b, a), // le
            _ => {
                // unordered: !(a == a && b == b)
                x.fcmeq_v(dbl, V6, a, a);
                x.fcmeq_v(dbl, V7, b, b);
                x.vand(d, V6, V7);
                x.vnot(d, d);
            }
        }
        if pred & 4 != 0 {
            self.m.a.vnot(d, d); // neq / nlt / nle / ord
        }
    }

    /// cvtss2sd / cvtsd2ss: lane 0 of dst = converted lane 0 of src.
    fn cvt_widen(&mut self, insn: &Instruction) -> bool {
        if !Self::is_x(insn, 0) || !Self::xm(insn, 1) {
            return false;
        }
        let to_d = insn.mnemonic() == Mnemonic::Cvtss2sd;
        let d = Self::xi(insn, 0);
        let sbytes = if to_d { 4 } else { 8 };
        self.ldq(V0, d);
        if Self::is_x(insn, 1) {
            self.ldx(sbytes, V1, Self::xi(insn, 1));
        } else {
            self.ldmem(insn, sbytes, V1);
        }
        if to_d {
            self.m.a.fcvt_d_s(V2, V1);
            self.ins(D, V0, 0, V2, 0);
        } else {
            self.m.a.fcvt_s_d(V2, V1);
            self.ins(S, V0, 0, V2, 0);
        }
        self.stq(V0, d);
        true
    }

    // --- GPR instructions with flags beyond the ALU core ---

    /// shl/shr/sar reg, imm with live flags (count masked, nonzero).
    pub(super) fn shift_flags(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        let size = op_size(insn, 0);
        if size < 4 || !Self::gpr_op(insn, 0) || insn.op_count() != 2 || insn.op1_kind() != OpKind::Immediate8 {
            return false;
        }
        let m = insn.mnemonic();
        let sf = size == 8;
        let bits = size * 8;
        let n = (insn.immediate(1) as u32) & (if sf { 63 } else { 31 });
        if n == 0 {
            return false;
        }
        let a = hreg(insn.op0_register());
        // CF: last bit shifted out
        let cfbit = if matches!(m, Shl | Sal) { bits - n } else { n - 1 };
        self.m.ubfx(true, T7, a, cfbit, 1);
        if n == 1 && m == Shr {
            self.m.ubfx(true, T6, a, bits - 1, 1); // OF = original sign
        }
        match m {
            Shl | Sal => self.m.lsl(sf, a, a, n),
            Shr => self.m.lsr(sf, a, a, n),
            _ => self.m.asr(sf, a, a, n),
        }
        self.m.rr(ANDS, sf, ZR, a, a); // N, Z; C = V = 0
        if n == 1 && matches!(m, Shl | Sal) {
            self.m.ubfx(true, T6, a, bits - 1, 1);
            self.m.rr(EOR, false, T6, T6, T7); // OF = MSB(result) ^ CF
        }
        if n == 1 && m != Sar {
            self.e(0xBA00_0400 | (T6 << 5) | 1); // rmif x6, #0, #V
        }
        self.e(0x5200_0000 | (T7 << 5) | T7); // eor w7, w7, #1 (host C = !CF)
        self.m.rmif_c(T7);
        if live & FPF != 0 {
            self.m.mov(true, PFR, a);
        }
        true
    }

    /// rol/ror reg, imm / cl when CF and OF (the only flags they write) are dead.
    pub(super) fn rotate(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if live & (RflagsBits::CF | RflagsBits::OF) != 0 || size < 4 || !Self::gpr_op(insn, 0) || insn.op_count() != 2 {
            return false;
        }
        if insn.op1_kind() == OpKind::Register && insn.op1_register() == Register::CL {
            let sf = size == 8;
            let d = hreg(insn.op0_register());
            let mut c = hreg(Register::RCX);
            if insn.mnemonic() == Mnemonic::Rol {
                self.e(0x4B00_03E0 | (c << 16) | T7); // neg w7, wcl (rorv takes the count mod size)
                c = T7;
            }
            self.e(0x1AC0_2C00 | sfb(sf) | (c << 16) | (d << 5) | d); // rorv
            return true;
        }
        if insn.op1_kind() != OpKind::Immediate8 {
            return false;
        }
        let sf = size == 8;
        let bits = size * 8;
        let n = (insn.immediate(1) as u32) & (bits - 1);
        if n == 0 {
            return false;
        }
        let r = if insn.mnemonic() == Mnemonic::Rol { bits - n } else { n };
        let d = hreg(insn.op0_register());
        self.e(0x1380_0000 | sfb(sf) | ((sf as u32) << 22) | (d << 16) | (r << 10) | (d << 5) | d); // extr
        true
    }

    pub(super) fn bswap(&mut self, insn: &Instruction) -> bool {
        if !Self::gpr_op(insn, 0) {
            return false;
        }
        let d = hreg(insn.op0_register());
        match insn.op0_register().size() {
            8 => self.e(0xDAC0_0C00 | (d << 5) | d),
            4 => self.e(0x5AC0_0800 | (d << 5) | d),
            _ => return false,
        }
        true
    }

    /// bt reg, imm/reg: CF = selected bit; ZF unchanged, others undefined.
    pub(super) fn bt(&mut self, insn: &Instruction, live: u32) -> bool {
        let size = op_size(insn, 0);
        if size < 4 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let sf = size == 8;
        let a = hreg(insn.op0_register());
        match insn.op1_kind() {
            OpKind::Immediate8 => {
                if live == 0 {
                    return true;
                }
                let b = (insn.immediate(1) as u32) & (size * 8 - 1);
                self.m.ubfx(true, T7, a, b, 1);
            }
            OpKind::Register if Self::gpr_op(insn, 1) => {
                if live == 0 {
                    return true;
                }
                self.m.shiftv(1, sf, T7, a, hreg(insn.op1_register()));
                self.e(0x1200_0000 | (T7 << 5) | T7); // and w7, w7, #1
            }
            _ => return false,
        }
        self.e(0x5200_0000 | (T7 << 5) | T7);
        self.m.rmif_c(T7);
        true
    }

    /// imul r, r/m (, imm) with live flags: CF = OF = signed overflow.
    pub(super) fn imul_flags(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if size < 4 || insn.op_count() < 2 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let sf = size == 8;
        let a = match insn.op1_kind() {
            OpKind::Register if Self::gpr_op(insn, 1) => hreg(insn.op1_register()),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, T0, ad, Self::is_stack(insn));
                T0
            }
            _ => return false,
        };
        let b = if insn.op_count() == 3 {
            self.m.movi(T1, insn.immediate(2));
            T1
        } else {
            hreg(insn.op0_register())
        };
        if sf {
            self.m.madd(true, T2, a, b, ZR);
            self.e(0x9B40_7C00 | (b << 16) | (a << 5) | T3); // smulh x3
            self.m.rr_sh(SUBS, true, ZR, T3, T2, 2, 63); // hi == lo >> 63 (asr)?
        } else {
            self.e(0x9B20_7C00 | (b << 16) | (a << 5) | T2); // smull x2, wa, wb
            self.e(0xEB20_C000 | (T2 << 16) | (T2 << 5) | ZR); // cmp x2, w2, sxtw
        }
        self.m.cset(T7, Cond::Ne); // overflow
        self.e(0x5200_0000 | (T7 << 5) | T6); // w6 = !overflow
        self.m.lsl(false, T6, T6, 29);
        self.m.rr_sh(ORR, false, T6, T6, T7, 0, 28);
        self.m.msr_nzcv(T6);
        let d = hreg(insn.op0_register());
        self.m.mov(sf, d, T2);
        true
    }
}

impl<'a> Tr<'a> {
    /// Operand 1-style source (register or memory) of `size` 4/8 as a full host register.
    fn gsrc(&mut self, insn: &Instruction, i: u32, size: u32, tmp: u32) -> Option<u32> {
        match insn.op_kind(i) {
            OpKind::Register if Self::gpr_op(insn, i) && insn.op_register(i).size() as u32 == size => {
                Some(hreg(insn.op_register(i)))
            }
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, tmp, ad, Self::is_stack(insn));
                Some(tmp)
            }
            _ => None,
        }
    }
    /// cbz/cbnz (sf) to the interpreter slow path of the current instruction.
    fn slow_if(&mut self, nonzero: bool, sf: bool, r: u32) {
        let f = self.m.a.emit_fixup19(0x3400_0000 | sfb(sf) | ((nonzero as u32) << 24) | r);
        self.pending_slow.push(f);
    }

    /// div/idiv r/m32/64 when the dividend fits the divisor's width (rdx is the zero/sign
    /// extension of rax) and no #DE is possible; the interpreter handles everything else.
    /// Flags are undefined after div and left alone.
    pub(super) fn div(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if size < 4 || insn.op_count() != 1 {
            return false;
        }
        let sf = size == 8;
        let signed = insn.mnemonic() == Mnemonic::Idiv;
        let Some(s) = self.gsrc(insn, 0, size, T2) else { return false };
        let (rax, rdx) = (GREG[RAX], GREG[RDX]);
        if s == rdx || (s == rax && signed) {
            return false;
        }
        self.slow_if(false, sf, s); // divisor 0
        if signed {
            self.m.rr_sh(EOR, sf, T1, rdx, rax, 2, size * 8 - 1);
            self.slow_if(true, sf, T1); // rdx != sign(rax)
            self.e(0x1100_0400 | sfb(sf) | (s << 5) | T1); // add t1, s, #1
            self.slow_if(false, sf, T1); // divisor -1 (MIN / -1 overflows)
        } else {
            self.slow_if(true, sf, rdx);
        }
        let op = if signed { 0x1AC0_0C00 } else { 0x1AC0_0800 };
        self.e(op | sfb(sf) | (s << 16) | (rax << 5) | T0); // q = rax / s
        self.e(0x1B00_8000 | sfb(sf) | (s << 16) | (rax << 10) | (T0 << 5) | rdx); // rdx = rax - q * s
        self.m.mov(sf, rax, T0);
        true
    }

    /// crc32 r32/r64, r/m8/16/32/64 == arm64 crc32c{b,h,w,x}.
    pub(super) fn crc32(&mut self, insn: &Instruction) -> bool {
        if !Self::gpr_op(insn, 0) || insn.op_count() != 2 {
            return false;
        }
        let ssz = op_size(insn, 1);
        let v = match insn.op1_kind() {
            OpKind::Register if Self::gpr_op(insn, 1) => self.rd_reg(insn.op1_register(), T2),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(ssz, T2, ad, Self::is_stack(insn));
                T2
            }
            _ => return false,
        };
        let d = hreg(insn.op0_register());
        let lg = ssz.trailing_zeros();
        let sf = (lg == 3) as u32;
        self.e(0x1AC0_5000 | (sf << 31) | (v << 16) | (lg << 10) | (d << 5) | d);
        true
    }

    /// bsf/bsr r32/64, r/m: ZF = (src == 0), destination unchanged then.
    pub(super) fn bsf(&mut self, insn: &Instruction) -> bool {
        let size = op_size(insn, 0);
        if size < 4 || !Self::gpr_op(insn, 0) || insn.op_count() != 2 {
            return false;
        }
        let sf = size == 8;
        let Some(s) = self.gsrc(insn, 1, size, T2) else { return false };
        if insn.mnemonic() == Mnemonic::Bsf {
            self.e(0x5AC0_0000 | sfb(sf) | (s << 5) | T0); // rbit
            self.e(0x5AC0_1000 | sfb(sf) | (T0 << 5) | T0); // clz
        } else {
            self.e(0x5AC0_1000 | sfb(sf) | (s << 5) | T0); // clz
            self.e(EORI | sfb(sf) | bitmask_imm(size as u64 * 8 - 1, sf).unwrap() | (T0 << 5) | T0); // 63/31 - clz
        }
        self.m.rr(SUBS, sf, ZR, s, ZR); // Z = (src == 0)
        let d = hreg(insn.op0_register());
        self.m.csel(true, d, d, T0, Cond::Eq);
        true
    }

    /// shl/sal/shr/sar on any operand size, register or memory, count imm8 or cl.
    /// A count of 0 changes nothing (flags included); CF/OF follow x86 where defined.
    pub(super) fn shift_any(&mut self, insn: &Instruction, live: u32) -> bool {
        use Mnemonic::*;
        let m = insn.mnemonic();
        let size = op_size(insn, 0);
        let sf = size == 8;
        let bits = size * 8;
        let reg = Self::gpr_op(insn, 0);
        let mem = !reg && insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn);
        if !(reg || mem) || insn.op_count() != 2 {
            return false;
        }
        let cl = match insn.op1_kind() {
            OpKind::Immediate8 => false,
            OpKind::Register if insn.op1_register() == Register::CL => true,
            _ => return false,
        };
        let cmask = if sf { 63 } else { 31 };
        let n = (insn.immediate(1) as u32) & cmask;
        if !cl && n == 0 {
            return false;
        }
        let arith = m == Sar;
        let left = matches!(m, Shl | Sal);
        let stack = mem && Self::is_stack(insn);
        // count
        let mut skip = None;
        if cl {
            if reg && size == 4 {
                // a 32-bit destination is zero-extended even for a count of 0
                let h = hreg(insn.op0_register());
                self.m.mov(false, h, h);
            }
            self.e(ANDI | bitmask_imm(cmask as u64, false).unwrap() | (GREG[RCX] << 5) | T4); // and w4, ecx, #mask
            skip = Some(self.m.a.cbz_w_fixup(T4));
        }
        // value (32-bit view for sizes <= 4, sign-extended for sar on small sizes)
        let (v, addr) = if mem {
            let ad = self.ea(insn, true);
            if ad != TA {
                self.m.mov(true, TA, ad);
            }
            self.load_x(size.trailing_zeros(), T0, TA, arith && size < 4, stack);
            (T0, TA)
        } else {
            let r = insn.op0_register();
            let h = hreg(r);
            if size >= 4 {
                (h, ZR)
            } else {
                let lsb = if is_hi8(r) { 8 } else { 0 };
                if arith {
                    self.m.sbfx(false, T0, h, lsb, bits);
                } else {
                    self.m.ubfx(false, T0, h, lsb, bits);
                }
                (T0, ZR)
            }
        };
        let flags = live != 0;
        if flags {
            // CF = last bit shifted out
            if cl {
                if left {
                    self.m.a.mov_w_imm(T3, bits);
                    self.m.rr(SUB, false, T3, T3, T4);
                } else {
                    self.m.ri(SUBI, false, T3, T4, 1, false);
                }
                self.m.shiftv(1, sf, T7, v, T3);
                self.e(ANDI | bitmask_imm(1, true).unwrap() | sfb(true) | (T7 << 5) | T7);
            } else if left {
                if n <= bits {
                    self.m.ubfx(true, T7, v, bits - n, 1);
                } else {
                    self.m.a.movz(true, T7, 0, 0);
                }
            } else {
                self.m.ubfx(true, T7, v, (n - 1).min(if sf { 63 } else { 31 }), 1);
            }
            if m == Shr {
                self.m.ubfx(true, T6, v, bits - 1, 1); // OF (count 1) = original sign
            }
        }
        let rd = if reg && size >= 4 { v } else { T2 };
        let rsf = sf; // 32-bit ops for sizes <= 4
        if cl {
            self.m.shiftv(if left { 0 } else if arith { 2 } else { 1 }, rsf, rd, v, T4);
        } else if left {
            self.m.lsl(rsf, rd, v, n.min(if rsf { 63 } else { 31 }));
        } else if arith {
            self.m.asr(rsf, rd, v, n.min(if rsf { 63 } else { 31 }));
        } else {
            self.m.lsr(rsf, rd, v, n.min(if rsf { 63 } else { 31 }));
        }
        if flags {
            if size >= 4 {
                self.m.rr(ANDS, sf, ZR, rd, rd);
            } else {
                self.m.lsl(false, T5, rd, 32 - bits);
                self.m.rr(ANDS, false, ZR, T5, T5);
            }
            if left {
                self.m.ubfx(true, T6, rd, bits - 1, 1);
                self.m.rr(EOR, false, T6, T6, T7);
            }
            if !arith {
                self.e(0xBA00_0400 | (T6 << 5) | 1); // rmif x6, #0, #V
            }
            self.e(0x5200_0000 | (T7 << 5) | T7);
            self.m.rmif_c(T7);
            if live & FPF != 0 {
                self.m.mov(true, PFR, rd);
            }
        }
        if mem {
            self.store(size, rd, addr, stack);
        } else if size < 4 {
            self.wr_reg(insn.op0_register(), rd);
        } else if size == 4 && rd != hreg(insn.op0_register()) {
            self.wr_reg(insn.op0_register(), rd);
        }
        if let Some(f) = skip {
            self.m.a.bind(f);
        }
        true
    }

    /// adc/sbb on 8/16-bit operands (registers or memory).
    pub(super) fn adc_small(&mut self, insn: &Instruction, live: u32) -> bool {
        let m = insn.mnemonic();
        let size = op_size(insn, 0);
        let bits = size * 8;
        let reg = Self::gpr_op(insn, 0);
        let mem = !reg && insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn);
        if !(reg || mem) || insn.has_lock_prefix() || size >= 4 {
            return false;
        }
        let stack = mem && Self::is_stack(insn);
        let (a, addr) = if mem {
            let ad = self.ea(insn, true);
            if ad != TA {
                self.m.mov(true, TA, ad);
            }
            self.load(size, T0, TA, stack);
            (T0, TA)
        } else {
            (self.rd_reg(insn.op0_register(), T0), ZR)
        };
        let b = match insn.op1_kind() {
            OpKind::Register if Self::gpr_op(insn, 1) => self.rd_reg(insn.op1_register(), T1),
            OpKind::Memory if !mem && Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(size, T1, ad, Self::is_stack(insn));
                T1
            }
            _ if Self::imm_op(insn, 1) => {
                self.m.a.mov_w_imm(T1, (insn.immediate(1) as u32) & ((1 << bits) - 1));
                T1
            }
            _ => return false,
        };
        self.m.cset(T7, Cond::Lo); // CF
        let is_adc = m == Mnemonic::Adc;
        self.m.rr(if is_adc { ADD } else { SUB }, false, T2, a, b);
        self.m.rr(if is_adc { ADD } else { SUB }, false, T2, T2, T7);
        if live != 0 {
            // new CF: carry out of / borrow into the operand size
            if is_adc {
                self.m.ubfx(false, T6, T2, bits, 1);
            } else {
                self.m.ubfx(false, T6, T2, 31, 1);
            }
            // OF: add: (a^r)&(b^r), sub: (a^b)&(a^r) at the sign bit
            if is_adc {
                self.m.rr(EOR, false, T3, a, T2);
                self.m.rr(EOR, false, T4, b, T2);
            } else {
                self.m.rr(EOR, false, T3, a, b);
                self.m.rr(EOR, false, T4, a, T2);
            }
            self.m.rr(AND, false, T3, T3, T4);
            self.m.ubfx(false, T5, T3, bits - 1, 1);
            self.m.lsl(false, T4, T2, 32 - bits);
            self.m.rr(ANDS, false, ZR, T4, T4);
            self.e(0xBA00_0400 | (T5 << 5) | 1); // V
            self.e(0x5200_0000 | (T6 << 5) | T6);
            self.m.rmif_c(T6);
            if live & FPF != 0 {
                self.m.mov(true, PFR, T2);
            }
        }
        if mem {
            self.store(size, T2, addr, stack);
        } else {
            self.wr_reg(insn.op0_register(), T2);
        }
        true
    }

    /// cmovcc r16, r/m16
    pub(super) fn cmov16(&mut self, insn: &Instruction) -> bool {
        let Some(c) = cond_of(insn.mnemonic()) else { return false };
        if op_size(insn, 0) != 2 || !Self::gpr_op(insn, 0) {
            return false;
        }
        let s = match insn.op1_kind() {
            OpKind::Register if Self::gpr_op(insn, 1) => hreg(insn.op1_register()),
            OpKind::Memory if Self::mem_ok(insn) => {
                let ad = self.ea(insn, true);
                self.load(2, T0, ad, Self::is_stack(insn));
                T0
            }
            _ => return false,
        };
        let d = hreg(insn.op0_register());
        self.m.csel(false, T1, s, d, c);
        self.m.bfi(d, T1, 0, 16);
        true
    }

    /// setp / setnp
    pub(super) fn setp(&mut self, insn: &Instruction) -> bool {
        let p = insn.mnemonic() == Mnemonic::Setp;
        self.m.parity_odd(T0);
        if p {
            self.e(0x5200_0000); // eor w0, w0, #1
        }
        self.e(0x1200_0000); // and w0, w0, #1
        if Self::gpr_op(insn, 0) {
            self.wr_reg(insn.op0_register(), T0);
            return true;
        }
        if insn.op0_kind() == OpKind::Memory && Self::mem_ok(insn) {
            let ad = self.ea(insn, true);
            self.store(1, T0, ad, Self::is_stack(insn));
            return true;
        }
        false
    }
}
