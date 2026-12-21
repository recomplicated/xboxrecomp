//! JSON text as Python's `json.dump(obj, f, indent=2)` writes it: keys in
//! insertion order, ensure_ascii escapes, ", " / ": " separators.

pub enum PyJ {
    Int(i64),
    Str(String),
    List(Vec<PyJ>),
    Dict(Vec<(String, PyJ)>),
}

fn escape(s: &str, out: &mut String) {
    out.push('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            '\u{8}' => out.push_str("\\b"),
            '\u{c}' => out.push_str("\\f"),
            c if (c as u32) < 0x20 || (c as u32) > 0x7E => {
                let mut buf = [0u16; 2];
                for u in c.encode_utf16(&mut buf) {
                    out.push_str(&format!("\\u{:04x}", u));
                }
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

fn write(v: &PyJ, level: usize, out: &mut String) {
    let pad = |n: usize| "  ".repeat(n);
    match v {
        PyJ::Int(i) => out.push_str(&i.to_string()),
        PyJ::Str(s) => escape(s, out),
        PyJ::List(items) if items.is_empty() => out.push_str("[]"),
        PyJ::Dict(items) if items.is_empty() => out.push_str("{}"),
        PyJ::List(items) => {
            out.push('[');
            for (i, x) in items.iter().enumerate() {
                out.push_str(if i == 0 { "\n" } else { ",\n" });
                out.push_str(&pad(level + 1));
                write(x, level + 1, out);
            }
            out.push('\n');
            out.push_str(&pad(level));
            out.push(']');
        }
        PyJ::Dict(items) => {
            out.push('{');
            for (i, (k, x)) in items.iter().enumerate() {
                out.push_str(if i == 0 { "\n" } else { ",\n" });
                out.push_str(&pad(level + 1));
                escape(k, out);
                out.push_str(": ");
                write(x, level + 1, out);
            }
            out.push('\n');
            out.push_str(&pad(level));
            out.push('}');
        }
    }
}

/// `json.dumps(v, indent=2)`.
pub fn dumps_indent2(v: &PyJ) -> String {
    let mut out = String::new();
    write(v, 0, &mut out);
    out
}

/// `json.dumps(s)`.
pub fn quoted(s: &str) -> String {
    let mut out = String::new();
    escape(s, &mut out);
    out
}
