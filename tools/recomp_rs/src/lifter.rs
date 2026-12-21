//! lifter.py's Lifter: per-function state and the dispatch of
//! lift_instruction. A mnemonic whose handler is not ported yet answers None,
//! which the replay counts as "not ported" rather than as a mismatch.
//!
//! The dispatch must keep the Python's ORDER: lift_instruction is an if-chain
//! and some mnemonics are caught by an earlier test than their own (lea's
//! nop form, the lock prefix, movsd with an xmm operand). A ported arm goes
//! where its Python test is, relative to the arms already here.

use crate::fmt::*;
use crate::ctx::{FnRow, TitleCtx};
use crate::insn::{Insn, Operand};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;

/// The lifter's state that the ported handlers read. lifter.py sets most of
/// it per function (FunctionTranslator.translate_function); add fields here
/// as handlers that read them are ported, and the corpus recorder with them.
#[derive(Debug, Default, Clone)]
pub struct Lifter {
    /// The function has adc/sbb, so handlers keep _cf current.
    pub needs_cf: bool,
    /// The function sets up an ebp frame.
    pub publishes_ebp: bool,
    /// Mnemonics lifted to RECOMP_UNIMPL, with their addresses.
    pub unimplemented: indexmap::IndexMap<String, Vec<u32>>,
    /// Set per function when it is traced (--trace-function).
    pub trace_exit_name: Option<String>,

    /// The title's tables (func_db, label_db, abi_db, SEH and setjmp
    /// helpers, icall sites, sections, xbe_data). Read only.
    pub ctx: Rc<TitleCtx>,
    /// The function being lifted: [func_start, func_end).
    pub func_start: u32,
    pub func_end: u32,
    /// --force-return for this function.
    pub force_return_value: Option<i64>,
    pub caller_cleanup_sites: HashSet<u32>,
    /// Addresses loaded as immediates inside this function (resolve `jmp reg`).
    pub imm_code_refs: BTreeSet<u32>,
    /// Jump table VA -> its targets, as the translator found them.
    pub jump_table_targets: HashMap<u32, Vec<u32>>,
    pub flag_publish_sites: HashSet<u32>,
    pub flag_live_returns: HashSet<u32>,
    /// Every direct call target a name was emitted for (written by
    /// _call_target_name and the control-flow handlers).
    pub referenced_calls: BTreeMap<u32, String>,
}

impl Lifter {
    /// Take a function's state from a corpus "fn" line.
    pub fn set_function(&mut self, f: &FnRow) {
        self.func_start = f.func_start;
        self.func_end = f.func_end;
        self.needs_cf = f.needs_cf;
        self.publishes_ebp = f.publishes_ebp;
        self.trace_exit_name = f.trace_exit_name.clone();
        self.force_return_value = f.force_return_value;
        self.caller_cleanup_sites = f.caller_cleanup_sites.iter().copied().collect();
        self.imm_code_refs = f.imm_code_refs.iter().copied().collect();
        self.jump_table_targets = f.jump_table_targets.iter().map(|(k, v)| (*k, v.clone())).collect();
        self.flag_publish_sites = f.flag_publish_sites.iter().copied().collect();
        self.flag_live_returns = f.flag_live_returns.iter().copied().collect();
    }
}

pub(crate) const STRING_OPS: &[&str] = &[
    "movsb", "movsd", "movsw", "stosb", "stosd", "stosw", "lodsb", "lodsd", "lodsw",
];
pub(crate) const BARE_STRING_COMPARES: &[&str] = &["cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd"];

/// The mnemonics lift_instruction sends to _lift_sse, besides _SSE_CMP_NAMED.
pub(crate) const SSE_MNEMONICS: &[&str] = &[
    "movss", "movsd", "movaps", "movups", "movlps", "movhps", "movlhps", "movhlps", "movapd",
    "movupd", "addss", "subss", "mulss", "divss", "sqrtss", "addsd", "subsd", "mulsd", "divsd",
    "sqrtsd", "minss", "maxss", "minsd", "maxsd", "comiss", "comisd", "ucomiss", "ucomisd",
    "cvtsi2ss", "cvtss2si", "cvttss2si", "cvtsi2sd", "cvtsd2si", "cvttsd2si", "cvtss2sd",
    "cvtsd2ss", "cvtps2dq", "cvttps2dq", "xorps", "xorpd", "andps", "orps", "andnps", "movd",
    "movq", "shufps", "unpcklps", "unpckhps", "addps", "subps", "mulps", "divps", "minps",
    "maxps", "rsqrtss", "rcpss", "sqrtps", "rsqrtps", "rcpps", "cmpneqps", "cmpeqps", "cmpltps",
    "cmpleps", "cmpps", "cmpss", "movmskps", "pand", "pandn", "por", "pxor", "pcmpgtd",
];

/// _SSE_CMP_PRED: compare predicate by the CMPPS/CMPSS immediate.
pub(crate) const SSE_CMP_PRED: [(&str, u32); 8] = [
    ("eq", 0), ("lt", 1), ("le", 2), ("unord", 3), ("neq", 4), ("nlt", 5), ("nle", 6), ("ord", 7),
];

/// _SSE_CMP_NAMED[m]: (predicate, "ps" or "ss") for cmpltps, cmpnless and the like.
pub(crate) fn sse_cmp_named(m: &str) -> Option<(u32, &'static str)> {
    let rest = m.strip_prefix("cmp")?;
    for w in ["ps", "ss"] {
        if let Some(p) = rest.strip_suffix(w) {
            if let Some(&(_, n)) = SSE_CMP_PRED.iter().find(|(name, _)| *name == p) {
                return Some((n, w));
            }
        }
    }
    None
}

pub(crate) fn snap_mask(size: i64) -> (&'static str, &'static str) {
    match size {
        1 => ("0xFFu", "(int8_t)"),
        2 => ("0xFFFFu", "(int16_t)"),
        _ => ("0xFFFFFFFFu", "(int32_t)"),
    }
}

impl Lifter {
    /// _unimplemented: the RECOMP_UNIMPL marker, counted in self.unimplemented.
    pub fn unimplemented(&mut self, insn: &Insn, m: &str, note: &str) -> Vec<String> {
        self.unimplemented.entry(m.to_string()).or_default().push(insn.address);
        let text = format!("{m} {}", insn.op_str);
        let text = text.trim();
        vec![format!(
            "RECOMP_UNIMPL(\"{text}\", 0x{:08X}u); /* TODO: {text}{note} */",
            insn.address
        )]
    }

    /// _result_snapshot.
    pub fn result_snapshot(&self, ops: &[Operand], m: &str, src_too: bool) -> String {
        let size = operand_width(&ops[0]).unwrap_or(4);
        let (mask, sx) = snap_mask(size);
        if src_too {
            let src = fmt_operand_read(&ops[1]);
            return format!(
                "_fb = (uint32_t)({src}) & {mask}; _fbs = (int32_t){sx}(_fb); /* {m} source, before the write */"
            );
        }
        let dst = fmt_operand_read(&ops[0]);
        format!("_fa = (uint32_t)({dst}) & {mask}; _fas = (int32_t){sx}(_fa); /* {m} result */")
    }

    /// _lift_mov.
    pub(crate) fn lift_mov(&self, ops: &[Operand]) -> Vec<String> {
        if ops.len() < 2 {
            return vec!["/* mov: bad operands */".into()];
        }
        if let Some(addr) = mmio_direct_const(&ops[1]) {
            if ops[0].is_reg() {
                let bits = (if ops[1].mem_size != 0 { ops[1].mem_size } else { 4 }) * 8;
                return vec![fmt_set_reg(ops[0].reg_name(), &format!("XBOX_MMIO_R{bits}(0x{addr:08X}u)"))];
            }
        }
        if let Some(addr) = mmio_direct_const(&ops[0]) {
            if ops[1].is_reg() || ops[1].is_imm() {
                let bits = (if ops[0].mem_size != 0 { ops[0].mem_size } else { 4 }) * 8;
                return vec![format!("XBOX_MMIO_W{bits}(0x{addr:08X}u, {});", fmt_operand_read(&ops[1]))];
            }
        }
        let src = fmt_operand_read(&ops[1]);
        let mut out = vec![fmt_operand_write(&ops[0], &src)];
        if ops[0].is_reg() && ops[0].reg_name() == "ebp" && ops[1].is_reg() && ops[1].reg_name() == "esp" {
            out.push("g_ebp = ebp; /* publish frame for frameless callees */".into());
            out.push("g_seh_ebp = ebp;".into());
        }
        out
    }

    /// _lift_lea.
    pub(crate) fn lift_lea(&self, ops: &[Operand]) -> Vec<String> {
        if ops.len() < 2 || !ops[1].is_mem() {
            return vec!["/* lea: unexpected operands */".into()];
        }
        vec![fmt_operand_write(&ops[0], &fmt_mem(&ops[1]))]
    }

    /// _lift_neg.
    pub(crate) fn lift_neg(&self, ops: &[Operand], preserve_carry: bool) -> Vec<String> {
        if ops.is_empty() {
            return vec!["/* neg: no operand */".into()];
        }
        let val = fmt_operand_read(&ops[0]);
        let mut out = Vec::new();
        if preserve_carry || self.needs_cf {
            out.push(format!("_cf = (int)(({val}) != 0);"));
        }
        out.push(fmt_operand_write(&ops[0], &format!("(uint32_t)(0u - (uint32_t)({val}))")));
        out.push(self.result_snapshot(ops, "neg", false));
        out
    }

    /// _lift_not.
    pub(crate) fn lift_not(&self, ops: &[Operand]) -> Vec<String> {
        if ops.is_empty() {
            return vec!["/* not: no operand */".into()];
        }
        let val = fmt_operand_read(&ops[0]);
        vec![fmt_operand_write(&ops[0], &format!("~{val}"))]
    }
}
