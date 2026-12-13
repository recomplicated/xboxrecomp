"""A tiny DSP56300 encoder for the few instructions the lab's GP programs use.

Not an assembler: each function returns the 24-bit words of one instruction.
The bit patterns are the DSP56000 ones (the 56300 runs them unchanged), read
from the grammar of Quinn Jensen's a56 (github.com/XboxDev/a56, a56.y; only
read, no code taken). The self-check at the bottom compares against words
seen elsewhere: JayFoxRox's xbox-tools dsp_homebrew.py program
(56F000, 5E7000, 0AF080) and the JSR the dashboard leaves at GP P:0 (0BF080).

Register codes (5 bits, a56's r5): x0 4, x1 5, y0 6, y1 7, a0 8, b0 9,
a2 A, b2 B, a1 C, b1 D, a E, b F, r0-r7 10-17, n0-n7 18-1F.
Effective address modes (MMMRRR): (Rn)+ = 011rrr, absolute = 110000 plus an
extension word, immediate = 110100 plus an extension word.
"""

REG = {"x0": 0x04, "x1": 0x05, "y0": 0x06, "y1": 0x07,
       "a0": 0x08, "b0": 0x09, "a2": 0x0A, "b2": 0x0B,
       "a1": 0x0C, "b1": 0x0D, "a": 0x0E, "b": 0x0F}
REG.update({f"r{i}": 0x10 + i for i in range(8)})
REG.update({f"n{i}": 0x18 + i for i in range(8)})

EA_ABS = 0x30          # MMMRRR 110000, address in the extension word
EA_IMM = 0x34          # MMMRRR 110100, value in the extension word


def ea_postinc(rn):
    """(Rn)+"""
    return 0x18 | rn


def _reg_bits(reg):
    r5 = REG[reg]
    return (r5 >> 3 & 3) << 20 | (r5 & 7) << 16


def _w(v):
    assert 0 <= v <= 0xFFFFFF, hex(v)
    return v


def nop():
    return [0x000000]


def move_imm(value, reg):
    """move #value,reg (long form, value right-aligned as an integer)"""
    return [0x40F400 | _reg_bits(reg), _w(value & 0xFFFFFF)]


def move_x_to_reg(ea, reg, ext=None):
    """move x:<ea>,reg"""
    words = [0x40C000 | _reg_bits(reg) | ea << 8]
    return words + ([_w(ext)] if ea == EA_ABS else [])


def move_reg_to_x(reg, ea, ext=None):
    """move reg,x:<ea>"""
    words = [0x404000 | _reg_bits(reg) | ea << 8]
    return words + ([_w(ext)] if ea == EA_ABS else [])


def move_x_abs_to_reg(addr, reg):
    return move_x_to_reg(EA_ABS, reg, addr)


def move_reg_to_x_abs(reg, addr):
    return move_reg_to_x(reg, EA_ABS, addr)


def move_reg_to_y_abs(reg, addr):
    """move reg,y:addr (for the self-check)"""
    return [0x404000 | 1 << 19 | _reg_bits(reg) | EA_ABS << 8, _w(addr)]


def update_postinc(rn):
    """move (Rn)+ : Rn += 1, no data moved"""
    return [0x204000 | ea_postinc(rn) << 8]


def movep_imm_x(value, pp_addr):
    """movep #value,x:pp (pp = $FFFFC0-$FFFFFF)"""
    assert pp_addr & 0xFFFFC0 == 0xFFFFC0
    return [0x08F480 | (pp_addr & 0x3F), _w(value)]


def jclr_x_pp(bit, pp_addr, target):
    """jclr #bit,x:pp,target : jump if the bit is clear"""
    assert 0 <= bit <= 23 and pp_addr & 0xFFFFC0 == 0xFFFFC0
    return [0x0A8080 | (pp_addr & 0x3F) << 8 | bit, _w(target)]


def jset_x_pp(bit, pp_addr, target):
    """jset #bit,x:pp,target : jump if the bit is set"""
    assert 0 <= bit <= 23 and pp_addr & 0xFFFFC0 == 0xFFFFC0
    return [0x0A80A0 | (pp_addr & 0x3F) << 8 | bit, _w(target)]


def jclr_x_aa(bit, addr, target):
    """jclr #bit,x:aa,target (absolute short address $0-$3F)"""
    assert 0 <= bit <= 23 and 0 <= addr < 0x40
    return [0x0A0080 | addr << 8 | bit, _w(target)]


def movep_a_x(pp_addr):
    """movep a,x:pp (as DirectSound's GP program writes $FFFFD4)"""
    assert pp_addr & 0xFFFFC0 == 0xFFFFC0
    return [0x08CE00 | (pp_addr & 0x3F)]


def rts():
    return [0x00000C]


def jmp(target):
    """jmp target (12-bit short form)"""
    assert 0 <= target < 0x1000
    return [0x0C0000 | target]


def jmp_long(target):
    return [0x0AF080, _w(target)]


def jsr_long(target):
    return [0x0BF080, _w(target)]


def do_imm(count, last_addr):
    """do #count,end : last_addr is the loop's last instruction (end - 1)"""
    assert 1 <= count <= 0xFFF
    return [0x060080 | (count & 0xFF) << 8 | (count >> 8 & 0xF), _w(last_addr)]


class Program:
    """Two-pass layout: call build() twice with the same emitter; labels
    resolve on the second pass."""

    def __init__(self):
        self.words = []
        self.labels = {}
        self._pass_labels = {}

    def here(self):
        return len(self.words)

    def label(self, name):
        self._pass_labels[name] = self.here()

    def at(self, name):
        return self.labels.get(name, 1)       # first pass: any valid address

    def emit(self, words):
        self.words += words

    def build(self, emitter):
        for _ in range(2):
            self.words = []
            self._pass_labels = {}
            emitter(self)
            self.labels = dict(self._pass_labels)
        return self.words


def _self_check():
    # JayFoxRox's test: move x:$0,a / move a,y:$0 / jmp $0 (long form)
    assert move_x_abs_to_reg(0, "a") == [0x56F000, 0]
    assert move_reg_to_y_abs("a", 0) == [0x5E7000, 0]
    assert jmp_long(0) == [0x0AF080, 0]
    assert jsr_long(0x155) == [0x0BF080, 0x155]
    # Hand-derived from the same tables (not seen elsewhere):
    assert movep_imm_x(0xFFF, 0xFFFFC5) == [0x08F485, 0xFFF]
    assert jclr_x_pp(1, 0xFFFFC5, 0x10) == [0x0A8581, 0x10]
    assert move_x_to_reg(ea_postinc(0), "x0") == [0x44D800]
    assert move_reg_to_x("x0", ea_postinc(1)) == [0x445900]
    assert move_imm(0x1400, "r0") == [0x60F400, 0x1400]
    assert update_postinc(2) == [0x205A00]
    assert move_reg_to_x_abs("r2", 0) == [0x627000, 0]


_self_check()
