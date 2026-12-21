//! tools/disasm/__main__.py and disasm.py: the options and the phases.

use super::engine::Engine;
use super::functions::{Detector, SEED};
use super::image::{Image, Section, path_str};
use super::labels::{Labels, extract_strings};
use super::output::{Results, kib, sorted, thousands};
use super::xrefs::XRefs;
use serde_json::Value;
use std::collections::{BTreeSet, HashSet};
use std::io::Write as _;
use std::path::Path;
use std::time::Instant;

const USAGE: &str = "usage: xbdisasm <default.xbe> --analysis-json JSON [options as python -m tools.disasm]
  -o, --output-dir DIR        where the results go (required, unless --stats-only)
  --seed-functions JSON       more function entry points; may be given again
  --extra-sections A,B        sections to treat as code too
  --text-only                 only the .text section
  --skip-library-immediates   an immediate in a library section names no .text function
  --stats-only                print the statistics, write nothing
  -v, --verbose               print each phase
  --force                     accepted; nothing is cached, every run does all the work";

#[derive(Default)]
struct Args {
    xbe: String,
    analysis_json: String,
    output_dir: String,
    seeds: Vec<String>,
    extra_sections: Vec<String>,
    text_only: bool,
    stats_only: bool,
    verbose: bool,
    skip_library_immediates: bool,
}

fn parse(argv: &[String]) -> Result<Args, String> {
    let mut a = Args::default();
    let mut it = argv.iter();
    while let Some(arg) = it.next() {
        // --opt=value as argparse takes it.
        let (name, inline) = match arg.split_once('=') {
            Some((n, v)) if n.starts_with("--") => (n, Some(v.to_string())),
            _ => (arg.as_str(), None),
        };
        let mut value = || inline.clone().or_else(|| it.next().cloned()).ok_or(format!("{name} needs a value"));
        match name {
            "--analysis-json" => a.analysis_json = value()?,
            "-o" | "--output-dir" => a.output_dir = value()?,
            "--seed-functions" => a.seeds.push(value()?),
            "--extra-sections" => {
                a.extra_sections =
                    value()?.split(',').map(|s| s.trim().to_string()).filter(|s| !s.is_empty()).collect()
            }
            "--text-only" => a.text_only = true,
            "--stats-only" => a.stats_only = true,
            "-v" | "--verbose" => a.verbose = true,
            "--force" => {}
            "--skip-library-immediates" => a.skip_library_immediates = true,
            "-h" | "--help" => return Err(String::new()),
            _ if name.starts_with('-') => return Err(format!("unknown option {name}")),
            _ if a.xbe.is_empty() => a.xbe = arg.clone(),
            _ => return Err(format!("unexpected argument {arg}")),
        }
    }
    if a.xbe.is_empty() || a.analysis_json.is_empty() || a.output_dir.is_empty() && !a.stats_only {
        return Err("the XBE, --analysis-json and --output-dir are required".to_string());
    }
    Ok(a)
}

/// `main`; the exit status.
pub fn main_with(argv: &[String]) -> i32 {
    let args = match parse(argv) {
        Ok(a) => a,
        Err(e) if e.is_empty() => {
            println!("{USAGE}");
            return 0;
        }
        Err(e) => {
            eprintln!("{USAGE}\nxbdisasm: error: {e}");
            return 2;
        }
    };
    match run(&args) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("Error: {e}");
            1
        }
    }
}

/// The seed files' addresses.
#[derive(Default)]
struct Seeds {
    functions: BTreeSet<u32>,
    /// A run reached these.
    observed: HashSet<u32>,
    /// Never function starts.
    not_functions: HashSet<u32>,
}

impl Seeds {
    /// `_load_seed_functions`. How many addresses the file gives.
    fn load(&mut self, path: &str) -> Result<usize, String> {
        let text = std::fs::read(path).map_err(|e| format!("{path}: {e}"))?;
        let data: Value = serde_json::from_slice(&text).map_err(|e| format!("{path}: {e}"))?;
        let truthy = |v: Option<&Value>| match v {
            None | Some(Value::Null) | Some(Value::Bool(false)) => false,
            Some(Value::String(s)) => !s.is_empty(),
            Some(Value::Number(n)) => n.as_f64() != Some(0.0),
            Some(Value::Array(a)) => !a.is_empty(),
            Some(Value::Object(o)) => !o.is_empty(),
            Some(Value::Bool(true)) => true,
        };
        let mut n = 0;
        for entry in data.as_array().ok_or(format!("{path}: not a list"))? {
            let addr = match entry {
                Value::Object(o) if o.contains_key("start") => {
                    let start = o["start"].as_str().unwrap_or("").trim();
                    let digits = start.trim_start_matches("0x").trim_start_matches("0X");
                    let addr =
                        u32::from_str_radix(digits, 16).map_err(|_| format!("{path}: bad start {start:?}"))?;
                    if truthy(o.get("not_function")) {
                        self.not_functions.insert(addr);
                        continue;
                    }
                    let note = o.get("note").and_then(Value::as_str).unwrap_or("");
                    if truthy(o.get("observed")) || note.contains("observed at runtime") {
                        self.observed.insert(addr);
                    }
                    addr
                }
                Value::Number(v) => {
                    v.as_u64().and_then(|v| u32::try_from(v).ok()).ok_or(format!("{path}: bad address {v}"))?
                }
                _ => continue,
            };
            self.functions.insert(addr);
            n += 1;
        }
        Ok(n)
    }
}

/// `_get_target_sections`.
fn target_sections<'i>(args: &Args, image: &'i Image) -> Result<Vec<&'i Section>, String> {
    let mut sections = if args.text_only {
        vec![image.section(".text").ok_or("No .text section found")?]
    } else {
        image.code_sections()
    };
    let existing: HashSet<&str> = sections.iter().map(|s| s.name.as_str()).collect();
    for name in args.extra_sections.iter().filter(|n| !existing.contains(n.as_str())) {
        match image.section(name) {
            None => println!("  Warning: extra section '{name}' not found in XBE"),
            Some(s) if s.raw_size == 0 => println!("  Warning: extra section '{name}' has no raw data"),
            Some(s) => {
                println!(
                    "  Adding extra section '{name}' (VA=0x{:08X}, size={} bytes, executable={})",
                    s.virtual_addr,
                    s.raw_size,
                    if s.executable { "True" } else { "False" }
                );
                sections.push(s);
            }
        }
    }
    Ok(sections)
}

/// `Disassembler.run`.
fn run(args: &Args) -> Result<(), String> {
    let verbose = args.verbose;
    macro_rules! say { ($($x:tt)*) => { if verbose { println!($($x)*); } } }

    let mut seeds = Seeds::default();
    for path in &args.seeds {
        let before = seeds.not_functions.len();
        let n = seeds.load(path)?;
        say!("  Seed file {path}: {n} addresses, {} not-function", seeds.not_functions.len() - before);
    }

    let t_start = Instant::now();
    say!("Phase 1: Loading binary image...");
    let image = Image::load(&args.xbe, &args.analysis_json)?;
    say!("  Loaded: {}", image.filepath);
    say!("  Base: 0x{:08X}  Entry: 0x{:08X}", image.base_address, image.entry_point);
    say!("  Sections: {}  Kernel imports: {}", image.sections.len(), image.kernel_imports.len());
    let sections = target_sections(args, &image)?;
    say!("  Target sections: {}", sections.iter().map(|s| s.name.as_str()).collect::<Vec<_>>().join(", "));

    say!("\nPhase 2: Populating labels...");
    let mut labels = Labels::default();
    labels.populate(&image);
    say!("  Kernel import labels: {}", image.kernel_imports.len());
    let strings = extract_strings(&image);
    labels.add_strings(&strings);
    say!("  String labels: {}", strings.len());
    say!("  Total labels: {}", labels.0.len());

    say!("\nPhase 3: Linear sweep disassembly...");
    let mut engine = Engine::new(&image);
    let mut total = 0;
    for sec in &sections {
        let head = format!("  {}: 0x{:08X} ({} KB)...", sec.name, sec.virtual_addr, kib(sec.virtual_size));
        if verbose {
            print!("{head}");
        }
        let n = engine.linear_sweep(sec, |done, all| {
            if verbose {
                print!("\r{head} {}%", done * 100 / all);
                let _ = std::io::stdout().flush();
            }
        });
        total += n;
        say!("\r  {}: {} instructions", sec.name, thousands(n));
    }
    say!("  Total: {} instructions", thousands(total));
    let tables = engine.resync_jump_tables();
    say!("  Resynced past {} embedded jump table(s)", thousands(tables));

    say!("\nPhase 4: Building cross-references...");
    if verbose {
        let xrefs = XRefs::build(&engine);
        println!("  Total xrefs: {}", thousands(xrefs.all.len()));
        for (kind, n) in sorted(&xrefs.counts()) {
            println!("    {kind}: {}", thousands(n as usize));
        }
    }

    say!("\nPhase 5: Detecting functions...");
    let mut detector = Detector::new(&engine, &seeds.not_functions, args.skip_library_immediates);
    if !seeds.functions.is_empty() {
        // Measure the bodies before accepting a seed inside an instruction.
        detector.detect_all(&mut engine, &mut labels, &sections);
        let (mut realigned, mut mid_instruction) = (0, 0);
        let mut accepted = Vec::new();
        for &addr in &seeds.functions {
            if engine.covering(addr).is_some() {
                let unclaimed = detector.unclaimed(addr);
                if !(unclaimed || seeds.observed.contains(&addr) || engine.probes_as_prologue(addr)) {
                    mid_instruction += 1;
                    continue;
                }
                if engine.decode_at(addr, unclaimed) == 0 {
                    continue;
                }
                realigned += 1;
            } else if !engine.has(addr) && engine.decode_at(addr, false) != 0 {
                realigned += 1;
            }
            accepted.push(addr);
        }
        detector = Detector::new(&engine, &seeds.not_functions, args.skip_library_immediates);
        for addr in accepted {
            detector.add_candidate(addr, 0.95, SEED);
        }
        if realigned != 0 {
            println!("  Realigned {realigned} seeded address(es) the sweep stepped over");
        }
        if mid_instruction != 0 {
            println!("  Rejected {mid_instruction} seed(s) landing inside an already-decoded instruction");
        }
        say!("  Seeded {} function addresses", seeds.functions.len());
    }
    let count = detector.detect_all(&mut engine, &mut labels, &sections);
    let xrefs = XRefs::build(&engine);
    say!("  Total functions: {}", thousands(count));
    if verbose {
        for (method, n) in sorted(&detector.counts().0) {
            println!("    {method}: {}", thousands(n as usize));
        }
    }

    say!("\nPhase 6: Recursive descent validation...");
    if verbose {
        let mut starts = vec![image.entry_point];
        starts.extend(detector.functions.keys());
        let bounds: Vec<_> = sections.iter().map(|s| (s.virtual_addr, s.end())).collect();
        let reachable = engine.descend(&starts, &bounds).len();
        let coverage = if total != 0 { reachable as f64 / total as f64 * 100.0 } else { 0.0 };
        println!("  Reachable instructions: {} ({coverage:.1}%)", thousands(reachable));
    }

    let elapsed = t_start.elapsed().as_secs_f64();
    let results = Results {
        image: &image,
        engine: &engine,
        functions: &detector,
        xrefs: &xrefs,
        labels: &labels,
        strings: &strings,
    };
    if args.stats_only || verbose {
        results.print_stats();
        println!("\n  Elapsed: {elapsed:.2}s");
    }
    if !args.stats_only {
        let out = &args.output_dir;
        say!("\nPhase 7: Writing output to {out}/...");
        let dir = path_str(out);
        results.write_all(Path::new(&dir), &sections, verbose).map_err(|e| format!("writing {out}: {e}"))?;
        // The Python's cache vouches for its own files, not for these.
        let _ = std::fs::remove_file(Path::new(&dir).join(".disasm_cache.json"));
        say!("\n  Output written to {out}/");
    }
    println!("Done in {elapsed:.2}s");
    Ok(())
}
