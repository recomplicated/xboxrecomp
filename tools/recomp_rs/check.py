"""Check the Rust ports against the Python: no game data.

    python tools/recomp_rs/check.py [work folder]

Builds recomp_rs, runs the Python translator's tests (tools/recomp) four
times side by side, each with one layer of the translator recorded
(record.py), and has the Rust answer every recorded call: lift_instruction,
lift_basic_block and _make_condition, the decoder, split_function. Every
answer must be the Python's, every instruction must have a Rust handler,
and each layer must have been called at all. Beside that, check_disasm.py
runs the disassembler and the ABI analysis of both on small made-up XBEs.
Exit status 0 when all agree.

The work folder (default build/tests/recomp_rs) keeps the recordings and
each step's output.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CRATE = ROOT / "tools" / "recomp_rs"
WORK = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build" / "tests" / "recomp_rs"
LOW = subprocess.BELOW_NORMAL_PRIORITY_CLASS if os.name == "nt" else 0

# Recording mode: its switch, and the replay that answers it.
LAYERS = {
    "lift": ({}, ["replay"]),
    "blocks": ({"RECORD_BLOCKS": "1"}, ["replay"]),
    "decoder": ({"RECORD_DISASM": "1"}, ["replay_dis"]),
    "split": ({"RECORD_SPLIT": "1"}, ["replay_split"]),
}


def run(name, command, env=None, cwd=ROOT):
    """Run a command, its output in <name>.log. (exit status, output)."""
    log = WORK / f"{name}.log"
    with open(log, "w", encoding="utf-8") as out:
        done = subprocess.run(command, cwd=cwd, env=env, stdout=out, stderr=subprocess.STDOUT,
                              creationflags=LOW)
    return done.returncode, log.read_text(encoding="utf-8", errors="replace")


def record(layer):
    switches, _ = LAYERS[layer]
    env = dict(os.environ, PYTHONPATH=str(ROOT), **switches)
    corpus = WORK / f"{layer}.jsonl"
    status, output = run(f"record-{layer}", [sys.executable, str(CRATE / "record.py"), str(corpus),
                                            "--pytest", "tools/recomp"], env)
    if status != 0:
        return f"{layer}: the Python tests failed while recording (record-{layer}.log)"
    return None


def check_disasm(build):
    """check_disasm.py, once the build is done."""
    if build.result()[0] != 0:
        return 0, ""        # reported as the build's
    return run("disasm", [sys.executable, str(CRATE / "check_disasm.py"), str(WORK / "disasm")])


def matched(layer, output):
    """How many recorded calls the replay answered the same, from its report."""
    if layer in ("lift", "blocks"):
        m = re.search(r"^TOTAL\s+(\d+)", output, re.M)
        return int(m.group(1)) if m else 0
    if layer == "decoder":
        return sum(int(n) for n in re.findall(r"match\s+(\d+)", output))
    return sum(int(n) for n in re.findall(r"^\s+total\s+match\s+(\d+)", output, re.M))


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    if not shutil.which("cargo"):
        print("FAILED: cargo not found; install Rust (rustup) to build tools/recomp_rs")
        return 1

    with ThreadPoolExecutor(len(LAYERS) + 2) as pool:
        build = pool.submit(run, "cargo-build", ["cargo", "build", "--release", "--quiet"], cwd=CRATE)
        disasm = pool.submit(check_disasm, build)
        recorded = list(pool.map(record, LAYERS))
        status, _ = build.result()
    problems = [p for p in recorded if p]
    if status != 0:
        problems.append("cargo build failed (cargo-build.log)")
    if problems:
        for p in problems:
            print("FAILED:", p)
        return 1

    exe = CRATE / "target" / "release"
    for layer, (_, replay) in LAYERS.items():
        status, output = run(f"replay-{layer}", [str(exe / replay[0]), str(WORK / f"{layer}.jsonl")])
        count = matched(layer, output)
        if status != 0:
            problems.append(f"{layer}: the Rust answered differently or lacks a handler (replay-{layer}.log)")
        elif count == 0:
            problems.append(f"{layer}: nothing was recorded (record-{layer}.log)")
        else:
            print(f"{layer}: {count} calls answered as the Python does")
    status, output = disasm.result()
    print(output.strip())
    if status != 0:
        problems.append("the disassemblers or the ABI analyses differ (disasm.log)")
    for p in problems:
        print("FAILED:", p)
    return 1 if problems else 0


sys.exit(main())
