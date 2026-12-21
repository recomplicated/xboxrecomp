//! Capstone x86-32 as the disassembler's Python reads it. Straight on
//! capstone-sys: the capstone crate does not expose an instruction's eflags.

use capstone_sys as sys;
use std::ffi::CStr;

pub const REG_EFLAGS: u16 = sys::x86_reg::X86_REG_EFLAGS as u16;
pub const REG_ECX: u16 = sys::x86_reg::X86_REG_ECX as u16;
pub const REG_ESP: u16 = sys::x86_reg::X86_REG_ESP as u16;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum OpKind {
    Reg,
    Imm,
    Mem,
    Other,
}

/// One operand; the fields of the other kinds are 0.
#[derive(Clone, Copy, Debug)]
pub struct Op {
    pub kind: OpKind,
    pub reg: u16,
    pub imm: i64,
    pub base: u16,
    pub index: u16,
    pub seg: u16,
    pub scale: i32,
    pub disp: i64,
    pub size: u8,
}

/// A set of register ids.
#[derive(Clone, Copy, Default, Debug)]
pub struct Regs([u64; 4]);

impl Regs {
    fn add(&mut self, r: u16) {
        self.0[(r as usize >> 6) & 3] |= 1 << (r & 63);
    }
    pub fn has(&self, r: u16) -> bool {
        self.0[(r as usize >> 6) & 3] >> (r & 63) & 1 != 0
    }
}

/// One decoded instruction, copied out of Capstone's buffer.
#[derive(Clone)]
pub struct Dec {
    pub address: u32,
    pub size: u8,
    pub mnemonic: String,
    pub op_str: String,
    pub ops: Vec<Op>,
    pub eflags: u64,
    /// EFLAGS among the registers the instruction reads or writes implicitly.
    pub reads_flags: bool,
    pub writes_flags: bool,
    pub groups: [u8; 8],
    /// Every register written, implicit and explicit (cs_regs_access); only
    /// from `next_with_writes`.
    pub written: Regs,
}

impl Dec {
    pub fn end(&self) -> u32 {
        self.address.wrapping_add(self.size as u32)
    }
}

/// The bytes still to decode and the address of the first.
#[derive(Clone, Copy)]
pub struct Stream<'a> {
    pub code: &'a [u8],
    pub addr: u32,
}

pub struct Cs {
    handle: sys::csh,
    insn: *mut sys::cs_insn,
    detail: bool,
}

impl Cs {
    pub fn new(detail: bool) -> Cs {
        let mut handle: sys::csh = 0;
        // SAFETY: plain C calls; the handle is checked before it is used.
        unsafe {
            let err = sys::cs_open(sys::cs_arch::CS_ARCH_X86, sys::cs_mode::CS_MODE_32, &mut handle);
            assert!(err == sys::cs_err::CS_ERR_OK, "cs_open failed: {err}");
            let on = if detail { sys::cs_opt_value::CS_OPT_ON } else { sys::cs_opt_value::CS_OPT_OFF };
            sys::cs_option(handle, sys::cs_opt_type::CS_OPT_DETAIL, on as usize);
            let insn = sys::cs_malloc(handle);
            assert!(!insn.is_null(), "cs_malloc failed");
            Cs { handle, insn, detail }
        }
    }

    /// The next instruction of `s`, or None at the end of the bytes and at
    /// bytes that do not decode: what `Cs.disasm` yields one after another.
    pub fn next(&self, s: &mut Stream) -> Option<Dec> {
        self.step(s, false)
    }

    pub fn next_with_writes(&self, s: &mut Stream) -> Option<Dec> {
        self.step(s, true)
    }

    /// `list(cs.disasm(code, addr, count=n))`.
    pub fn take(&self, code: &[u8], addr: u32, n: usize) -> Vec<Dec> {
        let mut s = Stream { code, addr };
        std::iter::from_fn(|| self.next(&mut s)).take(n).collect()
    }

    fn step(&self, s: &mut Stream, writes: bool) -> Option<Dec> {
        let mut code = s.code.as_ptr();
        let mut size = s.code.len();
        let mut addr = s.addr as u64;
        // SAFETY: `code`/`size` describe a live slice, `insn` is this
        // handle's own buffer, and everything read is copied out before the
        // next call overwrites it. `Cs` is not Sync (raw pointer).
        unsafe {
            if !sys::cs_disasm_iter(self.handle, &mut code, &mut size, &mut addr, self.insn) {
                return None;
            }
            let i = &*self.insn;
            let text = |p: *const std::ffi::c_char| CStr::from_ptr(p).to_string_lossy().into_owned();
            let mut d = Dec {
                address: i.address as u32,
                size: i.size as u8,
                mnemonic: text(i.mnemonic.as_ptr()),
                op_str: text(i.op_str.as_ptr()),
                ops: Vec::new(),
                eflags: 0,
                reads_flags: false,
                writes_flags: false,
                groups: [0; 8],
                written: Regs::default(),
            };
            s.code = &s.code[i.size as usize..];
            s.addr = addr as u32;
            if self.detail && !i.detail.is_null() {
                let det = &*i.detail;
                let x86 = &det.__bindgen_anon_1.x86;
                d.eflags = x86.__bindgen_anon_1.eflags;
                d.reads_flags = det.regs_read[..det.regs_read_count as usize].contains(&REG_EFLAGS);
                d.writes_flags = det.regs_write[..det.regs_write_count as usize].contains(&REG_EFLAGS);
                d.groups[..det.groups_count as usize]
                    .copy_from_slice(&det.groups[..det.groups_count as usize]);
                d.ops = x86.operands[..x86.op_count as usize].iter().map(|o| operand(o)).collect();
                if writes {
                    let mut read: sys::cs_regs = [0; 64];
                    let mut written: sys::cs_regs = [0; 64];
                    let (mut nr, mut nw) = (0u8, 0u8);
                    let err = sys::cs_regs_access(self.handle, i, &mut read, &mut nr, &mut written, &mut nw);
                    if err == sys::cs_err::CS_ERR_OK {
                        for &r in &written[..nw as usize] {
                            d.written.add(r);
                        }
                    }
                }
            }
            Some(d)
        }
    }
}

/// SAFETY: `o` must be an operand Capstone filled in (its type names the
/// union's live member).
unsafe fn operand(o: &sys::cs_x86_op) -> Op {
    let mut op = Op {
        kind: OpKind::Other, reg: 0, imm: 0, base: 0, index: 0, seg: 0, scale: 1, disp: 0, size: o.size,
    };
    unsafe {
        let u = &o.__bindgen_anon_1;
        if o.type_ == sys::x86_op_type::X86_OP_REG {
            op.kind = OpKind::Reg;
            op.reg = u.reg as u16;
        } else if o.type_ == sys::x86_op_type::X86_OP_IMM {
            op.kind = OpKind::Imm;
            op.imm = u.imm;
        } else if o.type_ == sys::x86_op_type::X86_OP_MEM {
            op.kind = OpKind::Mem;
            op.base = u.mem.base as u16;
            op.index = u.mem.index as u16;
            op.seg = u.mem.segment as u16;
            op.scale = u.mem.scale;
            op.disp = u.mem.disp;
        }
    }
    op
}

impl Drop for Cs {
    fn drop(&mut self) {
        // SAFETY: both came from Capstone in `new` and are freed once.
        unsafe {
            sys::cs_free(self.insn, 1);
            sys::cs_close(&mut self.handle);
        }
    }
}
