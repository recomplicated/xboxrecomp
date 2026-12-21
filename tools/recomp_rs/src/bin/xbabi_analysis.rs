//! xbabi_analysis: `python -m tools.abi_analysis` in Rust.

fn main() {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    std::process::exit(recomp_rs::abi::main_with(&argv));
}
