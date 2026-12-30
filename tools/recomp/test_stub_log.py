"""An unresolved stub reports itself (missing_calls.c) and still pops.

A stub skips whatever code really lives at its address, so reaching one is a
likely cause of a stall or a wrong result far away.
"""

import os
import tempfile

from tools.recomp.lifter import Lifter
from tools.recomp.translator import BatchTranslator


CALLER = 0x00120000
MISSING = 0x00130000


class _FakeTranslator:
    def __init__(self):
        self.owned_function_starts = set()
        self.lifter = Lifter()
        self.lifter.referenced_calls = {MISSING: f"sub_{MISSING:08X}"}

    def translate_function(self, addr, func_info):
        return f"void {func_info['name']}(void) {{}}"

    def _stub_ret_bytes(self, addr):
        return 8

    def _stub_epilogue(self, addr):
        return None


def test_stub_reports_itself_and_still_pops():
    batch = BatchTranslator.__new__(BatchTranslator)
    batch.translator = _FakeTranslator()
    with tempfile.TemporaryDirectory() as out:
        batch.translate_batch_split([(CALLER, {"name": f"sub_{CALLER:08X}"})], out)
        with open(os.path.join(out, "recomp_stubs_unresolved.c")) as f:
            stubs = f.read()
    assert "#define RECOMP_STUB_HIT(va) recomp_stub_reached(va)" in stubs
    assert (f"void sub_{MISSING:08X}(void) {{ RECOMP_STUB_HIT(0x{MISSING:08X}u); "
            "g_esp += 12;") in stubs
