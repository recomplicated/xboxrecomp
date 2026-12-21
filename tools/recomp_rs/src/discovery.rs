//! tools/recomp/translator.py: the discovery methods of `FunctionTranslator`
//! that `BatchTranslator.__init__` runs (static indirect targets, coalescence,
//! CFG ownership, jump-table entries, C++ EH). They reshape `func_db` and fill
//! the translator's sets and recovered CFGs.
//!
//! Where Python iterates a set whose order reaches a result, the Rust keeps
//! the order: `PySet` for the `entry_points` of `_recover_cfg`. The sets
//! `_indirect_code_refs` returns are ascending here (the Rust port of that
//! method does not keep CPython's order).

use crate::decode::Disassembler;
use crate::insn::{Insn, OpType};
use crate::translator::{FuncInfo, FunctionTranslator, PySet, RecoveredRow};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;

/// STRONG_ENTRY_METHODS.
const STRONG_ENTRY_METHODS: &[&str] = &[
    "entry_point", "call_target", "indirect_call_slot", "seed_vtable_thunk", "static_indirect_table",
    "prologue", "prologue_alt", "tail_jump_target", "tail_jump_alias", "imm_ref_target",
    "data_ptr_target", "external_coalescence",
];
/// _FLAG_READERS.
const FLAG_READERS: &[&str] = &["adc", "sbb", "rcl", "rcr", "pushf", "pushfd", "lahf", "into", "salc"];
/// _FLAG_WRITERS.
const FLAG_WRITERS: &[&str] = &[
    "add", "sub", "cmp", "test", "and", "or", "xor", "inc", "dec", "neg", "shl", "sal", "shr", "sar",
    "mul", "imul", "bsf", "bsr", "bt", "bts", "btr", "btc", "cmpxchg", "xadd", "popf", "popfd", "sahf",
    "comiss", "ucomiss", "comisd", "ucomisd", "fcomi", "fcomip", "fucomi", "fucomip",
];
/// CXX_EH_MAGIC.
const CXX_EH_MAGIC: [u32; 3] = [0x19930520, 0x19930521, 0x19930522];
/// _CXX_EH_INSTALL.
const CXX_EH_INSTALL: [u8; 3] = [0x6a, 0xff, 0x68];
/// _CXX_EH_FS_LOAD.
const CXX_EH_FS_LOAD: [u8; 6] = [0x64, 0xa1, 0, 0, 0, 0];

/// What `_recover_cfg` returns: (instructions, jump_tables, cfg_targets).
/// `order` keeps `jump_tables`' insertion order.
#[derive(Default, Debug)]
pub struct Cfg {
    pub insns: Vec<Insn>,
    pub tables: HashMap<i64, Vec<u32>>,
    pub order: Vec<i64>,
    pub targets: BTreeSet<u32>,
}

pub type CfgRef = Rc<Cfg>;

/// `_reach_memo`: the table-aware CFGs of one discovery run, and the
/// trailing-table extents (keyed ("extent", ...) in Python).
#[derive(Default)]
pub struct ReachMemo {
    reach: HashMap<(u32, i64), Option<CfgRef>>,
    extent: HashMap<(u32, Option<i64>, Option<u32>), Option<CfgRef>>,
}

/// bisect.bisect_right over a sorted slice.
fn bisect_right(v: &[u32], x: i64) -> usize {
    v.partition_point(|&a| (a as i64) <= x)
}

/// bisect.bisect_left.
fn bisect_left(v: &[u32], x: i64) -> usize {
    v.partition_point(|&a| (a as i64) < x)
}

fn hex8(a: i64) -> String {
    format!("0x{a:08X}")
}

fn find_bytes(hay: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if from > hay.len() || needle.len() > hay.len() {
        return None;
    }
    (from..=hay.len() - needle.len()).find(|&i| &hay[i..i + needle.len()] == needle)
}

/// `_stored_immediate`: the immediate a push or memory store passes.
fn stored_immediate(insn: &Insn) -> Option<i64> {
    let ops = &insn.operands;
    let source = if insn.mnemonic == "push" && !ops.is_empty() {
        &ops[0]
    } else if insn.mnemonic == "mov" && ops.len() >= 2 && ops[0].ty == OpType::Mem {
        &ops[1]
    } else {
        return None;
    };
    if source.ty == OpType::Imm { source.imm } else { None }
}

/// `insn.is_terminator`.
fn is_terminator(insn: &Insn) -> bool {
    insn.is_ret() || insn.is_jump()
}

/// `_is_multi_byte_nop`: one instruction that is wide alignment padding.
pub fn is_multi_byte_nop(insn: &Insn) -> bool {
    if insn.size < 2 {
        return false;
    }
    if insn.mnemonic == "nop" {
        return true;
    }
    if insn.mnemonic == "mov" && insn.operands.len() == 2 {
        let (d, s) = (&insn.operands[0], &insn.operands[1]);
        return d.ty == OpType::Reg && s.ty == OpType::Reg && d.reg == s.reg;
    }
    if insn.mnemonic != "lea" || insn.operands.len() != 2 {
        return false;
    }
    let (d, s) = (&insn.operands[0], &insn.operands[1]);
    d.ty == OpType::Reg
        && s.ty == OpType::Mem
        && s.mem_base == d.reg
        && s.mem_index.as_deref().is_none_or(str::is_empty)
        && s.mem_disp == 0
}

/// `_find_static_indirect_ranges`: immediate-backed ranges in functions that call a register.
pub fn find_static_indirect_ranges(instructions: &[Insn], max_bytes: i64) -> Vec<(i64, i64)> {
    let mut constants: HashMap<&str, i64> = HashMap::new();
    let mut ranges: BTreeSet<(i64, i64)> = BTreeSet::new();
    let mut has_indirect_call = false;
    for insn in instructions {
        let ops = &insn.operands;
        if insn.mnemonic == "mov" && ops.len() >= 2 && ops[0].ty == OpType::Reg {
            let dest = ops[0].reg_name();
            let source = &ops[1];
            if source.ty == OpType::Imm {
                if let Some(v) = source.imm {
                    constants.insert(dest, v);
                }
            } else if source.ty == OpType::Reg && constants.contains_key(source.reg_name()) {
                let v = constants[source.reg_name()];
                constants.insert(dest, v);
            } else {
                constants.remove(dest);
            }
        } else if insn.mnemonic == "cmp" && ops.len() >= 2 && ops[0].ty == OpType::Reg && ops[1].ty == OpType::Reg {
            let lower = constants.get(ops[0].reg_name()).copied();
            let upper = constants.get(ops[1].reg_name()).copied();
            if let (Some(l), Some(u)) = (lower, upper) {
                if l < u && l % 4 == 0 && u % 4 == 0 && u - l <= max_bytes {
                    ranges.insert((l, u));
                }
            }
        } else if insn.is_call()
            && insn.call_target.is_none()
            && ops.first().is_some_and(|o| matches!(o.ty, OpType::Reg | OpType::Mem))
        {
            has_indirect_call = true;
        }
    }
    if has_indirect_call { ranges.into_iter().collect() } else { Vec::new() }
}

/// `int(value, 16) if isinstance(value, str) else value` for `called_by` items.
fn caller_value(v: &Value) -> i64 {
    match v {
        Value::String(s) => crate::batch::py_int_base(s, 16).expect("called_by: bad hex"),
        Value::Number(n) => n.as_i64().expect("called_by: bad int"),
        other => panic!("called_by: unexpected {other:?}"),
    }
}

impl FunctionTranslator {
    // ------------------------------------------------------ func_db access

    /// `self.func_db.get(addr)`.
    pub fn finfo(&self, addr: u32) -> Option<&FuncInfo> {
        self.func_index.get(&addr).map(|&i| &self.func_db[i].1)
    }

    /// `self.func_db[addr]` for writing.
    pub fn finfo_mut(&mut self, addr: u32) -> Option<&mut FuncInfo> {
        let i = *self.func_index.get(&addr)?;
        Some(&mut self.func_db[i].1)
    }

    /// `self.func_db[addr] = info` (an existing key keeps its position).
    pub fn fdb_insert(&mut self, addr: u32, info: FuncInfo) {
        if let Some(&i) = self.func_index.get(&addr) {
            self.func_db[i].1 = info;
        } else {
            self.func_index.insert(addr, self.func_db.len());
            self.func_db.push((addr, info));
        }
    }

    /// `info.get("end", addr)`.
    fn fend(&self, addr: u32) -> i64 {
        self.finfo(addr).and_then(|i| i.end).unwrap_or(addr as i64)
    }

    fn sorted_starts(&self) -> Vec<u32> {
        let mut v: Vec<u32> = self.func_db.iter().map(|(a, _)| *a).collect();
        v.sort_unstable();
        v
    }

    fn label_name(&self, target: u32) -> String {
        self.lifter.ctx.label_db.get(&target).cloned().unwrap_or_else(|| format!("sub_{target:08X}"))
    }

    /// `_read_func_bytes(...)` as `bytes or None`: an empty read is None.
    fn read_bytes(&mut self, start: i64, end: i64) -> Option<Vec<u8>> {
        if end < start {
            return None;
        }
        self.read_func_bytes(start, end).filter(|v| !v.is_empty())
    }

    /// `self.disasm.disassemble_function(raw, start, end)`.
    fn decode_range(disasm: &Disassembler, raw: &[u8], start: i64, end: i64) -> Vec<Insn> {
        if end - start <= 0 || end - start > raw.len() as i64 {
            return Vec::new();
        }
        disasm.disassemble_function(raw, start as u32, end as u32, &[])
    }

    /// `_func_has_prologue`.
    fn has_prologue(instructions: &[Insn]) -> bool {
        FunctionTranslator::func_has_prologue(instructions)
    }

    // ------------------------------------------------------------ discovery

    /// `discover_static_indirect_targets`: recover callbacks and the gap
    /// entries their bodies reference.
    pub fn discover_static_indirect_targets(&mut self, coalescing: bool) -> Result<(), String> {
        self.flag_plan = None;
        self.reach_memo = Default::default();
        let mut callers: Option<HashSet<u32>> = None;
        loop {
            let before: HashSet<u32> = self.func_db.iter().map(|(a, _)| *a).collect();
            self.discover_static_pass(coalescing, callers.as_ref())?;
            let new: HashSet<u32> =
                self.func_db.iter().map(|(a, _)| *a).filter(|a| !before.contains(a)).collect();
            if new.is_empty() {
                self.reach_memo = Default::default();
                return Ok(());
            }
            callers = Some(new);
        }
    }

    /// `_reach`: the table-aware CFG of [start, end), once per discovery run.
    fn reach(&mut self, start: u32, end: i64) -> Option<CfgRef> {
        if let Some(v) = self.reach_memo.reach.get(&(start, end)) {
            return v.clone();
        }
        let r = self.recover_cfg(start, end, &PySet::new(), &HashSet::new(), true).map(Rc::new);
        self.reach_memo.reach.insert((start, end), r.clone());
        r
    }

    /// `_follows_code_end`: whether target starts right after a return, jump or padding.
    fn follows_code_end(&mut self, gap_start: i64, target: i64) -> bool {
        if gap_start == target {
            return true;
        }
        let mut position = gap_start.max(target - 64);
        let mut last: Option<Insn> = None;
        while position < target {
            let raw = self.read_bytes(position, target).unwrap_or_default();
            let decoded = Self::decode_range(&self.disasm, &raw, position, target);
            if decoded.is_empty() {
                position += 1;
                continue;
            }
            let l = decoded.into_iter().last().unwrap();
            position = l.end_address() as i64;
            last = Some(l);
            if position < target {
                position += 1;
                last = None;
            }
        }
        last.is_some_and(|l| l.is_ret() || matches!(l.mnemonic.as_str(), "jmp" | "int3" | "nop") || is_multi_byte_nop(&l))
    }

    /// `_table_storage`: the [start, end) bytes that hold a recovered table's arms.
    fn table_storage(&self, table_va: i64, arms: &[u32]) -> (i64, i64) {
        let n = arms.len();
        let size = 4 * n as i64;
        let mut starts: Vec<i64> = (0..=n as i64).map(|back| table_va - 4 * back).collect();
        starts.push(table_va + 4);
        for start in starts {
            let Some(offset) = self.va_to_file_offset(start) else { continue };
            if offset as i64 + size > self.xbe_data.len() as i64 {
                continue;
            }
            let bytes = &self.xbe_data[offset..offset + size as usize];
            if bytes.chunks_exact(4).zip(arms).all(|(c, a)| u32::from_le_bytes(c.try_into().unwrap()) == *a) {
                return (start, start + size);
            }
        }
        (table_va - size, table_va + size + 4)
    }

    /// `_is_pointer_tail_jump`: whether insn tail-calls through a register or plain pointer.
    fn is_pointer_tail_jump(insn: &Insn, tables: &HashMap<i64, Vec<u32>>) -> bool {
        let Some(op) = insn.operands.first() else { return false };
        insn.mnemonic == "jmp"
            && insn.jump_target.is_none()
            && (op.ty == OpType::Reg
                || (op.ty == OpType::Mem
                    && op.mem_index.as_deref().is_none_or(str::is_empty)
                    && !tables.contains_key(&op.mem_disp)))
    }

    /// `_add_caller`: record caller as independent entry evidence for target.
    fn add_caller(&mut self, target: u32, caller: u32) {
        let info = self.finfo_mut(target).expect("add_caller: target not in func_db");
        let mut known: BTreeSet<i64> = info.called_by.iter().flatten().map(caller_value).collect();
        known.insert(caller as i64);
        info.called_by = Some(known.into_iter().map(|v| Value::String(hex8(v))).collect());
    }

    /// `_discover_static_indirect_targets`: scan each newly recovered body once.
    fn discover_static_pass(&mut self, coalescing: bool, callers: Option<&HashSet<u32>>) -> Result<(), String> {
        let original_starts = self.sorted_starts();
        let owner_starts: Vec<u32> = original_starts
            .iter()
            .copied()
            .filter(|&s| self.finfo(s).and_then(|i| i.detection_method.as_deref()) != Some("tail_jump_alias"))
            .collect();
        let mut recovered_callers: BTreeMap<u32, BTreeSet<u32>> = BTreeMap::new();
        let mut strong: HashSet<u32> = HashSet::new();

        let snapshot: Vec<u32> = self.func_db.iter().map(|(a, _)| *a).collect();
        for caller in snapshot {
            if callers.is_some_and(|c| !c.contains(&caller)) {
                continue;
            }
            let mut end = self.fend(caller);
            let has_recovered = self.recovered_cfg.get(&caller).is_some_and(|r| !r.instructions.is_empty());
            let mut instructions: Vec<Insn>;
            if has_recovered {
                let r = &self.recovered_cfg[&caller];
                end = r.end;
                instructions = r.instructions.clone();
            } else {
                let Some(raw) = self.read_bytes(caller as i64, end) else { continue };
                instructions = Self::decode_range(&self.disasm, &raw, caller as i64, end);
            }
            let in_recovered_set = self.recovered_function_starts.contains(&caller);
            let mut reachable: Vec<Insn> = Vec::new();
            if has_recovered {
                reachable = instructions.clone();
            } else if in_recovered_set
                || instructions.iter().filter_map(stored_immediate).any(|imm| {
                    !self.in_func_db(imm) && self.is_code_address(imm)
                })
            {
                reachable = self.reach(caller, end).map(|c| c.insns.clone()).unwrap_or_default();
            }
            if in_recovered_set {
                instructions = reachable.clone();
            }
            let trusted = !self.weak_function_starts.contains(&caller);
            for (lower, upper) in find_static_indirect_ranges(&instructions, 0x10000) {
                let Some(targets) = self.read_static_callback_table(lower, upper, &original_starts) else {
                    continue;
                };
                for target in targets {
                    if self.func_db_has(target) {
                        if coalescing {
                            self.add_caller(target, caller);
                        }
                        continue;
                    }
                    if coalescing {
                        let index = bisect_right(&original_starts, target as i64);
                        if index > 0 {
                            let owner = original_starts[index - 1];
                            if self.coalesced_function_starts.contains(&owner)
                                && (target as i64) < self.finfo(owner).and_then(|i| i.end).expect("owner end")
                            {
                                return Err(format!(
                                    "Static callback 0x{target:08X} lies inside coalesced function 0x{owner:08X}"
                                ));
                            }
                        }
                    }
                    recovered_callers.entry(target).or_default().insert(caller);
                    if trusted {
                        strong.insert(target);
                    }
                }
            }
            if in_recovered_set {
                for insn in &instructions {
                    let target = if insn.is_call() { insn.call_target } else { insn.jump_target };
                    let Some(target) = target else { continue };
                    if !insn.is_call() && (caller as i64) <= target as i64 && (target as i64) < end {
                        continue;
                    }
                    if self.func_db_has(target) {
                        if !((caller as i64) <= target as i64 && (target as i64) < end) {
                            self.add_caller(target, caller);
                        }
                        continue;
                    }
                    recovered_callers.entry(target).or_default().insert(caller);
                    if trusted {
                        strong.insert(target);
                    }
                }
            }
            for insn in &reachable {
                if let Some(imm) = stored_immediate(insn) {
                    if !self.in_func_db(imm) {
                        // imm is a masked 32-bit value.
                        recovered_callers.entry(imm as u32).or_default().insert(caller);
                    }
                }
            }
        }

        let mut claimed_end: i64 = 0;
        for (target, callers) in recovered_callers {
            let next_index = bisect_right(&original_starts, target as i64);
            if next_index == 0 && !strong.contains(&target) {
                continue;
            }
            let next_start = original_starts.get(next_index).copied();
            let next_is_alias = next_start
                .is_some_and(|n| self.finfo(n).and_then(|i| i.detection_method.as_deref()) == Some("tail_jump_alias"));
            let Some(home) = self
                .sections()
                .iter()
                .find(|s| s.va <= target && (target as i64) < s.va as i64 + s.va_size as i64)
                .cloned()
            else {
                continue;
            };
            let mut bound = (home.va as i64 + home.va_size as i64).min(Self::readable_end(&home));
            if let Some(n) = next_start {
                bound = bound.min(n as i64);
            }
            if bound <= target as i64 {
                continue;
            }
            let weak = !strong.contains(&target);
            let previous: Option<(i64, i64, bool)> = if next_index > 0 {
                let p = self.finfo(original_starts[next_index - 1]).unwrap();
                Some((
                    p.addr.unwrap_or(0),
                    p.end.unwrap_or(0),
                    p.detection_method.as_deref() == Some("tail_jump_alias"),
                ))
            } else {
                None
            };
            let (prev_addr, prev_end, prev_alias) = previous.unwrap_or((0, 0, false));
            let mut code_ends: Vec<i64> = vec![claimed_end, prev_addr, prev_end];
            if weak {
                if (target as i64) < claimed_end || !self.is_code_address(target as i64) {
                    continue;
                }
                if prev_alias {
                    let p = self.finfo(original_starts[next_index - 1]).unwrap();
                    let p_addr = p.addr.unwrap();
                    if p.end.unwrap_or(p_addr) > target as i64 {
                        let p_end = p.end.expect("previous end");
                        let body = self.reach(p_addr as u32, p_end);
                        match body {
                            None => continue,
                            Some(b) => {
                                if b.insns.is_empty()
                                    || b.insns.iter().any(|i| i.address <= target && (target as u64) < i.end_address())
                                {
                                    continue;
                                }
                                code_ends.extend(b.insns.iter().map(|i| i.end_address() as i64));
                            }
                        }
                    }
                }
            }
            let owner_index = bisect_right(&owner_starts, target as i64);
            let mut overlapping_owner: Option<(u32, Vec<Insn>, HashMap<i64, Vec<u32>>)> = None;
            let mut owner_addr: Option<u32> = None;
            if owner_index > 0 {
                let oa = owner_starts[owner_index - 1];
                owner_addr = Some(oa);
                let (o_end_opt, o_addr) = {
                    let o = self.finfo(oa).unwrap();
                    (o.end, o.addr.unwrap())
                };
                code_ends.push(o_end_opt.unwrap_or(0));
                if o_end_opt.unwrap_or(o_addr) > target as i64 {
                    if self.coalesced_function_starts.contains(&(o_addr as u32)) {
                        continue;
                    }
                    let guessed = self.recovered_function_starts.contains(&(o_addr as u32));
                    let o_end = o_end_opt.expect("owner end");
                    let Some(recovered_owner) = self.reach(o_addr as u32, o_end) else { continue };
                    let owned = &recovered_owner.insns;
                    let tables = &recovered_owner.tables;
                    let storage: Vec<(i64, i64)> =
                        recovered_owner.order.iter().map(|t| self.table_storage(*t, &tables[t])).collect();
                    if owned.is_empty()
                        || (tables.is_empty() && !guessed)
                        || owned.iter().any(|i| i.end_address() as i64 > target as i64)
                        || storage.iter().any(|&(lo, hi)| o_addr <= lo && lo < o_end && hi > target as i64)
                        || owned.iter().any(|insn| {
                            insn.is_jump()
                                && insn.jump_target.is_none()
                                && !(insn.operands.first().is_some_and(|o| o.ty == OpType::Mem && tables.contains_key(&o.mem_disp)))
                                && !(guessed && Self::is_pointer_tail_jump(insn, tables))
                        })
                    {
                        continue;
                    }
                    code_ends.extend(owned.iter().map(|i| i.end_address() as i64));
                    code_ends.extend(storage.iter().filter(|&&(lo, _)| o_addr <= lo && lo < o_end).map(|&(_, hi)| hi));
                    overlapping_owner = Some((oa, owned.clone(), tables.clone()));
                }
            }
            if !home.is_code {
                continue;
            }
            if weak {
                let gap_start = code_ends.iter().copied().filter(|&e| e <= target as i64).max().unwrap();
                if !self.follows_code_end(gap_start, target as i64) {
                    continue;
                }
            }
            if let Some(oa) = owner_addr {
                let o_end = self.finfo(oa).unwrap().end;
                let next_owner = owner_starts.get(owner_index).copied();
                let key = (oa, o_end, next_owner);
                if !self.reach_memo.extent.contains_key(&key) {
                    let e = self.trailing_table_extent(oa, &owner_starts).map(Rc::new);
                    self.reach_memo.extent.insert(key, e);
                }
                if let Some(ext) = &self.reach_memo.extent[&key] {
                    if ext.insns.iter().any(|i| i.end_address() as i64 > target as i64) {
                        continue;
                    }
                }
            }

            let Some(raw) = self.read_bytes(target as i64, bound) else { continue };
            let mut instructions = Self::decode_range(&self.disasm, &raw, target as i64, bound);
            let falls_into_alias = !instructions.is_empty()
                && next_is_alias
                && instructions.last().unwrap().end_address() == next_start.unwrap() as u64;
            if weak || instructions.is_empty() || !(falls_into_alias || instructions.iter().any(|i| i.is_ret())) {
                let Some(recovered) = self.reach(target, bound) else { continue };
                let decoded = &recovered.insns;
                let tables = &recovered.tables;
                let starts: HashSet<u32> = decoded.iter().map(|i| i.address).collect();
                let call_ends: HashSet<u64> = decoded.iter().filter(|i| i.is_call()).map(|i| i.end_address()).collect();
                let mut closed = !decoded.is_empty();
                let mut backward = false;
                let mut exits = false;
                for insn in decoded {
                    if insn.mnemonic == "int3" && call_ends.contains(&(insn.address as u64)) {
                        exits = true;
                        continue;
                    }
                    if insn.is_ret() {
                        exits = true;
                        continue;
                    }
                    if matches!(insn.mnemonic.as_str(), "int3" | "ud2" | "hlt" | "iret" | "iretd") {
                        closed = false;
                    }
                    if Self::is_pointer_tail_jump(insn, tables) {
                        exits = true;
                        continue;
                    }
                    let mut edges: Vec<i64> = Vec::new();
                    if insn.is_jump() || insn.jump_target.is_some() {
                        edges = match insn.jump_target {
                            Some(t) => vec![t as i64],
                            None => match insn.operands.first() {
                                Some(o) if o.ty == OpType::Mem => {
                                    tables.get(&o.mem_disp).map(|v| v.iter().map(|&x| x as i64).collect()).unwrap_or_default()
                                }
                                _ => Vec::new(),
                            },
                        };
                        if edges.is_empty() {
                            closed = false;
                        }
                    }
                    if insn.mnemonic != "jmp" {
                        edges.push(insn.end_address() as i64);
                    }
                    for &edge in &edges {
                        if edge >= 0 && edge <= u32::MAX as i64 && starts.contains(&(edge as u32)) {
                            continue;
                        }
                        if (insn.mnemonic == "jmp" || Some(edge) == insn.jump_target.map(|t| t as i64))
                            && (self.in_func_db(edge)
                                || (!((target as i64) <= edge && edge < bound) && self.is_code_address(edge)))
                        {
                            exits = true;
                            continue;
                        }
                        closed = false;
                    }
                    backward |= edges.iter().any(|&e| e <= insn.address as i64);
                }
                if !closed || !(backward || exits) {
                    continue;
                }
                instructions = decoded.clone();
                let row = RecoveredRow { end: 0, instructions: decoded.clone(), jump_tables: recovered.tables.clone() };
                self.recovered_cfg.insert(target, row);
            }

            let mut claimed: Vec<Insn> = instructions.clone();
            let mut tables: HashMap<i64, Vec<u32>> =
                self.recovered_cfg.get(&target).map(|r| r.jump_tables.clone()).unwrap_or_default();
            let mut table_order: Vec<i64> = Vec::new();
            if !self.recovered_cfg.contains_key(&target) {
                if let Some(reach) = self.reach(target, bound) {
                    if !reach.insns.is_empty() {
                        claimed = reach.insns.clone();
                        tables = reach.tables.clone();
                        table_order = reach.order.clone();
                    }
                }
            } else {
                table_order = tables.keys().copied().collect();
            }
            let storage: Vec<(i64, i64)> = table_order.iter().map(|t| self.table_storage(*t, &tables[t])).collect();
            let extent = claimed
                .iter()
                .map(|i| i.end_address() as i64)
                .chain(storage.iter().filter(|&&(lo, _)| target as i64 <= lo && lo < bound).map(|&(_, hi)| hi))
                .max()
                .unwrap();
            claimed_end = claimed_end.max(extent);
            if let Some(r) = self.recovered_cfg.get_mut(&target) {
                r.end = extent;
            }
            if let Some((oa, owned, otables)) = overlapping_owner {
                let n = owned.len() as i64;
                let info = self.finfo_mut(oa).unwrap();
                info.end = Some(target as i64);
                info.size = Some(target as i64 - oa as i64);
                info.num_instructions = Some(n);
                self.recovered_cfg.insert(oa, RecoveredRow { end: target as i64, instructions: owned, jump_tables: otables });
            }
            let name = self.label_name(target);
            let info = FuncInfo {
                addr: Some(target as i64),
                start: Some(hex8(target as i64)),
                end: Some(extent),
                size: Some(extent - target as i64),
                name: Some(name),
                section: Some(home.name.clone()),
                confidence: Some(0.9),
                detection_method: Some("static_indirect_table".into()),
                num_instructions: Some(instructions.len() as i64),
                has_prologue: Some(Self::has_prologue(&instructions)),
                calls_to: Some(Vec::new()),
                called_by: Some(callers.iter().map(|&c| Value::from(c)).collect()),
                ..Default::default()
            };
            self.fdb_insert(target, info);
            self.recovered_function_starts.insert(target);
            if weak {
                self.weak_function_starts.insert(target);
            }
        }
        Ok(())
    }

    fn func_db_has(&self, a: u32) -> bool {
        self.func_index.contains_key(&a)
    }

    /// `_read_static_callback_table`: validate and return a bounded table of
    /// static code pointers.
    fn read_static_callback_table(&self, lower: i64, upper: i64, original_starts: &[u32]) -> Option<Vec<u32>> {
        let mut targets = Vec::new();
        let mut entry_va = lower;
        while entry_va < upper {
            let offset = self.va_to_file_offset(entry_va)?;
            if offset + 4 > self.xbe_data.len() {
                return None;
            }
            let target = u32::from_le_bytes(self.xbe_data[offset..offset + 4].try_into().unwrap());
            entry_va += 4;
            if target == 0 || target == 0xFFFF_FFFF {
                continue;
            }
            let index = bisect_right(original_starts, target as i64);
            if index > 0 {
                let p = original_starts[index - 1];
                if self.fend(p) > target as i64 {
                    targets.push(target);
                    continue;
                }
            }
            if index == 0 || index >= original_starts.len() {
                return None;
            }
            let previous = self.finfo(original_starts[index - 1]).unwrap();
            let following = self.finfo(original_starts[index]).unwrap();
            if previous.section != following.section
                || matches!(following.section.as_deref(), Some(".rdata") | Some(".data"))
                || self.va_to_file_offset(target as i64).is_none()
            {
                return None;
            }
            targets.push(target);
        }
        if targets.is_empty() { None } else { Some(targets) }
    }

    /// `_is_strong_entry`: whether an entry has evidence independent of seed recovery.
    pub fn is_strong_entry(&self, addr: u32) -> bool {
        let Some(info) = self.finfo(addr) else { return false };
        info.has_prologue.unwrap_or(false)
            || info.called_by.as_ref().is_some_and(|c| !c.is_empty())
            || info.external_entry.unwrap_or(false)
            || info.detection_method.as_deref().is_some_and(|m| STRONG_ENTRY_METHODS.contains(&m))
            || self.coalesced_function_starts.contains(&addr)
    }

    // ---------------------------------------------------------- ownership

    /// `discover_cfg_ownership`: reassign weak seeds reached through a split computed-jump CFG.
    pub fn discover_cfg_ownership(&mut self) {
        if self.ownership_ready {
            return;
        }
        self.ownership_ready = true;
        self.flag_plan = None;

        let mut by_section: Vec<(String, Vec<u32>)> = Vec::new();
        let mut weak_by_section: HashMap<String, Vec<u32>> = HashMap::new();
        let addrs: Vec<u32> = self.func_db.iter().map(|(a, _)| *a).collect();
        for addr in addrs {
            let section = self.finfo(addr).unwrap().section.clone().unwrap_or_default();
            if self.is_strong_entry(addr) {
                match by_section.iter_mut().find(|(s, _)| *s == section) {
                    Some((_, v)) => v.push(addr),
                    None => by_section.push((section, vec![addr])),
                }
            } else {
                weak_by_section.entry(section).or_default().push(addr);
            }
        }

        for (section, mut strong_starts) in by_section {
            strong_starts.sort_unstable();
            let mut weak_starts = weak_by_section.get(&section).cloned().unwrap_or_default();
            weak_starts.sort_unstable();
            let n = strong_starts.len();
            for index in 0..n.saturating_sub(1) {
                let start = strong_starts[index];
                if self.coalesced_function_starts.contains(&start) {
                    continue;
                }
                let original_end = self.fend(start);
                let upper = strong_starts[index + 1];
                if original_end >= upper as i64 {
                    continue;
                }
                let weak_index = bisect_left(&weak_starts, original_end);
                if weak_index >= weak_starts.len() || weak_starts[weak_index] >= upper {
                    continue;
                }
                let Some(raw_prefix) = self.read_bytes(start as i64, original_end) else { continue };
                let prefix = Self::decode_range(&self.disasm, &raw_prefix, start as i64, original_end);
                let bridges: Vec<u32> = {
                    let mut seen = Vec::new();
                    for insn in &prefix {
                        if insn.is_cond_jump() {
                            if let Some(t) = insn.jump_target {
                                if original_end <= t as i64 && t < upper && !seen.contains(&t) {
                                    seen.push(t);
                                }
                            }
                        }
                    }
                    seen
                };
                let has_indexed_jump = prefix.iter().any(|insn| {
                    insn.is_jump()
                        && insn.jump_target.is_none()
                        && insn.operands.first().is_some_and(|o| o.ty == OpType::Mem && o.mem_index.as_deref().is_some_and(|s| !s.is_empty()))
                });
                if bridges.is_empty() || !has_indexed_jump {
                    continue;
                }
                let stop_addresses: HashSet<u32> =
                    self.func_db.iter().map(|(a, _)| *a).filter(|&a| start < a && a < upper).collect();
                let mut bridge_set = PySet::new();
                for &b in &bridges {
                    bridge_set.add(b);
                }
                let Some(recovered) = self.recover_cfg(start, upper as i64, &bridge_set, &stop_addresses, false) else {
                    continue;
                };
                let owned: BTreeSet<u32> = weak_starts[weak_index..]
                    .iter()
                    .copied()
                    .filter(|&a| a < upper && recovered.targets.contains(&a))
                    .collect();
                let falls_into: BTreeSet<u32> =
                    recovered.insns.iter().filter(|i| !is_terminator(i)).map(|i| i.end_address() as u32).collect();
                if owned.is_empty()
                    || owned.iter().chain(falls_into.iter()).any(|a| self.protected_function_starts.contains(a))
                {
                    continue;
                }
                self.owned_function_starts.extend(owned);
                let end = recovered.insns.iter().map(|i| i.end_address() as i64).max().unwrap();
                self.recovered_cfg.insert(
                    start,
                    RecoveredRow { end, instructions: recovered.insns, jump_tables: recovered.tables },
                );
            }
        }
    }

    /// `discover_jump_table_entries`: give a callable entry to each switch arm
    /// the lifter cannot inline.
    pub fn discover_jump_table_entries(&mut self) {
        self.flag_plan = None;
        self.extend_over_trailing_tables();
        let mut sites: Vec<(u32, i64, i64)> = Vec::new();
        let addrs: Vec<u32> = self.func_db.iter().map(|(a, _)| *a).collect();
        for start in addrs {
            if self.owned_function_starts.contains(&start) {
                continue;
            }
            let collect = |instructions: &[Insn], end: i64, known: &HashMap<i64, Vec<u32>>, sites: &mut Vec<(u32, i64, i64)>| {
                for insn in instructions {
                    if insn.mnemonic != "jmp"
                        || insn.jump_target.is_some_and(|t| t != 0)
                        || insn.operands.first().is_none_or(|o| o.ty != OpType::Mem)
                    {
                        continue;
                    }
                    let operand = &insn.operands[0];
                    if known.contains_key(&operand.mem_disp) {
                        continue;
                    }
                    let has_index = operand.mem_index.as_deref().is_some_and(|s| !s.is_empty());
                    let has_base = operand.mem_base.as_deref().is_some_and(|s| !s.is_empty());
                    if has_index && !has_base {
                        sites.push((start, end, operand.mem_disp));
                    }
                }
            };
            if let Some(r) = self.recovered_cfg.get(&start) {
                collect(&r.instructions, r.end, &r.jump_tables, &mut sites);
            } else {
                let end = self.fend(start);
                let instructions = match self.read_bytes(start as i64, end) {
                    Some(raw) => Self::decode_range(&self.disasm, &raw, start as i64, end),
                    None => Vec::new(),
                };
                collect(&instructions, end, &HashMap::new(), &mut sites);
            }
        }

        let tables: Vec<i64> = sites.iter().map(|s| s.2).collect::<BTreeSet<_>>().into_iter().collect();
        let mut arms: BTreeMap<u32, (BTreeSet<u32>, i64)> = BTreeMap::new();
        for &(start, end, table) in &sites {
            let following = tables.partition_point(|&t| t <= table);
            let mut limit = table + 4 * 256;
            if following < tables.len() {
                limit = limit.min(tables[following]);
            }
            let targets = self.read_bounded_jump_table(table, start as i64, limit);
            if targets.iter().all(|&t| start <= t && (t as i64) < end) {
                continue;
            }
            for target in targets {
                if !self.func_db_has(target) {
                    let e = arms.entry(target).or_insert_with(|| (BTreeSet::new(), table));
                    e.0.insert(start);
                    e.1 = e.1.min(table);
                }
            }
        }

        for (target, (callers, upper)) in arms {
            let Some(recovered) = self.recover_cfg(target, upper, &PySet::new(), &HashSet::new(), false) else {
                continue;
            };
            if recovered.insns.is_empty() {
                continue;
            }
            let end = recovered.insns.iter().map(|i| i.end_address() as i64).max().unwrap();
            if !self.arm_is_whole(target, &recovered.insns) {
                continue;
            }
            let enclosing = *callers.iter().max().unwrap();
            let section = self.finfo(enclosing).unwrap().section.clone().unwrap_or_default();
            let name = self.label_name(target);
            let info = FuncInfo {
                addr: Some(target as i64),
                start: Some(hex8(target as i64)),
                end: Some(end),
                size: Some(end - target as i64),
                name: Some(name),
                section: Some(section),
                confidence: Some(0.9),
                detection_method: Some("jump_table_arm".into()),
                num_instructions: Some(recovered.insns.len() as i64),
                has_prologue: Some(false),
                calls_to: Some(Vec::new()),
                called_by: Some(callers.iter().map(|&c| Value::from(c)).collect()),
                ..Default::default()
            };
            self.fdb_insert(target, info);
            self.recovered_cfg.insert(
                target,
                RecoveredRow { end, instructions: recovered.insns, jump_tables: recovered.tables },
            );
            self.jump_table_entry_starts.insert(target);
        }
    }

    /// `_extend_over_trailing_tables`: extend a function cut at its own inline jump tables.
    fn extend_over_trailing_tables(&mut self) {
        let bounds: Vec<u32> = {
            let mut v: Vec<u32> = self
                .func_db
                .iter()
                .filter(|(_, i)| i.detection_method.as_deref() != Some("tail_jump_alias"))
                .map(|(a, _)| *a)
                .collect();
            v.sort_unstable();
            v
        };
        for &start in &bounds {
            if self.owned_function_starts.contains(&start) || self.recovered_cfg.contains_key(&start) {
                continue;
            }
            let Some(extent) = self.trailing_table_extent(start, &bounds) else { continue };
            let end = self.fend(start);
            let new_end = extent.insns.iter().map(|i| i.end_address() as i64).max().unwrap();
            let info = self.finfo_mut(start).unwrap();
            info.end = Some(new_end);
            info.size = Some(new_end - start as i64);
            info.num_instructions = Some(extent.insns.len() as i64);
            self.recovered_cfg.insert(
                start,
                RecoveredRow { end: new_end, instructions: extent.insns.clone(), jump_tables: extent.tables.clone() },
            );
            eprintln!(
                "Extended 0x{start:08X} from 0x{end:08X} to 0x{new_end:08X} over its inline jump tables"
            );
        }
    }

    /// `_trailing_table_extent`: the CFG through start's trailing tables and arms, or None.
    fn trailing_table_extent(&mut self, start: u32, bounds: &[u32]) -> Option<Cfg> {
        let end = self.fend(start);
        let mut following = bisect_right(bounds, start as i64);
        if following >= bounds.len() || (bounds[following] as i64) <= end {
            return None;
        }
        let raw = self.read_bytes(start as i64, end)?;
        let tables: Vec<i64> = Self::decode_range(&self.disasm, &raw, start as i64, end)
            .iter()
            .filter(|i| {
                i.mnemonic == "jmp"
                    && i.jump_target.is_none()
                    && i.operands.first().is_some_and(|o| {
                        o.ty == OpType::Mem
                            && o.mem_index.as_deref().is_some_and(|s| !s.is_empty())
                            && o.mem_base.as_deref().is_none_or(str::is_empty)
                    })
            })
            .map(|i| i.operands[0].mem_disp)
            .collect();
        while following < bounds.len()
            && tables.iter().any(|&t| 0 <= t - bounds[following] as i64 && t - (bounds[following] as i64) < 4)
            && !self.is_strong_entry(bounds[following])
        {
            following += 1;
        }
        if following >= bounds.len() {
            return None;
        }
        let mut upper = bounds[following] as i64;
        if let Some(section) = self.section_at(start as i64) {
            if section.is_code {
                upper = upper.min(Self::readable_end(section));
            }
        }
        if !tables.iter().any(|&t| start as i64 <= t && t < upper) {
            return None;
        }
        let recovered = self.recover_cfg(start, upper, &PySet::new(), &HashSet::new(), false)?;
        if recovered.tables.is_empty() {
            return None;
        }
        let new_end = recovered.insns.iter().map(|i| i.end_address() as i64).max().unwrap();
        if new_end <= end || !self.arm_is_whole(start, &recovered.insns) {
            return None;
        }
        Some(recovered)
    }

    /// `_arm_is_whole`: whether a recovered arm can run as a function of its own.
    fn arm_is_whole(&self, target: u32, instructions: &[Insn]) -> bool {
        let by_address: HashMap<u32, &Insn> = instructions.iter().map(|i| (i.address, i)).collect();
        let has_body = |address: u32| -> bool {
            self.finfo(address)
                .is_some_and(|info| !self.owned_function_starts.contains(&address) && info.end.unwrap_or(address as i64) > address as i64)
        };
        for insn in instructions {
            let destination = if insn.is_call() { insn.call_target } else { insn.jump_target };
            if let Some(d) = destination {
                if !((insn.is_branch() && by_address.contains_key(&d)) || has_body(d)) {
                    return false;
                }
            }
            if !is_terminator(insn) && !by_address.contains_key(&(insn.end_address() as u32)) {
                return false;
            }
        }
        let mut cur = by_address.get(&target).copied();
        while let Some(insn) = cur {
            let m = insn.mnemonic.as_str();
            let reads = FLAG_READERS.contains(&m)
                || m.starts_with("set")
                || m.starts_with("cmov")
                || m.starts_with("fcmov")
                || (insn.is_cond_jump() && !matches!(m, "loop" | "jecxz" | "jcxz"));
            if reads {
                return false;
            }
            if FLAG_WRITERS.contains(&m) || insn.is_call() || insn.is_branch() || insn.is_ret() {
                break;
            }
            cur = by_address.get(&(insn.end_address() as u32)).copied();
        }
        true
    }

    /// `_read_bounded_jump_table`: entries in [table_va, limit) that point into [lower, table_va).
    fn read_bounded_jump_table(&self, table_va: i64, lower: i64, limit: i64) -> Vec<u32> {
        let mut targets = Vec::new();
        let mut entry_va = table_va;
        while entry_va < limit {
            let Some(offset) = self.va_to_file_offset(entry_va) else { break };
            if offset + 4 > self.xbe_data.len() {
                break;
            }
            let target = u32::from_le_bytes(self.xbe_data[offset..offset + 4].try_into().unwrap());
            if !(lower <= target as i64 && (target as i64) < table_va) {
                if entry_va == table_va {
                    entry_va += 4;
                    continue;
                }
                break;
            }
            targets.push(target);
            entry_va += 4;
        }
        targets
    }

    /// `_read_local_jump_table`: the contiguous pointer cluster around an indexed-jump base.
    fn read_local_jump_table(
        &self,
        table_va: i64,
        lower: i64,
        upper: i64,
        min_entry_va: Option<i64>,
    ) -> Vec<u32> {
        let max_entries: i64 = 256;
        let scan = |step: i64, first: i64| -> Vec<u32> {
            let mut targets = Vec::new();
            for index in first..max_entries + first {
                let entry_va = table_va + step * index * 4;
                if min_entry_va.is_some_and(|m| entry_va < m) {
                    break;
                }
                let Some(offset) = self.va_to_file_offset(entry_va) else { break };
                if offset + 4 > self.xbe_data.len() {
                    break;
                }
                let target = u32::from_le_bytes(self.xbe_data[offset..offset + 4].try_into().unwrap());
                if !(lower <= target as i64 && (target as i64) < upper) {
                    break;
                }
                targets.push(target);
            }
            targets
        };
        let mut backward = scan(-1, 1);
        let mut forward = scan(1, 0);
        if forward.is_empty() && backward.len() < 2 {
            forward = scan(1, 1);
            backward = Vec::new();
        }
        if backward.len() + forward.len() < 2 {
            return Vec::new();
        }
        backward.reverse();
        backward.extend(forward);
        backward
    }

    /// `_recover_cfg`: decode direct CFG edges and local indexed-table destinations.
    pub fn recover_cfg(
        &mut self,
        start: u32,
        upper: i64,
        bridge_targets: &PySet,
        stop_addresses: &HashSet<u32>,
        coalescing: bool,
    ) -> Option<Cfg> {
        let raw = self.read_bytes(start as i64, upper)?;
        let mut entry_points = PySet::new();
        entry_points.add(start);
        entry_points.update_set(bridge_targets);
        let mut jump_tables: HashMap<i64, Vec<u32>> = HashMap::new();
        let mut order: Vec<i64> = Vec::new();
        let stop_mnemonics: HashSet<String> = if coalescing {
            ["int3", "ud2", "hlt", "iret", "iretd"].iter().map(|s| s.to_string()).collect()
        } else {
            ["iret", "iretd"].iter().map(|s| s.to_string()).collect()
        };
        loop {
            let instructions = if upper - start as i64 <= 0 || upper - start as i64 > raw.len() as i64 {
                Vec::new()
            } else {
                self.disasm.disassemble_cfg(
                    &raw,
                    start,
                    upper as u32,
                    &entry_points.to_vec(),
                    stop_addresses,
                    &stop_mnemonics,
                )
            };
            let mut changed = false;
            if coalescing {
                let cje = self.computed_jump_edges(&instructions, start, upper, Some(&jump_tables));
                let refs = self.indirect_code_refs(&instructions, start, upper, coalescing, false, false, &cje).refs;
                if refs.iter().any(|r| !entry_points.contains(*r)) {
                    let mut s = PySet::new();
                    for r in &refs {
                        s.add(*r);
                    }
                    entry_points.update_set(&s);
                    changed = true;
                }
                let refs_v: Vec<&Insn> = instructions.iter().collect();
                let debug_slides = Self::debug_slide_int3s(&refs_v, true, &BTreeSet::new());
                let mut slide = PySet::new();
                let mut any_new = false;
                for insn in &instructions {
                    if debug_slides.contains(&insn.address) && (insn.end_address() as i64) < upper {
                        let e = insn.end_address() as u32;
                        slide.add(e);
                        if !entry_points.contains(e) {
                            any_new = true;
                        }
                    }
                }
                if any_new {
                    entry_points.update_set(&slide);
                    changed = true;
                }
            }
            for insn in &instructions {
                if !insn.is_jump() || insn.jump_target.is_some() {
                    continue;
                }
                let Some(operand) = insn.operands.first().filter(|o| o.ty == OpType::Mem) else { continue };
                if operand.mem_seg.as_deref() == Some("fs") {
                    continue;
                }
                let has_index = operand.mem_index.as_deref().is_some_and(|s| !s.is_empty());
                let has_base = operand.mem_base.as_deref().is_some_and(|s| !s.is_empty());
                if !(has_index || has_base) {
                    continue;
                }
                if has_index && has_base {
                    continue;
                }
                if has_base && !coalescing {
                    continue;
                }
                if has_index && operand.mem_scale != 4 {
                    continue;
                }
                let table_va = operand.mem_disp;
                if self.va_to_file_offset(table_va).is_none() {
                    continue;
                }
                let embedded = start as i64 <= table_va && table_va < upper;
                if !embedded {
                    let table_section = self
                        .sections()
                        .iter()
                        .find(|s| s.va as i64 <= table_va && table_va + 4 <= s.va as i64 + s.raw_size as i64);
                    if table_section.is_none_or(|s| s.is_code) {
                        continue;
                    }
                }
                let minimum = if embedded {
                    instructions
                        .iter()
                        .map(|i| i.end_address() as i64)
                        .filter(|&e| e <= table_va)
                        .max()
                        .unwrap_or(start as i64)
                } else {
                    table_va
                };
                let targets =
                    self.read_local_jump_table(table_va, start as i64, upper, if coalescing { Some(minimum) } else { None });
                if targets.is_empty() {
                    continue;
                }
                if !jump_tables.contains_key(&table_va) {
                    order.push(table_va);
                }
                jump_tables.insert(table_va, targets.clone());
                for t in targets {
                    if !entry_points.contains(t) {
                        entry_points.add(t);
                        changed = true;
                    }
                }
            }
            if !changed {
                let mut cfg_targets: BTreeSet<u32> = instructions
                    .iter()
                    .filter_map(|i| i.jump_target)
                    .filter(|&t| start <= t && (t as i64) < upper)
                    .collect();
                for t in jump_tables.values() {
                    cfg_targets.extend(t.iter().copied());
                }
                return Some(Cfg { insns: instructions, tables: jump_tables, order, targets: cfg_targets });
            }
        }
    }

    // --------------------------------------------------------- coalescence

    /// `_alignment_padding_gaps`: gap starts that hold a wide alignment no-op sequence.
    fn alignment_padding_gaps(&mut self, target: u32, end: i64, instructions: &[Insn]) -> HashSet<i64> {
        let mut covered: BTreeMap<u32, i64> = BTreeMap::new();
        for i in instructions {
            covered.insert(i.address, i.end_address() as i64);
        }
        let mut gaps = HashSet::new();
        let mut cursor = target as i64;
        for (&address, &cov_end) in &covered {
            if address as i64 > cursor {
                if cursor >= end {
                    break;
                }
                let raw_gap = self.read_bytes(cursor, end);
                let decoded = match &raw_gap {
                    Some(raw) => Self::decode_range(&self.disasm, raw, cursor, end),
                    None => Vec::new(),
                };
                if !decoded.is_empty() && is_multi_byte_nop(&decoded[0]) {
                    let mut padding_end = cursor;
                    for insn in &decoded {
                        if insn.address as i64 != padding_end
                            || insn.end_address() as i64 > address as i64
                            || (insn.mnemonic != "nop" && !is_multi_byte_nop(insn))
                        {
                            break;
                        }
                        padding_end = insn.end_address() as i64;
                        if padding_end == address as i64 {
                            if covered.contains_key(&address) {
                                gaps.insert(cursor);
                            }
                            break;
                        }
                    }
                }
            }
            cursor = cursor.max(cov_end);
        }
        gaps
    }

    /// `_is_alignment_padding_range`: whether an exact byte range is proven alignment padding.
    fn is_alignment_padding_range(&mut self, start: i64, end: i64) -> bool {
        let Some(raw) = self.read_bytes(start, end) else { return false };
        let decoded = Self::decode_range(&self.disasm, &raw, start, end);
        if decoded.is_empty() || !is_multi_byte_nop(&decoded[0]) {
            return false;
        }
        let mut cursor = start;
        for insn in &decoded {
            if insn.address as i64 != cursor
                || insn.end_address() as i64 > end
                || (insn.mnemonic != "nop" && !is_multi_byte_nop(insn))
            {
                return false;
            }
            cursor = insn.end_address() as i64;
        }
        cursor == end
    }

    /// `coalesce_function`: merge an explicitly named set of false interior function starts.
    pub fn coalesce_function(&mut self, target: u32, end: u32, expected_starts: &[u32]) -> Result<(), String> {
        self.flag_plan = None;
        let reject = |reason: &str| -> Result<(), String> {
            Err(format!("Invalid recovery coalescence 0x{target:08X}->0x{end:08X}: {reason}"))
        };
        if self.ownership_ready {
            return reject("coalesce before discovering CFG ownership");
        }
        if !self.func_db_has(target) {
            return reject("start is not a detected function");
        }
        if end <= target {
            return reject("end does not follow start");
        }
        if self.fend(target) > end as i64 {
            return reject("requested end shrinks the existing owner");
        }
        if self.func_db.iter().any(|(s, i)| *s < target && i.end.unwrap_or(*s as i64) > target as i64) {
            return reject("preceding function overlaps the requested owner");
        }
        let section = self
            .sections()
            .iter()
            .find(|s| {
                s.is_code
                    && s.va <= target
                    && end as i64 <= s.va as i64 + s.va_size as i64
                    && end as i64 <= Self::readable_end(s)
            })
            .cloned();
        let Some(section) = section else { return reject("extent is not backed by one code section") };

        let expected: Vec<u32> = expected_starts.to_vec();
        let uniq_sorted: Vec<u32> = expected.iter().copied().collect::<BTreeSet<_>>().into_iter().collect();
        if expected.is_empty() || expected != uniq_sorted || expected.iter().any(|&s| s <= target || s >= end) {
            return reject("coalesce_starts must be sorted unique interior starts");
        }
        let actual: Vec<u32> = {
            let mut v: Vec<u32> = self.func_db.iter().map(|(a, _)| *a).filter(|&s| target < s && s < end).collect();
            v.sort_unstable();
            v
        };
        if actual != expected {
            let formatted: Vec<String> = actual.iter().map(|s| format!("0x{s:08X}")).collect();
            return reject(&format!("current interior starts are [{}]", formatted.join(", ")));
        }
        if let Some(p) = actual.iter().find(|s| self.protected_function_starts.contains(s)) {
            return reject(&format!("interior start 0x{p:08X} is protected by manual code"));
        }
        if let Some(s) = actual.iter().find(|&&s| self.is_strong_entry(s)) {
            return reject(&format!("interior start 0x{s:08X} has independent evidence"));
        }
        if let Some(s) = actual.iter().find(|&&s| self.fend(s) > end as i64) {
            return reject(&format!("interior function 0x{s:08X} crosses end"));
        }

        let current_starts = self.sorted_starts();
        let next_index = bisect_left(&current_starts, end as i64);
        let mut analysis_end = Self::readable_end(&section).min(section.va as i64 + section.va_size as i64);
        if next_index < current_starts.len() {
            analysis_end = analysis_end.min(current_starts[next_index] as i64);
        }
        let Some(recovered) = self.recover_cfg(target, analysis_end, &PySet::new(), &HashSet::new(), true) else {
            return reject("could not decode CFG");
        };
        let instructions = &recovered.insns;
        let jump_tables = &recovered.tables;
        let padding = self.alignment_padding_gaps(target, end as i64, instructions);
        for (lower, upper) in find_static_indirect_ranges(instructions, 0x10000) {
            let callbacks = self.read_static_callback_table(lower, upper, &current_starts);
            if callbacks.is_some_and(|c| c.iter().any(|&cb| target < cb && cb < end)) {
                return reject("interior start is a callback from the requested owner");
            }
        }
        if instructions.iter().any(|i| i.is_call() && i.call_target.is_some_and(|t| actual.contains(&t))) {
            return reject("interior start is called from the requested owner");
        }
        if instructions.iter().any(|i| {
            i.mnemonic == "jmp"
                && i.jump_target.is_none_or(|t| t == 0)
                && i.operands.first().is_some_and(|o| o.ty == OpType::Mem && o.mem_seg.as_deref() == Some("fs"))
        }) {
            return reject("segmented indirect jump cannot prove local ownership");
        }
        let cje = self.computed_jump_edges(instructions, target, end as i64, Some(jump_tables));
        let ind = self.indirect_code_refs(instructions, target, end as i64, true, true, false, &cje);
        if actual.iter().any(|a| ind.call_refs.contains(a)) {
            return reject("interior start is called from the requested owner");
        }
        if instructions.is_empty() || instructions[0].address != target {
            return reject("CFG does not start at the requested start");
        }
        let mut covered_end = target as i64;
        for insn in instructions {
            if padding.contains(&covered_end) && insn.address as i64 > covered_end {
                covered_end = insn.address as i64;
            }
            if insn.address as i64 > covered_end {
                let gap = self.read_bytes(covered_end, insn.address as i64);
                for table_va in &recovered.order {
                    let targets = &jump_tables[table_va];
                    let table: Vec<u8> = targets.iter().flat_map(|t| t.to_le_bytes()).collect();
                    let mut offset = gap.as_ref().and_then(|g| find_bytes(g, &table, 0));
                    while let Some(off) = offset {
                        let table_start = covered_end + off as i64;
                        let table_end = table_start + table.len() as i64;
                        let before = table_start == covered_end || self.is_alignment_padding_range(covered_end, table_start);
                        let after = table_end == insn.address as i64
                            || self.is_alignment_padding_range(table_end, insn.address as i64);
                        if table_start <= *table_va
                            && *table_va < table_end
                            && (*table_va - table_start) % 4 == 0
                            && before
                            && after
                        {
                            covered_end = insn.address as i64;
                            break;
                        }
                        offset = gap.as_ref().and_then(|g| find_bytes(g, &table, off + 1));
                    }
                    if covered_end == insn.address as i64 {
                        break;
                    }
                }
            }
            if insn.address as i64 != covered_end {
                return reject(&format!("CFG gap at 0x{covered_end:08X}"));
            }
            if insn.end_address() as i64 > end as i64 {
                return reject(&format!("CFG reaches 0x{:08X}, past the requested end", insn.end_address()));
            }
            covered_end = insn.end_address() as i64;
        }
        if covered_end != end as i64 {
            return reject(&format!("CFG covers through 0x{covered_end:08X}, not the requested end"));
        }

        let original_end = self.fend(target);
        for &start in &actual {
            self.fdb_remove(start);
            self.recovered_cfg.remove(&start);
            self.owned_function_starts.remove(&start);
            self.recovered_function_starts.remove(&start);
        }
        let calls: BTreeSet<String> = instructions
            .iter()
            .filter(|i| i.is_call())
            .filter_map(|i| i.call_target)
            .map(|t| hex8(t as i64))
            .collect();
        let n = instructions.len() as i64;
        let existing = self.finfo_mut(target).unwrap();
        existing.end = Some(end as i64);
        existing.size = Some(end as i64 - target as i64);
        existing.num_instructions = Some(n);
        existing.detection_method = Some("external_coalescence".into());
        existing.calls_to = Some(calls.into_iter().map(Value::String).collect());
        self.recovered_cfg.insert(
            target,
            RecoveredRow { end: end as i64, instructions: recovered.insns.clone(), jump_tables: recovered.tables.clone() },
        );
        self.coalesced_function_starts.insert(target);
        eprintln!(
            "Coalesced detected function 0x{target:08X} from 0x{original_end:08X} to 0x{end:08X}, removing {} false interior starts ({} instructions)",
            actual.len(),
            n
        );
        Ok(())
    }

    /// `del self.func_db[addr]`.
    fn fdb_remove(&mut self, addr: u32) {
        if let Some(i) = self.func_index.remove(&addr) {
            self.func_db.remove(i);
            for (j, (a, _)) in self.func_db.iter().enumerate().skip(i) {
                self.func_index.insert(*a, j);
            }
        }
    }

    // ----------------------------------------------------------- C++ EH

    /// `_img_bytes`.
    fn img_bytes(&self, va: i64, n: usize) -> Option<&[u8]> {
        let off = self.va_to_file_offset(va)?;
        if off + n > self.xbe_data.len() {
            return None;
        }
        Some(&self.xbe_data[off..off + n])
    }

    /// `_img_u32`.
    fn img_u32(&self, va: i64) -> Option<u32> {
        self.img_bytes(va, 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }

    /// `_cxx_funcinfo`.
    fn cxx_funcinfo(&self, stub: u32) -> Option<u32> {
        let b = self.img_bytes(stub as i64, 10)?;
        if b[0] != 0xB8 || b[5] != 0xE9 {
            return None;
        }
        let fi = u32::from_le_bytes(b[1..5].try_into().unwrap());
        self.img_u32(fi as i64).is_some_and(|m| CXX_EH_MAGIC.contains(&m)).then_some(fi)
    }

    /// `discover_cxx_eh`: functions that install MSVC C++ EH frames. Returns
    /// the funclets that are not function starts.
    pub fn discover_cxx_eh(&mut self) -> BTreeSet<u32> {
        self.cxx_eh = HashMap::new();
        self.cxx_eh_funcinfo = HashMap::new();
        let mut missing: BTreeSet<u32> = BTreeSet::new();
        let starts = self.sorted_starts();
        for start in starts {
            let info = self.finfo(start).unwrap();
            let end = match info.end {
                Some(e) if e != 0 => e,
                _ => start as i64 + info.size.unwrap_or(0),
            };
            if end <= start as i64 || end - start as i64 > 0x100000 {
                continue;
            }
            let Some(raw) = self.img_bytes(start as i64, (end - start as i64) as usize) else { continue };
            let raw = raw.to_vec();
            if raw.is_empty() {
                continue;
            }
            let mut i = find_bytes(&raw, &CXX_EH_INSTALL, 0);
            while let Some(pos) = i {
                if raw.get(pos + 7..pos + 13) == Some(&CXX_EH_FS_LOAD[..]) {
                    let stub = u32::from_le_bytes(raw[pos + 3..pos + 7].try_into().unwrap());
                    if let Some(fi) = self.cxx_funcinfo(stub) {
                        let (conts, tails, refs) = self.cxx_eh_tables(fi, start, end);
                        let ent = self.cxx_eh.entry(start).or_default();
                        ent.0.extend(conts);
                        ent.1.extend(tails);
                        self.cxx_eh_funcinfo.insert(start, fi);
                        missing.extend(refs.into_iter().filter(|&a| !self.func_db_has(a)));
                    }
                }
                i = find_bytes(&raw, &CXX_EH_INSTALL, pos + 1);
            }
        }
        let n_try = self.cxx_eh.values().filter(|e| !e.0.is_empty() || !e.1.is_empty()).count();
        println!("  C++ EH: {} functions install frames, {} with catch continuations", self.cxx_eh.len(), n_try);
        for a in &missing {
            println!("  C++ EH: WARNING funclet 0x{a:08X} is not a function start; seed it");
        }
        missing
    }

    /// `_cxx_eh_tables`: continuations and funclet addresses of one FuncInfo.
    fn cxx_eh_tables(&self, fi: u32, start: u32, end: i64) -> (BTreeSet<u32>, BTreeSet<u32>, BTreeSet<u32>) {
        let (mut conts, mut tails, mut refs) = (BTreeSet::new(), BTreeSet::new(), BTreeSet::new());
        let fi = fi as i64;
        let max_state = self.img_u32(fi + 4).unwrap_or(0) as i64;
        let umap = self.img_u32(fi + 8).unwrap_or(0) as i64;
        let n_try = self.img_u32(fi + 12).unwrap_or(0) as i64;
        let tmap = self.img_u32(fi + 16).unwrap_or(0) as i64;
        for st in 0..max_state.min(4096) {
            if let Some(act) = self.img_u32(umap + st * 8 + 4).filter(|&a| a != 0) {
                refs.insert(act);
            }
        }
        for t in 0..n_try.min(256) {
            let nc = self.img_u32(tmap + t * 20 + 12).unwrap_or(0) as i64;
            let harr = self.img_u32(tmap + t * 20 + 16).unwrap_or(0) as i64;
            for c in 0..nc.min(64) {
                let Some(h) = self.img_u32(harr + c * 16 + 12).filter(|&h| h != 0) else { continue };
                refs.insert(h);
                let blob = self.img_bytes(h as i64, 0x600).unwrap_or(&[]);
                for k in 0..blob.len().saturating_sub(5) {
                    if blob[k] == 0xB8 && blob[k + 5] == 0xC3 {
                        let v = u32::from_le_bytes(blob[k + 1..k + 5].try_into().unwrap());
                        if start <= v && (v as i64) < end {
                            conts.insert(v);
                        } else if h < v && v as i64 <= h as i64 + 0x600 && self.func_db_has(v) {
                            tails.insert(v);
                        }
                    }
                }
            }
        }
        (conts, tails, refs)
    }
}
