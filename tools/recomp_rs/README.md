# recomp_rs: the translator and the disassembler in Rust

Three programs, each a port of a Python tool with the same inputs and the
same output, byte for byte:

| Program | Python | |
|---|---|---|
| `xbdisasm` | `python -m tools.disasm` | finds the functions; about 25 times faster |
| `xbabi_analysis` | `python -m tools.abi_analysis` | guesses calling conventions |
| `xbrecomp` | `python -m tools.recomp` | writes the C (`gen/`) and `summary.json` |

A game's `regen.sh` (xboxrecomp-common) runs them, and a release's setup
has them prebuilt. The Python stays the reference: a fix lands there first
and is ported here. `tools.xbe_parser` and `tools.func_id` are Python only.

`python tools/recomp_rs/check.py` (or `test-all.py recomp_rs`) builds them
and compares them with the Python, without game data, in about a minute.

## Build and run

Rust 1.100.1 (`rust-toolchain.toml`):

    cargo build --release

Run from the toolkit checkout, with the Python's arguments:

    target/release/xbdisasm.exe <default.xbe> --analysis-json X/analysis.json \
        --seed-functions <game>/config/seed_functions.json -o X/disasm -v
    target/release/xbabi_analysis.exe <default.xbe> \
        --functions X/disasm/functions.json \
        --identified X/func_id/identified_functions.json --output-dir X/abi
    target/release/xbrecomp.exe <default.xbe> --all --split 1000 \
        --split-functions 1000 --back-edge-yield \
        --disasm-dir X/disasm --func-id-dir X/func_id --abi-dir X/abi \
        --exclude-manual <game>/src/recomp/recomp_manual.c \
        --gen-dir <game>/src/recomp/gen -o X/recomp

`xbdisasm` needs `--analysis-json` (the Python can run the parser itself)
and has no result cache: it always does the work, and `--force` changes
nothing.

`xbrecomp -f ADDR[,ADDR...]` prints those functions' C, as the Python's `-f` does
(for one address). `--toolkit-dir` names the toolkit checkout when it is
not the current directory.

In `xbrecomp`, ported but never compared with the Python, since no game uses them:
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
| `disasm/capst.rs`, `disasm/engine.rs` | `tools/disasm/engine.py` |
| `disasm/image.rs` | `tools/disasm/loader.py` |
| `disasm/functions.rs`, `disasm/labels.rs`, `disasm/xrefs.rs`, `disasm/output.rs` | the same names in `tools/disasm` |
| `disasm/cli.rs` | `tools/disasm/__main__.py`, `disasm.py` |
| `abi.rs` | `tools/abi_analysis` |

A fix to one of those Python files is a fix to its Rust file too. Where
the Python's output depends on its own iteration order (a `set` of
addresses in a comment, a dict in `summary.json`), the Rust reproduces
that order (`PySet` in `translator.rs`, `IndexMap`).
