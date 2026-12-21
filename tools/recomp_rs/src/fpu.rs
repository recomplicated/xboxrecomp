//! x87: lifter.py's _lift_fpu (with _st_index, _st_expr, _fcom_rhs and _fcmov_statement).

use crate::fmt::{
    fmt_mem, fmt_operand_read, fmt_set_reg, smem_accessor,
};
use crate::insn::{Insn, Operand};
use crate::lifter::Lifter;

/// _st_index: the register number in a name like "st(2)" or "st2"; 0 when there is none.
pub(crate) fn st_index(reg: &str) -> i64 {
    // re.search(r"st\(?(\d+)\)?"): leftmost "st", optional "(", then digits.
    let b = reg.as_bytes();
    let mut i = 0;
    while i + 1 < b.len() {
        if b[i] == b's' && b[i + 1] == b't' {
            let mut j = i + 2;
            if j < b.len() && b[j] == b'(' {
                j += 1;
            }
            let start = j;
            while j < b.len() && b[j].is_ascii_digit() {
                j += 1;
            }
            if j > start {
                return reg[start..j].parse().unwrap_or(0);
            }
            // "(" is optional: retry without it (digits must follow "st" directly)
        }
        i += 1;
    }
    0
}

/// _st_expr: C expression for st(i) relative to the current top.
pub(crate) fn st_expr(i: i64) -> String {
    match i {
        0 => "fp_top()".to_string(),
        1 => "fp_st1()".to_string(),
        _ => format!("g_fp_stack[(g_fp_top + {}) & 7]", i),
    }
}

/// _fcom_rhs: the value an fcom-family instruction compares st0 against.
fn fcom_rhs(ops: &[Operand]) -> String {
    let Some(op) = ops.first() else {
        return "fp_st1()".to_string();
    };
    if op.is_mem() {
        if op.mem_size == 8 {
            return format!("MEMD({})", fmt_mem(op));
        }
        return format!("MEMF({})", fmt_mem(op));
    }
    if op.is_reg() && !op.reg_name().is_empty() {
        return st_expr(st_index(op.reg_name()));
    }
    "fp_st1()".to_string()
}

/// _FCMOV_JCC: the jcc whose flags each FCMOVcc reads.
pub(crate) fn fcmov_jcc(m: &str) -> Option<&'static str> {
    Some(match m {
        "fcmovb" => "jb",
        "fcmove" => "je",
        "fcmovbe" => "jbe",
        "fcmovu" => "jp",
        "fcmovnb" => "jae",
        "fcmovne" => "jne",
        "fcmovnbe" => "ja",
        "fcmovnu" => "jnp",
        _ => return None,
    })
}

/// _fcmov_statement: `if (cond) st(0) = st(i);` for an FCMOVcc; the source is the last operand.
pub(crate) fn fcmov_statement(insn: &Insn, cond_expr: &str) -> String {
    let ops = &insn.operands;
    let i = match ops.last() {
        Some(l) if l.is_reg() && !l.reg_name().is_empty() => st_index(l.reg_name()),
        _ => 1,
    };
    format!(
        "if ({}) fp_top() = {}; /* {} {} */",
        cond_expr,
        st_expr(i),
        insn.mnemonic,
        insn.op_str
    )
}

fn hex_bytes(s: &str) -> Vec<u8> {
    let b = s.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    while i + 1 < b.len() {
        let h = std::str::from_utf8(&b[i..i + 2]).unwrap_or("");
        out.push(u8::from_str_radix(h, 16).unwrap_or(0));
        i += 2;
    }
    out
}

impl Lifter {
    /// _lift_fpu.
    pub(crate) fn lift_fpu(&mut self, insn: &Insn, m: &str, ops: &[Operand]) -> Option<Vec<String>> {
        let first_mem = ops.first().map_or(false, |o| o.is_mem());
        let first_reg = ops.first().map_or(false, |o| o.is_reg());
        if matches!(m, "fnclex" | "fclex" | "fnop" | "fwait") {
            return Some(vec![format!("/* {}: x87 exception flags are not modelled */", m)]);
        }
        if m == "ffree" {
            return Some(vec![format!("/* ffree {}: x87 tag word is not modelled */", insn.op_str)]);
        }
        if m == "fincstp" {
            return Some(vec!["g_fp_top = (g_fp_top + 1) & 7; /* fincstp */".to_string()]);
        }
        if m == "fdecstp" {
            return Some(vec!["g_fp_top = (g_fp_top - 1) & 7; /* fdecstp */".to_string()]);
        }
        if m == "fninit" || m == "finit" {
            return Some(vec![format!("recomp_fninit(); /* {} */", m)]);
        }
        if matches!(m, "fnsave" | "fsave" | "frstor" | "fnstenv" | "fstenv" | "fldenv") && first_mem {
            let opcode: u8 = if matches!(m, "fnsave" | "fsave" | "frstor") { 0xDD } else { 0xD9 };
            let bytes = hex_bytes(&insn.bytes_hex);
            let end = bytes.iter().position(|&b| b == opcode).unwrap_or(bytes.len());
            let short_env = bytes[..end].contains(&0x66) as i32;
            let helper = match m {
                "fsave" => "fnsave",
                "fstenv" => "fnstenv",
                _ => m,
            };
            return Some(vec![format!(
                "recomp_{}({}, {}); /* {} {} */",
                helper,
                fmt_mem(&ops[0]),
                short_env,
                m,
                insn.op_str
            )]);
        }
        if matches!(m, "fxsave" | "fxrstor") && first_mem {
            return Some(vec![format!("recomp_{}({}); /* {} {} */", m, fmt_mem(&ops[0]), m, insn.op_str)]);
        }
        if m == "fxtract" {
            return Some(vec![
                "{ double _sig; fp_top() = recomp_fxtract(fp_top(), &_sig); fp_push(_sig); g_fp_cc = (uint16_t)(g_fp_cc & ~0x0200u); } /* fxtract */"
                    .to_string(),
            ]);
        }

        if m == "fld" {
            if !ops.is_empty() {
                if first_mem {
                    let a = fmt_mem(&ops[0]);
                    return Some(vec![match ops[0].mem_size {
                        4 => format!("fp_push(MEMF({})); /* fld float */", a),
                        8 => format!("fp_push(MEMD({})); /* fld double */", a),
                        10 => format!(
                            "fp_push(recomp_f80_load(((uint64_t)MEM32(({a}) + 4) << 32) | MEM32({a}), MEM16(({a}) + 8))); /* fld tbyte */",
                            a = a
                        ),
                        _ => format!("fp_push(MEMF({})); /* fld */", a),
                    }]);
                }
                if first_reg {
                    let src = st_expr(st_index(ops[0].reg_name()));
                    return Some(vec![format!("{{ double _t = {}; fp_push(_t); }} /* fld {} */", src, insn.op_str)]);
                }
            }
            return Some(self.unimplemented(insn, m, ""));
        }

        if m == "fst" || m == "fstp" {
            let do_pop = if m == "fstp" { " fp_pop();" } else { "" };
            if first_mem {
                let a = fmt_mem(&ops[0]);
                match ops[0].mem_size {
                    4 => return Some(vec![format!("MEMF({}) = (float)fp_top();{} /* {} */", a, do_pop, m)]),
                    8 => return Some(vec![format!("MEMD({}) = fp_top();{} /* {} */", a, do_pop, m)]),
                    10 => {
                        return Some(vec![format!(
                            "{{ uint64_t _m; uint16_t _se = recomp_f80_store(fp_top(), &_m); MEM32({a}) = (uint32_t)_m; MEM32(({a}) + 4) = (uint32_t)(_m >> 32); MEM16(({a}) + 8) = _se; }}{pop} /* {m} tbyte */",
                            a = a,
                            pop = do_pop,
                            m = m
                        )])
                    }
                    _ => {}
                }
            }
            if first_reg && !ops[0].reg_name().is_empty() {
                let idx = st_index(ops[0].reg_name());
                let mut parts: Vec<String> = Vec::new();
                if idx != 0 {
                    let dst = if idx == 1 {
                        "fp_st1()".to_string()
                    } else {
                        format!("g_fp_stack[(g_fp_top + {}) & 7]", idx)
                    };
                    parts.push(format!("{} = fp_top();", dst));
                }
                if m == "fstp" {
                    parts.push("fp_pop();".to_string());
                }
                let body = if parts.is_empty() { "(void)0;".to_string() } else { parts.join(" ") };
                return Some(vec![format!("{} /* {} st({}) */", body, m, idx)]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }

        if m == "fild" {
            if first_mem {
                let smem = smem_accessor(ops[0].mem_size);
                return Some(vec![format!("fp_push((double){}({})); /* fild */", smem, fmt_mem(&ops[0]))]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }

        if matches!(m, "fist" | "fistp" | "fisttp") {
            if first_mem {
                let size = ops[0].mem_size;
                let mem_acc = smem_accessor(size);
                let int_type = match size {
                    2 => "int16_t",
                    4 => "int32_t",
                    8 => "int64_t",
                    _ => "int32_t",
                };
                let pop = if m != "fist" { " fp_pop();" } else { "" };
                let control = if m == "fisttp" { "0x0C00u" } else { "g_fp_control_word" };
                return Some(vec![format!(
                    "{}({}) = ({})recomp_fist(fp_top(), {}, {});{} /* {} */",
                    mem_acc,
                    fmt_mem(&ops[0]),
                    int_type,
                    control,
                    size * 8,
                    pop,
                    m
                )]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }

        if matches!(
            m,
            "fadd" | "faddp" | "fsub" | "fsubp" | "fsubr" | "fsubrp" | "fmul" | "fmulp" | "fdiv" | "fdivp"
                | "fdivr" | "fdivrp" | "fiadd" | "fisub" | "fisubr" | "fimul" | "fidiv" | "fidivr"
        ) {
            let integer_operand = m.starts_with("fi");
            let mut base: String = if m.ends_with('p') { m[..m.len() - 1].to_string() } else { m.to_string() };
            if integer_operand {
                base = format!("f{}", &base[2..]);
            }
            let reverse = base.ends_with('r');
            let core: &str = if reverse { &base[..base.len() - 1] } else { &base };
            let cop = match core {
                "fadd" => "+",
                "fsub" => "-",
                "fmul" => "*",
                _ => "/",
            };
            let pops = m.ends_with('p');
            let combine = |dst: &str, src: &str| -> String {
                if cop == "+" || cop == "*" || !reverse {
                    format!("{d} = RECOMP_FP_PC({d} {c} {s});", d = dst, c = cop, s = src)
                } else {
                    format!("{d} = RECOMP_FP_PC({s} {c} {d});", d = dst, c = cop, s = src)
                }
            };

            if first_mem {
                let rhs = if integer_operand {
                    let acc = if ops[0].mem_size == 2 { "SMEM16" } else { "SMEM32" };
                    format!("(double){}({})", acc, fmt_mem(&ops[0]))
                } else if ops[0].mem_size == 8 {
                    format!("MEMD({})", fmt_mem(&ops[0]))
                } else {
                    format!("MEMF({})", fmt_mem(&ops[0]))
                };
                return Some(vec![format!("{} /* {} {} */", combine("fp_top()", &rhs), m, insn.op_str)]);
            }
            if ops.len() >= 2 && ops[0].is_reg() && ops[1].is_reg() {
                let di = st_index(ops[0].reg_name());
                let si = st_index(ops[1].reg_name());
                let mut code = combine(&st_expr(di), &st_expr(si));
                if pops {
                    code.push_str(" fp_pop();");
                }
                return Some(vec![format!("{} /* {} {} */", code, m, insn.op_str)]);
            }
            if first_reg {
                let si = st_index(ops[0].reg_name());
                let code = if pops {
                    format!("{} fp_pop();", combine(&st_expr(si), "fp_top()"))
                } else {
                    combine("fp_top()", &st_expr(si))
                };
                return Some(vec![format!("{} /* {} {} */", code, m, insn.op_str)]);
            }
            let code = format!("{} fp_pop();", combine("fp_st1()", "fp_top()"));
            return Some(vec![format!("{} /* {} */", code, m)]);
        }
        let one = |s: &str| Some(vec![s.to_string()]);
        match m {
            "fchs" => return one("fp_top() = -fp_top(); /* fchs */"),
            "fabs" => return one("fp_top() = fabs(fp_top()); /* fabs */"),
            "fsqrt" => return one("fp_top() = RECOMP_FP_PC(sqrt(fp_top())); /* fsqrt */"),
            "fsin" => return one("if (recomp_fp_trig_in_range(fp_top())) fp_top() = recomp_x87_sin(fp_top()); /* fsin */"),
            "fcos" => return one("if (recomp_fp_trig_in_range(fp_top())) fp_top() = recomp_x87_cos(fp_top()); /* fcos */"),
            "fsincos" => return one("if (recomp_fp_trig_in_range(fp_top())) { double _c; fp_top() = recomp_x87_sincos(fp_top(), &_c); fp_push(_c); } /* fsincos */"),
            "fptan" => return one("if (recomp_fp_trig_in_range(fp_top())) { double _a = fp_top(); fp_top() = recomp_x87_tan(_a); fp_push(isfinite(_a) ? 1.0 : _a - _a); } /* fptan */"),
            "fpatan" => return one("{ fp_st1() = recomp_atan2(fp_st1(), fp_top()); fp_pop(); } /* fpatan */"),
            "fyl2x" => return one("{ fp_st1() = fp_st1() * recomp_log2(fp_top()); fp_pop(); } /* fyl2x */"),
            "fyl2xp1" => return one("{ fp_st1() = fp_st1() * (recomp_log1p(fp_top()) / 0.69314718055994530942); fp_pop(); } /* fyl2xp1 */"),
            "f2xm1" => return one("fp_top() = recomp_expm1(fp_top() * 0.69314718055994530942); /* f2xm1 */"),
            "fprem" | "fprem1" => {
                return Some(vec![format!(
                    "fp_top() = recomp_fprem(fp_top(), fp_st1(), {}); /* {} */",
                    (m == "fprem1") as i32,
                    m
                )])
            }
            "fscale" => return one("fp_top() = recomp_fscale(fp_top(), fp_st1()); /* fscale */"),
            "frndint" => return one("fp_top() = recomp_frndint(fp_top(), g_fp_control_word); /* frndint */"),
            "fldpi" => return one("fp_push(3.14159265358979323846); /* fldpi */"),
            "fldl2e" => return one("fp_push(1.44269504088896340736); /* fldl2e */"),
            "fldl2t" => return one("fp_push(3.32192809488736234787); /* fldl2t */"),
            "fldlg2" => return one("fp_push(0.30102999566398119521); /* fldlg2 */"),
            "fldln2" => return one("fp_push(0.69314718055994530942); /* fldln2 */"),
            "ftst" => return one("g_fp_cmp = RECOMP_FCMP(fp_top(), 0.0); g_fp_cc = RECOMP_FCMP_CC(g_fp_cmp); /* ftst */"),
            "fxam" => return one("g_fp_cc = recomp_fxam(fp_top()); /* fxam */"),
            _ => {}
        }
        if m == "fxch" {
            let i = match ops.last() {
                Some(l) if l.is_reg() && !l.reg_name().is_empty() => st_index(l.reg_name()),
                _ => 1,
            };
            let dst = st_expr(i);
            return Some(vec![format!(
                "{{ double _t = fp_top(); fp_top() = {d}; {d} = _t; }} /* fxch {o} */",
                d = dst,
                o = insn.op_str
            )]);
        }
        if matches!(m, "fcom" | "fcomp" | "fcompp" | "fucom" | "fucomp" | "fucompp" | "ficom" | "ficomp") {
            let mut rhs = fcom_rhs(ops);
            if m.starts_with("fi") && first_mem {
                rhs = format!("(double){}({})", smem_accessor(ops[0].mem_size), fmt_mem(&ops[0]));
            }
            let npop = if m.ends_with("pp") {
                2
            } else if m.ends_with('p') {
                1
            } else {
                0
            };
            let pops = " fp_pop();".repeat(npop);
            return Some(vec![format!(
                "g_fp_cmp = RECOMP_FCMP(fp_top(), {}); g_fp_cc = RECOMP_FCMP_CC(g_fp_cmp);{} /* {} {} */",
                rhs, pops, m, insn.op_str
            )]);
        }
        if matches!(m, "fcompi" | "fcomip" | "fucomi" | "fucompi" | "fucomip" | "fcomi") {
            let pops = m.ends_with("pi") || m.ends_with("ip");
            let pop_code = if pops { " fp_pop();" } else { "" };
            let rhs = fcom_rhs(ops);
            let mut out = vec![format!(
                "_fa = RECOMP_FCMP_CC(RECOMP_FCMP(fp_top(), {})) >> 8;{} /* {} */",
                rhs, pop_code, m
            )];
            if self.needs_cf {
                out.push("_cf = _fa & 1u;".to_string());
            }
            return Some(out);
        }
        if m == "fnstsw" {
            let status = "(uint16_t)(((g_fp_top & 7u) << 11) | g_fp_cc)";
            let t = insn.op_str.trim();
            if t == "ax" || t == "eax" {
                return Some(vec![format!(
                    "eax = (eax & 0xFFFF0000u) | (uint32_t){}; /* fnstsw ax <- fpu status */",
                    status
                )]);
            }
            if first_mem {
                return Some(vec![format!("MEM16({}) = {}; /* fnstsw {} */", fmt_mem(&ops[0]), status, insn.op_str)]);
            }
            if first_reg {
                return Some(vec![format!(
                    "{} /* fnstsw {} */",
                    fmt_set_reg(ops[0].reg_name(), status),
                    insn.op_str
                )]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }
        if m == "fnstcw" {
            if first_mem {
                return Some(vec![format!(
                    "MEM16({}) = g_fp_control_word; /* fnstcw {} */",
                    fmt_mem(&ops[0]),
                    insn.op_str
                )]);
            }
            if first_reg {
                return Some(vec![format!(
                    "{} /* fnstcw {} */",
                    fmt_set_reg(ops[0].reg_name(), "g_fp_control_word"),
                    insn.op_str
                )]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }
        if m == "fldcw" {
            if first_mem {
                return Some(vec![format!(
                    "g_fp_control_word = MEM16({}); /* fldcw {} */",
                    fmt_mem(&ops[0]),
                    insn.op_str
                )]);
            }
            if first_reg {
                return Some(vec![format!(
                    "g_fp_control_word = (uint16_t){}; /* fldcw {} */",
                    fmt_operand_read(&ops[0]),
                    insn.op_str
                )]);
            }
            return Some(self.unimplemented(insn, m, ""));
        }
        if m == "fldz" {
            return one("fp_push(0.0); /* fldz */");
        }
        if m == "fld1" {
            return one("fp_push(1.0); /* fld1 */");
        }
        if fcmov_jcc(m).is_some() {
            return Some(vec![fcmov_statement(insn, &format!("_flags /* {} */", m))]);
        }
        Some(self.unimplemented(insn, m, ""))
    }
}
