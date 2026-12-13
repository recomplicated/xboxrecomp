"""DSP56300 disassembler, from Freescale's DSP56300 Family Manual, Rev. 5
(chapter 12, "Instruction Partial Encoding", and chapter 13's opcode
pages). Facts only: the bit patterns below are transcribed from the
manual's tables.

    python dsp56k_dis.py <file of 32-bit little-endian words> [origin]

As a module: dis(words, at) returns (text, length, info) for the
instruction at words[at]; info lists what the flow and peripheral
checks need (targets, indirect jumps, peripheral addresses, loops).
"""
import re
import struct
import sys

# ------------------------------------------------------------ registers

R5 = {0x04: "x0", 0x05: "x1", 0x06: "y0", 0x07: "y1",
      0x08: "a0", 0x09: "b0", 0x0A: "a2", 0x0B: "b2",
      0x0C: "a1", 0x0D: "b1", 0x0E: "a", 0x0F: "b"}
R5.update({0x10 + i: f"r{i}" for i in range(8)})
R5.update({0x18 + i: f"n{i}" for i in range(8)})

# Six-bit encoding for every on-chip register (Table 12-13/12-14).
R6 = {0x04: "x0", 0x05: "x1", 0x06: "y0", 0x07: "y1",
      0x08: "a0", 0x09: "b0", 0x0A: "a2", 0x0B: "b2",
      0x0C: "a1", 0x0D: "b1", 0x0E: "a", 0x0F: "b"}
R6.update({0x10 + i: f"r{i}" for i in range(8)})
R6.update({0x18 + i: f"n{i}" for i in range(8)})
R6.update({0x20 + i: f"m{i}" for i in range(8)})
R6.update({0x2A: "ep", 0x30: "vba", 0x31: "sc",
           0x38: "sz", 0x39: "sr", 0x3A: "omr", 0x3B: "sp",
           0x3C: "ssh", 0x3D: "ssl", 0x3E: "la", 0x3F: "lc"})

# MOVEC's five-bit program-controller encoding.
RC5 = {i: f"m{i}" for i in range(8)}
RC5.update({0x0A: "ep", 0x10: "vba", 0x11: "sc", 0x18: "sz", 0x19: "sr",
            0x1A: "omr", 0x1B: "sp", 0x1C: "ssh", 0x1D: "ssl", 0x1E: "la",
            0x1F: "lc"})

CC = ["cc", "ge", "ne", "pl", "nn", "ec", "lc", "gt",
      "cs", "lt", "eq", "mi", "nr", "es", "ls", "le"]

JJJ_SRC = {0b100: "x0", 0b101: "y0", 0b110: "x1", 0b111: "y1"}
QQQ1 = ["x0,x0", "y0,y0", "x1,x0", "y1,y0", "x0,y1", "y0,x0", "x1,y0", "y1,x1"]
QQQQ = ["x0,x0", "y0,y0", "x1,x0", "y1,y0", "x0,y1", "y0,x0", "x1,y0", "y1,x1",
        "x1,x1", "y1,y1", "x0,x1", "y0,y1", "y1,x0", "x0,y0", "y0,x1", "x1,y1"]
QQ = ["y1", "x0", "y0", "x1"]
QQ3 = ["x0", "y0", "x1", "y1"]
LLL = ["a10", "b10", "x", "y", "a", "b", "ab", "ba"]
SSS = {2: "a1", 3: "b1", 4: "x0", 5: "y0", 6: "x1", 7: "y1"}
QQQ_LO = {2: "a0", 3: "b0", 4: "x0", 5: "y0", 6: "x1", 7: "y1"}
EE = ["mr", "ccr", "com", "eom"]

PERIPH = 0xFFFF80          # qq space starts here; pp at $FFFFC0


def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


# ------------------------------------------------------------ patterns

# Bit numbers are five bits (4-0) everywhere: the manual's pages print
# four for some forms, but a56's grammar and the code itself (bset #20 on
# a copy of SR) need five.
# (pattern bits 23..0, mnemonic template). Letters name fields; a letter
# that appears in several places is its bits concatenated high to low.
# Templates name fields in braces; helpers below turn them into text.
NONPAR = """
0000000101iiiiii1000d000 add #{i},{d}
00000001010000001100d000 add #{X},{d}
0000000101iiiiii1000d110 and #{i},{d}
00000001010000001100d110 and #{X},{d}
00000000iiiiiiii101110EE andi #{i},{E}
0000110000011101SiiiiiiD asl #{i},{S},{D}
0000110000011110010SsssD asl {sss},{S},{D}
0000110000011100SiiiiiiD asr #{i},{S},{D}
0000110000011110011SsssD asr {sss},{S},{D}
00001101000100000100CCCC b{C} {rel}
00000101CCCC01aaaa0aaaaa b{C} {rel9}
0000110100011RRR0100CCCC b{C} r{R}
0000101101MMMRRR0S0bbbbb bchg #{b},{S}:{ea}
0000101100aaaaaa0S0bbbbb bchg #{b},{S}:{aa}
0000101110pppppp0S0bbbbb bchg #{b},{S}:{pp}
0000000101qqqqqq0S0bbbbb bchg #{b},{S}:{qq}
0000101111DDDDDD010bbbbb bchg #{b},{D6}
0000101001MMMRRR0S0bbbbb bclr #{b},{S}:{ea}
0000101000aaaaaa0S0bbbbb bclr #{b},{S}:{aa}
0000101010pppppp0S0bbbbb bclr #{b},{S}:{pp}
0000000100qqqqqq0S0bbbbb bclr #{b},{S}:{qq}
0000101011DDDDDD010bbbbb bclr #{b},{D6}
000011010001000011000000 bra {rel}
00000101000011aaaa0aaaaa bra {rel9}
0000110100011RRR11000000 bra r{R}
0000110010MMMRRR0S0bbbbb brclr #{b},{S}:{ea},{rel}
0000110010aaaaaa1S0bbbbb brclr #{b},{S}:{aa},{rel}
0000110011pppppp0S0bbbbb brclr #{b},{S}:{pp},{rel}
0000010010qqqqqq0S0bbbbb brclr #{b},{S}:{qq},{rel}
0000110011DDDDDD100bbbbb brclr #{b},{D6},{rel}
00000000000000100001CCCC brk{C}
0000110010MMMRRR0S1bbbbb brset #{b},{S}:{ea},{rel}
0000110010aaaaaa1S1bbbbb brset #{b},{S}:{aa},{rel}
0000110011pppppp0S1bbbbb brset #{b},{S}:{pp},{rel}
0000010010qqqqqq0S1bbbbb brset #{b},{S}:{qq},{rel}
0000110011DDDDDD101bbbbb brset #{b},{D6},{rel}
00001101000100000000CCCC bs{C} {rel}
00000101CCCC00aaaa0aaaaa bs{C} {rel9}
0000110100011RRR0000CCCC bs{C} r{R}
0000110110MMMRRR0S0bbbbb bsclr #{b},{S}:{ea},{rel}
0000110110aaaaaa1S0bbbbb bsclr #{b},{S}:{aa},{rel}
0000010010qqqqqq1S0bbbbb bsclr #{b},{S}:{qq},{rel}
0000110111pppppp0S0bbbbb bsclr #{b},{S}:{pp},{rel}
0000110111DDDDDD100bbbbb bsclr #{b},{D6},{rel}
0000101001MMMRRR0S1bbbbb bset #{b},{S}:{ea}
0000101000aaaaaa0S1bbbbb bset #{b},{S}:{aa}
0000101010pppppp0S1bbbbb bset #{b},{S}:{pp}
0000000100qqqqqq0S1bbbbb bset #{b},{S}:{qq}
0000101011DDDDDD011bbbbb bset #{b},{D6}
000011010001000010000000 bsr {rel}
00000101000010aaaa0aaaaa bsr {rel9}
0000110100011RRR10000000 bsr r{R}
0000110110MMMRRR0S1bbbbb bsset #{b},{S}:{ea},{rel}
0000110110aaaaaa1S1bbbbb bsset #{b},{S}:{aa},{rel}
0000110111pppppp0S1bbbbb bsset #{b},{S}:{pp},{rel}
0000010010qqqqqq1S1bbbbb bsset #{b},{S}:{qq},{rel}
0000110111DDDDDD101bbbbb bsset #{b},{D6},{rel}
0000101101MMMRRR0S1bbbbb btst #{b},{S}:{ea}
0000101100aaaaaa0S1bbbbb btst #{b},{S}:{aa}
0000101110pppppp0S1bbbbb btst #{b},{S}:{pp}
0000000101qqqqqq0S1bbbbb btst #{b},{S}:{qq}
0000101111DDDDDD011bbbbb btst #{b},{D6}
0000110000011110000000SD clb {S},{D}
0000000101iiiiii1000d101 cmp #{i},{d}
00000001010000001100d101 cmp #{X},{d}
00001100000111111111gggd cmpu {g},{d}
000000000000001000000000 debug
00000000000000110000CCCC debug{C}
00000000000000000000101d dec {d}
000000011000000001JJd000 div {JJ},{d}
000000010010010s1sdkQQQQ dmac{su} {k}{Q4},{d}
0000011001MMMRRR0S000000 do {S}:{ea},{abs}
0000011000aaaaaa0S000000 do {S}:{aa},{abs}
00000110iiiiiiii1000hhhh do #{hi},{abs}
0000011011DDDDDD00000000 do {D6},{abs}
000000000000001000000011 do forever,{abs}
0000011001MMMRRR0S010000 dor {S}:{ea},{rel}
0000011000aaaaaa0S010000 dor {S}:{aa},{rel}
00000110iiiiiiii1001hhhh dor #{hi},{rel}
0000011011DDDDDD00010000 dor {D6},{rel}
000000000000001000000010 dor forever,{rel}
000000000000000010001100 enddo
0000000101iiiiii1000d011 eor #{i},{d}
00000001010000001100d011 eor #{X},{d}
0000110000011010000sSSSD extract {SSS},{s},{D}
0000110000011000000s000D extract #{X},{s},{D}
0000110000011010100sSSSD extractu {SSS},{s},{D}
0000110000011000100s000D extractu #{X},{s},{D}
000000000000000000000101 illegal
00000000000000000000100d inc {d}
00001100000110110qqqSSSD insert {SSS},{qqq},{D}
00001100000110010qqq000D insert #{X},{qqq},{D}
00001110CCCCaaaaaaaaaaaa j{C} {a12}
0000101011MMMRRR1010CCCC j{C} {jea}
0000101001MMMRRR1S0bbbbb jclr #{b},{S}:{ea},{abs}
0000101000aaaaaa1S0bbbbb jclr #{b},{S}:{aa},{abs}
0000101010pppppp1S0bbbbb jclr #{b},{S}:{pp},{abs}
0000000110qqqqqq1S0bbbbb jclr #{b},{S}:{qq},{abs}
0000101011DDDDDD000bbbbb jclr #{b},{D6},{abs}
0000101011MMMRRR10000000 jmp {jea}
000011000000aaaaaaaaaaaa jmp {a12}
00001111CCCCaaaaaaaaaaaa js{C} {a12}
0000101111MMMRRR1010CCCC js{C} {jea}
0000101101MMMRRR1S0bbbbb jsclr #{b},{S}:{ea},{abs}
0000101100aaaaaa1S0bbbbb jsclr #{b},{S}:{aa},{abs}
0000101110pppppp1S0bbbbb jsclr #{b},{S}:{pp},{abs}
0000000111qqqqqq1S0bbbbb jsclr #{b},{S}:{qq},{abs}
0000101111DDDDDD000bbbbb jsclr #{b},{D6},{abs}
0000101001MMMRRR1S1bbbbb jset #{b},{S}:{ea},{abs}
0000101000aaaaaa1S1bbbbb jset #{b},{S}:{aa},{abs}
0000101010pppppp1S1bbbbb jset #{b},{S}:{pp},{abs}
0000000110qqqqqq1S1bbbbb jset #{b},{S}:{qq},{abs}
0000101011DDDDDD001bbbbb jset #{b},{D6},{abs}
0000101111MMMRRR10000000 jsr {jea}
000011010000aaaaaaaaaaaa jsr {a12}
0000101101MMMRRR1S1bbbbb jsset #{b},{S}:{ea},{abs}
0000101100aaaaaa1S1bbbbb jsset #{b},{S}:{aa},{abs}
0000101110pppppp1S1bbbbb jsset #{b},{S}:{pp},{abs}
0000000111qqqqqq1S1bbbbb jsset #{b},{S}:{qq},{abs}
0000101111DDDDDD001bbbbb jsset #{b},{D6},{abs}
0000010011000RRR000ddddd lra r{R},{d5}
0000010001000000010ddddd lra {rel},{d5}
000011000001111010iiiiiD lsl #{i},{D}
00001100000111100001sssD lsl {sss},{D}
000011000001111011iiiiiD lsr #{i},{D}
00001100000111100011sssD lsr {sss},{D}
00000100010MMRRR000ddddd lua {ea4},{d5}
0000010000aaaRRRaaaadddd lua (r{R}+{a7s}),{dd4}
000000010000ssss11QQdk10 mac {k}{QQ},#{s},{d}
000000010100000111ssdk10 maci {k}#{X},{s4},{d}
00000001001001101sdkQQQQ mac{su2} {k}{Q4},{d}
000000010100000111ssdk11 macri {k}#{X},{s4},{d}
00001100000110111000SSSD merge {SSS},{D}
0000101001110RRR1WDDDDDD move{W}x:(r{R}+{X}),{D6}
0000001aaaaaaRRR1a0WDDDD move{W}x:(r{R}+{a7s}),{DDDD}
0000101101110RRR1WDDDDDD move{W}y:(r{R}+{X}),{D6}
0000001aaaaaaRRR1a1WDDDD move{W}y:(r{R}+{a7s}),{DDDD}
00000101W1MMMRRR0S1ddddd movec{W}{S}:{ea},{c5}
00000101W0aaaaaa0S1ddddd movec{W}{S}:{aa},{c5}
00000100W1eeeeee101ddddd movec{W}{e6},{c5}
00000101iiiiiiii101ddddd movec #{i},{c5}
00000111W1MMMRRR10dddddd movem{W}p:{ea},{D6}
00000111W0aaaaaa00dddddd movem{W}p:{aa},{D6}
0000100sW1MMMRRR1Spppppp movep{W}{S}:{ea},{s}:{pp}
00000111W1MMMRRR0Sqqqqqq movep{W}{S}:{ea},x:{qq}
00000111W0MMMRRR1Sqqqqqq movep{W}{S}:{ea},y:{qq}
0000100sW1MMMRRR01pppppp movep{W}p:{ea},{s}:{pp}
000000001WMMMRRR0Sqqqqqq movep{W}p:{ea},{S}:{qq}
0000100sW1dddddd00pppppp movep{W}{d6},{s}:{pp}
00000100W1dddddd1q0qqqqq movep{W}{d6},x:{qq}
00000100W1dddddd0q1qqqqq movep{W}{d6},y:{qq}
000000010000ssss11QQdk00 mpy {k}{QQ},#{s},{d}
00000001001001111sdkQQQQ mpy{su2} {k}{Q4},{d}
000000010100000111ssdk00 mpyi {k}#{X},{s4},{d}
00000001000sssss11QQdk01 mpyr {k}{QQ},#{s},{d}
000000010100000111ssdk01 mpyri {k}#{X},{s4},{d}
000000000000000000000000 nop
0000000111011RRR0001d101 norm r{R},{d}
00001100000111100010sssD normf {sss},{D}
0000000101iiiiii1000d010 or #{i},{d}
00000001010000001100d010 or #{X},{d}
00000000iiiiiiii111110EE ori #{i},{E}
000000000000000000000011 pflush
000000000000000000000001 pflushun
000000000000000000000010 pfree
0000101111MMMRRR10000001 plock {ea}
000000000000000000001111 plockr {rel}
0000101011MMMRRR10000001 punlock {ea}
000000000000000000001110 punlockr {rel}
0000011001MMMRRR0S100000 rep {S}:{ea}
0000011000aaaaaa0S100000 rep {S}:{aa}
00000110iiiiiiii1010hhhh rep #{hi}
0000011011DDDDDD00100000 rep {D6}
000000000000000010000100 reset
000000000000000000000100 rti
000000000000000000001100 rts
000000000000000010000111 stop
0000000101iiiiii1000d100 sub #{i},{d}
00000001010000001100d100 sub #{X},{d}
00000010CCCC00000JJJd000 t{C} {JJJ},{d}
00000011CCCC0ttt0JJJdTTT t{C} {JJJ},{d} r{t},r{T}
00000010CCCC1ttt00000TTT t{C} r{t},r{T}
000000000000000000000110 trap
00000000000000000001CCCC trap{C}
0000101S11MMMRRR110i0000 vsl {S},{i},l:{ea}
000000000000000010000110 wait
"""

ALU0 = {   # non-multiply ALU byte 0JJJDkkk (Table 12-20); "s" = the other accumulator
    (0, 0): None, (0, 1): "tfr s", (0, 2): "addr s", (0, 3): "tst",
    (0, 5): "cmp s", (0, 6): "subr s", (0, 7): "cmpm s",
    (1, 0): "add s", (1, 1): "rnd", (1, 2): "addl s", (1, 3): "clr",
    (1, 4): "sub s", (1, 6): "subl s", (1, 7): "not",
    (2, 0): "add x", (2, 1): "adc x", (2, 2): "asr", (2, 3): "lsr",
    (2, 4): "sub x", (2, 5): "sbc x", (2, 6): "abs", (2, 7): "ror",
    (3, 0): "add y", (3, 1): "adc y", (3, 2): "asl", (3, 3): "lsl",
    (3, 4): "sub y", (3, 5): "sbc y", (3, 6): "neg", (3, 7): "rol",
}
ALU_HI = ["add", "tfr", "or", "eor", "sub", "cmp", "and", "cmpm"]


def _compile():
    out = []
    for line in NONPAR.strip().split("\n"):
        pat, tpl = line[:24], line[25:]
        assert len(pat) == 24, line
        mask = val = 0
        fields = {}
        for i, ch in enumerate(pat):
            bit = 23 - i
            if ch in "01":
                mask |= 1 << bit
                val |= int(ch) << bit
            else:
                fields.setdefault(ch, []).append(bit)
        out.append((bin(mask).count("1"), mask, val, fields, tpl))
    out.sort(key=lambda t: -t[0])
    return out


TABLE = _compile()


def _field(w, bits):
    v = 0
    for b in bits:
        v = v << 1 | (w >> b & 1)
    return v


class Ctx:
    def __init__(self, words, at):
        self.words, self.at, self.n = words, at, 1
        self.info = dict(targets=[], indirect=None, periph=[], loop=None, ext=[])

    def ext(self):
        i = self.at + self.n
        v = self.words[i] if i < len(self.words) else None
        self.n += 1
        self.info["ext"].append(v)
        return v if v is not None else 0


def ea_text(ctx, m, r, mode6=True):
    if mode6 and m == 6:
        if r == 0:
            a = ctx.ext()
            if a >= PERIPH:
                ctx.info["periph"].append(a)
            return f"${a:X}"
        if r == 4:
            return f"#${ctx.ext():X}"
        return None
    return {0: f"(r{r})-n{r}", 1: f"(r{r})+n{r}", 2: f"(r{r})-", 3: f"(r{r})+",
            4: f"(r{r})", 5: f"(r{r}+n{r})", 7: f"-(r{r})"}.get(m)


def render(ctx, tpl, f, w):
    """Fill a template; None if a field holds a reserved value."""
    pc = ctx.at
    out = []
    i = 0
    while i < len(tpl):
        if tpl[i] != "{":
            out.append(tpl[i])
            i += 1
            continue
        j = tpl.index("}", i)
        k = tpl[i + 1:j]
        i = j + 1
        if k == "i":
            out.append(f"${f['i']:X}")
        elif k == "hi":
            out.append(f"${f['h'] << 8 | f['i']:X}")
        elif k == "X":
            out.append(f"${ctx.ext():X}")
        elif k in ("d", "D", "S", "s") and k in f and (tpl[j - 2:j] not in ("{S", "{s") or True):
            if k in ("S", "s") and tpl[j + 1:j + 2] == ":":
                out.append("y" if f[k] else "x")
            else:
                out.append("b" if f[k] else "a")
        elif k == "E":
            out.append(EE[f["E"]])
        elif k == "C":
            out.append(CC[f["C"]])
        elif k == "rel":
            d = sx(ctx.ext(), 24)
            t = (pc + d) & 0xFFFFFF
            ctx.info["targets"].append(t)
            out.append(f"${t:X}")
        elif k == "rel9":
            t = (pc + sx(f["a"], 9)) & 0xFFFFFF
            ctx.info["targets"].append(t)
            out.append(f"${t:X}")
        elif k == "abs":
            t = ctx.ext()
            ctx.info["targets"].append(t)
            out.append(f"${t:X}")
        elif k == "a12":
            ctx.info["targets"].append(f["a"])
            out.append(f"${f['a']:X}")
        elif k == "ea":
            s = ea_text(ctx, f["M"], f["R"])
            if s is None:
                return None
            out.append(s)
        elif k == "jea":
            m, r = f["M"], f["R"]
            if m == 6 and r == 0:
                t = ctx.ext()
                ctx.info["targets"].append(t)
                out.append(f"${t:X}")
            else:
                s = ea_text(ctx, m, r)
                if s is None:
                    return None
                ctx.info["indirect"] = s
                out.append(s)
        elif k == "ea4":
            out.append({0: f"(r{f['R']})-n{f['R']}", 1: f"(r{f['R']})+n{f['R']}",
                        2: f"(r{f['R']})-", 3: f"(r{f['R']})+"}[f["M"]])
        elif k == "aa":
            out.append(f"${f['a']:X}")
        elif k == "pp":
            a = 0xFFFFC0 + f["p"]
            ctx.info["periph"].append(a)
            out.append(f"${a:X}")
        elif k == "qq":
            a = 0xFFFF80 + f["q"]
            ctx.info["periph"].append(a)
            out.append(f"${a:X}")
        elif k == "s4":                      # MPYI family: S = x0,y0,x1,y1
            out.append(("x0", "y0", "x1", "y1")[f["s"]])
        elif k == "b":
            out.append(str(f["b"]))
        elif k == "D6":
            r = R6.get(f["D"] if "D" in f else f["d"])
            if r is None:
                return None
            out.append(r)
        elif k == "d6":
            r = R6.get(f["d"])
            if r is None:
                return None
            out.append(r)
        elif k == "e6":
            r = R6.get(f["e"])
            if r is None:
                return None
            out.append(r)
        elif k == "d5":
            r = R5.get(f["d"])
            if r is None:
                return None
            out.append(r)
        elif k == "c5":
            r = RC5.get(f["d"])
            if r is None:
                return None
            out.append(r)
        elif k == "DDDD":
            r = R5.get(f["D"])
            if r is None:
                return None
            out.append(r)
        elif k == "dd4":
            v = f["d"]
            out.append(f"n{v & 7}" if v & 8 else f"r{v & 7}")
        elif k == "R":
            out.append(str(f["R"]))
        elif k in ("t", "T"):
            out.append(str(f[k]))
        elif k == "sss":
            r = SSS.get(f["s"])
            if r is None:
                return None
            out.append(r)
        elif k == "SSS":
            r = SSS.get(f["S"])
            if r is None:
                return None
            out.append(r)
        elif k == "qqq":
            r = QQQ_LO.get(f["q"])
            if r is None:
                return None
            out.append(r)
        elif k == "g":
            r = {0: None, 4: "x0", 5: "y0", 6: "x1", 7: "y1"}.get(f["g"])
            out.append(r if r else ("b" if not f["d"] else "a"))
        elif k == "JJ":
            out.append(QQ3[f["J"]])
        elif k == "JJJ":
            r = JJJ_SRC.get(f["J"]) or ("b" if not f["d"] else "a") if f["J"] in (0, 4, 5, 6, 7) else None
            if f["J"] == 0:
                r = "b" if not f["d"] else "a"
            if r is None:
                return None
            out.append(r)
        elif k == "k":
            out.append("-" if f["k"] else "+")
        elif k == "Q4":
            out.append(QQQQ[f["Q"]])
        elif k == "QQ":
            out.append(QQ[f["Q"]])
        elif k == "qq" and False:
            pass
        elif k == "W":
            # W = 1 writes the register/peripheral (a read of memory into it)
            out.append(" ")
            ctx._w = f["W"]
        elif k == "su":
            out.append({0: "ss", 2: "su", 3: "uu"}.get(f["s"], "?"))
        elif k == "su2":
            out.append("su" if not f["s"] else "uu")
        elif k == "a7":
            out.append(f"${f['a']:X}")
        elif k == "a7s":
            out.append(str(sx(f["a"], 7)))
        else:
            raise KeyError(k)
    text = re.sub(r"\b[xyplXYPL]:#", "#", "".join(out))
    if getattr(ctx, "_w", None) is not None:
        # MOVE-family templates read "src,dst" for W=1 (into the register);
        # W=0 writes the register out: swap the two operands.
        head, _, ops = text.partition(" ")
        ops = ops.strip()
        if ctx._w == 0:
            a, b = _split2(ops)
            ops = f"{b},{a}"
        text = f"{head} {ops}"
    return text


def _split2(ops):
    depth = 0
    for i, ch in enumerate(ops):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch == "," and depth == 0:
            # an x:(r+n) operand holds no top-level comma
            return ops[:i], ops[i + 1:]
    return ops, ""


# ------------------------------------------------------------ parallel

def alu_text(op):
    if op & 0x80:
        q, d, k = op >> 4 & 7, op >> 3 & 1, op & 7
        name = ("mac" if k & 2 else "mpy") + ("r" if k & 1 else "")
        return f"{name} {'-' if k & 4 else ''}{QQQ1[q]},{'b' if d else 'a'}"
    j, d, k = op >> 4 & 7, op >> 3 & 1, op & 7
    dst = "b" if d else "a"
    other = "a" if d else "b"
    if op == 0x00:
        return "move"
    if op == 0x15:
        return "maxm a,b"
    if op == 0x1D:
        return "max a,b"
    if j >= 4:
        return f"{ALU_HI[k]} {JJJ_SRC[j]},{dst}"
    name = ALU0.get((j, k))
    if name is None:
        return None
    parts = name.split()
    if len(parts) == 1:
        return f"{parts[0]} {dst}"
    src = {"s": other, "x": "x", "y": "y"}[parts[1]]
    return f"{parts[0]} {src},{dst}"


def pmove_text(ctx, w):
    f = w >> 8
    if f == 0x2000:
        return ""
    top3 = f >> 13
    if top3 == 0b001:
        if f >> 10 & 7 == 0:                       # 001000eeeeeddddd: R or U
            e, d = f >> 5 & 0x1F, f & 0x1F
            if e == 0b00010 and (f >> 5) & 0x1F == 2 and d >> 5 == 0:
                pass
            if (f & 0xFFE0) == 0x2020:             # 00100000001uCCCC: IFcc(.U)
                return f"if{CC[f & 0xF]}{'.u' if f & 0x10 else ''}"
            if (f & 0xFFE0) == 0x2040:             # 0010000001 0MMRRR: U
                m, r = f >> 3 & 3, f & 7
                return {0: f"(r{r})-n{r}", 1: f"(r{r})+n{r}", 2: f"(r{r})-", 3: f"(r{r})+"}[m]
            if e in R5 and d in R5:
                return f"{R5[e]},{R5[d]}"
            return None
        d = f >> 8 & 0x1F
        if d not in R5:
            return None
        return f"#${f & 0xFF:X},{R5[d]}"
    if top3 >> 1 == 0b01:                          # 01..: X:, Y: or L:
        w_, mode = f >> 7 & 1, f >> 6 & 1
        if (f >> 12 & 3) == 0 and not (f >> 10 & 1):  # 0100L0LL: L:
            reg = LLL[(f >> 11 & 1) << 2 | (f >> 8 & 3)]
            space = "l"
        else:
            reg = R5.get((f >> 11 & 3) << 3 | (f >> 8 & 7))
            space = "y" if f >> 11 & 1 and False else None
            space = "y" if (f >> 10 & 1) and False else space
            # 01dd0ddd = X, 01dd1ddd = Y: the space bit is bit 11 of the field
            reg = R5.get((f >> 12 & 3) << 3 | (f >> 8 & 7))
            space = "y" if f >> 11 & 1 else "x"
            if reg is None:
                return None
        if mode:
            ea = ea_text(ctx, f >> 3 & 7, f & 7)
        else:
            ea = f"${f & 0x3F:X}"
        if ea is None:
            return None
        if space == "l" and ea.startswith("#"):
            return None
        mem = ea if ea.startswith("#") else f"{space}:{ea}"
        return f"{mem},{reg}" if w_ else f"{reg},{mem}"
    if top3 == 0 and f >> 12 == 1:                 # 0001: X:R or R:Y
        wbit, side = f >> 7 & 1, f >> 6 & 1
        ea = ea_text(ctx, f >> 3 & 7, f & 7)
        if ea is None:
            return None
        if side == 0:                              # 0001ffdF W0MMMRRR: X:R
            s1 = ["x0", "x1", "a", "b"][f >> 10 & 3]
            dacc = "b" if f >> 9 & 1 else "a"
            d2 = "y1" if f >> 8 & 1 else "y0"
            mem = f"x:{ea}"
            first = f"{mem},{s1}" if wbit else f"{s1},{mem}"
            return f"{first} {dacc},{d2}"
        s1 = "b" if f >> 11 & 1 else "a"           # 0001deff W1MMMRRR: R:Y
        d1 = "x1" if f >> 10 & 1 else "x0"
        s2 = ["y0", "y1", "a", "b"][f >> 8 & 3]
        mem = f"y:{ea}"
        second = f"{mem},{s2}" if wbit else f"{s2},{mem}"
        return f"{s1},{d1} {second}"
    if f >> 9 == 0b0000100:                        # 0000100d x0MMMRRR: class II
        d = "b" if f >> 8 & 1 else "a"
        ea = ea_text(ctx, f >> 3 & 7, f & 7)
        if ea is None:
            return None
        if f >> 7 & 1:
            return f"y0,{d} {d},y:{ea}"
        return f"{d},x:{ea} x0,{d}"
    if f >> 15:                                    # 1wmmeeff WrrMMRRR: X:Y:
        wx, mmx, ee = f >> 14 & 1, f >> 12 & 3, f >> 10 & 3
        ff, wy, rr = f >> 8 & 3, f >> 7 & 1, f >> 5 & 3
        mmy, rx = f >> 3 & 3, f & 7
        ry = rr + (0 if rx >= 4 else 4)
        modes = {0: "{r}", 1: "{r}+n{n}", 2: "{r}-", 3: "{r}+"}
        def eax(m, r):
            return {0: f"(r{r})", 1: f"(r{r})+n{r}", 2: f"(r{r})-", 3: f"(r{r})+"}[m]
        xr = ["x0", "x1", "a", "b"][ee]
        yr = ["y0", "y1", "a", "b"][ff]
        xm, ym = f"x:{eax(mmx, rx)}", f"y:{eax(mmy, ry)}"
        xs = f"{xm},{xr}" if wx else f"{xr},{xm}"
        ys = f"{ym},{yr}" if wy else f"{yr},{ym}"
        return f"{xs} {ys}"
    return None


# ------------------------------------------------------------ decode

def dis(words, at):
    w = words[at]
    ctx = Ctx(words, at)
    is_par = (w >> 20) != 0 or ((w >> 17) == 0b0000100 and not (w >> 14 & 1))
    if not is_par:
        for _, mask, val, fields, tpl in TABLE:
            if w & mask == val:
                f = {k: _field(w, b) for k, b in fields.items()}
                ctx2 = Ctx(words, at)
                ctx2._w = None
                txt = render(ctx2, tpl, f, w)
                if txt is not None:
                    _flow(ctx2, txt)
                    return txt, ctx2.n, ctx2.info
        return f"dc ${w:06X}", 1, ctx.info
    alu = alu_text(w & 0xFF)
    mv = pmove_text(ctx, w)
    if alu is None or mv is None:
        return f"dc ${w:06X}", 1, Ctx(words, at).info
    txt = (alu + (" " + mv if mv else "")).replace("move ", "move ")
    if alu == "move" and not mv:
        txt = "move"
    return txt, ctx.n, ctx.info


def _flow(ctx, txt):
    op = txt.split()[0]
    i = ctx.info
    if op in ("rts", "rti"):
        i["indirect"] = op
    if op.startswith(("do", "dor")) and "forever" not in txt or op in ("do", "dor"):
        if op in ("do", "dor") and i["targets"]:
            i["loop"] = i["targets"][-1]
    if op.startswith(("b", "j")) and " r" in txt and op in ("bra", "bsr") + tuple("b" + c for c in CC) + tuple("bs" + c for c in CC):
        i["indirect"] = txt.split()[-1]


def listing(words, origin=0):
    at = 0
    out = []
    while at < len(words):
        txt, n, info = dis(words, at)
        raw = " ".join(f"{words[at + k]:06X}" for k in range(n) if at + k < len(words))
        out.append((origin + at, raw, txt, info))
        at += n
    return out


def main():
    data = open(sys.argv[1], "rb").read()
    words = list(struct.unpack(f"<{len(data) // 4}I", data[:len(data) // 4 * 4]))
    origin = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
    for a, raw, txt, _ in listing(words, origin):
        print(f"{a:04X}  {raw:<15} {txt}")


if __name__ == "__main__":
    main()
