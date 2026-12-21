"""Check xbdisasm and xbabi_analysis against the Python: no game data.

    python tools/recomp_rs/check_disasm.py <work folder> [images per process]

Makes small XBEs and runs both disassemblers and both ABI analyses on each.
Every file and every line they print must be the same. The images are the
ones the Python disassembler's own tests build, and generated ones: function
shapes the detector looks for (switch tables, thunks, callbacks, padding,
seeds ...) at random, with fixed seeds, so each run checks the same images.

check.py runs this after building the Rust. A difference leaves its image and
both outputs in the work folder. Exit status 0 when there is none.
"""
import contextlib
import io
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
EXE = ROOT / "tools" / "recomp_rs" / "target" / "release"
LOW = subprocess.BELOW_NORMAL_PRIORITY_CLASS if os.name == "nt" else 0

BASE = 0x10000
HEADER = 0x1000
PROCESSES = 4

# The generated images must reach every way the detector finds a function.
METHODS = {
    "entry_point", "prologue", "prologue_alt", "cc_boundary", "call_target", "indirect_call_slot",
    "tail_jump_target", "tail_jump_alias", "imm_ref_target", "jump_table_follower", "gap_prologue",
    "seed_vtable_thunk",
}


# ------------------------------------------------------------ an XBE

def write_xbe(folder, sections, entry, imports=(), base=BASE):
    """An XBE with (name, va, virtual size, bytes, executable) sections, and
    the analysis JSON tools.xbe_parser would write for it."""
    folder.mkdir(parents=True, exist_ok=True)
    header = bytearray(HEADER)
    raw = bytearray()
    analysis = []
    names = 0x800
    for n, (name, va, size, data, executable) in enumerate(sections):
        at = HEADER + len(raw)
        flags = 4 if executable else 1
        struct.pack_into("<6I", header, 0x400 + n * 56, flags, va, size, at, len(data), base + names)
        header[names:names + len(name)] = name.encode()
        names += len(name) + 1
        raw += data
        analysis.append({
            "name": name, "virtual_addr": f"0x{va:08X}", "virtual_size": size, "raw_addr": f"0x{at:08X}",
            "raw_size": len(data), "writable": True, "executable": executable, "flags": "",
        })
    image_size = max(va + size for _, va, size, _, _ in sections) - base
    header[:4] = b"XBEH"
    for at, value in ((0x104, base), (0x108, HEADER), (0x10C, image_size), (0x118, base + 0x200),
                      (0x11C, len(sections)), (0x120, base + 0x400), (0x128, entry ^ 0xA8FC57AB),
                      (0x158, base ^ 0x5B6D40B6)):
        struct.pack_into("<I", header, at, value)
    (folder / "image.xbe").write_bytes(header + raw)
    (folder / "analysis.json").write_text(json.dumps({
        "base_address": f"0x{base:08X}", "image_size": image_size, "entry_point": f"0x{entry:08X}",
        "kernel_thunk_addr": f"0x{base:08X}", "sections": analysis,
        "kernel_imports": [{"ordinal": n, "name": name, "thunk_addr": f"0x{va:08X}"}
                           for n, (name, va) in enumerate(imports)],
    }))


# ------------------------------------------------------------ both runs

def python_main(module, argv):
    """`python -m module argv` in this process: (exit status, output)."""
    out = io.StringIO()
    old = sys.argv
    sys.argv = [module, *argv]
    status = 0
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            __import__(module + ".__main__", fromlist=["main"]).main()
    except SystemExit as stop:
        status = stop.code or 0
    finally:
        sys.argv = old
    return status, out.getvalue()


def rust_main(exe, argv):
    done = subprocess.run([str(EXE / exe), *argv], capture_output=True, creationflags=LOW)
    return done.returncode, (done.stdout + done.stderr).decode()


def comparable(text):
    return re.sub(r"(Elapsed: |Done in )[\d.]+s", r"\1", text.replace("\r\n", "\n"))


def files(folder):
    return {str(p.relative_to(folder)): p.read_bytes() for p in sorted(folder.rglob("*"))
            if p.is_file() and p.name != ".disasm_cache.json"}


def compare(folder, options, rng):
    """Both programs on folder/image.xbe. (problem or None, files compared,
    detection methods seen)."""
    # The same output folder for both, so that the paths they print agree.
    out = folder / "out"
    results = []
    identified = folder / "identified_functions.json"
    for run in ("python", "rust"):
        shutil.rmtree(out, ignore_errors=True)
        argv = [str(folder / "image.xbe"), "--analysis-json", str(folder / "analysis.json"),
                "-o", str(out / "disasm"), "-v", *options]
        printed = [python_main("tools.disasm", argv) if run == "python" else rust_main("xbdisasm", argv)]
        functions = out / "disasm" / "functions.json"
        if functions.exists():
            if run == "python":
                kinds = ("vtable_method", "crt_vtable", "game_engine", None)
                identified.write_text(json.dumps([
                    {"start": f["start"], "category": rng.choice(kinds)}
                    for f in json.loads(functions.read_text())]))
            argv = [str(folder / "image.xbe"), "--functions", str(functions), "--identified",
                    str(identified), "--output-dir", str(out / "abi"), "-v"]
            printed.append(python_main("tools.abi_analysis", argv) if run == "python"
                           else rust_main("xbabi_analysis", argv))
        results.append((printed, files(out)))
        shutil.rmtree(folder / run, ignore_errors=True)
        if out.exists():
            shutil.move(out, folder / run)
        (folder / f"{run}.log").write_text("\n".join(f"exit {s}\n{t}" for s, t in printed))
    (py_printed, py_files), (rs_printed, rs_files) = results
    different = [f for f in sorted(py_files.keys() | rs_files.keys()) if py_files.get(f) != rs_files.get(f)]
    if [s for s, _ in py_printed] != [s for s, _ in rs_printed]:
        different.append("exit status")
    if [comparable(t) for _, t in py_printed] != [comparable(t) for _, t in rs_printed]:
        different.append("printed text")
    if any(s == 2 for s, _ in py_printed):
        different.append("the Python crashed")
    listed = py_files.get(os.path.join("disasm", "functions.json"), b"[]")
    methods = {f["detection_method"] for f in json.loads(listed)}
    if different:
        return f"{folder.name}: {', '.join(different)}", len(py_files), methods
    shutil.rmtree(folder)
    return None, len(py_files), methods


# ------------------------------------------------------------ the tests' images

def test_images(folder):
    """Run the Python disassembler's tests, noting each image they build an
    engine on, and write each as an XBE. The images' folders."""
    import pytest

    from tools.disasm.engine import DisasmEngine
    from tools.disasm.loader import DATA_SECTION_NAMES

    seen = {}
    init = DisasmEngine.__init__

    def noting(self, image):
        init(self, image)
        sections = []
        try:
            for s in image.sections:
                data = bytes(image.get_section_data(s))
                data = data[:getattr(s, "raw_size", len(data))]
                name = getattr(s, "name", ".text")
                sections.append((name, s.virtual_addr, s.virtual_size, data, bool(s.executable)))
            entry = image.entry_point
        except AttributeError:
            return      # a stand-in for one method, not an image
        code = any(e and d and n not in DATA_SECTION_NAMES for n, _, _, d, e in sections)
        if code and min(va for _, va, _, _, _ in sections) >= BASE:
            seen.setdefault((tuple(sections), entry))

    DisasmEngine.__init__ = noting
    try:
        with contextlib.redirect_stdout(io.StringIO()) as out:
            status = pytest.main(["-q", "-p", "no:cacheprovider", str(ROOT / "tools" / "disasm")])
    finally:
        DisasmEngine.__init__ = init
    if status != 0:
        sys.exit(f"the Python disassembler's own tests failed:\n{out.getvalue()[-2000:]}")
    folders = []
    for n, (sections, entry) in enumerate(seen):
        base = min(va for _, va, _, _, _ in sections) - HEADER
        folders.append(folder / f"test-{n:03}")
        write_xbe(folders[-1], sections, entry, base=base)
    return folders


# ------------------------------------------------------------ generated images

TEXT, LIB, RDATA, DATA = 0x11000, 0x40000, 0x50000, 0x60000
PADDINGS = [b"\xcc" * 16, b"\x90" * 16, bytes.fromhex("8da42400000000") * 3, bytes.fromhex("8d9b00000000") * 3,
            bytes.fromhex("8d642400") * 4, bytes.fromhex("8d4900") * 6, b"\x8b\xff" * 8]


class Code:
    """Bytes at an address, with references to things placed later: each
    snippet has the same length whatever the addresses are, so the image is
    laid out once with guesses and written once with the real ones."""

    def __init__(self, rng, va, known):
        self.rng, self.va, self.known, self.out = rng, va, known, bytearray()

    @property
    def here(self):
        return self.va + len(self.out)

    def put(self, *parts):
        for p in parts:
            self.out += bytes.fromhex(p) if isinstance(p, str) else p

    def abs(self, a):
        self.out += struct.pack("<I", a & 0xFFFFFFFF)

    def rel(self, a):
        self.out += struct.pack("<i", a - (self.here + 4))

    def function(self):
        return self.rng.choice(self.known["functions"])

    def address(self):
        """A function, now and then a few bytes into one."""
        return self.function() + self.rng.choice([0, 0, 0, 0, 0, 1, 2, 3, 5, 9, 16])

    def pad(self, boundary, filler=None):
        gap = -self.here % boundary
        self.put((filler or self.rng.choice(PADDINGS))[:gap])

    def filler(self, n):
        """A few instructions with no effect on the flow."""
        r = self.rng
        for _ in range(r.randrange(n + 1)):
            kind = r.randrange(16)
            if kind == 0:
                self.put("68"); self.abs(self.address()); self.put("83c404")
            elif kind == 1:
                self.put("b8"); self.abs(r.choice(self.known["strings"]))
            elif kind == 2:
                self.put("a1"); self.abs(DATA + 4 * r.randrange(64))
            elif kind == 3:
                self.put("e8"); self.rel(self.address())
            elif kind == 4:
                self.put("ff15"); self.abs(r.choice(self.known["thunks"]))
            elif kind == 5:
                self.put("c705"); self.abs(DATA + 4 * r.randrange(8)); self.abs(self.address())
            elif kind == 6:
                self.put("ff15"); self.abs(DATA + 4 * r.randrange(8))
            elif kind == 7:
                self.put(bytes([0xC7, 0x06])); self.abs(self.address())
            elif kind == 8:
                self.put("85c0", bytes([r.choice([0x74, 0x75, 0x7C, 0x77]), 2]), "33c9")
            elif kind == 9:
                self.put("f30f1000", "d9410c", "d95de4")
            else:
                self.put(r.choice(["8b4508", "83c004", "33d2", "8d0c81", "f3a5", "f00fc101", "0fb64c2404",
                                   "8b4e10", "2bc1", "d8c9", "0f9fc0", "648b0d00000000", "66ab"]))

    # One method per shape.

    def framed(self):
        r = self.rng
        self.put(r.choice(["558bec", "558bec", "5589e5"]))
        if r.random() < .5:
            self.put("83ec", bytes([4 * r.randrange(1, 30)]))
        self.put("5657")
        self.filler(12)
        self.put("5f5e", r.choice(["5d", "c9", "8be55d"]))
        self.ret()

    def frameless(self):
        self.put(self.rng.choice(["56", "53", "83ec18", "8bff", "8b442404", "8b01"]))
        self.filler(8)
        self.ret()

    def ret(self):
        self.put(self.rng.choice(["c3", "c3", "c20400", "c20c00", "c21000"]))

    def leaf(self):
        self.put(self.rng.choice(["33c0c3", "b801000000c3", "8bc1c20400", "c3"]))

    def stub(self):
        self.put("b8"); self.abs(self.address()); self.ret()

    def thunk(self):
        kind = self.rng.randrange(6)
        if kind == 0:
            self.put("8b01ff60", bytes([4 * self.rng.randrange(20)]))
        elif kind == 1:
            self.put("8b49088b01ffa0"); self.abs(4 * self.rng.randrange(80))
        elif kind == 2:
            self.put("b9"); self.abs(DATA + 0x40); self.put("e9"); self.rel(self.address())
        elif kind == 3:
            self.put("b8"); self.abs(RDATA); self.put("e9"); self.rel(self.function())
        elif kind == 4:
            self.put("ff25"); self.abs(self.rng.choice(self.known["thunks"]))
        else:
            self.put("e9"); self.rel(self.address())

    def tail_caller(self):
        self.put("8b4c2404", "85c9", self.rng.choice(["740a", "7502", "0f84"]))
        if self.out[-2:] == b"\x0f\x84":
            self.rel(self.address())
        self.filler(4)
        self.put("e9"); self.rel(self.address())

    def shared_tail(self):
        """A jcc over a ret to a block past it that jumps back."""
        self.put("56", "85c0", "7502", "5e", "c3", "33c0", "ebf8")

    def noreturn(self):
        self.put("6a01", "e8"); self.rel(self.function()); self.put("cc")

    def guarded(self):
        self.put("8b4104", "85c0", "7405", "8b01", "ff6008", "0f85"); self.rel(self.address()); self.put("c3")

    def seh(self):
        self.put("6a10" if self.rng.random() < .3 else "6810010000", "68"); self.abs(RDATA + 0x10)
        self.put("e8"); self.rel(self.function()); self.filler(4); self.ret()

    def probe(self):
        self.put("b828800000e8"); self.rel(self.function()); self.ret()

    def loop(self):
        self.put("33c9", "41", "83f90a", "7cfa", "c3")

    def switch(self):
        r = self.rng
        arms = r.choice([2, 3, 4, 5, 8, 18, 40])
        two_level = r.random() < .4
        bias = r.choice([0, 0, 0, 4, -1])       # -1: through the last slot
        inline = r.random() < .3
        start = self.here
        tag = f"switch@{len(self.known['order'])}"
        table, index, places = self.known["tables"].get(tag, (start, start, [start]))
        self.put("8b442404")
        if two_level:
            self.put("83f8", bytes([min(arms * 2, 120)]), r.choice(["77", "73"]), "02", "0fb680"
                     if r.random() < .8 else "0fbe80")
            self.abs(index)
        self.put("ff2485")
        self.abs(table + 4 * (arms - 1) if bias == -1 else table - bias)

        def tables():
            if r.random() < .8:
                self.pad(4, r.choice(PADDINGS))
            placed = self.here
            for n in range(arms):
                self.abs(places[n % len(places)])
            at = self.here
            if two_level:
                self.put(bytes(r.randrange(arms) for _ in range(min(arms * 2, 120) + 1)))
            return placed, at

        if inline:
            placed, at = tables()
        now = []
        for _ in range(min(arms, 6)):
            now.append(self.here)
            self.filler(2)
            self.ret() if r.random() < .7 else self.put("33c0c3")
        if not inline:
            placed, at = tables()
        self.known["tables"][tag] = (placed, at, now)

    def noise(self):
        self.put(self.rng.randbytes(self.rng.randrange(1, 40)))

    SHAPES = [framed] * 5 + [frameless] * 4 + [leaf] * 2 + [stub] * 2 + [thunk] * 4 + [tail_caller] * 3 + \
        [shared_tail, noreturn, guarded, seh, probe, loop, noise] + [switch] * 4

    def section(self, count):
        for _ in range(count):
            shape = self.rng.choice(self.SHAPES)
            self.known["order"].append(self.here)
            shape(self)
            if self.rng.random() < .7:
                self.pad(self.rng.choice([4, 16, 16]))
        return bytes(self.out)


def generate(folder, seed):
    """An image from `seed`. The disassembler's options for it."""
    rng = random.Random(seed)
    thunks = [RDATA + 0x400 + 4 * n for n in range(12)]
    known = {"functions": [TEXT], "strings": [RDATA + 0x100], "thunks": thunks, "tables": {}}
    counts = rng.randrange(5, 60), rng.randrange(0, 15)
    shapes = rng.getrandbits(64)
    for _ in range(6):          # the layout settles: lengths never change
        known["order"] = []
        again = random.Random(shapes)
        text = Code(again, TEXT, known).section(counts[0])
        lib = Code(again, LIB, known).section(counts[1])
        # As many as in the first round, or `choice` would pick others.
        known["functions"] = known["order"]
    words = [b"%s\0" % rng.choice([b"hello world", b"a/b c", b"x" * 300, b"ab", b"tab\there", b"%d\n"])
             for _ in range(20)]
    strings = b"".join(words)
    pointers = lambda n: b"".join(
        struct.pack("<I", rng.choice([0, 7, RDATA + 0x100] + [rng.choice(known["order"]) + rng.choice([0, 0, 0, 1, 4])
                                                              for _ in range(6)])) for _ in range(n))
    rdata = pointers(64) + strings
    rdata = rdata.ljust(0x500, b"\0") + pointers(rng.randrange(40))
    # A code section may end inside its last instruction: the loader's fill finishes it.
    lib_size = len(lib) + rng.choice([0, 1, 3, 64])
    if lib and rng.random() < .5:
        lib = lib[:-1]
    sections = [(".text", TEXT, len(text) + rng.choice([0, 2, 100]), text, True)]
    if lib:
        sections.append((rng.choice(["D3D", "XPP", "$$XTIMAG"]), LIB, max(lib_size, len(lib)), lib, True))
    sections += [(".rdata", RDATA, len(rdata), rdata, rng.random() < .5),
                 (".data", DATA, 0x800, pointers(64), rng.random() < .5)]
    imports = [(name, va) for name, va in zip(["NtClose", "KeWait", "HalReturnToFirmware", "ExAllocatePool"], thunks)]
    write_xbe(folder, sections, rng.choice([TEXT, rng.choice(known["order"])]), imports)

    options = []
    for n in range(rng.choice([0, 1, 1, 1, 2])):
        rows = []
        for _ in range(rng.randrange(1, 12)):
            address = rng.choice(known["order"]) + rng.choice([0, 0, 0, 1, 2, 6])
            row = rng.choice([address, {"start": f"0x{address:08X}"}, {"start": f"0x{address:08X}"},
                              {"start": f"0x{address:08x}", "observed": True},
                              {"start": hex(address), "note": "observed at runtime"},
                              {"start": hex(address), "not_function": True}, {"note": "no start"}])
            rows.append(row)
        (folder / f"seeds{n}.json").write_text(json.dumps(rows))
        options += ["--seed-functions", str(folder / f"seeds{n}.json")]
    if rng.random() < .15:
        options.append("--text-only")
    if rng.random() < .25:
        options.append("--skip-library-immediates")
    if rng.random() < .2:
        options.append("--extra-sections=" + rng.choice([".data", ".rdata,NONE", "D3D, .data"]))
    return options


# ------------------------------------------------------------ the runs

def worker(work, number, count):
    """One process: every PROCESSES-th generated image, and in process 0
    before them the tests' images. Prints what the others' sum needs."""
    problems, compared, methods, images = [], 0, set(), 0
    jobs = [(folder, []) for folder in test_images(work)] if number == 0 else []
    jobs += [(work / f"generated-{number + PROCESSES * n:04}", number + PROCESSES * n) for n in range(count)]
    for folder, job in jobs:
        options = generate(folder, job) if isinstance(job, int) else job
        problem, n, found = compare(folder, options, random.Random(images))
        problems += [problem] if problem else []
        compared += n
        methods |= found
        images += 1
    print(json.dumps([problems, compared, sorted(methods), images]))


def main():
    work = Path(sys.argv[1]).resolve()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    if len(sys.argv) > 3:
        return worker(work, int(sys.argv[3]), count)
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    running = [subprocess.Popen([sys.executable, __file__, str(work), str(count), str(n)], creationflags=LOW,
                                stdout=subprocess.PIPE, text=True) for n in range(PROCESSES)]
    problems, compared, methods, images = [], 0, set(), 0
    for n, process in enumerate(running):
        out, _ = process.communicate()
        if process.returncode != 0:
            problems.append(f"process {n} stopped: {out[-1500:]}")
            continue
        p, c, m, i = json.loads(out.splitlines()[-1])
        problems += p
        compared += c
        methods |= set(m)
        images += i
    if METHODS - methods:
        problems.append(f"no image reached: {', '.join(sorted(METHODS - methods))}")
    for p in problems[:20]:
        print("FAILED: disasm:", p)
    if problems:
        print(f"{len(problems)} problem(s); the images and both outputs are in {work}")
        return 1
    print(f"disasm: {compared} files from {images} images the same as the Python's")
    return 0


if __name__ == "__main__":
    sys.exit(main())
