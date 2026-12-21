//! Moves and the stack: lifter.py's _lift_movzx, _lift_movsx, _lift_xchg, _lift_push, _lift_pop.

use crate::fmt::{
    fmt_mem, fmt_operand_read, fmt_operand_write, is_word_operand, smem_accessor, width_or4,
};
use crate::insn::{Insn, OpType, Operand};
use crate::lifter::Lifter;

const BYTE_REGS: [&str; 8] = ["al", "bl", "cl", "dl", "ah", "bh", "ch", "dh"];
const WORD_REGS: [&str; 8] = ["ax", "bx", "cx", "dx", "si", "di", "bp", "sp"];

impl Lifter {
    /// _lift_movzx: zero-extend a byte/word source to 32 bits.
    pub(crate) fn lift_movzx(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* movzx: bad operands */".to_string()]);
        }
        let mut src = fmt_operand_read(&ops[1]);
        match ops[1].ty {
            OpType::Mem => match ops[1].mem_size {
                1 => src = format!("ZX8({})", src),
                2 => src = format!("ZX16({})", src),
                _ => {}
            },
            OpType::Reg => {
                let r = ops[1].reg_name();
                if BYTE_REGS.contains(&r) {
                    src = format!("ZX8({})", src);
                } else if WORD_REGS.contains(&r) {
                    src = format!("ZX16({})", src);
                }
            }
            OpType::Imm => {}
        }
        Some(vec![fmt_operand_write(&ops[0], &src)])
    }

    /// _lift_movsx: sign-extend a byte/word source to 32 bits.
    pub(crate) fn lift_movsx(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* movsx: bad operands */".to_string()]);
        }
        let mut src = fmt_operand_read(&ops[1]);
        match ops[1].ty {
            OpType::Mem => {
                let accessor = smem_accessor(ops[1].mem_size);
                let addr = fmt_mem(&ops[1]);
                src = format!("(uint32_t)(int32_t){}({})", accessor, addr);
            }
            OpType::Reg => {
                let r = ops[1].reg_name();
                if BYTE_REGS.contains(&r) {
                    src = format!("SX8({})", src);
                } else if WORD_REGS.contains(&r) {
                    src = format!("SX16({})", src);
                }
            }
            OpType::Imm => {}
        }
        Some(vec![fmt_operand_write(&ops[0], &src)])
    }

    /// _lift_xchg: atomic exchange with a memory operand, else a swap through _tmp.
    pub(crate) fn lift_xchg(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* xchg: bad operands */".to_string()]);
        }
        let mem: Vec<&Operand> = ops[..2].iter().filter(|o| o.ty == OpType::Mem).collect();
        if mem.len() == 1 {
            let reg = if ops[0].ty == OpType::Mem { &ops[1] } else { &ops[0] };
            let bits = 8 * width_or4(mem[0]);
            return Some(vec![
                format!(
                    "{{ uint{b}_t _old = RECOMP_ATOMIC_XCHG{b}(XBOX_PTR({}), {});",
                    fmt_mem(mem[0]),
                    fmt_operand_read(reg),
                    b = bits
                ),
                format!("  {} }} /* xchg */", fmt_operand_write(reg, "_old")),
            ]);
        }
        let a = fmt_operand_read(&ops[0]);
        let b = fmt_operand_read(&ops[1]);
        Some(vec![
            format!("{{ uint32_t _tmp = {};", a),
            fmt_operand_write(&ops[0], &b),
            format!("{} }}", fmt_operand_write(&ops[1], "_tmp")),
        ])
    }

    /// _lift_push: PUSH32, or a 2-byte push for a word operand.
    pub(crate) fn lift_push(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.is_empty() {
            return Some(vec!["/* push: no operand */".to_string()]);
        }
        let val = fmt_operand_read(&ops[0]);
        if is_word_operand(&ops[0]) {
            return Some(vec![format!("esp -= 2; MEM16(esp) = (uint16_t)({});", val)]);
        }
        Some(vec![format!("PUSH32(esp, {});", val)])
    }

    /// _lift_pop: POP32, a 2-byte pop for a word operand, segment registers discarded.
    pub(crate) fn lift_pop(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.is_empty() {
            return Some(vec!["/* pop: no operand */".to_string()]);
        }
        if is_word_operand(&ops[0]) {
            return Some(vec![format!(
                "{{ uint16_t _tmp = MEM16(esp); esp += 2; {} }}",
                fmt_operand_write(&ops[0], "_tmp")
            )]);
        }
        if ops[0].ty == OpType::Reg {
            let r = ops[0].reg_name();
            if ["fs", "gs", "cs", "ds", "es", "ss"].contains(&r) {
                return Some(vec![format!(
                    "{{ uint32_t _tmp; POP32(esp, _tmp); }} /* pop {} - segment register */",
                    r
                )]);
            }
            if let Some(name) = self.trace_exit_name.as_deref().filter(|s| !s.is_empty()) {
                return Some(vec![
                    format!("RECOMP_TRACE_ESP(\"{}\", \"pop {}\");", name, r),
                    format!("POP32(esp, {});", r),
                ]);
            }
            Some(vec![format!("POP32(esp, {});", r)])
        } else {
            Some(vec![format!(
                "{{ uint32_t _tmp; POP32(esp, _tmp); {} }}",
                fmt_operand_write(&ops[0], "_tmp")
            )])
        }
    }
}
