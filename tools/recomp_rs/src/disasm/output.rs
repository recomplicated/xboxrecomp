//! tools/disasm/output.py: the JSON files, the listings and the statistics.

use super::engine::Engine;
use super::functions::{Detector, Function};
use super::image::{Image, Section};
use super::labels::{Labels, Text};
use super::xrefs::XRefs;
use crate::pyjson::{PyJ, dumps_indent2, quoted};
use std::collections::HashSet;
use std::fmt::Write as _;
use std::io;
use std::path::Path;

/// Everything the writers read.
pub struct Results<'a, 'i> {
    pub image: &'i Image,
    pub engine: &'a Engine<'i>,
    pub functions: &'a Detector<'i>,
    pub xrefs: &'a XRefs<'i>,
    pub labels: &'a Labels,
    pub strings: &'a [Text],
}

/// Python's text mode: "\r\n" on Windows.
fn write_text(path: &Path, text: &str) -> io::Result<()> {
    if cfg!(windows) { std::fs::write(path, text.replace('\n', "\r\n")) } else { std::fs::write(path, text) }
}

/// `{n:,d}`.
pub fn thousands(n: usize) -> String {
    let digits = n.to_string();
    let mut out = String::new();
    for (i, c) in digits.chars().enumerate() {
        if i != 0 && (digits.len() - i) % 3 == 0 {
            out.push(',');
        }
        out.push(c);
    }
    out
}

/// `{size / 1024:.1f}`: the exact tenth, halves to even.
pub fn kib(size: u32) -> String {
    let (mut tenths, rest) = (size as u64 * 10 / 1024, size as u64 * 10 % 1024);
    if rest > 512 || rest == 512 && tenths % 2 == 1 {
        tenths += 1;
    }
    format!("{}.{}", tenths / 10, tenths % 10)
}

fn hex(a: u32) -> String {
    format!("0x{a:08X}")
}

/// A JSON list of objects as `json.dump(..., indent=2)` writes it; `row`
/// writes one object's fields, each on its line at four spaces.
fn json_list<T>(rows: impl IntoIterator<Item = T>, mut row: impl FnMut(T, &mut String)) -> String {
    let mut out = String::from("[");
    for r in rows {
        out.push_str(if out.len() == 1 { "\n  {" } else { ",\n  {" });
        row(r, &mut out);
        out.push_str("\n  }");
    }
    out.push_str(if out.len() == 1 { "]" } else { "\n]" });
    out
}

/// A list of addresses inside a `json_list` row.
fn address_list(addresses: impl IntoIterator<Item = u32>, out: &mut String) {
    let mut sep = "[\n      ";
    for a in addresses {
        let _ = write!(out, "{sep}\"0x{a:08X}\"");
        sep = ",\n      ";
    }
    out.push_str(if sep.starts_with('[') { "[]" } else { "\n    ]" });
}

impl Results<'_, '_> {
    /// `write_all`: every file, the slow ones side by side.
    pub fn write_all(&self, dir: &Path, sections: &[&Section], verbose: bool) -> io::Result<()> {
        std::fs::create_dir_all(dir)?;
        if verbose {
            println!("  Writing JSON databases to {}/", dir.display());
        }
        write_text(&dir.join("summary.json"), &self.summary())?;
        write_text(&dir.join("functions.json"), &self.functions_json())?;
        write_text(&dir.join("xrefs.json"), &self.xrefs_json())?;
        write_text(&dir.join("strings.json"), &self.strings_json())?;
        write_text(&dir.join("labels.json"), &self.labels_json())?;
        if sections.is_empty() {
            return Ok(());
        }
        let asm = dir.join("asm");
        std::fs::create_dir_all(&asm)?;
        if verbose {
            println!("  Writing ASM listings to {}/", asm.display());
        }
        for sec in sections {
            let mut name = sec.name.replace(['$', '.'], "");
            if name.is_empty() {
                name = format!("section_{:08X}", sec.virtual_addr);
            }
            if verbose {
                println!("    {name}.asm...");
            }
            write_text(&asm.join(format!("{name}.asm")), &self.listing(sec))?;
        }
        Ok(())
    }

    fn summary(&self) -> String {
        let int = |n: usize| PyJ::Int(n as i64);
        let text = |s: &str| PyJ::Str(s.to_string());
        let dict = |m: &indexmap::IndexMap<&str, i64>| {
            PyJ::Dict(m.iter().map(|(k, &v)| (k.to_string(), PyJ::Int(v))).collect())
        };
        let (by_method, by_section) = self.functions.counts();
        let code = self.image.code_sections();
        let analyzed = code.iter().map(|s| {
            PyJ::Dict(vec![
                ("name".into(), text(&s.name)),
                ("va".into(), text(&hex(s.virtual_addr))),
                ("size".into(), PyJ::Int(s.virtual_size as i64)),
                ("functions".into(), int(self.functions.in_section(&s.name).len())),
            ])
        });
        dumps_indent2(&PyJ::Dict(vec![
            ("binary".into(), text(&self.image.filepath)),
            ("base_address".into(), text(&hex(self.image.base_address))),
            ("entry_point".into(), text(&hex(self.image.entry_point))),
            ("total_instructions".into(), int(self.engine.count())),
            ("total_functions".into(), int(self.functions.functions.len())),
            ("functions_with_prologue".into(), int(self.functions.with_prologue())),
            ("functions_by_method".into(), dict(&by_method)),
            ("functions_by_section".into(), dict(&by_section)),
            ("total_xrefs".into(), int(self.xrefs.all.len())),
            ("xrefs_by_type".into(), dict(&self.xrefs.counts())),
            ("total_labels".into(), int(self.labels.0.len())),
            ("total_strings".into(), int(self.strings.len())),
            ("kernel_imports".into(), int(self.image.kernel_imports.len())),
            ("sections_analyzed".into(), PyJ::List(analyzed.collect())),
        ]))
    }

    fn functions_json(&self) -> String {
        let mut funcs: Vec<&Function> = self.functions.functions.values().collect();
        funcs.sort_by_key(|f| f.start);
        json_list(funcs, |f, out| {
            let _ = write!(
                out,
                "\n    \"start\": \"0x{:08X}\",\n    \"end\": \"0x{:08X}\",\n    \"size\": {},\n    \"name\": {},\
                 \n    \"section\": {},\n    \"confidence\": {:?},\n    \"detection_method\": \"{}\",\
                 \n    \"num_instructions\": {},\n    \"has_prologue\": {},\n    \"calls_to\": ",
                f.start, f.end, f.end - f.start, quoted(&f.name), quoted(&f.section), f.confidence, f.method,
                f.num_instructions, f.has_prologue,
            );
            address_list(f.calls_to.iter().copied(), out);
            out.push_str(",\n    \"called_by\": ");
            address_list(f.called_by.iter().copied(), out);
        })
    }

    fn xrefs_json(&self) -> String {
        let mut order: Vec<_> = self.xrefs.all.iter().collect();
        order.sort_by_key(|x| x.from); // stable: an instruction's own stay in order
        json_list(order, |x, out| {
            let _ = write!(
                out,
                "\n    \"from\": \"0x{:08X}\",\n    \"to\": \"0x{:08X}\",\n    \"type\": \"{}\"",
                x.from, x.to, x.kind
            );
            if let Some(name) = x.kernel_name.filter(|n| !n.is_empty()) {
                let _ = write!(out, ",\n    \"kernel_name\": {}", quoted(name));
            }
        })
    }

    fn strings_json(&self) -> String {
        json_list(self.strings, |(address, text), out| {
            let _ = write!(
                out,
                "\n    \"address\": \"0x{address:08X}\",\n    \"string\": {},\n    \"length\": {}",
                quoted(text),
                text.len()
            );
            let refs = self.xrefs.to(*address);
            if refs.len() != 0 {
                out.push_str(",\n    \"referenced_from\": ");
                address_list(refs.map(|x| x.from), out);
            }
        })
    }

    fn labels_json(&self) -> String {
        json_list(&self.labels.0, |(address, l), out| {
            let _ = write!(
                out,
                "\n    \"address\": \"0x{address:08X}\",\n    \"name\": {},\n    \"type\": \"{}\",\
                 \n    \"section\": {},\n    \"confidence\": {:?}",
                quoted(&l.name), l.kind, quoted(&l.section), l.confidence,
            );
        })
    }

    /// The first ten functions' names, for a listing's header.
    fn names(&self, addresses: &[u32]) -> String {
        let named = |a: &u32| self.labels.name(*a).map_or_else(|| hex(*a), str::to_string);
        let mut out = addresses.iter().take(10).map(named).collect::<Vec<_>>().join(", ");
        if addresses.len() > 10 {
            let _ = write!(out, " ... (+{} more)", addresses.len() - 10);
        }
        out
    }

    /// `_write_section_asm`.
    fn listing(&self, sec: &Section) -> String {
        let rule = "=".repeat(60);
        let funcs = self.functions.in_section(&sec.name);
        let by_start: std::collections::HashMap<u32, &Function> = funcs.iter().map(|f| (f.start, *f)).collect();
        let ends: HashSet<u32> = funcs.iter().map(|f| f.end).collect();
        let mut out = String::new();
        let _ = write!(
            out,
            "; {rule}\n; Section: {}\n; VA: 0x{:08X} - 0x{:08X}\n; Size: {} bytes ({} KB)\n; Functions: {}\n\
             ; Instructions: {}\n; {rule}\n\n",
            sec.name, sec.virtual_addr, sec.end(), sec.virtual_size, kib(sec.virtual_size), funcs.len(),
            self.engine.range(sec.virtual_addr, sec.end()).count(),
        );
        let mut bytes = String::new();
        for i in self.engine.range(sec.virtual_addr, sec.end()) {
            let addr = i.address;
            if let Some(f) = by_start.get(&addr) {
                let _ = write!(
                    out,
                    "\n; {rule}\n; Function: {}\n; Start: 0x{:08X}  End: 0x{:08X}  Size: {} bytes\n\
                     ; Detection: {} (confidence: {:.2})\n",
                    f.name, f.start, f.end, f.end - f.start, f.method, f.confidence,
                );
                if !f.calls_to.is_empty() {
                    let _ = writeln!(out, "; Calls: {}", self.names(&f.calls_to));
                }
                if !f.called_by.is_empty() {
                    let _ = writeln!(out, "; Called by: {}", self.names(&f.called_by));
                }
                let _ = write!(out, "; {rule}\n{}:\n", f.name);
            } else {
                if let Some(name) = self.labels.name(addr) {
                    let _ = write!(out, "\n{name}:\n");
                }
                let refs = self.xrefs.to(addr);
                let total = refs.len();
                for (n, x) in refs.take(5).enumerate() {
                    let sep = if n == 0 { format!("{:40}; XREF: ", "") } else { ", ".to_string() };
                    let _ = write!(out, "{sep}0x{:08X} ({})", x.from, x.kind);
                }
                if total > 5 {
                    let _ = write!(out, ", ... (+{} more)", total - 5);
                }
                if total != 0 {
                    out.push('\n');
                }
            }

            bytes.clear();
            let off = (addr - sec.virtual_addr) as usize;
            for b in &sec.data[off..off + (i.size as usize).min(10)] {
                let _ = write!(bytes, "{b:02x}");
            }
            if i.size > 10 {
                bytes.push_str("..");
            }
            let _ = write!(
                out,
                "  0x{addr:08X}  {bytes:<22}  {:<8} {:<30} ",
                self.engine.mnemonic(i),
                self.engine.op_str(i)
            );
            if let Some(t) = i.call_target {
                self.comment(t, &mut out);
            } else if let Some(m) = i.memory_ref.filter(|_| i.is_call()) {
                if let Some(name) = self.image.kernel_import(m) {
                    let _ = write!(out, "; -> xbox_{name}");
                }
            } else if let Some(t) = i.jump_target {
                self.comment(t, &mut out);
            }
            out.push('\n');
            if ends.contains(&i.end()) {
                out.push_str("; end of function\n");
            }
        }
        out
    }

    /// `; -> name`, when the target has one.
    fn comment(&self, target: u32, out: &mut String) {
        if let Some(name) = self.labels.name(target).filter(|n| !n.starts_with("0x")) {
            let _ = write!(out, "; -> {name}");
        }
    }

    /// `print_stats`.
    pub fn print_stats(&self) {
        let rule = "=".repeat(60);
        let (by_method, by_section) = self.functions.counts();
        println!("\n{rule}\n  Disassembly Analysis Summary\n{rule}");
        println!("  Binary: {}", self.image.filepath);
        println!("  Base: 0x{:08X}  Entry: 0x{:08X}", self.image.base_address, self.image.entry_point);
        println!("\n  Instructions:     {:>10}", thousands(self.engine.count()));
        println!("  Functions:        {:>10}", thousands(self.functions.functions.len()));
        println!("    with prologue:  {:>10}", thousands(self.functions.with_prologue()));
        println!("  Cross-references: {:>10}", thousands(self.xrefs.all.len()));
        println!("  Labels:           {:>10}", thousands(self.labels.0.len()));
        println!("  Strings:          {:>10}", thousands(self.strings.len()));
        println!("  Kernel imports:   {:>10}", thousands(self.image.kernel_imports.len()));
        let table = |title: &str, counts: &indexmap::IndexMap<&str, i64>| {
            println!("\n  {title}:");
            for (name, n) in sorted(counts) {
                println!("    {name:<20} {:>8}", thousands(n as usize));
            }
        };
        table("Detection methods", &by_method);
        table("Functions by section", &by_section);
        table("Cross-references by type", &self.xrefs.counts());
        let mut kernel: Vec<_> = self.xrefs.kernel_calls().into_values().collect();
        if !kernel.is_empty() {
            println!("\n  Top kernel imports (by call count):");
            kernel.sort_by_key(|k| std::cmp::Reverse(k.1));
            for (name, calls) in kernel.iter().take(15) {
                println!("    {name:<40} {calls:>6} calls");
            }
            if kernel.len() > 15 {
                println!("    ... ({} more)", kernel.len() - 15);
            }
        }
        println!("\n{rule}");
    }
}

/// `sorted(counts.items())`.
pub fn sorted<'k>(counts: &indexmap::IndexMap<&'k str, i64>) -> Vec<(&'k str, i64)> {
    let mut v: Vec<_> = counts.iter().map(|(k, &n)| (*k, n)).collect();
    v.sort_unstable();
    v
}
