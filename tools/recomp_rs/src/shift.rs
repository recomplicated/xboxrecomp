//! Shifts and rotates: lifter.py's _lift_shift, _lift_sar, _lift_rotate,
//! _lift_rotate_carry and _lift_double_shift (with _lift_shld/_lift_shrd).

use crate::fmt::{fmt_operand_read, fmt_operand_write, width_or4};
use crate::insn::{Insn, Operand};
use crate::lifter::Lifter;

impl Lifter {
    /// _lift_shift; c_op is "<<" or ">>". Count masked to 5 bits; CF only when the count is nonzero.
    pub(crate) fn lift_shift(&self, _insn: &Insn, ops: &[Operand], c_op: &str) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* shift: bad operands */".to_string()]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let cnt = format!("(({}) & 31u)", fmt_operand_read(&ops[1]));
        let mut out = Vec::new();
        if self.needs_cf {
            let w = width_or4(&ops[0]) * 8;
            let bit = if c_op == ">>" {
                format!("(({}) - 1) & 31u", cnt)
            } else {
                format!("({} - ({})) & 31u", w, cnt)
            };
            out.push(format!("if ({}) _cf = (int)(((uint32_t)({}) >> ({})) & 1u);", cnt, dst, bit));
        }
        out.push(fmt_operand_write(&ops[0], &format!("(uint32_t)({}) {} {}", dst, c_op, cnt)));
        out.push(self.result_snapshot(ops, "shift", false));
        Some(out)
    }

    /// _lift_sar: arithmetic shift right at the operand's own width, count masked to 5 bits.
    pub(crate) fn lift_sar(&self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* sar: bad operands */".to_string()]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let cnt = format!("(({}) & 31u)", fmt_operand_read(&ops[1]));
        let width = width_or4(&ops[0]) * 8;
        let signed = format!("(int32_t)(int{}_t)({})", width, dst);
        let mut out = Vec::new();
        if self.needs_cf {
            out.push(format!(
                "if ({}) _cf = (int)(((uint32_t)({}) >> ((({}) - 1) & 31u)) & 1);",
                cnt, signed, cnt
            ));
        }
        out.push(fmt_operand_write(&ops[0], &format!("(uint32_t)(({}) >> {})", signed, cnt)));
        out.push(self.result_snapshot(ops, "sar", false));
        Some(out)
    }

    /// _lift_rotate; m is "rol" or "ror". Rotates at the operand's width; CF is the wrapped bit.
    pub(crate) fn lift_rotate(&self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec![format!("/* {}: bad operands */", m)]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let cnt = fmt_operand_read(&ops[1]);
        let bits = width_or4(&ops[0]) * 8;
        let suffix = match bits {
            8 => "8",
            16 => "16",
            _ => "32",
        };
        let func = format!("{}{}", if m == "rol" { "ROL" } else { "ROR" }, suffix);
        let mut out = vec![fmt_operand_write(&ops[0], &format!("{}({}, {})", func, dst, cnt))];
        if self.needs_cf {
            let res = fmt_operand_read(&ops[0]);
            let take = if m == "rol" {
                format!("(({}) & 1u)", res)
            } else {
                format!("((({}) >> {}) & 1u)", res, bits - 1)
            };
            out.push(format!("if (({}) & 31u) _cf = (int){};", cnt, take));
        }
        Some(out)
    }

    /// _lift_rotate_carry; m is "rcl" or "rcr". The carry flag is one of the rotated bits.
    pub(crate) fn lift_rotate_carry(&self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec![format!("/* {}: bad operands */", m)]);
        }
        let width = width_or4(&ops[0]) * 8;
        let dst = fmt_operand_read(&ops[0]);
        let cnt = fmt_operand_read(&ops[1]);
        let left = if m == "rcl" { 1 } else { 0 };
        let write = fmt_operand_write(&ops[0], "_rcv");
        Some(vec![
            format!(
                "{{ uint32_t _rcv = RC_ROT((uint32_t)({}), (unsigned)({}), &_cf, {}, {});",
                dst, cnt, width, left
            ),
            format!("  {} }} /* {} */", write, m),
        ])
    }

    /// _lift_double_shift; m is "shld" or "shrd". Count masked to 1..w-1 inside a guard
    /// (a masked zero leaves destination and flags alone).
    pub(crate) fn lift_double_shift(&self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.len() < 3 {
            return Some(vec![format!("/* {}: bad operands */", m)]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let src = fmt_operand_read(&ops[1]);
        let cnt = fmt_operand_read(&ops[2]);
        let w = width_or4(&ops[0]) * 8;
        let expr = if m == "shld" {
            format!("({} << _c) | ({} >> ({} - _c))", dst, src, w)
        } else {
            format!("({} >> _c) | ({} << ({} - _c))", dst, src, w)
        };
        Some(vec![format!(
            "{{ uint32_t _c = (uint32_t)({}) & 31u; if (_c && _c < {}u) {{ {} {} }} }}  /* {} */",
            cnt,
            w,
            fmt_operand_write(&ops[0], &expr),
            self.result_snapshot(ops, m, false),
            m
        )])
    }
}
