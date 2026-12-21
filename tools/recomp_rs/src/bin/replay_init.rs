//! Replays BatchTranslator.__init__ (discovery) from the real input files and
//! compares the resulting FunctionTranslator state with the recorded
//! `state_init` line of t9b/<game>.jsonl.
//!
//!   replay_init --t9b DIR --root DIR --game repo:game ...
//!
//! --root holds the game repositories and extracted/<game>/default.xbe;
//! --t9b the RECORD_TRANSLATE recordings, one <game>.jsonl each.
//!
//! Per game: every field equal, or its first differences (path, Python
//! value, Rust value), and the time discovery took. Exit 1 on any difference.

use recomp_rs::batch::{find_data_files, load_manual_protection, BatchArgs, BatchTranslator, DataFiles};
use recomp_rs::manual_scan;
use recomp_rs::xbeconfig::Config;
use serde_json::Value;
use std::io::{BufRead, BufReader};
use std::time::Instant;

fn short(v: &Value) -> String {
    let s = v.to_string();
    if s.len() > 240 { format!("{}...", &s[..240]) } else { s }
}

/// Collect up to `limit` differences between `a` (Python) and `b` (Rust).
fn diff(path: &str, a: &Value, b: &Value, out: &mut Vec<String>, count: &mut usize, limit: usize) {
    if a == b {
        return;
    }
    match (a, b) {
        (Value::Object(x), Value::Object(y)) => {
            for (k, xv) in x {
                match y.get(k) {
                    Some(yv) => diff(&format!("{path}.{k}"), xv, yv, out, count, limit),
                    None => {
                        *count += 1;
                        if out.len() < limit {
                            out.push(format!("{path}.{k}: python={} rust=<missing>", short(xv)));
                        }
                    }
                }
            }
            for (k, yv) in y {
                if !x.contains_key(k) {
                    *count += 1;
                    if out.len() < limit {
                        out.push(format!("{path}.{k}: python=<missing> rust={}", short(yv)));
                    }
                }
            }
        }
        (Value::Array(x), Value::Array(y)) if x.len() == y.len() => {
            for (i, (xv, yv)) in x.iter().zip(y).enumerate() {
                diff(&format!("{path}[{i}]"), xv, yv, out, count, limit);
            }
        }
        _ => {
            *count += 1;
            if out.len() < limit {
                out.push(format!("{path}: python={} rust={}", short(a), short(b)));
            }
        }
    }
}

fn main() {
    let mut games: Vec<String> = Vec::new();
    let mut t9b = String::new();
    let mut root = String::new();
    let mut show = 5usize;
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--game" => games.push(args.next().expect("--game repo:game")),
            "--t9b" => t9b = args.next().unwrap(),
            "--root" => root = args.next().unwrap(),
            "--show" => show = args.next().unwrap().parse().unwrap(),
            other => panic!("unknown argument {other}"),
        }
    }
    if t9b.is_empty() || root.is_empty() || games.is_empty() {
        eprintln!("usage: replay_init --t9b DIR --root DIR --game repo:game ...");
        std::process::exit(2);
    }
    let mut failed = false;
    for pair in &games {
        let (repo, game) = pair.split_once(':').expect("repo:game");
        let x = format!("{root}/{repo}/build/xr");
        let xbe = format!("{root}/extracted/{game}/default.xbe");
        let manual = format!("{root}/{repo}/src/recomp/recomp_manual.c");

        let mut config = Config::default();
        let data = std::fs::read(&xbe).expect("xbe");
        config.configure_from_xbe(&xbe, &data).expect("configure_from_xbe");
        drop(data);

        let t0 = Instant::now();
        let entry_hooks = manual_scan::entry_hooks(&manual);
        let (protected, _) = load_manual_protection(None, Some(&manual)).unwrap();
        let files = find_data_files(
            ".",
            Some(&format!("{x}/disasm")),
            Some(&format!("{x}/func_id")),
            Some(&format!("{x}/abi")),
            &DataFiles::default(),
        );
        let b = BatchTranslator::new(
            BatchArgs {
                xbe_path: xbe.clone(),
                func_json_path: files.functions.clone().expect("functions.json"),
                labels_json_path: files.labels.clone(),
                identified_json_path: files.identified.clone(),
                abi_json_path: files.abi.clone(),
                protected_function_starts: protected,
                back_edge_yield: true,
                split_functions: 1000,
                entry_hooks,
                ..Default::default()
            },
            &config,
        )
        .unwrap_or_else(|e| panic!("{game}: {e}"));
        let secs = t0.elapsed().as_secs_f64();
        let rust = b.state_json(&config);

        let f = std::fs::File::open(format!("{t9b}/{game}.jsonl")).expect("t9b file");
        let mut line = String::new();
        BufReader::new(f).read_line(&mut line).unwrap();
        let py: Value = serde_json::from_str(&line).unwrap();
        let py = &py["state_init"];

        println!("== {game} ({repo}): discovery {secs:.2}s");
        let (Value::Object(po), Value::Object(ro)) = (py, &rust) else { panic!("not objects") };
        let mut keys: Vec<&String> = po.keys().chain(ro.keys()).collect();
        keys.sort();
        keys.dedup();
        for k in keys {
            let (Some(p), Some(r)) = (po.get(k), ro.get(k)) else {
                println!("  {k}: DIFFERS (field only in {})", if po.contains_key(k) { "python" } else { "rust" });
                failed = true;
                continue;
            };
            // lifter's func_db/label_db/abi_db are the translator's own objects.
            let (p, r) = if k == "lifter" {
                let mut p = p.clone();
                for dup in ["func_db", "label_db", "abi_db"] {
                    p.as_object_mut().unwrap().remove(dup);
                }
                (p, r.clone())
            } else {
                (p.clone(), r.clone())
            };
            if p == r {
                println!("  {k}: equal");
                continue;
            }
            failed = true;
            let mut out = Vec::new();
            let mut n = 0;
            diff(k, &p, &r, &mut out, &mut n, show);
            println!("  {k}: DIFFERS ({n} differences)");
            for o in out {
                println!("      {o}");
            }
        }
    }
    if failed {
        std::process::exit(1);
    }
}
