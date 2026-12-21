//! The translator (tools.recomp) in Rust; see recomp_rs::cli.
fn main() {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    std::process::exit(recomp_rs::cli::main_with(&argv));
}
