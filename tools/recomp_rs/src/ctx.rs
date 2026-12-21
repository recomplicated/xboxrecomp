//! What the control-flow handlers read besides the instruction: the title's
//! tables (lifter.py's Lifter.__init__ arguments and the SEH/setjmp helper
//! addresses), config.py's section table, and the per-function state the
//! translator sets before lifting each function. Deserialized from the
//! corpus's "ctx" and "fn" lines (record.py).

use serde::Deserialize;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;

/// config.py's Section.
#[derive(Debug, Clone, Deserialize)]
pub struct Section {
    pub name: String,
    pub va: u32,
    pub va_size: u32,
    pub raw_addr: u32,
    pub raw_size: u32,
    pub is_code: bool,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct XbeRef {
    pub path: Option<String>,
    pub hex: Option<String>,
}

/// The whole-title tables. Shared by every function of a run.
#[derive(Debug, Default, Clone)]
pub struct TitleCtx {
    /// func_db: address -> (name, wrapper_name).
    pub func_db: HashMap<u32, (Option<String>, Option<String>)>,
    pub label_db: HashMap<u32, String>,
    /// abi_db: address -> (calling_convention, estimated_params).
    pub abi_db: HashMap<u32, (String, i64)>,
    pub seh_prologs: BTreeSet<u32>,
    pub seh_epilog: Option<u32>,
    pub seh_helpers: HashSet<u32>,
    pub setjmp_fn: Option<u32>,
    pub longjmp_fn: Option<u32>,
    pub manual_functions: HashSet<u32>,
    /// call site -> targets measured reaching it, in recorded order.
    pub icall_site_targets: HashMap<u32, Vec<u32>>,
    /// config._SECTIONS, sorted by va.
    pub sections: Vec<Section>,
    /// lifter.xbe_data; None when the lifter has none.
    pub xbe_data: Option<Rc<Vec<u8>>>,
}

#[derive(Deserialize)]
pub struct TitleCtxRow {
    pub func_db: HashMap<u32, (Option<String>, Option<String>)>,
    pub label_db: HashMap<u32, String>,
    pub abi_db: HashMap<u32, (String, i64)>,
    pub seh_prologs: Vec<u32>,
    pub seh_epilog: Option<u32>,
    pub seh_helpers: Vec<u32>,
    pub setjmp: Option<u32>,
    pub longjmp: Option<u32>,
    pub manual_functions: Vec<u32>,
    pub icall_site_targets: HashMap<u32, Vec<u32>>,
    pub sections: Vec<(String, u32, u32, u32, u32, bool)>,
    pub xbe: Option<XbeRef>,
}

impl TitleCtx {
    /// Build from a corpus row; `load` reads an XBE by path (the replay
    /// caches it).
    pub fn from_row(r: TitleCtxRow, load: &mut dyn FnMut(&str) -> Rc<Vec<u8>>) -> Self {
        let xbe_data = r.xbe.and_then(|x| {
            if let Some(p) = x.path {
                Some(load(&p))
            } else {
                x.hex.map(|h| Rc::new(crate::dispatch::hex_bytes(&h)))
            }
        });
        TitleCtx {
            func_db: r.func_db,
            label_db: r.label_db,
            abi_db: r.abi_db,
            seh_prologs: r.seh_prologs.into_iter().collect(),
            seh_epilog: r.seh_epilog,
            seh_helpers: r.seh_helpers.into_iter().collect(),
            setjmp_fn: r.setjmp,
            longjmp_fn: r.longjmp,
            manual_functions: r.manual_functions.into_iter().collect(),
            icall_site_targets: r.icall_site_targets,
            sections: r
                .sections
                .into_iter()
                .map(|(name, va, va_size, raw_addr, raw_size, is_code)| Section {
                    name,
                    va,
                    va_size,
                    raw_addr,
                    raw_size,
                    is_code,
                })
                .collect(),
            xbe_data,
        }
    }

    fn section_of(&self, va: u32) -> Option<&Section> {
        self.sections
            .iter()
            .find(|s| s.va as u64 <= va as u64 && (va as u64) < s.va as u64 + s.va_size as u64)
    }

    /// config.va_to_file_offset.
    pub fn va_to_file_offset(&self, va: u32) -> Option<usize> {
        let s = self.section_of(va)?;
        if va - s.va >= s.raw_size {
            return None;
        }
        Some((va - s.va + s.raw_addr) as usize)
    }

    /// config.is_code_address.
    pub fn is_code_address(&self, va: u32) -> bool {
        self.section_of(va).is_some_and(|s| s.is_code)
    }

    /// config.is_data_address.
    pub fn is_data_address(&self, va: u32) -> bool {
        self.section_of(va).is_some_and(|s| !s.is_code)
    }
}

/// The per-function state FunctionTranslator sets on the lifter.
#[derive(Debug, Clone, Default, Deserialize)]
pub struct FnRow {
    pub func_start: u32,
    pub func_end: u32,
    pub needs_cf: bool,
    pub publishes_ebp: bool,
    pub trace_exit_name: Option<String>,
    pub force_return_value: Option<i64>,
    pub caller_cleanup_sites: Vec<u32>,
    pub imm_code_refs: Vec<u32>,
    pub jump_table_targets: BTreeMap<u32, Vec<u32>>,
    pub flag_publish_sites: Vec<u32>,
    pub flag_live_returns: Vec<u32>,
}
