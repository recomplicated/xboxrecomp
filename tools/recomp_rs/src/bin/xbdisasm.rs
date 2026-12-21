//! xbdisasm: `python -m tools.disasm` in Rust.

fn main() {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    std::process::exit(recomp_rs::disasm::cli::main_with(&argv));
}
