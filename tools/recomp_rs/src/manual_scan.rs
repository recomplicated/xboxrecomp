//! tools/recomp/manual_scan.py: what recomp_manual.c defines.

use regex::Regex;
use std::collections::BTreeSet;
use std::sync::LazyLock;

static SUB_DEF_RE: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"(?m)^void (sub_([0-9A-Fa-f]{8}))\(void\)\s*(?:\{|$)").unwrap());
static WRAP_RE: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"(?m)^extern void (sub_([0-9A-Fa-f]{8}))_gen\(void\);").unwrap());
static REF_RE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"\bsub_([0-9A-Fa-f]{8})\b").unwrap());
static ENTER_RE: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"(?m)^void sub_([0-9A-Fa-f]{8})_enter\(void\)\s*(?:\{|$)").unwrap());
static IF0_RE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^#if\s+0\b").unwrap());
static IF_ANY_RE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^#if(def|ndef)?\b").unwrap());

/// `open(path, encoding="utf-8", errors="replace").read()`: universal newlines.
fn read_text(path: &str) -> Option<String> {
    let bytes = std::fs::read(path).ok()?;
    let s = String::from_utf8_lossy(&bytes).into_owned();
    Some(s.replace("\r\n", "\n").replace('\r', "\n"))
}

/// str.splitlines(keepends=True).
fn splitlines_keepends(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let mut start = 0;
    let b = s.as_bytes();
    let mut iter = s.char_indices().peekable();
    while let Some((i, c)) = iter.next() {
        let is_break = matches!(c, '\n' | '\r' | '\x0b' | '\x0c' | '\x1c' | '\x1d' | '\x1e' | '\u{85}' | '\u{2028}' | '\u{2029}');
        if is_break {
            let mut end = i + c.len_utf8();
            if c == '\r' && b.get(end) == Some(&b'\n') {
                end += 1;
                iter.next();
            }
            out.push(&s[start..end]);
            start = end;
        }
    }
    if start < s.len() {
        out.push(&s[start..]);
    }
    out
}

/// `strip_disabled`: remove '#if 0 ... #endif' regions.
pub fn strip_disabled(src: &str) -> String {
    let mut out = String::new();
    let mut depth = 0;
    for line in splitlines_keepends(src) {
        let s = line.trim_matches(|c: char| c.is_whitespace() || ('\x1c'..='\x1f').contains(&c));
        if IF0_RE.is_match(s) {
            depth += 1;
        } else if depth > 0 && IF_ANY_RE.is_match(s) {
            depth += 1;
        } else if depth > 0 && s.starts_with("#endif") {
            depth -= 1;
        } else if depth == 0 {
            out.push_str(line);
        }
    }
    out
}

fn hex8(s: &str) -> u32 {
    u32::from_str_radix(s, 16).unwrap()
}

/// `entry_hooks`: addresses of functions the manual file defines an entry hook for.
pub fn entry_hooks(path: &str) -> BTreeSet<u32> {
    let Some(src) = read_text(path) else { return BTreeSet::new() };
    let live = strip_disabled(&src);
    ENTER_RE.captures_iter(&live).map(|m| hex8(&m[1])).collect()
}

/// `scan`: (skip, wrap, referenced).
pub fn scan(path: &str) -> (BTreeSet<u32>, BTreeSet<u32>, BTreeSet<u32>) {
    let Some(src) = read_text(path) else {
        eprintln!("WARNING: {path} not found; excluding nothing.");
        return Default::default();
    };
    let live = strip_disabled(&src);
    let skip = SUB_DEF_RE.captures_iter(&live).map(|m| hex8(&m[2])).collect();
    let wrap = WRAP_RE.captures_iter(&live).map(|m| hex8(&m[2])).collect();
    let referenced = REF_RE.captures_iter(&live).map(|m| hex8(&m[1])).collect();
    (skip, wrap, referenced)
}
