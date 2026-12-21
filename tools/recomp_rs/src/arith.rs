//! Arithmetic and compares: lifter.py's _lift_alu_binop, _lift_inc_dec, _lift_imul (with _lift_product), _lift_muldiv, _lift_sbb, _lift_adc, _lift_cmp, _lift_test (with _snapshot_flags and normalise_zero_test).

use crate::fmt::{fmt_operand_read, fmt_operand_write, narrow_source, operand_width, width_or4};
use crate::insn::{Insn, OpType, Operand};
use crate::lifter::{snap_mask, Lifter};

/// normalise_zero_test: `test X, X` becomes `cmp X, 0`.
pub(crate) fn normalise_zero_test(m: &str, ops: &[Operand]) -> (String, Vec<Operand>) {
    if m == "test"
        && ops.len() == 2
        && ops[0].ty == OpType::Reg
        && ops[1].ty == OpType::Reg
        && !ops[0].reg_name().is_empty()
        && ops[0].reg == ops[1].reg
    {
        let imm = Operand {
            ty: OpType::Imm,
            reg: None,
            imm: Some(0),
            mem_base: None,
            mem_index: None,
            mem_scale: 1,
            mem_disp: 0,
            mem_size: ops[0].mem_size,
            mem_seg: None,
        };
        return ("cmp".to_string(), vec![ops[0].clone(), imm]);
    }
    (m.to_string(), ops.to_vec())
}

impl Lifter {
    /// _lift_alu_binop (add, sub, and, or, xor).
    pub(crate) fn lift_alu_binop(&mut self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec![format!("/* {m}: bad operands */")]);
        }
        let c_op = match m {
            "add" => "+",
            "sub" => "-",
            "and" => "&",
            "or" => "|",
            _ => "^",
        };
        let dst = fmt_operand_read(&ops[0]);
        let src = narrow_source(ops);
        if m == "xor" && ops[0].ty == OpType::Reg && ops[1].ty == OpType::Reg && ops[0].reg == ops[1].reg {
            let mut out = Vec::new();
            if self.needs_cf {
                out.push("_cf = 0; /* xor clears CF */".to_string());
            }
            out.push(fmt_operand_write(&ops[0], "0") + " /* xor self */");
            out.push(self.result_snapshot(ops, m, false));
            return Some(out);
        }
        let expr = format!("{dst} {c_op} {src}");
        let mut out = Vec::new();
        if m == "add" || m == "sub" {
            out.push(self.result_snapshot(ops, m, true));
        }
        if self.needs_cf {
            if m == "add" {
                let w = width_or4(&ops[0]);
                out.push(format!(
                    "_cf = (int)((((uint64_t)({dst}) + (uint64_t)({src})) >> {}) & 1);",
                    w * 8
                ));
            } else if m == "sub" {
                out.push(format!("_cf = (int)((uint32_t)({dst}) < (uint32_t)({src}));"));
            } else {
                out.push("_cf = 0; /* logical op clears CF */".to_string());
            }
        }
        out.push(fmt_operand_write(&ops[0], &expr));
        out.push(self.result_snapshot(ops, m, false));
        Some(out)
    }

    /// _lift_inc_dec.
    pub(crate) fn lift_inc_dec(&mut self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.is_empty() {
            return Some(vec![format!("/* {m}: no operand */")]);
        }
        let val = fmt_operand_read(&ops[0]);
        let op_char = if m == "inc" { "+" } else { "-" };
        let full = ["eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"];
        let mut out = if ops[0].ty == OpType::Reg && full.contains(&ops[0].reg_name()) {
            vec![format!("{val}{}", if m == "inc" { "++;" } else { "--;" })]
        } else {
            vec![fmt_operand_write(&ops[0], &format!("{val} {op_char} 1"))]
        };
        let size = width_or4(&ops[0]);
        let (mask, sx) = snap_mask(size);
        let overflow_result: i64 = (1i64 << (size * 8 - 1)) - if m == "dec" { 1 } else { 0 };
        out.push(format!("_fa = (uint32_t)({val}) & {mask};"));
        out.push(format!(
            "_fas = (int32_t){sx}(_fa); _fb = (_fa == 0x{overflow_result:X}u); /* {m} result/SF/OF; CF unchanged */"
        ));
        Some(out)
    }

    /// _lift_sbb.
    pub(crate) fn lift_sbb(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* sbb: bad operands */".to_string()]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let src = narrow_source(ops);
        if ops[0].ty == OpType::Reg && ops[1].ty == OpType::Reg && ops[0].reg == ops[1].reg {
            return Some(vec![
                fmt_operand_write(&ops[0], "_cf ? 0xFFFFFFFF : 0") + " /* sbb self (CF extend) */ _fb = 0;",
                self.result_snapshot(ops, "sbb", false),
            ]);
        }
        let w = width_or4(&ops[0]) * 8;
        let wr = fmt_operand_write(&ops[0], "(uint32_t)_t");
        Some(vec![
            format!(
                "{{ uint64_t _t = (uint64_t)({dst}) - (uint64_t)({src}) - (uint64_t)_cf; _cf = (int)((_t >> {w}) & 1); _fb = (((uint32_t)({dst}) ^ (uint32_t)({src})) & ((uint32_t)({dst}) ^ (uint32_t)_t)) >> {} & 1u; {wr} }}  /* sbb */",
                w - 1
            ),
            self.result_snapshot(ops, "sbb", false),
        ])
    }

    /// _lift_adc.
    pub(crate) fn lift_adc(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* adc: bad operands */".to_string()]);
        }
        let dst = fmt_operand_read(&ops[0]);
        let src = narrow_source(ops);
        let w = width_or4(&ops[0]) * 8;
        let wr = fmt_operand_write(&ops[0], "(uint32_t)_t");
        Some(vec![
            format!(
                "{{ uint64_t _t = (uint64_t)({dst}) + (uint64_t)({src}) + (uint64_t)_cf; _cf = (int)((_t >> {w}) & 1); _fb = (((uint32_t)({dst}) ^ (uint32_t)_t) & ((uint32_t)({src}) ^ (uint32_t)_t)) >> {} & 1u; {wr} }}  /* adc */",
                w - 1
            ),
            self.result_snapshot(ops, "adc", false),
        ])
    }

    /// _lift_imul: one-operand product, or the two/three-operand truncating form.
    pub(crate) fn lift_imul(&mut self, _insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        let nops = ops.len();
        if nops == 1 {
            return Some(self.lift_product(ops, true));
        }
        if nops == 2 || nops == 3 {
            let a = fmt_operand_read(&ops[nops - 2]);
            let b = fmt_operand_read(&ops[nops - 1]);
            let (_, sx) = snap_mask(width_or4(&ops[0]));
            return Some(vec![
                format!(
                    "_fa = ((int64_t){sx}({a}) * (int64_t){sx}({b}) != (int64_t){sx}((uint32_t)({a}) * (uint32_t)({b})));"
                ),
                fmt_operand_write(&ops[0], &format!("(uint32_t)((int32_t){a} * (int32_t){b})")),
            ]);
        }
        Some(vec!["/* imul: unexpected form */".to_string()])
    }

    /// _lift_product: eax times the operand into edx:eax (or ax, dx:ax).
    fn lift_product(&self, ops: &[Operand], signed: bool) -> Vec<String> {
        let width = width_or4(&ops[0]) * 8;
        let src = fmt_operand_read(&ops[0]);
        let narrow = format!("{}{}_t", if signed { "int" } else { "uint" }, width);
        let wide = if signed { "int64_t" } else { "uint64_t" };
        let overflow = if signed {
            format!("_r != ({wide})({narrow})_r")
        } else {
            format!("(_r >> {width}) != 0")
        };
        let write = if width == 8 {
            "SET_LO16(eax, _r);"
        } else if width == 16 {
            "SET_LO16(eax, _r); SET_LO16(edx, (uint64_t)_r >> 16);"
        } else {
            "eax = (uint32_t)_r; edx = (uint32_t)((uint64_t)_r >> 32);"
        };
        let carry = if self.needs_cf { " _cf = (int)_fa;" } else { "" };
        vec![
            format!("{{ {wide} _r = ({wide})({narrow})eax * ({wide})({narrow})({src});"),
            format!("  _fa = ({overflow});{carry} {write} }}"),
        ]
    }

    /// _lift_muldiv (mul, div, idiv).
    pub(crate) fn lift_muldiv(&mut self, _insn: &Insn, ops: &[Operand], m: &str) -> Option<Vec<String>> {
        if ops.is_empty() {
            return Some(vec![format!("/* {m}: no operand */")]);
        }
        let src = fmt_operand_read(&ops[0]);
        let w = operand_width(&ops[0]).filter(|&w| w != 0).unwrap_or(4);
        if m == "mul" {
            return Some(self.lift_product(ops, false));
        }
        if m == "div" {
            if w == 1 {
                return Some(vec![
                    format!("{{ uint32_t _n = LO16(eax), _d = (uint8_t)({src});"),
                    "  SET_LO8(eax, _n / _d); SET_HI8(eax, _n % _d); } /* div r/m8 */".to_string(),
                ]);
            }
            if w == 2 {
                return Some(vec![
                    format!("{{ uint32_t _n = ((uint32_t)LO16(edx) << 16) | LO16(eax), _d = (uint16_t)({src});"),
                    "  SET_LO16(eax, _n / _d); SET_LO16(edx, _n % _d); } /* div r/m16 */".to_string(),
                ]);
            }
            return Some(vec![
                format!("{{ uint64_t _dividend = ((uint64_t)edx << 32) | eax; uint32_t _d = (uint32_t)({src});"),
                "  eax = (uint32_t)(_dividend / _d);".to_string(),
                "  edx = (uint32_t)(_dividend % _d); }".to_string(),
            ]);
        }
        if m == "idiv" {
            if w == 1 {
                return Some(vec![
                    format!("{{ int32_t _n = (int16_t)LO16(eax), _d = (int8_t)({src});"),
                    "  SET_LO8(eax, (uint32_t)(_n / _d)); SET_HI8(eax, (uint32_t)(_n % _d)); } /* idiv r/m8 */"
                        .to_string(),
                ]);
            }
            if w == 2 {
                return Some(vec![
                    format!(
                        "{{ int32_t _n = (int32_t)(((uint32_t)LO16(edx) << 16) | LO16(eax)), _d = (int16_t)({src});"
                    ),
                    "  SET_LO16(eax, (uint32_t)(_n / _d)); SET_LO16(edx, (uint32_t)(_n % _d)); } /* idiv r/m16 */"
                        .to_string(),
                ]);
            }
            return Some(vec![
                format!("{{ int64_t _dividend = ((int64_t)(int32_t)edx << 32) | eax; int32_t _d = (int32_t)({src});"),
                "  eax = (uint32_t)((int32_t)(_dividend / _d));".to_string(),
                "  edx = (uint32_t)((int32_t)(_dividend % _d)); }".to_string(),
            ]);
        }
        Some(vec![format!("/* {m}: unhandled */")])
    }

    /// _snapshot_flags: capture a cmp/test's operands at the comparison.
    pub(crate) fn snapshot_flags(&self, _insn: &Insn, ops: &[Operand], kind: &str) -> Vec<String> {
        let mut size = operand_width(&ops[0]);
        if size.is_none() {
            size = operand_width(&ops[1]);
        }
        let size = match size {
            Some(s @ (1 | 2 | 4)) => s,
            _ => 4,
        };
        let (mask, sx) = snap_mask(size);
        let lhs = fmt_operand_read(&ops[0]);
        let rhs = fmt_operand_read(&ops[1]);
        let mut out = vec![
            format!("_fa = (uint32_t)({lhs}) & {mask}; _fb = (uint32_t)({rhs}) & {mask};"),
            format!(
                "_fas = (int32_t){sx}(_fa); _fbs = (int32_t){sx}(_fb); /* {kind} {lhs}, {rhs} ({}-bit) */",
                size * 8
            ),
        ];
        if self.needs_cf {
            let zero_rhs = ops[1].ty == OpType::Imm && ops[1].imm.unwrap_or(0) == 0;
            if kind == "cmp" && !zero_rhs {
                out.push("_cf = (int)(_fa < _fb);".to_string());
            } else {
                out.push("_cf = 0; /* nothing borrows from zero */".to_string());
            }
        }
        out
    }

    /// _lift_cmp.
    pub(crate) fn lift_cmp(&mut self, insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* cmp: bad operands */".to_string()]);
        }
        Some(self.snapshot_flags(insn, ops, "cmp"))
    }

    /// _lift_test.
    pub(crate) fn lift_test(&mut self, insn: &Insn, ops: &[Operand]) -> Option<Vec<String>> {
        if ops.len() < 2 {
            return Some(vec!["/* test: bad operands */".to_string()]);
        }
        let (kind, ops) = normalise_zero_test("test", ops);
        Some(self.snapshot_flags(insn, &ops, &kind))
    }
}
