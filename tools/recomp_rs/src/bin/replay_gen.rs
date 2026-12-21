//! Checks the gen/ writer: from a RECORD_TRANSLATE corpus (record.py),
//! loads the translator state at the first translate_function and the
//! batch's inputs, writes gen/ with gen_writer, and compares every file
//! byte for byte with the gen/ the Python wrote, and the stats with its
//! summary.json.
//!
//!   replay_gen [--toolkit DIR] [--out DIR] <corpus.jsonl>...

use recomp_rs::gen_writer::{translate_batch_split, BatchArgs};
use recomp_rs::translator::{FuncInfo, FunctionTranslator, StateRow};
use serde::Deserialize;
use std::collections::BTreeSet;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::time::Instant;

#[derive(Deserialize)]
struct Batch {
    funcs: Vec<(u32, FuncInfo)>,
    chunk_size: usize,
    header_name: String,
    prefix: String,
    manual: Vec<u32>,
    entry_stubs: bool,
    title: Option<String>,
    output_dir: String,
}

#[derive(Deserialize)]
struct BatchLine {
    batch_split: Batch,
}

#[derive(Deserialize)]
struct PreLine {
    state_pre: StateRow,
}

fn files_in(dir: &Path) -> BTreeSet<String> {
    std::fs::read_dir(dir)
        .map(|rd| rd.flatten().map(|e| e.file_name().to_string_lossy().to_string()).collect())
        .unwrap_or_default()
}

fn main() {
    let mut toolkit = PathBuf::from(".");
    let mut out_root = std::env::temp_dir().join("replay_gen");
    let mut corpora = Vec::new();
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--toolkit" => toolkit = PathBuf::from(args.next().unwrap()),
            "--out" => out_root = PathBuf::from(args.next().unwrap()),
            _ => corpora.push(a),
        }
    }
    let mut bad = 0;
    for f in &corpora {
        let t0 = Instant::now();
        let rd = BufReader::new(std::fs::File::open(f).unwrap_or_else(|e| panic!("{f}: {e}")));
        let (mut batch, mut pre) = (None, None);
        for line in rd.lines() {
            let line = line.unwrap();
            if line.starts_with("{\"batch_split\"") {
                batch = Some(serde_json::from_str::<BatchLine>(&line).unwrap().batch_split);
            } else if line.starts_with("{\"state_pre\"") {
                pre = Some(serde_json::from_str::<PreLine>(&line).unwrap().state_pre);
                break;
            }
        }
        let (batch, pre) = (batch.expect("no batch_split line"), pre.expect("no state_pre line"));
        let xbe = Rc::new(std::fs::read(&pre.config.xbe_path).unwrap());
        let mut ft = FunctionTranslator::from_state(pre, xbe);
        let t_load = t0.elapsed();
        let stem = Path::new(f).file_stem().unwrap().to_string_lossy().to_string();
        let out = out_root.join(&stem);
        let _ = std::fs::remove_dir_all(&out);
        let a = BatchArgs {
            chunk_size: batch.chunk_size,
            header_name: batch.header_name.clone(),
            prefix: batch.prefix.clone(),
            manual: batch.manual.iter().copied().collect(),
            entry_stubs: batch.entry_stubs,
            verbose: false,
            title: batch.title.clone(),
            game_name: None,
            toolkit_dir: toolkit.clone(),
        };
        let t1 = Instant::now();
        let stats = translate_batch_split(&mut ft, &batch.funcs, &out.to_string_lossy(), &a).unwrap();
        let t_gen = t1.elapsed();

        let reference = Path::new(&batch.output_dir);
        let (want, got) = (files_in(reference), files_in(&out));
        let mut diffs = Vec::new();
        for name in want.union(&got) {
            let (w, g) = (std::fs::read(reference.join(name)).ok(), std::fs::read(out.join(name)).ok());
            if w != g {
                diffs.push(match (w, g) {
                    (None, _) => format!("{name}: only in the Rust output"),
                    (_, None) => format!("{name}: missing from the Rust output"),
                    (Some(w), Some(g)) => {
                        let at = w.iter().zip(&g).position(|(a, b)| a != b).unwrap_or(w.len().min(g.len()));
                        let line = w[..at].iter().filter(|&&b| b == b'\n').count() + 1;
                        format!("{name}: differs at byte {at}, line {line} ({} vs {} bytes)", w.len(), g.len())
                    }
                });
            }
        }
        // summary.json, byte for byte once the gen/ directory is the reference's.
        let summary = reference.parent().unwrap().join("recomp").join("summary.json");
        let got_dir = out.join("recomp");
        let got_path = recomp_rs::gen_writer::write_summary(&stats, &got_dir.to_string_lossy()).unwrap();
        let got = std::fs::read_to_string(&got_path).unwrap().replace(
            &serde_json::to_string(&out.to_string_lossy()).unwrap().trim_matches('"').to_string(),
            // rec9.sh passes --gen-dir as <corpus dir>/<game>/gen.
            &serde_json::to_string(&format!("{}/{stem}/gen", f.rsplit_once('/').map_or(".", |p| p.0)))
                .unwrap()
                .trim_matches('"')
                .to_string(),
        );
        let stat_note = match std::fs::read_to_string(&summary) {
            Ok(want) if want == got => "summary.json identical".to_string(),
            Ok(_) => {
                diffs.push("summary.json differs".into());
                format!("summary.json DIFFERS ({})", got_path)
            }
            Err(_) => "no summary.json".into(),
        };
        println!(
            "{f}: {} files, {} differ; load {:.1}s, translate+write {:.1}s; {stat_note}",
            want.len(),
            diffs.len(),
            t_load.as_secs_f64(),
            t_gen.as_secs_f64()
        );
        for d in &diffs {
            println!("  {d}");
        }
        bad += diffs.len();
    }
    if bad > 0 {
        std::process::exit(1);
    }
}
