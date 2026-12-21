//! Replays recorded function_split.py calls against the Rust port.
//!
//!   replay_split [--show N] <corpus.jsonl>...
//!
//! A corpus line is {"split": [code, max_lines], "out": [code, outcome]}.
//! Prints, per file, matches and differences grouped by the expected
//! outcome's first word, and the first N differences. Exit 1 on any difference.

use recomp_rs::function_split::split_function;
use serde::Deserialize;
use std::collections::BTreeMap;
use std::io::{BufRead, BufReader};
use std::panic::{catch_unwind, AssertUnwindSafe};

#[derive(Deserialize)]
struct Line {
    split: (String, i64),
    out: (String, String),
}

fn first_diff(a: &str, b: &str) -> String {
    let (mut x, mut y) = (a.split('\n'), b.split('\n'));
    let mut n = 1;
    loop {
        match (x.next(), y.next()) {
            (None, None) => return "(identical)".into(),
            (l, r) if l == r => n += 1,
            (l, r) => {
                return format!("line {n}:\n    python: {:?}\n    rust:   {:?}", l, r);
            }
        }
    }
}

fn main() {
    let mut show = 0usize;
    let mut files = Vec::new();
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        if a == "--show" {
            show = args.next().and_then(|s| s.parse().ok()).expect("--show N");
        } else {
            files.push(a);
        }
    }
    std::panic::set_hook(Box::new(|_| {}));
    let mut any = false;
    for path in files {
        let f = BufReader::new(std::fs::File::open(&path).expect("open corpus"));
        let mut stats: BTreeMap<String, (usize, usize)> = BTreeMap::new();
        let mut shown = 0;
        for (i, line) in f.lines().enumerate() {
            let line = line.unwrap();
            if line.trim().is_empty() {
                continue;
            }
            let l: Line = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{path}:{}: {e}", i + 1));
            let max_lines = l.split.1.max(0) as usize;
            let got = catch_unwind(AssertUnwindSafe(|| split_function(&l.split.0, max_lines)))
                .unwrap_or_else(|_| (String::new(), "panic".into()));
            let word = l.out.1.split(':').next().unwrap().to_string();
            let e = stats.entry(word).or_default();
            if got == l.out {
                e.0 += 1;
            } else {
                e.1 += 1;
                any = true;
                if shown < show {
                    shown += 1;
                    println!(
                        "{path}:{}: max_lines {}\n  outcome python {:?} rust {:?}\n  {}",
                        i + 1,
                        l.split.1,
                        l.out.1,
                        got.1,
                        first_diff(&l.out.0, &got.0)
                    );
                }
            }
        }
        println!("{path}");
        let (mut m, mut d) = (0, 0);
        for (w, (a, b)) in &stats {
            println!("  {w:<8} match {a:>7}  differ {b:>5}");
            m += a;
            d += b;
        }
        println!("  total    match {m:>7}  differ {d:>5}");
    }
    if any {
        std::process::exit(1);
    }
}
