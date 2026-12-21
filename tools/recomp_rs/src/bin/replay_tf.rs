//! Replays recorded translator.py calls against the Rust FunctionTranslator.
//!
//!   replay_tf [--show N] [--limit N] [--only 0xADDR] <t9/game.jsonl>...
//!
//! A file is: line 1 {"state_pre": ...}, line 2 {"state_post": ...}, then one
//! {"tf": addr, "info": ..., "code": ...} per translate_function call, in
//! call order. Per file: the flag plan computed from state_pre against
//! state_post's, then every call on one translator loaded from state_post.
//! Exit status 1 on any difference.

use recomp_rs::translator::{FlagPlan, FuncInfo, FunctionTranslator, StateRow};
use serde::Deserialize;
use std::collections::HashSet;
use std::io::{BufRead, BufReader};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::rc::Rc;
use std::time::Instant;

#[derive(Deserialize)]
struct PreLine {
    state_pre: StateRow,
}
#[derive(Deserialize)]
struct PostLine {
    state_post: StateRow,
}
#[derive(Deserialize)]
struct CallLine {
    tf: u32,
    info: FuncInfo,
    code: Option<String>,
}

/// The first differing line (1-based) with context, for a difference report.
fn first_diff(py: &str, rs: &str) -> String {
    let a: Vec<&str> = py.split('\n').collect();
    let b: Vec<&str> = rs.split('\n').collect();
    let n = a.len().max(b.len());
    for i in 0..n {
        if a.get(i) != b.get(i) {
            let mut out = format!("first difference at line {}\n", i + 1);
            let lo = i.saturating_sub(2);
            for j in lo..i {
                out.push_str(&format!("      {:>5}  {}\n", j + 1, a[j]));
            }
            out.push_str(&format!("    python  {:>5}  {:?}\n", i + 1, a.get(i)));
            out.push_str(&format!("    rust    {:>5}  {:?}\n", i + 1, b.get(i)));
            for j in i + 1..(i + 3).min(n) {
                out.push_str(&format!("    py+     {:>5}  {:?}\n", j + 1, a.get(j)));
                out.push_str(&format!("    rs+     {:>5}  {:?}\n", j + 1, b.get(j)));
            }
            return out;
        }
    }
    "(identical)".into()
}

fn plan_eq(a: &FlagPlan, b: &FlagPlan) -> Vec<&'static str> {
    let mut bad = Vec::new();
    if a.reads_in != b.reads_in {
        bad.push("reads_in");
    }
    if a.passes_in != b.passes_in {
        bad.push("passes_in");
    }
    if a.ret_live != b.ret_live {
        bad.push("ret_live");
    }
    if a.live_after != b.live_after {
        bad.push("live_after");
    }
    bad
}

fn main() {
    let mut show = 3usize;
    let mut limit = usize::MAX;
    let mut only: Option<u32> = None;
    let mut files = Vec::new();
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--show" => show = args.next().and_then(|s| s.parse().ok()).expect("--show N"),
            "--limit" => limit = args.next().and_then(|s| s.parse().ok()).expect("--limit N"),
            "--only" => {
                let v = args.next().expect("--only 0xADDR");
                let v = v.trim_start_matches("0x").trim_start_matches("0X");
                only = Some(u32::from_str_radix(v, 16).expect("hex address"));
            }
            _ => files.push(a),
        }
    }
    std::panic::set_hook(Box::new(|_| {}));
    let mut failed = false;
    for path in &files {
        let t0 = Instant::now();
        let mut rd = BufReader::with_capacity(1 << 20, std::fs::File::open(path).unwrap_or_else(|e| panic!("{path}: {e}")));
        let mut line = String::new();
        rd.read_line(&mut line).unwrap();
        let pre: PreLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{path}:1: {e}"));
        let xbe_path = pre.state_pre.config.xbe_path.clone();
        assert!(pre.state_pre.config.xbe_matches, "{path}: the recorded XBE is not the translator's");
        let xbe = Rc::new(std::fs::read(&xbe_path).unwrap_or_else(|e| panic!("{xbe_path}: {e}")));
        line.clear();
        rd.read_line(&mut line).unwrap();
        let post: PostLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{path}:2: {e}"));
        let expected_plan = post.state_post._flag_plan.clone().expect("state_post has a flag plan");
        let expected = FlagPlan {
            reads_in: expected_plan.0.iter().copied().collect(),
            passes_in: expected_plan.1.iter().copied().collect(),
            ret_live: expected_plan.2.as_ref().map(|l| l.iter().copied().collect::<HashSet<u32>>()),
            live_after: expected_plan.3.iter().copied().collect(),
        };

        // Step 2: the flag plan from state_pre.
        let tp = Instant::now();
        let mut pre_tr = FunctionTranslator::from_state(pre.state_pre, xbe.clone());
        let got = catch_unwind(AssertUnwindSafe(|| pre_tr.flag_boundaries()));
        let plan_note = match got {
            Ok(p) => {
                let bad = plan_eq(&p, &expected);
                if bad.is_empty() {
                    format!("flag plan equal ({} reads_in, {} passes_in, {} live_after) in {:.1}s",
                        p.reads_in.len(), p.passes_in.len(), p.live_after.len(), tp.elapsed().as_secs_f64())
                } else {
                    failed = true;
                    format!("flag plan DIFFERS in {bad:?} (rust {}/{}/{:?}/{} vs python {}/{}/{:?}/{})",
                        p.reads_in.len(), p.passes_in.len(), p.ret_live.as_ref().map(|r| r.len()), p.live_after.len(),
                        expected.reads_in.len(), expected.passes_in.len(), expected.ret_live.as_ref().map(|r| r.len()), expected.live_after.len())
                }
            }
            Err(_) => {
                failed = true;
                "flag plan PANICKED".to_string()
            }
        };
        drop(pre_tr);
        println!("{path}: {plan_note}");

        // Step 3: every call, on a translator loaded from state_post.
        let mut tr = FunctionTranslator::from_state(post.state_post, xbe);
        let (mut ok, mut differ, mut panicked) = (0usize, 0usize, 0usize);
        let mut shown = 0usize;
        let mut seen = 0usize;
        loop {
            line.clear();
            if rd.read_line(&mut line).unwrap() == 0 {
                break;
            }
            if line.trim().is_empty() {
                continue;
            }
            let call: CallLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{path}: bad call line: {e}"));
            if only.is_some_and(|o| o != call.tf) {
                continue;
            }
            if seen >= limit {
                break;
            }
            seen += 1;
            let got = catch_unwind(AssertUnwindSafe(|| tr.translate_function(call.tf, &call.info)));
            match got {
                Ok(code) if code == call.code => ok += 1,
                Ok(code) => {
                    differ += 1;
                    if shown < show {
                        shown += 1;
                        println!("DIFFERENCE at 0x{:08X}", call.tf);
                        match (&call.code, &code) {
                            (Some(p), Some(r)) => print!("{}", first_diff(p, r)),
                            (p, r) => println!(
                                "    python: {}, rust: {}",
                                if p.is_some() { "code" } else { "None" },
                                if r.is_some() { "code" } else { "None" }
                            ),
                        }
                    }
                }
                Err(e) => {
                    panicked += 1;
                    if shown < show {
                        shown += 1;
                        let msg = e
                            .downcast_ref::<String>()
                            .cloned()
                            .or_else(|| e.downcast_ref::<&str>().map(|s| s.to_string()))
                            .unwrap_or_default();
                        println!("PANIC at 0x{:08X}: {msg}", call.tf);
                    }
                }
            }
        }
        if differ > 0 || panicked > 0 {
            failed = true;
        }
        println!(
            "{path}: functions match {ok}, differ {differ}, panicked {panicked}; {:.1}s total",
            t0.elapsed().as_secs_f64()
        );
    }
    if failed {
        std::process::exit(1);
    }
}
