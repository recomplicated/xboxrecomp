//! Replays recorded disasm.py calls against the Rust decoder.
//!
//!   replay_dis [--show N] <corpus.jsonl>...
//!
//! A line is {"dis": method, "args": {...}, "out": ...}: disassemble_function,
//! scan_function and disassemble_cfg give an instruction list; build_basic_blocks
//! gives [[start, [addresses], successors], ...]. Prints, per method, how many
//! calls match or differ and the first N differences. Exit 1 on any difference.

use recomp_rs::decode::{Disassembler, build_basic_blocks};
use recomp_rs::insn::{Insn, Operand};
use serde::Deserialize;
use std::collections::{BTreeMap, HashSet};
use std::io::{BufRead, BufReader};

#[derive(Deserialize, Default)]
#[serde(default)]
struct Args {
    bytes: String,
    len: usize,
    start: u32,
    end: u32,
    resync: Vec<u32>,
    entry_points: Vec<u32>,
    stop_addresses: Vec<u32>,
    stop_mnemonics: Vec<String>,
    extra_leaders: Vec<u32>,
    insns: Vec<Insn>,
}

#[derive(Deserialize)]
struct Line {
    dis: String,
    args: Args,
    out: serde_json::Value,
}

fn op_diff(a: &Operand, b: &Operand) -> Option<String> {
    macro_rules! chk {
        ($f:ident) => {
            if a.$f != b.$f {
                return Some(format!(concat!(stringify!($f), " {:?} vs {:?}"), a.$f, b.$f));
            }
        };
    }
    chk!(ty);
    chk!(reg);
    chk!(imm);
    chk!(mem_base);
    chk!(mem_index);
    chk!(mem_scale);
    chk!(mem_disp);
    chk!(mem_size);
    chk!(mem_seg);
    None
}

/// The first difference between a Rust and a recorded instruction.
fn insn_diff(r: &Insn, p: &Insn) -> Option<String> {
    macro_rules! chk {
        ($f:ident) => {
            if r.$f != p.$f {
                return Some(format!(concat!(stringify!($f), ": rust {:?} python {:?}"), r.$f, p.$f));
            }
        };
    }
    chk!(address);
    chk!(size);
    chk!(mnemonic);
    chk!(op_str);
    chk!(bytes_hex);
    chk!(lock);
    chk!(call_target);
    chk!(jump_target);
    chk!(groups);
    chk!(memory_refs);
    chk!(imm_values);
    chk!(regs_written);
    if r.operands.len() != p.operands.len() {
        return Some(format!("ops count: rust {} python {}", r.operands.len(), p.operands.len()));
    }
    for (i, (a, b)) in r.operands.iter().zip(&p.operands).enumerate() {
        if let Some(d) = op_diff(a, b) {
            return Some(format!("op {i} {d} (rust first)"));
        }
    }
    None
}

fn list_diff(r: &[Insn], p: &[Insn]) -> Option<String> {
    for (i, (a, b)) in r.iter().zip(p).enumerate() {
        if let Some(d) = insn_diff(a, b) {
            return Some(format!("insn {i} @{:#x}: {d}", b.address));
        }
    }
    if r.len() != p.len() {
        return Some(format!("count: rust {} python {}", r.len(), p.len()));
    }
    None
}

fn check(dis: &Disassembler, l: Line) -> Option<String> {
    let a = &l.args;
    let raw = hex_bytes(&a.bytes);
    // The recorded bytes are the first min(len, size+15) of the buffer; the
    // size check reads the same either way.
    debug_assert!(raw.len() <= a.len);
    match l.dis.as_str() {
        "disassemble_function" | "scan_function" | "disassemble_cfg" => {
            let want: Vec<Insn> = serde_json::from_value(l.out).expect("out");
            let got = match l.dis.as_str() {
                "disassemble_function" => dis.disassemble_function(&raw, a.start, a.end, &a.resync),
                "scan_function" => dis.scan_function(&raw, a.start, a.end),
                _ => {
                    let sa: HashSet<u32> = a.stop_addresses.iter().copied().collect();
                    let sm: HashSet<String> = a.stop_mnemonics.iter().cloned().collect();
                    dis.disassemble_cfg(&raw, a.start, a.end, &a.entry_points, &sa, &sm)
                }
            };
            list_diff(&got, &want)
        }
        "build_basic_blocks" => {
            let want: Vec<(u32, Vec<u32>, Vec<u32>)> = serde_json::from_value(l.out).expect("out");
            let sm: HashSet<String> = a.stop_mnemonics.iter().cloned().collect();
            let got = build_basic_blocks(&a.insns, a.start, a.end, &a.extra_leaders, &sm);
            let got: Vec<(u32, Vec<u32>, Vec<u32>)> = got
                .into_iter()
                .map(|b| (b.start, b.instructions.iter().map(|i| i.address).collect(), b.successors))
                .collect();
            if got == want {
                None
            } else {
                let i = got.iter().zip(&want).position(|(g, w)| g != w);
                Some(match i {
                    Some(i) => format!("block {i}: rust {:?} python {:?}", got[i], want[i]),
                    None => format!("block count: rust {} python {}", got.len(), want.len()),
                })
            }
        }
        other => Some(format!("unknown method {other}")),
    }
}

fn main() {
    let mut show = 3usize;
    let mut files = Vec::new();
    let mut it = std::env::args().skip(1);
    while let Some(a) = it.next() {
        if a == "--show" {
            show = it.next().expect("--show N").parse().expect("N");
        } else {
            files.push(a);
        }
    }
    let dis = Disassembler::new();
    let mut failed = false;
    for f in files {
        let mut stats: BTreeMap<String, (u64, u64)> = BTreeMap::new();
        let mut shown: BTreeMap<String, usize> = BTreeMap::new();
        let rd = BufReader::with_capacity(1 << 20, std::fs::File::open(&f).expect("open"));
        for (n, line) in rd.lines().enumerate() {
            let line = line.expect("read");
            if line.trim().is_empty() {
                continue;
            }
            let l: Line = serde_json::from_str(&line)
                .unwrap_or_else(|e| panic!("{f}:{}: {e}", n + 1));
            let method = l.dis.clone();
            let (a, s, e) = (l.args.start, l.args.end, l.args.len);
            let d = check(&dis, l);
            let st = stats.entry(method.clone()).or_default();
            match d {
                None => st.0 += 1,
                Some(d) => {
                    st.1 += 1;
                    failed = true;
                    let c = shown.entry(method.clone()).or_default();
                    if *c < show {
                        *c += 1;
                        println!("{f}:{} {method} start={a:#x} end={s:#x} len={e}: {d}", n + 1);
                    }
                }
            }
        }
        println!("== {f}");
        for (m, (ok, bad)) in &stats {
            println!("{m:24} match {ok:9}  differ {bad:9}");
        }
    }
    if failed {
        std::process::exit(1);
    }
}

fn hex_bytes(s: &str) -> Vec<u8> {
    (0..s.len() / 2).map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).expect("hex")).collect()
}
