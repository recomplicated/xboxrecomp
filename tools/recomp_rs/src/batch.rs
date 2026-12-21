//! tools/recomp/translator.py's `BatchTranslator.__init__` and the loaders it
//! uses (`xbe_title`, `load_label_db`, `load_coalescences`), `__main__.py`'s
//! input helpers (`find_data_files`, `_load_addrs`, `_parse_force_returns`,
//! `_load_manual_protection`), and lifter.py's `detect_seh_helpers` /
//! `detect_setjmp_helpers`. The result is a `FunctionTranslator` in the state
//! the Python leaves at the end of `__init__`.

use crate::ctx::Section;
use crate::insn::{Insn, OpType, Operand};
use crate::manual_scan;
use crate::translator::{
    AbiInfo, ClsInfo, ConfigRow, FuncInfo, FunctionTranslator, LifterRow, MapVec, StateRow,
};
use crate::xbeconfig::Config;
use serde_json::{json, Map, Value};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::rc::Rc;

/// `int(s, base)` (base 0 = a literal's own base); None where Python raises.
pub fn py_int_base(s: &str, base: u32) -> Option<i64> {
    let t = s.trim_matches(|c: char| c.is_whitespace() || ('\x1c'..='\x1f').contains(&c));
    let (neg, rest) = match t.chars().next()? {
        '-' => (true, &t[1..]),
        '+' => (false, &t[1..]),
        _ => (false, t),
    };
    let lower = rest.to_ascii_lowercase();
    let (radix, mut digits) = match (base, lower.get(0..2)) {
        (16 | 0, Some("0x")) => (16, lower[2..].to_string()),
        (8 | 0, Some("0o")) => (8, lower[2..].to_string()),
        (2 | 0, Some("0b")) => (2, lower[2..].to_string()),
        (0, _) => (10, lower.clone()),
        (b, _) => (b, lower.clone()),
    };
    let prefixed = lower.len() != digits.len();
    if prefixed && digits.starts_with('_') {
        digits.remove(0);
    }
    if digits.is_empty() || digits.starts_with('_') || digits.ends_with('_') || digits.contains("__") {
        return None;
    }
    let clean: String = digits.chars().filter(|&c| c != '_').collect();
    if !clean.chars().all(|c| c.is_digit(radix)) {
        return None;
    }
    if base == 0 && radix == 10 && clean.len() > 1 && clean.starts_with('0') && !clean.chars().all(|c| c == '0') {
        return None;
    }
    let v = i128::from_str_radix(&clean, radix).ok()?;
    let v = if neg { -v } else { v };
    i64::try_from(v).ok()
}

fn read_json(path: &str) -> Result<Value, String> {
    let f = std::fs::File::open(path).map_err(|e| format!("{path}: {e}"))?;
    serde_json::from_reader(std::io::BufReader::new(f)).map_err(|e| format!("{path}: {e}"))
}

/// `find_data_files`' result: paths, None where the file is missing.
#[derive(Debug, Default, Clone)]
pub struct DataFiles {
    pub functions: Option<String>,
    pub labels: Option<String>,
    pub identified: Option<String>,
    pub abi: Option<String>,
    pub summary: Option<String>,
}

/// `find_data_files`. `base` is the toolkit root (the default directories live under it).
pub fn find_data_files(
    base: &str,
    disasm_dir: Option<&str>,
    func_id_dir: Option<&str>,
    abi_dir: Option<&str>,
    overrides: &DataFiles,
) -> DataFiles {
    let d = |dir: Option<&str>, default: &str| dir.map(String::from).unwrap_or_else(|| format!("{base}/{default}"));
    let disasm_dir = d(disasm_dir, "disasm/output");
    let func_id_dir = d(func_id_dir, "func_id/output");
    let abi_dir = d(abi_dir, "abi_analysis/output");
    let mut paths = [
        ("functions", format!("{disasm_dir}/functions.json"), overrides.functions.clone()),
        ("labels", format!("{disasm_dir}/labels.json"), overrides.labels.clone()),
        ("identified", format!("{func_id_dir}/identified_functions.json"), overrides.identified.clone()),
        ("abi", format!("{abi_dir}/abi_functions.json"), overrides.abi.clone()),
        ("summary", format!("{disasm_dir}/summary.json"), None),
    ]
    .map(|(k, p, o)| {
        let path = o.filter(|s| !s.is_empty()).unwrap_or(p);
        if !std::path::Path::new(&path).exists() {
            if k != "summary" {
                eprintln!("WARNING: {k} not found at {path}");
            }
            return (k, None);
        }
        (k, Some(path))
    })
    .into_iter();
    let mut out = DataFiles::default();
    for (k, p) in paths.by_ref() {
        match k {
            "functions" => out.functions = p,
            "labels" => out.labels = p,
            "identified" => out.identified = p,
            "abi" => out.abi = p,
            _ => out.summary = p,
        }
    }
    out
}

/// `_parse_force_returns`: ADDR=VALUE pairs.
pub fn parse_force_returns(items: &[String]) -> Result<HashMap<u32, i64>, String> {
    let mut out = HashMap::new();
    for item in items {
        let Some((addr, value)) = item.split_once('=') else {
            return Err(format!("--force-return wants ADDR=VALUE, got {item:?}"));
        };
        let a = py_int_base(addr, 0).ok_or_else(|| format!("bad address {addr:?}"))?;
        let v = py_int_base(value, 0).ok_or_else(|| format!("bad value {value:?}"))?;
        out.insert(a as u32, v & 0xFFFF_FFFF);
    }
    Ok(out)
}

/// `_load_addrs`: a JSON address list (or {addr: name} map) as a set.
pub fn load_addrs(path: Option<&str>) -> Result<BTreeSet<u32>, String> {
    let Some(path) = path.filter(|p| !p.is_empty()) else { return Ok(BTreeSet::new()) };
    let entries = read_json(path)?;
    let list: Vec<Value> = match entries {
        Value::Object(m) => m.keys().map(|k| Value::String(k.clone())).collect(),
        Value::Array(a) => a,
        other => return Err(format!("{path}: unexpected {other:?}")),
    };
    let mut out = BTreeSet::new();
    for e in list {
        let e = match e {
            Value::Object(m) => {
                let s = m.get("start").filter(|v| truthy(v)).or_else(|| m.get("address")).cloned().unwrap_or(Value::Null);
                s
            }
            other => other,
        };
        match e {
            Value::String(s) => {
                out.insert(py_int_base(&s, 16).ok_or_else(|| format!("{path}: bad address {s:?}"))? as u32);
            }
            Value::Number(n) => {
                out.insert(n.as_i64().ok_or_else(|| format!("{path}: bad address"))? as u32);
            }
            other => return Err(format!("{path}: bad address {other:?}")),
        }
    }
    Ok(out)
}

fn truthy(v: &Value) -> bool {
    match v {
        Value::Null => false,
        Value::Bool(b) => *b,
        Value::Number(n) => n.as_f64() != Some(0.0),
        Value::String(s) => !s.is_empty(),
        Value::Array(a) => !a.is_empty(),
        Value::Object(o) => !o.is_empty(),
    }
}

/// `_load_manual_protection`: the manual entry points, and the scan's
/// (skip, wrap, referenced) when a manual file is given.
#[allow(clippy::type_complexity)]
pub fn load_manual_protection(
    manual_functions: Option<&str>,
    exclude_manual: Option<&str>,
) -> Result<(BTreeSet<u32>, Option<(BTreeSet<u32>, BTreeSet<u32>, BTreeSet<u32>)>), String> {
    let mut protected = load_addrs(manual_functions)?;
    let mut scan_result = None;
    if let Some(path) = exclude_manual.filter(|p| !p.is_empty()) {
        let r = manual_scan::scan(path);
        protected.extend(&r.0);
        protected.extend(&r.1);
        protected.extend(&r.2);
        protected.extend(manual_scan::entry_hooks(path));
        scan_result = Some(r);
    }
    Ok((protected, scan_result))
}

/// `xbe_title`: the title from the certificate, else the file's basename.
pub fn xbe_title(xbe_data: &[u8], xbe_path: &str) -> String {
    let try_cert = || -> Option<String> {
        let base = u32::from_le_bytes(xbe_data.get(0x104..0x108)?.try_into().ok()?) as i64;
        let cert_va = u32::from_le_bytes(xbe_data.get(0x118..0x11C)?.try_into().ok()?) as i64;
        let off = cert_va - base + 0x0C;
        if off < 0 {
            return None;
        }
        let off = off as usize;
        let bytes = xbe_data.get(off..(off + 80).min(xbe_data.len()))?;
        if bytes.len() % 2 != 0 {
            return None;
        }
        let units: Vec<u16> = bytes.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
        let s = String::from_utf16(&units).ok()?;
        let name = s.split('\0').next().unwrap_or("");
        let name = name.trim_matches(|c: char| c.is_whitespace() || ('\x1c'..='\x1f').contains(&c));
        (!name.is_empty()).then(|| name.to_string())
    };
    if let Some(n) = try_cert() {
        return n;
    }
    let base = xbe_path.rsplit(['/', '\\']).next().unwrap_or(xbe_path);
    match base.rfind('.') {
        Some(i) if i > 0 && base[..i].chars().any(|c| c != '.') => base[..i].to_string(),
        _ => base.to_string(),
    }
}

/// `load_label_db`: addr -> name from labels.json, string references left out.
pub fn load_label_db(path: Option<&str>) -> Result<HashMap<u32, String>, String> {
    let mut db = HashMap::new();
    if let Some(p) = path.filter(|p| std::path::Path::new(p).exists()) {
        let labels = read_json(p)?;
        for lbl in labels.as_array().ok_or("labels: not a list")? {
            if lbl.get("type").and_then(Value::as_str) == Some("string_ref") {
                continue;
            }
            let a = py_int_base(lbl["address"].as_str().ok_or("label: no address")?, 16).ok_or("label: bad address")?;
            db.insert(a as u32, lbl["name"].as_str().ok_or("label: no name")?.to_string());
        }
    }
    Ok(db)
}

/// One `load_coalescences` entry.
#[derive(Debug, Clone)]
pub struct Coalescence {
    pub start: u32,
    pub end: u32,
    pub coalesce_starts: Vec<u32>,
}

/// `load_coalescences`: explicit, title-local owner bounds.
pub fn load_coalescences(path: &str) -> Result<Vec<Coalescence>, String> {
    let entries = read_json(path)?;
    let address = |v: &Value| -> Result<u32, String> {
        let s = v
            .as_str()
            .filter(|s| s.starts_with("0x"))
            .ok_or_else(|| format!("{path}: expected a hexadecimal address string"))?;
        let n = py_int_base(s, 16).ok_or_else(|| format!("{path}: bad hexadecimal address"))?;
        u32::try_from(n).map_err(|_| format!("{path}: address is outside the 32-bit range"))
    };
    let list = entries.as_array().ok_or_else(|| format!("{path}: expected an array of coalescence entries"))?;
    let mut parsed = Vec::new();
    for entry in list {
        let bad = || format!("{path}: expected start, end and coalesce_starts");
        let obj = entry.as_object().ok_or_else(bad)?;
        let keys: BTreeSet<&str> = obj.keys().map(String::as_str).collect();
        if keys != BTreeSet::from(["start", "end", "coalesce_starts"]) {
            return Err(bad());
        }
        let cs = obj["coalesce_starts"].as_array().ok_or_else(bad)?;
        parsed.push(Coalescence {
            start: address(&obj["start"])?,
            end: address(&obj["end"])?,
            coalesce_starts: cs.iter().map(&address).collect::<Result<_, _>>()?,
        });
    }
    Ok(parsed)
}

fn bytes_contain(hay: &[u8], needle: &[u8]) -> bool {
    needle.is_empty() || hay.windows(needle.len()).any(|w| w == needle)
}

/// `detect_seh_helpers`: (prologs, epilog) in the target binary.
pub fn detect_seh_helpers(
    func_db: &[(u32, &FuncInfo)],
    xbe: &[u8],
    config: &Config,
) -> (Vec<u32>, Option<u32>) {
    const PROLOG_MARKERS: [&[u8]; 1] = [&[0x64, 0xa1, 0, 0, 0, 0]];
    const LEA_ALTS: [&[u8]; 2] = [&[0x8d, 0x6c, 0x24, 0x10], &[0x8d, 0x6c, 0x24, 0x0c]];
    const EPILOG_MARKERS: [&[u8]; 2] = [&[0x64, 0x89, 0x0d, 0, 0, 0, 0], &[0xc9, 0x51, 0xc3]];
    let mut prologs = Vec::new();
    let mut epilog: Option<u32> = None;
    let mut sorted: Vec<&(u32, &FuncInfo)> = func_db.iter().collect();
    sorted.sort_by_key(|(a, _)| *a);
    for (addr, info) in sorted {
        // _size_of: `int(info.get("size") or 0)`, else end - addr.
        let size = match info.size.filter(|&s| s != 0) {
            Some(s) => s,
            None => info.end.map_or(0, |e| e - *addr as i64),
        };
        if size <= 0 || size > 128 {
            continue;
        }
        let Some(offset) = config.va_to_file_offset(*addr as i64) else { continue };
        if offset + size > xbe.len() as i64 {
            continue;
        }
        let body = &xbe[offset as usize..(offset + size) as usize];
        if PROLOG_MARKERS.iter().all(|m| bytes_contain(body, m)) && LEA_ALTS.iter().any(|m| bytes_contain(body, m)) {
            prologs.push(*addr);
        } else if epilog.is_none() && size <= 64 && EPILOG_MARKERS.iter().all(|m| bytes_contain(body, m)) {
            epilog = Some(*addr);
        }
    }
    let fmt = |a: Option<u32>| a.filter(|&a| a != 0).map_or("not found".to_string(), |a| format!("0x{a:08X}"));
    let names = if prologs.is_empty() {
        "not found".to_string()
    } else {
        prologs.iter().map(|&a| fmt(Some(a))).collect::<Vec<_>>().join(", ")
    };
    eprintln!("  SEH helpers: __SEH_prolog {names}, __SEH_epilog {}", fmt(epilog));
    (prologs, epilog)
}

/// `detect_setjmp_helpers`: (setjmp, longjmp), either may be None.
pub fn detect_setjmp_helpers(
    func_db: &[(u32, &FuncInfo)],
    xbe: &[u8],
    config: &Config,
) -> (Option<u32>, Option<u32>) {
    const SETJMP_MARKER: [u8; 7] = [0xc7, 0x42, 0x20, 0x30, 0x32, 0x43, 0x56];
    const LONGJMP_MARKER: [u8; 5] = [0x3d, 0x30, 0x32, 0x43, 0x56];
    if xbe.is_empty() {
        return (None, None);
    }
    let mut sorted: Vec<&(u32, &FuncInfo)> = func_db.iter().collect();
    sorted.sort_by_key(|(a, _)| *a);
    let mut found = [None, None];
    for (slot, marker) in [(0, &SETJMP_MARKER[..]), (1, &LONGJMP_MARKER[..])] {
        for (addr, info) in &sorted {
            let size = info.end.map_or(0, |e| e - *addr as i64);
            if size <= 0 || size > 512 {
                continue;
            }
            let Some(offset) = config.va_to_file_offset(*addr as i64) else { continue };
            if offset + size > xbe.len() as i64 {
                continue;
            }
            if bytes_contain(&xbe[offset as usize..(offset + size) as usize], marker) {
                found[slot] = Some(*addr);
                break;
            }
        }
    }
    let fmt = |a: Option<u32>| a.filter(|&a| a != 0).map_or("not found".to_string(), |a| format!("0x{a:08X}"));
    eprintln!("  CRT non-local jumps: setjmp {}, longjmp {}", fmt(found[0]), fmt(found[1]));
    (found[0], found[1])
}

/// `BatchTranslator.seh_prolog`: None, one address, or several.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SehProlog {
    One(u32),
    Many(Vec<u32>),
}

/// `BatchTranslator.__init__`'s arguments (the ones the games use).
#[derive(Default)]
pub struct BatchArgs {
    pub xbe_path: String,
    pub func_json_path: String,
    pub labels_json_path: Option<String>,
    pub identified_json_path: Option<String>,
    pub abi_json_path: Option<String>,
    pub seh_prolog: Option<u32>,
    pub seh_epilog: Option<u32>,
    pub trace_functions: BTreeSet<u32>,
    pub force_returns: HashMap<u32, i64>,
    pub coalesce_json_paths: Vec<String>,
    pub protected_function_starts: BTreeSet<u32>,
    pub icall_sites_json_path: Option<String>,
    pub back_edge_yield: bool,
    pub entry_stubs: bool,
    pub split_functions: usize,
    /// `translator.ENTRY_HOOKS` (set by __main__ from the manual file).
    pub entry_hooks: BTreeSet<u32>,
}

/// `BatchTranslator`.
pub struct BatchTranslator {
    pub xbe_path: String,
    pub title: String,
    pub back_edge_yield: bool,
    pub entry_stubs: bool,
    pub split_functions: usize,
    pub icall_sites: BTreeMap<u32, Vec<u32>>,
    pub seh_prolog: Option<SehProlog>,
    pub seh_epilog: Option<u32>,
    pub translator: FunctionTranslator,
    /// classification_db / abi_db as loaded (whole JSON objects).
    pub cls_raw: HashMap<u32, Value>,
    pub abi_raw: HashMap<u32, Value>,
}

impl BatchTranslator {
    /// `BatchTranslator.__init__`.
    pub fn new(a: BatchArgs, config: &Config) -> Result<Self, String> {
        let xbe_data = Rc::new(std::fs::read(&a.xbe_path).map_err(|e| format!("{}: {e}", a.xbe_path))?);
        let title = xbe_title(&xbe_data, &a.xbe_path);

        let mut icall_sites: BTreeMap<u32, Vec<u32>> = BTreeMap::new();
        if let Some(p) = a.icall_sites_json_path.as_deref().filter(|p| std::path::Path::new(p).exists()) {
            let v = read_json(p)?;
            for (key, rec) in v.as_object().ok_or("icall_sites: not an object")? {
                if rec.get("saturated").is_some_and(truthy) {
                    continue;
                }
                let targets = rec
                    .get("targets")
                    .and_then(Value::as_array)
                    .map(|t| t.iter().map(|x| py_int_base(x.as_str().unwrap_or(""), 16).unwrap() as u32).collect())
                    .unwrap_or_default();
                icall_sites.insert(py_int_base(key, 16).ok_or("icall_sites: bad key")? as u32, targets);
            }
        }

        // Function database.
        let func_list = read_json(&a.func_json_path)?;
        let mut func_db: Vec<(u32, FuncInfo)> = Vec::new();
        let mut index: HashMap<u32, usize> = HashMap::new();
        for func in func_list.as_array().ok_or("functions.json: not a list")? {
            let mut obj: Map<String, Value> = func.as_object().ok_or("function: not an object")?.clone();
            let addr = py_int_base(obj["start"].as_str().ok_or("function: no start")?, 16).ok_or("function: bad start")?;
            obj.insert("_addr".into(), json!(addr));
            if let Some(e) = obj.get("end") {
                let e = py_int_base(e.as_str().ok_or("function: end not a string")?, 16).ok_or("function: bad end")?;
                obj.insert("end".into(), json!(e));
            }
            let info: FuncInfo = serde_json::from_value(Value::Object(obj)).map_err(|e| format!("function {addr:#x}: {e}"))?;
            match index.get(&(addr as u32)) {
                Some(&i) => func_db[i].1 = info,
                None => {
                    index.insert(addr as u32, func_db.len());
                    func_db.push((addr as u32, info));
                }
            }
        }

        let label_db = load_label_db(a.labels_json_path.as_deref())?;

        let mut cls_raw: HashMap<u32, Value> = HashMap::new();
        if let Some(p) = a.identified_json_path.as_deref().filter(|p| std::path::Path::new(p).exists()) {
            for entry in read_json(p)?.as_array().ok_or("identified: not a list")? {
                let addr = py_int_base(entry["start"].as_str().ok_or("identified: no start")?, 16).ok_or("bad start")?;
                cls_raw.insert(addr as u32, entry.clone());
            }
        }
        let mut abi_raw: HashMap<u32, Value> = HashMap::new();
        if let Some(p) = a.abi_json_path.as_deref().filter(|p| std::path::Path::new(p).exists()) {
            for entry in read_json(p)?.as_array().ok_or("abi: not a list")? {
                let addr = py_int_base(entry["address"].as_str().ok_or("abi: no address")?, 16).ok_or("bad address")?;
                abi_raw.insert(addr as u32, entry.clone());
            }
        }

        let row = StateRow {
            func_db: MapVec(func_db),
            label_db,
            classification_db: cls_raw
                .iter()
                .map(|(k, v)| (*k, serde_json::from_value::<ClsInfo>(v.clone()).unwrap_or_default()))
                .collect(),
            abi_db: abi_raw
                .iter()
                .map(|(k, v)| (*k, serde_json::from_value::<AbiInfo>(v.clone()).unwrap_or_default()))
                .collect(),
            cxx_eh: HashMap::new(),
            icall_sites: icall_sites.iter().map(|(k, v)| (*k, v.clone())).collect(),
            trace_functions: a.trace_functions.iter().copied().collect(),
            force_returns: a.force_returns.clone(),
            owned_function_starts: Vec::new(),
            coalesced_function_starts: Vec::new(),
            _recovered_cfg: HashMap::new(),
            _unreadable_reported: Vec::new(),
            _teardown_reported: Vec::new(),
            _flag_plan: None,
            back_edge_yield: false,
            split_lines: 0,
            split_report: BTreeMap::new(),
            lifter: LifterRow::default(),
            config: ConfigRow {
                entry_hooks: a.entry_hooks.iter().copied().collect(),
                sections: config
                    .sections
                    .iter()
                    .map(|s| (s.name.clone(), s.va, s.va_size, s.raw_addr, s.raw_size, s.is_code))
                    .collect(),
                xbe_path: a.xbe_path.clone(),
                xbe_matches: true,
            },
        };
        let mut t = FunctionTranslator::from_state(row, xbe_data.clone());
        t.back_edge_yield = a.back_edge_yield;
        t.split_lines = a.split_functions;
        t.protected_function_starts = a.protected_function_starts.iter().copied().collect();
        for helper in [a.seh_prolog, a.seh_epilog].into_iter().flatten() {
            if helper != 0 {
                t.protected_function_starts.insert(helper);
            }
        }
        let mut b = BatchTranslator {
            xbe_path: a.xbe_path.clone(),
            title,
            back_edge_yield: a.back_edge_yield,
            entry_stubs: a.entry_stubs,
            split_functions: a.split_functions,
            icall_sites,
            seh_prolog: None,
            seh_epilog: None,
            translator: t,
            cls_raw,
            abi_raw,
        };

        let coalescing = !a.coalesce_json_paths.is_empty();
        if coalescing {
            b.translator.discover_static_indirect_targets(true)?;
            for path in &a.coalesce_json_paths {
                for entry in load_coalescences(path)? {
                    b.translator.coalesce_function(entry.start, entry.end, &entry.coalesce_starts)?;
                    b.translator.discover_static_indirect_targets(true)?;
                }
            }
        }

        let (found_prologs, found_epilog, setjmp_fn, longjmp_fn) = {
            let helper_db: Vec<(u32, &FuncInfo)> = b
                .translator
                .func_db
                .iter()
                .filter(|(_, i)| i.detection_method.as_deref() != Some("static_indirect_table"))
                .map(|(a, i)| (*a, i))
                .collect();
            let (fp, fe) = if a.seh_prolog.is_none() || a.seh_epilog.is_none() {
                detect_seh_helpers(&helper_db, &xbe_data, config)
            } else {
                (Vec::new(), None)
            };
            let (sj, lj) = detect_setjmp_helpers(&helper_db, &xbe_data, config);
            (fp, fe, sj, lj)
        };
        let seh_prolog_set: BTreeSet<u32> = match a.seh_prolog {
            Some(p) => BTreeSet::from([p]),
            None => found_prologs.iter().copied().collect(),
        };
        let seh_epilog = a.seh_epilog.or(found_epilog);
        let prologs: Vec<u32> = seh_prolog_set.iter().copied().collect();
        b.seh_prolog = match prologs.len() {
            0 => None,
            1 => Some(SehProlog::One(prologs[0])),
            _ => Some(SehProlog::Many(prologs.clone())),
        };
        b.seh_epilog = seh_epilog;

        {
            let t = &mut b.translator;
            let ctx = Rc::get_mut(&mut t.lifter.ctx).expect("lifter ctx is shared");
            ctx.seh_prologs = seh_prolog_set.clone();
            ctx.seh_epilog = seh_epilog;
            ctx.seh_helpers = seh_prolog_set.iter().copied().chain(seh_epilog).collect::<HashSet<u32>>();
            ctx.setjmp_fn = setjmp_fn;
            ctx.longjmp_fn = longjmp_fn;
            t.seh_prolog_scalar = seh_prolog_set.iter().next().copied();
        }
        if !coalescing {
            b.translator.discover_static_indirect_targets(false)?;
        }
        b.translator.discover_cfg_ownership();
        b.translator.discover_jump_table_entries();
        b.translator.discover_cxx_eh();
        b.refresh_ctx();
        Ok(b)
    }

    /// Rebuild the lifter context's func_db after discovery changed the list.
    pub fn refresh_ctx(&mut self) {
        let t = &mut self.translator;
        let map: HashMap<u32, (Option<String>, Option<String>)> =
            t.func_db.iter().map(|(a, i)| (*a, (i.name.clone(), i.wrapper_name.clone()))).collect();
        Rc::get_mut(&mut t.lifter.ctx).expect("lifter ctx is shared").func_db = map;
    }

    /// The translator's state as record.py's `jsonable` writes it (the
    /// `state_init` line): sets as lists sorted by JSON text, dicts by str key.
    pub fn state_json(&self, config: &Config) -> Value {
        let t = &self.translator;
        let ctx = &t.lifter.ctx;
        let func_db: Map<String, Value> = t.func_db.iter().map(|(a, i)| (a.to_string(), func_json(i))).collect();
        let recovered: Map<String, Value> = t
            .recovered_cfg
            .iter()
            .map(|(a, r)| {
                let jt: Map<String, Value> = r.jump_tables.iter().map(|(k, v)| (k.to_string(), json!(v))).collect();
                (
                    a.to_string(),
                    json!({"end": r.end, "instructions": r.instructions.iter().map(insn_json).collect::<Vec<_>>(), "jump_tables": jt}),
                )
            })
            .collect();
        let cxx_eh: Map<String, Value> = t
            .cxx_eh
            .iter()
            .map(|(a, (c, tc))| {
                (
                    a.to_string(),
                    json!({
                        "funcinfo": t.cxx_eh_funcinfo.get(a),
                        "continuations": text_sorted(c.iter().map(|&x| json!(x))),
                        "tail_continuations": text_sorted(tc.iter().map(|&x| json!(x))),
                    }),
                )
            })
            .collect();
        let raw_map = |m: &HashMap<u32, Value>| -> Value {
            Value::Object(m.iter().map(|(k, v)| (k.to_string(), v.clone())).collect())
        };
        let set = |s: &HashSet<u32>| text_sorted(s.iter().map(|&x| json!(x)));
        let pairs = |s: &HashSet<(i64, i64)>| text_sorted(s.iter().map(|&(a, b)| json!([a, b])));
        let lifter = json!({
            "LONGJMP_FN": ctx.longjmp_fn, "SETJMP_FN": ctx.setjmp_fn, "SEH_EPILOG": ctx.seh_epilog,
            "SEH_PROLOG": t.seh_prolog_scalar_min(),
            "SEH_PROLOGS": text_sorted(ctx.seh_prologs.iter().map(|&x| json!(x))),
            "SEH_HELPERS": text_sorted(ctx.seh_helpers.iter().map(|&x| json!(x))),
            "_fp_top": 0, "caller_cleanup_sites": [], "flag_live_returns": [], "flag_publish_sites": [],
            "force_return_value": null, "func_end": 0, "func_start": 0, "icall_site_targets": {},
            "imm_code_refs": [], "jump_table_targets": {}, "manual_functions": [], "needs_cf": false,
            "publishes_ebp": false, "referenced_calls": {}, "trace_exit_name": null, "unimplemented": {},
        });
        let sections: Vec<Value> = ctx
            .sections
            .iter()
            .map(|s: &Section| json!([s.name, s.va, s.va_size, s.raw_addr, s.raw_size, s.is_code]))
            .collect();
        let mut entry_hooks: Vec<u32> = t.entry_hooks.iter().copied().collect();
        entry_hooks.sort_unstable();
        let abs = self.xbe_path.replace('/', "\\");
        let _ = config;
        let icall: Map<String, Value> = self.icall_sites.iter().map(|(k, v)| (k.to_string(), json!(v))).collect();
        let batch_prolog = match &self.seh_prolog {
            None => Value::Null,
            Some(SehProlog::One(a)) => json!(a),
            Some(SehProlog::Many(v)) => json!(v),
        };
        json!({
            "_flag_plan": null,
            "_ownership_ready": t.ownership_ready,
            "_reach_memo": {},
            "_recovered_cfg": recovered,
            "_teardown_reported": pairs(&t.teardown_reported),
            "_unreadable_reported": pairs(&t.unreadable_reported),
            "_weak_function_starts": set(&t.weak_function_starts),
            "abi_db": raw_map(&self.abi_raw),
            "back_edge_yield": t.back_edge_yield,
            "classification_db": raw_map(&self.cls_raw),
            "coalesced_function_starts": set(&t.coalesced_function_starts),
            "cxx_eh": cxx_eh,
            "force_returns": Value::Object(t.force_returns.iter().map(|(k, v)| (k.to_string(), json!(v))).collect()),
            "func_db": func_db,
            "icall_sites": Value::Object(icall.clone()),
            "jump_table_entry_starts": set(&t.jump_table_entry_starts),
            "label_db": Value::Object(ctx.label_db.iter().map(|(k, v)| (k.to_string(), json!(v))).collect()),
            "owned_function_starts": set(&t.owned_function_starts),
            "protected_function_starts": set(&t.protected_function_starts),
            "recovered_function_starts": set(&t.recovered_function_starts),
            "split_lines": t.split_lines,
            "split_report": {},
            "trace_functions": set(&t.trace_functions),
            "lifter": lifter,
            "config": {"entry_hooks": entry_hooks, "sections": sections, "xbe_path": abs, "xbe_matches": true},
            "batch": {"title": self.title, "seh_prolog": batch_prolog, "seh_epilog": self.seh_epilog, "icall_sites": icall},
        })
    }
}

impl FunctionTranslator {
    /// `lifter.SEH_PROLOG`: the lowest prolog, if any.
    fn seh_prolog_scalar_min(&self) -> Option<u32> {
        self.lifter.ctx.seh_prologs.iter().next().copied()
    }
}

/// A set as a list sorted by its JSON text (record.py's `jsonable`).
pub fn text_sorted(items: impl Iterator<Item = Value>) -> Value {
    let mut v: Vec<(String, Value)> = items.map(|x| (x.to_string(), x)).collect();
    v.sort_by(|a, b| a.0.cmp(&b.0));
    Value::Array(v.into_iter().map(|(_, x)| x).collect())
}

/// A func_db entry as JSON.
pub fn func_json(i: &FuncInfo) -> Value {
    let mut m = Map::new();
    let mut put = |k: &str, v: Value| {
        if !v.is_null() {
            m.insert(k.to_string(), v);
        }
    };
    put("_addr", json!(i.addr));
    put("called_by", json!(i.called_by));
    put("calls_to", json!(i.calls_to));
    put("confidence", json!(i.confidence));
    put("detection_method", json!(i.detection_method));
    put("end", json!(i.end));
    put("has_prologue", json!(i.has_prologue));
    put("name", json!(i.name));
    put("num_instructions", json!(i.num_instructions));
    put("section", json!(i.section));
    put("size", json!(i.size));
    put("start", json!(i.start));
    put("wrapper_name", json!(i.wrapper_name));
    put("external_entry", json!(i.external_entry));
    Value::Object(m)
}

fn operand_json(o: &Operand) -> Value {
    let ty = match o.ty {
        OpType::Reg => "reg",
        OpType::Imm => "imm",
        OpType::Mem => "mem",
    };
    json!([ty, o.reg, o.imm, o.mem_base, o.mem_index, o.mem_scale, o.mem_disp, o.mem_size, o.mem_seg])
}

/// An instruction as record.py's `insn_full`.
pub fn insn_json(i: &Insn) -> Value {
    json!({
        "m": i.mnemonic, "op_str": i.op_str, "size": i.size, "bytes": i.bytes_hex, "lock": i.lock,
        "call_target": i.call_target, "jump_target": i.jump_target,
        "ops": i.operands.iter().map(operand_json).collect::<Vec<_>>(), "address": i.address,
        "groups": i.groups, "memory_refs": i.memory_refs, "imm_values": i.imm_values,
        "regs_written": i.regs_written,
    })
}
