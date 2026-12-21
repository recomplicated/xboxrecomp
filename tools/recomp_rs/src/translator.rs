//! tools/recomp/translator.py: `FunctionTranslator.translate_function` and
//! what it reaches (flag plan, CFG census, block emission, post-passes).
//!
//! The translator's state is loaded from a snapshot (`StateRow`, see
//! record.py's `jsonable`). Python sets whose iteration order could reach the
//! output are iterated in ascending order here; see the report notes.

use crate::block::{
    is_rep_compare, lift_basic_block, publish_flags, FlagState, EFLAGS_PRESERVE, EFLAGS_SETTERS,
    FLAGS_UNDEFINED, FLAG_SETTERS,
};
use crate::cond::make_condition;
use crate::ctx::{Section, TitleCtx};
use crate::decode::{build_basic_blocks, BasicBlock, Disassembler};
use crate::fmt::operand_width;
use crate::function_split::split_function;
use crate::insn::{Insn, OpType, Operand};
use crate::lifter::Lifter;
use crate::names::func_ident;
use regex::Regex;
use serde::de::{MapAccess, Visitor};
use serde::{Deserialize, Deserializer};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;
use std::sync::LazyLock;

// ---------------------------------------------------------------- tables

const CF_TRACKED: &[&str] = &["add", "sub", "adc", "sbb", "shl", "shr", "sar"];
const BT_MODIFY: &[&str] = &["bts", "btr", "btc"];
const ZF_FROM_DEST: &[&str] = &[
    "sub", "add", "and", "or", "xor", "inc", "dec", "neg", "adc", "sbb", "shl", "shr", "sar",
];
const RESULT_SNAPSHOT_SETTERS: &[&str] = &[
    "and", "or", "xor", "adc", "sbb", "neg", "shl", "sal", "shr", "sar", "shld", "shrd", "add",
    "sub", "xadd",
];
/// lifter.py's _EFLAGS_PRESERVE (same list as block.rs, which keeps it private).

const SSE_COMPARES: &[&str] = &["comiss", "ucomiss", "comisd", "ucomisd"];
const FPU_COMPARES: &[&str] = &["fcomi", "fcomip", "fcompi", "fucomi", "fucomip", "fucompi"];
const STRING_COMPARES: &[&str] = &["cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd"];
const FLAG_WRITERS: &[&str] = &[
    "add", "sub", "cmp", "test", "and", "or", "xor", "inc", "dec", "neg", "shl", "sal", "shr",
    "sar", "mul", "imul", "bsf", "bsr", "bt", "bts", "btr", "btc", "cmpxchg", "xadd", "popf",
    "popfd", "sahf", "comiss", "ucomiss", "comisd", "ucomisd", "fcomi", "fcomip", "fucomi",
    "fucomip",
];

/// _CARRY, _OTHER_FLAGS, _ALL_FLAGS as bit sets.
const CARRY: u8 = 1;
const OTHER_FLAGS: u8 = 2;
const ALL_FLAGS: u8 = 3;

const POLL_OK: &[&str] = &[
    "mov", "movzx", "movsx", "test", "cmp", "and", "or", "xor", "add", "sub", "inc", "dec", "neg",
    "not", "shl", "shr", "sar", "lea", "nop", "pause",
];

const FP_STACK_MACROS: &[&str] = &[
    "    #define fp_push(v) do { double _fp_value = (v); \\",
    "        g_fp_top = (g_fp_top + 7u) & 7u; \\",
    "        g_fp_stack[g_fp_top] = _fp_value; } while (0)",
    "    #define fp_pop() (g_fp_top = (g_fp_top + 1u) & 7u)",
    "    #define fp_top() g_fp_stack[g_fp_top]",
    "    #define fp_st(i) g_fp_stack[(g_fp_top + (i)) & 7u]",
    "    #define fp_st1() fp_st(1)",
];
const FP_STACK_UNDEFS: &[&str] = &[
    "    #undef fp_push",
    "    #undef fp_pop",
    "    #undef fp_top",
    "    #undef fp_st",
    "    #undef fp_st1",
];

/// _FULL_REG: sub-register name -> its full register.
fn full_reg(r: &str) -> Option<&'static str> {
    Some(match r {
        "eax" | "ax" | "al" | "ah" => "eax",
        "ecx" | "cx" | "cl" | "ch" => "ecx",
        "edx" | "dx" | "dl" | "dh" => "edx",
        "ebx" | "bx" | "bl" | "bh" => "ebx",
        "esi" | "si" | "sil" => "esi",
        "edi" | "di" | "dil" => "edi",
        "ebp" | "bp" | "bpl" => "ebp",
        "esp" | "sp" | "spl" => "esp",
        _ => return None,
    })
}

static REG_TOKEN: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(r"\b(e?[abcd]x|[abcd][lh]|e?[sd]il?|e?[sb]pl?|xmm\d|MEM\w*|LO8|HI8)\b").unwrap()
});
static BACK_EDGE_GOTO: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"goto loc_([0-9A-Fa-f]{8});").unwrap());
static LOC_LABEL: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^loc_[0-9A-Fa-f]+:").unwrap());
static LOC_LABEL_CAP: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"^(loc_[0-9A-Fa-f]+):").unwrap());
static GOTO_LOC: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"goto (loc_[0-9A-Fa-f]+);").unwrap());

// ------------------------------------------------------- Python str helpers

/// str.isspace for one char (adds \x1c-\x1f to Rust's White_Space).
fn is_py_space(c: char) -> bool {
    c.is_whitespace() || ('\x1c'..='\x1f').contains(&c)
}
/// str.strip().
fn py_strip(s: &str) -> &str {
    s.trim_matches(is_py_space)
}
/// str.lstrip().
fn py_lstrip(s: &str) -> &str {
    s.trim_start_matches(is_py_space)
}

/// int(s, 0): None where Python raises ValueError.
fn py_int0(s: &str) -> Option<i128> {
    let t = py_strip(s);
    let (neg, rest) = match t.chars().next() {
        Some('-') => (true, &t[1..]),
        Some('+') => (false, &t[1..]),
        _ => (false, t),
    };
    let lower = rest.to_ascii_lowercase();
    let (radix, digits) = if let Some(r) = lower.strip_prefix("0x") {
        (16, r.to_string())
    } else if let Some(r) = lower.strip_prefix("0o") {
        (8, r.to_string())
    } else if let Some(r) = lower.strip_prefix("0b") {
        (2, r.to_string())
    } else {
        (10, lower.clone())
    };
    // Single underscores between digits (or right after a prefix) are legal.
    if digits.is_empty() || digits.ends_with('_') || digits.contains("__") {
        return None;
    }
    if digits.starts_with('_') && radix == 10 {
        return None;
    }
    let clean: String = digits.chars().filter(|&c| c != '_').collect();
    if clean.is_empty() || !clean.chars().all(|c| c.is_digit(radix)) {
        return None;
    }
    if radix == 10 && clean.len() > 1 && clean.starts_with('0') && !clean.chars().all(|c| c == '0')
    {
        return None;
    }
    let v = i128::from_str_radix(&clean, radix).ok()?;
    Some(if neg { -v } else { v })
}

// -------------------------------------------------------------- flag states

fn op_eq(a: &Operand, b: &Operand) -> bool {
    a.ty == b.ty
        && a.reg == b.reg
        && a.imm == b.imm
        && a.mem_base == b.mem_base
        && a.mem_index == b.mem_index
        && a.mem_scale == b.mem_scale
        && a.mem_disp == b.mem_disp
        && a.mem_size == b.mem_size
        && a.mem_seg == b.mem_seg
}

/// Python `==` of two flag states (setter, operands) or None.
pub fn state_eq(a: &FlagState, b: &FlagState) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some((s1, o1)), Some((s2, o2))) => {
            s1 == s2 && o1.len() == o2.len() && o1.iter().zip(o2).all(|(x, y)| op_eq(x, y))
        }
        _ => false,
    }
}

/// `(_operand_width(a) or _operand_width(b))`.
fn width_or(a: &Operand, b: &Operand) -> Option<i64> {
    operand_width(a).filter(|&w| w != 0).or_else(|| operand_width(b))
}

/// _merge_flag_states.
pub fn merge_flag_states(states: &[&FlagState]) -> FlagState {
    if states.is_empty() || states.iter().any(|s| s.as_ref().is_none_or(|st| st.0.is_empty())) {
        return None;
    }
    let first = states[0];
    if states[1..].iter().all(|s| state_eq(s, first)) {
        return first.clone();
    }
    let f = first.as_ref().unwrap();
    for family in [SSE_COMPARES, FPU_COMPARES] {
        if states.iter().all(|s| family.contains(&s.as_ref().unwrap().0.as_str())) {
            return first.clone();
        }
    }
    if (f.0 == "cmp" || f.0 == "test") && f.1.len() == 2 {
        let width = width_or(&f.1[0], &f.1[1]);
        for s in &states[1..] {
            let (kind, ops) = s.as_ref().unwrap();
            if *kind != f.0 || ops.len() != 2 {
                return None;
            }
            if width_or(&ops[0], &ops[1]) != width {
                return None;
            }
        }
        return first.clone();
    }
    merge_zero_flag(states)
}

/// _merge_zero_flag.
pub fn merge_zero_flag(states: &[&FlagState]) -> FlagState {
    let mut dests: BTreeSet<String> = BTreeSet::new();
    for s in states {
        let (setter, ops) = s.as_ref().unwrap();
        if !ZF_FROM_DEST.contains(&setter.as_str()) || ops.is_empty() {
            return None;
        }
        let op = &ops[0];
        if op.ty != OpType::Reg || op.reg_name().is_empty() {
            return None;
        }
        dests.insert(op.reg_name().to_string());
    }
    if dests.len() != 1 {
        return None;
    }
    let first_ops = &states[0].as_ref().unwrap().1;
    Some(("__zf_from_dest".to_string(), vec![first_ops[0].clone()]))
}

/// _incoming_flag_state.
pub fn incoming_flag_state(
    sources: &[u32],
    known: &HashMap<u32, FlagState>,
    is_entry: bool,
    caller_flags: bool,
) -> FlagState {
    if is_entry && caller_flags {
        let eflags: FlagState = Some(("eflags".to_string(), vec![]));
        let mut states: Vec<&FlagState> = vec![&eflags];
        states.extend(sources.iter().filter_map(|p| known.get(p)));
        return merge_flag_states(&states);
    }
    if is_entry || sources.is_empty() {
        return None;
    }
    if !sources.iter().all(|p| known.contains_key(p)) {
        return None;
    }
    let states: Vec<&FlagState> = sources.iter().map(|p| &known[p]).collect();
    merge_flag_states(&states)
}

/// _edge_flag_plan: (consumer mnemonic, [(predecessor, condition)]) or None.
/// `known` answers `known.get(p)`; None for an absent or None state.
pub fn edge_flag_plan<'a>(
    insns: &[Insn],
    sources: &[Option<u32>],
    known: &dyn Fn(Option<u32>) -> Option<&'a (String, Vec<Operand>)>,
) -> Option<(String, Vec<(Option<u32>, String)>)> {
    if sources.is_empty() || !sources.iter().all(|&p| known(p).is_some()) {
        return None;
    }
    let mut consumer: Option<&Insn> = None;
    let mut before = 0;
    for insn in insns {
        let m = insn.mnemonic.as_str();
        if insn.is_cond_jump() {
            if matches!(m, "jecxz" | "jcxz" | "loop" | "loope" | "loopne" | "loopz" | "loopnz") {
                return None;
            }
            consumer = Some(insn);
            break;
        }
        if m.starts_with("set") || m.starts_with("cmov") {
            consumer = Some(insn);
            break;
        }
        if EFLAGS_PRESERVE.contains(&m) && !insn.is_branch() && !insn.is_call() && !insn.is_ret() {
            before += 1;
            continue;
        }
        return None;
    }
    let consumer = consumer?;
    let m = consumer.mnemonic.as_str();
    let mut conds = Vec::new();
    for &p in sources {
        let (setter, ops) = known(p).unwrap();
        let c = if consumer.is_cond_jump() {
            make_condition(m, setter, ops).map(|r| r.0)
        } else if let Some(cc) = m.strip_prefix("set") {
            make_condition(&format!("j{cc}"), setter, ops).map(|r| r.0)
        } else {
            make_condition(&format!("j{}", &m[4..]), setter, ops).map(|r| r.0)
        };
        let c = c.filter(|c| !c.is_empty())?;
        if before > 0 && REG_TOKEN.is_match(&c) {
            return None;
        }
        conds.push((p, c));
    }
    Some((m.to_string(), conds))
}

// ------------------------------------------------------------ line passes

fn is_safe_icall(line: &str) -> bool {
    ["RECOMP_ICALL_SAFE", "RECOMP_ICALL_SAFE_AT", "RECOMP_ICALL_SAFE_CC", "RECOMP_ICALL_SAFE_AT_CC"]
        .iter()
        .any(|n| line.contains(&format!("{n}(")))
}

/// _fixup_icall_esp_save.
pub fn fixup_icall_esp_save(lines: Vec<String>) -> Vec<String> {
    let saves: Vec<String> = ["ebx", "esi", "edi", "ebp"]
        .iter()
        .filter(|reg| {
            let push = format!("PUSH32(esp, {reg})");
            let pop = format!("POP32(esp, {reg})");
            let pushes = lines.iter().filter(|l| l.contains(&push)).count();
            let pops = lines.iter().filter(|l| l.contains(&pop)).count();
            0 < pushes && pushes <= pops
        })
        .map(|reg| format!("PUSH32(esp, {reg})"))
        .collect();
    let icall_indices: Vec<usize> =
        lines.iter().enumerate().filter(|(_, l)| is_safe_icall(l)).map(|(i, _)| i).collect();
    if icall_indices.is_empty() {
        return lines;
    }
    let mut insert_before: HashSet<usize> = HashSet::new();
    for &icall_idx in &icall_indices {
        let mut first_push_idx = icall_idx;
        let mut j = icall_idx as i64 - 1;
        while j >= 0 {
            let stripped = py_strip(&lines[j as usize]);
            if stripped.is_empty() {
                j -= 1;
                continue;
            }
            if stripped.contains("/* call 0x") {
                break;
            }
            if saves.iter().any(|s| stripped.starts_with(s.as_str())) {
                break;
            }
            if stripped.starts_with("PUSH32(esp,") {
                first_push_idx = j as usize;
                j -= 1;
                continue;
            }
            if LOC_LABEL.is_match(stripped)
                || stripped.contains("goto ")
                || stripped.contains("RECOMP_ICALL")
                || stripped.contains("return;")
                || stripped.starts_with("if (")
                || stripped.starts_with("POP32(")
            {
                break;
            }
            j -= 1;
        }
        insert_before.insert(first_push_idx);
    }
    let mut result = Vec::with_capacity(lines.len() + insert_before.len() * 2);
    for (i, line) in lines.into_iter().enumerate() {
        let indent = line[..line.len() - py_lstrip(&line).len()].to_string();
        if insert_before.contains(&i) {
            result.push(format!("{indent}{{ uint32_t _icall_esp = g_esp;"));
        }
        let safe = is_safe_icall(&line);
        result.push(line);
        if safe {
            result.push(format!("{indent}}}"));
        }
    }
    result
}

/// _flags_read: the parts of ALL_FLAGS an instruction reads.
fn flags_read(insn: &Insn) -> u8 {
    let m = insn.mnemonic.as_str();
    if matches!(m, "adc" | "sbb" | "rcl" | "rcr" | "cmc" | "salc") {
        return CARRY;
    }
    if matches!(m, "pushf" | "pushfd" | "lahf") {
        return ALL_FLAGS;
    }
    if m == "into" {
        return OTHER_FLAGS;
    }
    let cc: &str = if insn.is_cond_jump() {
        if matches!(m, "loop" | "jecxz" | "jcxz") {
            return 0;
        }
        if m.starts_with("loop") { &m[4..] } else { &m[1..] }
    } else if m.starts_with("fcmov") {
        &m[5..]
    } else if m.starts_with("cmov") {
        &m[4..]
    } else if m.starts_with("set") {
        &m[3..]
    } else {
        return 0;
    };
    match cc {
        "b" | "nae" | "c" | "ae" | "nb" | "nc" => CARRY,
        "be" | "na" | "a" | "nbe" => ALL_FLAGS,
        _ => OTHER_FLAGS,
    }
}

/// _is_rep_compare (lifter.py).
/// _poll_address.
pub fn poll_address(bb: &BasicBlock) -> Option<String> {
    let insns = &bb.instructions;
    let last = insns.last()?;
    if insns.len() < 2 || !last.is_cond_jump() || last.jump_target != Some(bb.start) {
        return None;
    }
    if matches!(last.mnemonic.as_str(), "loop" | "loope" | "loopne" | "jcxz" | "jecxz") {
        return None;
    }
    let mut first: Option<&Operand> = None;
    let mut written: HashSet<String> = HashSet::new();
    for insn in &insns[..insns.len() - 1] {
        if !POLL_OK.contains(&insn.mnemonic.as_str()) || insn.lock {
            return None;
        }
        for (k, op) in insn.operands.iter().enumerate() {
            if op.ty != OpType::Mem {
                continue;
            }
            if op.mem_seg.as_deref().is_some_and(|s| !s.is_empty()) {
                return None;
            }
            if k == 0 && !matches!(insn.mnemonic.as_str(), "test" | "cmp") {
                return None;
            }
            if insn.mnemonic != "lea" && first.is_none() {
                first = Some(op);
            }
        }
        for r in &insn.regs_written {
            written.insert(full_reg(r).map(String::from).unwrap_or_else(|| r.clone()));
        }
    }
    let first = first?;
    let base = first.mem_base.as_deref().filter(|s| !s.is_empty());
    let index = first.mem_index.as_deref().filter(|s| !s.is_empty());
    if base.is_some_and(|b| full_reg(b).is_none()) || index.is_some_and(|i| full_reg(i).is_none()) {
        return None;
    }
    if [first.mem_base.as_deref(), first.mem_index.as_deref()]
        .into_iter()
        .flatten()
        .any(|r| written.contains(r))
    {
        return None;
    }
    let mut parts: Vec<String> = Vec::new();
    if let Some(b) = base {
        parts.push(b.to_string());
    }
    if let Some(i) = index {
        parts.push(format!("{} * {}u", i, first.mem_scale));
    }
    let disp = (first.mem_disp & 0xFFFF_FFFF) as u32;
    if disp != 0 || parts.is_empty() {
        parts.push(format!("0x{disp:X}u"));
    }
    Some(format!("(uint32_t)({})", parts.join(" + ")))
}

/// _mark_back_edges.
pub fn mark_back_edges(bb: &BasicBlock, stmts: Vec<String>) -> Vec<String> {
    let va = bb.instructions.last().map_or(bb.start, |i| i.address);
    let poll = poll_address(bb);
    stmts
        .into_iter()
        .map(|stmt| {
            if !stmt.contains("goto loc_") {
                return stmt;
            }
            BACK_EDGE_GOTO
                .replace_all(&stmt, |c: &regex::Captures| {
                    let target = u32::from_str_radix(&c[1], 16).unwrap();
                    if target > bb.start {
                        return c[0].to_string();
                    }
                    match (&poll, target == bb.start) {
                        (Some(p), true) => {
                            format!("{{ RECOMP_POLL_EDGE(0x{va:08X}u, {p}); goto loc_{target:08X}; }}")
                        }
                        _ => format!("{{ RECOMP_BACK_EDGE(0x{va:08X}u); goto loc_{target:08X}; }}"),
                    }
                })
                .into_owned()
        })
        .collect()
}

// ---------------------------------------------------------- snapshot rows

/// A JSON object as an ordered list (func_db keeps its insertion order).
pub struct MapVec<T>(pub Vec<(u32, T)>);

impl<'de, T: Deserialize<'de>> Deserialize<'de> for MapVec<T> {
    fn deserialize<D: Deserializer<'de>>(d: D) -> Result<Self, D::Error> {
        struct V<T>(std::marker::PhantomData<T>);
        impl<'de, T: Deserialize<'de>> Visitor<'de> for V<T> {
            type Value = MapVec<T>;
            fn expecting(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result {
                f.write_str("a map")
            }
            fn visit_map<A: MapAccess<'de>>(self, mut m: A) -> Result<MapVec<T>, A::Error> {
                let mut out = Vec::with_capacity(m.size_hint().unwrap_or(0));
                while let Some((k, v)) = m.next_entry::<u32, T>()? {
                    out.push((k, v));
                }
                Ok(MapVec(out))
            }
        }
        d.deserialize_map(V(std::marker::PhantomData))
    }
}

/// The parts of a func_db entry the translator reads.
#[derive(Debug, Clone, Default, Deserialize)]
pub struct FuncInfo {
    #[serde(default)]
    pub name: Option<String>,
    #[serde(default)]
    pub end: Option<i64>,
    #[serde(default)]
    pub size: Option<i64>,
    #[serde(default)]
    pub wrapper_name: Option<String>,
    // The rest of functions.json's entry, kept for discovery (tools/recomp
    // BatchTranslator): `_addr`, `start`, `section`, ...
    #[serde(rename = "_addr", default)]
    pub addr: Option<i64>,
    #[serde(default)]
    pub start: Option<String>,
    #[serde(default)]
    pub section: Option<String>,
    #[serde(default)]
    pub confidence: Option<f64>,
    #[serde(default)]
    pub detection_method: Option<String>,
    #[serde(default)]
    pub num_instructions: Option<i64>,
    #[serde(default)]
    pub has_prologue: Option<bool>,
    /// Hex strings (functions.json) or ints (a recovered entry's callers).
    #[serde(default)]
    pub calls_to: Option<Vec<serde_json::Value>>,
    #[serde(default)]
    pub called_by: Option<Vec<serde_json::Value>>,
    #[serde(default)]
    pub external_entry: Option<bool>,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct ClsInfo {
    #[serde(default)]
    pub category: Option<String>,
    #[serde(default)]
    pub source_file: Option<String>,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct AbiInfo {
    #[serde(default)]
    pub calling_convention: Option<String>,
    #[serde(default)]
    pub estimated_params: Option<i64>,
    #[serde(default)]
    pub return_hint: Option<String>,
    #[serde(default)]
    pub frame_type: Option<String>,
    #[serde(default)]
    pub stack_frame_size: Option<i64>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct RecoveredRow {
    pub end: i64,
    pub instructions: Vec<Insn>,
    pub jump_tables: HashMap<i64, Vec<u32>>,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct CxxEhRow {
    #[serde(default)]
    pub continuations: Vec<u32>,
    #[serde(default)]
    pub tail_continuations: Vec<u32>,
}

#[derive(Debug, Default, Deserialize)]
pub struct LifterRow {
    #[serde(rename = "SEH_PROLOGS", default)]
    pub seh_prologs: Vec<u32>,
    #[serde(rename = "SEH_PROLOG", default)]
    pub seh_prolog: Option<u32>,
    #[serde(rename = "SEH_EPILOG", default)]
    pub seh_epilog: Option<u32>,
    #[serde(rename = "SEH_HELPERS", default)]
    pub seh_helpers: Vec<u32>,
    #[serde(rename = "SETJMP_FN", default)]
    pub setjmp_fn: Option<u32>,
    #[serde(rename = "LONGJMP_FN", default)]
    pub longjmp_fn: Option<u32>,
    #[serde(default)]
    pub manual_functions: Vec<u32>,
}

#[derive(Debug, Default, Deserialize)]
pub struct ConfigRow {
    #[serde(default)]
    pub entry_hooks: Vec<u32>,
    pub sections: Vec<(String, u32, u32, u32, u32, bool)>,
    pub xbe_path: String,
    #[serde(default)]
    pub xbe_matches: bool,
}

type PlanRow = (Vec<u32>, Vec<u32>, Option<Vec<u32>>, Vec<u32>);

/// `vars(FunctionTranslator)` as recorded (state_pre / state_post).
#[derive(Deserialize)]
pub struct StateRow {
    pub func_db: MapVec<FuncInfo>,
    #[serde(default)]
    pub label_db: HashMap<u32, String>,
    #[serde(default)]
    pub classification_db: HashMap<u32, ClsInfo>,
    #[serde(default)]
    pub abi_db: HashMap<u32, AbiInfo>,
    #[serde(default)]
    pub cxx_eh: HashMap<u32, CxxEhRow>,
    #[serde(default)]
    pub icall_sites: HashMap<u32, Vec<u32>>,
    #[serde(default)]
    pub trace_functions: Vec<u32>,
    #[serde(default)]
    pub force_returns: HashMap<u32, i64>,
    #[serde(default)]
    pub owned_function_starts: Vec<u32>,
    #[serde(default)]
    pub coalesced_function_starts: Vec<u32>,
    #[serde(default)]
    pub _recovered_cfg: HashMap<u32, RecoveredRow>,
    #[serde(default)]
    pub _unreadable_reported: Vec<(i64, i64)>,
    #[serde(default)]
    pub _teardown_reported: Vec<(i64, i64)>,
    #[serde(default)]
    pub _flag_plan: Option<PlanRow>,
    #[serde(default)]
    pub back_edge_yield: bool,
    #[serde(default)]
    pub split_lines: usize,
    #[serde(default)]
    pub split_report: BTreeMap<String, i64>,
    pub lifter: LifterRow,
    pub config: ConfigRow,
}


// ------------------------------------------------- CPython set order

/// A CPython `set` of small non-negative ints, only grown by `add`: its
/// iteration order is the hash table's, which `translate_function`'s output
/// can depend on (the first predecessor a flag join merges).
#[derive(Default)]
pub struct PySet {
    table: Vec<Option<u32>>,
    fill: usize,
}

impl PySet {
    const LINEAR_PROBES: usize = 9;
    const PERTURB_SHIFT: u32 = 5;

    pub fn new() -> Self {
        PySet { table: vec![None; 8], fill: 0 }
    }

    fn insert_clean(table: &mut [Option<u32>], key: u32) {
        let mask = table.len() - 1;
        let mut perturb = key as u64;
        let mut i = key as usize & mask;
        loop {
            if table[i].is_none() {
                table[i] = Some(key);
                return;
            }
            if i + Self::LINEAR_PROBES <= mask {
                for j in 1..=Self::LINEAR_PROBES {
                    if table[i + j].is_none() {
                        table[i + j] = Some(key);
                        return;
                    }
                }
            }
            perturb >>= Self::PERTURB_SHIFT;
            i = (i.wrapping_mul(5).wrapping_add(1).wrapping_add(perturb as usize)) & mask;
        }
    }

    /// set.add.
    pub fn add(&mut self, key: u32) {
        if self.table.is_empty() {
            self.table = vec![None; 8];
        }
        let mask = self.table.len() - 1;
        let mut perturb = key as u64;
        let mut i = key as usize & mask;
        loop {
            let probes = if i + Self::LINEAR_PROBES <= mask { Self::LINEAR_PROBES } else { 0 };
            for j in 0..=probes {
                match self.table[i + j] {
                    None => {
                        self.table[i + j] = Some(key);
                        self.fill += 1;
                        if self.fill * 5 >= mask * 3 {
                            self.resize(self.fill * if self.fill > 50000 { 2 } else { 4 });
                        }
                        return;
                    }
                    Some(k) if k == key => return,
                    _ => {}
                }
            }
            perturb >>= Self::PERTURB_SHIFT;
            i = (i.wrapping_mul(5).wrapping_add(1).wrapping_add(perturb as usize)) & mask;
        }
    }

    fn resize(&mut self, minused: usize) {
        let mut newsize = 8;
        while newsize <= minused {
            newsize <<= 1;
        }
        let mut new = vec![None; newsize];
        for k in self.table.iter().flatten() {
            Self::insert_clean(&mut new, *k);
        }
        self.table = new;
    }

    pub fn contains(&self, key: u32) -> bool {
        self.table.contains(&Some(key))
    }

    /// set.update(other) for another set: CPython's set_merge (one resize up
    /// front, then the other table's entries in its slot order).
    pub fn update_set(&mut self, other: &PySet) {
        if other.fill == 0 {
            return;
        }
        let mask = self.table.len() - 1;
        if (self.fill + other.fill) * 5 >= mask * 3 {
            self.resize((self.fill + other.fill) * 2);
        }
        if self.fill == 0 && self.table.len() == other.table.len() {
            self.table = other.table.clone();
            self.fill = other.fill;
            return;
        }
        if self.fill == 0 {
            for k in other.table.iter().flatten() {
                Self::insert_clean(&mut self.table, *k);
            }
            self.fill = other.fill;
            return;
        }
        for k in other.table.iter().flatten() {
            self.add(*k);
        }
    }

    pub fn len(&self) -> usize {
        self.fill
    }

    pub fn is_empty(&self) -> bool {
        self.fill == 0
    }

    /// Iteration order.
    pub fn to_vec(&self) -> Vec<u32> {
        self.table.iter().flatten().copied().collect()
    }
}

// -------------------------------------------------------------- translator

/// _flag_boundaries' result: (reads_in, passes_in, ret_live, live_after).
/// `ret_live` is None when an indirect call or jump makes it every function.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FlagPlan {
    pub reads_in: HashSet<u32>,
    pub passes_in: HashSet<u32>,
    pub ret_live: Option<HashSet<u32>>,
    pub live_after: HashSet<u32>,
}

#[derive(Clone, PartialEq, Eq, Hash)]
enum Use {
    Read,
    Ret,
    Call(Option<u32>, u32),
    Tail(Option<u32>),
}

struct Fact {
    start: u32,
    entry: HashSet<Use>,
    calls: Vec<(u32, Option<u32>, HashSet<Use>)>,
    tails: HashSet<Option<u32>>,
}

/// _control_flow_census's tuple.
pub struct Census {
    pub imm_refs: BTreeSet<u32>,
    pub computed_jump_edges: BTreeMap<u32, BTreeSet<u32>>,
    pub debug_slide_int3s: HashSet<u32>,
    pub debug_slide_bypasses: BTreeMap<u32, u32>,
    pub switch_leaders: BTreeSet<u32>,
}

/// A constant-tracking key of _indirect_code_refs: a register or a memory slot.
#[derive(Clone, PartialEq, Eq, Hash)]
enum CKey {
    Reg(String),
    Mem(MemKey),
}
#[derive(Clone, PartialEq, Eq, Hash)]
struct MemKey {
    seg: Option<String>,
    base: Option<String>,
    index: Option<String>,
    scale: i64,
    disp: i64,
    size: i64,
}
type Consts = HashMap<CKey, i64>;

fn nonempty(s: &Option<String>) -> Option<&str> {
    s.as_deref().filter(|s| !s.is_empty())
}

fn memory_key(op: &Operand) -> Option<CKey> {
    if op.ty != OpType::Mem {
        return None;
    }
    Some(CKey::Mem(MemKey {
        seg: nonempty(&op.mem_seg).map(String::from),
        base: nonempty(&op.mem_base).map(String::from),
        index: nonempty(&op.mem_index).map(String::from),
        scale: op.mem_scale,
        disp: op.mem_disp,
        size: op.mem_size,
    }))
}

fn esp_slot() -> CKey {
    CKey::Mem(MemKey {
        seg: None,
        base: Some("esp".into()),
        index: None,
        scale: 1,
        disp: 0,
        size: 4,
    })
}

fn clear_memory(c: &mut Consts) {
    c.retain(|k, _| !matches!(k, CKey::Mem(_)));
}

fn clear_memory_using_register(c: &mut Consts, reg: &str) {
    c.retain(|k, _| match k {
        CKey::Mem(m) => !(m.base.as_deref() == Some(reg) || m.index.as_deref() == Some(reg)),
        _ => true,
    });
}

const FULL_REGISTERS: &[&str] = &["eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"];

fn is_full(r: &str) -> bool {
    FULL_REGISTERS.contains(&r)
}

/// `aliases.get(r, r)`: the 16/8-bit names of the eight GPRs (not sil/dil/...).
fn alias(r: &str) -> String {
    match r {
        "eax" | "ax" | "al" | "ah" => "eax",
        "ebx" | "bx" | "bl" | "bh" => "ebx",
        "ecx" | "cx" | "cl" | "ch" => "ecx",
        "edx" | "dx" | "dl" | "dh" => "edx",
        "esi" | "si" => "esi",
        "edi" | "di" => "edi",
        "ebp" | "bp" => "ebp",
        "esp" | "sp" => "esp",
        _ => return r.to_string(),
    }
    .to_string()
}

fn implicit_clobbers(m: &str) -> &'static [&'static str] {
    match m {
        "cbw" | "cwde" | "lahf" | "xlat" | "xlatb" => &["eax"],
        "cdq" | "cwd" => &["edx"],
        "cpuid" => &["eax", "ebx", "ecx", "edx"],
        "rdtsc" => &["eax", "edx"],
        "lodsb" | "lodsw" | "lodsd" => &["eax", "esi"],
        "movsb" | "movsw" | "cmpsb" | "cmpsw" => &["esi", "edi"],
        "stosb" | "stosw" | "stosd" | "scasb" | "scasw" | "scasd" => &["edi"],
        "loop" | "loope" | "loopne" => &["ecx"],
        "leave" => &["esp", "ebp"],
        "popad" | "popal" => &["eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"],
        "pushal" | "pushad" => &["esp"],
        _ => &[],
    }
}

/// What `_indirect_code_refs` returns in all its modes.
#[derive(Default)]
pub struct IndirectRefs {
    pub refs: BTreeSet<u32>,
    pub call_refs: BTreeSet<u32>,
    pub jump_edges: BTreeMap<u32, BTreeSet<u32>>,
}

/// The state of a `FunctionTranslator` the translate path touches.
pub struct FunctionTranslator {
    pub xbe_data: Rc<Vec<u8>>,
    pub func_db: Vec<(u32, FuncInfo)>,
    pub(crate) func_index: HashMap<u32, usize>,
    pub classification_db: HashMap<u32, ClsInfo>,
    pub abi_db: HashMap<u32, AbiInfo>,
    pub cxx_eh: HashMap<u32, (BTreeSet<u32>, BTreeSet<u32>)>,
    pub icall_sites: HashMap<u32, Vec<u32>>,
    pub trace_functions: HashSet<u32>,
    pub force_returns: HashMap<u32, i64>,
    pub disasm: Disassembler,
    pub lifter: Lifter,
    pub(crate) seh_prolog_scalar: Option<u32>,
    pub owned_function_starts: HashSet<u32>,
    pub coalesced_function_starts: HashSet<u32>,
    pub recovered_cfg: HashMap<u32, RecoveredRow>,
    pub(crate) unreadable_reported: HashSet<(i64, i64)>,
    pub(crate) teardown_reported: HashSet<(i64, i64)>,
    pub flag_plan: Option<Rc<FlagPlan>>,
    pub back_edge_yield: bool,
    pub split_lines: usize,
    pub split_report: indexmap::IndexMap<String, i64>,
    pub forced_leaders: Option<HashSet<u32>>,
    pub entry_hooks: HashSet<u32>,
    // BatchTranslator discovery state (FunctionTranslator.__init__).
    pub recovered_function_starts: HashSet<u32>,
    pub protected_function_starts: HashSet<u32>,
    pub jump_table_entry_starts: HashSet<u32>,
    pub weak_function_starts: HashSet<u32>,
    pub ownership_ready: bool,
    /// cxx_eh[start]["funcinfo"].
    pub cxx_eh_funcinfo: HashMap<u32, u32>,
    pub(crate) reach_memo: crate::discovery::ReachMemo,
}

impl FunctionTranslator {
    /// Build from a snapshot: the Lifter's `TitleCtx` comes from the same
    /// tables, as FunctionTranslator.__init__ passes them to Lifter.
    pub fn from_state(row: StateRow, xbe: Rc<Vec<u8>>) -> Self {
        let ctx = TitleCtx {
            func_db: row
                .func_db
                .0
                .iter()
                .map(|(a, i)| (*a, (i.name.clone(), i.wrapper_name.clone())))
                .collect(),
            label_db: row.label_db.clone(),
            abi_db: row
                .abi_db
                .iter()
                .map(|(a, i)| {
                    (
                        *a,
                        (
                            i.calling_convention.clone().unwrap_or_else(|| "cdecl".to_string()),
                            i.estimated_params.unwrap_or(0),
                        ),
                    )
                })
                .collect(),
            seh_prologs: row.lifter.seh_prologs.iter().copied().collect(),
            seh_epilog: row.lifter.seh_epilog,
            seh_helpers: row.lifter.seh_helpers.iter().copied().collect(),
            setjmp_fn: row.lifter.setjmp_fn,
            longjmp_fn: row.lifter.longjmp_fn,
            manual_functions: row.lifter.manual_functions.iter().copied().collect(),
            icall_site_targets: row.icall_sites.clone(),
            sections: row
                .config
                .sections
                .iter()
                .map(|(name, va, va_size, raw_addr, raw_size, is_code)| Section {
                    name: name.clone(),
                    va: *va,
                    va_size: *va_size,
                    raw_addr: *raw_addr,
                    raw_size: *raw_size,
                    is_code: *is_code,
                })
                .collect(),
            xbe_data: Some(xbe.clone()),
        };
        FunctionTranslator::build(row, xbe, ctx)
    }

    fn build(row: StateRow, xbe: Rc<Vec<u8>>, ctx: TitleCtx) -> Self {
        let func_index: HashMap<u32, usize> =
            row.func_db.0.iter().enumerate().map(|(i, (a, _))| (*a, i)).collect();
        let lifter = Lifter { ctx: Rc::new(ctx), ..Default::default() };
        FunctionTranslator {
            xbe_data: xbe,
            func_db: row.func_db.0,
            func_index,
            classification_db: row.classification_db,
            abi_db: row.abi_db,
            cxx_eh: row
                .cxx_eh
                .into_iter()
                .map(|(a, r)| {
                    (a, (r.continuations.into_iter().collect(), r.tail_continuations.into_iter().collect()))
                })
                .collect(),
            icall_sites: row.icall_sites,
            trace_functions: row.trace_functions.into_iter().collect(),
            force_returns: row.force_returns,
            disasm: Disassembler::new(),
            lifter,
            seh_prolog_scalar: row.lifter.seh_prolog,
            owned_function_starts: row.owned_function_starts.into_iter().collect(),
            coalesced_function_starts: row.coalesced_function_starts.into_iter().collect(),
            recovered_cfg: row._recovered_cfg,
            unreadable_reported: row._unreadable_reported.into_iter().collect(),
            teardown_reported: row._teardown_reported.into_iter().collect(),
            flag_plan: row._flag_plan.map(|(r, p, l, a)| {
                Rc::new(FlagPlan {
                    reads_in: r.into_iter().collect(),
                    passes_in: p.into_iter().collect(),
                    ret_live: l.map(|l| l.into_iter().collect()),
                    live_after: a.into_iter().collect(),
                })
            }),
            back_edge_yield: row.back_edge_yield,
            split_lines: row.split_lines,
            split_report: row.split_report.into_iter().collect(),
            forced_leaders: None,
            entry_hooks: row.config.entry_hooks.into_iter().collect(),
            recovered_function_starts: HashSet::new(),
            protected_function_starts: HashSet::new(),
            jump_table_entry_starts: HashSet::new(),
            weak_function_starts: HashSet::new(),
            ownership_ready: false,
            cxx_eh_funcinfo: HashMap::new(),
            reach_memo: Default::default(),
        }
    }

    pub(crate) fn in_func_db(&self, addr: i64) -> bool {
        u32::try_from(addr).is_ok_and(|a| self.func_index.contains_key(&a))
    }

    // ---- config.py over the section table

    pub(crate) fn sections(&self) -> &[Section] {
        &self.lifter.ctx.sections
    }

    /// config.section_at.
    pub(crate) fn section_at(&self, va: i64) -> Option<&Section> {
        self.sections().iter().find(|s| s.va as i64 <= va && va < s.va as i64 + s.va_size as i64)
    }

    /// config.va_to_file_offset.
    pub(crate) fn va_to_file_offset(&self, va: i64) -> Option<usize> {
        let s = self.section_at(va)?;
        if va - s.va as i64 >= s.raw_size as i64 {
            return None;
        }
        Some((va - s.va as i64 + s.raw_addr as i64) as usize)
    }

    /// config.readable_end.
    pub(crate) fn readable_end(s: &Section) -> i64 {
        let raw_end = s.va as i64 + s.raw_size as i64;
        if !s.is_code || s.va_size <= s.raw_size {
            return raw_end;
        }
        raw_end + (s.va_size as i64 - s.raw_size as i64).min(14)
    }

    /// config.is_code_address.
    pub(crate) fn is_code_address(&self, va: i64) -> bool {
        self.section_at(va).is_some_and(|s| s.is_code)
    }

    /// _seh_prologs_of.
    fn seh_prologs_of(&self) -> BTreeSet<u32> {
        let p = &self.lifter.ctx.seh_prologs;
        if !p.is_empty() {
            return p.clone();
        }
        self.seh_prolog_scalar.into_iter().collect()
    }

    /// _split.
    fn split(&mut self, code: String) -> String {
        if code.is_empty() || self.split_lines == 0 {
            return code;
        }
        let (code, outcome) = split_function(&code, self.split_lines);
        let mut parts = outcome.split(':');
        let kind = parts.next().unwrap_or("");
        let rest: Vec<&str> = parts.collect();
        match kind {
            "split" => {
                *self.split_report.entry("split".into()).or_insert(0) += 1;
                *self.split_report.entry("chunks".into()).or_insert(0) += rest[0].parse::<i64>().unwrap();
                *self.split_report.entry("cross_jumps".into()).or_insert(0) +=
                    rest[1].parse::<i64>().unwrap();
            }
            "whole" => {
                *self.split_report.entry(format!("whole ({})", rest[0])).or_insert(0) += 1;
            }
            _ => {}
        }
        code
    }

    /// _read_func_bytes.
    pub fn read_func_bytes(&mut self, start_va: i64, end_va: i64) -> Option<Vec<u8>> {
        let offset = self.va_to_file_offset(start_va)?;
        let section = self.section_at(start_va).cloned();
        let raw_end = section.as_ref().map_or(end_va, |s| s.va as i64 + s.raw_size as i64);
        if let Some(s) = &section {
            if end_va > raw_end {
                let readable = Self::readable_end(s);
                if s.is_code && end_va > readable {
                    if self.unreadable_reported.insert((start_va, end_va)) {
                        eprintln!(
                            "  WARN: sub_{start_va:08X} ends at 0x{end_va:08X}, past {}'s readable end 0x{readable:08X}; not read",
                            s.name
                        );
                    }
                    return None;
                }
                let file_end = s.raw_addr as usize + s.raw_size as usize;
                if file_end > self.xbe_data.len() {
                    return None;
                }
                let mut out = self.xbe_data[offset.min(file_end)..file_end].to_vec();
                out.resize(out.len() + (end_va - raw_end) as usize, 0);
                return Some(out);
            }
        }
        let size = (end_va - start_va) as usize;
        if offset + size > self.xbe_data.len() {
            return None;
        }
        Some(self.xbe_data[offset..offset + size].to_vec())
    }

    /// _function_needs_cf.
    pub fn function_needs_cf(instructions: &[Insn]) -> bool {
        let mut last_setter: Option<&str> = None;
        for insn in instructions {
            let m = insn.mnemonic.as_str();
            if matches!(m, "adc" | "sbb" | "stc" | "clc" | "cmc" | "rcl" | "rcr") {
                return true;
            }
            let cc: Option<&str> = if m.starts_with('j') && m.len() > 1 {
                Some(&m[1..])
            } else if m.starts_with("set") {
                Some(&m[3..])
            } else if m.starts_with("cmov") && m.len() > 4 {
                Some(&m[4..])
            } else if m.starts_with("fcmov") && m.len() > 5 {
                Some(&m[5..])
            } else if matches!(m, "pushfd" | "lahf") {
                Some("b")
            } else {
                None
            };
            if let Some(cc) = cc {
                let carry_cc = matches!(cc, "b" | "nae" | "c" | "ae" | "nb" | "nc" | "be" | "na" | "a" | "nbe");
                let of_cc = matches!(cc, "o" | "no" | "l" | "nge" | "ge" | "nl" | "le" | "ng" | "g" | "nle");
                if carry_cc {
                    if let Some(ls) = last_setter {
                        if CF_TRACKED.contains(&ls)
                            || matches!(ls, "inc" | "dec" | "rol" | "ror")
                            || BT_MODIFY.contains(&ls)
                            || ls == "rep-compare"
                        {
                            return true;
                        }
                    }
                }
                if of_cc && matches!(last_setter, Some("shl" | "sal")) {
                    return true;
                }
            }
            if FLAG_SETTERS.contains(&m) || EFLAGS_SETTERS.contains(&m) {
                last_setter = Some(m);
            } else if is_rep_compare(insn) {
                last_setter = Some("rep-compare");
            } else if FLAGS_UNDEFINED.contains(&m) || m == "popfd" {
                last_setter = None;
            }
        }
        false
    }

    /// _is_switch_jump: `jmp [table + reg*4]`.
    fn is_switch_jump(insn: &Insn) -> bool {
        insn.op_str.contains('[') && insn.op_str.contains('*')
    }

    /// _flag_boundaries.
    pub fn flag_boundaries(&mut self) -> Rc<FlagPlan> {
        if let Some(p) = &self.flag_plan {
            return p.clone();
        }
        let mut facts: Vec<Fact> = Vec::new();
        for idx in 0..self.func_db.len() {
            let start = self.func_db[idx].0;
            let info = FuncInfo { end: self.func_db[idx].1.end, size: self.func_db[idx].1.size, ..Default::default() };
            let recovered = self.recovered_cfg.get(&start);
            let end: i64 = match recovered {
                Some(r) => r.end,
                None => match info.end.filter(|&e| e != 0) {
                    Some(e) => e,
                    None => start as i64 + info.size.unwrap_or(0),
                },
            };
            if end <= start as i64 {
                continue;
            }
            let instructions: Vec<Insn> = if let Some(r) = self.recovered_cfg.get(&start) {
                r.instructions.clone()
            } else {
                match self.read_func_bytes(start as i64, end) {
                    Some(raw) if !raw.is_empty() => self.disasm.scan_function(&raw, start, end as u32),
                    _ => vec![],
                }
            };
            if instructions.is_empty() {
                continue;
            }
            let by_address: HashMap<u32, &Insn> = instructions.iter().map(|i| (i.address, i)).collect();
            let calls: Vec<(u32, Option<u32>, HashSet<Use>)> = instructions
                .iter()
                .filter(|i| i.is_call())
                .map(|i| {
                    (i.address, i.call_target, self.flag_uses(&by_address, i.end_address() as i64, start as i64, end))
                })
                .collect();
            let mut tails: HashSet<Option<u32>> = HashSet::new();
            for insn in &instructions {
                if insn.is_branch() && insn.jump_target.is_none() {
                    if !Self::is_switch_jump(insn) {
                        tails.insert(None);
                    }
                } else if insn.is_branch() {
                    let t = insn.jump_target.unwrap() as i64;
                    if !(start as i64 <= t && t < end) {
                        tails.insert(insn.jump_target);
                    }
                }
            }
            let last = instructions.last().unwrap();
            if self.in_func_db(end)
                && !(last.is_ret() || last.is_jump())
                && !matches!(last.mnemonic.as_str(), "int3" | "ud2" | "hlt" | "iret" | "iretd")
            {
                tails.insert(Some(end as u32));
            }
            let entry = self.flag_uses(&by_address, start as i64, start as i64, end);
            facts.push(Fact { start, entry, calls, tails });
        }

        let mut reads_in: HashSet<u32> = HashSet::new();
        let mut passes_in: HashSet<u32> = HashSet::new();
        let mut reads_after: HashSet<u32> = HashSet::new();
        let mut passes_after: HashSet<u32> = HashSet::new();

        // (key, uses, is_entry): is_entry selects the *_in sets.
        let mut points: Vec<(u32, &HashSet<Use>, bool)> = Vec::new();
        for f in &facts {
            points.push((f.start, &f.entry, true));
        }
        for f in &facts {
            for (site, _, uses) in &f.calls {
                points.push((*site, uses, false));
            }
        }
        let mut changed = true;
        while changed {
            changed = false;
            for &(key, uses, is_entry) in &points {
                let (mut reads, mut passes) = (false, false);
                for u in uses {
                    match u {
                        Use::Read => reads = true,
                        Use::Ret => passes = true,
                        Use::Call(Some(target), site) => {
                            reads |= reads_in.contains(target)
                                || (passes_in.contains(target) && reads_after.contains(site));
                            passes |= passes_in.contains(target) && passes_after.contains(site);
                        }
                        Use::Tail(Some(target)) => {
                            reads |= reads_in.contains(target);
                            passes |= passes_in.contains(target);
                        }
                        _ => {}
                    }
                }
                let (read_set, pass_set) = if is_entry {
                    (&mut reads_in, &mut passes_in)
                } else {
                    (&mut reads_after, &mut passes_after)
                };
                if reads && !read_set.contains(&key) {
                    read_set.insert(key);
                    changed = true;
                }
                if passes && !pass_set.contains(&key) {
                    pass_set.insert(key);
                    changed = true;
                }
            }
        }

        let mut ret_live: HashSet<Option<u32>> = HashSet::new();
        let mut live_after: HashSet<u32> = reads_after.clone();
        let mut every_ret = false;
        let mut changed = true;
        while changed {
            changed = false;
            for f in &facts {
                let returns = every_ret || ret_live.contains(&Some(f.start));
                for (site, target, _) in &f.calls {
                    if returns && passes_after.contains(site) && !live_after.contains(site) {
                        live_after.insert(*site);
                        changed = true;
                    }
                    if live_after.contains(site) && !ret_live.contains(target) {
                        ret_live.insert(*target);
                        every_ret = every_ret || target.is_none();
                        changed = true;
                    }
                }
                if returns {
                    let fresh: Vec<Option<u32>> =
                        f.tails.iter().filter(|t| !ret_live.contains(t)).copied().collect();
                    for target in fresh {
                        ret_live.insert(target);
                        every_ret = every_ret || target.is_none();
                        changed = true;
                    }
                }
            }
        }
        let plan = Rc::new(FlagPlan {
            reads_in,
            passes_in,
            ret_live: if every_ret { None } else { Some(ret_live.into_iter().flatten().collect()) },
            live_after,
        });
        self.flag_plan = Some(plan.clone());
        plan
    }

    /// _flag_uses.
    fn flag_uses(&self, by_address: &HashMap<u32, &Insn>, address: i64, start: i64, end: i64) -> HashSet<Use> {
        fn sets(insn: &Insn) -> u8 {
            let m = insn.mnemonic.as_str();
            if matches!(m, "inc" | "dec") {
                return OTHER_FLAGS;
            }
            if matches!(m, "stc" | "clc" | "cmc") {
                return CARRY;
            }
            if matches!(m, "shl" | "sal" | "shr" | "sar" | "shld" | "shrd" | "rol" | "ror" | "rcl" | "rcr") {
                let tail = insn.op_str.rsplit(',').next().unwrap_or("");
                let Some(count) = py_int0(tail) else { return 0 };
                if count & 31 == 0 {
                    return 0;
                }
                return if matches!(m, "rol" | "ror" | "rcl" | "rcr") { CARRY } else { ALL_FLAGS };
            }
            if FLAG_SETTERS.contains(&m)
                || EFLAGS_SETTERS.contains(&m)
                || FLAGS_UNDEFINED.contains(&m)
                || FLAG_WRITERS.contains(&m)
                || FPU_COMPARES.contains(&m)
                || STRING_COMPARES.contains(&m)
            {
                return ALL_FLAGS;
            }
            0
        }
        let mut uses: HashSet<Use> = HashSet::new();
        let mut pending: Vec<(i64, u8)> = vec![(address, ALL_FLAGS)];
        let mut seen: HashSet<(i64, u8)> = HashSet::new();
        while let Some((mut at, mut unset)) = pending.pop() {
            while seen.insert((at, unset)) {
                let insn = u32::try_from(at).ok().and_then(|a| by_address.get(&a)).copied();
                let Some(insn) = insn else {
                    if at == end && self.in_func_db(end) {
                        uses.insert(Use::Tail(Some(end as u32)));
                    }
                    break;
                };
                let m = insn.mnemonic.as_str();
                if flags_read(insn) & unset != 0 {
                    uses.insert(Use::Read);
                    break;
                }
                if insn.is_call() {
                    uses.insert(Use::Call(insn.call_target, insn.address));
                    break;
                }
                if insn.is_ret() {
                    uses.insert(Use::Ret);
                    break;
                }
                unset &= !sets(insn);
                if unset == 0 || matches!(m, "int3" | "ud2" | "hlt" | "iret" | "iretd") {
                    break;
                }
                if insn.is_branch() {
                    match insn.jump_target {
                        None => {
                            uses.insert(if Self::is_switch_jump(insn) { Use::Read } else { Use::Tail(None) });
                            break;
                        }
                        Some(t) => {
                            if start <= t as i64 && (t as i64) < end {
                                pending.push((t as i64, unset));
                            } else {
                                uses.insert(Use::Tail(Some(t)));
                            }
                        }
                    }
                    if insn.is_jump() {
                        break;
                    }
                }
                at = insn.end_address() as i64;
            }
        }
        uses
    }

    /// _flag_sites.
    pub fn flag_sites(
        &mut self,
        start: u32,
        instructions: &[Insn],
        fallthrough_target: Option<u32>,
    ) -> (HashSet<u32>, bool) {
        let plan = self.flag_boundaries();
        let returns = plan.ret_live.as_ref().is_none_or(|r| r.contains(&start));
        let mut sites = HashSet::new();
        for insn in instructions {
            let carry = if insn.is_call() {
                match insn.call_target {
                    Some(t) => plan.reads_in.contains(&t) || (plan.passes_in.contains(&t) && plan.live_after.contains(&insn.address)),
                    None => false,
                }
            } else if insn.is_ret() {
                returns
            } else if insn.is_branch() && insn.jump_target.is_none() {
                returns && !Self::is_switch_jump(insn)
            } else if insn.is_branch() {
                let t = insn.jump_target.unwrap();
                self.lifter.is_external_target(t)
                    && (plan.reads_in.contains(&t) || (returns && plan.passes_in.contains(&t)))
            } else {
                false
            };
            if carry {
                sites.insert(insn.address);
            }
        }
        let falls = fallthrough_target.is_some_and(|t| {
            plan.reads_in.contains(&t) || (returns && plan.passes_in.contains(&t))
        });
        (sites, falls)
    }

    /// _func_has_prologue: push ebp; mov ebp, esp.
    pub fn func_has_prologue(instructions: &[Insn]) -> bool {
        instructions.len() >= 2
            && instructions[0].mnemonic == "push"
            && instructions[0].op_str == "ebp"
            && instructions[1].mnemonic == "mov"
            && instructions[1].op_str == "ebp, esp"
    }

    /// _find_used_registers.
    pub fn find_used_registers(instructions: &[Insn]) -> BTreeSet<&'static str> {
        fn map(r: &str) -> Option<&'static str> {
            Some(match r {
                "eax" | "ax" | "al" | "ah" => "eax",
                "ebx" | "bx" | "bl" | "bh" => "ebx",
                "ecx" | "cx" | "cl" | "ch" => "ecx",
                "edx" | "dx" | "dl" | "dh" => "edx",
                "esi" | "si" => "esi",
                "edi" | "di" => "edi",
                "ebp" | "bp" => "ebp",
                "esp" | "sp" => "esp",
                _ => return None,
            })
        }
        let mut regs = BTreeSet::new();
        for insn in instructions {
            for op in &insn.operands {
                match op.ty {
                    OpType::Reg => {
                        if let Some(r) = op.reg.as_deref().and_then(map) {
                            regs.insert(r);
                        }
                    }
                    OpType::Mem => {
                        if let Some(r) = nonempty(&op.mem_base).and_then(map) {
                            regs.insert(r);
                        }
                        if let Some(r) = nonempty(&op.mem_index).and_then(map) {
                            regs.insert(r);
                        }
                    }
                    OpType::Imm => {}
                }
            }
        }
        regs
    }

    /// _find_used_xmm.
    pub fn find_used_xmm(instructions: &[Insn]) -> BTreeSet<String> {
        let mut regs = BTreeSet::new();
        for insn in instructions {
            for op in &insn.operands {
                if op.ty == OpType::Reg {
                    let r = op.reg_name();
                    if !r.is_empty() && (r.starts_with("xmm") || r.starts_with("mm")) {
                        regs.insert(r.to_string());
                    }
                }
            }
        }
        regs
    }

    /// _debug_slide_int3s.
    pub fn debug_slide_int3s(
        instructions: &[&Insn],
        include_direct_targets: bool,
        extra_entry_targets: &BTreeSet<u32>,
    ) -> HashSet<u32> {
        let mut slides = HashSet::new();
        let mut direct: HashSet<u32> = extra_entry_targets.iter().copied().collect();
        direct.extend(instructions.iter().filter_map(|i| i.jump_target));
        let mut previous: Option<&Insn> = None;
        for ins in instructions {
            if let Some(p) = previous {
                if ins.mnemonic == "int3"
                    && p.end_address() == ins.address as u64
                    && p.mnemonic == "int"
                    && p.operands.first().is_some_and(|o| o.ty == OpType::Imm && o.imm == Some(0x2D))
                    && (include_direct_targets || !direct.contains(&ins.address))
                {
                    slides.insert(ins.address);
                }
            }
            previous = Some(ins);
        }
        slides
    }

    /// _debug_slide_bypasses.
    pub fn debug_slide_bypasses(
        instructions: &[&Insn],
        extra_entry_targets: &BTreeSet<u32>,
    ) -> BTreeMap<u32, u32> {
        let mut direct: HashSet<u32> = extra_entry_targets.iter().copied().collect();
        direct.extend(instructions.iter().filter_map(|i| i.jump_target));
        let mut bypasses = BTreeMap::new();
        let mut previous: Option<&Insn> = None;
        for ins in instructions {
            if let Some(p) = previous {
                if ins.mnemonic == "int3"
                    && direct.contains(&ins.address)
                    && p.end_address() == ins.address as u64
                    && p.mnemonic == "int"
                    && p.operands.first().is_some_and(|o| o.ty == OpType::Imm && o.imm == Some(0x2D))
                {
                    bypasses.insert(p.address, ins.end_address() as u32);
                }
            }
            previous = Some(ins);
        }
        bypasses
    }

    /// Lifter._analyze_switch_table, with the lifter's current function
    /// bounds and census.
    pub fn analyze_switch_table(&self, ops: &[Operand]) -> Vec<u32> {
        self.lifter.analyze_switch_table(ops)
    }

    /// _computed_jump_edges. `jump_table_targets` None uses the lifter's analysis.
    pub fn computed_jump_edges(
        &self,
        instructions: &[Insn],
        start: u32,
        end: i64,
        jump_table_targets: Option<&HashMap<i64, Vec<u32>>>,
    ) -> BTreeMap<u32, BTreeSet<u32>> {
        let mut edges = BTreeMap::new();
        for insn in instructions {
            if insn.mnemonic != "jmp"
                || insn.jump_target.is_some()
                || insn.operands.first().is_none_or(|o| o.ty != OpType::Mem)
            {
                continue;
            }
            let operand = &insn.operands[0];
            let targets: Vec<u32> = match jump_table_targets {
                None => self.analyze_switch_table(&insn.operands),
                Some(j) => j.get(&operand.mem_disp).cloned().unwrap_or_default(),
            };
            let local: BTreeSet<u32> =
                targets.into_iter().filter(|&t| start <= t && (t as i64) < end).collect();
            if !local.is_empty() {
                edges.insert(insn.address, local);
            }
        }
        edges
    }

    /// _authoritative_jump_tables.
    pub fn authoritative_jump_tables(
        instructions: &[Insn],
        jump_table_targets: Option<&HashMap<i64, Vec<u32>>>,
    ) -> Option<HashMap<i64, Vec<u32>>> {
        let mut census = jump_table_targets?.clone();
        for insn in instructions {
            if insn.mnemonic != "jmp"
                || insn.jump_target.is_some()
                || insn.operands.first().is_none_or(|o| o.ty != OpType::Mem)
            {
                continue;
            }
            let table_va = insn.operands[0].mem_disp;
            if table_va != 0 {
                census.entry(table_va).or_default();
            }
        }
        Some(census)
    }

    /// _control_flow_census.
    pub fn control_flow_census(
        &self,
        instructions: &[Insn],
        start: u32,
        end: i64,
        coalesced: bool,
        jump_table_targets: Option<&HashMap<i64, Vec<u32>>>,
    ) -> Census {
        let table_edges = self.computed_jump_edges(instructions, start, end, jump_table_targets);
        let r = self.indirect_code_refs(instructions, start, end, false, false, true, &table_edges);
        let imm_refs = r.refs;
        let mut computed_jump_edges: BTreeMap<u32, BTreeSet<u32>> = table_edges;
        for (address, targets) in r.jump_edges {
            computed_jump_edges.entry(address).or_default().extend(targets);
        }
        let mut computed_entries: BTreeSet<u32> = imm_refs.clone();
        for t in computed_jump_edges.values() {
            computed_entries.extend(t.iter().copied());
        }
        let empty = BTreeSet::new();
        let extra = if coalesced { &computed_entries } else { &empty };
        let refs: Vec<&Insn> = instructions.iter().collect();
        let debug_slide_int3s = Self::debug_slide_int3s(&refs, false, extra);
        let debug_slide_bypasses =
            if coalesced { Self::debug_slide_bypasses(&refs, extra) } else { BTreeMap::new() };
        let mut switch_leaders = computed_entries;
        switch_leaders.extend(debug_slide_bypasses.values().copied());
        if coalesced {
            let starts: HashSet<u64> = instructions.iter().map(|i| i.address as u64).collect();
            for i in instructions {
                if i.mnemonic == "int3" && starts.contains(&i.end_address()) {
                    switch_leaders.insert(i.end_address() as u32);
                }
            }
        }
        Census { imm_refs, computed_jump_edges, debug_slide_int3s, debug_slide_bypasses, switch_leaders }
    }

    /// _indirect_code_refs.
    #[allow(clippy::too_many_arguments)]
    pub fn indirect_code_refs(
        &self,
        instructions: &[Insn],
        start: u32,
        end: i64,
        proof_mode: bool,
        return_call_refs: bool,
        _return_jump_edges: bool,
        computed_jump_edges: &BTreeMap<u32, BTreeSet<u32>>,
    ) -> IndirectRefs {
        let mut out = IndirectRefs::default();
        let in_range = |v: i64| start as i64 <= v && v < end;

        if !proof_mode {
            let has_register_jump = instructions.iter().any(|i| {
                i.mnemonic == "jmp"
                    && i.jump_target.is_none_or(|t| t == 0)
                    && i.operands.first().is_some_and(|o| o.ty == OpType::Reg)
            });
            if has_register_jump {
                for insn in instructions {
                    let ops = &insn.operands;
                    let mut candidate: Option<i64> = None;
                    if insn.mnemonic == "mov"
                        && ops.len() >= 2
                        && ops[0].ty == OpType::Reg
                        && is_full(ops[0].reg_name())
                        && ops[1].ty == OpType::Imm
                    {
                        candidate = ops[1].imm;
                    } else if insn.mnemonic == "lea"
                        && ops.len() >= 2
                        && ops[0].ty == OpType::Reg
                        && is_full(ops[0].reg_name())
                        && ops[1].ty == OpType::Mem
                        && nonempty(&ops[1].mem_base).is_none()
                        && nonempty(&ops[1].mem_index).is_none()
                    {
                        candidate = Some(ops[1].mem_disp & 0xFFFF_FFFF);
                    }
                    if let Some(c) = candidate {
                        if in_range(c) {
                            out.refs.insert(c as u32);
                        }
                    }
                }
            }
        }

        let mut ordered: Vec<&Insn> = instructions.iter().collect();
        ordered.sort_by_key(|i| i.address);
        if ordered.is_empty() || ordered[0].address != start {
            return out;
        }
        let by_address: HashMap<u32, &Insn> = ordered.iter().map(|i| (i.address, *i)).collect();
        let mut fallthrough: HashMap<u32, u32> = HashMap::new();
        for w in ordered.windows(2) {
            if w[0].end_address() == w[1].address as u64 {
                fallthrough.insert(w[0].address, w[1].address);
            }
        }
        let debug_slides = Self::debug_slide_int3s(&ordered, false, &BTreeSet::new());

        let static_successors = |insn: &Insn| -> Vec<u32> {
            if insn.is_ret()
                || matches!(insn.mnemonic.as_str(), "ud2" | "hlt" | "iret" | "iretd")
                || (insn.mnemonic == "int3" && !debug_slides.contains(&insn.address))
            {
                return vec![];
            }
            let mut out: Vec<u32> = Vec::new();
            let mut push = |v: u32| {
                if !out.contains(&v) {
                    out.push(v);
                }
            };
            if insn.is_jump() {
                if let Some(t) = insn.jump_target.filter(|t| by_address.contains_key(t)) {
                    push(t);
                }
                if let Some(es) = computed_jump_edges.get(&insn.address) {
                    for &t in es {
                        if by_address.contains_key(&t) {
                            push(t);
                        }
                    }
                }
                return out;
            }
            if insn.is_cond_jump() {
                if let Some(t) = insn.jump_target.filter(|t| by_address.contains_key(t)) {
                    push(t);
                }
            }
            if let Some(&n) = fallthrough.get(&insn.address) {
                push(n);
            }
            out
        };

        let pushed_value_from = |operands: &[Operand], c: &Consts| -> Option<i64> {
            let source = operands.first()?;
            match source.ty {
                OpType::Imm => source.imm,
                OpType::Reg if is_full(source.reg_name()) => c.get(&CKey::Reg(source.reg_name().into())).copied(),
                OpType::Mem if source.mem_size == 4 => c.get(&memory_key(source)?).copied(),
                _ => None,
            }
        };

        let transfer = |insn: &Insn, incoming: &Consts| -> Consts {
            let mut c = incoming.clone();
            let operands = &insn.operands;
            let mut preserved_writes: HashSet<String> = HashSet::new();
            let pushed_value = if insn.mnemonic == "push" { pushed_value_from(operands, &c) } else { None };
            let mut popped_value = None;
            let mut pop_destination: Option<String> = None;
            if insn.mnemonic == "pop"
                && operands.first().is_some_and(|o| o.ty == OpType::Reg && is_full(o.reg_name()))
            {
                pop_destination = Some(alias(operands[0].reg_name()));
                popped_value = c.get(&esp_slot()).copied();
            }
            if insn.mnemonic == "mov" && operands.len() >= 2 && operands[0].ty == OpType::Reg {
                let raw_destination = operands[0].reg_name();
                let destination = alias(raw_destination);
                let source = &operands[1];
                let dkey = CKey::Reg(destination.clone());
                if !is_full(raw_destination) {
                    c.remove(&dkey);
                } else if source.ty == OpType::Imm {
                    if let Some(v) = source.imm {
                        c.insert(dkey, v);
                    } else {
                        c.remove(&dkey);
                    }
                    preserved_writes.insert(destination);
                } else if source.ty == OpType::Reg
                    && is_full(source.reg_name())
                    && c.contains_key(&CKey::Reg(source.reg_name().into()))
                {
                    let v = c[&CKey::Reg(source.reg_name().into())];
                    c.insert(dkey, v);
                    preserved_writes.insert(destination);
                } else if source.ty == OpType::Mem
                    && source.mem_size == 4
                    && memory_key(source).is_some_and(|k| c.contains_key(&k))
                {
                    let v = c[&memory_key(source).unwrap()];
                    c.insert(dkey, v);
                    preserved_writes.insert(destination);
                } else {
                    c.remove(&dkey);
                }
            } else if insn.mnemonic == "mov" && operands.len() >= 2 && operands[0].ty == OpType::Mem {
                let destination = memory_key(&operands[0]);
                let source = &operands[1];
                clear_memory(&mut c);
                if let Some(d) = destination {
                    if source.ty == OpType::Imm {
                        if let Some(v) = source.imm {
                            c.insert(d, v);
                        }
                    } else if source.ty == OpType::Reg {
                        if let Some(&v) = c.get(&CKey::Reg(source.reg_name().into())) {
                            c.insert(d, v);
                        }
                    }
                }
            } else if insn.mnemonic == "lea"
                && operands.len() >= 2
                && operands[0].ty == OpType::Reg
                && operands[1].ty == OpType::Mem
            {
                let raw_destination = operands[0].reg_name();
                let destination = alias(raw_destination);
                let source = &operands[1];
                if is_full(raw_destination)
                    && nonempty(&source.mem_base).is_none()
                    && nonempty(&source.mem_index).is_none()
                {
                    c.insert(CKey::Reg(destination.clone()), source.mem_disp & 0xFFFF_FFFF);
                    preserved_writes.insert(destination);
                } else {
                    c.remove(&CKey::Reg(destination));
                }
            }

            for written in &insn.regs_written {
                let register = alias(written);
                if is_full(&register) {
                    clear_memory_using_register(&mut c, &register);
                }
                if is_full(&register) && !preserved_writes.contains(&register) {
                    c.remove(&CKey::Reg(register));
                }
            }

            if insn.mnemonic == "push" {
                clear_memory(&mut c);
                if let Some(v) = pushed_value {
                    c.insert(esp_slot(), v);
                }
            }
            if let (Some(d), Some(v)) = (pop_destination, popped_value) {
                c.insert(CKey::Reg(d), v);
            }
            if operands.first().is_some_and(|o| o.ty == OpType::Mem)
                && !matches!(insn.mnemonic.as_str(), "cmp" | "test" | "push" | "jmp" | "bt"
                    | "prefetchnta" | "prefetcht0" | "prefetcht1" | "prefetcht2")
                && !matches!(insn.mnemonic.as_str(), "mov" | "lea" | "call")
            {
                clear_memory(&mut c);
            }
            let mnemonic = insn.mnemonic.strip_prefix("lock ").unwrap_or(&insn.mnemonic);
            if matches!(mnemonic, "cmpxchg" | "cmpxchg8b") {
                c.remove(&CKey::Reg("eax".into()));
                if mnemonic == "cmpxchg8b" {
                    c.remove(&CKey::Reg("edx".into()));
                }
            }
            if insn.is_call() {
                c.clear();
            } else if insn.mnemonic == "xchg" {
                for operand in operands.iter().take(2) {
                    if operand.ty == OpType::Reg {
                        c.remove(&CKey::Reg(alias(operand.reg_name())));
                    }
                }
            } else if matches!(insn.mnemonic.as_str(), "mul" | "div" | "idiv")
                || (insn.mnemonic == "imul" && operands.len() == 1)
            {
                c.remove(&CKey::Reg("eax".into()));
                c.remove(&CKey::Reg("edx".into()));
            }
            let mut clobbers: &[&str] = implicit_clobbers(&insn.mnemonic);
            if matches!(insn.mnemonic.as_str(), "movsd" | "cmpsd") {
                let bases: HashSet<&str> = operands
                    .iter()
                    .filter(|o| o.ty == OpType::Mem)
                    .filter_map(|o| nonempty(&o.mem_base))
                    .collect();
                if bases.contains("esi") && bases.contains("edi") {
                    clobbers = &["esi", "edi"];
                }
            }
            for r in clobbers {
                c.remove(&CKey::Reg((*r).to_string()));
            }
            c
        };

        let jump_target_from = |insn: &Insn, c: &Consts| -> Option<u32> {
            let operands = &insn.operands;
            if insn.mnemonic == "jmp"
                && insn.jump_target.is_none_or(|t| t == 0)
                && operands.first().is_some_and(|o| o.ty == OpType::Reg)
            {
                let t = *c.get(&CKey::Reg(alias(operands[0].reg_name())))?;
                if in_range(t) {
                    return Some(t as u32);
                }
            }
            None
        };
        let call_target_from = |insn: &Insn, c: &Consts| -> Option<u32> {
            let operands = &insn.operands;
            if insn.is_call() && insn.call_target.is_none_or(|t| t == 0) && !operands.is_empty() {
                let target = match operands[0].ty {
                    OpType::Reg => c.get(&CKey::Reg(alias(operands[0].reg_name()))).copied(),
                    OpType::Mem => memory_key(&operands[0]).and_then(|k| c.get(&k).copied()),
                    OpType::Imm => None,
                };
                if let Some(t) = target.filter(|&t| in_range(t)) {
                    return Some(t as u32);
                }
            }
            None
        };
        let retained_memory_jump_target_from = |insn: &Insn, c: &Consts| -> Option<u32> {
            let operands = &insn.operands;
            if insn.mnemonic == "jmp"
                && insn.jump_target.is_none_or(|t| t == 0)
                && operands.first().is_some_and(|o| o.ty == OpType::Mem)
            {
                let t = *c.get(&memory_key(&operands[0])?)?;
                if in_range(t) {
                    return Some(t as u32);
                }
            }
            None
        };

        let merge_contributions = |contributions: &[(Option<u32>, Consts)]| -> Option<Consts> {
            let first = &contributions.first()?.1;
            Some(
                first
                    .iter()
                    .filter(|(k, v)| contributions[1..].iter().all(|(_, s)| s.get(*k) == Some(*v)))
                    .map(|(k, v)| (k.clone(), *v))
                    .collect(),
            )
        };

        let mut incoming_states: HashMap<u32, Vec<(Option<u32>, Consts)>> = HashMap::new();
        incoming_states.insert(start, vec![(None, Consts::new())]);
        let mut entry_states: HashMap<u32, Consts> = HashMap::new();
        entry_states.insert(start, Consts::new());
        let mut dynamic_edges: HashMap<u32, BTreeSet<u32>> = HashMap::new();
        let mut observed_entry_refs: BTreeSet<u32> = BTreeSet::new();
        let mut worklist: Vec<u32> = vec![start];
        while let Some(address) = worklist.pop() {
            let Some(incoming) = entry_states.get(&address).cloned() else { continue };
            let insn = by_address[&address];
            if return_call_refs {
                if let Some(cs) = incoming_states.get(&address) {
                    for (_, contribution) in cs {
                        let target = call_target_from(insn, contribution)
                            .or_else(|| retained_memory_jump_target_from(insn, contribution));
                        if let Some(t) = target {
                            observed_entry_refs.insert(t);
                        }
                    }
                }
            }
            let outgoing = transfer(insn, &incoming);
            let static_succ: BTreeSet<u32> = static_successors(insn).into_iter().collect();
            let dynamic_target = jump_target_from(insn, &incoming);
            let observed = dynamic_edges.entry(address).or_default();
            if let Some(t) = dynamic_target.filter(|t| by_address.contains_key(t)) {
                observed.insert(t);
            }
            let successors: BTreeSet<u32> = static_succ.union(observed).copied().collect();
            for successor in successors {
                let contributions = incoming_states.entry(successor).or_default();
                let contribution = if static_succ.contains(&successor) || Some(successor) == dynamic_target {
                    outgoing.clone()
                } else {
                    Consts::new()
                };
                match contributions.iter_mut().find(|(k, _)| *k == Some(address)) {
                    Some((_, existing)) => {
                        if *existing == contribution {
                            continue;
                        }
                        *existing = contribution;
                    }
                    None => contributions.push((Some(address), contribution)),
                }
                let merged = merge_contributions(contributions);
                if entry_states.get(&successor) != merged.as_ref() {
                    entry_states.insert(successor, merged.unwrap());
                    worklist.push(successor);
                }
            }
        }

        for (address, incoming) in &entry_states {
            let insn = by_address[address];
            if proof_mode {
                if let Some(t) = jump_target_from(insn, incoming) {
                    out.refs.insert(t);
                    out.jump_edges.entry(*address).or_default().insert(t);
                }
            } else if let Some(cs) = incoming_states.get(address) {
                for (_, contribution) in cs {
                    if let Some(t) = jump_target_from(insn, contribution) {
                        out.refs.insert(t);
                        out.jump_edges.entry(*address).or_default().insert(t);
                    }
                }
            }
            if return_call_refs {
                if let Some(cs) = incoming_states.get(address) {
                    for (_, contribution) in cs {
                        let target = call_target_from(insn, contribution)
                            .or_else(|| retained_memory_jump_target_from(insn, contribution));
                        if let Some(t) = target {
                            out.call_refs.insert(t);
                        }
                    }
                }
            }
        }
        if return_call_refs {
            out.call_refs.extend(observed_entry_refs);
        }
        out
    }

    /// cxx_eh_continuations.
    pub fn cxx_eh_continuations(&self, start: u32) -> BTreeSet<u32> {
        self.cxx_eh.get(&start).map(|e| e.0.clone()).unwrap_or_default()
    }

    /// _arm_cxx_eh.
    pub fn arm_cxx_eh(&mut self, start: u32, stmts: Vec<String>, conts: &BTreeSet<u32>) -> Vec<String> {
        let mut out = Vec::with_capacity(stmts.len());
        for stmt in stmts {
            let hit = py_strip(&stmt) == "MEM32(XBOX_FS_BASE) = esp;";
            out.push(stmt);
            if !hit {
                continue;
            }
            let mut cases = conts
                .iter()
                .map(|a| format!("if (g_cxx_eh_resume == 0x{a:08X}u) goto loc_{a:08X};"))
                .collect::<Vec<_>>()
                .join(" ");
            let tails: Vec<u32> = self.cxx_eh[&start].1.iter().copied().collect();
            for a in tails {
                let name = self.lifter.call_target_name(a);
                cases.push_str(&format!(
                    " if (g_cxx_eh_resume == 0x{a:08X}u) {{ g_seh_ebp = ebp; {name}(); return; }}"
                ));
            }
            out.push(format!(
                "if (setjmp(*recomp_cxx_eh_arm(esp))) {{ ebp = g_seh_ebp; {cases} recomp_cxx_eh_lost(0x{start:08X}u, g_cxx_eh_resume); return; }} /* C++ EH frame: catch resumes here */"
            ));
        }
        out
    }

    /// decode_function.
    pub fn decode_function(&mut self, start: u32, end: i64) -> (Vec<Insn>, Vec<BasicBlock>) {
        let recovered = self.recovered_cfg.get(&start).cloned();
        let mut end = end;
        if let Some(r) = &recovered {
            end = r.end;
        }
        if end <= start as i64 {
            return (vec![], vec![]);
        }
        let raw_bytes = match self.read_func_bytes(start as i64, end) {
            Some(r) if !r.is_empty() => r,
            _ => return (vec![], vec![]),
        };
        self.lifter.func_start = start;
        self.lifter.func_end = end as u32;
        let validated = recovered.as_ref().map(|r| &r.jump_tables);
        let mut instructions: Vec<Insn> = match &recovered {
            Some(r) => r.instructions.clone(),
            None => self.disasm.disassemble_function(&raw_bytes, start, end as u32, &[]),
        };
        if instructions.is_empty() {
            return (vec![], vec![]);
        }
        let authoritative = Self::authoritative_jump_tables(&instructions, validated);
        self.lifter.jump_table_targets = authoritative
            .as_ref()
            .map(|a| {
                a.iter()
                    .filter_map(|(k, v)| u32::try_from(*k).ok().map(|k| (k, v.clone())))
                    .collect()
            })
            .unwrap_or_default();
        let coalesced = self.coalesced_function_starts.contains(&start);
        let Census {
            mut imm_refs,
            mut computed_jump_edges,
            mut debug_slide_int3s,
            mut debug_slide_bypasses,
            mut switch_leaders,
        } = self.control_flow_census(&instructions, start, end, coalesced, authoritative.as_ref());

        let stop: HashSet<String> = if coalesced {
            ["ud2", "hlt", "iret", "iretd"].iter().map(|s| s.to_string()).collect()
        } else {
            ["iret", "iretd"].iter().map(|s| s.to_string()).collect()
        };
        let mut resync: BTreeSet<u32> = BTreeSet::new();
        let (blocks, reachable) = loop {
            if recovered.is_none() {
                loop {
                    let addrs: HashSet<u32> = instructions.iter().map(|i| i.address).collect();
                    let new_missing: Vec<u32> = switch_leaders
                        .iter()
                        .filter(|a| !addrs.contains(a) && !resync.contains(a))
                        .copied()
                        .collect();
                    if new_missing.is_empty() {
                        break;
                    }
                    resync.extend(new_missing);
                    let rs: Vec<u32> = resync.iter().copied().collect();
                    instructions = self.disasm.disassemble_function(&raw_bytes, start, end as u32, &rs);
                    if instructions.is_empty() {
                        return (vec![], vec![]);
                    }
                    let c = self.control_flow_census(&instructions, start, end, coalesced, None);
                    imm_refs = c.imm_refs;
                    computed_jump_edges = c.computed_jump_edges;
                    debug_slide_int3s = c.debug_slide_int3s;
                    debug_slide_bypasses = c.debug_slide_bypasses;
                    switch_leaders = c.switch_leaders;
                }
            }
            self.lifter.imm_code_refs = imm_refs.clone();

            let mut forced: BTreeSet<u32> =
                self.forced_leaders.clone().unwrap_or_default().into_iter().collect();
            forced.extend(self.cxx_eh_continuations(start));
            if !forced.is_empty() {
                switch_leaders.extend(forced.iter().copied().filter(|&a| start < a && (a as i64) < end));
            }
            let leaders: Vec<u32> = switch_leaders.iter().copied().collect();
            let mut blocks = build_basic_blocks(&instructions, start, end as u32, &leaders, &stop);
            let block_starts: HashSet<u32> = blocks.iter().map(|b| b.start).collect();
            for block in blocks.iter_mut() {
                let Some(last) = block.instructions.last() else { continue };
                if let Some(es) = computed_jump_edges.get(&last.address) {
                    for &t in es {
                        if block_starts.contains(&t) && !block.successors.contains(&t) {
                            block.successors.push(t);
                        }
                    }
                }
            }
            if coalesced {
                for block in blocks.iter_mut() {
                    let Some(last) = block.instructions.last() else { continue };
                    if let Some(&bypass) = debug_slide_bypasses.get(&last.address) {
                        let slide = last.end_address() as u32;
                        block.successors =
                            block.successors.iter().map(|&s| if s == slide { bypass } else { s }).collect();
                        if !block.successors.contains(&bypass) {
                            block.successors.push(bypass);
                        }
                    }
                    if last.mnemonic == "int3" && !debug_slide_int3s.contains(&last.address) {
                        block.successors = vec![];
                    }
                }
            }
            let by_start: HashMap<u32, usize> =
                blocks.iter().enumerate().map(|(i, b)| (b.start, i)).collect();
            let mut reachable: HashSet<u32> = HashSet::new();
            let mut pending: Vec<u32> = std::iter::once(start).chain(imm_refs.iter().copied()).collect();
            while let Some(address) = pending.pop() {
                if reachable.contains(&address) || !by_start.contains_key(&address) {
                    continue;
                }
                reachable.insert(address);
                pending.extend(blocks[by_start[&address]].successors.iter().copied());
            }
            if recovered.is_some() {
                break (blocks, reachable);
            }
            let new_missing: BTreeSet<u32> = reachable
                .iter()
                .flat_map(|a| blocks[by_start[a]].successors.iter().copied())
                .filter(|t| !by_start.contains_key(t) && start <= *t && (*t as i64) < end)
                .filter(|t| !resync.contains(t))
                .collect();
            if new_missing.is_empty() {
                break (blocks, reachable);
            }
            resync.extend(new_missing);
            let rs: Vec<u32> = resync.iter().copied().collect();
            instructions = self.disasm.disassemble_function(&raw_bytes, start, end as u32, &rs);
            if instructions.is_empty() {
                return (vec![], vec![]);
            }
            let c = self.control_flow_census(&instructions, start, end, coalesced, None);
            imm_refs = c.imm_refs;
            computed_jump_edges = c.computed_jump_edges;
            debug_slide_int3s = c.debug_slide_int3s;
            debug_slide_bypasses = c.debug_slide_bypasses;
            switch_leaders = c.switch_leaders;
        };
        let blocks: Vec<BasicBlock> = blocks.into_iter().filter(|b| reachable.contains(&b.start)).collect();
        let instructions: Vec<Insn> = blocks.iter().flat_map(|b| b.instructions.iter().cloned()).collect();
        (instructions, blocks)
    }

    /// translate_function: one function's C source, or None.
    pub fn translate_function(&mut self, func_addr: u32, func_info: &FuncInfo) -> Option<String> {
        let start = func_addr;
        let recovered_end = self.recovered_cfg.get(&start).map(|r| r.end);
        let end: i64 = match recovered_end {
            Some(e) => e,
            None => match func_info.end.filter(|&e| e != 0) {
                Some(e) => e,
                None => start as i64 + func_info.size.unwrap_or(0),
            },
        };
        if end <= start as i64 {
            return None;
        }
        let name = func_ident(start, func_info.name.as_deref());
        let size = end - start as i64;
        let (instructions, blocks) = self.decode_function(start, end);
        // The decode may have replaced `end` with the recovered one; the same value here.
        self.lifter.caller_cleanup_sites = instructions
            .iter()
            .zip(instructions.iter().skip(1))
            .filter(|(call, following)| {
                call.is_call()
                    && call.end_address() == following.address as u64
                    && following.mnemonic == "add"
                    && following.operands.len() == 2
                    && following.operands[0].ty == OpType::Reg
                    && following.operands[0].reg_name() == "esp"
                    && following.operands[1].ty == OpType::Imm
                    && following.operands[1].imm.is_some_and(|v| v > 0)
            })
            .map(|(call, _)| call.address)
            .collect();
        if blocks.is_empty() {
            return None;
        }

        let cls = self.classification_db.get(&start).cloned().unwrap_or_default();
        let category = cls.category.unwrap_or_else(|| "unknown".to_string());
        let source_file = cls.source_file.unwrap_or_default();
        let abi = self.abi_db.get(&start).cloned().unwrap_or_default();
        let cc = abi.calling_convention.unwrap_or_else(|| "cdecl".to_string());
        let num_params = abi.estimated_params.unwrap_or(0);
        let return_hint = abi.return_hint.unwrap_or_else(|| "int_or_void".to_string());
        let frame_type = abi.frame_type.unwrap_or_else(|| "fpo_leaf".to_string());
        let stack_frame_size = abi.stack_frame_size.unwrap_or(0);

        let mut used_regs = Self::find_used_registers(&instructions);
        let _used_xmm = Self::find_used_xmm(&instructions);
        let has_prologue = Self::func_has_prologue(&instructions);
        let has_fpu = instructions.iter().any(|i| i.mnemonic.starts_with('f'));

        if instructions.iter().any(|i| i.mnemonic == "leave") {
            used_regs.insert("ebp");
        }
        if instructions.iter().any(|i| matches!(i.mnemonic.as_str(), "pushal" | "pushad" | "popal" | "popad")) {
            used_regs.extend(["ebx", "esi", "edi", "ebp"]);
        }

        let last_insn = instructions.last().unwrap();
        let coalesced = self.coalesced_function_starts.contains(&start);
        let jt_arg: Option<HashMap<i64, Vec<u32>>> = if coalesced && self.recovered_cfg.contains_key(&start) {
            Some(self.lifter.jump_table_targets.iter().map(|(k, v)| (*k as i64, v.clone())).collect())
        } else {
            None
        };
        let census = self.control_flow_census(&instructions, start, end, coalesced, jt_arg.as_ref());
        let debug_slide_int3s = &census.debug_slide_int3s;
        let debug_slide_bypasses = &census.debug_slide_bypasses;
        let switch_leaders = &census.switch_leaders;
        let last_is_debug_slide = coalesced && debug_slide_int3s.contains(&last_insn.address);
        let continues_past_end = last_is_debug_slide
            || !(last_insn.is_ret()
                || last_insn.is_jump()
                || matches!(last_insn.mnemonic.as_str(), "int3" | "ud2" | "hlt" | "iret" | "iretd"));
        let mut fallthrough_target: Option<u32> = None;
        let bypasses_to_end = debug_slide_bypasses.values().any(|&v| v as i64 == end);
        if (continues_past_end || bypasses_to_end)
            && self.in_func_db(end)
            && !self.owned_function_starts.contains(&(end as u32))
        {
            fallthrough_target = Some(end as u32);
        }
        if continues_past_end
            && fallthrough_target.is_none()
            && (last_insn.mnemonic == "leave"
                || (last_insn.mnemonic == "pop" && py_strip(&last_insn.op_str) == "ebp"))
            && !self.teardown_reported.contains(&(end, last_insn.address as i64))
        {
            self.teardown_reported.insert((end, last_insn.address as i64));
            let raw_end = match self.section_at(start as i64) {
                Some(s) => format!("0x{:08X}", s.va as i64 + s.raw_size as i64),
                None => "unknown".to_string(),
            };
            let text = py_strip(&format!("{} {}", last_insn.mnemonic, last_insn.op_str)).to_string();
            eprintln!(
                "  WARN: sub_{start:08X} ends on `{text}` at 0x{:08X} with no terminator (section raw end {raw_end})",
                last_insn.address
            );
        }

        let has_tail_jump = instructions.iter().any(|insn| {
            let jt = insn.jump_target.filter(|&t| t != 0);
            (insn.mnemonic == "jmp"
                && (jt.is_some_and(|t| !(start <= t && (t as i64) < end)) || jt.is_none()))
                || (insn.is_cond_jump() && jt.is_some_and(|t| !(start <= t && (t as i64) < end)))
        });
        if has_tail_jump || fallthrough_target.is_some() || instructions.iter().any(|i| i.mnemonic == "call") {
            used_regs.insert("ebp");
        }

        let mut seh_funcs = self.seh_prologs_of();
        if let Some(e) = self.lifter.ctx.seh_epilog {
            seh_funcs.insert(e);
        }
        if !seh_funcs.is_empty()
            && instructions.iter().any(|i| i.call_target.is_some_and(|t| seh_funcs.contains(&t)))
        {
            used_regs.insert("ebp");
        }

        let mut lines: Vec<String> = Vec::new();
        lines.push("/**".into());
        lines.push(format!(" * {name}"));
        lines.push(format!(
            " * Original: 0x{start:08X} - 0x{end:08X} ({size} bytes, {} insns)",
            instructions.len()
        ));
        if category != "unknown" {
            lines.push(format!(" * Category: {category}"));
        }
        if !source_file.is_empty() {
            lines.push(format!(" * Source: {source_file}"));
        }
        lines.push(format!(" * CC: {cc}, {num_params} params, returns {return_hint}"));
        if frame_type == "ebp_frame" {
            lines.push(format!(" * Frame: EBP-based ({stack_frame_size} bytes locals)"));
        } else {
            lines.push(format!(" * Frame: {frame_type}"));
        }
        lines.push(" */".into());
        lines.push(format!("void {name}(void)"));
        lines.push("{".into());
        if self.entry_hooks.contains(&func_addr) {
            lines.push(format!("    extern void sub_{func_addr:08X}_enter(void);"));
            lines.push(format!("    sub_{func_addr:08X}_enter();"));
        }
        if self.trace_functions.contains(&start) {
            lines.push(format!("    RECOMP_TRACE_ENTER(\"{name}\", 0x{start:08X});"));
        }
        self.lifter.trace_exit_name = if self.trace_functions.contains(&start) { Some(name.clone()) } else { None };
        self.lifter.force_return_value = self.force_returns.get(&start).copied();

        if used_regs.contains("ebp") {
            lines.push("    uint32_t ebp = 0;".into());
        }
        if used_regs.contains("ebp") && has_prologue {
            lines.push("    ebp = g_ebp;  /* prologue saves caller's frame */".into());
        } else if used_regs.contains("ebp") {
            lines.push("    ebp = g_ebp;  /* frameless: caller's frame */".into());
        }

        let has_conditionals = instructions.iter().any(|i| {
            i.is_cond_jump()
                || i.mnemonic.starts_with("set")
                || i.mnemonic.starts_with("cmov")
                || i.mnemonic.contains("cmps")
                || i.mnemonic.contains("scas")
        });
        if has_conditionals {
            lines.push("    int _flags = 0; /* fallback flag var */".into());
        }
        if instructions.iter().any(|i| {
            matches!(
                i.mnemonic.as_str(),
                "cmp" | "test" | "bsf" | "bsr" | "cmpxchg" | "lock cmpxchg" | "inc" | "dec" | "imul"
                    | "mul" | "sahf" | "fcomi" | "fcomip" | "fcompi" | "fucomi" | "fucomip" | "fucompi"
            ) || RESULT_SNAPSHOT_SETTERS
                .contains(&i.mnemonic.strip_prefix("lock ").unwrap_or(&i.mnemonic))
        }) {
            lines.push("    uint32_t _fa = 0, _fb = 0;".into());
            lines.push("    int32_t _fas = 0, _fbs = 0;".into());
            lines.push("    (void)_fa; (void)_fb; (void)_fas; (void)_fbs;".into());
        }
        if instructions
            .iter()
            .any(|i| matches!(i.mnemonic.as_str(), "comiss" | "comisd" | "ucomiss" | "ucomisd"))
        {
            lines.push("    double _fca = 0.0, _fcb = 0.0;".into());
            lines.push("    (void)_fca; (void)_fcb;".into());
        }

        let plan = self.flag_boundaries();
        let caller_flags = plan.reads_in.contains(&start);
        let (publish_sites, publish_tail) = self.flag_sites(start, &instructions, fallthrough_target);
        self.lifter.flag_publish_sites = publish_sites.clone();
        self.lifter.flag_live_returns = plan.live_after.clone();
        let has_carry = Self::function_needs_cf(&instructions) || !publish_sites.is_empty() || publish_tail;
        if has_carry {
            let carry_in = if caller_flags { "g_eflags & 1u" } else { "0" };
            lines.push(format!("    int _cf = {carry_in}; /* carry flag */"));
        }
        self.lifter.needs_cf = has_carry;
        self.lifter.publishes_ebp = used_regs.contains("ebp");

        if has_fpu {
            lines.extend(FP_STACK_MACROS.iter().map(|s| s.to_string()));
        }
        if frame_type == "fpo_leaf" && used_regs.contains("ebp") && !has_prologue {
            lines.push("    ebp = g_seh_ebp; /* fpo_leaf: inherit caller's frame */".into());
        }
        lines.push(String::new());

        let mut label_addrs: HashSet<u32> = HashSet::new();
        for bb in &blocks {
            label_addrs.extend(bb.successors.iter().copied());
        }
        for insn in &instructions {
            if let Some(t) = insn.jump_target.filter(|&t| t != 0) {
                if start <= t && (t as i64) < end {
                    label_addrs.insert(t);
                }
            }
        }
        label_addrs.extend(self.lifter.imm_code_refs.iter().copied());
        label_addrs.extend(debug_slide_bypasses.values().copied());
        label_addrs.extend(switch_leaders.iter().copied());
        let insn_addrs: HashSet<u32> = instructions.iter().map(|i| i.address).collect();
        let cxx_conts: BTreeSet<u32> =
            self.cxx_eh_continuations(start).into_iter().filter(|a| insn_addrs.contains(a)).collect();
        label_addrs.extend(cxx_conts.iter().copied());

        // Python's sets of predecessors, in their iteration order.
        let mut pred_sets: HashMap<u32, PySet> = blocks.iter().map(|b| (b.start, PySet::new())).collect();
        for (i, bb) in blocks.iter().enumerate() {
            let Some(last) = bb.instructions.last() else { continue };
            if let Some(&bypass) = debug_slide_bypasses.get(&last.address) {
                if let Some(p) = pred_sets.get_mut(&bypass) {
                    p.add(bb.start);
                    continue;
                }
            }
            for s in &bb.successors {
                if let Some(p) = pred_sets.get_mut(s) {
                    p.add(bb.start);
                }
            }
            if let Some(p) = last.jump_target.and_then(|t| pred_sets.get_mut(&t)) {
                p.add(bb.start);
            }
            let leaves = last.is_ret()
                || matches!(last.mnemonic.as_str(), "jmp" | "ud2" | "hlt" | "iret" | "iretd")
                || (last.mnemonic == "int3" && !debug_slide_int3s.contains(&last.address));
            if !leaves && i + 1 < blocks.len() {
                pred_sets.get_mut(&blocks[i + 1].start).unwrap().add(bb.start);
            }
        }
        let preds: HashMap<u32, Vec<u32>> = pred_sets.iter().map(|(k, v)| (*k, v.to_vec())).collect();

        let mut out_state: HashMap<u32, FlagState> = HashMap::new();
        let mut settled_state: HashMap<u32, FlagState> = HashMap::new();
        let probe = blocks.iter().any(|bb| preds[&bb.start].iter().any(|&p| p >= bb.start));
        if probe {
            let saved_unimplemented = self.lifter.unimplemented.clone();
            for _ in 0..3 {
                let mut changed = false;
                for bb in &blocks {
                    let incoming =
                        incoming_flag_state(&preds[&bb.start], &out_state, bb.start == start, caller_flags);
                    let (_, new_out) = lift_basic_block(&mut self.lifter, &bb.instructions, incoming);
                    let old = out_state.get(&bb.start).cloned().flatten();
                    if !state_eq(&old, &new_out) {
                        out_state.insert(bb.start, new_out);
                        changed = true;
                    }
                }
                if !changed {
                    break;
                }
            }
            self.lifter.unimplemented = saved_unimplemented;
            settled_state = std::mem::take(&mut out_state);
        }

        let mut unseen_entries: BTreeSet<u32> = self.lifter.imm_code_refs.clone();
        for insn in &instructions {
            if insn.mnemonic == "jmp"
                && insn.jump_target.is_none_or(|t| t == 0)
                && !insn.operands.is_empty()
            {
                unseen_entries.extend(self.analyze_switch_table(&insn.operands));
            }
        }
        let mut edge_vars: Vec<String> = Vec::new();
        let mut edge_sets: Vec<(Option<u32>, String, String)> = Vec::new();
        let mut block_lines: HashMap<u32, (usize, usize, bool)> = HashMap::new();
        let mut edge_inits: HashMap<String, String> = HashMap::new();

        for bb in &blocks {
            if label_addrs.contains(&bb.start) || bb.start == start {
                lines.push(format!("loc_{:08X}: ;", bb.start));
            }
            let incoming = {
                let known = if probe { &settled_state } else { &out_state };
                incoming_flag_state(&preds[&bb.start], known, bb.start == start, caller_flags)
            };
            let (mut stmts, new_out) = lift_basic_block(&mut self.lifter, &bb.instructions, incoming.clone());
            out_state.insert(bb.start, new_out);
            if self.cxx_eh.contains_key(&start) {
                stmts = self.arm_cxx_eh(start, stmts, &cxx_conts);
            }

            let entry = bb.start == start;
            if incoming.is_none() && !unseen_entries.contains(&bb.start) && (!entry || caller_flags) {
                let mut sources: Vec<Option<u32>> = preds[&bb.start].iter().map(|&p| Some(p)).collect();
                if entry {
                    sources.push(None);
                }
                let eflags: (String, Vec<Operand>) = ("eflags".to_string(), vec![]);
                let known_map = if probe { &settled_state } else { &out_state };
                let known = |p: Option<u32>| -> Option<&(String, Vec<Operand>)> {
                    match p {
                        None => {
                            if entry {
                                Some(&eflags)
                            } else {
                                None
                            }
                        }
                        Some(p) => known_map.get(&p).and_then(|s| s.as_ref()),
                    }
                };
                if let Some((m, conds)) = edge_flag_plan(&bb.instructions, &sources, &known) {
                    let var = format!("_jf_{:08X}", bb.start);
                    let needle = format!("_flags /* {m}");
                    for stmt in stmts.iter_mut() {
                        if stmt.contains(&needle) {
                            *stmt = stmt.replacen(&needle, &format!("{var} /* {m}"), 1);
                            edge_vars.push(var.clone());
                            for (p, c) in &conds {
                                edge_sets.push((*p, var.clone(), c.clone()));
                            }
                            if entry {
                                let c = conds.iter().find(|(p, _)| p.is_none()).map(|(_, c)| c.clone());
                                edge_inits.insert(var.clone(), c.unwrap());
                            }
                            break;
                        }
                    }
                }
            }

            if self.back_edge_yield {
                stmts = mark_back_edges(bb, stmts);
            }
            let first = lines.len();
            for stmt in &stmts {
                lines.push(format!("    {stmt}"));
            }
            let last = bb.instructions.last();
            block_lines.insert(
                bb.start,
                (first, lines.len(), last.is_some_and(|l| l.is_branch() || l.is_ret())),
            );
            let last = bb.instructions.last().unwrap();
            if let Some(&bypass) = debug_slide_bypasses.get(&last.address) {
                lines.push(format!("    goto loc_{bypass:08X}; /* int 0x2d skips slide int3 */"));
            }
            if self.coalesced_function_starts.contains(&start)
                && (matches!(last.mnemonic.as_str(), "ud2" | "hlt")
                    || (last.mnemonic == "int3" && !debug_slide_int3s.contains(&last.address)))
            {
                lines.push("    return; /* trap ends recovered control flow */".into());
            }
            lines.push(String::new());
        }

        let mut inserts: Vec<(usize, String)> = Vec::new();
        for (p, var, cond) in &edge_sets {
            let (first, stop, transfers) = p.and_then(|p| block_lines.get(&p).copied()).unwrap_or((0, 0, false));
            if stop > first {
                inserts.push((
                    if transfers { stop - 1 } else { stop },
                    format!("    {var} = ({cond}) ? 1 : 0; /* flags of this edge */"),
                ));
            }
        }
        inserts.sort_by_key(|t| std::cmp::Reverse(t.0));
        for (at, text) in inserts {
            lines.insert(at, text);
        }
        if !edge_vars.is_empty() {
            if let Some(decl) = lines.iter().position(|l| l.contains("fallback flag var")) {
                let items: Vec<String> = edge_vars
                    .iter()
                    .map(|v| match edge_inits.get(v) {
                        Some(init) => format!("{v} = ({init}) ? 1 : 0"),
                        None => format!("{v} = 0"),
                    })
                    .collect();
                lines.insert(decl + 1, format!("    int {}; /* per-edge flags of joins */", items.join(", ")));
            }
        }

        if let Some(ft) = fallthrough_target {
            if publish_tail {
                let st = out_state.get(&blocks.last().unwrap().start).cloned().flatten();
                for stmt in publish_flags(
                    st.as_ref().map(|(s, o)| (s.as_str(), o.as_slice())),
                    "flags across call boundary",
                ) {
                    lines.push(format!("    {stmt}"));
                }
            }
            if debug_slide_bypasses.values().any(|&v| v == ft) {
                lines.push(format!("loc_{ft:08X}: ;"));
            }
            let ft_name = self.lifter.call_target_name(ft);
            lines.push(format!("    g_seh_ebp = ebp; {ft_name}(); return; /* fallthrough 0x{ft:08X} */"));
            lines.push(String::new());
        }

        let mut lines = fixup_icall_esp_save(lines);

        let mut defined_labels: HashSet<String> = HashSet::new();
        let mut goto_lines: Vec<(usize, String)> = Vec::new();
        for (idx, line) in lines.iter().enumerate() {
            if let Some(c) = LOC_LABEL_CAP.captures(line) {
                defined_labels.insert(c[1].to_string());
            }
            if let Some(c) = GOTO_LOC.captures(line) {
                goto_lines.push((idx, c[1].to_string()));
            }
        }
        for (idx, target) in goto_lines {
            if !defined_labels.contains(&target) {
                lines[idx] = lines[idx].replace(
                    &format!("goto {target};"),
                    &format!("(void)0; /* goto {target} - dead code, label not in function */"),
                );
            }
        }

        let mut last_label_idx: Option<usize> = None;
        let mut has_stmt_after = false;
        for ri in (0..lines.len()).rev() {
            let s = py_strip(&lines[ri]);
            if s.is_empty() {
                continue;
            }
            if s.starts_with("/*") && s.ends_with("*/") {
                continue;
            }
            if LOC_LABEL.is_match(s) {
                last_label_idx = Some(ri);
                break;
            }
            has_stmt_after = true;
            break;
        }
        if let (Some(i), false) = (last_label_idx, has_stmt_after) {
            lines.insert(i + 1, "    (void)0;".into());
        }

        if has_fpu {
            lines.extend(FP_STACK_UNDEFS.iter().map(|s| s.to_string()));
        }
        lines.push("}".into());
        lines.push(String::new());
        let code = lines.join("\n");
        if self.forced_leaders.as_ref().is_some_and(|f| !f.is_empty()) {
            return Some(code);
        }
        Some(self.split(code))
    }
}

