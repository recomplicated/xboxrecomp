//! tools/disasm/functions.py: function boundary detection. Pass by pass as
//! the Python's FunctionDetector, whose docstrings give each rule's reason.

use super::engine::{AddrSet, Callback, Engine, Insn, Tails};
use super::image::{DATA_SECTION_NAMES, Image, MAX_INSN_LEN, Section};
use super::labels::Labels;
use crate::translator::PySet;
use indexmap::IndexMap;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};

const CONFIDENCE_KNOWN: f64 = 1.0;
const CONFIDENCE_PROLOGUE: f64 = 0.95;
const CONFIDENCE_CALL_TARGET: f64 = 0.90;
const CONFIDENCE_TAIL_JUMP: f64 = 0.88;
const CONFIDENCE_CC_BOUNDARY: f64 = 0.85;
const CONFIDENCE_IMM_REF: f64 = 0.86;

/// The candidate method of a seeded address.
pub const SEED: &str = "seed_vtable_thunk";

/// The Python's Function.
pub struct Function {
    pub start: u32,
    pub end: u32,
    pub name: String,
    pub section: String,
    pub confidence: f64,
    pub method: &'static str,
    pub calls_to: Vec<u32>,
    pub called_by: Vec<u32>,
    pub num_instructions: usize,
    pub has_prologue: bool,
}

/// `sorted((f.start, f.end) ...)`, asked by address.
struct Bodies(Vec<(u32, u32)>);

impl Bodies {
    /// The last body that starts at or before `a`.
    fn before(&self, a: u32) -> Option<(u32, u32)> {
        self.0.partition_point(|b| b.0 <= a).checked_sub(1).map(|i| self.0[i])
    }
    /// ... when it also holds `a`.
    fn holding(&self, a: u32) -> Option<(u32, u32)> {
        self.before(a).filter(|b| a < b.1)
    }
    /// ... and does not start at it.
    fn around(&self, a: u32) -> Option<(u32, u32)> {
        self.holding(a).filter(|b| b.0 < a)
    }
    /// The first start after `a`.
    fn next_start(&self, a: u32) -> Option<u32> {
        self.0.get(self.0.partition_point(|b| b.0 <= a)).map(|b| b.0)
    }
    /// The next start after `a`, at most `end`.
    fn limit(&self, a: u32, end: u32) -> u32 {
        self.next_start(a).map_or(end, |s| s.min(end))
    }
}

/// `_merged_ranges`.
fn merged(mut ranges: Vec<(u32, u32)>) -> Bodies {
    ranges.sort_unstable();
    let mut out: Vec<(u32, u32)> = Vec::new();
    for (lo, hi) in ranges {
        match out.last_mut() {
            Some(last) if lo < last.1 => last.1 = last.1.max(hi),
            _ => out.push((lo, hi)),
        }
    }
    Bodies(out)
}

/// MSVC's alignment fillers: `lea r, [r]` in four sizes, `mov edi, edi`,
/// int3 and nop.
const PADDING: &[&[u8]] = &[
    &[0x8d, 0xa4, 0x24, 0, 0, 0, 0],
    &[0x8d, 0x9b, 0, 0, 0, 0],
    &[0x8d, 0x64, 0x24, 0],
    &[0x8d, 0x49, 0],
    &[0x8b, 0xff],
    &[0xcc],
    &[0x90],
];

/// Frame setups that end an index-table walk early.
const FRAME_STARTS: &[&[u8]] = &[&[0x55, 0x8b, 0xec], &[0x8b, 0xff, 0x55, 0x8b, 0xec]];

fn found(n: usize, what: &str) -> bool {
    if n != 0 {
        println!("  {n} {what}");
    }
    n != 0
}

fn bounds(sections: &[&Section]) -> Vec<(u32, u32)> {
    sections.iter().map(|s| (s.virtual_addr, s.end())).collect()
}

fn within<'s>(sections: &[&'s Section], a: u32) -> Option<&'s Section> {
    sections.iter().copied().find(|s| s.contains(a))
}

pub struct Detector<'i> {
    image: &'i Image,
    pub skip_library_immediates: bool,
    candidates: HashMap<u32, (f64, &'static str)>,
    not_functions: HashSet<u32>,
    pub functions: IndexMap<u32, Function>,
    /// Entries inside other functions or in gaps: address -> end.
    aliases: BTreeMap<u32, u32>,
    callback_code: AddrSet,
}

impl<'i> Detector<'i> {
    pub fn new(eng: &Engine<'i>, not_functions: &HashSet<u32>, skip_library_immediates: bool) -> Self {
        Detector {
            image: eng.image,
            skip_library_immediates,
            candidates: HashMap::new(),
            not_functions: not_functions.clone(),
            functions: IndexMap::new(),
            aliases: BTreeMap::new(),
            callback_code: eng.addr_set(),
        }
    }

    /// `detect_all`. How many functions.
    pub fn detect_all(&mut self, eng: &mut Engine<'i>, labels: &mut Labels, sections: &[&Section]) -> usize {
        self.add_candidate(self.image.entry_point, CONFIDENCE_KNOWN, "entry_point");
        for sec in sections {
            self.pass_prologues(eng, sec);
        }
        for sec in sections {
            self.pass_cc_boundaries(eng, sec);
        }
        self.pass_call_targets(eng, sections);
        self.pass_indirect_call_slots(eng);
        self.build_functions(eng, labels);
        self.close_tail_jump_targets(eng, labels, sections);
        self.pass_data_ptr_targets(eng, sections);
        if self.pass_imm_ref_targets(eng, sections) {
            self.rebuild(eng, labels);
        }
        if self.pass_jump_table_followers(eng, sections) {
            self.rebuild(eng, labels);
        }
        if self.pass_gap_prologues(eng, labels) {
            self.rebuild(eng, labels);
        }
        self.pass_data_ptr_targets(eng, sections);
        self.pass_seed_aliases();
        self.close_tail_jump_targets(eng, labels, sections);
        self.pass_alias_branch_orphans(eng);
        self.build_alias_entries(eng, labels);
        self.build_call_graph(eng);
        self.functions.len()
    }

    /// `_add_candidate`: the highest confidence stays.
    pub fn add_candidate(&mut self, addr: u32, confidence: f64, method: &'static str) {
        if self.not_functions.contains(&addr) {
            return;
        }
        let c = self.candidates.entry(addr).or_insert((confidence, method));
        if confidence > c.0 {
            *c = (confidence, method);
        }
    }

    /// An address that is a candidate, a function or an alias already.
    fn known(&self, a: u32) -> bool {
        self.candidates.contains_key(&a) || self.functions.contains_key(&a) || self.aliases.contains_key(&a)
    }

    fn bodies(&self) -> Bodies {
        let mut v: Vec<(u32, u32)> = self.functions.values().map(|f| (f.start, f.end)).collect();
        v.sort_unstable();
        Bodies(v)
    }

    fn rebuild(&mut self, eng: &Engine, labels: &mut Labels) {
        self.functions.clear();
        self.build_functions(eng, labels);
    }

    /// `_close_tail_jump_targets`.
    fn close_tail_jump_targets(&mut self, eng: &mut Engine<'i>, labels: &mut Labels, sections: &[&Section]) {
        loop {
            self.build_alias_entries(eng, labels);
            let before = self.candidates.len();
            if !self.pass_tail_jump_targets(eng, sections) {
                return;
            }
            self.pass_call_targets(eng, sections);
            println!(
                "  tail-jump pass: +{} standalone, {} aliases",
                self.candidates.len() - before,
                self.aliases.len()
            );
            self.rebuild(eng, labels);
        }
    }

    // ------------------------------------------------ data after a switch

    /// `_skip_padding`.
    fn skip_padding(&self, addr: u32) -> u32 {
        const LIMIT: usize = 16;
        let data = self.image.read(addr, LIMIT + 7).unwrap_or(&[]);
        let mut off = 0;
        while off < LIMIT {
            let pad = PADDING.iter().find(|p| {
                // `mov edi, edi` as padding sits 2 bytes past a dword boundary.
                (***p != [0x8b, 0xff] || (addr as usize + off) % 4 == 2)
                    && data.get(off..).is_some_and(|d| d.starts_with(p))
            });
            let Some(pad) = pad else { break };
            off += pad.len();
        }
        addr + off as u32
    }

    /// `_index_table_end`.
    fn index_table_end(&self, eng: &Engine, addr: u32, arms: u32) -> Option<u32> {
        let data = self.image.read(addr, 1024).unwrap_or(&[]);
        if let Some(length) = eng.index_table_length(addr) {
            let table = data.get(..length as usize).filter(|t| !t.is_empty())?;
            return table.iter().all(|&b| (b as u32) < arms).then_some(addr + length);
        }
        let mut off = 0;
        let mut stopped = false;
        while off < data.len() && (data[off] as u32) < arms {
            if arms > 0x0F
                && off != 0
                && (FRAME_STARTS.iter().any(|f| data[off..].starts_with(f))
                    || self.candidates.contains_key(&(addr + off as u32)))
            {
                stopped = true;
                break;
            }
            off += 1;
        }
        if off == 0 {
            return None;
        }
        let end = addr + off as u32;
        let trusted = arms <= 0x0F
            || stopped
            || self.skip_padding(end) != end
            || end % 4 == 0 && (eng.jump_tables.contains_key(&end) || eng.is_jump_table_ref(end));
        trusted.then_some(end)
    }

    /// `_past_switch_data`.
    fn past_switch_data(&self, eng: &Engine, mut addr: u32, mut arms: u32) -> Option<u32> {
        for _ in 0..16 {
            addr = self.skip_padding(addr);
            if let Some(&end) = eng.jump_tables.get(&addr) {
                arms = (end - addr) / 4;
                addr = end;
                continue;
            }
            if eng.is_jump_table_ref(addr) {
                let sec = self.image.section_at(addr)?;
                arms = 0;
                while arms < 512 && self.image.read_u32(addr + arms * 4).is_some_and(|v| sec.contains(v)) {
                    arms += 1;
                }
                if arms == 0 {
                    return None;
                }
                addr += arms * 4;
                continue;
            }
            let small = || {
                let below = |b: &u8| (*b as u32) < arms;
                arms <= 0x0F && self.image.read(addr, 2).is_some_and(|d| d.iter().all(below))
            };
            if eng.byte_tables.contains_key(&addr) || small() {
                addr = self.index_table_end(eng, addr, arms)?;
                continue;
            }
            return Some(addr);
        }
        None
    }

    /// `_pass_jump_table_followers`.
    fn pass_jump_table_followers(&mut self, eng: &mut Engine<'i>, sections: &[&Section]) -> bool {
        let bodies = self.bodies();
        let arms: HashSet<u32> = eng.jump_tables.keys().flat_map(|&t| eng.table_entries(t)).collect();
        let mut n = 0;
        for (tbl, end) in eng.jump_tables.clone() {
            let Some(addr) = self.past_switch_data(eng, end, (end - tbl) / 4) else { continue };
            if arms.contains(&addr)
                // No function starts with add, or, or a segment push.
                || !self.image.read(addr, 1).is_some_and(|b| b[0] >= 0x0F)
                || self.candidates.contains_key(&addr)
                || self.functions.contains_key(&addr)
                || within(sections, addr).is_none()
                || bodies.holding(addr).is_some()
                || eng.covering(addr).is_some_and(|c| c.address < tbl) && !eng.probes_as_prologue(addr)
                || !eng.probes_as_function_body(addr)
                || !eng.has(addr) && eng.decode_at(addr, false) == 0
            {
                continue;
            }
            self.add_candidate(addr, CONFIDENCE_CC_BOUNDARY, "jump_table_follower");
            n += 1;
        }
        found(n, "function(s) found right after a switch table")
    }

    // ------------------------------------------------ gaps after a ret

    /// `_pass_gap_prologues`.
    fn pass_gap_prologues(&mut self, eng: &Engine<'i>, labels: &mut Labels) -> bool {
        let mut added = self.gap_prologue_sweep(eng, true);
        if added {
            self.rebuild(eng, labels);
        }
        added |= self.gap_prologue_sweep(eng, false);
        if added {
            println!("  functions recovered that follow a ret with no padding");
        }
        added
    }

    /// `_gap_prologue_sweep`.
    fn gap_prologue_sweep(&mut self, eng: &Engine<'i>, past_padding_only: bool) -> bool {
        let bodies = self.bodies();
        let mut ranges = bodies.0.clone();
        ranges.extend(self.gap_alias_bodies(eng, &bodies));
        let covered = merged(ranges);
        let mut added = false;
        for insn in eng.values().filter(|i| i.is_ret()) {
            let mut nxt = insn.end();
            if past_padding_only {
                let padded = self.skip_padding(nxt);
                if padded == nxt || padded % 16 != 0 {
                    continue;
                }
                nxt = padded;
            }
            if self.known(nxt)
                || self.image.code_at(nxt).is_none()
                || covered.holding(nxt).is_some()
                || eng.get(nxt).is_some_and(|f| eng.jump_tables.contains_key(&f.end()))
            {
                continue;
            }
            if eng.probes_as_prologue(nxt)
                || eng.probes_as_constant_stub(nxt)
                || past_padding_only && self.closed_body_in_gap(eng, nxt, &bodies)
            {
                self.add_candidate(nxt, CONFIDENCE_CC_BOUNDARY, "gap_prologue");
                added = true;
            }
        }
        added
    }

    /// `_gap_alias_bodies`: the code each alias in a gap owns.
    fn gap_alias_bodies(&self, eng: &Engine, bodies: &Bodies) -> Vec<(u32, u32)> {
        self.aliases
            .iter()
            .filter(|(a, _)| !self.functions.contains_key(*a) && bodies.holding(**a).is_none())
            .map(|(&a, &end)| {
                let end = bodies.limit(a, end);
                (a, find_function_end(eng, a, Some(end), Some(end)))
            })
            .collect()
    }

    /// `_closed_body_in_gap`.
    fn closed_body_in_gap(&self, eng: &Engine, addr: u32, bodies: &Bodies) -> bool {
        let end = self.image.section_at(addr).unwrap().end();
        self.padded_body(eng, addr, bodies.next_start(addr).unwrap_or(end))
    }

    /// The closed CFG that ret and padding in front make a function.
    fn padded_body(&self, eng: &Engine, addr: u32, upper: u32) -> bool {
        eng.probes_as_callback_body(addr, upper, Callback {
            lower: None,
            tail_targets: &|a| self.candidates.contains_key(&a),
            entry_frame: false,
            indirect_tails: Tails::Any,
            escapes: None,
        })
    }

    /// `_pass_seed_aliases`.
    fn pass_seed_aliases(&mut self) {
        let bodies = self.bodies();
        for (&addr, &(_, method)) in &self.candidates {
            if method == SEED && !self.functions.contains_key(&addr) {
                if let Some((_, end)) = bodies.around(addr) {
                    self.aliases.entry(addr).or_insert(end);
                }
            }
        }
    }

    // ------------------------------------------------ strong evidence

    /// `_pass_prologues`: push ebp; mov ebp, esp in either encoding.
    fn pass_prologues(&mut self, eng: &Engine, sec: &Section) {
        let mut i = 0;
        while i + 2 < sec.data.len() {
            let method = match sec.data[i..i + 3] {
                [0x55, 0x8B, 0xEC] => "prologue",
                [0x55, 0x89, 0xE5] => "prologue_alt",
                _ => {
                    i += 1;
                    continue;
                }
            };
            let addr = sec.virtual_addr + i as u32;
            if eng.has(addr) {
                self.add_candidate(addr, CONFIDENCE_PROLOGUE, method);
            }
            i += 3;
        }
    }

    /// `_pass_cc_boundaries`.
    fn pass_cc_boundaries(&mut self, eng: &Engine, sec: &Section) {
        let data = &sec.data;
        let mut i = 0;
        while i < data.len() {
            if data[i] != 0xCC {
                i += 1;
                continue;
            }
            let run = sec.virtual_addr + i as u32;
            i += data[i..].iter().take_while(|&&b| b == 0xCC).count();
            if i == data.len() {
                break;
            }
            let after_exit = (1..8)
                .filter_map(|back| eng.get(run.checked_sub(back)?))
                .any(|p| p.end() == run && (p.is_ret() || p.is_jump()));
            let next = sec.virtual_addr + i as u32;
            if after_exit
                && eng.has(next)
                && (eng.probes_as_prologue(next)
                    || self.padded_body(eng, next, sec.virtual_addr + data.len() as u32))
            {
                self.add_candidate(next, CONFIDENCE_CC_BOUNDARY, "cc_boundary");
            }
        }
    }

    /// `_pass_call_targets`.
    fn pass_call_targets(&mut self, eng: &mut Engine<'i>, sections: &[&Section]) {
        let (mut realigned, mut unaligned) = (0, 0);
        let mut unswept: BTreeMap<&str, Vec<u32>> = BTreeMap::new();
        for target in eng.call_targets().to_vec() {
            let Some(sec) = self.image.code_at(target) else { continue };
            let name = sec.name.as_str();
            if sec.raw_size > 0
                && !sections.iter().any(|s| s.name == name)
                && !DATA_SECTION_NAMES.contains(&name)
            {
                unswept.entry(name).or_default().push(target);
            }
            if !eng.has(target) {
                if !eng.probes_as_function_body(target) {
                    unaligned += 1;
                    continue;
                }
                if eng.decode_at(target, false) == 0 {
                    continue;
                }
                realigned += 1;
            }
            self.add_candidate(target, CONFIDENCE_CALL_TARGET, "call_target");
        }
        if realigned != 0 || unaligned != 0 {
            println!(
                "  Realigned {realigned} call targets the sweep stepped over \
                 ({unaligned} rejected: bytes do not decode as a function)"
            );
        }
        for (name, targets) in unswept {
            println!(
                "  Warning: {} call target(s) into unswept code section {name} (e.g. 0x{:08X}); their callees \
                 will be stubs. Add it with --extra-sections {name}.",
                targets.len(),
                targets.iter().min().unwrap()
            );
        }
    }

    /// `_pass_indirect_call_slots`.
    fn pass_indirect_call_slots(&mut self, eng: &mut Engine<'i>) {
        let slots: HashSet<u32> = eng.values().filter(|i| i.is_call()).filter_map(|i| i.memory_ref).collect();
        let mut n = 0;
        for insn in eng.snapshot() {
            let (Some(slot), Some(target)) = (insn.memory_ref, insn.imm_ref) else { continue };
            if !slots.contains(&slot)
                || self.image.code_at(target).is_none()
                || !eng.has(target)
                    && !(eng.probes_as_function_body(target) && eng.decode_at(target, false) != 0)
            {
                continue;
            }
            self.add_candidate(target, CONFIDENCE_CALL_TARGET, "indirect_call_slot");
            n += 1;
        }
        found(n, "function address(es) installed into indirect-call slots");
    }

    // ------------------------------------------------ weak evidence

    /// `_is_byte_table`.
    fn is_byte_table(&self, eng: &Engine, addr: u32) -> bool {
        eng.byte_tables.contains_key(&addr) || self.image.read(addr, 1).is_some_and(|b| b[0] < 0x0F)
    }

    /// `_probes_as_escaping_body`.
    fn probes_as_escaping_body(
        &self, eng: &Engine, target: u32, bodies: &Bodies, sections: &[&Section], tails: &AddrSet,
    ) -> bool {
        let mut depth = 8;
        let mut proven: HashSet<u32> = HashSet::new();
        let mut pending = vec![target];
        while let Some(entry) = pending.pop() {
            if proven.contains(&entry) || tails.has(entry) {
                continue;
            }
            if depth == 0 {
                return false;
            }
            depth -= 1;
            let Some(sec) = within(sections, entry) else { return false };
            if !eng.has(entry) || self.is_byte_table(eng, entry) || bodies.around(entry).is_some() {
                return false;
            }
            let mut escapes = PySet::new();
            if !eng.probes_as_callback_body(entry, bodies.limit(entry, sec.end()), Callback {
                lower: Some(bodies.before(entry).map_or(sec.virtual_addr, |b| b.1)),
                tail_targets: &|a| tails.has(a) || proven.contains(&a),
                entry_frame: false,
                indirect_tails: Tails::Mem,
                escapes: Some(&mut escapes),
            }) {
                return false;
            }
            proven.insert(entry);
            // `escapes - proven`: a new set, filled in the old one's order.
            let mut left = PySet::new();
            escapes.to_vec().into_iter().filter(|a| !proven.contains(a)).for_each(|a| left.add(a));
            pending.extend(left.to_vec());
        }
        proven.contains(&target)
    }

    /// `_probes_as_tail_body`.
    fn probes_as_tail_body(
        &self, eng: &Engine, target: u32, bodies: &Bodies, sections: &[&Section], entry_frame: bool,
    ) -> bool {
        let mut added: HashSet<u32> = HashSet::new();
        let mut pending = vec![target];
        let mut visiting: HashSet<u32> = HashSet::new();
        while let Some(&entry) = pending.last() {
            let proven =
                |a: u32| added.contains(&a) || self.functions.contains_key(&a) || self.aliases.contains_key(&a);
            if proven(entry) {
                pending.pop();
                continue;
            }
            let Some(sec) = within(sections, entry) else { return false };
            let upper = bodies.limit(entry, sec.end());
            if eng.probes_as_callback_body(entry, upper, Callback {
                lower: None,
                tail_targets: &proven,
                entry_frame: entry_frame && entry == target,
                indirect_tails: Tails::No,
                escapes: None,
            }) {
                added.insert(entry);
                pending.pop();
                continue;
            }
            if !visiting.insert(entry) {
                return false;
            }
            match eng.block_tail_jump(entry, upper - entry) {
                Some(tail) if !visiting.contains(&tail) && !proven(tail) => pending.push(tail),
                _ => return false,
            }
        }
        added.contains(&target) || self.functions.contains_key(&target) || self.aliases.contains_key(&target)
    }

    /// `_tail_calls_known_function`.
    fn tail_calls_known_function(&self, eng: &Engine, addr: u32) -> bool {
        eng.probe_tail_call(addr).is_some_and(|t| t != addr && self.functions.contains_key(&t))
    }

    /// `_pass_imm_ref_targets`.
    fn pass_imm_ref_targets(&mut self, eng: &mut Engine<'i>, sections: &[&Section]) -> bool {
        let bodies = self.bodies();
        let mut claimed = self.callback_code.clone();
        for (&entry, &end) in &self.aliases {
            claimed.extend(eng.descend(&[entry], &[(entry, end)]));
        }
        let mut targets = BTreeSet::new();
        for insn in eng.values() {
            let Some(t) = insn.imm_ref else { continue };
            if self.functions.contains_key(&t)
                || claimed.has(t)
                || self.aliases.contains_key(&t)
                || bodies.holding(t).is_some()
            {
                continue;
            }
            let Some(sec) = within(sections, t) else { continue };
            if self.skip_library_immediates
                && sec.name == ".text"
                && within(sections, insn.address).is_none_or(|s| s.name != ".text")
            {
                continue;
            }
            targets.insert(t);
        }
        let mut n = 0;
        for target in targets {
            if claimed.has(target)
                || eng.covering(target).is_some()
                    && !(eng.probes_as_prologue(target)
                        || eng.probes_as_constant_stub(target)
                        || eng.probes_as_vcall_thunk(target))
            {
                continue;
            }
            let upper = bodies.limit(target, self.image.section_at(target).unwrap().end());
            let closed = eng.probes_as_callback_body(target, upper, Callback {
                lower: None,
                tail_targets: &|_| false,
                entry_frame: false,
                indirect_tails: Tails::No,
                escapes: None,
            });
            if !(closed
                || eng.probes_as_vcall_thunk(target)
                || eng.get(target).is_some_and(|i| i.is_jump())
                    && self.probes_as_tail_body(eng, target, &bodies, sections, false)
                || self.tail_calls_known_function(eng, target))
                || !eng.has(target) && eng.decode_at(target, false) == 0
            {
                continue;
            }
            self.add_candidate(target, CONFIDENCE_IMM_REF, "imm_ref_target");
            // Every byte: a later immediate must not split this body.
            for a in eng.descend(&[target], &[(target, upper)]) {
                claimed.extend(a..eng.get(a).unwrap().end());
            }
            n += 1;
        }
        found(n, "function address(es) taken as an immediate")
    }

    /// `_pass_tail_jump_targets`.
    fn pass_tail_jump_targets(&mut self, eng: &mut Engine<'i>, sections: &[&Section]) -> bool {
        let bodies = self.bodies();
        let mut entries: Vec<u32> = self.functions.keys().copied().collect();
        entries.extend(eng.jump_tables.keys().flat_map(|&t| eng.table_entries(t)));
        let mut reachable = eng.addr_set();
        reachable.extend(eng.descend(&entries, &bounds(sections)));
        let mut added = false;
        for insn in eng.snapshot() {
            if !insn.is_jump() || !reachable.has(insn.address) {
                continue;
            }
            let Some(target) = insn.jump_target else { continue };
            if self.candidates.contains_key(&target) || self.aliases.contains_key(&target) {
                continue;
            }
            let Some(own) = bodies.holding(insn.address) else { continue };
            if own.0 <= target && target < own.1 || self.image.code_at(target).is_none() {
                continue;
            }
            if let Some((_, end)) = bodies.around(target) {
                if eng.has(target) {
                    self.aliases.insert(target, end);
                    added = true;
                }
                continue;
            }
            if !eng.has(target) && !(eng.probes_as_function_body(target) && eng.decode_at(target, true) != 0) {
                continue;
            }
            self.add_candidate(target, CONFIDENCE_TAIL_JUMP, "tail_jump_target");
            // A not_function address is never added.
            added |= self.candidates.contains_key(&target);
        }
        self.pass_cond_branch_orphans(eng, &bodies, &reachable) || added
    }

    /// `_pass_data_ptr_targets`.
    fn pass_data_ptr_targets(&mut self, eng: &Engine<'i>, sections: &[&Section]) -> bool {
        let bodies = self.bodies();
        let in_table = |a: u32| eng.jump_tables.range(..=a).next_back().is_some_and(|(_, &end)| a < end);
        let mut targets = BTreeSet::new();
        for sec in &self.image.sections {
            let code = sections.iter().any(|s| s.name == sec.name);
            for (n, word) in sec.data.chunks_exact(4).enumerate() {
                let value = u32::from_le_bytes(word.try_into().unwrap());
                if within(sections, value).is_none() {
                    continue;
                }
                let va = sec.virtual_addr + n as u32 * 4;
                if code && (bodies.holding(va).is_some() || bodies.holding(va + 3).is_some() || in_table(va)) {
                    continue;
                }
                targets.insert(value);
            }
        }
        let mut tails = eng.addr_set();
        for &start in self.functions.keys().filter(|&&s| self.image.section_at(s).is_some()) {
            tails.insert(start);
        }
        for (&entry, &end) in &self.aliases {
            tails.extend(eng.descend(&[entry], &[(entry, end)]));
        }
        let mut n = 0;
        for target in targets {
            if self.functions.contains_key(&target) || self.aliases.contains_key(&target) {
                continue;
            }
            if (self.callback_code.has(target) || bodies.holding(target).is_some())
                && !self.probes_as_tail_body(eng, target, &bodies, sections, true)
            {
                continue;
            }
            let Some(first) = eng.get(target) else { continue };
            let end = if let Some((_, end)) = bodies.around(target) {
                end
            } else {
                if matches!(eng.mnemonic(first), "int3" | "nop") || self.is_byte_table(eng, target) {
                    continue;
                }
                let sec = self.image.section_at(target).unwrap();
                // Of equal names, the last section's end.
                let end = sections.iter().rev().find(|s| s.name == sec.name).map_or(target + 4, |s| s.end());
                let end = bodies.limit(target, end);
                let closed = eng.probes_as_callback_body(target, end, Callback {
                    lower: Some(bodies.before(target).map_or(sec.virtual_addr, |b| b.1)),
                    tail_targets: &|a| tails.has(a),
                    entry_frame: false,
                    indirect_tails: Tails::No,
                    escapes: None,
                });
                if !(closed
                    || eng.probes_as_vcall_thunk(target)
                    || self.probes_as_escaping_body(eng, target, &bodies, sections, &tails)
                    || self.probes_as_tail_body(eng, target, &bodies, sections, false))
                {
                    continue;
                }
                end
            };
            if end <= target {
                continue;
            }
            self.aliases.insert(target, end);
            for a in eng.descend(&[target], &[(target, end)]) {
                tails.insert(a);
                self.callback_code.extend(a..eng.get(a).unwrap().end());
            }
            n += 1;
        }
        found(n, "function address(es) found in data tables")
    }

    /// `_pass_cond_branch_orphans`.
    fn pass_cond_branch_orphans(&mut self, eng: &Engine, bodies: &Bodies, reachable: &AddrSet) -> bool {
        let mut added = false;
        for insn in eng.values().filter(|i| i.is_cond_jump() && reachable.has(i.address)) {
            let Some(target) = insn.jump_target.filter(|&t| !self.known(t)) else { continue };
            let Some(own) = bodies.holding(insn.address) else { continue };
            if own.0 <= target && target < own.1 {
                continue;
            }
            if let Some((_, end)) = bodies.holding(target) {
                if eng.has(target) {
                    self.aliases.insert(target, end);
                    added = true;
                }
                continue;
            }
            let Some(sec) = self.image.code_at(target) else { continue };
            let tail = eng.block_tail_jump(target, 256);
            if !(tail.is_some()
                || eng.probes_as_returning_body(target, 256)
                || eng.probes_as_vcall_thunk(target))
            {
                continue;
            }
            self.aliases.insert(target, bodies.next_start(target).unwrap_or(sec.end()));
            added = true;
            // The jump's own destination must be addressable too.
            if let Some(tail) = tail.filter(|&t| !self.known(t)) {
                if let Some((_, end)) = bodies.around(tail) {
                    self.aliases.insert(tail, end);
                }
            }
        }
        if added {
            println!("  conditional-branch orphans recovered as alias entries");
        }
        added
    }

    /// `_pass_alias_branch_orphans`.
    fn pass_alias_branch_orphans(&mut self, eng: &Engine) {
        let mut added_any = false;
        loop {
            let bodies = self.bodies();
            let mut starts: BTreeSet<u32> = bodies.0.iter().map(|b| b.0).collect();
            starts.extend(self.aliases.keys());
            let mut added = false;
            for (alias, end) in self.aliases.clone() {
                if self.functions.contains_key(&alias) {
                    continue;
                }
                for insn in eng.range(alias, end).filter(|i| i.is_branch()) {
                    let Some(target) = insn.jump_target else { continue };
                    if alias <= target && target < end || self.known(target) || bodies.holding(target).is_some() {
                        continue;
                    }
                    let Some(sec) = self.image.code_at(target) else { continue };
                    if !(eng.probes_as_returning_body(target, 256) || eng.block_tail_jump(target, 256).is_some()) {
                        continue;
                    }
                    let stop = starts.range(target + 1..).next().copied().unwrap_or(sec.end());
                    self.aliases.insert(target, stop);
                    added = true;
                }
            }
            if !added {
                break;
            }
            added_any = true;
        }
        if added_any {
            println!("  blocks recovered that alias bodies branch to");
        }
    }

    // ------------------------------------------------ building

    /// `_build_alias_entries`.
    fn build_alias_entries(&mut self, eng: &Engine, labels: &mut Labels) {
        let bodies = self.bodies();
        let mut starts: BTreeSet<u32> = bodies.0.iter().map(|b| b.0).collect();
        starts.extend(self.aliases.keys());
        for (&addr, &end) in &self.aliases {
            if self.functions.contains_key(&addr) {
                continue;
            }
            let mut end = end;
            let sec = self.image.section_at(addr);
            if let Some(sec) = sec.filter(|_| bodies.holding(addr).is_none()) {
                let backed_end = sec.virtual_addr + sec.virtual_size.min(sec.raw_size);
                end = end.min(sec.virtual_addr + sec.data.len() as u32);
                let body_end = find_function_end(eng, addr, Some(end), Some(end));
                if let Some(&next) = starts.range(body_end.max(addr + 1)..).next() {
                    end = end.min(next);
                }
                if end > backed_end {
                    // The zero fill counts only as far as the instruction it finishes.
                    let lo = addr.max(backed_end - (MAX_INSN_LEN - 1));
                    let finished = eng.range(lo, backed_end).map(|i| i.end()).fold(backed_end, u32::max);
                    end = end.min(finished);
                }
            }
            let count = eng.range(addr, end).count();
            if count == 0 {
                continue;
            }
            let section = sec.map_or("", |s| s.name.as_str());
            let f = Function {
                start: addr,
                end,
                name: labels.function_name(addr, section, CONFIDENCE_TAIL_JUMP),
                section: section.to_string(),
                confidence: CONFIDENCE_TAIL_JUMP,
                method: "tail_jump_alias",
                calls_to: Vec::new(),
                called_by: Vec::new(),
                num_instructions: count,
                has_prologue: false,
            };
            self.functions.insert(addr, f);
        }
    }

    /// `_build_functions`.
    fn build_functions(&mut self, eng: &Engine, labels: &mut Labels) {
        let mut starts: Vec<u32> = self.candidates.keys().copied().collect();
        starts.sort_unstable();
        for (n, &start) in starts.iter().enumerate() {
            let (confidence, method) = self.candidates[&start];
            let sec = self.image.section_at(start);
            let end = find_function_end(eng, start, starts.get(n + 1).copied(), sec.map(|s| s.end()));
            let count = eng.range(start, end).count();
            if count == 0 {
                continue;
            }
            let section = sec.map_or("", |s| s.name.as_str());
            let push_ebp = |i: &Insn| eng.mnemonic(i) == "push" && eng.op_str(i) == "ebp";
            let f = Function {
                start,
                end,
                name: labels.function_name(start, section, confidence),
                section: section.to_string(),
                confidence,
                method,
                calls_to: Vec::new(),
                called_by: Vec::new(),
                num_instructions: count,
                has_prologue: eng.get(start).is_some_and(push_ebp),
            };
            self.functions.insert(start, f);
        }
    }

    /// `_build_call_graph`.
    fn build_call_graph(&mut self, eng: &Engine) {
        let mut callers: HashMap<u32, Vec<u32>> = HashMap::new();
        for f in self.functions.values_mut() {
            let callees: BTreeSet<u32> = eng.range(f.start, f.end).filter_map(|i| i.call_target).collect();
            for &c in &callees {
                callers.entry(c).or_default().push(f.start);
            }
            f.calls_to = callees.into_iter().collect();
        }
        for (callee, mut from) in callers {
            if let Some(f) = self.functions.get_mut(&callee) {
                from.sort_unstable();
                f.called_by = from;
            }
        }
    }

    /// `get_function_at(addr) is None`.
    pub fn unclaimed(&self, addr: u32) -> bool {
        !self.functions.values().any(|f| f.start <= addr && addr < f.end)
    }

    /// `get_functions_in_section`.
    pub fn in_section(&self, name: &str) -> Vec<&Function> {
        let mut v: Vec<&Function> = self.functions.values().filter(|f| f.section == name).collect();
        v.sort_by_key(|f| f.start);
        v
    }

    /// summary()'s by_detection_method and by_section, in dict order.
    pub fn counts(&self) -> (IndexMap<&str, i64>, IndexMap<&str, i64>) {
        let (mut by_method, mut by_section) = (IndexMap::new(), IndexMap::new());
        for f in self.functions.values() {
            *by_method.entry(f.method).or_insert(0) += 1;
            *by_section.entry(f.section.as_str()).or_insert(0) += 1;
        }
        (by_method, by_section)
    }

    pub fn with_prologue(&self) -> usize {
        self.functions.values().filter(|f| f.has_prologue).count()
    }
}

/// `_find_function_end`: walk forward from `start` past every internal
/// branch target and embedded table.
fn find_function_end(eng: &Engine, start: u32, next_func: Option<u32>, sec_end: Option<u32>) -> u32 {
    let mut upper = sec_end.unwrap_or(start.saturating_add(0x100000));
    if let Some(n) = next_func.filter(|&n| n != 0) {
        upper = upper.min(n);
    }
    let table_end = |a: u32| eng.jump_tables.get(&a).copied().filter(|&e| e <= upper);
    let (mut max_addr, mut max_target, mut addr) = (start, start, start);
    while addr < upper {
        if let Some(end) = table_end(addr) {
            max_addr = max_addr.max(end);
            addr = end;
            continue;
        }
        let Some(insn) = eng.get(addr) else { break };
        max_addr = max_addr.max(insn.end());
        let inside = |t: &u32| start <= *t && *t < upper;
        if let Some(t) = insn.jump_target.filter(inside) {
            max_target = max_target.max(t);
        }
        if let Some(table) = insn.jump_table {
            max_target = eng.table_entries(table).into_iter().filter(inside).fold(max_target, u32::max);
        }
        if insn.is_jump() {
            // _table_after: MSVC may align the table first.
            if let Some(end) = (insn.end()..insn.end() + 16).find_map(table_end) {
                max_addr = max_addr.max(end);
                addr = end;
                continue;
            }
        }
        if (insn.is_ret() || insn.is_jump()) && insn.end() > max_target {
            break;
        }
        addr = insn.end();
    }
    max_addr
}
