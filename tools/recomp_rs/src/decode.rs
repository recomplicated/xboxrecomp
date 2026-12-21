//! tools/recomp/disasm.py: the translator's Capstone decoder and basic
//! block builder.

use crate::dispatch::is_cond_jump;
use crate::insn::{Insn, OpType, Operand};
use capstone::arch::x86::{ArchMode, X86OperandType};
use capstone::prelude::*;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};

/// disasm.py's BasicBlock (instructions are copies).
#[derive(Debug, Clone)]
pub struct BasicBlock {
    pub start: u32,
    pub instructions: Vec<Insn>,
    pub successors: Vec<u32>,
}

impl Insn {
    pub fn is_call(&self) -> bool {
        self.mnemonic == "call"
    }
    pub fn is_ret(&self) -> bool {
        matches!(self.mnemonic.as_str(), "ret" | "retn" | "retf")
    }
    pub fn is_jump(&self) -> bool {
        self.mnemonic == "jmp"
    }
    pub fn is_cond_jump(&self) -> bool {
        is_cond_jump(&self.mnemonic)
    }
    pub fn is_branch(&self) -> bool {
        self.is_jump() || self.is_cond_jump()
    }
    /// Instruction.end_address (not wrapped at 32 bits).
    pub fn end_address(&self) -> u64 {
        self.address as u64 + self.size as u64
    }
}

/// Disassembler: Capstone x86-32, with detail (`cs`) and without (`lite`).
pub struct Disassembler {
    cs: Capstone,
    lite: Capstone,
    /// _reg_names: id -> name for ids 0..255 that Capstone names.
    reg_names: Vec<Option<String>>,
}

fn new_cs(detail: bool) -> Capstone {
    Capstone::new().x86().mode(ArchMode::Mode32).detail(detail).build().unwrap()
}

impl Default for Disassembler {
    fn default() -> Self {
        Self::new()
    }
}

impl Disassembler {
    /// Disassembler.__init__ with `_init_reg_names`.
    pub fn new() -> Self {
        let cs = new_cs(true);
        let reg_names = (0..256u16)
            .map(|i| cs.reg_name(RegId(i)).filter(|n| !n.is_empty()))
            .collect();
        Disassembler { cs, lite: new_cs(false), reg_names }
    }

    /// `_reg_names.get(id)`.
    fn reg_name(&self, id: u16) -> Option<String> {
        self.reg_names.get(id as usize).cloned().flatten()
    }

    /// `_parse_operand`; None for an operand of no type is treated as a register.
    fn parse_operand(&self, op: &capstone::arch::x86::X86Operand) -> Operand {
        let blank = Operand {
            ty: OpType::Reg,
            reg: None,
            imm: None,
            mem_base: None,
            mem_index: None,
            mem_scale: 1,
            mem_disp: 0,
            mem_size: 0,
            mem_seg: None,
        };
        match &op.op_type {
            X86OperandType::Imm(v) => Operand {
                ty: OpType::Imm,
                imm: Some((*v & 0xFFFF_FFFF) as i64),
                ..blank
            },
            X86OperandType::Mem(m) => {
                let named = |r: RegId| if r.0 != 0 { self.reg_name(r.0) } else { None };
                let disp = m.disp();
                Operand {
                    ty: OpType::Mem,
                    mem_base: named(m.base()),
                    mem_index: named(m.index()),
                    mem_scale: m.scale() as i64,
                    mem_disp: if disp >= 0 { disp & 0xFFFF_FFFF } else { disp },
                    mem_size: op.size as i64,
                    mem_seg: named(m.segment()),
                    ..blank
                }
            }
            X86OperandType::Reg(r) => Operand {
                reg: Some(self.reg_name(r.0).unwrap_or_else(|| format!("r{}", r.0))),
                ..blank
            },
            X86OperandType::Invalid => Operand { reg: Some("r0".to_string()), ..blank },
        }
    }

    /// `_decode_uncached`: one Capstone instruction into an Insn.
    fn decode(&self, ci: &capstone::Insn) -> Insn {
        let full = ci.mnemonic().unwrap_or("");
        let locked = full.starts_with("lock ");
        let mut insn = Insn {
            address: ci.address() as u32,
            size: ci.len() as u32,
            mnemonic: if locked { full[5..].to_string() } else { full.to_string() },
            lock: locked,
            op_str: ci.op_str().unwrap_or("").to_string(),
            bytes_hex: ci.bytes().iter().map(|b| format!("{b:02x}")).collect(),
            call_target: None,
            jump_target: None,
            operands: Vec::new(),
            groups: Vec::new(),
            memory_refs: Vec::new(),
            imm_values: Vec::new(),
            regs_written: Vec::new(),
        };
        let Ok(detail) = self.cs.insn_detail(ci) else { return insn };
        insn.groups = detail.groups().iter().map(|g| g.0).collect();
        insn.regs_written = detail
            .regs_write()
            .iter()
            .filter_map(|r| self.reg_name(r.0).or_else(|| self.cs.reg_name(*r)).filter(|n| !n.is_empty()))
            .collect();
        let arch = detail.arch_detail();
        let Some(x86) = arch.x86() else { return insn };
        let is_call = insn.is_call();
        let is_branch = insn.is_branch();
        for op in x86.operands() {
            insn.operands.push(self.parse_operand(&op));
            match &op.op_type {
                X86OperandType::Imm(v) => {
                    let val = (*v & 0xFFFF_FFFF) as u32;
                    insn.imm_values.push(val);
                    if is_call {
                        insn.call_target = Some(val);
                    } else if is_branch {
                        insn.jump_target = Some(val);
                    }
                }
                X86OperandType::Mem(m) => {
                    if m.base().0 == 0 && m.index().0 == 0 && m.disp() != 0 {
                        insn.memory_refs.push((m.disp() & 0xFFFF_FFFF) as u32);
                    }
                }
                _ => {}
            }
        }
        insn
    }

    /// The instructions Capstone's `disasm(code, address)` yields: all of
    /// them, stopping at the first undecodable byte.
    fn decode_all(&self, code: &[u8], address: u32) -> Vec<Insn> {
        let mut out = Vec::new();
        let mut it = self.cs.disasm_iter(code, address as u64).unwrap();
        while let Some(ci) = it.next() {
            out.push(self.decode(&ci));
        }
        out
    }

    /// disassemble_function / `_disassemble_function`: linear decode, then
    /// restart at each `resync` point (sorted here) that is not an
    /// instruction start, dropping what straddles or hides inside it.
    pub fn disassemble_function(
        &self,
        raw: &[u8],
        start_va: u32,
        end_va: u32,
        resync: &[u32],
    ) -> Vec<Insn> {
        let size = end_va as i64 - start_va as i64;
        if size <= 0 || size > raw.len() as i64 {
            return Vec::new();
        }
        let size = size as usize;
        let mut decoded: BTreeMap<u32, Insn> = BTreeMap::new();
        for i in self.decode_all(&raw[..size], start_va) {
            decoded.insert(i.address, i);
        }
        let points: BTreeSet<u32> = resync.iter().copied().collect();
        for point in points {
            if !(start_va <= point && point < end_va) || decoded.contains_key(&point) {
                continue;
            }
            let straddling: Vec<u32> = decoded
                .iter()
                .filter(|(a, i)| **a < point && (point as u64) < **a as u64 + i.size as u64)
                .map(|(a, _)| *a)
                .collect();
            for a in straddling {
                decoded.remove(&a);
            }
            let tail = &raw[(point - start_va) as usize..size];
            let mut it = self.cs.disasm_iter(tail, point as u64).unwrap();
            while let Some(ci) = it.next() {
                let addr = ci.address() as u32;
                if decoded.contains_key(&addr) {
                    break; // rejoined a stream we already have
                }
                for inner in addr as u64 + 1..addr as u64 + ci.len() as u64 {
                    decoded.remove(&(inner as u32));
                }
                decoded.insert(addr, self.decode(&ci));
            }
        }
        decoded.into_values().collect()
    }

    /// scan_function: the "lite" linear decode (no detail, `bytes_hex` empty,
    /// only direct targets read from an op_str starting "0x").
    pub fn scan_function(&self, raw: &[u8], start_va: u32, end_va: u32) -> Vec<Insn> {
        let size = end_va as i64 - start_va as i64;
        if size <= 0 || size > raw.len() as i64 {
            return Vec::new();
        }
        let mut out = Vec::new();
        let mut it = self.lite.disasm_iter(&raw[..size as usize], start_va as u64).unwrap();
        while let Some(ci) = it.next() {
            let mut insn = Insn {
                address: ci.address() as u32,
                size: ci.len() as u32,
                mnemonic: ci.mnemonic().unwrap_or("").to_string(),
                op_str: ci.op_str().unwrap_or("").to_string(),
                bytes_hex: String::new(),
                lock: false,
                call_target: None,
                jump_target: None,
                operands: Vec::new(),
                groups: Vec::new(),
                memory_refs: Vec::new(),
                imm_values: Vec::new(),
                regs_written: Vec::new(),
            };
            if (insn.is_call() || insn.is_branch()) && insn.op_str.starts_with("0x") {
                // Python's int(op_str, 16) raises on anything but a bare number.
                let v = u64::from_str_radix(&insn.op_str[2..], 16)
                    .unwrap_or_else(|_| panic!("scan_function: op_str {:?} is no hex", insn.op_str))
                    as u32;
                if insn.is_call() {
                    insn.call_target = Some(v);
                } else {
                    insn.jump_target = Some(v);
                }
            }
            out.push(insn);
        }
        out
    }

    /// disassemble_cfg (uncached `_cfg_stream`): the instructions reachable
    /// from `entry_points`, sorted by address.
    pub fn disassemble_cfg(
        &self,
        raw: &[u8],
        start_va: u32,
        end_va: u32,
        entry_points: &[u32],
        stop_addresses: &HashSet<u32>,
        stop_mnemonics: &HashSet<String>,
    ) -> Vec<Insn> {
        let size = end_va as i64 - start_va as i64;
        if size <= 0 || size > raw.len() as i64 {
            return Vec::new();
        }
        let size = size as usize;
        let mut decoded: BTreeMap<u32, Insn> = BTreeMap::new();
        let mut worklist: Vec<u32> = entry_points.to_vec();
        let in_func = |t: Option<u32>| t.is_some_and(|t| start_va <= t && t < end_va);
        while let Some(entry) = worklist.pop() {
            if !(start_va <= entry && entry < end_va) || decoded.contains_key(&entry) {
                continue;
            }
            let offset = (entry - start_va) as usize;
            let mut it = self.cs.disasm_iter(&raw[offset..size], entry as u64).unwrap();
            while let Some(ci) = it.next() {
                let insn = self.decode(&ci);
                if insn.address != entry && stop_addresses.contains(&insn.address) {
                    break;
                }
                if insn.address >= end_va || decoded.contains_key(&insn.address) {
                    break;
                }
                if insn.is_cond_jump() && in_func(insn.jump_target) {
                    worklist.push(insn.jump_target.unwrap());
                }
                let is_jump = insn.is_jump();
                if is_jump && in_func(insn.jump_target) {
                    worklist.push(insn.jump_target.unwrap());
                }
                let stop = is_jump || insn.is_ret() || stop_mnemonics.contains(&insn.mnemonic);
                decoded.insert(insn.address, insn);
                if stop {
                    break;
                }
            }
        }
        decoded.into_values().collect()
    }
}

/// build_basic_blocks: partition `instructions` into basic blocks.
pub fn build_basic_blocks(
    instructions: &[Insn],
    func_start: u32,
    func_end: u32,
    extra_leaders: &[u32],
    stop_mnemonics: &HashSet<String>,
) -> Vec<BasicBlock> {
    if instructions.is_empty() {
        return Vec::new();
    }
    // `insn.jump_target and ...`: a target of 0 is false.
    let target_in = |t: Option<u32>| t.filter(|&t| t != 0 && func_start <= t && t < func_end);
    let mut leaders: HashSet<u64> = HashSet::new();
    leaders.insert(func_start as u64);
    leaders.extend(extra_leaders.iter().map(|&l| l as u64));
    for insn in instructions {
        if insn.is_branch() {
            if let Some(t) = target_in(insn.jump_target) {
                leaders.insert(t as u64);
            }
            leaders.insert(insn.end_address());
        } else if insn.is_call() || stop_mnemonics.contains(&insn.mnemonic) {
            leaders.insert(insn.end_address());
        }
    }
    let addr_to_idx: HashMap<u32, usize> =
        instructions.iter().enumerate().map(|(i, insn)| (insn.address, i)).collect();
    let sorted_leaders: BTreeSet<u32> = leaders
        .iter()
        .filter_map(|&l| u32::try_from(l).ok())
        .filter(|l| addr_to_idx.contains_key(l))
        .collect();
    let sorted_leaders: Vec<u32> = sorted_leaders.into_iter().collect();

    let mut blocks = Vec::new();
    for (i, &leader) in sorted_leaders.iter().enumerate() {
        let mut bb = BasicBlock { start: leader, instructions: Vec::new(), successors: Vec::new() };
        let mut idx = addr_to_idx[&leader];
        let next_leader = sorted_leaders.get(i + 1).copied().unwrap_or(func_end);
        while idx < instructions.len() {
            let insn = &instructions[idx];
            if insn.address >= next_leader && insn.address != leader {
                break;
            }
            bb.instructions.push(insn.clone());
            idx += 1;
            if insn.is_ret() || insn.is_jump() || stop_mnemonics.contains(&insn.mnemonic) {
                break;
            }
            if insn.is_cond_jump() {
                break;
            }
        }
        if let Some(last) = bb.instructions.last() {
            let end = last.end_address();
            if last.is_ret() || stop_mnemonics.contains(&last.mnemonic) {
                // no successors
            } else if last.is_jump() {
                if let Some(t) = target_in(last.jump_target) {
                    bb.successors.push(t);
                }
            } else if last.is_cond_jump() {
                if end < func_end as u64 {
                    bb.successors.push(end as u32);
                }
                if let Some(t) = target_in(last.jump_target) {
                    bb.successors.push(t);
                }
            } else if end < func_end as u64 && addr_to_idx.contains_key(&(end as u32)) {
                bb.successors.push(end as u32);
            }
        }
        blocks.push(bb);
    }
    blocks
}
