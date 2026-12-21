//! lifter.py's block-level lifting: lift_basic_block with its flag
//! tracking, try_match_cmp_jcc and publish_flags.

use crate::arith::normalise_zero_test;
use crate::cond;
use std::cell::RefCell;
use std::collections::HashMap;
use crate::control::emit_cond_goto;
use crate::dispatch::is_cond_jump;
use crate::fmt::{fmt_operand_read, fmt_operand_write, has_xmm_operand};
use crate::fpu::{fcmov_jcc, fcmov_statement};
use crate::insn::{Insn, Operand};
use crate::lifter::{sse_cmp_named, Lifter};

type Cond = Option<(String, String)>;

thread_local! {
    /// The replay's --oracle: recorded _make_condition results, so the
    /// block code can be checked apart from cond.rs.
    static ORACLE: RefCell<Option<HashMap<String, Cond>>> = const { RefCell::new(None) };
}

fn oracle_key(jcc: &str, setter: &str, ops: &[Operand]) -> String {
    format!("{jcc}|{setter}|{ops:?}")
}

/// Turn the oracle on (replay --oracle) and add one recorded result.
pub fn oracle_insert(jcc: &str, setter: &str, ops: &[Operand], out: Cond) {
    ORACLE.with(|o| {
        o.borrow_mut().get_or_insert_with(HashMap::new).insert(oracle_key(jcc, setter, ops), out);
    });
}

fn make_condition(jcc: &str, setter: &str, ops: &[Operand]) -> Cond {
    let hit = ORACLE.with(|o| o.borrow().as_ref().map(|m| m.get(&oracle_key(jcc, setter, ops)).cloned()));
    match hit {
        None => cond::make_condition(jcc, setter, ops),
        Some(Some(c)) => c,
        Some(None) => panic!("oracle has no _make_condition({jcc}, {setter}, {ops:?})"),
    }
}

/// A block's flag state: the tracked setter and its operands.
pub type FlagState = Option<(String, Vec<Operand>)>;

pub(crate) const FLAG_SETTERS: &[&str] = &["adc", "add", "and", "cmp", "comisd", "comiss", "dec", "imul", "inc", "mul", "neg", "or", "sar", "sbb", "shl", "shr", "sub", "test", "ucomisd", "ucomiss", "xor"];
pub(crate) const EFLAGS_SETTERS: &[&str] = &["bsf", "bsr", "bt", "btc", "btr", "bts", "cmpxchg", "cmpxchg8b", "rcl", "rcr", "rol", "ror", "shld", "shrd", "xadd"];
pub(crate) const FLAGS_UNDEFINED: &[&str] = &["div", "idiv", "rdtsc"];
pub(crate) const EFLAGS_PRESERVE: &[&str] = &["addpd", "addps", "addsd", "addss", "andnps", "andps", "bswap", "call", "cbw", "cdq", "cld", "cli", "cmpeqss", "cmpleps", "cmpltss", "cmpneqps", "cmpneqss", "cmpps", "cmpsd", "cmpss", "cpuid", "cvtps2dq", "cvtps2pi", "cvtsd2si", "cvtsd2ss", "cvtsi2sd", "cvtsi2ss", "cvtss2sd", "cvtss2si", "cvttps2dq", "cvttps2pi", "cvttsd2si", "cvttss2si", "cwd", "cwde", "divpd", "divps", "divsd", "divss", "emms", "int", "int3", "lahf", "ldmxcsr", "lea", "leave", "ljmp", "lodsb", "lodsd", "lodsw", "loop", "loope", "loopne", "maskmovq", "maxps", "maxsd", "maxss", "minps", "minsd", "minss", "mov", "movapd", "movaps", "movd", "movhlps", "movhps", "movlhps", "movlps", "movmskps", "movntq", "movq", "movsb", "movsd", "movss", "movsw", "movsx", "movupd", "movups", "movzx", "mulpd", "mulps", "mulsd", "mulss", "nop", "not", "orps", "packssdw", "packsswb", "packuswb", "paddb", "paddd", "paddq", "paddsb", "paddsw", "paddusb", "paddusw", "paddw", "pand", "pandn", "pavgb", "pavgw", "pcmpeqb", "pcmpeqd", "pcmpeqw", "pcmpgtb", "pcmpgtd", "pcmpgtw", "pextrw", "pinsrw", "pmaddwd", "pmaxsw", "pmaxub", "pminsw", "pminub", "pmovmskb", "pmulhuw", "pmulhw", "pmullw", "pop", "popad", "popal", "por", "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2", "psadbw", "pshufd", "pshufhw", "pshuflw", "pshufw", "pslld", "psllq", "psllw", "psrad", "psraw", "psrld", "psrlq", "psrlw", "psubb", "psubd", "psubsb", "psubsw", "psubusb", "psubusw", "psubw", "punpckhbw", "punpckhdq", "punpckhqdq", "punpckhwd", "punpcklbw", "punpckldq", "punpcklqdq", "punpcklwd", "push", "pushad", "pushal", "pushfd", "pxor", "rcpps", "rcpss", "ret", "rsqrtps", "rsqrtss", "sfence", "sgdt", "shufps", "sqrtps", "sqrtsd", "sqrtss", "std", "sti", "stmxcsr", "stosb", "stosd", "stosw", "subpd", "subps", "subsd", "subss", "unpckhps", "unpcklps", "wait", "wbinvd", "xchg", "xorps"];
pub(crate) const BARE_STRING_COMPARES: &[&str] = &["cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd"];
const SETCC: &[&str] = &[
    "sete", "setne", "setb", "setae", "setbe", "seta", "setl", "setge", "setle", "setg", "sets",
    "setns", "setp", "setnp", "setpe", "setpo", "seto", "setno",
];
const CMOVCC: &[&str] = &[
    "cmove", "cmovne", "cmovb", "cmovae", "cmovbe", "cmova", "cmovl", "cmovge", "cmovle", "cmovg",
    "cmovs", "cmovns", "cmovp", "cmovnp", "cmovpe", "cmovpo", "cmovo", "cmovno",
];
const FPU_COMPARE_TO_EFLAGS: &[&str] = &["fcompi", "fcomip", "fucomi", "fucompi", "fucomip", "fcomi"];

fn is_branch(i: &Insn) -> bool {
    i.mnemonic == "jmp" || is_cond_jump(&i.mnemonic)
}

fn is_ret(i: &Insn) -> bool {
    matches!(i.mnemonic.as_str(), "ret" | "retn" | "retf")
}

/// _is_rep_compare: REPE/REPNE CMPS or SCAS.
pub(crate) fn is_rep_compare(insn: &Insn) -> bool {
    if !insn.mnemonic.starts_with("rep") {
        return false;
    }
    let text = format!("{} {}", insn.mnemonic, insn.op_str);
    BARE_STRING_COMPARES.iter().any(|f| text.contains(f))
}

/// _make_setcc_value / _make_cmovcc_cond: the condition of "j" + the
/// mnemonic's tail.
fn cc_value(tail: &str, setter: &str, ops: &[Operand]) -> Option<String> {
    make_condition(&format!("j{tail}"), setter, ops).map(|c| c.0)
}

/// publish_flags: write the tracked setter's CF/PF/ZF/SF/OF into g_eflags.
pub fn publish_flags(state: Option<(&str, &[Operand])>, note: &str) -> Vec<String> {
    let Some((setter, ops)) = state else { return vec![] };
    if setter == "eflags" {
        return vec![];
    }
    let mut mask = 0u32;
    let mut bits = Vec::new();
    for (condition, bit) in [("jb", 1u32), ("jp", 4), ("je", 0x40), ("js", 0x80), ("jo", 0x800)] {
        if let Some((value, _)) = make_condition(condition, setter, ops) {
            mask |= bit;
            bits.push(format!("(({value}) ? 0x{bit:X}u : 0u)"));
        }
    }
    if bits.is_empty() {
        return vec![];
    }
    vec![format!("g_eflags = (g_eflags & ~0x{mask:X}u) | {}; /* {note} */", bits.join(" | "))]
}

/// try_match_cmp_jcc: a cmp/test fused with the jcc after it.
pub fn try_match_cmp_jcc(insns: &[Insn], idx: usize, lifter: &mut Lifter) -> Option<(String, usize)> {
    if idx + 1 >= insns.len() {
        return None;
    }
    let (first, second) = (&insns[idx], &insns[idx + 1]);
    if !matches!(first.mnemonic.as_str(), "cmp" | "test") || !is_cond_jump(&second.mnemonic) {
        return None;
    }
    if first.operands.len() < 2 {
        return None;
    }
    let (setter, ops) = normalise_zero_test(&first.mnemonic, &first.operands);
    let (cond_expr, desc) = make_condition(&second.mnemonic, &setter, &ops)?;
    Some((emit_cond_goto(&cond_expr, &second.mnemonic, &desc, second.jump_target, lifter), 2))
}

/// lift_basic_block: a block's statements and the flag state it leaves.
pub fn lift_basic_block(lifter: &mut Lifter, insns: &[Insn], flag_state: FlagState) -> (Vec<String>, FlagState) {
    let mut stmts: Vec<String> = Vec::new();
    let (mut setter, mut fops): (Option<String>, Vec<Operand>) = match flag_state {
        Some((s, o)) => (Some(s), o),
        None => (None, vec![]),
    };
    // What stc/clc/cmc replaced.
    let mut cf_only_over: Option<String> = None;
    let mut i = 0;
    while i < insns.len() {
        let curr = &insns[i];
        let m = curr.mnemonic.as_str();
        let st = setter.as_deref().map(|s| (s, fops.as_slice()));

        if lifter.flag_publish_sites.contains(&curr.address) {
            stmts.extend(publish_flags(st, "flags across call boundary"));
        }

        let fused = if i + 1 < insns.len() && lifter.flag_publish_sites.contains(&insns[i + 1].address) {
            None
        } else {
            try_match_cmp_jcc(insns, i, lifter)
        };
        if let Some((stmt, consumed)) = fused {
            let flag_insn = &insns[i];
            let (s, o) = normalise_zero_test(&flag_insn.mnemonic, &flag_insn.operands);
            setter = Some(s);
            fops = o;
            if matches!(flag_insn.mnemonic.as_str(), "cmp" | "test") && flag_insn.operands.len() >= 2 {
                stmts.extend(lifter.snapshot_flags(flag_insn, &fops, setter.as_deref().unwrap()));
            }
            stmts.push(stmt);
            i += consumed;
            continue;
        }

        if m == "jecxz" || m == "jcxz" {
            stmts.extend(lifter.lift_jcc(curr).expect("jcc"));
            i += 1;
            continue;
        }

        if matches!(m, "loop" | "loope" | "loopne") {
            let mut zf_expr = None;
            if m != "loop" {
                if let Some((s, o)) = st {
                    zf_expr = make_condition(if m == "loope" { "je" } else { "jne" }, s, o).map(|c| c.0);
                }
            }
            stmts.extend(lifter.lift_loop(curr, zf_expr.as_deref()));
            i += 1;
            continue;
        }

        if m == "lahf" {
            if let Some((s, o)) = st {
                let mut bits = Vec::new();
                for (jcc, bit) in [("js", 0x80u32), ("je", 0x40), ("jp", 0x04), ("jb", 0x01)] {
                    if let Some((probe, _)) = make_condition(jcc, s, o) {
                        bits.push(format!("(({probe}) ? 0x{bit:02X}u : 0u)"));
                    }
                }
                bits.push("0x02u".into());
                stmts.push(format!("eax = (eax & 0xFFFF00FFu) | ((uint32_t)({}) << 8); /* lahf ({s}) */", bits.join(" | ")));
                i += 1;
                continue;
            }
        }

        if m == "pushfd" {
            if let Some((s, o)) = st {
                stmts.extend(publish_flags(st, "flags for pushfd"));
                let in_eflags = s == "eflags" || (s == "__cf_only" && cf_only_over.as_deref() == Some("eflags"));
                let missing: Vec<&str> = [("jb", "CF"), ("jp", "PF"), ("je", "ZF"), ("js", "SF"), ("jo", "OF")]
                    .iter()
                    .filter(|(jcc, _)| !in_eflags && make_condition(jcc, s, o).is_none())
                    .map(|(_, name)| *name)
                    .collect();
                if !missing.is_empty() {
                    let source = if s == "__cf_only" { "stc/clc/cmc" } else { s };
                    lifter.unimplemented.entry("pushfd (flags)".into()).or_default().push(curr.address);
                    stmts.push(format!(
                        "RECOMP_UNIMPL(\"pushfd: {} not rebuilt after {source}, kept from g_eflags\", 0x{:08X}u);",
                        missing.join(","),
                        curr.address
                    ));
                }
            } else {
                stmts.push("/* pushfd: no tracked flag setter, pushes g_eflags as last written */".into());
            }
        }

        if is_cond_jump(m) {
            if let Some((s, o)) = st {
                if let Some((cond_expr, desc)) = make_condition(m, s, o) {
                    stmts.push(emit_cond_goto(&cond_expr, m, &desc, curr.jump_target, lifter));
                    i += 1;
                    continue;
                }
            }
        }

        if SETCC.contains(&m) && !curr.operands.is_empty() {
            if let Some((s, o)) = st {
                if let Some(cond) = cc_value(&m[3..], s, o) {
                    stmts.push(fmt_operand_write(&curr.operands[0], &format!("({cond}) ? 1 : 0")) + &format!(" /* {m} */"));
                    i += 1;
                    continue;
                }
            }
        }

        if CMOVCC.contains(&m) && curr.operands.len() >= 2 {
            if let Some((s, o)) = st {
                if let Some(cond) = cc_value(&m[4..], s, o) {
                    let src = fmt_operand_read(&curr.operands[1]);
                    stmts.push(format!("if ({cond}) ") + &fmt_operand_write(&curr.operands[0], &src) + &format!(" /* {m} */"));
                    i += 1;
                    continue;
                }
            }
        }

        if m == "sahf" {
            let overflow = st.and_then(|(s, o)| make_condition("jo", s, o));
            stmts.push(format!(
                "_fb = ({}) != 0; /* SAHF preserves OF */",
                overflow.as_ref().map(|c| c.0.as_str()).unwrap_or("0")
            ));
        }

        if let (Some(jcc), Some((s, o))) = (fcmov_jcc(m), st) {
            if let Some((cond, _)) = make_condition(jcc, s, o) {
                stmts.push(fcmov_statement(curr, &cond));
                i += 1;
                continue;
            }
        }

        let results = if m == "neg" && !curr.lock {
            // Keep neg's carry for an sbb/adc past flag-preserving
            // instructions.
            let mut j = i + 1;
            while j < insns.len()
                && EFLAGS_PRESERVE.contains(&insns[j].mnemonic.as_str())
                && !is_branch(&insns[j])
                && insns[j].mnemonic != "call"
                && !is_ret(&insns[j])
            {
                j += 1;
            }
            let preserve = j < insns.len() && matches!(insns[j].mnemonic.as_str(), "sbb" | "adc");
            lifter.lift_neg(&curr.operands, preserve)
        } else {
            let r = lifter.lift_instruction(curr).expect("every handler is ported");
            // A zero-count REPE/REPNE compare keeps the incoming ZF.
            if is_rep_compare(curr) {
                if let Some((s, o)) = st {
                    if let Some((zf, _)) = make_condition("je", s, o) {
                        stmts.push(format!("_flags = ({zf}) ? 1 : 0; /* ZF in: a zero count keeps it */"));
                    }
                }
            }
            r
        };
        stmts.extend(results);

        // Track flag-setting instructions.
        if BARE_STRING_COMPARES.contains(&m) && !has_xmm_operand(&curr.operands) {
            setter = Some(m.into());
            fops = curr.operands.clone();
        } else if sse_cmp_named(m).is_some() {
            // SSE compares write a mask, not EFLAGS.
        } else if FLAG_SETTERS.contains(&m) {
            let (s, o) = normalise_zero_test(m, &curr.operands);
            setter = Some(s);
            fops = o;
        } else if matches!(m, "stc" | "clc" | "cmc") {
            if setter.as_deref() != Some("__cf_only") {
                cf_only_over = setter.clone();
            }
            setter = Some("__cf_only".into());
            fops = vec![];
        } else if m == "popfd" {
            setter = Some("eflags".into());
            fops = vec![];
        } else if FLAGS_UNDEFINED.contains(&m) {
            setter = None;
            fops = vec![];
        } else if m == "lock xadd" || m == "lock cmpxchg" {
            setter = Some(m[5..].into());
            fops = curr.operands.clone();
        } else if EFLAGS_SETTERS.contains(&m) {
            let (s, o) = normalise_zero_test(m, &curr.operands);
            setter = Some(s);
            fops = o;
        } else if m == "call" {
            setter = Some("eflags".into());
            fops = vec![];
            if lifter.needs_cf && lifter.flag_live_returns.contains(&curr.address) {
                stmts.push("_cf = g_eflags & 1u; /* callee carry */".into());
            }
        } else if EFLAGS_PRESERVE.contains(&m) {
        } else if FPU_COMPARE_TO_EFLAGS.contains(&m) || m == "sahf" {
            setter = Some(m.into());
            fops = curr.operands.clone();
        } else if m.starts_with('f') || m.starts_with("cmov") || m.starts_with('j') || m.starts_with("set") {
        } else if m.starts_with("rep") {
            // repe cmps / repne scas set the flags; rep movs/stos keep them.
            let rest = curr.op_str.trim();
            if BARE_STRING_COMPARES.iter().any(|f| m.contains(f) || rest.contains(f)) {
                setter = Some(m.into());
                fops = curr.operands.clone();
            }
        } else {
            setter = None;
            fops = vec![];
        }
        i += 1;
    }
    let out = setter.map(|s| (s, fops));
    (stmts, out)
}
