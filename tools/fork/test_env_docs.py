"""Every RECOMP_* variable the runtime reads is in docs/runtime/environment-variables.md,
and every one listed there is still read."""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DOC = ROOT / "docs" / "runtime" / "environment-variables.md"
NAME = re.compile(r'"(RECOMP_[A-Z0-9_]*[A-Z0-9])"')    # a whole name in a string, not a prefix
WRITTEN = re.compile(r'getenv\("(RECOMP_[A-Z0-9_]*[A-Z0-9])"\)')
CELL = re.compile(r"(?<!\\)\|")                         # a table's cells; \| is in one
LISTED = re.compile(r"`(RECOMP_[A-Z0-9_]*[A-Z0-9])")


def read():
    """The names in strings of the runtime (src/d3d, the D3D8 layer, is not this page's)
    and the new-game template, and those the C the translator writes reads."""
    files = [p for p in (ROOT / "src").rglob("*")
             if p.suffix in (".c", ".cpp", ".h") and "d3d" not in p.relative_to(ROOT / "src").parts]
    files += [p for p in (ROOT / "templates").rglob("*") if p.suffix in (".c", ".h")]
    names = set()
    for path in files:
        names |= set(NAME.findall(path.read_text(encoding="utf-8", errors="replace")))
    for path in (ROOT / "tools" / "recomp").glob("*.py"):
        if not path.name.startswith("test_"):
            names |= set(WRITTEN.findall(path.read_text(encoding="utf-8")))
    return names


def listed():
    names = set()
    for line in DOC.read_text(encoding="utf-8").splitlines():
        # nv2a_soft.c, the CPU rasteriser, may be deleted (src/kernel/nv2a_exec.cmake).
        if line.endswith("| `nv2a_soft.c` |") and not (ROOT / "src/kernel/nv2a_soft.c").exists():
            continue
        if line.startswith("| "):
            names |= set(LISTED.findall(CELL.split(line)[1]))
    return names


def test_every_variable_is_listed():
    missing = sorted(read() - listed())
    assert not missing, f"read but not in {DOC.name}: {', '.join(missing)}"


def test_every_listed_variable_is_read():
    gone = sorted(listed() - read())
    assert not gone, f"in {DOC.name} but read nowhere: {', '.join(gone)}"
