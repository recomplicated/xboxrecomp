//! Replays recorded lifter.py calls against the Rust lifter.
//!
//!   replay [--only m1,m2] [--show N] <corpus.jsonl>...
//!
//! A corpus line is one lift_instruction call (the instruction, the lifter
//! state its key holds, the Python's statements), or a "ctx" or "fn" line
//! that sets the title's tables or a function's state for the control-flow
//! calls ("ctl") after it (see record.py). Prints, per
//! mnemonic, how many calls match, differ, or reach a handler not ported
//! yet, and the first N differences of each mnemonic. Exit status 1 when any
//! call differs.

use recomp_rs::ctx::{FnRow, TitleCtx, TitleCtxRow};
use recomp_rs::block::{lift_basic_block, oracle_insert};
use recomp_rs::cond::make_condition;
use recomp_rs::insn::{Insn, Operand};
use recomp_rs::lifter::Lifter;
use serde::Deserialize;
use std::collections::{BTreeMap, HashMap};
use std::io::{BufRead, BufReader};
use std::rc::Rc;

#[derive(Deserialize)]
struct CtxLine {
    ctx: TitleCtxRow,
}

#[derive(Deserialize)]
struct FnLine {
    #[serde(rename = "fn")]
    f: FnRow,
}

/// One _make_condition call: (jcc, setter, ops) -> (expr, desc) or None.
#[derive(Deserialize)]
struct CondLine {
    cond: (String, Option<String>, Vec<Operand>),
    out: Option<(String, String)>,
}

#[derive(Deserialize)]
struct BlockIn {
    start: u32,
    insns: Vec<Insn>,
    flag_in: Option<(String, Vec<Operand>)>,
}

/// One lift_basic_block call, lifted with the last ctx and fn lines' state.
#[derive(Deserialize)]
struct BlockLine {
    block: BlockIn,
    out: Vec<String>,
    flag_out: Option<(String, Vec<Operand>)>,
}

#[derive(Deserialize)]
struct State {
    needs_cf: bool,
    publishes_ebp: bool,
}

#[derive(Deserialize)]
struct Record {
    insn: Insn,
    state: State,
    out: Vec<String>,
    #[serde(default)]
    conflict: bool,
    /// A control-flow call: lifted with the last ctx and fn lines' state.
    #[serde(default)]
    ctl: bool,
}

#[derive(Default)]
struct Tally {
    pass: u64,
    fail: u64,
    unported: u64,
    conflict: u64,
}

fn main() {
    let mut only: Option<Vec<String>> = None;
    let mut show = 3usize;
    let mut oracle = false;
    let mut files = Vec::new();
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--only" => only = Some(args.next().unwrap().split(',').map(String::from).collect()),
            "--show" => show = args.next().unwrap().parse().unwrap(),
            // Blocks read the recorded _make_condition results, not cond.rs.
            "--oracle" => oracle = true,
            _ => files.push(a),
        }
    }
    let mut tally: BTreeMap<String, Tally> = BTreeMap::new();
    let mut shown: BTreeMap<String, usize> = BTreeMap::new();
    let mut xbes: HashMap<String, Rc<Vec<u8>>> = HashMap::new();
    for f in &files {
        // The lifter control-flow calls go through: the title's tables and
        // the current function's state persist from line to line.
        let mut cl = Lifter::default();
        let rd = BufReader::new(std::fs::File::open(f).unwrap_or_else(|e| panic!("{f}: {e}")));
        for (n, line) in rd.lines().enumerate() {
            let line = line.unwrap();
            if line.starts_with("{\"ctx\"") {
                let c: CtxLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
                let mut load = |p: &str| {
                    xbes.entry(p.to_string())
                        .or_insert_with(|| Rc::new(std::fs::read(p).unwrap_or_else(|e| panic!("{p}: {e}"))))
                        .clone()
                };
                cl = Lifter { ctx: Rc::new(TitleCtx::from_row(c.ctx, &mut load)), ..Default::default() };
                continue;
            }
            if line.starts_with("{\"fn\"") {
                let fl: FnLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
                cl.set_function(&fl.f);
                continue;
            }
            if line.starts_with("{\"cond\"") {
                let c: CondLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
                let (jcc, setter, ops) = &c.cond;
                if oracle {
                    if let Some(s) = setter {
                        oracle_insert(jcc, s, ops, c.out.clone());
                    }
                }
                let key = format!("cond {}", setter.as_deref().unwrap_or("<None>"));
                if only.as_ref().is_some_and(|o| !o.contains(&key) && !o.iter().any(|x| x == "cond")) {
                    continue;
                }
                let t = tally.entry(key.clone()).or_default();
                let Some(setter) = setter else {
                    t.unported += 1;
                    continue;
                };
                let got = make_condition(jcc, setter, ops);
                if got == c.out {
                    t.pass += 1;
                } else {
                    t.fail += 1;
                    let s = shown.entry(key.clone()).or_default();
                    if *s < show {
                        *s += 1;
                        println!("MISMATCH {key} {jcc} in {f}:{}", n + 1);
                        println!("  ops:    {ops:?}");
                        println!("  python: {:?}", c.out);
                        println!("  rust:   {got:?}");
                    }
                }
                continue;
            }
            if line.starts_with("{\"block\"") {
                let key = "block".to_string();
                if only.as_ref().is_some_and(|o| !o.contains(&key)) {
                    continue;
                }
                let b: BlockLine = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
                let (got, got_flags) = lift_basic_block(&mut cl, &b.block.insns, b.block.flag_in.clone());
                let t = tally.entry(key.clone()).or_default();
                let flags_eq = format!("{got_flags:?}") == format!("{:?}", b.flag_out);
                if got == b.out && flags_eq {
                    t.pass += 1;
                } else {
                    t.fail += 1;
                    let s = shown.entry(key.clone()).or_default();
                    if *s < show {
                        *s += 1;
                        println!("MISMATCH block 0x{:08X} in {f}:{}", b.block.start, n + 1);
                        if let Some(k) = (0..got.len().max(b.out.len())).find(|&k| got.get(k) != b.out.get(k)) {
                            println!("  line {k} of {}/{}", b.out.len(), got.len());
                            println!("  python: {:?}", b.out.get(k));
                            println!("  rust:   {:?}", got.get(k));
                        }
                        if !flags_eq {
                            println!("  flags python: {:?}", b.flag_out);
                            println!("  flags rust:   {got_flags:?}");
                        }
                    }
                }
                continue;
            }
            let r: Record = serde_json::from_str(&line).unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
            let m = r.insn.mnemonic.clone();
            if let Some(o) = &only {
                if !o.contains(&m) {
                    continue;
                }
            }
            let t = tally.entry(m.clone()).or_default();
            // A conflict line carries its address, so it is checked like any
            // other; the column only counts how many there were.
            if r.conflict {
                t.conflict += 1;
            }
            let got = if r.ctl {
                cl.needs_cf = r.state.needs_cf;
                cl.publishes_ebp = r.state.publishes_ebp;
                cl.lift_instruction(&r.insn)
            } else {
                let mut l = Lifter { needs_cf: r.state.needs_cf, publishes_ebp: r.state.publishes_ebp, ..Default::default() };
                l.lift_instruction(&r.insn)
            };
            match got {
                None => t.unported += 1,
                Some(got) if got == r.out => t.pass += 1,
                Some(got) => {
                    t.fail += 1;
                    let s = shown.entry(m.clone()).or_default();
                    if *s < show {
                        *s += 1;
                        println!("MISMATCH {m} {} (needs_cf={}) in {f}:{}", r.insn.op_str, r.state.needs_cf, n + 1);
                        println!("  ops:    {:?}", r.insn.operands);
                        println!("  python: {:?}", r.out);
                        println!("  rust:   {:?}", got);
                    }
                }
            }
        }
    }
    let (mut p, mut x, mut u, mut c) = (0, 0, 0, 0);
    println!("{:<14} {:>9} {:>9} {:>11} {:>9}", "mnemonic", "match", "differ", "not ported", "conflict");
    for (m, t) in &tally {
        p += t.pass;
        x += t.fail;
        u += t.unported;
        c += t.conflict;
        if t.pass + t.fail > 0 || only.is_some() {
            println!("{m:<14} {:>9} {:>9} {:>11} {:>9}", t.pass, t.fail, t.unported, t.conflict);
        }
    }
    println!("{:<14} {p:>9} {x:>9} {u:>11} {c:>9}", "TOTAL");
    if x > 0 || u > 0 {
        std::process::exit(1);
    }
}
