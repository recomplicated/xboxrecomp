"""tools/apu: the GP effects translator's model, and the test files it makes."""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import dsp56k as E  # noqa: E402
import dsp_fx  # noqa: E402
import gp_fx_gen  # noqa: E402
import gp_fx_testprog  # noqa: E402


def test_generated_test_files_are_current():
    out = os.path.join(HERE, "..", "..", "tests", "apu_gp")
    for name, text in gp_fx_testprog.files().items():
        with open(os.path.join(out, name), newline="") as f:
            assert f.read() == text, f"tests/apu_gp/{name} is stale: run tools/apu/gp_fx_testprog.py"


def test_rts_ends_the_chain():
    words = E.move_imm(0x123, "x0") + E.rts() + E.move_imm(0x456, "x0")
    m = dsp_fx.init_machine([])
    dsp_fx.Interp(words).run(m)
    assert m.reg["x0"] == 0x123


def test_mixbins_are_one_buffer():
    # console, gp v5: X:$1400-$17FF are the words of X:$0C00-$0FFF
    words = (E.move_imm(0x5A5A5A, "x0") + E.move_reg_to_x_abs("x0", 0x1405)
             + E.move_x_abs_to_reg(0x0C05, "x1") + E.rts())
    m = dsp_fx.init_machine([])
    dsp_fx.Interp(words).run(m)
    assert m.reg["x1"] == 0x5A5A5A and m.x[0x0C05] == 0x5A5A5A and m.x[0x1405] == 0


def test_dma_formats():
    # format 6 moves the low 24 bits, format 2 the top 24 (console, gp v5 and fx v1)
    state = [0] * 16 + [
        0x98, 0x59E2, 2, 0x1400, 0x100, 0, 0,     # X:$90 format 6, linear, out
        0, 0x4000, 0x49E2, 2, 0x1402, 0x200, 0, 0,  # X:$98 format 2, linear, out
    ]
    words = E.movep_imm_x(0x90, 0xFFFFD4) + E.movep_imm_x(1, 0xFFFFD6) + E.rts()
    m = dsp_fx.init_machine(state)
    dsp_fx.feed(m, [0xFFFFFF, 0x123456, 0x800000, 0x000001] + [0] * (dsp_fx.MIXBUF_WORDS - 4))
    dsp_fx.Interp(words).run(m)
    assert struct.unpack_from("<2I", m.scratch, 0x100) == (0x00FFFFFF, 0x00123456)
    assert struct.unpack_from("<2I", m.scratch, 0x200) == (0x80000000, 0x00000100)


def test_hash_is_the_runtimes():
    # apu_gp_hash() in src/apu/apu_gp_chain.h: FNV-1a 64 over the low 3 bytes
    assert gp_fx_gen.gp_hash([]) == 0xCBF29CE484222325
    assert gp_fx_gen.gp_hash([0xAB000001]) == gp_fx_gen.gp_hash([0x000001])
