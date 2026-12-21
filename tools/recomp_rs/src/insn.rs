//! tools/recomp/disasm.py's Instruction and Operand, as the lifter reads them.
//! Field names follow the Python; the corpus spells an operand as the array
//! [type, reg, imm, mem_base, mem_index, mem_scale, mem_disp, mem_size, mem_seg].

use serde::Deserialize;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum OpType {
    Reg,
    Imm,
    Mem,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(from = "OperandRow")]
pub struct Operand {
    pub ty: OpType,
    /// Register name as capstone spells it ("eax", "al", "st(1)", "xmm0").
    pub reg: Option<String>,
    /// Immediate, already masked to 32 bits by the decoder.
    pub imm: Option<i64>,
    pub mem_base: Option<String>,
    pub mem_index: Option<String>,
    pub mem_scale: i64,
    /// Masked to 32 bits when non-negative, left negative otherwise (the
    /// decoder's `disp & 0xFFFFFFFF if disp >= 0 else disp`).
    pub mem_disp: i64,
    /// Bytes; 0 when the decoder gave none.
    pub mem_size: i64,
    pub mem_seg: Option<String>,
}

#[derive(Deserialize)]
struct OperandRow(
    OpType,
    Option<String>,
    Option<i64>,
    Option<String>,
    Option<String>,
    Option<i64>,
    Option<i64>,
    Option<i64>,
    Option<String>,
);

impl From<OperandRow> for Operand {
    fn from(r: OperandRow) -> Self {
        Operand {
            ty: r.0,
            reg: r.1,
            imm: r.2,
            mem_base: r.3,
            mem_index: r.4,
            // The tests' hand-made operands may hold None here; every use in
            // lifter.py treats None as it treats the default.
            mem_scale: r.5.unwrap_or(1),
            mem_disp: r.6.unwrap_or(0),
            mem_size: r.7.unwrap_or(0),
            mem_seg: r.8,
        }
    }
}

impl Operand {
    pub fn is_reg(&self) -> bool {
        self.ty == OpType::Reg
    }
    pub fn is_imm(&self) -> bool {
        self.ty == OpType::Imm
    }
    pub fn is_mem(&self) -> bool {
        self.ty == OpType::Mem
    }
    /// The register name, "" for None (Python's `op.reg or ""`).
    pub fn reg_name(&self) -> &str {
        self.reg.as_deref().unwrap_or("")
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct Insn {
    /// Only in the corpus's conflict records; 0 otherwise.
    #[serde(default)]
    pub address: u32,
    pub size: u32,
    #[serde(rename = "m")]
    pub mnemonic: String,
    pub op_str: String,
    #[serde(rename = "bytes")]
    pub bytes_hex: String,
    pub lock: bool,
    pub call_target: Option<u32>,
    pub jump_target: Option<u32>,
    #[serde(rename = "ops")]
    pub operands: Vec<Operand>,
    /// disasm.Instruction's analysis fields: Capstone's group ids, absolute
    /// memory operands, immediates and the registers written. The lifter
    /// does not read them; the corpus of lift calls does not carry them.
    #[serde(default)]
    pub groups: Vec<u8>,
    #[serde(default)]
    pub memory_refs: Vec<u32>,
    #[serde(default)]
    pub imm_values: Vec<u32>,
    #[serde(default)]
    pub regs_written: Vec<String>,
}
