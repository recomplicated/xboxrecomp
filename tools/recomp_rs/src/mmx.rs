//! MMX: lifter.py's _lift_mmx (with the _MMX_BINARY and _MMX_SHIFT tables).

use crate::fmt::{fmt_mem, fmt_reg, legacy_prefixes};
use crate::insn::{Insn, Operand};
use crate::lifter::Lifter;

/// _MMX_BINARY: mnemonic -> C macro.
fn mmx_binary(m: &str) -> Option<&'static str> {
    Some(match m {
        "paddb" => "MMX_PADDB", "paddw" => "MMX_PADDW", "paddd" => "MMX_PADDD",
        "psubb" => "MMX_PSUBB", "psubw" => "MMX_PSUBW", "psubd" => "MMX_PSUBD",
        "paddsb" => "MMX_PADDSB", "paddsw" => "MMX_PADDSW",
        "psubsb" => "MMX_PSUBSB", "psubsw" => "MMX_PSUBSW",
        "paddusb" => "MMX_PADDUSB", "psubusb" => "MMX_PSUBUSB",
        "paddusw" => "MMX_PADDUSW", "psubusw" => "MMX_PSUBUSW",
        "pmullw" => "MMX_PMULLW", "pmulhw" => "MMX_PMULHW",
        "pmaddwd" => "MMX_PMADDWD",
        "pavgb" => "MMX_PAVGB", "pavgw" => "MMX_PAVGW",
        "pminsw" => "MMX_PMINSW", "pmaxsw" => "MMX_PMAXSW",
        "pminub" => "MMX_PMINUB", "pmaxub" => "MMX_PMAXUB",
        "pmulhuw" => "MMX_PMULHUW",
        "pcmpeqb" => "MMX_PCMPEQB", "pcmpeqw" => "MMX_PCMPEQW",
        "pcmpeqd" => "MMX_PCMPEQD",
        "pcmpgtb" => "MMX_PCMPGTB", "pcmpgtw" => "MMX_PCMPGTW",
        "pcmpgtd" => "MMX_PCMPGTD",
        "punpcklbw" => "MMX_PUNPCKLBW", "punpckhbw" => "MMX_PUNPCKHBW",
        "punpcklwd" => "MMX_PUNPCKLWD", "punpckhwd" => "MMX_PUNPCKHWD",
        "punpckldq" => "MMX_PUNPCKLDQ", "punpckhdq" => "MMX_PUNPCKHDQ",
        "packsswb" => "MMX_PACKSSWB", "packuswb" => "MMX_PACKUSWB",
        "packssdw" => "MMX_PACKSSDW",
        "psadbw" => "MMX_PSADBW",
        "pand" => "MMX_PAND", "pandn" => "MMX_PANDN",
        "por" => "MMX_POR", "pxor" => "MMX_PXOR",
        _ => return None,
    })
}

/// _MMX_SHIFT: mnemonic -> C macro.
fn mmx_shift(m: &str) -> Option<&'static str> {
    Some(match m {
        "psllw" => "MMX_PSLLW", "psrlw" => "MMX_PSRLW", "psraw" => "MMX_PSRAW",
        "pslld" => "MMX_PSLLD", "psrld" => "MMX_PSRLD", "psrad" => "MMX_PSRAD",
        "psllq" => "MMX_PSLLQ", "psrlq" => "MMX_PSRLQ",
        _ => return None,
    })
}

/// _lift_mmx's inner is_mm.
fn is_mm(op: &Operand) -> bool {
    op.is_reg() && !op.reg_name().is_empty() && op.reg_name().starts_with("mm")
}

/// _lift_mmx's inner src.
fn src(op: &Operand) -> Option<String> {
    if is_mm(op) {
        return Some(op.reg_name().to_string());
    }
    if op.is_mem() {
        return Some(format!("MMX_MEM({})", fmt_mem(op)));
    }
    if op.is_reg() {
        return Some(format!("MMX_FROM32({})", op.reg_name()));
    }
    None
}

/// `op.imm & 0xFF`.
fn imm8(op: &Operand) -> i64 {
    op.imm.unwrap_or(0) & 0xFF
}

impl Lifter {
    /// _lift_mmx.
    pub(crate) fn lift_mmx(&mut self, insn: &Insn, m: &str, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.is_empty() {
            return Some(vec![format!("/* {m}: no operands */")]);
        }
        if m == "emms" || m == "femms" {
            return Some(vec![format!("(void)0; /* {m}: mm/x87 aliasing is not modelled */")]);
        }
        let dst = &ops[0];

        if let (Some(mac), true) = (mmx_binary(m), ops.len() >= 2) {
            let (a, b) = (src(dst), src(&ops[1]));
            let (Some(a), Some(b)) = (a, b) else {
                return Some(self.unimplemented(insn, m, ""));
            };
            if is_mm(dst) {
                return Some(vec![format!("{} = {mac}({a}, {b}); /* {m} */", dst.reg_name())]);
            }
            return Some(self.unimplemented(insn, m, " (dst not mm)"));
        }

        if let (Some(mac), true) = (mmx_shift(m), ops.len() >= 2 && is_mm(dst)) {
            let count = &ops[1];
            let cnt = if count.is_imm() {
                format!("{}u", imm8(count))
            } else if is_mm(count) {
                format!("{}.q", count.reg_name())
            } else if count.is_mem() {
                format!("MMX_MEM({}).q", fmt_mem(count))
            } else {
                return Some(self.unimplemented(insn, m, ""));
            };
            let d = dst.reg_name();
            return Some(vec![format!("{d} = {mac}({d}, {cnt}); /* {m} */")]);
        }

        // cvtpi2ps: xmm destination, mm or m64 source.
        if m == "cvtpi2ps" && ops.len() >= 2 && dst.is_reg() && dst.reg_name().starts_with("xmm") {
            let s_op = &ops[1];
            let a = if s_op.is_reg() && s_op.reg_name().starts_with("mm") {
                s_op.reg_name().to_string()
            } else if s_op.is_mem() {
                format!("MMX_MEM({})", fmt_mem(s_op))
            } else {
                return Some(self.unimplemented(insn, m, ""));
            };
            let d = dst.reg_name();
            return Some(vec![format!("{d} = XMM_FROM_PI({d}, {a}); /* cvtpi2ps */")]);
        }

        // cvtps2pi / cvttps2pi.
        if (m == "cvtps2pi" || m == "cvttps2pi") && ops.len() >= 2 && is_mm(dst) {
            let trunc = if m == "cvttps2pi" { "1" } else { "0" };
            let s_op = &ops[1];
            let (lo, hi) = if s_op.is_reg() && s_op.reg_name().starts_with("xmm") {
                (format!("{}.f[0]", s_op.reg_name()), format!("{}.f[1]", s_op.reg_name()))
            } else if s_op.is_mem() {
                let addr = fmt_mem(s_op);
                (format!("MEMF({addr})"), format!("MEMF(({addr}) + 4)"))
            } else {
                return Some(self.unimplemented(insn, m, ""));
            };
            return Some(vec![format!(
                "{} = MMX_FROM_PS({lo}, {hi}, {trunc}); /* {m} */",
                dst.reg_name()
            )]);
        }

        if m == "pshufw" && ops.len() >= 3 && is_mm(dst) {
            let Some(a) = src(&ops[1]) else {
                return Some(self.unimplemented(insn, m, ""));
            };
            return Some(vec![format!(
                "{} = MMX_PSHUFW({a}, {}u); /* pshufw */",
                dst.reg_name(),
                imm8(&ops[2])
            )]);
        }

        if m == "pinsrw" && ops.len() >= 3 && is_mm(dst) {
            let v = if ops[1].is_reg() {
                ops[1].reg_name().to_string()
            } else if ops[1].is_mem() {
                format!("MEM16({})", fmt_mem(&ops[1]))
            } else {
                return Some(self.unimplemented(insn, m, ""));
            };
            let d = dst.reg_name();
            return Some(vec![format!(
                "{d} = MMX_PINSRW({d}, {v}, {}u); /* pinsrw */",
                imm8(&ops[2])
            )]);
        }

        if m == "pextrw" && ops.len() >= 3 && is_mm(&ops[1]) {
            return Some(vec![format!(
                "{} = MMX_PEXTRW({}, {}u); /* pextrw */",
                dst.reg_name(),
                ops[1].reg_name(),
                imm8(&ops[2])
            )]);
        }

        if m == "pmovmskb" && ops.len() >= 2 && is_mm(&ops[1]) {
            return Some(vec![format!(
                "{} = MMX_PMOVMSKB({}); /* pmovmskb */",
                dst.reg_name(),
                ops[1].reg_name()
            )]);
        }

        // maskmovq: implicit DS:[EDI] store.
        if m == "maskmovq" && ops.len() >= 2 && is_mm(dst) && is_mm(&ops[1]) {
            let prefixes = legacy_prefixes(&insn.bytes_hex);
            if prefixes.contains(&0x67) {
                return Some(self.unimplemented(insn, m, " (16-bit address)"));
            }
            if prefixes.contains(&0x65) {
                return Some(self.unimplemented(insn, m, " (gs override)"));
            }
            let mut addr = fmt_reg("edi");
            if prefixes.contains(&0x64) {
                addr = format!("XBOX_FS_BASE + {addr}");
            }
            return Some(vec![format!(
                "MMX_MASKMOVQ({addr}, {}, {}); /* maskmovq */",
                dst.reg_name(),
                ops[1].reg_name()
            )]);
        }

        // movq / movd between mm, memory and GPRs.
        if (m == "movq" || m == "movd") && ops.len() >= 2 {
            let wide = m == "movq";
            let s = &ops[1];
            if is_mm(dst) {
                if is_mm(s) {
                    return Some(vec![format!("{} = {}; /* {m} */", dst.reg_name(), s.reg_name())]);
                }
                if s.is_mem() {
                    return Some(vec![if wide {
                        format!("{} = MMX_MEM({}); /* movq */", dst.reg_name(), fmt_mem(s))
                    } else {
                        format!("{} = MMX_FROM32(MEM32({})); /* movd */", dst.reg_name(), fmt_mem(s))
                    }]);
                }
                if s.is_reg() {
                    return Some(vec![format!("{} = MMX_FROM32({}); /* movd */", dst.reg_name(), s.reg_name())]);
                }
            }
            if is_mm(s) {
                if dst.is_mem() {
                    return Some(vec![if wide {
                        format!("MMX_STORE({}, {}); /* movq */", fmt_mem(dst), s.reg_name())
                    } else {
                        format!("MEM32({}) = {}.ud[0]; /* movd */", fmt_mem(dst), s.reg_name())
                    }]);
                }
                if dst.is_reg() {
                    return Some(vec![format!("{} = {}.ud[0]; /* movd */", dst.reg_name(), s.reg_name())]);
                }
            }
            return Some(self.unimplemented(insn, m, ""));
        }

        // movntq: non-temporal store.
        if m == "movntq" && ops.len() >= 2 && dst.is_mem() && is_mm(&ops[1]) {
            return Some(vec![format!("MMX_STORE({}, {}); /* movntq */", fmt_mem(dst), ops[1].reg_name())]);
        }

        Some(self.unimplemented(insn, m, ""))
    }
}
