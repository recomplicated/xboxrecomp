//! tools/recomp/__main__.py's main(), for the split mode the games use
//! (`--split N`). The other modes (-f, --header, --list-categories, the
//! single-file batch) are not ported and stop with a message.

use crate::batch::{
    find_data_files, load_addrs, load_manual_protection, parse_force_returns, py_int_base, BatchArgs as InitArgs,
    BatchTranslator, DataFiles,
};
use crate::gen_writer::{translate_batch_split, write_summary, BatchArgs, Stats};
use crate::manual_scan;
use crate::translator::FuncInfo;
use crate::xbeconfig::Config;
use std::collections::{BTreeSet, HashSet};
use std::path::{Path, PathBuf};
use std::time::Instant;

#[derive(Default)]
struct Args {
    xbe_path: String,
    game_name: Option<String>,
    output_dir: Option<String>,
    category: Option<String>,
    game_only: bool,
    all: bool,
    max_funcs: Option<usize>,
    verbose: bool,
    split: Option<usize>,
    gen_dir: Option<String>,
    disasm_dir: Option<String>,
    func_id_dir: Option<String>,
    abi_dir: Option<String>,
    overrides: DataFiles,
    skip_binary_check: bool,
    icall_sites: Option<String>,
    manual_functions: Option<String>,
    exclude_manual: Option<String>,
    trace_functions: Option<String>,
    force_return: Vec<String>,
    coalesce_functions: Vec<String>,
    entry_stubs: bool,
    back_edge_yield: bool,
    split_functions: usize,
    seh_prolog: Option<String>,
    seh_epilog: Option<String>,
    toolkit_dir: Option<String>,
    function: Option<String>,
}

const USAGE: &str = "usage: xbrecomp <default.xbe> --split N [options as python -m tools.recomp]
       xbrecomp <default.xbe> -f ADDR[,ADDR...] [options]: those functions' C to stdout
  plus --toolkit-dir DIR: the toolkit checkout (templates/runtime/recomp_types.h,
  tools/recomp/output/icall_sites.json); default: the current directory";

fn parse(argv: &[String]) -> Result<Args, String> {
    let mut a = Args::default();
    let mut it = argv.iter().peekable();
    let mut positional = Vec::new();
    while let Some(arg) = it.next() {
        // --opt=value as argparse takes it.
        let (name, inline) = match arg.split_once('=') {
            Some((n, v)) if n.starts_with("--") => (n.to_string(), Some(v.to_string())),
            _ => (arg.clone(), None),
        };
        let mut val = |n: &str| -> Result<String, String> {
            if let Some(v) = inline.clone() {
                return Ok(v);
            }
            it.next().cloned().ok_or_else(|| format!("{n} needs a value"))
        };
        match name.as_str() {
            "--game-name" => a.game_name = Some(val(&name)?),
            "-o" | "--output-dir" => a.output_dir = Some(val(&name)?),
            "-c" | "--category" => a.category = Some(val(&name)?),
            "--game-only" => a.game_only = true,
            "--all" => a.all = true,
            "-n" | "--max-funcs" => a.max_funcs = Some(val(&name)?.parse().map_err(|_| "bad --max-funcs")?),
            "-v" | "--verbose" => a.verbose = true,
            "--split" => a.split = Some(val(&name)?.parse().map_err(|_| "bad --split")?),
            "--gen-dir" => a.gen_dir = Some(val(&name)?),
            "--disasm-dir" => a.disasm_dir = Some(val(&name)?),
            "--func-id-dir" => a.func_id_dir = Some(val(&name)?),
            "--abi-dir" => a.abi_dir = Some(val(&name)?),
            "--functions" => a.overrides.functions = Some(val(&name)?),
            "--labels" => a.overrides.labels = Some(val(&name)?),
            "--identified" => a.overrides.identified = Some(val(&name)?),
            "--abi" => a.overrides.abi = Some(val(&name)?),
            "--skip-binary-check" => a.skip_binary_check = true,
            "--icall-sites" => a.icall_sites = Some(val(&name)?),
            "--manual-functions" => a.manual_functions = Some(val(&name)?),
            "--exclude-manual" => {
                // nargs="?": a following option means the default file.
                let v = match &inline {
                    Some(v) => v.clone(),
                    None => match it.peek() {
                        Some(n) if !n.starts_with('-') && !positional.is_empty() => it.next().unwrap().clone(),
                        Some(n) if !n.starts_with('-') => it.next().unwrap().clone(),
                        _ => "src/game/recomp/recomp_manual.c".to_string(),
                    },
                };
                a.exclude_manual = Some(v);
            }
            "--trace-functions" => a.trace_functions = Some(val(&name)?),
            "--force-return" => a.force_return.push(val(&name)?),
            "--coalesce-functions" => a.coalesce_functions.push(val(&name)?),
            "--entry-stubs" => a.entry_stubs = true,
            "--back-edge-yield" => a.back_edge_yield = true,
            "--split-functions" => {
                a.split_functions = val(&name)?.parse().map_err(|_| "bad --split-functions")?
            }
            "--seh-prolog" => a.seh_prolog = Some(val(&name)?),
            "--seh-epilog" => a.seh_epilog = Some(val(&name)?),
            "--toolkit-dir" => a.toolkit_dir = Some(val(&name)?),
            "-f" | "--function" => a.function = Some(val(&name)?),
            "--header" | "--list-categories" => {
                return Err(format!("{name} is not ported to the Rust translator; use python -m tools.recomp"))
            }
            "-h" | "--help" => return Err(USAGE.into()),
            s if s.starts_with('-') => return Err(format!("unknown option {s}\n{USAGE}")),
            _ => positional.push(arg.clone()),
        }
    }
    match positional.as_slice() {
        [x] => a.xbe_path = x.clone(),
        _ => return Err(USAGE.into()),
    }
    if a.split.is_none() && a.function.is_none() {
        return Err("only --split mode is ported to the Rust translator; use python -m tools.recomp".into());
    }
    Ok(a)
}

/// check_data_matches_binary.
fn check_data_matches_binary(xbe_path: &str, summary: Option<&str>) -> Result<(), String> {
    let Some(p) = summary else { return Ok(()) };
    let Ok(text) = std::fs::read_to_string(p) else { return Ok(()) };
    let Ok(v) = serde_json::from_str::<serde_json::Value>(&text) else { return Ok(()) };
    let Some(recorded) = v.get("binary").and_then(|b| b.as_str()).filter(|s| !s.is_empty()) else {
        return Ok(());
    };
    let base = |s: &str| s.rsplit(['/', '\\']).next().unwrap_or("").to_string();
    if base(recorded).to_lowercase() != base(xbe_path).to_lowercase() {
        return Err(format!(
            "ERROR: disassembly is for '{}' but you asked to recompile '{}'.\n       Re-run tools.disasm on this binary, or point --disasm-dir at the matching output.",
            base(recorded),
            base(xbe_path)
        ));
    }
    Ok(())
}

fn report(stats: &Stats) {
    let u = &stats.unimplemented;
    if !u.is_empty() {
        let total: usize = u.values().map(Vec::len).sum();
        eprintln!(
            "{total} instruction(s) unimplemented, emitted as RECOMP_UNIMPL runtime calls ({} distinct mnemonics):",
            u.len()
        );
        let mut ranked: Vec<_> = u.iter().collect();
        ranked.sort_by(|a, b| b.1.len().cmp(&a.1.len()).then(a.0.cmp(b.0)));
        for (m, addrs) in ranked.iter().take(20) {
            eprintln!("    {:6}  {:<12} e.g. 0x{:08X}", addrs.len(), m, addrs.iter().min().unwrap());
        }
        if ranked.len() > 20 {
            eprintln!("    ... and {} more", ranked.len() - 20);
        }
    }
    let rep = &stats.function_split;
    if !rep.is_empty() {
        let mut whole: Vec<_> = rep.iter().filter(|(k, _)| k.starts_with("whole")).collect();
        whole.sort();
        let whole = whole.iter().map(|(k, n)| format!("{n} {}", &k["whole ".len()..])).collect::<Vec<_>>().join(", ");
        let g = |k: &str| rep.get(k).copied().unwrap_or(0);
        eprintln!(
            "Split {} functions into {} chunks ({} jumps between chunks){}",
            g("split"),
            g("chunks"),
            g("cross_jumps"),
            if whole.is_empty() { String::new() } else { format!("; left whole: {whole}") }
        );
    }
}

/// Run the translator; the process exit code.
pub fn main_with(argv: &[String]) -> i32 {
    match run(argv) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("{e}");
            1
        }
    }
}

fn run(argv: &[String]) -> Result<(), String> {
    let a = parse(argv)?;
    let toolkit = PathBuf::from(a.toolkit_dir.clone().unwrap_or_else(|| ".".into()));
    let entry_hooks: BTreeSet<u32> =
        a.exclude_manual.as_deref().map(manual_scan::entry_hooks).unwrap_or_default().into_iter().collect();
    let (protected, scan_result) = load_manual_protection(a.manual_functions.as_deref(), a.exclude_manual.as_deref())?;

    let mut config = Config::default();
    if let Some(g) = &a.game_name {
        config.set_game_name(g);
    }
    let tools_dir = toolkit.join("tools");
    let files = find_data_files(
        &tools_dir.to_string_lossy(),
        a.disasm_dir.as_deref(),
        a.func_id_dir.as_deref(),
        a.abi_dir.as_deref(),
        &a.overrides,
    );
    let Some(functions) = files.functions.clone() else {
        return Err("ERROR: functions.json not found. Run the disassembler first.".into());
    };
    if !a.skip_binary_check {
        check_data_matches_binary(&a.xbe_path, files.summary.as_deref())?;
    }
    let data = std::fs::read(&a.xbe_path).map_err(|e| format!("ERROR: could not read section layout from {}: {e}", a.xbe_path))?;
    config
        .configure_from_xbe(&a.xbe_path, &data)
        .map_err(|e| format!("ERROR: could not read section layout from {}: {e}", a.xbe_path))?;
    drop(data);

    eprintln!("Loading data files...");
    let t0 = Instant::now();
    let hex = |s: &Option<String>| -> Result<Option<u32>, String> {
        s.as_deref().map(|v| py_int_base(v, 16).map(|x| x as u32).ok_or(format!("bad address {v}"))).transpose()
    };
    let icall_default = tools_dir.join("recomp").join("output").join("icall_sites.json");
    let mut b = BatchTranslator::new(
        InitArgs {
            xbe_path: a.xbe_path.clone(),
            func_json_path: functions,
            labels_json_path: files.labels.clone(),
            identified_json_path: files.identified.clone(),
            abi_json_path: files.abi.clone(),
            seh_prolog: hex(&a.seh_prolog)?,
            seh_epilog: hex(&a.seh_epilog)?,
            trace_functions: load_addrs(a.trace_functions.as_deref())?,
            force_returns: parse_force_returns(&a.force_return)?,
            coalesce_json_paths: a.coalesce_functions.clone(),
            protected_function_starts: protected,
            icall_sites_json_path: Some(
                a.icall_sites.clone().unwrap_or_else(|| icall_default.to_string_lossy().to_string()),
            ),
            back_edge_yield: a.back_edge_yield,
            entry_stubs: a.entry_stubs,
            split_functions: a.split_functions,
            entry_hooks,
        },
        &config,
    )?;
    let t = &b.translator;
    eprintln!(
        "Loaded {} functions, {} labels, {} classifications, {} ABI entries in {:.1}s",
        t.func_db.len(),
        t.lifter.ctx.label_db.len(),
        t.classification_db.len(),
        t.abi_db.len(),
        t0.elapsed().as_secs_f64()
    );

    // Single function mode: the C of each address, as print() writes it.
    if let Some(list) = &a.function {
        use std::io::Write;
        let mut out = std::io::stdout().lock();
        for item in list.split(',').filter(|s| !s.trim().is_empty()) {
            let addr = py_int_base(item.trim(), 16).ok_or(format!("bad address {item}"))? as u32;
            let t = &mut b.translator;
            let code = t.func_index.get(&addr).map(|&i| t.func_db[i].1.clone()).and_then(|info| {
                t.translate_function(addr, &info)
            });
            match code.filter(|c| !c.is_empty()) {
                Some(c) => {
                    let text = format!("{c}\n");
                    let text = if cfg!(windows) { text.replace('\n', "\r\n") } else { text };
                    out.write_all(text.as_bytes()).map_err(|e| e.to_string())?;
                }
                None => return Err(format!("ERROR: Could not translate function at 0x{addr:08X}")),
            }
        }
        return Ok(());
    }

    let t0 = Instant::now();
    let game_cats: HashSet<&str> = ["game_engine", "game_vtable", "unknown"].into();
    let cats: Option<HashSet<&str>> = if let Some(c) = &a.category {
        Some([c.as_str()].into())
    } else if a.game_only || !a.all {
        Some(game_cats)
    } else {
        None
    };
    // get_functions_by_category: addresses only; the entries are read after
    // the name pinning below, as the Python's shared dicts would show it.
    let mut order: Vec<u32> = {
        let t = &b.translator;
        let mut v: Vec<u32> = t
            .func_db
            .iter()
            .map(|(addr, _)| *addr)
            .filter(|addr| !t.owned_function_starts.contains(addr))
            .filter(|addr| {
                let cat = t.classification_db.get(addr).and_then(|c| c.category.as_deref()).unwrap_or("unknown");
                cats.as_ref().is_none_or(|c| c.contains(cat))
            })
            .collect();
        v.sort();
        v
    };
    eprintln!("\nTranslating {} functions...", order.len());
    if let Some(n) = a.max_funcs.filter(|&n| n > 0) {
        order.truncate(n);
    }

    let mut manual: HashSet<u32> = HashSet::new();
    if a.manual_functions.is_some() {
        return Err("--manual-functions with --split is not ported to the Rust translator yet".into());
    }
    if let (Some(path), Some((skip, wrap, referenced))) = (&a.exclude_manual, &scan_result) {
        let t = &mut b.translator;
        let known: HashSet<u32> = t.func_db.iter().map(|(a, _)| *a).collect();
        let set_name = |t: &mut crate::translator::FunctionTranslator, addr: u32, f: &dyn Fn(&mut FuncInfo)| {
            let i = t.func_index[&addr];
            f(&mut t.func_db[i].1);
        };
        let mut pinned = 0;
        for &addr in referenced.iter().filter(|x| known.contains(x) && !wrap.contains(x)) {
            let plain = format!("sub_{addr:08X}");
            let i = t.func_index[&addr];
            if t.func_db[i].1.name.as_deref() != Some(plain.as_str()) {
                set_name(t, addr, &|info| info.name = Some(plain.clone()));
                pinned += 1;
            }
        }
        // _wrap_generated_bodies.
        let wrapped: BTreeSet<u32> = wrap.iter().copied().filter(|x| known.contains(x)).collect();
        for &addr in &wrapped {
            set_name(t, addr, &|info| {
                info.name = Some(format!("sub_{addr:08X}_gen"));
                info.wrapper_name = Some(format!("sub_{addr:08X}"));
            });
        }
        let listed: HashSet<u32> = order.iter().copied().collect();
        for &addr in &wrapped {
            if !listed.contains(&addr) && !t.owned_function_starts.contains(&addr) {
                order.push(addr);
            }
        }
        manual.retain(|x| !wrapped.contains(x));
        let newly: Vec<u32> =
            skip.iter().copied().filter(|x| !wrap.contains(x) && known.contains(x) && !manual.contains(x)).collect();
        manual.extend(&newly);
        eprintln!(
            "Excluding {} functions defined in {path}{}{}",
            newly.len(),
            if pinned > 0 { format!("; {pinned} pinned to sub_ names") } else { String::new() },
            if !wrap.is_empty() { format!("; {} wrapped as sub_X_gen", wrapped.len()) } else { String::new() }
        );
        b.refresh_ctx();
    }

    let func_list: Vec<(u32, FuncInfo)> = {
        let t = &b.translator;
        order.iter().map(|addr| (*addr, t.func_db[t.func_index[addr]].1.clone())).collect()
    };
    let gen_dir = a.gen_dir.clone().unwrap_or_else(|| "src/game/recomp/gen".into());
    let args = BatchArgs {
        chunk_size: a.split.unwrap(),
        header_name: "recomp_funcs.h".into(),
        prefix: "recomp".into(),
        manual,
        entry_stubs: a.entry_stubs,
        verbose: a.verbose,
        title: Some(b.title.clone()),
        game_name: a.game_name.clone().filter(|g| !g.is_empty()),
        toolkit_dir: toolkit.clone(),
    };
    let stats = translate_batch_split(&mut b.translator, &func_list, &gen_dir, &args).map_err(|e| e.to_string())?;
    eprintln!("\n=== Split Translation Complete ({:.1}s) ===", t0.elapsed().as_secs_f64());
    eprintln!(
        "{}/{} functions ({} failed), {} lines of C, {} source files",
        stats.translated, stats.total, stats.failed, stats.total_lines, stats.num_chunks
    );
    if stats.unresolved_stubs > 0 {
        eprintln!(
            "{} unresolved call targets stubbed (addresses called but not detected as functions)",
            stats.unresolved_stubs
        );
    }
    report(&stats);
    for f in &stats.files {
        eprintln!("  {f}");
    }
    let out_dir = a.output_dir.clone().unwrap_or_else(|| toolkit.join("tools/recomp/output").to_string_lossy().into());
    let path = write_summary(&stats, &out_dir).map_err(|e| e.to_string())?;
    eprintln!("\nSummary: {path}");
    let _ = Path::new(&path);
    Ok(())
}
