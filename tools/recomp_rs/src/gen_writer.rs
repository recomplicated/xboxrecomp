//! BatchTranslator.translate_batch_split and _write_dispatch_table
//! (translator.py): translate the function list and write gen/ (the header,
//! the chunk files, the unresolved-call stubs and the dispatch table).

use crate::names::func_ident;
use crate::translator::{FuncInfo, FunctionTranslator};
use crate::pyjson::{dumps_indent2, PyJ};
use indexmap::IndexMap;
use std::collections::{BTreeMap, HashSet};
use std::path::{Path, PathBuf};
use std::rc::Rc;

/// What translate_batch_split takes besides the translator.
pub struct BatchArgs {
    pub chunk_size: usize,
    pub header_name: String,
    pub prefix: String,
    pub manual: HashSet<u32>,
    pub entry_stubs: bool,
    pub verbose: bool,
    /// config.banner_name's inputs: the XBE title and --game-name.
    pub title: Option<String>,
    pub game_name: Option<String>,
    /// The toolkit checkout: templates/runtime/recomp_types.h is copied
    /// from there.
    pub toolkit_dir: PathBuf,
}

/// config.banner_name.
fn banner_name(a: &BatchArgs) -> String {
    if let Some(g) = &a.game_name {
        return g.clone();
    }
    a.title.clone().filter(|t| !t.is_empty()).unwrap_or_else(|| "Xbox Game".into())
}

/// What Python's text-mode write puts on disk: on Windows every "\n" is
/// written as "\r\n".
fn text_bytes(text: &str) -> Vec<u8> {
    if cfg!(windows) { text.replace('\n', "\r\n").into_bytes() } else { text.as_bytes().to_vec() }
}

/// Python's text-mode read: universal newlines.
fn read_text(path: &Path) -> Option<String> {
    let s = String::from_utf8(std::fs::read(path).ok()?).ok()?;
    Some(s.replace("\r\n", "\n").replace('\r', "\n"))
}

/// write_if_changed: write only when the text differs from the file's.
pub fn write_if_changed(path: &Path, text: &str) -> std::io::Result<bool> {
    if read_text(path).as_deref() == Some(text) {
        return Ok(false);
    }
    std::fs::write(path, text_bytes(text))?;
    Ok(true)
}

/// os.path.join on Windows for a directory string as given.
fn join(dir: &str, name: &str) -> String {
    if dir.ends_with('/') || dir.ends_with('\\') {
        format!("{dir}{name}")
    } else if cfg!(windows) {
        format!("{dir}\\{name}")
    } else {
        format!("{dir}/{name}")
    }
}

/// int(text, 0), or None where Python raises ValueError.
fn py_int0(text: &str) -> Option<i64> {
    let t = text.trim().replace('_', "");
    let (neg, t) = match t.strip_prefix('-') {
        Some(r) => (true, r.to_string()),
        None => (false, t.strip_prefix('+').unwrap_or(&t).to_string()),
    };
    let lower = t.to_ascii_lowercase();
    let v = if let Some(h) = lower.strip_prefix("0x") {
        i64::from_str_radix(h, 16).ok()?
    } else if let Some(o) = lower.strip_prefix("0o") {
        i64::from_str_radix(o, 8).ok()?
    } else if let Some(b) = lower.strip_prefix("0b") {
        i64::from_str_radix(b, 2).ok()?
    } else if lower.len() > 1 && lower.starts_with('0') {
        // A leading zero is an error for int(x, 0), unless it is all zeros.
        if lower.chars().all(|c| c == '0') { 0 } else { return None }
    } else {
        lower.parse().ok()?
    };
    Some(if neg { -v } else { v })
}

impl FunctionTranslator {
    /// The instructions at addr as Capstone's plain disasm walks a window
    /// of the XBE: (mnemonic, op_str), stopping at the first bad byte.
    fn window_insns(&self, addr: u32, len: usize) -> Option<Vec<(String, String)>> {
        let offset = self.lifter.ctx.va_to_file_offset(addr)? as usize;
        if self.xbe_data.is_empty() {
            return None;
        }
        let end = (offset + len).min(self.xbe_data.len());
        let window = self.xbe_data.get(offset..end)?;
        if window.is_empty() {
            return Some(vec![]);
        }
        let insns = self.disasm.scan_function(window, addr, addr + window.len() as u32);
        Some(insns.into_iter().map(|i| (i.mnemonic.to_lowercase(), i.op_str)).collect())
    }

    /// _stub_ret_bytes: the `ret N` immediate of the first ret reachable
    /// straight-line from addr, 0 when a call or jmp comes first.
    pub fn stub_ret_bytes(&self, addr: u32) -> i64 {
        let max_insns = 48;
        let Some(insns) = self.window_insns(addr, max_insns * 8) else { return 0 };
        for (count, (m, op_str)) in insns.iter().enumerate() {
            if count >= max_insns {
                break;
            }
            if m == "call" || m == "jmp" {
                return 0;
            }
            if m == "ret" || m == "retn" {
                return if op_str.is_empty() { 0 } else { py_int0(op_str).unwrap_or(0) };
            }
        }
        0
    }

    /// _stub_epilogue: (registers popped, ret N) when addr is only
    /// `pop r32`* then `ret`.
    pub fn stub_epilogue(&self, addr: u32) -> Option<(Vec<String>, i64)> {
        let insns = self.window_insns(addr, 8 * 3)?;
        let mut regs = Vec::new();
        for (m, op_str) in insns {
            if m == "pop" && matches!(op_str.as_str(), "eax" | "ebx" | "ecx" | "edx" | "esi" | "edi" | "ebp") {
                regs.push(op_str);
                continue;
            }
            if m == "ret" || m == "retn" {
                // int() raising escapes to the bare except: None.
                let n = if op_str.is_empty() { 0 } else { py_int0(&op_str)? };
                return Some((regs, n));
            }
            return None;
        }
        None
    }
}

/// translate_batch_split's stats dict, its keys in the Python's order.
pub struct Stats {
    pub total: usize,
    pub translated: usize,
    pub failed: usize,
    pub total_lines: usize,
    pub unresolved_stubs: usize,
    pub manual_functions: usize,
    pub unimplemented: IndexMap<String, Vec<u32>>,
    pub files: Vec<String>,
    pub num_chunks: usize,
    pub chunk_size: usize,
    pub function_split: IndexMap<String, i64>,
}

impl Stats {
    pub fn to_pyj(&self) -> PyJ {
        let n = |v: usize| PyJ::Int(v as i64);
        PyJ::Dict(vec![
            ("total".into(), n(self.total)),
            ("translated".into(), n(self.translated)),
            ("failed".into(), n(self.failed)),
            ("total_lines".into(), n(self.total_lines)),
            ("unresolved_stubs".into(), n(self.unresolved_stubs)),
            ("manual_functions".into(), n(self.manual_functions)),
            (
                "unimplemented".into(),
                PyJ::Dict(
                    self.unimplemented
                        .iter()
                        .map(|(m, v)| (m.clone(), PyJ::List(v.iter().map(|&a| PyJ::Int(a as i64)).collect())))
                        .collect(),
                ),
            ),
            ("files".into(), PyJ::List(self.files.iter().map(|f| PyJ::Str(f.clone())).collect())),
            ("num_chunks".into(), n(self.num_chunks)),
            ("chunk_size".into(), n(self.chunk_size)),
            (
                "function_split".into(),
                PyJ::Dict(self.function_split.iter().map(|(k, v)| (k.clone(), PyJ::Int(*v))).collect()),
            ),
        ])
    }
}

/// output.write_summary: summary.json in output_dir; returns its path.
pub fn write_summary(stats: &Stats, output_dir: &str) -> std::io::Result<String> {
    std::fs::create_dir_all(output_dir)?;
    let path = join(output_dir, "summary.json");
    std::fs::write(&path, text_bytes(&dumps_indent2(&stats.to_pyj())))?;
    Ok(path)
}

/// translate_batch_split: translate `func_list` into `output_dir` and
/// return the stats.
pub fn translate_batch_split(
    ft: &mut FunctionTranslator,
    func_list: &[(u32, FuncInfo)],
    output_dir: &str,
    a: &BatchArgs,
) -> std::io::Result<Stats> {
    std::fs::create_dir_all(output_dir)?;
    let func_list: Vec<&(u32, FuncInfo)> =
        func_list.iter().filter(|(addr, _)| !ft.owned_function_starts.contains(addr)).collect();
    // A direct call to a replaced function goes through the manual lookup.
    Rc::make_mut(&mut ft.lifter.ctx).manual_functions = a.manual.clone();
    let mut manual_decls: BTreeMap<u32, String> = BTreeMap::new();
    let mut translations: Vec<(u32, String, String)> = Vec::new();
    let (mut translated, mut failed, mut total_lines) = (0usize, 0usize, 0usize);

    let n = func_list.len();
    for (i, (addr, info)) in func_list.iter().enumerate() {
        let addr = *addr;
        let name = func_ident(addr, Some(info.name.as_deref().unwrap_or("")));
        if a.verbose && (i % 500 == 0 || i + 1 == n) {
            eprintln!("  [{}/{}] Translating {}...", i + 1, n, name);
        }
        if a.manual.contains(&addr) {
            manual_decls.insert(addr, name);
            continue;
        }
        match ft.translate_function(addr, info).filter(|c| !c.is_empty()) {
            Some(code) => {
                total_lines += code.matches('\n').count();
                translations.push((addr, name, code));
                translated += 1;
            }
            None => {
                let stub = format!(
                    "/* FAILED: {name} at 0x{addr:08X} */\nvoid {name}(void) {{ /* translation failed */ }}\n"
                );
                translations.push((addr, name, stub));
                failed += 1;
            }
        }
    }

    // A wrapped body is sub_X_gen; the hand-written sub_X is declared.
    for (addr, info) in &func_list {
        if let Some(w) = info.wrapper_name.as_deref().filter(|w| !w.is_empty()) {
            manual_decls.insert(*addr, w.to_string());
        }
    }

    let mut defined: HashSet<&str> = translations.iter().map(|(_, n, _)| n.as_str()).collect();
    defined.extend(manual_decls.values().map(String::as_str));
    let unresolved: BTreeMap<u32, String> = ft
        .lifter
        .referenced_calls
        .iter()
        .filter(|(_, name)| !defined.contains(name.as_str()))
        .map(|(a, n)| (*a, n.clone()))
        .collect();

    let banner = banner_name(a);
    let header_name = &a.header_name;
    let header_path = join(output_dir, header_name);
    let mut h = vec![
        "/**".to_string(),
        format!(" * {banner} - Recompiled Function Declarations"),
        format!(" * {translated} functions, auto-generated by tools/recomp"),
        " */".into(),
        "".into(),
        "#ifndef RECOMP_FUNCS_H".into(),
        "#define RECOMP_FUNCS_H".into(),
        "".into(),
        "#include \"recomp_types.h\"".into(),
        "".into(),
    ];
    for (_, name, _) in &translations {
        h.push(format!("void {name}(void);"));
    }
    if !manual_decls.is_empty() {
        h.push("".into());
        h.push("/* Hand-written overrides (defined by the project) */".into());
        for (addr, name) in &manual_decls {
            h.push(format!("void {name}(void);  /* 0x{addr:08X} */"));
        }
    }
    if !unresolved.is_empty() {
        h.push("".into());
        h.push("/* Unresolved call targets (stubbed) */".into());
        for name in unresolved.values() {
            h.push(format!("void {name}(void);"));
        }
    }
    h.extend(["".into(), "#endif /* RECOMP_FUNCS_H */".into(), "".into()]);
    write_if_changed(Path::new(&header_path), &h.join("\n"))?;

    // recomp_types.h tracks the template.
    let types_dst = join(output_dir, "recomp_types.h");
    let types_src = a.toolkit_dir.join("templates").join("runtime").join("recomp_types.h");
    match read_text(&types_src) {
        Some(want) => {
            let have = read_text(Path::new(&types_dst));
            if have.as_deref() != Some(want.as_str()) {
                std::fs::write(&types_dst, text_bytes(&want))?;
                eprintln!(
                    "  {} recomp_types.h (runtime register model)",
                    if have.is_some() { "refreshed" } else { "wrote" }
                );
            }
        }
        None => eprintln!(
            "  WARNING: could not write recomp_types.h ({}); copy it from templates/runtime/ by hand or the build will not find it",
            types_src.display()
        ),
    }

    let mut files = vec![header_path.clone()];
    let chunks: Vec<&[(u32, String, String)]> = translations.chunks(a.chunk_size.max(1)).collect();

    // Remove chunk files a larger run left behind.
    let prefix = &a.prefix;
    let mut stale: Vec<(String, usize)> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(output_dir) {
        for e in rd.flatten() {
            let f = e.file_name().to_string_lossy().to_string();
            if let Some(num) = f.strip_prefix(&format!("{prefix}_")).and_then(|r| r.strip_suffix(".c")) {
                if num.len() == 4 && num.bytes().all(|b| b.is_ascii_digit()) {
                    stale.push((f.clone(), num.parse().unwrap()));
                }
            }
        }
    }
    stale.sort();
    for (f, index) in stale {
        if index >= chunks.len() {
            std::fs::remove_file(join(output_dir, &f))?;
            if a.verbose {
                println!("  removed stale chunk {f}");
            }
        }
    }

    for (ci, chunk) in chunks.iter().enumerate() {
        let c_path = join(output_dir, &format!("{prefix}_{ci:04}.c"));
        let mut c = vec![
            "/**".to_string(),
            format!(" * {banner} - Recompiled code chunk {ci}"),
            format!(" * Functions: {} (0x{:08X} - 0x{:08X})", chunk.len(), chunk[0].0, chunk[chunk.len() - 1].0),
            " */".into(),
            "".into(),
            "#define RECOMP_GENERATED_CODE".into(),
            format!("#include \"{header_name}\""),
            "#include <math.h>".into(),
            "".into(),
        ];
        for (_, _, code) in chunk.iter() {
            c.push(code.clone());
        }
        write_if_changed(Path::new(&c_path), &c.join("\n"))?;
        if a.verbose {
            eprintln!("  Wrote {c_path} ({} functions)", chunk.len());
        }
        files.push(c_path);
    }

    if !unresolved.is_empty() {
        let stub_path = join(output_dir, &format!("{prefix}_stubs_unresolved.c"));
        let mut s: Vec<String> = [
            "/**",
            " * Unresolved call target stubs",
        ]
        .iter()
        .map(|x| x.to_string())
        .collect();
        s.push(format!(" * {} addresses called by translated code but not", unresolved.len()));
        for x in [
            " * detected as functions - typically mid-function entry points.",
            " * Auto-generated by tools/recomp.",
            " */",
            "",
            "#define RECOMP_GENERATED_CODE",
        ] {
            s.push(x.into());
        }
        s.push(format!("#include \"{header_name}\""));
        for x in [
            "#include <math.h>",
            "",
            "/* A target inside another function is that function's code entered",
            " * at the target (entry_stub). The rest: each stub consumes the return address its caller pushed,",
            " * exactly as a real 'ret' would. An empty body leaves esp 4 bytes",
            " * low, and the caller then reads every subsequent stack slot off by",
            " * one - which surfaces far from here, as corrupted callee-saved",
            " * registers or a garbage local. Args are not popped: the callee's",
            " * stdcall byte count is read from the target's own bytes where",
            " * they end in a `ret N` -- guessing cdecl there silently walks",
            " * esp off by N on every call. */",
            "",
            "#include <stdio.h>",
            "#include <stdlib.h>",
            "",
            "static int recomp_stub_log_on(void)",
            "{",
            "    static int on = -1;",
            "    if (on < 0) {",
            "        const char *e = getenv(\"RECOMP_STUB_LOG\");",
            "        on = e && *e && *e != '0';",
            "    }",
            "    return on;",
            "}",
            "",
            "#define RECOMP_STUB_HIT(va) do { static int _seen; \\",
            "    if (!_seen && recomp_stub_log_on()) { _seen = 1; \\",
            "        fprintf(stderr, \"[STUB] unresolved 0x%08X reached, \" \\",
            "                \"return 0x%08X esp 0x%08X\\n\", (unsigned)(va), \\",
            "                (unsigned)MEM32(g_esp), (unsigned)g_esp); \\",
            "        fflush(stderr); } } while (0)",
            "",
        ] {
            s.push(x.into());
        }
        let entry_n = 0;
        for (addr, name) in &unresolved {
            let addr = *addr;
            if a.entry_stubs {
                // --entry-stubs: FunctionTranslator.entry_stub is not ported.
                unimplemented!("--entry-stubs (FunctionTranslator.entry_stub) is not ported");
            }
            if let Some((regs, n)) = ft.stub_epilogue(addr).filter(|(r, _)| !r.is_empty()) {
                let body = regs.iter().map(|r| format!("g_{r} = MEM32(g_esp); g_esp += 4;")).collect::<Vec<_>>().join(" ");
                let note = regs.iter().map(|r| format!("pop {r}")).collect::<Vec<_>>().join("; ") + &format!("; ret {n}");
                s.push(format!(
                    "void {name}(void) {{ RECOMP_STUB_HIT(0x{addr:08X}u); {body} g_esp += {}; /* 0x{addr:08X}: {note} */ }}",
                    4 + n
                ));
                continue;
            }
            let popped = ft.stub_ret_bytes(addr);
            let note = if popped != 0 { format!("ret {popped}") } else { "not detected".into() };
            s.push(format!(
                "void {name}(void) {{ RECOMP_STUB_HIT(0x{addr:08X}u); g_esp += {}; /* 0x{addr:08X}: {note} */ }}",
                4 + popped
            ));
        }
        s.push("".into());
        write_if_changed(Path::new(&stub_path), &s.join("\n"))?;
        if a.verbose {
            eprintln!("  Wrote {stub_path} ({} stubs, {entry_n} entry)", unresolved.len());
        }
        files.push(stub_path);
    }

    // The dispatch table: translations and hand-written functions, sorted.
    let mut dispatch: Vec<(u32, String)> = translations
        .iter()
        .filter(|(addr, _, _)| !manual_decls.contains_key(addr))
        .map(|(addr, name, _)| (*addr, name.clone()))
        .chain(manual_decls.iter().map(|(a, n)| (*a, n.clone())))
        .collect();
    dispatch.sort_by_key(|e| e.0);
    let dispatch_path = join(output_dir, &format!("{prefix}_dispatch.c"));
    write_dispatch_table(&dispatch, &dispatch_path, header_name, &banner)?;
    files.push(dispatch_path);

    Ok(Stats {
        total: func_list.len(),
        translated,
        failed,
        total_lines,
        unresolved_stubs: unresolved.len(),
        manual_functions: manual_decls.len(),
        unimplemented: ft.lifter.unimplemented.clone(),
        files,
        num_chunks: chunks.len(),
        chunk_size: a.chunk_size,
        function_split: ft.split_report.clone(),
    })
}

/// _write_dispatch_table: the VA -> function pointer table and lookup.
fn write_dispatch_table(t: &[(u32, String)], path: &str, header_name: &str, banner: &str) -> std::io::Result<()> {
    let n = t.len();
    let mut l: Vec<String> = vec![
        "/**".into(),
        format!(" * {banner} - Recompiled Function Dispatch Table"),
        format!(" * Maps {n} Xbox VAs to translated function pointers."),
        " * Auto-generated by tools/recomp".into(),
        " */".into(),
        "".into(),
        "#define RECOMP_DISPATCH_H".into(),
        format!("#include \"{header_name}\""),
        "#include <stddef.h>".into(),
        "#include <stdlib.h>".into(),
        "".into(),
        "/* Generic function pointer type */".into(),
        "typedef void (*recomp_func_t)(void);".into(),
        "".into(),
        "typedef struct {".into(),
        "    uint32_t xbox_va;".into(),
        "    recomp_func_t func;".into(),
        "} recomp_entry_t;".into(),
        "".into(),
        "static const recomp_entry_t g_recomp_table[] = {".into(),
    ];
    for (addr, name) in t {
        l.push(format!("    {{ 0x{addr:08X}u, (recomp_func_t){name} }},"));
    }
    let flat_base = t.iter().map(|e| e.0).min().unwrap_or(0);
    let flat_span: u64 = if n > 0 { (t.iter().map(|e| e.0).max().unwrap() - flat_base) as u64 + 1 } else { 0 };
    let bits = (usize::BITS - n.leading_zeros()).max(1);
    l.push("};".into());
    l.push("".into());
    l.push(format!("static const size_t g_recomp_table_size = {n};"));
    for x in [
        "",
        "/* ----------------------------------------------------------------",
        " * Flat, directly-indexed dispatch.",
        " *",
        " * Microsoft's recompiler resolves an indirect branch with a single",
        " * `jmp qword ptr [r9 + r8*8]` -- one indexed load off a table keyed",
        " * by guest address, no compare and no miss path. This is that, in C.",
        " *",
        " * The binary search below is still here and still correct. It runs",
        " * ~log2(n) iterations per indirect call, which for this title is",
    ] {
        l.push(x.into());
    }
    l.push(format!(" * about {bits} branches every time the game calls through a"));
    for x in [
        " * vtable. The flat table turns that into a bounds check and a load.",
        " *",
        " * Costs 8 bytes per byte of guest code span. Allocated with calloc so",
        " * the untouched middle stays uncommitted rather than resident.",
        " *",
        " * recomp_dispatch_init() is optional by design: if it is never called,",
        " * or the allocation fails, recomp_lookup silently keeps using the",
        " * binary search. Nothing else in the program has to know. That is also",
        " * why this does not pre-fill manual overrides -- they cannot be",
        " * enumerated portably, so RECOMP_ICALL still consults",
        " * recomp_lookup_manual first and this only replaces the search it used",
        " * to fall through to. Behaviour is identical by construction.",
        " * ---------------------------------------------------------------- */",
        "",
    ] {
        l.push(x.into());
    }
    l.push(format!("static const uint32_t g_flat_base = 0x{flat_base:08X}u;"));
    l.push(format!("static const uint32_t g_flat_span = 0x{flat_span:08X}u;"));
    for x in [
        "static recomp_func_t *g_flat_table = NULL;",
        "",
        "int recomp_dispatch_init(void)",
        "{",
        "    size_t i;",
        "    if (g_flat_table) return 1;          /* already built */",
        "    if (!g_flat_span) return 0;",
        "    g_flat_table = (recomp_func_t *)calloc(g_flat_span,",
        "                                           sizeof(recomp_func_t));",
        "    if (!g_flat_table) return 0;         /* keep the binary search */",
        "    for (i = 0; i < g_recomp_table_size; i++) {",
        "        g_flat_table[g_recomp_table[i].xbox_va - g_flat_base] =",
        "            g_recomp_table[i].func;",
        "    }",
        "    return 1;",
        "}",
        "",
        "size_t recomp_dispatch_flat_bytes(void)",
        "{",
        "    return g_flat_table ? (size_t)g_flat_span * sizeof(recomp_func_t) : 0;",
        "}",
        "",
        "/* Flat index when built, binary search otherwise. */",
        "recomp_func_t recomp_lookup(uint32_t xbox_va)",
        "{",
        "    size_t lo, hi;",
        "    if (g_flat_table) {",
        "        uint32_t off = xbox_va - g_flat_base;",
        "        /* Unsigned: a VA below the base wraps to a huge offset and is",
        "         * rejected by the same compare, so no separate lower bound. */",
        "        return (off < g_flat_span) ? g_flat_table[off] : NULL;",
        "    }",
        "    lo = 0; hi = g_recomp_table_size;",
        "    while (lo < hi) {",
        "        size_t mid = lo + (hi - lo) / 2;",
        "        if (g_recomp_table[mid].xbox_va < xbox_va)",
        "            lo = mid + 1;",
        "        else if (g_recomp_table[mid].xbox_va > xbox_va)",
        "            hi = mid;",
        "        else",
        "            return g_recomp_table[mid].func;",
        "    }",
        "    return NULL;",
        "}",
        "",
        "/* Get the number of registered functions */",
        "size_t recomp_get_count(void)",
        "{",
        "    return g_recomp_table_size;",
        "}",
        "",
        "/* Call all registered functions (for bulk testing) */",
        "size_t recomp_call_all(void)",
        "{",
        "    size_t i;",
        "    for (i = 0; i < g_recomp_table_size; i++) {",
        "        g_recomp_table[i].func();",
        "    }",
        "    return g_recomp_table_size;",
        "}",
        "",
    ] {
        l.push(x.into());
    }
    write_if_changed(Path::new(path), &l.join("\n"))?;
    Ok(())
}
