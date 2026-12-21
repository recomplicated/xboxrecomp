//! SSE: lifter.py's Lifter._lift_sse, with its nested helpers as private
//! functions (the Python closures capture `m`, which is passed explicitly).

use crate::fmt::*;
use crate::insn::{Insn, Operand};
use crate::lifter::{sse_cmp_named, Lifter};

/// _is_xmm.
fn is_xmm(op: &Operand) -> bool {
    op.is_reg() && op.reg_name().starts_with("xmm")
}

/// _is_mmx.
fn is_mmx(op: &Operand) -> bool {
    op.is_reg() && op.reg_name().starts_with("mm") && !op.reg_name().starts_with("xmm")
}

/// _sse_read: lane 0 of an xmm register, or a scalar memory/immediate read.
fn sse_read(m: &str, op: &Operand) -> String {
    if is_xmm(op) {
        let lane = if (m.ends_with("sd") && m != "cvtss2sd")
            || matches!(m, "cvtsd2si" | "cvttsd2si" | "cvtsd2ss")
        {
            "d"
        } else {
            "f"
        };
        format!("{}.{}[0]", op.reg_name(), lane)
    } else if op.is_reg() {
        op.reg_name().to_string()
    } else if op.is_mem() {
        if op.mem_size == 8 {
            format!("MEMD({})", fmt_mem(op))
        } else {
            format!("MEMF({})", fmt_mem(op))
        }
    } else if op.is_imm() {
        fmt_imm(op.imm.unwrap_or(0))
    } else {
        "/* sse_read? */".to_string()
    }
}

/// _sse_write.
fn sse_write(m: &str, op: &Operand, val: &str) -> String {
    if is_xmm(op) {
        let lane = if m.ends_with("sd") { "d" } else { "f" };
        format!("{}.{}[0] = {};", op.reg_name(), lane, val)
    } else if op.is_reg() {
        format!("{} = {};", op.reg_name(), val)
    } else if op.is_mem() {
        if op.mem_size == 8 {
            format!("MEMD({}) = {};", fmt_mem(op), val)
        } else {
            format!("MEMF({}) = {};", fmt_mem(op), val)
        }
    } else {
        "/* sse_write? */;".to_string()
    }
}

/// _packed_read: None when the operand is neither xmm nor memory.
fn packed_read(op: &Operand) -> Option<String> {
    if is_xmm(op) {
        return Some(op.reg_name().to_string());
    }
    if op.is_mem() {
        return Some(format!("XMM_MEM({})", fmt_mem(op)));
    }
    None
}

/// _packed_write.
fn packed_write(op: &Operand, val: &str) -> Option<String> {
    if is_xmm(op) {
        return Some(format!("{} = {};", op.reg_name(), val));
    }
    if op.is_mem() {
        return Some(format!("XMM_STORE({}, {});", fmt_mem(op), val));
    }
    None
}

/// _packed_binary: dst = helper(dst, src); None for "not this form".
fn packed_binary(m: &str, ops: &[Operand], helper: &str) -> Option<Vec<String>> {
    if ops.len() < 2 {
        return None;
    }
    let a = packed_read(&ops[0])?;
    let b = packed_read(&ops[1])?;
    let written = packed_write(&ops[0], &format!("{}({}, {})", helper, a, b))?;
    Some(vec![format!("{} /* {} */", written, m)])
}

impl Lifter {
    /// _lift_sse. m is the mnemonic after lift_instruction's rewrites
    /// (movntps/movntpd/movntdq arrive as "movaps").
    pub(crate) fn lift_sse(&mut self, insn: &Insn, m: &str, ops: &[Operand]) -> Option<Vec<String>> {
        Some(self.lift_sse_inner(insn, m, ops))
    }

    fn lift_sse_inner(&mut self, insn: &Insn, m: &str, ops: &[Operand]) -> Vec<String> {
        let nops = ops.len();
        if nops < 1 {
            return self.unimplemented(insn, m, "");
        }
        let sr = |op: &Operand| sse_read(m, op);

        // Moves.
        if matches!(m, "movaps" | "movups" | "movapd" | "movupd") {
            if nops >= 2 {
                if let Some(src) = packed_read(&ops[1]) {
                    if let Some(w) = packed_write(&ops[0], &src) {
                        return vec![format!("{} /* {} */", w, m)];
                    }
                }
            }
            return self.unimplemented(insn, m, "");
        }

        if m == "movq" && nops >= 2 && (is_xmm(&ops[0]) || is_xmm(&ops[1])) {
            if is_xmm(&ops[0]) && ops[1].is_mem() {
                let d = ops[0].reg_name();
                return vec![format!(
                    "XMM_LOAD_LOW({}, {}); {}.u[2] = {}.u[3] = 0; /* movq */",
                    d, fmt_mem(&ops[1]), d, d
                )];
            }
            if ops[0].is_mem() && is_xmm(&ops[1]) {
                return vec![format!("XMM_STORE_LOW({}, {}); /* movq */", fmt_mem(&ops[0]), ops[1].reg_name())];
            }
            if is_xmm(&ops[0]) && is_xmm(&ops[1]) {
                let (d, s) = (ops[0].reg_name(), ops[1].reg_name());
                return vec![format!(
                    "{d}.u[0] = {s}.u[0]; {d}.u[1] = {s}.u[1]; {d}.u[2] = {d}.u[3] = 0; /* movq */"
                )];
            }
            return self.unimplemented(insn, m, "");
        }

        if m == "movlps" || m == "movhps" {
            let half = if m == "movlps" { "LOW" } else { "HIGH" };
            if nops >= 2 {
                if is_xmm(&ops[0]) && ops[1].is_mem() {
                    return vec![format!("XMM_LOAD_{}({}, {}); /* {} */", half, ops[0].reg_name(), fmt_mem(&ops[1]), m)];
                }
                if ops[0].is_mem() && is_xmm(&ops[1]) {
                    return vec![format!("XMM_STORE_{}({}, {}); /* {} */", half, fmt_mem(&ops[0]), ops[1].reg_name(), m)];
                }
            }
            return self.unimplemented(insn, m, "");
        }

        if m == "movlhps" || m == "movhlps" {
            let helper = if m == "movlhps" { "XMM_MOVE_LOW_TO_HIGH" } else { "XMM_MOVE_HIGH_TO_LOW" };
            if let Some(l) = packed_binary(m, ops, helper) {
                return l;
            }
            return self.unimplemented(insn, m, "");
        }

        if m == "movss" || m == "movsd" {
            if nops >= 2 {
                let scalar = if m == "movss" { "XMM_SCALAR" } else { "XMM_SCALAR_DOUBLE" };
                if is_xmm(&ops[0]) && ops[1].is_mem() {
                    return vec![format!("{} = {}({}); /* {} */", ops[0].reg_name(), scalar, sr(&ops[1]), m)];
                }
                let src = sr(&ops[1]);
                return vec![format!("{} /* {} */", sse_write(m, &ops[0], &src), m)];
            }
            return self.unimplemented(insn, m, "");
        }

        if m == "movd" {
            if nops >= 2 {
                if is_xmm(&ops[0]) {
                    let src = if is_xmm(&ops[1]) {
                        format!("{}.u[0]", ops[1].reg_name())
                    } else if is_mmx(&ops[1]) {
                        format!("(uint32_t){}", ops[1].reg_name())
                    } else {
                        fmt_operand_read(&ops[1])
                    };
                    return vec![format!("{} = XMM_SCALAR_BITS({}); /* movd to xmm */", ops[0].reg_name(), src)];
                }
                if is_xmm(&ops[1]) {
                    return vec![format!(
                        "{} /* movd */",
                        fmt_operand_write(&ops[0], &format!("{}.u[0]", ops[1].reg_name()))
                    )];
                }
                let src = fmt_operand_read(&ops[1]);
                return vec![format!("{} /* movd */", fmt_operand_write(&ops[0], &src))];
            }
            return self.unimplemented(insn, m, "");
        }

        // Scalar arithmetic (falls through to the end when nops < 2).
        if nops >= 2 {
            let binop = match m {
                "addss" | "addsd" => Some("+"),
                "subss" | "subsd" => Some("-"),
                "mulss" | "mulsd" => Some("*"),
                "divss" | "divsd" => Some("/"),
                _ => None,
            };
            if let Some(op) = binop {
                let v = format!("{} {} {}", sr(&ops[0]), op, sr(&ops[1]));
                return vec![format!("{} /* {} */", sse_write(m, &ops[0], &v), m)];
            }
            if m == "sqrtss" || m == "sqrtsd" {
                let f = if m == "sqrtsd" { "sqrt" } else { "sqrtf" };
                let v = format!("{}({})", f, sr(&ops[1]));
                return vec![format!("{} /* {} */", sse_write(m, &ops[0], &v), m)];
            }
            if m == "minss" || m == "minsd" || m == "maxss" || m == "maxsd" {
                let cmp = if m.starts_with("min") { "<" } else { ">" };
                let (a, b) = (sr(&ops[0]), sr(&ops[1]));
                let v = format!("({a} {cmp} {b} ? {a} : {b})");
                return vec![format!("{} /* {} */", sse_write(m, &ops[0], &v), m)];
            }
        }

        // Packed arithmetic.
        let packed_helper = match m {
            "addps" => Some("XMM_ADD"),
            "subps" => Some("XMM_SUB"),
            "mulps" => Some("XMM_MUL"),
            "divps" => Some("XMM_DIV"),
            _ => None,
        };
        if let Some(h) = packed_helper {
            if let Some(l) = packed_binary(m, ops, h) {
                return l;
            }
            return self.unimplemented(insn, m, "");
        }

        // Conversions.
        if m == "cvtsi2ss" && nops >= 2 {
            let src = fmt_operand_read(&ops[1]);
            return vec![format!("{} /* cvtsi2ss */", sse_write(m, &ops[0], &format!("(float)(int32_t){}", src)))];
        }
        if (m == "cvtss2si" || m == "cvttss2si") && nops >= 2 {
            let trunc = if m == "cvttss2si" { 1 } else { 0 };
            return vec![format!(
                "{} /* {} */",
                fmt_operand_write(
                    &ops[0],
                    &format!("(uint32_t)recomp_cvt_si32((double){}, g_mxcsr, {})", sr(&ops[1]), trunc)
                ),
                m
            )];
        }
        if m == "cvtsi2sd" && nops >= 2 {
            let src = fmt_operand_read(&ops[1]);
            return vec![format!("{} /* cvtsi2sd */", sse_write(m, &ops[0], &format!("(double)(int32_t){}", src)))];
        }
        if (m == "cvtsd2si" || m == "cvttsd2si") && nops >= 2 {
            let trunc = if m == "cvttsd2si" { 1 } else { 0 };
            let src = if is_xmm(&ops[1]) { format!("{}.d[0]", ops[1].reg_name()) } else { sr(&ops[1]) };
            return vec![format!(
                "{} /* {} */",
                fmt_operand_write(&ops[0], &format!("(uint32_t)recomp_cvt_si32({}, g_mxcsr, {})", src, trunc)),
                m
            )];
        }
        if (m == "cvtps2dq" || m == "cvttps2dq") && nops >= 2 {
            // Python formats a None source as "None" and raises on a None write; unreachable in the corpus.
            let src = packed_read(&ops[1]).unwrap_or_else(|| "None".to_string());
            let w = packed_write(&ops[0], &format!("XMM_CVT_PS2DQ({}, {})", src, (m == "cvttps2dq") as i32));
            if let Some(w) = w {
                return vec![format!("{} /* {} */", w, m)];
            }
            return self.unimplemented(insn, m, "");
        }
        if m == "cvtss2sd" && nops >= 2 {
            return vec![format!("{} /* cvtss2sd */", sse_write(m, &ops[0], &format!("(double){}", sr(&ops[1]))))];
        }
        if m == "cvtsd2ss" && nops >= 2 {
            return vec![format!("{} /* cvtsd2ss */", sse_write(m, &ops[0], &format!("(float){}", sr(&ops[1]))))];
        }

        // Scalar compare to _fca/_fcb.
        if matches!(m, "comiss" | "comisd" | "ucomiss" | "ucomisd") && nops >= 2 {
            let cr = |op: &Operand| {
                if m.ends_with("sd") && is_xmm(op) {
                    format!("{}.d[0]", op.reg_name())
                } else {
                    sr(op)
                }
            };
            return vec![format!("_fca = {}; _fcb = {}; /* {} */", cr(&ops[0]), cr(&ops[1]), m)];
        }

        // Bitwise.
        if m == "xorps" || m == "xorpd" {
            if nops >= 2 && is_xmm(&ops[0]) && is_xmm(&ops[1]) && ops[0].reg == ops[1].reg {
                return vec![format!("{} = XMM_ZERO(); /* {} self = zero */", ops[0].reg_name(), m)];
            }
            if let Some(l) = packed_binary(m, ops, "XMM_XOR") {
                return l;
            }
            return self.unimplemented(insn, m, "");
        }
        let bit_helper = match m {
            "andps" => Some("XMM_AND"),
            "orps" => Some("XMM_OR"),
            "andnps" => Some("XMM_ANDN"),
            "minps" => Some("XMM_MIN"),
            "maxps" => Some("XMM_MAX"),
            "sqrtps" => Some("XMM_SQRT"),
            "rsqrtps" => Some("XMM_RSQRT"),
            "rcpps" => Some("XMM_RCP"),
            _ => None,
        };

        // Reciprocal / rsqrt scalar sit before the packed sqrt family in Python.
        if m == "rsqrtss" && nops >= 2 {
            return vec![format!("{} /* rsqrtss */", sse_write(m, &ops[0], &format!("recomp_rsqrtss({})", sr(&ops[1]))))];
        }
        if m == "rcpss" && nops >= 2 {
            return vec![format!("{} /* rcpss */", sse_write(m, &ops[0], &format!("recomp_rcpss({})", sr(&ops[1]))))];
        }
        if let Some(h) = bit_helper {
            if let Some(l) = packed_binary(m, ops, h) {
                return l;
            }
            return self.unimplemented(insn, m, "");
        }

        // Compare predicates.
        let named = sse_cmp_named(m);
        if named.is_some() || m == "cmpps" || m == "cmpss" {
            let (pred, width): (i64, String) = if let Some((p, w)) = named {
                (p as i64, w.to_string())
            } else {
                if nops < 3 || !ops[2].is_imm() {
                    return self.unimplemented(insn, m, "");
                }
                (ops[2].imm.unwrap_or(0) & 7, m[m.len() - 2..].to_string())
            };
            if nops < 2 || !is_xmm(&ops[0]) {
                return self.unimplemented(insn, m, "");
            }
            if width == "ps" {
                let Some(b) = packed_read(&ops[1]) else {
                    return self.unimplemented(insn, m, "");
                };
                let w = packed_write(&ops[0], &format!("XMM_CMP_PRED({}, {}, {})", ops[0].reg_name(), b, pred));
                return vec![format!("{} /* {} */", w.unwrap_or_default(), m)];
            }
            let d = ops[0].reg_name();
            return vec![format!(
                "{d}.u[0] = recomp_cmp_pred({d}.f[0], {}, {}) ? 0xFFFFFFFFu : 0u; /* {} */",
                sr(&ops[1]),
                pred,
                m
            )];
        }

        if m == "movmskps" {
            if nops >= 2 {
                if let Some(src) = packed_read(&ops[1]) {
                    return vec![format!("{} /* {} */", fmt_operand_write(&ops[0], &format!("XMM_MOVEMASK({})", src)), m)];
                }
            }
            return self.unimplemented(insn, m, "");
        }

        // Integer SIMD on xmm.
        let int_helper = match m {
            "pand" => Some("XMM_AND"),
            "pandn" => Some("XMM_ANDN"),
            "por" => Some("XMM_OR"),
            "pxor" => Some("XMM_XOR"),
            "pcmpgtd" => Some("XMM_PCMPGTD"),
            _ => None,
        };
        if let Some(h) = int_helper {
            if nops >= 2 && is_xmm(&ops[0]) {
                if let Some(l) = packed_binary(m, ops, h) {
                    return l;
                }
            }
            return self.unimplemented(insn, m, "");
        }

        // Shuffle/unpack.
        if m == "shufps" {
            if nops >= 3 && ops[2].is_imm() {
                if let (Some(a), Some(b)) = (packed_read(&ops[0]), packed_read(&ops[1])) {
                    let v = format!("XMM_SHUFFLE({}, {}, {})", a, b, fmt_imm(ops[2].imm.unwrap_or(0)));
                    if let Some(w) = packed_write(&ops[0], &v) {
                        return vec![format!("{} /* {} */", w, m)];
                    }
                }
            }
            return self.unimplemented(insn, m, "");
        }
        if m == "unpcklps" || m == "unpckhps" {
            let h = if m == "unpcklps" { "XMM_UNPACK_LOW" } else { "XMM_UNPACK_HIGH" };
            if let Some(l) = packed_binary(m, ops, h) {
                return l;
            }
            return self.unimplemented(insn, m, "");
        }

        self.unimplemented(insn, m, "")
    }
}
