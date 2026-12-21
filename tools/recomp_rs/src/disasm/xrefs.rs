//! tools/disasm/xrefs.py: the references between code and data.

use super::engine::Engine;
use indexmap::IndexMap;
use std::collections::HashMap;

pub const CALL: &str = "call";
pub const KERNEL_CALL: &str = "kernel_call";

pub struct XRef<'i> {
    pub from: u32,
    pub to: u32,
    pub kind: &'static str,
    pub kernel_name: Option<&'i str>,
}

/// XRefTracker: the references in the order the Python adds them, one
/// instruction after another.
pub struct XRefs<'i> {
    pub all: Vec<XRef<'i>>,
    to: HashMap<u32, Vec<u32>>,
}

impl<'i> XRefs<'i> {
    /// `build_xrefs`.
    pub fn build(eng: &Engine<'i>) -> Self {
        let image = eng.image;
        let mut all = Vec::new();
        for i in eng.values() {
            let mut add = |to: u32, kind: &'static str, kernel_name| {
                all.push(XRef { from: i.address, to, kind, kernel_name });
            };
            if let Some(t) = i.call_target {
                add(t, CALL, None);
            }
            if let Some(m) = i.memory_ref {
                match image.kernel_import(m) {
                    Some(name) if i.is_call() || i.is_branch() => add(m, KERNEL_CALL, Some(name)),
                    None if i.is_call() => add(m, CALL, None),
                    _ if i.is_branch() => {}
                    _ => add(m, "data_read", None),
                }
            }
            if let Some(t) = i.jump_target {
                add(t, if i.is_jump() { "jump" } else { "cond_jump" }, None);
            }
            if let Some(t) = i.imm_ref {
                add(t, "data_imm", None);
            }
        }
        let mut to: HashMap<u32, Vec<u32>> = HashMap::new();
        for (n, x) in all.iter().enumerate() {
            to.entry(x.to).or_default().push(n as u32);
        }
        XRefs { all, to }
    }

    /// `get_refs_to`.
    pub fn to(&self, a: u32) -> impl ExactSizeIterator<Item = &XRef<'i>> {
        self.to.get(&a).map_or(&[][..], |v| v).iter().map(|&n| &self.all[n as usize])
    }

    /// `count_by_type`, in dict order.
    pub fn counts(&self) -> IndexMap<&'static str, i64> {
        let mut counts = IndexMap::new();
        for x in &self.all {
            *counts.entry(x.kind).or_insert(0) += 1;
        }
        counts
    }

    /// `all_kernel_calls`' names with their number of calls, in dict order.
    pub fn kernel_calls(&self) -> IndexMap<u32, (&'i str, usize)> {
        let mut calls = IndexMap::new();
        for x in self.all.iter() {
            if let Some(name) = x.kernel_name {
                calls.entry(x.to).or_insert((name, 0)).1 += 1;
            }
        }
        calls
    }
}
