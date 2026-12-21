//! lifter.py's operand formatting, one function per Python function of the
//! same name (without the leading underscore). Every handler builds its C
//! from these, so they must match the Python byte for byte, quirks included:
//! a negative displacement prints as a signed decimal ("ebp + -8").

use crate::insn::{OpType, Operand};

/// _fmt_imm. Takes i64 because a negative displacement passes through here.
pub fn fmt_imm(val: i64) -> String {
    if val == 0 {
        "0".to_string()
    } else if val <= 9 {
        val.to_string()
    } else if val > 0x7FFF_FFFF {
        format!("0x{:08X}u", val)
    } else {
        format!("0x{:X}", val)
    }
}

const SEG_REGS: [&str; 6] = ["fs", "gs", "cs", "ds", "es", "ss"];

fn sub_reg(name: &str) -> Option<&'static str> {
    Some(match name {
        "al" => "LO8(eax)",
        "ah" => "HI8(eax)",
        "ax" => "LO16(eax)",
        "bl" => "LO8(ebx)",
        "bh" => "HI8(ebx)",
        "bx" => "LO16(ebx)",
        "cl" => "LO8(ecx)",
        "ch" => "HI8(ecx)",
        "cx" => "LO16(ecx)",
        "dl" => "LO8(edx)",
        "dh" => "HI8(edx)",
        "dx" => "LO16(edx)",
        "si" => "LO16(esi)",
        "di" => "LO16(edi)",
        "bp" => "LO16(ebp)",
        "sp" => "LO16(esp)",
        _ => return None,
    })
}

/// _fmt_reg (the size argument is unused in the Python).
pub fn fmt_reg(name: &str) -> String {
    if name.is_empty() {
        return "0".to_string();
    }
    if SEG_REGS.contains(&name) {
        return format!("0 /* seg:{name} */");
    }
    match sub_reg(name) {
        Some(s) => s.to_string(),
        None => name.to_string(),
    }
}

/// _fmt_set_reg.
pub fn fmt_set_reg(name: &str, value: &str) -> String {
    if SEG_REGS.contains(&name) {
        return format!("/* mov {name}, {value} - segment register */;");
    }
    let (mac, full) = match name {
        "al" => ("SET_LO8", "eax"),
        "ah" => ("SET_HI8", "eax"),
        "ax" => ("SET_LO16", "eax"),
        "bl" => ("SET_LO8", "ebx"),
        "bh" => ("SET_HI8", "ebx"),
        "bx" => ("SET_LO16", "ebx"),
        "cl" => ("SET_LO8", "ecx"),
        "ch" => ("SET_HI8", "ecx"),
        "cx" => ("SET_LO16", "ecx"),
        "dl" => ("SET_LO8", "edx"),
        "dh" => ("SET_HI8", "edx"),
        "dx" => ("SET_LO16", "edx"),
        "si" => ("SET_LO16", "esi"),
        "di" => ("SET_LO16", "edi"),
        "bp" => ("SET_LO16", "ebp"),
        "sp" => ("SET_LO16", "esp"),
        _ => return format!("{name} = {value};"),
    };
    format!("{mac}({full}, {value});")
}

/// _mem_accessor.
pub fn mem_accessor(size: i64) -> &'static str {
    match size {
        1 => "MEM8",
        2 => "MEM16",
        _ => "MEM32",
    }
}

/// _smem_accessor.
pub fn smem_accessor(size: i64) -> &'static str {
    match size {
        1 => "SMEM8",
        2 => "SMEM16",
        8 => "SMEM64",
        _ => "SMEM32",
    }
}

pub const APU_MMIO_TRAP_LO: i64 = 0xFE80_0000;
pub const APU_MMIO_TRAP_HI: i64 = 0xFE83_0000;

fn truthy(s: &Option<String>) -> Option<&str> {
    s.as_deref().filter(|s| !s.is_empty())
}

/// _mmio_direct_const.
pub fn mmio_direct_const(op: &Operand) -> Option<u32> {
    if !op.is_mem() || truthy(&op.mem_base).is_some() || truthy(&op.mem_index).is_some() {
        return None;
    }
    if op.mem_seg.as_deref() == Some("fs") {
        return None;
    }
    let size = if op.mem_size != 0 { op.mem_size } else { 4 };
    if !matches!(size, 1 | 2 | 4) {
        return None;
    }
    let addr = op.mem_disp & 0xFFFF_FFFF;
    if addr < APU_MMIO_TRAP_LO || addr + size > APU_MMIO_TRAP_HI {
        return None;
    }
    Some(addr as u32)
}

/// _fmt_fpu_operand.
pub fn fmt_fpu_operand(op: &Operand) -> Option<String> {
    match op.ty {
        OpType::Mem => {
            let acc = if op.mem_size == 8 { "MEMD" } else { "MEMF" };
            Some(format!("{acc}({})", fmt_mem(op)))
        }
        OpType::Reg => {
            let name = op.reg_name();
            if name == "st" {
                Some("fp_st(0)".to_string())
            } else if name.starts_with("st(") && name.ends_with(')') {
                Some(format!("fp_st({})", &name[3..name.len() - 1]))
            } else {
                None
            }
        }
        OpType::Imm => None,
    }
}

const LEGACY_PREFIXES: [u8; 11] = [0xF0, 0xF2, 0xF3, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65, 0x66, 0x67];

/// _legacy_prefixes: the prefix bytes in front of the opcode. An unparsable
/// hex string gives the empty set, as in the Python.
pub fn legacy_prefixes(bytes_hex: &str) -> Vec<u8> {
    let mut out = Vec::new();
    if bytes_hex.len() % 2 != 0 {
        return out;
    }
    let mut raw = Vec::new();
    for i in (0..bytes_hex.len()).step_by(2) {
        match u8::from_str_radix(&bytes_hex[i..i + 2], 16) {
            Ok(b) => raw.push(b),
            Err(_) => return Vec::new(),
        }
    }
    for b in raw {
        if !LEGACY_PREFIXES.contains(&b) {
            break;
        }
        if !out.contains(&b) {
            out.push(b);
        }
    }
    out
}

/// _fmt_mem: the address expression of a memory operand.
pub fn fmt_mem(op: &Operand) -> String {
    let mut parts: Vec<String> = Vec::new();
    if op.mem_seg.as_deref() == Some("fs") {
        parts.push("XBOX_FS_BASE".to_string());
    }
    if let Some(b) = truthy(&op.mem_base) {
        parts.push(fmt_reg(b));
    }
    if let Some(i) = truthy(&op.mem_index) {
        let idx = fmt_reg(i);
        if op.mem_scale > 1 {
            parts.push(format!("{idx} * {}", op.mem_scale));
        } else {
            parts.push(idx);
        }
    }
    if op.mem_disp != 0 {
        // The Python's "disp > 0x80000000" branch inside "disp < 0" can never
        // be taken: a negative displacement always prints as itself.
        parts.push(fmt_imm(op.mem_disp));
    }
    if parts.is_empty() {
        return "0".to_string();
    }
    parts.join(" + ")
}

/// _fmt_mem_read.
pub fn fmt_mem_read(op: &Operand) -> String {
    format!("{}({})", mem_accessor(op.mem_size), fmt_mem(op))
}

/// _fmt_mem_write.
pub fn fmt_mem_write(op: &Operand, value: &str) -> String {
    format!("{}({}) = {value};", mem_accessor(op.mem_size), fmt_mem(op))
}

/// _operand_width: bytes, or None for an immediate.
pub fn operand_width(op: &Operand) -> Option<i64> {
    match op.ty {
        OpType::Mem => Some(if op.mem_size != 0 { op.mem_size } else { 4 }),
        OpType::Reg => {
            // str(None).lower() is "none", which is not in the table.
            let name = op.reg.as_deref().map(|s| s.to_lowercase()).unwrap_or_default();
            Some(match name.as_str() {
                "al" | "ah" | "bl" | "bh" | "cl" | "ch" | "dl" | "dh" => 1,
                "ax" | "bx" | "cx" | "dx" | "si" | "di" | "bp" | "sp" => 2,
                _ => 4,
            })
        }
        OpType::Imm => None,
    }
}

/// `(_operand_width(op) or 4)`, the form most handlers use.
pub fn width_or4(op: &Operand) -> i64 {
    operand_width(op).filter(|&w| w != 0).unwrap_or(4)
}

/// _narrow_source.
pub fn narrow_source(ops: &[Operand]) -> String {
    let src = fmt_operand_read(&ops[1]);
    let width = width_or4(&ops[0]);
    if ops[1].is_imm() && width < 4 {
        format!("(({src}) & 0x{:X}u)", (1i64 << (width * 8)) - 1)
    } else {
        src
    }
}

/// _fmt_operand_read.
pub fn fmt_operand_read(op: &Operand) -> String {
    match op.ty {
        OpType::Reg => fmt_reg(op.reg_name()),
        OpType::Imm => fmt_imm(op.imm.unwrap_or(0)),
        OpType::Mem => fmt_mem_read(op),
    }
}

/// _is_word_operand.
pub fn is_word_operand(op: &Operand) -> bool {
    match op.ty {
        OpType::Reg => matches!(op.reg_name(), "ax" | "bx" | "cx" | "dx" | "si" | "di" | "bp" | "sp"),
        OpType::Mem => op.mem_size == 2,
        OpType::Imm => false,
    }
}

/// _fmt_operand_write: a C statement.
pub fn fmt_operand_write(op: &Operand, value: &str) -> String {
    match op.ty {
        OpType::Reg => fmt_set_reg(op.reg_name(), value),
        OpType::Mem => fmt_mem_write(op, value),
        OpType::Imm => "/* cannot write to imm */;".to_string(),
    }
}

/// _has_xmm_operand.
pub fn has_xmm_operand(ops: &[Operand]) -> bool {
    ops.iter().any(|o| o.is_reg() && o.reg_name().starts_with("xmm"))
}
