//! `python -m tools.abi_analysis` in Rust: each function's calling
//! convention, parameters, return and frame, guessed from its instructions.

use crate::disasm::capst::{Cs, Dec, Stream};
use crate::disasm::image::path_str;
use crate::pyjson::quoted;
use crate::xbeconfig::Config;
use serde_json::Value;
use std::collections::HashMap;
use std::fmt::Write as _;
use std::path::{Path, PathBuf};

const USAGE: &str = "usage: xbabi_analysis <default.xbe> [options as python -m tools.abi_analysis]
  --functions JSON     tools.disasm's functions.json (or --disasm-dir DIR)
  --identified JSON    tools.func_id's identified_functions.json (or --func-id-dir DIR)
  --output-dir DIR     where abi_functions.json goes (or --output FILE)
  -v, --verbose        print what was read";

/// An integer field, a number or a string in the Python's spelling.
fn int_field(entry: &Value, keys: &[&str]) -> Option<i64> {
    let v = keys.iter().map(|k| &entry[*k]).find(|v| !v.is_null())?;
    match v {
        Value::String(s) => int_text(s),
        _ => v.as_i64(),
    }
}

/// `int(s, 16) if s.startswith("0x") else int(s)`.
fn int_text(s: &str) -> Option<i64> {
    match s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        Some(h) => i64::from_str_radix(h, 16).ok(),
        None => s.parse().ok(),
    }
}

/// `_looks_like_method_category`.
fn is_method(category: Option<&str>) -> bool {
    let cat = category.unwrap_or("").to_lowercase();
    let has = |hints: &[&str]| hints.iter().any(|h| cat.contains(h));
    !has(&["crt", "kernel", "import", "thunk"]) && has(&["vtable", "method", "virtual"])
}

fn tight(op: &str) -> String {
    op.replace(' ', "")
}

/// `_detect_calling_convention`: a method whose first use of ecx reads it.
fn is_thiscall(insns: &[Dec], category: Option<&str>) -> bool {
    if !is_method(category) {
        return false;
    }
    for i in insns {
        let op = tight(&i.op_str);
        if op.starts_with("ecx,") {
            if matches!(i.mnemonic.as_str(), "mov" | "lea" | "pop" | "xor") {
                return false;
            }
        } else if op.contains("ecx") {
            return true;
        }
    }
    false
}

/// `_find_ret_immediate`: the last ret's.
fn ret_immediate(insns: &[Dec]) -> Option<i64> {
    int_text(insns.iter().rev().find(|i| i.mnemonic == "ret")?.op_str.trim())
}

/// `_estimate_params` without a ret immediate: from the highest [ebp+N].
fn params_from_frame(insns: &[Dec]) -> i64 {
    let mut max_off = 0;
    for i in insns {
        let op = i.op_str.as_str();
        // Capstone writes "ebp + 8": from the space on there is no digit, so
        // this finds nothing. Kept, as the Python's result is the reference.
        let Some(at) = op.find("ebp+").or_else(|| op.find("ebp +").map(|n| n + 1)) else { continue };
        let digits: String =
            op[at + 4..].chars().take_while(|c| c.is_ascii_hexdigit() || *c == 'x').collect();
        let hex = digits.contains(|c: char| !c.is_ascii_digit());
        let off = if hex {
            i64::from_str_radix(digits.strip_prefix("0x").unwrap_or(&digits), 16)
        } else {
            digits.parse()
        };
        max_off = max_off.max(off.unwrap_or(0));
    }
    if max_off >= 8 { (max_off - 4) / 4 } else { 0 }
}

/// `_detect_return_hint`, from the last four instructions.
fn return_hint(insns: &[Dec]) -> &'static str {
    let tail = &insns[insns.len().saturating_sub(4)..];
    if tail.iter().any(|i| i.mnemonic.starts_with("fstp")) {
        return "float_sse";
    }
    let zero = |(n, i): (usize, &Dec)| {
        i.mnemonic == "xor"
            && tight(&i.op_str) == "eax,eax"
            && tail[n + 1..].iter().all(|r| matches!(r.mnemonic.as_str(), "ret" | "nop"))
    };
    if tail.iter().enumerate().any(zero) { "int_zero" } else { "int_or_void" }
}

/// `_detect_frame`'s size: push ebp; mov ebp, esp; sub esp, N.
fn frame_size(insns: &[Dec]) -> i64 {
    for w in insns[..insns.len().min(4)].windows(3) {
        if w[0].mnemonic == "push" && w[0].op_str == "ebp" && w[1].mnemonic == "mov" && tight(&w[1].op_str) == "ebp,esp"
        {
            let imm = w[2].op_str.strip_prefix("esp,").filter(|_| w[2].mnemonic == "sub");
            return imm.and_then(|n| int_text(n.trim())).unwrap_or(0);
        }
    }
    0
}

/// `read_bytes_at_va`: the section `hint` names when it holds `va`, else the
/// first that does; cut at the end of its file bytes.
fn function_bytes<'x>(config: &Config, xbe: &'x [u8], va: i64, size: i64, hint: Option<&str>) -> Option<&'x [u8]> {
    let holds = |va: i64| move |s: &&crate::ctx::Section| s.va as i64 <= va && va < s.va as i64 + s.va_size as i64;
    let mut candidates = config.sections.iter().filter(holds(va));
    let sec = candidates.clone().find(|s| Some(s.name.as_str()) == hint).or_else(|| candidates.next())?;
    let off = va - sec.va as i64;
    let size = size.min(sec.raw_size as i64 - off);
    let at = (sec.raw_addr as i64 + off) as usize;
    if size <= 0 {
        return None;
    }
    xbe.get(at..(at + size as usize).min(xbe.len()))
}

/// `_load_json_list`: a list, or an object that wraps one.
fn load_list(path: &Path, label: &str) -> Result<Vec<Value>, String> {
    let text = std::fs::read(path).map_err(|e| format!("{label} not found at {} ({e})", path.display()))?;
    let data: Value = serde_json::from_slice(&text).map_err(|e| format!("{}: {e}", path.display()))?;
    match data {
        Value::Array(list) => Ok(list),
        Value::Object(mut o) => {
            let key = ["functions", "items", "entries"].into_iter().find(|k| o.get(*k).is_some_and(Value::is_array));
            match key.and_then(|k| o.remove(k)) {
                Some(Value::Array(list)) => Ok(list),
                _ => Ok(o.into_iter().map(|(_, v)| v).collect()),
            }
        }
        _ => Err(format!("{}: not a list", path.display())),
    }
}

/// `main`; the exit status.
pub fn main_with(argv: &[String]) -> i32 {
    match run(argv) {
        Ok(()) => 0,
        Err(e) if e.is_empty() => {
            println!("{USAGE}");
            0
        }
        Err(e) => {
            eprintln!("ERROR: {e}");
            1
        }
    }
}

fn run(argv: &[String]) -> Result<(), String> {
    let mut options: HashMap<&str, String> = HashMap::new();
    let mut xbe_path = None;
    let mut verbose = false;
    let mut it = argv.iter();
    while let Some(arg) = it.next() {
        let (name, inline) = match arg.split_once('=') {
            Some((n, v)) if n.starts_with("--") => (n, Some(v.to_string())),
            _ => (arg.as_str(), None),
        };
        match name {
            "--disasm-dir" | "--func-id-dir" | "--functions" | "--identified" | "--output-dir" | "--output" => {
                let v = inline.or_else(|| it.next().cloned()).ok_or(format!("{name} needs a value"))?;
                options.insert(name, v);
            }
            "-v" | "--verbose" => verbose = true,
            "-h" | "--help" => return Err(String::new()),
            _ if name.starts_with('-') || xbe_path.is_some() => return Err(format!("unexpected argument {arg}")),
            _ => xbe_path = Some(arg),
        }
    }
    let xbe_path = xbe_path.ok_or("the XBE is required")?;
    let file = |file: &str, dir: &str, name: &str| match (options.get(file), options.get(dir)) {
        (Some(f), _) if !f.is_empty() => Ok(PathBuf::from(f)),
        (_, Some(d)) => Ok(Path::new(d).join(name)),
        _ => Err(format!("{file} or {dir} is required")),
    };
    let xbe = std::fs::read(xbe_path).map_err(|e| format!("XBE not found at {xbe_path} ({e})"))?;
    let functions = load_list(&file("--functions", "--disasm-dir", "functions.json")?, "functions.json")?;
    let identified = load_list(
        &file("--identified", "--func-id-dir", "identified_functions.json")?,
        "identified_functions.json",
    )?;
    let output = match options.get("--output") {
        Some(o) => o.clone(),
        None => join(options.get("--output-dir").ok_or("--output-dir or --output is required")?, "abi_functions.json"),
    };

    let categories: HashMap<i64, Option<&str>> = identified
        .iter()
        .filter_map(|e| {
            let start = match &e["start"] {
                Value::String(s) => i64::from_str_radix(s.trim_start_matches("0x").trim_start_matches("0X"), 16).ok(),
                v => v.as_i64(),
            };
            Some((start?, e["category"].as_str()))
        })
        .collect();
    let mut config = Config::default();
    config.configure_from_xbe(xbe_path, &xbe)?;
    if verbose {
        println!("Loaded {} functions, {} classifications", functions.len(), categories.len());
        println!("Loading XBE from {xbe_path} ...");
        let base = u32::from_le_bytes(xbe[0x104..0x108].try_into().unwrap());
        println!("XBE base=0x{base:08X}, {} sections", config.sections.len());
        for s in &config.sections {
            println!(
                "  <XbeSection {} va=0x{:08X} vsize=0x{:X} raw=0x{:08X} rsize=0x{:X}>",
                repr(&s.name), s.va, s.va_size, s.raw_addr, s.raw_size
            );
        }
    }

    let cs = Cs::new(false);
    let mut out = String::from("[");
    let (mut written, mut thiscalls) = (0, 0);
    for f in &functions {
        let Some(start) = int_field(f, &["start", "address", "addr"]) else { continue };
        let size = match int_field(f, &["size"]) {
            Some(s) => s,
            None => int_field(f, &["end"]).map_or(0, |end| end - start),
        };
        if size <= 0 {
            continue;
        }
        let Some(raw) = function_bytes(&config, &xbe, start, size, f["section"].as_str()) else { continue };
        let mut s = Stream { code: raw, addr: start as u32 };
        let insns: Vec<Dec> = std::iter::from_fn(|| cs.next(&mut s)).collect();
        if insns.is_empty() {
            continue;
        }
        let thiscall = is_thiscall(&insns, categories.get(&start).copied().flatten());
        let ret = ret_immediate(&insns);
        let framed = f["has_prologue"].as_bool().unwrap_or(false);
        let notes = match (thiscall, ret) {
            (false, None) => "low-confidence default".to_string(),
            (true, None) => "ecx-read-before-write + vtable category".to_string(),
            (false, Some(n)) => format!("ret cleaned {n} bytes"),
            (true, Some(n)) => format!("ecx-read-before-write + vtable category; ret cleaned {n} bytes"),
        };
        let confidence = match (thiscall, ret.is_some()) {
            (false, false) => "0.5",
            (true, false) => "0.75",
            (false, true) => "0.65",
            (true, true) => "0.9",
        };
        let _ = write!(
            out,
            "{}\n  {{\n    \"address\": \"0x{start:08X}\",\n    \"calling_convention\": \"{}\",\
             \n    \"estimated_params\": {},\n    \"return_hint\": \"{}\",\n    \"frame_type\": \"{}\",\
             \n    \"stack_frame_size\": {},\n    \"heuristic_confidence\": {confidence},\
             \n    \"heuristic_notes\": {}\n  }}",
            if written == 0 { "" } else { "," },
            if thiscall { "thiscall" } else { "cdecl" },
            ret.map_or_else(|| params_from_frame(&insns), |n| (n / 4).max(0)),
            return_hint(&insns),
            if framed { "standard_frame" } else { "fpo_leaf" },
            if framed { frame_size(&insns) } else { 0 },
            quoted(&notes),
        );
        written += 1;
        thiscalls += thiscall as usize;
    }
    out.push_str(if written == 0 { "]" } else { "\n]" });
    if verbose {
        println!(
            "abi_analysis: analyzed {written} functions, skipped {} (no readable bytes)",
            functions.len() - written
        );
    }
    let path = PathBuf::from(path_str(&output));
    if let Some(dir) = path.parent() {
        std::fs::create_dir_all(dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    }
    let text = if cfg!(windows) { out.replace('\n', "\r\n") } else { out };
    std::fs::write(&path, text).map_err(|e| format!("{output}: {e}"))?;
    println!("Wrote {written} ABI entries to {output} ({thiscalls} detected as thiscall)");
    Ok(())
}

/// Python's `repr` of a section name (ASCII).
fn repr(s: &str) -> String {
    let quote = if s.contains('\'') && !s.contains('"') { '"' } else { '\'' };
    let mut out = String::from(quote);
    for c in s.chars() {
        match c {
            '\\' => out.push_str("\\\\"),
            '\t' => out.push_str("\\t"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            c if c == quote => out.extend(['\\', c]),
            c if c.is_ascii_control() => {
                let _ = write!(out, "\\x{:02x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push(quote);
    out
}

/// `os.path.join`, which on Windows adds a backslash.
fn join(dir: &str, name: &str) -> String {
    let sep = if dir.is_empty() || dir.ends_with(['/', '\\']) { "" } else { std::path::MAIN_SEPARATOR_STR };
    format!("{dir}{sep}{name}")
}
