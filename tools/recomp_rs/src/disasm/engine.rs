//! tools/disasm/engine.py: the linear sweep, the jump-table resync, the
//! realigning decode and the read-only probes the function passes ask.
//! The Python's docstrings say why each rule is what it is.

use super::capst::{Cs, Dec, Op, OpKind, REG_ECX, REG_ESP, Regs, Stream};
use super::image::{Image, MAX_INSN_LEN, Section};
use crate::translator::PySet;
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;

const CALL: u8 = 1;
const RET: u8 = 2;
const JUMP: u8 = 4;
const COND: u8 = 8;
const DEAD: u8 = 16;

fn is_ret(m: &str) -> bool {
    matches!(m, "ret" | "retn" | "retf")
}

/// COND_JMP_MNEMONICS.
fn is_cond(m: &str) -> bool {
    m.starts_with('j') && m != "jmp" || matches!(m, "loop" | "loope" | "loopz" | "loopne" | "loopnz")
}

/// engine.py's Instruction. Its text is in the engine's `text`.
#[derive(Clone, Copy)]
pub struct Insn {
    pub address: u32,
    pub size: u8,
    flags: u8,
    mnemonic_len: u8,
    op_len: u8,
    text: u32,
    pub call_target: Option<u32>,
    pub jump_target: Option<u32>,
    pub memory_ref: Option<u32>,
    pub jump_table: Option<u32>,
    pub imm_ref: Option<u32>,
}

impl Insn {
    pub fn is_call(&self) -> bool {
        self.flags & CALL != 0
    }
    pub fn is_ret(&self) -> bool {
        self.flags & RET != 0
    }
    pub fn is_jump(&self) -> bool {
        self.flags & JUMP != 0
    }
    pub fn is_cond_jump(&self) -> bool {
        self.flags & COND != 0
    }
    pub fn is_branch(&self) -> bool {
        self.flags & (JUMP | COND) != 0
    }
    pub fn end(&self) -> u32 {
        self.address + self.size as u32
    }
}

/// A set of addresses inside the image's sections.
#[derive(Clone)]
pub struct AddrSet {
    lo: u32,
    bits: Vec<u64>,
}

impl AddrSet {
    pub fn insert(&mut self, a: u32) {
        let i = (a - self.lo) as usize;
        self.bits[i >> 6] |= 1 << (i & 63);
    }
    pub fn has(&self, a: u32) -> bool {
        a.checked_sub(self.lo)
            .is_some_and(|i| self.bits.get(i as usize >> 6).is_some_and(|w| w >> (i & 63) & 1 != 0))
    }
    pub fn extend(&mut self, it: impl IntoIterator<Item = u32>) {
        it.into_iter().for_each(|a| self.insert(a));
    }
}

/// An instruction as the callback probe reads it (tools/recomp/disasm.py's
/// Instruction: a lock prefix is not part of the mnemonic).
struct ProbeInsn {
    address: u32,
    end: u32,
    call: bool,
    ret: bool,
    jump: bool,
    cond: bool,
    int3: bool,
    /// One of the probe's stop_mnemonics.
    stop: bool,
    /// An interrupt, a privileged or an undefined instruction.
    refused: bool,
    target: Option<u32>,
    op0: Option<Op>,
    written: Regs,
    push: u8,
    pop: u8,
    leave: bool,
    builds_frame: bool,
    add_esp: bool,
    reads_flags: bool,
    writes_flags: bool,
    eflags: u64,
}

const SAVED_EBP: u8 = 8;

/// The operand of a push or pop as a bit, 0 when it is no saved register.
fn saved_bit(op: &str) -> u8 {
    match op {
        "ebx" => 1,
        "esi" => 2,
        "edi" => 4,
        "ebp" => SAVED_EBP,
        _ => 0,
    }
}

/// `allow_indirect_tails`: False, True, "mem".
#[derive(Clone, Copy, PartialEq)]
pub enum Tails {
    No,
    Any,
    Mem,
}

/// What `probes_as_callback_body` is asked beyond the entry and its bounds.
pub struct Callback<'a> {
    pub lower: Option<u32>,
    pub tail_targets: &'a dyn Fn(u32) -> bool,
    pub entry_frame: bool,
    pub indirect_tails: Tails,
    pub escapes: Option<&'a mut PySet>,
}

/// `_probe_straight_line`'s answer.
#[derive(PartialEq)]
enum Line {
    Ret,
    Tail(u32),
    None,
}

/// (tested by, defined by) masks of AF, CF, OF, PF, SF, ZF in Capstone's
/// eflags: X86_EFLAGS_TEST_x, and MODIFY | SET | RESET | UNDEFINED.
const FLAGS: [(u64, u64); 6] = [
    (0x4000000000000, 0x80100004000001),
    (0x2000000000, 0x200040400002),
    (0x200000000, 0x10010000200020),
    (0x1000000000, 0x100080020000010),
    (0x400000000, 0x20020002000004),
    (0x800000000, 0x48040000000008),
];

const MAX_TABLE: u32 = 512;
const MIN_TABLE: u32 = 3;

pub struct Engine<'a> {
    pub image: &'a Image,
    cs: Cs,
    lite: Cs,
    /// `instructions`, in the dict's insertion order. A deleted one stays,
    /// marked dead.
    insns: Vec<Insn>,
    live: usize,
    text: String,
    /// Address - lo -> 1 + its place in `insns`, or 0.
    index: Vec<u32>,
    lo: u32,
    /// Table address -> end.
    pub jump_tables: BTreeMap<u32, u32>,
    jt_candidates: BTreeSet<u32>,
    jt_sites: HashMap<u32, Vec<(u32, u32)>>,
    jt_base: HashMap<u32, u32>,
    pub byte_tables: HashMap<u32, Vec<u32>>,
    tail_jumps: RefCell<HashMap<(u32, u32), Option<u32>>>,
    probe_insns: RefCell<HashMap<u32, Option<Rc<ProbeInsn>>>>,
    /// `descend`'s marks: (the current walk, reached, visited).
    walk: RefCell<(u32, Vec<u32>, Vec<u32>)>,
}

/// Python's `int(s, 0)` for the numbers Capstone prints.
fn int0(s: &str) -> Option<i64> {
    let (neg, d) = match s.strip_prefix('-') {
        Some(r) => (true, r),
        None => (false, s),
    };
    let v = match d.strip_prefix("0x") {
        Some(h) => i64::from_str_radix(h, 16).ok()?,
        None if !d.is_empty() && d.bytes().all(|b| b.is_ascii_digit()) => d.parse().ok()?,
        None => return None,
    };
    Some(if neg { -v } else { v })
}

fn low32(v: i64) -> u32 {
    v as u32
}

impl<'a> Engine<'a> {
    pub fn new(image: &'a Image) -> Self {
        let lo = image.sections.iter().map(|s| s.virtual_addr).min().unwrap_or(0);
        let hi = image.sections.iter().map(|s| s.end()).max().unwrap_or(0);
        let len = (hi - lo) as usize + 1;
        Engine {
            image,
            cs: Cs::new(true),
            lite: Cs::new(false),
            insns: Vec::new(),
            live: 0,
            text: String::new(),
            index: vec![0; len],
            lo,
            jump_tables: BTreeMap::new(),
            jt_candidates: BTreeSet::new(),
            jt_sites: HashMap::new(),
            jt_base: HashMap::new(),
            byte_tables: HashMap::new(),
            tail_jumps: RefCell::default(),
            probe_insns: RefCell::default(),
            walk: RefCell::new((0, vec![0; len], vec![0; len])),
        }
    }

    // ------------------------------------------------ the instruction dict

    fn slot(&self, a: u32) -> Option<usize> {
        match self.index.get(a.checked_sub(self.lo)? as usize) {
            Some(&n) if n != 0 => Some(n as usize - 1),
            _ => None,
        }
    }

    pub fn get(&self, a: u32) -> Option<&Insn> {
        self.slot(a).map(|s| &self.insns[s])
    }

    pub fn has(&self, a: u32) -> bool {
        self.slot(a).is_some()
    }

    fn insert(&mut self, i: Insn) {
        if let Some(s) = self.slot(i.address) {
            self.insns[s] = i; // a dict keeps the key's place
            return;
        }
        self.insns.push(i);
        self.live += 1;
        self.index[(i.address - self.lo) as usize] = self.insns.len() as u32;
    }

    fn remove(&mut self, a: u32) {
        if let Some(s) = self.slot(a) {
            self.insns[s].flags |= DEAD;
            self.index[(a - self.lo) as usize] = 0;
            self.live -= 1;
        }
    }

    /// `instructions.values()`.
    pub fn values(&self) -> impl Iterator<Item = &Insn> {
        self.insns.iter().filter(|i| i.flags & DEAD == 0)
    }

    /// `list(instructions.values())`, for a pass that changes them.
    pub fn snapshot(&self) -> Vec<Insn> {
        self.values().copied().collect()
    }

    pub fn count(&self) -> usize {
        self.live
    }

    pub fn mnemonic(&self, i: &Insn) -> &str {
        &self.text[i.text as usize..][..i.mnemonic_len as usize]
    }

    pub fn op_str(&self, i: &Insn) -> &str {
        &self.text[i.text as usize + i.mnemonic_len as usize..][..i.op_len as usize]
    }

    /// `get_instructions_in_range`.
    pub fn range(&self, start: u32, end: u32) -> impl Iterator<Item = &Insn> {
        let at = |a: u32| (a.saturating_sub(self.lo) as usize).min(self.index.len());
        let hi = at(end);
        self.index[at(start).min(hi)..hi].iter().filter(|&&n| n != 0).map(|&n| &self.insns[n as usize - 1])
    }

    /// `instruction_covering`: the nearest decoded instruction whose bytes
    /// hold `addr` but do not start at it.
    pub fn covering(&self, addr: u32) -> Option<&Insn> {
        (1..=15).filter_map(|back| self.get(addr.checked_sub(back)?)).find(|i| addr < i.end())
    }

    /// An empty set of the image's addresses.
    pub fn addr_set(&self) -> AddrSet {
        AddrSet { lo: self.lo, bits: vec![0; self.index.len() / 64 + 1] }
    }

    // ------------------------------------------------ decoding

    /// `_classify_instruction`, which also records the switch dispatches
    /// and byte-table loads it sees.
    fn classify(&mut self, d: &Dec) -> Insn {
        let m = d.mnemonic.as_str();
        let flags = match m {
            "call" => CALL,
            "jmp" => JUMP,
            _ if is_ret(m) => RET,
            _ if is_cond(m) => COND,
            _ => 0,
        };
        let text = self.text.len() as u32;
        self.text.push_str(m);
        self.text.push_str(&d.op_str);
        let mut i = Insn {
            address: d.address,
            size: d.size,
            flags,
            mnemonic_len: m.len() as u8,
            op_len: d.op_str.len() as u8,
            text,
            call_target: None,
            jump_target: None,
            memory_ref: None,
            jump_table: None,
            imm_ref: None,
        };
        let absolute = |o: &Op| o.kind == OpKind::Mem && o.base == 0 && o.index == 0;
        let Some(op) = d.ops.first() else { return i };
        if i.is_call() {
            if op.kind == OpKind::Imm {
                i.call_target = Some(low32(op.imm));
            } else if absolute(op) {
                i.memory_ref = Some(low32(op.disp));
            }
        } else if i.is_branch() {
            if op.kind == OpKind::Imm {
                i.jump_target = Some(low32(op.imm));
            } else if absolute(op) {
                i.memory_ref = Some(low32(op.disp));
            } else if op.kind == OpKind::Mem && op.index != 0 {
                let disp = low32(op.disp);
                if self.image.in_image(disp) {
                    i.jump_table = Some(disp);
                    self.jt_candidates.insert(disp);
                    self.jt_sites.entry(disp).or_default().push((i.address, i.end()));
                }
            }
        }
        if matches!(m, "movzx" | "movsx") && d.ops.len() == 2 {
            let src = &d.ops[1];
            if src.kind == OpKind::Mem && src.size == 1 && (src.index != 0 || src.base != 0) {
                let disp = low32(src.disp);
                if self.image.in_image(disp) {
                    self.byte_tables.entry(disp).or_default().push(i.address);
                }
            }
        }
        if !(i.is_call() || i.is_branch()) {
            let first = |vals: &mut dyn Iterator<Item = i64>| vals.map(low32).find(|&a| self.image.in_image(a));
            i.memory_ref = first(&mut d.ops.iter().filter(|o| absolute(o)).map(|o| o.disp));
            i.imm_ref = first(&mut d.ops.iter().filter(|o| o.kind == OpKind::Imm).map(|o| o.imm));
        }
        i
    }

    /// `linear_sweep`; `progress(done, total)`. How many instructions.
    pub fn linear_sweep(&mut self, sec: &Section, mut progress: impl FnMut(u64, u64)) -> usize {
        if sec.data.is_empty() {
            return 0;
        }
        let file_end = sec.file_end();
        let total = (file_end - sec.virtual_addr) as u64;
        let mut count = 0;
        let mut offset = 0u64;
        while offset < total {
            let mut s = Stream { code: &sec.data[offset as usize..], addr: sec.virtual_addr + offset as u32 };
            let mut last = offset;
            while let Some(d) = self.cs.next(&mut s) {
                if d.address >= file_end {
                    break; // the loader's zero fill finishes, never starts, code
                }
                let i = self.classify(&d);
                self.insert(i);
                count += 1;
                last = (d.end() - sec.virtual_addr) as u64;
            }
            if last > offset {
                progress(last.min(total), total);
                offset = last;
            } else {
                offset += 1;
            }
        }
        progress(total, total);
        count
    }

    /// `resync_jump_tables`: measure each embedded switch table, drop what
    /// the sweep decoded over it and decode past its end. How many tables.
    pub fn resync_jump_tables(&mut self) -> usize {
        const ARM_WINDOW: u32 = 0x400;
        let image = self.image;
        let mut resynced = 0;
        for mut tbl in self.jt_candidates.iter().copied().collect::<Vec<_>>() {
            let Some(home) = image.section_at(tbl) else { continue };
            let entry = |va: u32| image.read_u32(va).filter(|&t| home.contains(t));
            let mut entries = 0;
            while entries < MAX_TABLE {
                let slot = tbl + entries * 4;
                if self.byte_tables.contains_key(&slot) || entry(slot).is_none() {
                    break;
                }
                entries += 1;
            }
            if entries == 0 {
                // Slot 0 is never read: the table starts one on.
                let mut ahead = 0;
                if let Some(first) = entry(tbl + 4) {
                    while ahead < MAX_TABLE {
                        let slot = tbl + 4 + ahead * 4;
                        if self.byte_tables.contains_key(&slot)
                            || !entry(slot).is_some_and(|t| t.abs_diff(first) <= ARM_WINDOW)
                        {
                            break;
                        }
                        ahead += 1;
                    }
                }
                if ahead >= MIN_TABLE {
                    self.jt_base.insert(tbl, tbl + 4);
                    tbl += 4;
                    entries = ahead;
                }
            }
            // Down, for a table dispatched through its last entry.
            let sites = self.jt_sites.get(&tbl).map_or(&[][..], |v| v);
            let anchor = if entries != 0 && !self.jt_base.values().any(|&b| b == tbl) {
                image.read_u32(tbl)
            } else {
                None
            };
            let mut back = 0;
            while let Some(anchor) = anchor.filter(|_| entries + back < MAX_TABLE) {
                let Some(slot) = tbl.checked_sub((back + 1) * 4) else { break };
                if sites.iter().any(|&(a, e)| a < slot + 4 && slot < e)
                    || !entry(slot).is_some_and(|t| t.abs_diff(anchor) <= ARM_WINDOW)
                {
                    break;
                }
                back += 1;
            }
            entries += back;
            if back != 0 {
                self.jt_base.insert(tbl, tbl - back * 4);
                tbl -= back * 4;
            }
            if entries < MIN_TABLE {
                continue;
            }
            let end = tbl + entries * 4;
            let start = tbl.saturating_sub(16);
            let over: Vec<u32> = self.range(start, end).filter(|i| i.end() > tbl).map(|i| i.address).collect();
            for a in over {
                self.remove(a);
            }
            self.jump_tables.insert(tbl, end);
            self.decode_at(end, false);
            resynced += 1;
        }
        resynced
    }

    /// `index_table_length`.
    pub fn index_table_length(&self, table: u32) -> Option<u32> {
        for &site in self.byte_tables.get(&table).map_or(&[][..], |v| v) {
            let Some(ja) = self.ending_at(site) else { continue };
            let above = self.mnemonic(ja);
            if !matches!(above, "ja" | "jae") {
                continue;
            }
            let Some(cmp) = self.ending_at(ja.address).filter(|c| self.mnemonic(c) == "cmp") else { continue };
            let text = self.op_str(cmp).replace(' ', "");
            let Some(bound) = text.split_once(',').and_then(|(_, imm)| int0(imm)) else { continue };
            if bound >= 0 {
                return Some((if above == "ja" { bound + 1 } else { bound }) as u32);
            }
        }
        None
    }

    /// `_instruction_ending_at`.
    fn ending_at(&self, addr: u32) -> Option<&Insn> {
        (1..16).filter_map(|back| self.get(addr.checked_sub(back)?)).find(|i| i.end() == addr)
    }

    pub fn is_jump_table_ref(&self, addr: u32) -> bool {
        self.jt_candidates.contains(&addr)
    }

    /// `jump_table_entries`.
    pub fn table_entries(&self, tbl: u32) -> Vec<u32> {
        let tbl = self.jt_base.get(&tbl).copied().unwrap_or(tbl);
        let Some(&end) = self.jump_tables.get(&tbl) else { return Vec::new() };
        (tbl..end).step_by(4).map(|a| self.image.read_u32(a).unwrap_or(0)).collect()
    }

    /// `decode_at`: decode a stream from `addr` until it meets what is
    /// decoded already. How many instructions are new.
    pub fn decode_at(&mut self, addr: u32, replace_overlaps: bool) -> usize {
        const MAX_INSNS: usize = 4096;
        let image = self.image;
        let Some(sec) = image.code_at(addr) else { return 0 };
        let file_end = sec.file_end();
        if addr >= file_end {
            return 0;
        }
        let mut s = Stream { code: &sec.data[(addr - sec.virtual_addr) as usize..], addr };
        let mut added = 0;
        let mut overlaps = BTreeSet::new();
        while let Some(d) = self.cs.next(&mut s) {
            if d.address >= file_end || d.address != addr && self.has(d.address) {
                break;
            }
            if replace_overlaps {
                let old = self
                    .range(d.address.saturating_sub(15), d.end())
                    .filter(|o| o.address != d.address && o.end() > d.address);
                overlaps.extend(old.map(|o| o.address));
            }
            if !self.has(d.address) {
                let i = self.classify(&d);
                self.insert(i);
                added += 1;
            }
            let i = self.get(d.address).unwrap();
            if i.is_ret() || i.is_jump() || added >= MAX_INSNS {
                break;
            }
        }
        for a in overlaps {
            self.remove(a);
        }
        added
    }

    // ------------------------------------------------ probes

    /// `block_tail_jump`: where the straight-line block at `addr` jumps.
    pub fn block_tail_jump(&self, addr: u32, max_insns: u32) -> Option<u32> {
        if let Some(&t) = self.tail_jumps.borrow().get(&(addr, max_insns)) {
            return t;
        }
        let t = self.find_tail_jump(addr, max_insns);
        self.tail_jumps.borrow_mut().insert((addr, max_insns), t);
        t
    }

    fn find_tail_jump(&self, addr: u32, max_insns: u32) -> Option<u32> {
        let sec = self.image.code_at(addr)?;
        let data = sec.data.get((addr - sec.virtual_addr) as usize..)?;
        let mut s = Stream { code: &data[..data.len().min(max_insns as usize * 8)], addr };
        for _ in 0..max_insns {
            let d = self.lite.next(&mut s)?;
            if is_ret(&d.mnemonic) {
                return None;
            }
            if d.mnemonic == "jmp" {
                return int0(&d.op_str).map(low32);
            }
        }
        None
    }

    pub fn probes_as_returning_body(&self, addr: u32, max_insns: usize) -> bool {
        self.straight_line(addr, max_insns) == Line::Ret
    }

    pub fn probe_tail_call(&self, addr: u32) -> Option<u32> {
        match self.straight_line(addr, 64) {
            Line::Tail(t) => Some(t),
            _ => None,
        }
    }

    /// `_probe_straight_line`.
    fn straight_line(&self, addr: u32, max_insns: usize) -> Line {
        if self.image.code_at(addr).is_none() {
            return Line::None;
        }
        let mut crossed_padding = false;
        let mut count = 0;
        let mut resume = Some(addr);
        while let Some(start) = resume.filter(|_| count < max_insns) {
            let Some(data) = self.image.read(start, (max_insns - count) * 8) else { return Line::None };
            let limit = start as u64 + data.len() as u64;
            resume = None;
            let mut s = Stream { code: data, addr: start };
            while let Some(d) = self.cs.next(&mut s) {
                count += 1;
                crossed_padding |= d.mnemonic == "int3";
                if is_ret(&d.mnemonic) {
                    return Line::Ret;
                }
                if d.mnemonic == "jmp" {
                    let Some(op) = d.ops.first() else { return Line::None };
                    if op.kind == OpKind::Mem && op.index != 0 {
                        // _first_arm_after.
                        let arms = self.table_entries(low32(op.disp));
                        resume = arms.into_iter().filter(|&a| a > d.address).min();
                        if resume.is_none() {
                            return Line::None;
                        }
                        break;
                    }
                    if op.kind != OpKind::Imm {
                        return Line::None;
                    }
                    let target = low32(op.imm);
                    if !(d.address < target && (target as u64) < limit) {
                        return if crossed_padding { Line::None } else { Line::Tail(target) };
                    }
                }
                if count >= max_insns {
                    return Line::None;
                }
            }
        }
        Line::None
    }

    fn probe_insn(d: Dec) -> ProbeInsn {
        let m = d.mnemonic.strip_prefix("lock ").unwrap_or(&d.mnemonic);
        let (jump, cond) = (m == "jmp", crate::dispatch::is_cond_jump(m));
        // The last immediate operand, as the Python's loop leaves it.
        let imm = d.ops.iter().rev().find(|o| o.kind == OpKind::Imm).map(|o| low32(o.imm));
        let esp = |x: &str| m == x && d.op_str.starts_with("esp,");
        ProbeInsn {
            address: d.address,
            end: d.end(),
            call: m == "call",
            ret: is_ret(m),
            jump,
            cond,
            int3: m == "int3",
            stop: matches!(m, "int3" | "int" | "ud2" | "hlt" | "iret" | "iretd"),
            // CS_GRP_INT, CS_GRP_IRET, CS_GRP_PRIVILEGE
            refused: d.groups.iter().any(|g| (4..=6).contains(g))
                || matches!(
                    m.split_whitespace().last().unwrap_or(""),
                    "ud2" | "ud0" | "ud1" | "retf" | "in" | "out" | "insb" | "insw" | "insd"
                        | "outsb" | "outsw" | "outsd"
                ),
            target: if jump || cond { imm } else { None },
            op0: d.ops.first().copied(),
            written: d.written,
            push: if m == "push" { saved_bit(&d.op_str) } else { 0 },
            pop: if m == "pop" { saved_bit(&d.op_str) } else { 0 },
            leave: m == "leave",
            builds_frame: m == "push" || m == "enter" || esp("sub"),
            add_esp: esp("add"),
            reads_flags: d.reads_flags,
            writes_flags: d.writes_flags,
            eflags: d.eflags,
        }
    }

    /// The instruction at `addr` as decoded from bytes ending at `upper`.
    fn probe_at(&self, sec: &Section, addr: u32, upper: u32) -> Option<Rc<ProbeInsn>> {
        let off = (addr - sec.virtual_addr) as usize;
        let decode = |len: u32| {
            let mut s = Stream { code: &sec.data[off..off + len as usize], addr };
            self.cs.next_with_writes(&mut s).map(|d| Rc::new(Self::probe_insn(d)))
        };
        // Cut short, an instruction decodes differently: keep only those that
        // had the longest instruction's bytes.
        if upper - addr < MAX_INSN_LEN {
            return decode(upper - addr);
        }
        if let Some(i) = self.probe_insns.borrow().get(&addr) {
            return i.clone();
        }
        let i = decode(MAX_INSN_LEN);
        self.probe_insns.borrow_mut().insert(addr, i.clone());
        i
    }

    /// recomp's `disassemble_cfg` over [lower, upper).
    fn probe_cfg(&self, sec: &Section, lower: u32, upper: u32, entries: &PySet) -> BTreeMap<u32, Rc<ProbeInsn>> {
        let mut decoded: BTreeMap<u32, Rc<ProbeInsn>> = BTreeMap::new();
        let inside = |a: u32| lower <= a && a < upper;
        let mut worklist: Vec<u32> = entries.to_vec();
        while let Some(entry) = worklist.pop() {
            let mut a = entry;
            while inside(a) && !decoded.contains_key(&a) {
                let Some(i) = self.probe_at(sec, a, upper) else { break };
                a = i.end;
                let stop = i.jump || i.ret || i.stop;
                if let Some(t) = i.target.filter(|&t| inside(t)) {
                    worklist.push(t);
                }
                decoded.insert(i.address, i);
                if stop {
                    break;
                }
            }
        }
        decoded
    }

    /// `probes_as_callback_body`: does the code at `addr` form a closed
    /// control flow graph inside its gap?
    pub fn probes_as_callback_body(&self, addr: u32, upper: u32, ask: Callback) -> bool {
        let Callback { lower, tail_targets, entry_frame, indirect_tails, mut escapes } = ask;
        let Some(sec) = self.image.code_at(addr) else { return false };
        let lower = lower.map_or(addr, |l| l.max(sec.virtual_addr));
        let upper = upper.min(sec.virtual_addr + sec.data.len() as u32);
        if upper <= lower || entry_frame && self.reads_flags_first(sec, addr, upper) {
            return false;
        }
        let inside = |a: u32| lower <= a && a < upper;
        let mut entries = PySet::new();
        entries.add(addr);
        let mut tables: HashMap<u32, Vec<u32>> = HashMap::new();
        let mut tails: HashSet<u32> = HashSet::new();
        let (decoded, arms) = loop {
            let decoded = self.probe_cfg(sec, lower, upper, &entries);
            let mut arms = PySet::new();
            for i in decoded.values() {
                if !i.jump || i.target.is_some() {
                    continue;
                }
                let Some(op) = i.op0 else { return false };
                let mem = op.kind == OpKind::Mem;
                // The Python leaves a negative displacement negative: no table is there.
                let table = || if op.disp >= 0 { self.table_entries(low32(op.disp)) } else { Vec::new() };
                if indirect_tails != Tails::No && (!mem || op.index == 0 || table().is_empty()) {
                    // A register only when the body loaded it itself.
                    if indirect_tails == Tails::Mem
                        && !mem
                        && !(op.kind == OpKind::Reg
                            && decoded.values().any(|o| o.address != i.address && o.written.has(op.reg)))
                    {
                        return false;
                    }
                    tails.insert(i.address);
                    continue;
                }
                if !mem || op.index == 0 || op.base != 0 || op.scale != 4 || op.seg != 0 {
                    return false;
                }
                let targets = table();
                if targets.is_empty() || targets.iter().any(|&t| !inside(t) && !tail_targets(t)) {
                    return false;
                }
                targets.iter().filter(|&&t| inside(t)).for_each(|&t| arms.add(t));
                tables.insert(i.address, targets);
            }
            if arms.to_vec().into_iter().all(|a| entries.contains(a)) {
                break (decoded, arms);
            }
            entries.update_set(&arms);
        };

        let call_ends: HashSet<u32> = decoded.values().filter(|i| i.call).map(|i| i.end).collect();
        let mut branch_targets: HashSet<u32> = decoded.values().filter_map(|i| i.target).collect();
        branch_targets.extend(arms.to_vec());
        // int3 straight after a call: the call never returns.
        let noreturn = |i: &ProbeInsn| i.int3 && call_ends.contains(&i.address);
        let mut end = lower;
        let (mut exits, mut backward) = (false, false);
        for i in decoded.values() {
            if i.address < end || i.end > upper {
                return false; // two reachable streams overlap
            }
            end = i.end;
            if noreturn(i) && !branch_targets.contains(&i.address) {
                exits = true;
                continue;
            }
            if i.refused {
                return false;
            }
            if i.ret || tails.contains(&i.address) {
                exits = true;
                continue;
            }
            let table = tables.get(&i.address);
            let mut edges: Vec<u32> = Vec::new();
            if i.jump || i.cond {
                match (i.target, table) {
                    (Some(t), _) => edges.push(t),
                    (None, Some(t)) => edges.extend(t),
                    _ => return false,
                }
            }
            if !i.jump {
                edges.push(i.end);
            }
            for &edge in &edges {
                if decoded.contains_key(&edge) {
                    backward |= edge <= i.address;
                    continue;
                }
                let direct = i.target == Some(edge);
                if (direct || table.is_some()) && tail_targets(edge) {
                    exits = true;
                    continue;
                }
                match escapes.as_deref_mut() {
                    Some(out) if direct && !inside(edge) => {
                        out.add(edge);
                        exits = true;
                    }
                    _ => return false,
                }
            }
        }
        if entry_frame {
            let any = |f: &dyn Fn(&ProbeInsn) -> bool| decoded.values().any(|i| f(i));
            let saved = decoded.values().fold(0, |bits, i| bits | i.push);
            let restored = decoded.values().fold(0, |bits, i| bits | i.pop);
            if restored & !saved != 0
                || any(&|i| i.leave) && saved & SAVED_EBP == 0
                || any(&|i| i.add_esp) && !any(&|i| i.builds_frame)
            {
                return false;
            }
            if !(backward || restored != 0 || any(&|i| i.ret) || any(&noreturn))
                && any(&|i| i.written.has(REG_ESP))
            {
                return false;
            }
        }
        !decoded.is_empty() && (exits || backward)
    }

    /// Does the entry read an arithmetic flag nothing in it produced?
    fn reads_flags_first(&self, sec: &Section, addr: u32, upper: u32) -> bool {
        let mut pending = [true; 6];
        let mut a = addr;
        while a < upper {
            let Some(i) = self.probe_at(sec, a, upper) else { break };
            a = i.end;
            if i.reads_flags && (i.eflags == 0 || (0..6).any(|f| pending[f] && i.eflags & FLAGS[f].0 != 0)) {
                return true;
            }
            if i.writes_flags {
                for f in 0..6 {
                    pending[f] &= i.eflags != 0 && i.eflags & FLAGS[f].1 == 0;
                }
            }
            if !pending.contains(&true) || i.call || i.jump || i.ret {
                break;
            }
        }
        false
    }

    /// `probes_as_vcall_thunk`: `mov eax, [ecx]; jmp [eax + N]`, maybe with
    /// a `this` adjustment in front.
    pub fn probes_as_vcall_thunk(&self, addr: u32) -> bool {
        if self.image.code_at(addr).is_none() {
            return false;
        }
        let Some(data) = self.image.read(addr, 16) else { return false };
        let insns = self.cs.take(data, addr, 3);
        let mut insns = &insns[..];
        if insns.len() == 3 && is_this_adjust(&insns[0]) {
            insns = &insns[1..];
        }
        let [load, dispatch, ..] = insns else { return false };
        let (&[dst, src], &[to]) = (&load.ops[..], &dispatch.ops[..]) else { return false };
        load.mnemonic == "mov"
            && dst.kind == OpKind::Reg
            && src.kind == OpKind::Mem
            && src.base != 0
            && src.index == 0
            && src.disp == 0
            && dispatch.mnemonic == "jmp"
            && to.kind == OpKind::Mem
            && to.base == dst.reg
            && to.index == 0
    }

    /// The code section's bytes from `addr`, at most `n`, None without any.
    fn code_bytes(&self, addr: u32, n: usize) -> Option<&[u8]> {
        let sec = self.image.code_at(addr)?;
        let data = sec.data.get((addr - sec.virtual_addr) as usize..)?;
        (!data.is_empty()).then(|| &data[..data.len().min(n)])
    }

    /// `probes_as_prologue`.
    pub fn probes_as_prologue(&self, addr: u32) -> bool {
        let Some(data) = self.code_bytes(addr, 24) else { return false };
        let insns = self.cs.take(&data[..data.len().min(16)], addr, 2);
        let Some(first) = insns.first() else { return false };
        let next = insns.get(1);
        let ops = first.op_str.as_str();
        match first.mnemonic.as_str() {
            "push" if ops == "ebp" => next.is_some_and(|n| {
                n.mnemonic == "mov" && n.op_str.replace(' ', "") == "ebp,esp"
                    || n.mnemonic == "lea" && n.op_str.starts_with("ebp,")
            }),
            "push" if matches!(ops, "esi" | "edi" | "ebx") => true,
            // A frame __SEH_prolog builds: two immediate pushes and a call.
            "push" if ops.starts_with("0x") => {
                next.is_some_and(|n| n.mnemonic == "push" && n.op_str.starts_with("0x"))
                    && self.cs.take(data, addr, 3).get(2).is_some_and(|t| t.mnemonic == "call")
            }
            "sub" => ops.starts_with("esp,"),
            // The hot-patch pad, or a stack probe's frame size.
            "mov" => {
                ops.replace(' ', "") == "edi,edi"
                    || ops.starts_with("eax, 0x") && next.is_some_and(|n| n.mnemonic == "call")
            }
            _ => false,
        }
    }

    /// `probes_as_constant_stub`: `mov <reg>, <imm32>; ret`.
    pub fn probes_as_constant_stub(&self, addr: u32) -> bool {
        let Some(data) = self.code_bytes(addr, 12) else { return false };
        let insns = self.cs.take(data, addr, 2);
        let [first, second] = &insns[..] else { return false };
        first.mnemonic == "mov"
            && matches!(&first.ops[..], [a, b] if a.kind == OpKind::Reg && b.kind == OpKind::Imm)
            && is_ret(&second.mnemonic)
    }

    /// `probes_as_function_body`: the stream reaches a ret or a jmp.
    pub fn probes_as_function_body(&self, mut addr: u32) -> bool {
        let Some(sec) = self.image.code_at(addr) else { return false };
        for _ in 0..8192 {
            if let Some(i) = self.get(addr) {
                if i.is_ret() || i.is_jump() {
                    return true;
                }
                addr = i.end();
            } else {
                let Some(code) = sec.data.get((addr - sec.virtual_addr) as usize..) else { return false };
                let Some(d) = self.lite.next(&mut Stream { code, addr }) else { return false };
                if is_ret(&d.mnemonic) || d.mnemonic == "jmp" {
                    return true;
                }
                addr = d.end();
            }
            if !sec.contains(addr) {
                return false;
            }
        }
        false
    }

    /// `recursive_descent`: the decoded instructions reachable from
    /// `starts` inside `bounds`, in no particular order.
    pub fn descend(&self, starts: &[u32], bounds: &[(u32, u32)]) -> Vec<u32> {
        let mut walk = self.walk.borrow_mut();
        let (stamp, reached, visited) = &mut *walk;
        *stamp += 1;
        let now = *stamp;
        let place = |a: u32| {
            if !bounds.iter().any(|&(s, e)| s <= a && a < e) {
                return None;
            }
            a.checked_sub(self.lo).map(|i| i as usize).filter(|&i| i < self.index.len())
        };
        let mut out = Vec::new();
        let mut worklist = starts.to_vec();
        while let Some(mut addr) = worklist.pop() {
            let Some(at) = place(addr) else { continue };
            if visited[at] == now {
                continue;
            }
            visited[at] = now;
            while let Some(at) = place(addr) {
                if reached[at] == now {
                    break;
                }
                let Some(i) = self.get(addr) else { break };
                reached[at] = now;
                out.push(addr);
                if let Some(t) = i.call_target.or(i.jump_target) {
                    if place(t).is_some_and(|p| visited[p] != now) {
                        worklist.push(t);
                    }
                }
                if i.is_jump() || i.is_ret() {
                    break;
                }
                addr = i.end();
            }
        }
        out
    }

    /// `get_call_targets`: a set, in CPython's iteration order.
    pub fn call_targets(&self) -> PySet {
        let mut set = PySet::new();
        self.values().filter_map(|i| i.call_target).for_each(|t| set.add(t));
        set
    }
}

/// `_is_this_adjust`: mov ecx, [ecx + N] / mov ecx, [N] / add|sub ecx, imm.
fn is_this_adjust(d: &Dec) -> bool {
    let [to, src] = d.ops[..] else { return false };
    if to.kind != OpKind::Reg || to.reg != REG_ECX {
        return false;
    }
    match d.mnemonic.as_str() {
        "mov" => src.kind == OpKind::Mem && src.index == 0 && src.disp != 0 && matches!(src.base, REG_ECX | 0),
        "add" | "sub" => src.kind == OpKind::Imm,
        _ => false,
    }
}
