# recomp_rs: the translator in Rust

`xbrecomp` is `python -m tools.recomp` ported to Rust: the same inputs
(the XBE, `tools.disasm`, `tools.func_id` and `tools.abi_analysis` output,
`recomp_manual.c`) and the same output, byte for byte: `gen/` and
`summary.json`. It is several times faster, on one core so far.

Not used by any build yet: `regen.sh` and setup still run the Python.

## Build and run

Rust 1.100.1 (`rust-toolchain.toml`):

    cargo build --release

Run from the toolkit checkout, with the Python's arguments:

    target/release/xbrecomp.exe <default.xbe> --all --split 1000 \
        --split-functions 1000 --back-edge-yield \
        --disasm-dir X/disasm --func-id-dir X/func_id --abi-dir X/abi \
        --exclude-manual <game>/src/recomp/recomp_manual.c \
        --gen-dir <game>/src/recomp/gen -o X/recomp

`-f ADDR[,ADDR...]` prints those functions' C, as the Python's `-f` does
(for one address). `--toolkit-dir` names the toolkit checkout when it is
not the current directory.

Ported but never compared with the Python, since no game uses them:
`--coalesce-functions`, `--manual-functions`, `--seh-prolog`/`--seh-epilog`
overrides beyond one title, and an `icall_sites.json`. Not ported, and
refused with a message: `--entry-stubs`, `--manual-functions` with
`--split`, `--header`, `--list-categories` and the single-file batch
(no `--split`).

## Where each part comes from

| Rust | Python |
|---|---|
| `dispatch.rs`, `movestack.rs`, `arith.rs`, `shift.rs`, `string.rs`, `mmx.rs`, `sse.rs`, `fpu.rs`, `control.rs`, `lifter.rs`, `names.rs`, `fmt.rs`, `ctx.rs`, `insn.rs` | `lifter.py`: `Lifter.lift_instruction` and its handlers |
| `block.rs`, `cond.rs` | `lifter.py`: `lift_basic_block`, `_make_condition` |
| `decode.rs` | `disasm.py` (the translator's decoder) |
| `function_split.rs` | `function_split.py` |
| `translator.rs` | `translator.py`: `FunctionTranslator.translate_function` and what it reaches |
| `discovery.rs`, `batch.rs`, `manual_scan.rs`, `xbeconfig.rs` | `translator.py`: `BatchTranslator.__init__` and discovery; `manual_scan.py`; `config.py` |
| `gen_writer.rs`, `pyjson.rs` | `translator.py`: `translate_batch_split`, `_write_dispatch_table`; `output.py` |
| `cli.rs` | `__main__.py` |

A fix to one of those Python files is a fix to its Rust file too. Where
the Python's output depends on its own iteration order (a `set` of
addresses in a comment, a dict in `summary.json`), the Rust reproduces
that order (`PySet` in `translator.rs`, `IndexMap`).
