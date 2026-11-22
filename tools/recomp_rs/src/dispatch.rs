//! lifter.py's Lifter.lift_instruction: the if-chain that picks a handler,
//! with the small arms it lifts inline. Kept in the Python's ORDER: some
//! mnemonics are caught by an earlier test than their own (lea's nop form,
//! the lock prefix, movsd with an xmm operand, emms before the MMX gate).
//!
//! A handler of a package not ported yet answers None, which the replay
//! counts as "not ported".

use crate::fmt::*;
use crate::insn::{Insn, OpType, Operand};
use crate::lifter::*;

/// What a lock prefix is lifted for (_LOCK_RMW).
const LOCK_RMW: &[&str] = &[
    "add", "sub", "and", "or", "xor", "adc", "sbb", "inc", "dec", "neg", "not", "bts", "btr", "btc",
];
/// BT_MODIFY.
pub(crate) const BT_MODIFY: &[&str] = &["bts", "btr", "btc"];

const SETCC: &[&str] = &[
    "sete", "setne", "setb", "setae", "setbe", "seta", "setl", "setge", "setle", "setg", "sets",
    "setns", "setp", "setnp", "setpe", "setpo",
];
const CMOVCC: &[&str] = &[
    "cmove", "cmovne", "cmovb", "cmovae", "cmovbe", "cmova", "cmovl", "cmovge", "cmovle", "cmovg",
    "cmovs", "cmovns", "cmovp", "cmovnp", "cmovpe", "cmovpo",
];

fn v(s: impl Into<String>) -> Option<Vec<String>> {
    Some(vec![s.into()])
}

impl Lifter {
    /// lift_instruction. None: not ported.
    pub fn lift_instruction(&mut self, insn: &Insn) -> Option<Vec<String>> {
        let mut m: &str = insn.mnemonic.as_str();
        let ops: &[Operand] = &insn.operands;
        let nops = ops.len();

        // ── Lock prefix ──
        if insn.lock || m.starts_with("lock ") {
            let bare = m.strip_prefix("lock ").unwrap_or(m);
            if bare == "xchg" {
                m = bare;
            } else if !matches!(bare, "xadd" | "cmpxchg" | "cmpxchg8b") {
                return self.lift_locked(insn, bare, ops);
            }
        }

        // ── Interrupt flag ──
        if m == "cli" {
            return v("xbox_GuestInterruptsOff(); /* cli */");
        }
        if m == "sti" {
            return v("xbox_GuestInterruptsOn(); /* sti */");
        }

        // ── NOP ──
        if m == "nop"
            || (m == "lea"
                && nops == 2
                && ops[0].is_reg()
                && ops[1].is_mem()
                && ops[1].mem_base == ops[0].reg
                && ops[1].mem_index.as_deref().is_none_or(|s| s.is_empty())
                && ops[1].mem_disp == 0)
        {
            return v("/* nop */");
        }

        // ── Data movement, stack ──
        match m {
            "mov" => {
                // Control and debug registers have no host equivalent.
                if ops.len() >= 2 && ops[..2].iter().any(|op| op.is_reg() && is_control_reg(op.reg_name())) {
                    return Some(self.unimplemented(insn, "mov", ""));
                }
                return Some(self.lift_mov(ops));
            }
            "movzx" => return self.lift_movzx(insn, ops),
            "movsx" => return self.lift_movsx(insn, ops),
            "lea" => return Some(self.lift_lea(ops)),
            "xchg" => return self.lift_xchg(insn, ops),
            "push" => return self.lift_push(insn, ops),
            "pop" => return self.lift_pop(insn, ops),
            "pushal" | "pushad" => {
                return v("{ uint32_t _pa_esp = esp; PUSH32(esp, eax); PUSH32(esp, ecx); \
                          PUSH32(esp, edx); PUSH32(esp, ebx); PUSH32(esp, _pa_esp); \
                          PUSH32(esp, ebp); PUSH32(esp, esi); PUSH32(esp, edi); } /* pushal */");
            }
            "popal" | "popad" => {
                return v("POP32(esp, edi); POP32(esp, esi); POP32(esp, ebp); esp += 4; \
                          POP32(esp, ebx); POP32(esp, edx); POP32(esp, ecx); POP32(esp, eax); /* popal */");
            }
            _ => {}
        }

        // ── Arithmetic, compare ──
        match m {
            "add" | "sub" | "and" | "or" | "xor" => return self.lift_alu_binop(insn, ops, m),
            "inc" | "dec" => return self.lift_inc_dec(insn, ops, m),
            // No recorded call reaches neg (lift_basic_block lifts it before
            // lift_instruction sees it), so this arm is unchecked.
            "neg" => return Some(self.lift_neg(ops, false)),
            "not" => return Some(self.lift_not(ops)),
            "imul" => return self.lift_imul(insn, ops),
            "mul" | "div" | "idiv" => return self.lift_muldiv(insn, ops, m),
            "sbb" => return self.lift_sbb(insn, ops),
            "adc" => return self.lift_adc(insn, ops),
            "shl" | "sal" => return self.lift_shift(insn, ops, "<<"),
            "shr" => return self.lift_shift(insn, ops, ">>"),
            "sar" => return self.lift_sar(insn, ops),
            "rol" | "ror" => return self.lift_rotate(insn, ops, m),
            "rcl" | "rcr" => return self.lift_rotate_carry(insn, ops, m),
            "cmp" => return self.lift_cmp(insn, ops),
            "test" => return self.lift_test(insn, ops),
            _ => {}
        }

        // ── Control flow ──
        match m {
            "call" => return self.lift_call(insn, ops),
            "ret" | "retn" | "retf" => return self.lift_ret(insn, ops),
            "jmp" => return self.lift_jmp(insn, ops),
            _ => {}
        }
        if is_cond_jump(m) {
            return self.lift_jcc(insn);
        }

        // ── String operations ──
        if m.starts_with("rep ") || m.starts_with("repe ") || m.starts_with("repne ") {
            return self.lift_rep_string(insn, m);
        }
        let xmm = has_xmm_operand(ops);
        if STRING_OPS.contains(&m) && !xmm {
            return self.lift_string_op(insn, m);
        }
        if BARE_STRING_COMPARES.contains(&m) && !xmm {
            let body = self.lift_rep_string(insn, &format!("repe {m}"))?;
            let mut out = vec!["{ uint32_t _rc = ecx; ecx = 1;".to_string()];
            out.extend(body);
            out.push("ecx = _rc; }".into());
            return Some(out);
        }
        if m == "wait" {
            return v("/* wait - FPU sync */");
        }

        // ── Misc ──
        match m {
            "cdq" => return v("edx = ((int32_t)eax < 0) ? 0xFFFFFFFF : 0; /* cdq */"),
            "cwd" => return v("SET_LO16(edx, (LO16(eax) & 0x8000u) ? 0xFFFFu : 0u); /* cwd */"),
            "cwde" => return v("eax = SX16(eax); /* cwde */"),
            "cbw" => return v("SET_LO16(eax, SX8(eax)); /* cbw */"),
            _ => {}
        }
        if m == "bswap" && nops >= 1 && ops[0].is_reg() {
            let r = fmt_reg(ops[0].reg_name());
            return v(format!("{r} = BSWAP32({r}); /* bswap */"));
        }

        // ── Bit test and modify ──
        if matches!(m, "bt" | "btr" | "bts" | "btc") && nops >= 2 {
            return Some(self.lift_bit_test(insn, m, &ops[0], &ops[1]));
        }

        if m == "int" && !ops.is_empty() && ops[0].is_imm() && ops[0].imm == Some(0x2D) {
            return v("recomp_debug_service(eax, ecx); /* int 0x2d */");
        }
        match m {
            "int3" => return v("/* int3: debug-trap slide byte, stepped over */"),
            "leave" => return Some(vec!["esp = ebp;".into(), "POP32(esp, ebp); /* leave */".into()]),
            "cld" => return v("g_df = 0; /* cld */"),
            "std" => return v("g_df = 1; /* std */"),
            "lahf" => return v("/* lahf - load AH from flags (used in FPU compare idiom) */"),
            "sahf" => {
                let mut out = vec!["_fa = ((eax >> 8) & 0xD5u) | (_fb << 11); /* sahf */".to_string()];
                if self.needs_cf {
                    out.push("_cf = _fa & 1u;".into());
                }
                return Some(out);
            }
            "shld" => return self.lift_double_shift(insn, ops, "shld"),
            "shrd" => return self.lift_double_shift(insn, ops, "shrd"),
            "bt" => {
                // Only a bt with fewer than two operands gets here.
                if nops >= 2 {
                    return v(format!(
                        "/* bt {}, {} - bit test */",
                        fmt_operand_read(&ops[0]),
                        fmt_operand_read(&ops[1])
                    ));
                }
                return v(format!("/* bt {} */", insn.op_str));
            }
            "emms" => return v("(void)0; /* emms - empty MMX state */"),
            "xlat" | "xlatb" => {
                let raw = hex_bytes(&insn.bytes_hex);
                let address = if raw.len() > 1 && raw[..raw.len() - 1].contains(&0x67) {
                    "(uint16_t)(LO16(ebx) + LO8(eax))"
                } else {
                    "ebx + LO8(eax)"
                };
                return v(format!("SET_LO8(eax, MEM8({address})); /* xlatb */"));
            }
            _ => {}
        }
        if SETCC.contains(&m) {
            if ops.is_empty() {
                return v(format!("/* {m}: no operand */"));
            }
            return v(fmt_operand_write(&ops[0], &format!("_flags /* {m} */")));
        }
        if CMOVCC.contains(&m) {
            if nops < 2 {
                return v(format!("/* {m}: bad operands */"));
            }
            let src = fmt_operand_read(&ops[1]);
            return v(format!("if (_flags /* {m} */) {}", fmt_operand_write(&ops[0], &src)));
        }

        // ── SSE, MMX ──
        if matches!(m, "movntps" | "movntpd" | "movntdq") {
            m = "movaps";
        }
        let mmx = ops.iter().any(|o| {
            o.is_reg() && o.reg_name().starts_with("mm") && !o.reg_name().starts_with("xmm")
        });
        if mmx || matches!(m, "emms" | "femms" | "cvtpi2ps") {
            return self.lift_mmx(insn, m, ops);
        }
        if SSE_MNEMONICS.contains(&m) || sse_cmp_named(m).is_some() {
            return self.lift_sse(insn, m, ops);
        }
        if matches!(m, "stmxcsr" | "ldmxcsr") {
            if ops.is_empty() || !ops[0].is_mem() {
                return Some(self.unimplemented(insn, m, ""));
            }
            let a = fmt_mem(&ops[0]);
            if m == "stmxcsr" {
                return v(format!("MEM32({a}) = g_mxcsr; /* stmxcsr {} */", insn.op_str));
            }
            return v(format!("recomp_ldmxcsr(MEM32({a})); /* ldmxcsr {} */", insn.op_str));
        }

        // ── FPU ──
        if m.starts_with('f') {
            return self.lift_fpu(insn, m, ops);
        }

        if m.starts_with("prefetch") || matches!(m, "sfence" | "lfence" | "mfence") {
            return v(format!("(void)0; /* {m}: cache/ordering hint, nothing to model */"));
        }
        if m == "wbinvd" {
            return v("(void)0; /* wbinvd: coherent host memory, no separate guest cache */");
        }
        if matches!(m, "stc" | "clc" | "cmc") {
            if !self.needs_cf {
                return v(format!("/* {m}: no adc/sbb in this function consumes CF */"));
            }
            let expr = match m {
                "stc" => "1",
                "clc" => "0",
                _ => "!_cf",
            };
            return v(format!("_cf = {expr}; /* {m} */"));
        }
        if m == "cpuid" {
            return v("{ uint32_t _id[4]; xbox_Cpuid(eax, ecx, _id); \
                      eax = _id[0]; ebx = _id[1]; ecx = _id[2]; \
                      edx = _id[3]; } /* cpuid */");
        }
        if m == "pushfd" {
            return v("PUSH32(esp, recomp_pushfd()); /* pushfd */");
        }
        if m == "popfd" {
            let mut out = vec!["{ uint32_t _efl; POP32(esp, _efl); recomp_popfd(_efl); } /* popfd */".to_string()];
            if self.needs_cf {
                out.push("_cf = (int)(g_eflags & 1u); /* popfd: CF */".into());
            }
            return Some(out);
        }
        if m == "rdtsc" {
            return Some(vec![
                "{ uint64_t _tsc = xbox_ReadTimeStampCounter();".into(),
                "  eax = (uint32_t)_tsc; edx = (uint32_t)(_tsc >> 32); }  /* rdtsc */".into(),
            ]);
        }
        if matches!(m, "in" | "out") && nops == 2 {
            return Some(self.lift_port(insn, m, ops));
        }
        if matches!(m, "bsf" | "bsr") {
            if nops < 2 {
                return Some(self.unimplemented(insn, m, ""));
            }
            return Some(lift_bit_scan(m, ops));
        }

        // ── Atomic read-modify-write ──
        let atomic_m = m.strip_prefix("lock ").unwrap_or(m);
        if matches!(atomic_m, "xadd" | "cmpxchg") && nops >= 2 {
            let width = width_or4(&ops[0]);
            if width == 4 && ops[0].is_mem() {
                let addr = fmt_mem(&ops[0]);
                let src = fmt_operand_read(&ops[1]);
                if atomic_m == "xadd" {
                    return Some(vec![
                        format!("{{ uint32_t _add = {src};"),
                        format!("  uint32_t _old = RECOMP_ATOMIC_ADD32(XBOX_PTR({addr}), _add);"),
                        format!("  _fa = _old + _add; _fas = (int32_t)_fa; /* {m} result */"),
                        format!("  {} }}  /* {m} */", fmt_operand_write(&ops[1], "_old")),
                    ]);
                }
                return Some(vec![
                    "{ uint32_t _cmp = eax;".into(),
                    format!("  uint32_t _old = RECOMP_ATOMIC_CAS32(XBOX_PTR({addr}), _cmp, {src});"),
                    "  _fa = _old; _fb = _cmp;".into(),
                    "  _fas = (int32_t)_fa; _fbs = (int32_t)_fb;".into(),
                    format!("  if (_old != _cmp) eax = _old; }}  /* {m} */"),
                ]);
            }
        }
        if atomic_m == "xadd" && nops >= 2 {
            let dst = fmt_operand_read(&ops[0]);
            let src = fmt_operand_read(&ops[1]);
            return Some(vec![
                format!("{{ uint32_t _xd = {dst}, _xs = {src};"),
                format!("  {}", fmt_operand_write(&ops[1], "_xd")),
                format!("  {} }}  /* {m} */", fmt_operand_write(&ops[0], "_xd + _xs")),
                self.result_snapshot(ops, m, false),
            ]);
        }
        if atomic_m == "cmpxchg8b" && !ops.is_empty() && ops[0].is_mem() {
            let addr = fmt_mem(&ops[0]);
            return Some(vec![
                "{ uint64_t _cmp8 = ((uint64_t)edx << 32) | eax;".into(),
                format!(
                    "  uint64_t _old8 = RECOMP_ATOMIC_CAS64(XBOX_PTR({addr}), _cmp8, ((uint64_t)ecx << 32) | ebx);"
                ),
                "  _fa = (uint32_t)(_old8 != _cmp8); _fb = 0;".into(),
                "  _fas = (int32_t)_fa; _fbs = 0;".into(),
                format!(
                    "  if (_old8 != _cmp8) {{ eax = (uint32_t)_old8; edx = (uint32_t)(_old8 >> 32); }} }}  /* {m} */"
                ),
            ]);
        }

        // ── Unhandled ──
        Some(self.unimplemented(insn, m, ""))
    }

    /// _lift_locked: a lock-prefixed read-modify-write of a 32-bit memory
    /// operand, lifted on a local copy inside a compare-and-swap loop.
    fn lift_locked(&mut self, insn: &Insn, bare: &str, ops: &[Operand]) -> Option<Vec<String>> {
        let ok = LOCK_RMW.contains(&bare)
            && !ops.is_empty()
            && ops[0].is_mem()
            && width_or4(&ops[0]) == 4
            && !(BT_MODIFY.contains(&bare) && ops.len() < 2);
        if !ok {
            return Some(self.unimplemented(insn, &format!("lock {bare}"), ""));
        }
        let mut inner = insn.clone();
        inner.mnemonic = bare.to_string();
        inner.lock = false;
        let mut iops = vec![Operand {
            ty: OpType::Reg,
            reg: Some("_lk_v".into()),
            imm: None,
            mem_base: None,
            mem_index: None,
            mem_scale: 1,
            mem_disp: 0,
            mem_size: 0,
            mem_seg: None,
        }];
        iops.extend(ops[1..].iter().cloned());
        inner.operands = iops;
        let mut addr = fmt_mem(&ops[0]);
        let mut pick = String::new();
        if BT_MODIFY.contains(&bare) && !ops[1].is_imm() {
            let off = fmt_operand_read(&ops[1]);
            pick = format!(" uint32_t _lk_a = ({addr}) + (((int32_t)({off}) >> 5) * 4);");
            addr = "_lk_a".into();
        }
        let body = self.lift_instruction(&inner)?;
        let mut out = vec![format!(
            "{{{pick} uint32_t _lk_old, _lk_v; do {{ _lk_old = MEM32({addr}); _lk_v = _lk_old;"
        )];
        out.extend(body.into_iter().map(|s| format!("  {s}")));
        out.push(format!(
            "}} while (RECOMP_ATOMIC_CAS32(XBOX_PTR({addr}), _lk_old, _lk_v) != _lk_old); }} /* lock {bare} */"
        ));
        Some(out)
    }

    /// The bt/btr/bts/btc arm of lift_instruction.
    fn lift_bit_test(&self, insn: &Insn, m: &str, dst: &Operand, bit: &Operand) -> Vec<String> {
        let mut out = Vec::new();
        let update = |value: &str, index: &str| -> Option<String> {
            match m {
                "btr" => Some(format!("{value} & ~(1u << {index})")),
                "bts" => Some(format!("{value} | (1u << {index})")),
                "btc" => Some(format!("{value} ^ (1u << {index})")),
                _ => None,
            }
        };
        if dst.is_mem() && !bit.is_imm() {
            // A register offset into memory addresses a bit string.
            let base = fmt_mem(dst);
            let off = fmt_operand_read(bit);
            let word = format!("MEM32(({base}) + (((int32_t)({off}) >> 5) * 4))");
            let index = format!("(({off}) & 31)");
            if self.needs_cf {
                out.push(format!("_cf = (int)(({word} >> {index}) & 1u); /* {m}: CF = bit */"));
            }
            if let Some(u) = update(&word, &index) {
                out.push(format!("{word} = ({u}); /* {m} */"));
            } else if out.is_empty() {
                out.push(format!("/* bt {}: no CF consumer */", insn.op_str));
            }
            return out;
        }
        let index = if bit.is_imm() {
            format!("({})", fmt_imm(bit.imm.unwrap_or(0)))
        } else {
            format!("({} & 31)", fmt_operand_read(bit))
        };
        let value = fmt_operand_read(dst);
        if self.needs_cf {
            out.push(format!("_cf = (int)(({value} >> {index}) & 1u); /* {m}: CF = bit */"));
        }
        if let Some(u) = update(&value, &index) {
            out.push(format!("{} /* {m} */", fmt_operand_write(dst, &format!("({u})"))));
        } else if out.is_empty() {
            out.push(format!("/* bt {}: no CF consumer */", insn.op_str));
        }
        out
    }

    /// The in/out arm of lift_instruction.
    fn lift_port(&mut self, insn: &Insn, m: &str, ops: &[Operand]) -> Vec<String> {
        let (data, port) = if m == "in" { (&ops[0], &ops[1]) } else { (&ops[1], &ops[0]) };
        let width = operand_width(data).filter(|&w| w != 0).unwrap_or(1);
        if !data.is_reg() || !(port.is_reg() || port.is_imm()) {
            return self.unimplemented(insn, m, "");
        }
        let port_c = if port.is_imm() {
            format!("0x{:02X}u", port.imm.unwrap_or(0) & 0xFF)
        } else {
            "(edx & 0xFFFFu)".to_string()
        };
        if m == "in" {
            return vec![format!(
                "{} /* {m} {} */",
                fmt_set_reg(data.reg_name(), &format!("xbox_PortIn({port_c}, {width})")),
                insn.op_str
            )];
        }
        vec![format!(
            "xbox_PortOut({port_c}, (uint32_t)({}), {width}); /* {m} {} */",
            fmt_operand_read(data),
            insn.op_str
        )]
    }
}

/// The bsf/bsr arm of lift_instruction.
fn lift_bit_scan(m: &str, ops: &[Operand]) -> Vec<String> {
    let dst = fmt_operand_read(&ops[0]);
    let src = fmt_operand_read(&ops[1]);
    let width = width_or4(&ops[1]) * 8;
    let (init, cond, step) = if m == "bsr" {
        (format!("{}", width - 1), "_bs_i >= 0".to_string(), "_bs_i--")
    } else {
        ("0".to_string(), format!("_bs_i < {width}"), "_bs_i++")
    };
    vec![
        format!("{{ uint32_t _bs_v = (uint32_t)({src}); int _bs_i;"),
        format!("  _fa = _bs_v; _fb = 0; _fas = (int32_t)_fa; _fbs = 0; /* {m}: ZF = src == 0 */"),
        "  if (_bs_v) {".into(),
        format!("    for (_bs_i = {init}; {cond}; {step})"),
        "      if (_bs_v & (1u << _bs_i)) break;".into(),
        format!("    {};", fmt_operand_write(&ops[0], "(uint32_t)_bs_i")),
        format!("  }} else {{ (void)({dst}); }} }}"),
    ]
}

/// disasm.py COND_JUMPS (the jcc family, jcxz and the loops).
pub(crate) fn is_cond_jump(m: &str) -> bool {
    matches!(
        m,
        "jo" | "jno" | "jb" | "jnb" | "jae" | "je" | "jz" | "jne" | "jnz" | "jbe" | "ja" | "jnae"
            | "jna" | "js" | "jns" | "jp" | "jnp" | "jl" | "jge" | "jle" | "jg" | "jcxz" | "jecxz"
            | "loop" | "loope" | "loopne"
    )
}

/// bytes.fromhex; an odd or bad string gives nothing.
pub(crate) fn hex_bytes(s: &str) -> Vec<u8> {
    (0..s.len() / 2)
        .map_while(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).ok())
        .collect()
}

/// `[cd]r\d+`: cr0..cr4, dr0..dr7.
fn is_control_reg(name: &str) -> bool {
    let b = name.as_bytes();
    b.len() >= 3 && (b[0] == b'c' || b[0] == b'd') && b[1] == b'r' && b[2..].iter().all(u8::is_ascii_digit)
}
