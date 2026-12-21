//! Control flow: lifter.py's _lift_call, _lift_ret, _lift_jmp, _lift_jcc and what they call.

use crate::fmt::fmt_operand_read;
use crate::insn::{Insn, Operand};
use crate::lifter::Lifter;

/// COND_MAP[jcc]: (cmp macro, test macro, description).
#[allow(dead_code)]
pub(crate) fn cond_map(jcc: &str) -> Option<(Option<&'static str>, Option<&'static str>, &'static str)> {
    Some(match jcc {
        "je" => (Some("CMP_EQ"), Some("TEST_Z"), "equal / zero"),
        "jz" => (Some("CMP_EQ"), Some("TEST_Z"), "zero"),
        "jne" => (Some("CMP_NE"), Some("TEST_NZ"), "not equal / not zero"),
        "jnz" => (Some("CMP_NE"), Some("TEST_NZ"), "not zero"),
        "jb" => (Some("CMP_B"), None, "below (unsigned <)"),
        "jnae" => (Some("CMP_B"), None, "below"),
        "jae" => (Some("CMP_AE"), None, "above or equal (unsigned >=)"),
        "jnb" => (Some("CMP_AE"), None, "above or equal"),
        "jbe" => (Some("CMP_BE"), None, "below or equal (unsigned <=)"),
        "jna" => (Some("CMP_BE"), None, "below or equal"),
        "ja" => (Some("CMP_A"), None, "above (unsigned >)"),
        "jl" => (Some("CMP_L"), Some("TEST_S"), "less (signed <)"),
        "jge" => (Some("CMP_GE"), None, "greater or equal (signed >=)"),
        "jle" => (Some("CMP_LE"), None, "less or equal (signed <=)"),
        "jg" => (Some("CMP_G"), None, "greater (signed >)"),
        "js" => (None, Some("TEST_S"), "sign (negative)"),
        "jns" => (None, None, "not sign (positive)"),
        "jo" => (None, None, "overflow"),
        "jno" => (None, None, "not overflow"),
        "jp" => (None, None, "parity"),
        "jnp" => (None, None, "not parity"),
        "jecxz" => (None, None, "ecx is zero"),
        "jcxz" => (None, None, "cx is zero"),
        _ => return None,
    })
}

/// _emit_cond_goto: a conditional goto or call for a jump target.
#[allow(dead_code)]
pub(crate) fn emit_cond_goto(cond_expr: &str, jcc: &str, desc: &str, target: Option<u32>, lifter: &mut Lifter) -> String {
    let Some(target) = target else {
        return format!("if ({cond_expr}) {{ /* {jcc}: {desc} - indirect */ }}");
    };
    if lifter.is_external_target(target) {
        if lifter.ctx.manual_functions.contains(&target) {
            return format!(
                "if ({cond_expr}) {{ g_seh_ebp = ebp; RECOMP_ITAIL(0x{target:08X}u); return; }} /* {jcc}: {desc}, manual tail */"
            );
        }
        let name = lifter.call_target_name(target);
        return format!("if ({cond_expr}) {{ g_seh_ebp = ebp; {name}(); return; }} /* {jcc}: {desc} */");
    }
    format!("if ({cond_expr}) goto loc_{target:08X}; /* {jcc}: {desc} */")
}

impl Lifter {
    /// _build_call_args: argument list for a call from the ABI data.
    #[allow(dead_code)]
    pub(crate) fn build_call_args(&self, target_addr: u32) -> String {
        let (cc, num_params) = match self.ctx.abi_db.get(&target_addr) {
            Some((c, n)) => (c.as_str(), *n),
            None => ("cdecl", 0),
        };
        let mut args: Vec<String> = Vec::new();
        if cc == "thiscall" || cc == "thiscall_cdecl" {
            args.push("(void*)(uintptr_t)ecx".into());
        }
        for i in 0..num_params {
            args.push(format!("0 /* a{} */", i + 1));
        }
        args.join(", ")
    }

    /// _lift_call.
    pub(crate) fn lift_call(&mut self, insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        let caller_cleans = self.caller_cleanup_sites.contains(&insn.address);
        let safe_macro = if caller_cleans { "RECOMP_ICALL_SAFE_CC" } else { "RECOMP_ICALL_SAFE" };
        let safe_at_macro = if caller_cleans { "RECOMP_ICALL_SAFE_AT_CC" } else { "RECOMP_ICALL_SAFE_AT" };
        let ret_va = insn.address.wrapping_add(insn.size);
        if let Some(ct) = insn.call_target.filter(|&t| t != 0) {
            let name = self.call_target_name(ct);
            let mut lines: Vec<String> = Vec::new();
            if self.publishes_ebp {
                lines.push("g_ebp = ebp; /* frame stays current across calls */".into());
                lines.push("g_seh_ebp = ebp;".into());
            }
            if self.ctx.setjmp_fn == Some(ct) {
                lines.push(format!(
                    "{{ int _sjv = setjmp(*recomp_setjmp_slot(MEM32(esp))); if (_sjv) {{ ebp = g_seh_ebp; eax = (uint32_t)_sjv; }} else {{ PUSH32(esp, 0x{ret_va:08X}u); {name}(); }} }} /* setjmp 0x{ct:08X} */"
                ));
            } else if self.ctx.longjmp_fn == Some(ct) {
                lines.push(format!(
                    "if (!recomp_guest_longjmp(MEM32(esp), MEM32(esp + 4))) {{ PUSH32(esp, 0x{ret_va:08X}u); {name}(); }} /* longjmp 0x{ct:08X} */"
                ));
            } else if self.ctx.manual_functions.contains(&ct) {
                lines.push(format!(
                    "PUSH32(esp, 0x{ret_va:08X}u); {safe_macro}(0x{ct:08X}u, _icall_esp); /* manual call 0x{ct:08X} */"
                ));
            } else {
                lines.push(format!(
                    "PUSH32(esp, 0x{ret_va:08X}u); RECOMP_ABI_CALL(0x{ct:08X}u, {name}); /* call 0x{ct:08X} */"
                ));
            }
            if let Some(t) = self.trace_exit_name.as_deref().filter(|t| !t.is_empty()) {
                lines.push(format!("RECOMP_TRACE_ESP(\"{t}\", \"after call 0x{ct:08X}\");"));
            }
            if self.ctx.seh_helpers.contains(&ct) {
                lines.insert(0, "g_seh_ebp = ebp; /* publish frame to SEH helper */".into());
                lines.push("ebp = g_seh_ebp; /* read back frame from SEH helper */".into());
            }
            return Some(lines);
        }
        if !ops.is_empty() {
            let target = fmt_operand_read(&ops[0]);
            let site = insn.address;
            let publish = if self.publishes_ebp { "g_ebp = ebp; g_seh_ebp = ebp; " } else { "" };
            let head = format!("{publish}{{ uint32_t _icall_target = {target}; PUSH32(esp, 0x{ret_va:08X}u); ");
            let fallback = format!("{safe_at_macro}(_icall_target, _icall_esp, 0x{site:08X}u); }}");
            let recorded = self.ctx.icall_site_targets.get(&site).cloned().unwrap_or_default();
            let guards: Vec<u32> = recorded
                .iter()
                .copied()
                .filter(|t| self.ctx.func_db.contains_key(t) && !self.ctx.manual_functions.contains(t))
                .collect();
            if !recorded.is_empty() && recorded.len() <= 4 && guards.len() == recorded.len() {
                let uniq: std::collections::BTreeSet<u32> = guards.iter().copied().collect();
                let mut arms: Vec<String> = Vec::new();
                for &t in &uniq {
                    let n = self.call_target_name(t);
                    arms.push(format!(
                        "if (_icall_target == 0x{t:08X}u) {{ RECOMP_ICALL_GUARD_HIT(); RECOMP_ABI_CALL(0x{t:08X}u, {n}); }}"
                    ));
                }
                let arms = arms.join(" else ");
                return Some(vec![format!(
                    "{head}{arms} else {{ RECOMP_ICALL_GUARD_MISS(); {fallback} }} /* indirect call, guarded {} */",
                    uniq.len()
                )]);
            }
            return Some(vec![format!("{head}{fallback} /* indirect call */")]);
        }
        Some(vec!["/* call: no target */".into()])
    }

    /// _lift_ret.
    pub(crate) fn lift_ret(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        let mut prefix = String::new();
        if self.publishes_ebp {
            prefix = "g_ebp = ebp; g_seh_ebp = ebp; ".into();
        } else if self.ctx.seh_helpers.contains(&self.func_start) {
            prefix = "g_seh_ebp = ebp; ".into();
        }
        if let Some(t) = self.trace_exit_name.as_deref().filter(|t| !t.is_empty()) {
            prefix = format!("RECOMP_TRACE_EXIT(\"{t}\", 0x{:08X}); {prefix}", self.func_start);
        }
        if let Some(v) = self.force_return_value {
            prefix = format!("if (g_force_return) eax = 0x{}U; {prefix}", fmt_hex_py(v));
        }
        if let Some(op) = ops.first().filter(|o| o.is_imm()) {
            let n = op.imm.unwrap_or(0);
            return Some(vec![format!("{prefix}esp += {}; return; /* ret {n} */", 4 + n)]);
        }
        Some(vec![format!("{prefix}esp += 4; return; /* ret */")])
    }

    /// _forced_tail: --force-return applied to a tail jump.
    fn forced_tail(&self, tail: String) -> String {
        match self.force_return_value {
            None => tail,
            Some(v) => tail.replacen(
                "; return;",
                &format!("; if (g_force_return) eax = 0x{}U; return;", fmt_hex_py(v)),
                1,
            ),
        }
    }

    /// _is_external_target.
    pub(crate) fn is_external_target(&self, addr: u32) -> bool {
        !(self.func_start <= addr && addr < self.func_end)
    }

    fn xbe_nonempty(&self) -> Option<&[u8]> {
        self.ctx.xbe_data.as_deref().map(|v| v.as_slice()).filter(|v| !v.is_empty())
    }

    /// _read_jump_table: 32-bit entries at a VA; zero slots skipped, stops at a non-code value.
    fn read_jump_table(&self, table_va: i64, max_entries: usize) -> Vec<u32> {
        let Some(data) = self.xbe_nonempty() else { return vec![] };
        let Some(offset) = u32::try_from(table_va).ok().and_then(|v| self.ctx.va_to_file_offset(v)) else {
            return vec![];
        };
        let mut targets = Vec::new();
        for i in 0..max_entries {
            let o = offset + i * 4;
            if o + 4 > data.len() {
                break;
            }
            let val = u32::from_le_bytes([data[o], data[o + 1], data[o + 2], data[o + 3]]);
            if val == 0 {
                continue;
            }
            if !self.ctx.is_code_address(val) {
                break;
            }
            targets.push(val);
        }
        targets
    }

    /// _analyze_switch_table: the arms of an intra-function switch table, else empty.
    pub(crate) fn analyze_switch_table(&self, ops: &[Operand]) -> Vec<u32> {
        let Some(op) = ops.first().filter(|o| o.is_mem()) else { return vec![] };
        if op.mem_disp == 0 || !(op.mem_index.is_some() || op.mem_base.is_some()) {
            return vec![];
        }
        let table_va = op.mem_disp;
        let census = u32::try_from(table_va).ok().and_then(|v| self.jump_table_targets.get(&v));
        let targets = match census {
            Some(t) => t.clone(),
            None => self.read_jump_table(table_va, 256),
        };
        let inside = self.leading_arms(&targets);
        if inside.len() >= 2
            || (inside.len() == 1
                && self.table_word(table_va) == Some(inside[0])
                && self.table_word(table_va + 4) == Some(0))
        {
            return inside;
        }
        if census.is_some() {
            return vec![];
        }
        let skipped = self.leading_arms(&self.read_jump_table(table_va + 4, 256));
        if skipped.len() >= 2 {
            return skipped;
        }
        let mut below = inside;
        below.extend(self.leading_arms(&self.read_jump_table_backward(table_va - 4, 256)));
        if below.len() >= 2 {
            return below;
        }
        vec![]
    }

    /// _table_word: the 32-bit word at va in the XBE, or None outside the image.
    fn table_word(&self, va: i64) -> Option<u32> {
        let data = self.xbe_nonempty()?;
        let offset = self.ctx.va_to_file_offset(u32::try_from(va).ok()?)?;
        if offset + 4 > data.len() {
            return None;
        }
        Some(u32::from_le_bytes([data[offset], data[offset + 1], data[offset + 2], data[offset + 3]]))
    }

    /// _leading_arms: entries up to the first one outside the current function.
    fn leading_arms(&self, targets: &[u32]) -> Vec<u32> {
        targets.iter().copied().take_while(|&t| !self.is_external_target(t)).collect()
    }

    /// _read_jump_table_backward.
    fn read_jump_table_backward(&self, last_va: i64, max_entries: usize) -> Vec<u32> {
        let mut targets = Vec::new();
        for i in 0..max_entries as i64 {
            let got = self.read_jump_table(last_va - i * 4, 1);
            if got.is_empty() {
                break;
            }
            targets.push(got[0]);
        }
        targets
    }

    /// _lift_jmp.
    pub(crate) fn lift_jmp(&mut self, insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if let Some(jt) = insn.jump_target.filter(|&t| t != 0) {
            if self.is_external_target(jt) {
                let trace = self.trace_exit_name.clone().filter(|t| !t.is_empty());
                if self.ctx.manual_functions.contains(&jt) {
                    let tail = format!(
                        "g_seh_ebp = ebp; RECOMP_ITAIL(0x{jt:08X}u); return; /* manual tail jmp 0x{jt:08X} */"
                    );
                    if let Some(t) = trace {
                        return Some(vec![format!("RECOMP_TRACE_ESP(\"{t}\", \"tail 0x{jt:08X}\");"), tail]);
                    }
                    return Some(vec![self.forced_tail(tail)]);
                }
                let name = self.call_target_name(jt);
                let tail = format!("g_seh_ebp = ebp; {name}(); return; /* tail jmp 0x{jt:08X} */");
                if let Some(t) = trace {
                    return Some(vec![format!("RECOMP_TRACE_ESP(\"{t}\", \"tail 0x{jt:08X}\");"), tail]);
                }
                return Some(vec![self.forced_tail(tail)]);
            }
            return Some(vec![format!("goto loc_{jt:08X};")]);
        }
        if !ops.is_empty() {
            let switch_targets = self.analyze_switch_table(ops);
            if !switch_targets.is_empty() {
                let target_expr = fmt_operand_read(&ops[0]);
                let unique: std::collections::BTreeSet<u32> = switch_targets.iter().copied().collect();
                let mut lines = vec![format!(
                    "{{ uint32_t _jt = {target_expr}; /* switch: {} entries, {} targets */",
                    switch_targets.len(),
                    unique.len()
                )];
                for t in &unique {
                    lines.push(format!("if (_jt == 0x{t:08X}u) goto loc_{t:08X};"));
                }
                lines.push("g_seh_ebp = ebp; RECOMP_ITAIL(_jt); return; }".into());
                return Some(lines);
            }
            if ops[0].is_reg() && !self.imm_code_refs.is_empty() {
                let inside: Vec<u32> = self
                    .imm_code_refs
                    .iter()
                    .copied()
                    .filter(|&t| self.func_start <= t && t < self.func_end)
                    .collect();
                if !inside.is_empty() {
                    let target_expr = fmt_operand_read(&ops[0]);
                    let mut lines = vec![format!(
                        "{{ uint32_t _jt = {target_expr}; /* intra-function indirect jmp: {} targets */",
                        inside.len()
                    )];
                    for t in &inside {
                        lines.push(format!("if (_jt == 0x{t:08X}u) goto loc_{t:08X};"));
                    }
                    lines.push("g_seh_ebp = ebp; RECOMP_ITAIL(_jt); return; }".into());
                    return Some(lines);
                }
            }
            let target = fmt_operand_read(&ops[0]);
            return Some(vec![self.forced_tail(format!(
                "g_seh_ebp = ebp; RECOMP_ITAIL({target}); return; /* indirect tail jmp */"
            ))]);
        }
        Some(vec!["/* jmp: no target */".into()])
    }

    /// _lift_jcc: a standalone conditional jump.
    pub(crate) fn lift_jcc(&mut self, insn: &Insn) -> Option<Vec<String>> {
        let target = insn.jump_target.filter(|&t| t != 0);
        let jcc = insn.mnemonic.as_str();
        if jcc == "jecxz" || jcc == "jcxz" {
            let cond = if jcc == "jecxz" { "ecx == 0" } else { "LO16(ecx) == 0" };
            return Some(match target {
                Some(t) if self.is_external_target(t) => {
                    let name = self.call_target_name(t);
                    vec![format!("if ({cond}) {{ g_seh_ebp = ebp; {name}(); return; }} /* {jcc} */")]
                }
                Some(t) => vec![format!("if ({cond}) goto loc_{t:08X}; /* {jcc} */")],
                None => vec![format!("/* {jcc} - no target */")],
            });
        }
        if matches!(jcc, "loop" | "loope" | "loopne") {
            return Some(self.lift_loop(insn, None));
        }
        let desc = cond_map(jcc).map(|c| c.2).unwrap_or(jcc);
        let mut cond = "_flags";
        if self.needs_cf {
            if matches!(jcc, "jb" | "jnae" | "jc") {
                cond = "_cf";
            } else if matches!(jcc, "jae" | "jnb" | "jnc") {
                cond = "!_cf";
            }
        }
        Some(match target {
            Some(t) if self.is_external_target(t) => {
                let name = self.call_target_name(t);
                vec![format!("if ({cond} /* {jcc}: {desc} */) {{ g_seh_ebp = ebp; {name}(); return; }}")]
            }
            Some(t) => vec![format!("if ({cond} /* {jcc}: {desc} */) goto loc_{t:08X};")],
            None => vec![format!("/* {jcc}: {desc} - no target */")],
        })
    }

    /// _lift_loop: count ecx down, branch while non-zero (and, for
    /// loope/loopne, while zf_expr or the `_flags` fallback holds).
    pub(crate) fn lift_loop(&mut self, insn: &Insn, zf_expr: Option<&str>) -> Vec<String> {
        let jcc = insn.mnemonic.as_str();
        let mut stmts = vec![format!("ecx -= 1; /* {jcc}: count down */")];
        let (cond, desc) = if jcc == "loop" {
            ("ecx != 0".to_string(), "ecx is non-zero")
        } else {
            (
                format!("(ecx != 0) && ({})", zf_expr.filter(|z| !z.is_empty()).unwrap_or("_flags")),
                if jcc == "loope" { "ecx is non-zero and zero flag set" } else { "ecx is non-zero and zero flag clear" },
            )
        };
        let target = insn.jump_target;
        if target.is_none() {
            stmts.push(format!("/* {jcc}: {desc} - no target */"));
            return stmts;
        }
        stmts.push(emit_cond_goto(&cond, jcc, desc, target, self));
        stmts
    }
}

/// Python's `{v:X}` for an int: negative values print with a leading minus.
fn fmt_hex_py(v: i64) -> String {
    if v < 0 { format!("-{:X}", v.unsigned_abs()) } else { format!("{v:X}") }
}
