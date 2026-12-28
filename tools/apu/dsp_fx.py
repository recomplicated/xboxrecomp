"""A GP effects chain, run two ways: an interpreter and a C translation of
the same code, checked against each other.

    python dsp_fx.py run   <code> <state> [--frames N]   interpreter only
    python dsp_fx.py emit  <code> [-o out.c]             C translation
    python dsp_fx.py check <code> <state> [--frames N]   both, compared

<code> is what DirectSound uploads to P:$171 (an effects image's code, all
effects in a row and a closing rts), as raw 32-bit words; <state> is the
state it uploads to X:$80. The chain is called once per frame and returns
with that rts. Its branches are all relative, so P addresses are taken
as offsets from $171.

The semantics are the DSP56300 Family Manual's, for the instructions the
games' effects use; anything else stops the interpreter and the
translator with an error, so a new effect cannot pass by accident. The
GP's DMA engine (registers $FFFFD4-$FFFFD7, end-of-list flag in $FFFFC5)
follows xemu's dsp_dma.c (from xemu, unverified) where the console has
not been checked: a list runs in full when started. The console checked
(lab titles fx v1 and gp v5, 2026-12-12): all 24 distinct effects of ten
games bit-exact with this model, scratch formats 2 and 6, Y from DSP
address $1800, and X:$1400-$17FF being the same words as X:$0C00-$0FFF.
The check here proves the translation matches the interpreter. The C side
uses the runtime's own header, src/apu/apu_gp_chain.h.
"""
import argparse
import os
import random
import re
import struct
import subprocess
import sys
import tempfile

import dsp56k_dis as dis

M24 = 0xFFFFFF
M56 = (1 << 56) - 1
XSIZE, YSIZE = 0x2000, 0x800
SCRATCH = 8 << 20
SR_C, SR_V, SR_Z, SR_N = 1, 2, 4, 8
SR_SM = 1 << 20
SR_S0, SR_S1 = 1 << 10, 1 << 11             # scaling: down, up
ALU_OPS = {"add", "sub", "cmp", "mpy", "mac", "macr", "clr", "asl", "asr", "abs", "neg", "max", "tfr"}
SS_DEPTH = 16
BUDGET = 2_000_000                           # instructions a chain call may take
MIXBUF, MIXBUF_ALT, MIXBUF_WORDS = 0x0C00, 0x1400, 0x400
LOAD_AT = 0x171                              # P address of the chain
STATE_AT = 0x80                              # X address of its state


class Unsupported(Exception):
    pass


def mixbuf(a):
    """X:$1400-$17FF are the words of X:$0C00-$0FFF (console, gp v5)."""
    return a - (MIXBUF_ALT - MIXBUF) if MIXBUF_ALT <= a < MIXBUF_ALT + MIXBUF_WORDS else a


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


# ----------------------------------------------------------------- parse

REG24 = {f"{c}{i}" for c in "xy" for i in "01"}
AREG = {f"{c}{i}" for c in "rnm" for i in range(8)}
ACC = {"a", "b"}
ACCPART = {f"{c}{i}" for c in "ab" for i in "012"}


def operand(t):
    """Text operand -> tuple."""
    t = t.strip()
    if t in ACC or t in REG24 or t in AREG or t in ACCPART or t in ("sr", "lc", "la", "mr", "ccr"):
        return ("reg", t)
    m = re.fullmatch(r"([+-]?)#\$([0-9A-F]+)", t)
    if m:
        return ("imm", int(m.group(2), 16), m.group(1))
    m = re.fullmatch(r"([xy]):(.*)", t)
    if m:
        sp, ea = m.groups()
        if re.fullmatch(r"\$[0-9A-F]+", ea):
            return ("mem", sp, "abs", int(ea[1:], 16))
        m2 = re.fullmatch(r"\(r(\d)\)(\+n\d|-n\d|\+|-)?", ea)
        if m2:
            r, post = int(m2.group(1)), m2.group(2) or ""
            return ("mem", sp, {"": "ind", "+": "inc", "-": "dec", "+n": "incn",
                                "-n": "decn"}[post[:2] if post[1:2] == "n" else post], r)
        m2 = re.fullmatch(r"\(r(\d)\+n(\d)\)", ea)
        if m2:
            return ("mem", sp, "idxn", int(m2.group(1)))
        m2 = re.fullmatch(r"\(r(\d)\+(-?)(\$?)(-?[0-9A-F]+)\)", ea)
        if m2:
            r, neg, hx, v = m2.groups()
            v = int(v, 16 if hx else 10)
            return ("mem", sp, "disp", int(r), -v if neg else v)
    m = re.fullmatch(r"\(r(\d)\+(-?)(\$?)(-?[0-9A-F]+)\)", t)
    if m:
        r, neg, hx, v = m.groups()
        v = int(v, 16 if hx else 10)
        return ("lea", int(r), -v if neg else v)
    raise Unsupported(f"operand {t!r}")


def parse(words):
    """-> list of (addr, length, op, operands, cond) in address order."""
    prog = []
    for addr, raw, txt, info in dis.listing(words):
        n = len(raw.split())
        cond = None
        m = re.fullmatch(r"(.*) if(\w\w)(\.u)?", txt)
        if m:
            txt, cond = m.group(1), m.group(2)
            if m.group(3):
                raise Unsupported(f"{addr:04X} IFcc.U")
        toks = txt.split()
        pm = []
        if toks[0] in ALU_OPS and len(toks) > 2:
            pm, txt = toks[2:], " ".join(toks[:2])
        elif toks[0] == "move" and len(toks) > 2:
            pm, txt = toks[1:], "pmove"
        if pm and cond:
            raise Unsupported(f"{addr:04X} IFcc with parallel moves")
        pmoves = []
        for mv in pm:
            a_, b_ = mv.split(",")
            pmoves.append((operand(a_), operand(b_)))
        parts = txt.split(None, 1)
        op = parts[0]
        # absolute forms the lab's own programs use; the listing shows absolute targets for both
        op = {"do": "dor", "jsr": "bsr", "jmp": "bra", "jclr": "brclr", "jset": "brset"}.get(op, op)
        args = parts[1].split(",") if len(parts) > 1 else []
        if op == "move" and len(args) == 1 and re.fullmatch(r"\(r\d\)[+-]", args[0].strip()):
            op, args = "rupd", ["x:" + args[0].strip()]     # an address update, no data moved
        # bit numbers and branch targets are plain
        ops = []
        for a in args:
            a = a.strip()
            if re.fullmatch(r"#\d+", a) and op[:2] in ("bs", "bc", "br", "jc", "js") or \
                    re.fullmatch(r"#\d+", a) and op in ("bset", "bclr", "brset", "brclr"):
                ops.append(("bit", int(a[1:])))
            elif re.fullmatch(r"\$[0-9A-F]+", a) and (op in ("bsr", "bra", "dor") or op.startswith(("b", "j"))) \
                    and a is args[-1].strip() and op not in ("bset", "bclr"):
                ops.append(("target", int(a[1:], 16)))
            else:
                ops.append(operand(a))
        prog.append((addr, n, op, ops, cond, words[addr], txt, pmoves))
    return prog


# ---------------------------------------------------------- interpreter

class Machine:
    """State shared by the interpreter and, through dump(), the C side."""

    def __init__(self):
        self.x = [0] * XSIZE
        self.y = [0] * YSIZE
        self.a = self.b = 0                     # signed 56-bit
        self.reg = {k: 0 for k in REG24 | AREG}
        for i in range(8):
            self.reg[f"m{i}"] = M24
        self.sr = 0
        self.scratch = bytearray(SCRATCH)
        self.dma_next = self.dma_start = self.dma_ctl = self.dma_cfg = 0
        self.irq = 0
        self.eol = 0
        self.icount = 0
        self.ssmax = 0
        self.cover = {}                     # edge cases reached

    def hit(self, k):
        self.cover[k] = self.cover.get(k, 0) + 1


def acc_raw(v):
    return v & M56


def acc_set_field(v, part, val):
    raw = v & M56
    if part == "0":
        raw = (raw & ~M24) | (val & M24)
    elif part == "1":
        raw = (raw & ~(M24 << 24)) | ((val & M24) << 24)
    else:
        raw = (raw & ~(0xFF << 48)) | ((val & 0xFF) << 48)
    return sx(raw, 56)


def acc_get_field(v, part):
    raw = v & M56
    if part == "0":
        return raw & M24
    if part == "1":
        return (raw >> 24) & M24
    return sx(raw >> 48, 8) & M24


def scaled(v, sr):
    """An accumulator as the data bus sees it: shifted by the scaling mode."""
    if sr & SR_S1:
        return v << 1
    if sr & SR_S0:
        return v >> 1
    return v


def round_bits(sr):
    """Bits below the rounding boundary (23 unscaled, 22 scale up, 24 down)."""
    return 24 - (1 if sr & SR_S1 else 0) + (1 if sr & SR_S0 else 0)


def limit24(v, m=None):
    if m is not None:
        v = scaled(v, m.sr)
    if v >= 1 << 47 or v < -(1 << 47):
        if m:
            m.hit("limit")
        return 0x7FFFFF if v > 0 else 0x800000
    return (v >> 24) & M24


def sat(m, v, rounded=False):
    if not m.sr & SR_SM:
        return v, False
    raw = v & M56
    e7, e0, b47 = raw >> 55 & 1, raw >> 48 & 1, raw >> 47 & 1
    if e7 == e0 == b47:
        return v, False
    m.hit("saturate")
    if e7 == 0:
        return ((0x7FFFFF << 24) if rounded else (1 << 47) - 1), True
    return -(1 << 47), True


def wrap56(v):
    return sx(v, 56), not (-(1 << 55) <= v < (1 << 55))


def set_flags(m, v, ovf, carry=None):
    sr = m.sr & ~(SR_N | SR_Z | SR_V)
    if v & (1 << 55) or v < 0:
        sr |= SR_N
    if v == 0:
        sr |= SR_Z
    if ovf:
        sr |= SR_V
    if carry is not None:
        sr = (sr & ~SR_C) | (SR_C if carry else 0)
    m.sr = sr


def cond_true(m, cc):
    n, z, v, c = (m.sr & SR_N) != 0, (m.sr & SR_Z) != 0, (m.sr & SR_V) != 0, (m.sr & SR_C) != 0
    t = {"eq": z, "ne": not z, "lt": n != v, "ge": n == v, "gt": not z and n == v,
         "le": z or n != v, "mi": n, "pl": not n, "cs": c, "cc": not c, "lo": c, "hs": not c}
    if cc not in t:
        raise Unsupported(f"condition {cc}")
    return t[cc]


class Interp:
    def __init__(self, words):
        self.prog = parse(words)
        self.at = {p[0]: i for i, p in enumerate(self.prog)}
        self.end = len(words)

    # memory -------------------------------------------------------
    def ea(self, m, o, write=False):
        """-> (space, address); applies the address update."""
        _, sp, mode, *rest = o
        if mode == "abs":
            return sp, rest[0]
        r = rest[0]
        rn, nn = f"r{r}", f"n{r}"
        if mode != "disp" and m.reg[f"m{r}"] != M24:
            raise Unsupported(f"m{r} = {m.reg[f'm{r}']:06X}")
        if mode == "disp" and m.reg[f"m{r}"] != M24:
            raise Unsupported(f"m{r} = {m.reg[f'm{r}']:06X}")
        a = m.reg[rn]
        if mode == "ind":
            return sp, a
        if mode == "disp":
            return sp, (a + rest[1]) & M24
        if mode == "idxn":
            return sp, (a + m.reg[nn]) & M24
        step = {"inc": 1, "dec": -1, "incn": m.reg[nn], "decn": -m.reg[nn]}[mode]
        m.reg[rn] = (a + step) & M24
        return sp, a

    def rd(self, m, sp, a):
        if a >= 0xFFFF80:
            return self.periph_rd(m, a)
        mem, size = (m.x, XSIZE) if sp == "x" else (m.y, YSIZE)
        if a >= size:
            raise Unsupported(f"read {sp}:{a:06X}")
        return mem[mixbuf(a) if sp == "x" else a]

    def wr(self, m, sp, a, v):
        if a >= 0xFFFF80:
            return self.periph_wr(m, a, v & M24)
        mem, size = (m.x, XSIZE) if sp == "x" else (m.y, YSIZE)
        if a >= size:
            raise Unsupported(f"write {sp}:{a:06X}")
        mem[mixbuf(a) if sp == "x" else a] = v & M24

    # peripherals (xemu's layout, unverified) ------------------------
    def periph_rd(self, m, a):
        if a == 0xFFFFC5:
            return m.irq | (0x80 if m.eol else 0)
        if a == 0xFFFFD4:
            return m.dma_next
        if a == 0xFFFFD5:
            return m.dma_start
        if a == 0xFFFFD6:
            return m.dma_ctl
        if a == 0xFFFFD7:
            return m.dma_cfg
        raise Unsupported(f"peripheral read {a:06X}")

    def periph_wr(self, m, a, v):
        if a == 0xFFFFC5:
            m.irq &= ~v
            if v & 0x80:
                m.eol = 0
        elif a == 0xFFFFD4:
            m.dma_next = v
        elif a == 0xFFFFD5:
            m.dma_start = v
        elif a == 0xFFFFD7:
            m.dma_cfg = v
        elif a == 0xFFFFD6:
            act = v & 7
            if act == 1:
                m.dma_ctl = (m.dma_ctl | 0x10) & ~0x20
            elif act == 2:
                m.dma_ctl = (m.dma_ctl | 0x20) & ~0x10
            elif act == 3:
                m.dma_ctl |= 0x08
            elif act == 4:
                m.dma_ctl &= ~0x08
            else:
                raise Unsupported(f"DMA action {v:X}")
            self.dma_run(m)
        else:
            raise Unsupported(f"peripheral write {a:06X}")

    def dma_run(self, m):
        if not m.dma_ctl & 0x10 or m.dma_ctl & 0x08:
            return
        while not m.dma_next & 0x4000:         # the list runs to its end node; the C5 flag only reports it
            node = m.dma_next & 0x3FFF
            if node + 7 > XSIZE:
                raise Unsupported(f"DMA node {node:X}")
            nxt, ctl, count, doff, soff, sbase, ssize = m.x[node:node + 7]
            ssize += 1
            m.dma_next = nxt
            if nxt & 0x4000:
                m.eol = 1
            if ctl & 0x200C or ctl & 1:
                raise Unsupported(f"DMA control {ctl:06X}")
            fmt, buf, out = ctl >> 10 & 7, ctl >> 5 & 0xF, ctl >> 1 & 1
            # DSP address: $0000 X, $1800 Y (from xemu, unverified; the Y side checked by fx v1)
            mem, base = (m.y, 0x1800) if doff >= 0x1800 else (m.x, 0)
            if fmt not in (2, 6) or buf not in (0xE, 0xF) or doff + count > base + len(mem) \
                    or (base == 0 and doff + count > 0x1800):
                raise Unsupported(f"DMA control {ctl:06X} at {doff:X}")
            doff -= base
            size = count * 4
            if buf == 0xE:
                if soff >= ssize:
                    soff = 0
                addrs = []
                for i in range(count):
                    addrs.append(sbase + soff)
                    soff += 4
                    if soff >= ssize:
                        soff = 0
            else:
                addrs = [soff + 4 * i for i in range(count)]   # linear: word 4 is the address (gp v5)
            # format 2: the 24 bits in the top of each 32-bit word (console, fx v1);
            # format 6: the low 24 bits, no sign extension (console, gp v5)
            shift = 8 if fmt == 2 else 0
            for i, sa in enumerate(addrs):
                if sa + 4 > SCRATCH:
                    raise Unsupported(f"scratch {sa:X}")
                a = mixbuf(doff + i) if base == 0 else doff + i
                if out:
                    struct.pack_into("<I", m.scratch, sa, mem[a] << shift)
                else:
                    mem[a] = struct.unpack_from("<I", m.scratch, sa)[0] >> shift & M24
            if ctl & 0x10:
                m.x[node + 4] = soff & M24
            del size

    # registers ----------------------------------------------------
    def get(self, m, o):
        """24-bit source value."""
        k = o[0]
        if k == "imm":
            return o[1] & M24
        if k == "mem":
            sp, a = self.ea(m, o)
            return self.rd(m, sp, a)
        r = o[1]
        if r in ACC:
            return limit24(getattr(m, r), m)
        if r in ACCPART:
            return acc_get_field(getattr(m, r[0]), r[1])
        if r == "sr":
            return m.sr
        return m.reg[r]

    def put(self, m, o, v):
        k = o[0]
        if k == "mem":
            sp, a = self.ea(m, o, True)
            return self.wr(m, sp, a, v)
        r = o[1]
        v &= M24
        if r in ACC:
            setattr(m, r, sx(v, 24) << 24)
        elif r in ACCPART:
            setattr(m, r[0], acc_set_field(getattr(m, r[0]), r[1], v))
        elif r == "sr":
            m.sr = v
        else:
            m.reg[r] = v

    def alu_src(self, m, o):
        """Source of add/sub/cmp, aligned to the accumulator."""
        if o[0] == "reg" and o[1] in ACC:
            return getattr(m, o[1])
        return sx(self.get(m, o), 24) << 24

    # one instruction ------------------------------------------------
    def step(self, m, i, stack):
        """Parallel moves read their sources before the ALU and write after."""
        p = self.prog[i]
        pmoves, n = p[7], p[1]
        if not pmoves:
            return self.exec1(m, i, stack)
        vals = []
        for s_, d_ in pmoves:
            if s_[0] == "imm" and n == 1 and d_[0] == "reg" and (d_[1] in REG24 or d_[1] in ACC):
                vals.append((s_[1] << 16) & M24)
            else:
                vals.append(self.get(m, s_))
        nxt = self.exec1(m, i, stack) if p[2] != "pmove" else p[0] + n
        for (s_, d_), v in zip(pmoves, vals):
            self.put(m, d_, v)
        return nxt

    def exec1(self, m, i, stack):
        addr, n, op, ops, cond, w0, txt, pmoves = self.prog[i]
        nxt = addr + n
        if cond is not None and not cond_true(m, cond):
            return nxt
        if op == "nop":
            pass
        elif op in ("move", "movec", "movep"):
            if len(ops) != 2:
                raise Unsupported(f"{addr:04X} {txt}")
            s, d = ops
            if s[0] == "imm" and n == 1 and op == "move" and d[0] == "reg" and \
                    (d[1] in REG24 or d[1] in ACC):
                v = (s[1] << 16) & M24              # short immediate: a fraction
            else:
                v = self.get(m, s)                  # an accumulator is limited on the way (move b,a too)
            self.put(m, d, v)
        elif op == "lua":
            _, r, off = ops[0]
            m.reg[ops[1][1]] = (m.reg[f"r{r}"] + off) & M24
        elif op in ("add", "sub", "cmp"):
            s, d = ops
            dv = getattr(m, d[1])
            sv = self.alu_src(m, s)
            r = dv + sv if op == "add" else dv - sv
            rw, ovf = wrap56(r)
            if op == "cmp":
                set_flags(m, rw, ovf)
            else:
                rs, satd = sat(m, rw)
                setattr(m, d[1], rs)
                set_flags(m, rs, ovf or satd)
        elif op in ("mpy", "mac", "macr", "mpyi"):
            if op == "mpyi":
                (_, imm, sign), s2, d = ops
                f1, f2 = sx(imm, 24), sx(self.get(m, s2), 24)
                neg = sign == "-"
            else:
                s1, s2, d = ops
                neg = False
                f1, f2 = sx(self.get(m, s1), 24), sx(self.get(m, s2), 24)
            p = f1 * f2 * 2
            if neg:
                p = -p
            r = p if op in ("mpy", "mpyi") else getattr(m, d[1]) + p
            rw, ovf = wrap56(r)
            if op == "macr":
                rb = round_bits(m.sr)
                low, half = rw & ((1 << rb) - 1), 1 << (rb - 1)
                if low == half:
                    m.hit("round-half")
                if rb != 24:
                    m.hit("round-scaled")
                rw -= low
                if low > half or (low == half and (rw >> rb) & 1):
                    rw += 1 << rb
                rw, o2 = wrap56(rw)
                ovf = ovf or o2
            rs, satd = sat(m, rw, op == "macr")
            setattr(m, d[1], rs)
            set_flags(m, rs, ovf or satd)
        elif op == "clr":
            setattr(m, ops[0][1], 0)
            if cond is None:
                set_flags(m, 0, False)
        elif op == "and":
            (_, imm, _), d = ops
            v = getattr(m, d[1])
            a1 = acc_get_field(v, "1") & imm
            nv = acc_set_field(v, "1", a1)
            setattr(m, d[1], nv)
            sr = m.sr & ~(SR_N | SR_Z | SR_V)
            if a1 & 0x800000:
                sr |= SR_N
            if a1 == 0:
                sr |= SR_Z
            m.sr = sr
        elif op in ("asl", "asr"):
            if len(ops) == 1:
                k, s, d = 1, ops[0], ops[0]
            else:
                c, s, d = ops
                k = c[1] if c[0] == "imm" else self.get(m, c) & 0x3F
            v = getattr(m, s[1])
            raw = v & M56
            if op == "asl":
                r = sx(raw << k, 56)
                carry = bool(k and raw >> (56 - k) & 1)
                top = raw >> (55 - k) if k else 0
                ovf = bool(k) and top not in (0, (1 << (k + 1)) - 1)
            else:
                r = v >> k
                carry = bool(k and raw >> (k - 1) & 1)
                ovf = False
            rs, satd = sat(m, r)
            setattr(m, d[1], rs)
            set_flags(m, rs, ovf or satd, carry)
        elif op == "or":
            (_, imm, _), d = ops
            v = getattr(m, d[1])
            a1 = acc_get_field(v, "1") | imm
            setattr(m, d[1], acc_set_field(v, "1", a1))
            sr = m.sr & ~(SR_N | SR_Z | SR_V)
            if a1 & 0x800000:
                sr |= SR_N
            if a1 == 0:
                sr |= SR_Z
            m.sr = sr
        elif op in ("andi", "ori"):
            (_, imm, _), (_, r) = ops
            sh = {"mr": 8, "ccr": 0}[r]
            if op == "andi":
                m.sr &= (imm << sh) | ~(0xFF << sh) & M24
            else:
                m.sr |= imm << sh
            if m.sr & SR_S1:
                m.hit("scale-up")
            if m.sr & SR_S0:
                m.hit("scale-down")
        elif op in ("abs", "neg"):
            d = ops[0][1]
            v = getattr(m, d)
            r = -v if op == "neg" or v < 0 else v
            rw, ovf = wrap56(r)
            rs, satd = sat(m, rw)
            setattr(m, d, rs)
            set_flags(m, rs, ovf or satd)
        elif op == "max":
            (_, sa), (_, da) = ops
            if sa != "a" or da != "b":
                raise Unsupported(f"{addr:04X} {txt}")
            done = m.b - m.a <= 0
            if done:
                m.b = m.a
            m.sr = (m.sr & ~SR_C) | (0 if done else SR_C)
        elif op == "rep":
            pass                                    # run() repeats the next instruction
        elif op == "rupd":
            self.ea(m, ops[0])
        elif op in ("bset", "bclr"):
            (_, b), o = ops
            if o[0] == "mem":
                sp, a = self.ea(m, o)
                v = self.rd(m, sp, a)
                v = v | 1 << b if op == "bset" else v & ~(1 << b)
                self.wr(m, sp, a, v)
            else:
                v = self.get(m, o)
                v = v | 1 << b if op == "bset" else v & ~(1 << b)
                self.put(m, o, v)
        elif op in ("brset", "brclr"):
            (_, b), o, (_, t) = ops
            v = self.get(m, o)
            if bool(v >> b & 1) == (op == "brset"):
                return t
        elif op == "bra":
            return ops[0][1]
        elif op[0] == "b" and op[1:] in ("eq", "ne", "lt", "ge", "gt", "le", "mi", "pl", "cs", "cc"):
            if cond_true(m, op[1:]):
                return ops[0][1]
        elif op == "bsr":
            if stack and stack[-1][0] == "loop" and stack[-1][2] == nxt - 1:
                # a call ending at LA (manual A.3.1: "not guaranteed"): the console does the
                # loop check on the return address (seen in one title's effect; console, fx v1)
                m.hit("call-at-la")
                _, start, la, cnt = stack[-1]
                if cnt > 1:
                    stack[-1] = ("loop", start, la, cnt - 1)
                    nxt = start
                else:
                    stack.pop()
            stack.append(("call", nxt))
            m.ssmax = max(m.ssmax, ss_depth(stack))
            if ss_depth(stack) > SS_DEPTH:
                raise Unsupported("system stack overflow")
            return ops[0][1]
        elif op == "rts":
            if not stack:
                return self.end             # the chain returns to DirectSound's program
            if stack[-1][0] != "call":
                raise Unsupported(f"{addr:04X} rts inside a loop")
            return stack.pop()[1]
        elif op == "dor":
            c, (_, la) = ops
            cnt = c[1] if c[0] == "imm" else self.get(m, c)
            if cnt == 0:
                m.hit("loop-zero")
                return la + 1               # LA is the loop's last word
            stack.append(("loop", nxt, la, cnt))
            m.ssmax = max(m.ssmax, ss_depth(stack))
            if ss_depth(stack) > SS_DEPTH:
                raise Unsupported("system stack overflow")
        else:
            raise Unsupported(f"{addr:04X} {txt}")
        return nxt

    def run(self, m, budget=BUDGET):
        stack = []
        limit = m.icount + budget             # per call, as the C side
        pc = 0
        while pc != self.end:
            i = self.at.get(pc)
            if i is None:
                raise Unsupported(f"jump into the middle of an instruction at {pc:04X}")
            nxt = self.step(m, i, stack)
            m.icount += 1
            if self.prog[i][2] == "rep":
                c = self.prog[i][3][0]
                cnt = c[1] if c[0] == "imm" else self.get(m, c)
                if cnt == 0:
                    raise Unsupported("rep with a zero count")
                i = self.at[nxt]
                for _ in range(cnt):
                    r = self.step(m, i, stack)
                    m.icount += 1
                if r != self.prog[i][0] + self.prog[i][1]:
                    raise Unsupported("rep of a branch")
                nxt = r
            if m.icount > limit:
                raise Unsupported("instruction budget exceeded")
            # the loop check: only when the instruction at LA ran and fell through
            addr = self.prog[i][0]
            # LA is the address of the loop's last word, which may be an extension word
            if nxt == addr + self.prog[i][1] and stack and stack[-1][0] == "loop" and stack[-1][2] == nxt - 1:
                _, start, la, cnt = stack[-1]
                if cnt > 1:
                    stack[-1] = ("loop", start, la, cnt - 1)
                    nxt = start
                else:
                    stack.pop()
            pc = nxt
        if stack:
            raise Unsupported(f"chain ended with {len(stack)} stack entries")


def ss_depth(stack):
    return sum(2 if e[0] == "loop" else 1 for e in stack)


# ------------------------------------------------------------- C side

C_HEADER = '#include "apu_gp_chain.h"\n'


class Emit:
    def __init__(self, words, name):
        self.prog = parse(words)
        self.at = {p[0]: i for i, p in enumerate(self.prog)}
        self.end = len(words)
        self.name = name
        self.returns = []
        las = [o[1][1] for p in self.prog if p[2] == "dor" for o in [p[3]]]
        if len(set(las)) != len(las):
            raise Unsupported("two loops end at one address")
        self.loop_start = {p[3][1][1]: p[0] + p[1] for p in self.prog if p[2] == "dor"}

    def reg(self, r):
        if r in REG24 or r in AREG or r == "sr":
            return r
        raise Unsupported(r)

    def ea(self, o):
        """-> (C statements before, (y flag, address expression))."""
        _, sp, mode, *rest = o
        y = 1 if sp == "y" else 0
        if mode == "abs":
            return "", (y, f"0x{rest[0]:X}u")
        r = rest[0]
        chk = f"if (m{r} != M24) {{ s->err = 30; goto out; }} "
        if mode == "ind":
            return chk, (y, f"r{r}")
        if mode == "disp":
            return chk, (y, f"((r{r} + (uint32_t){rest[1]}) & M24)")
        if mode == "idxn":
            return chk, (y, f"((r{r} + n{r}) & M24)")
        step = {"inc": "1u", "dec": "(uint32_t)-1", "incn": f"n{r}", "decn": f"(uint32_t)-n{r}"}[mode]
        return chk + f"ea = r{r}; r{r} = (r{r} + {step}) & M24; ", (y, "ea")

    def get(self, o):
        """-> (pre, expression) 24-bit value."""
        k = o[0]
        if k == "imm":
            return "", f"0x{o[1] & M24:X}u"
        if k == "mem":
            pre, (y, a) = self.ea(o)
            return pre, f"rd(s, {y}, {a})"
        r = o[1]
        if r in ACC:
            return "", f"limit24(sr, {r})"
        if r in ACCPART:
            return "", f"acc_get({r[0]}, {r[1]})"
        return "", self.reg(r)

    def put(self, o, v):
        if o[0] == "mem":
            pre, (y, a) = self.ea(o)
            return f"{pre}wr(s, {y}, {a}, {v});"
        r = o[1]
        if r in ACC:
            return f"{r} = sx24({v}) << 24;"
        if r in ACCPART:
            return f"{r[0]} = acc_set({r[0]}, {r[1]}, {v});"
        return f"{self.reg(r)} = ({v}) & M24;"

    def alu_src(self, o):
        if o[0] == "reg" and o[1] in ACC:
            return "", o[1]
        pre, e = self.get(o)
        return pre, f"(sx24({e}) * ((int64_t)1 << 24))"

    def cond(self, cc):
        t = {"eq": "FZ", "ne": "!FZ", "lt": "(FN != FV)", "ge": "(FN == FV)",
             "gt": "(!FZ && FN == FV)", "le": "(FZ || FN != FV)", "mi": "FN", "pl": "!FN",
             "cs": "FC", "cc": "!FC"}
        if cc not in t:
            raise Unsupported(f"condition {cc}")
        return t[cc]

    def body(self, p):
        pmoves, n = p[7], p[1]
        if not pmoves:
            return self.body1(p)
        pre, post = [], []
        for k, (s_, d_) in enumerate(pmoves):
            if s_[0] == "imm" and n == 1 and d_[0] == "reg" and (d_[1] in REG24 or d_[1] in ACC):
                pre.append(f"pv{k} = 0x{(s_[1] << 16) & M24:X}u;")
            else:
                pr, e = self.get(s_)
                pre.append(f"{pr}pv{k} = {e};")
            post.append(self.put(d_, f"pv{k}"))
        mid = self.body1(p) if p[2] != "pmove" else ""
        return "{ uint32_t pv0, pv1; (void)pv1; " + " ".join(pre) + f" {mid} " + " ".join(post) + " }"

    def body1(self, p):
        addr, n, op, ops, cond, w0, txt, pmoves = p
        nxt = addr + n
        if op in ("nop", "rep"):
            return ""
        if op == "or":
            (_, imm, _), d = ops
            return (f"{{ uint32_t a1 = acc_get({d[1]}, 1) | 0x{imm:X}u; {d[1]} = acc_set({d[1]}, 1, a1); "
                    f"sr &= ~(SR_N | SR_Z | SR_V); if (a1 & 0x800000) sr |= SR_N; if (!a1) sr |= SR_Z; }}")
        if op in ("andi", "ori"):
            (_, imm, _), (_, r) = ops
            sh = {"mr": 8, "ccr": 0}[r]
            if op == "andi":
                return f"sr &= 0x{((imm << sh) | ~(0xFF << sh)) & M24:X}u;"
            return f"sr |= 0x{imm << sh:X}u;"
        if op in ("abs", "neg"):
            d = ops[0][1]
            e = f"-{d}" if op == "neg" else f"({d} < 0 ? -{d} : {d})"
            return (f"{{ int ovf = 0, st = 0; int64_t r = wrap56({e}, &ovf); r = sat(sr, r, 0, &st); "
                    f"{d} = r; sr = flags(sr, r, ovf || st); }}")
        if op == "max":
            return "{ int done = b - a <= 0; if (done) b = a; sr = (sr & ~SR_C) | (done ? 0 : SR_C); }"
        if op in ("move", "movec", "movep"):
            s_, d = ops
            if s_[0] == "imm" and n == 1 and op == "move" and d[0] == "reg" and (d[1] in REG24 or d[1] in ACC):
                pre, v = "", f"0x{(s_[1] << 16) & M24:X}u"
            else:
                pre, v = self.get(s_)
            return f"{{ uint32_t v; {pre}v = {v}; {self.put(d, 'v')} }}"
        if op == "lua":
            _, r, off = ops[0]
            return f"{self.reg(ops[1][1])} = (r{r} + (uint32_t){off}) & M24;"
        if op in ("add", "sub", "cmp"):
            s_, d = ops
            pre, sv = self.alu_src(s_)
            sign = "+" if op == "add" else "-"
            c = f"{{ int ovf = 0, st = 0; int64_t r; {pre}r = wrap56({d[1]} {sign} {sv}, &ovf); "
            if op == "cmp":
                return c + "sr = flags(sr, r, ovf); }"
            return c + f"r = sat(sr, r, 0, &st); {d[1]} = r; sr = flags(sr, r, ovf || st); }}"
        if op in ("mpy", "mac", "macr", "mpyi"):
            if op == "mpyi":
                (_, imm, sign), s2, d = ops
                p1, e1 = "", f"{sx(imm, 24)}"
                p2, e2 = self.get(s2)
                neg = sign == "-"
            else:
                s1, s2, d = ops
                p1, e1 = self.get(s1)
                p2, e2 = self.get(s2)
                e1 = f"sx24({e1})"
                neg = False
            prod = f"({'-' if neg else ''}((int64_t)({e1}) * sx24({e2}) * 2))"
            acc = "0" if op in ("mpy", "mpyi") else d[1]
            c = f"{{ int ovf = 0, st = 0; int64_t r; {p1}{p2}r = wrap56({acc} + {prod}, &ovf); "
            if op == "macr":
                c += ("{ int rb = 24 - !!(sr & SR_S1) + !!(sr & SR_S0); "
                      "int64_t half = (int64_t)1 << (rb - 1), low = r & (((int64_t)1 << rb) - 1); r -= low; "
                      "if (low > half || (low == half && (r >> rb & 1))) r += (int64_t)1 << rb; "
                      "r = wrap56(r, &ovf); } ")
            return c + f"r = sat(sr, r, {1 if op == 'macr' else 0}, &st); {d[1]} = r; sr = flags(sr, r, ovf || st); }}"
        if op == "clr":
            return f"{ops[0][1]} = 0;" + ("" if cond else " sr = flags(sr, 0, 0);")
        if op == "and":
            (_, imm, _), d = ops
            return (f"{{ uint32_t a1 = acc_get({d[1]}, 1) & 0x{imm:X}u; {d[1]} = acc_set({d[1]}, 1, a1); "
                    f"sr &= ~(SR_N | SR_Z | SR_V); if (a1 & 0x800000) sr |= SR_N; if (!a1) sr |= SR_Z; }}")
        if op in ("asl", "asr"):
            if len(ops) == 1:
                pre, k, s_, d = "", "1", ops[0], ops[0]
            else:
                c_, s_, d = ops
                if c_[0] == "imm":
                    pre, k = "", str(c_[1])
                else:
                    pre, e = self.get(c_)
                    k = f"(int)({e} & 0x3F)"
            if op == "asl":
                return (f"{{ int st = 0, k, ovf = 0, carry; uint64_t raw = (uint64_t){s_[1]} & 0x00FFFFFFFFFFFFFFull; int64_t r; {pre}k = {k}; "
                        f"r = k >= 56 ? 0 : (int64_t)((raw << k) << 8) >> 8; carry = k && k <= 56 && (raw >> (56 - k) & 1); "
                        f"if (k) {{ uint64_t top = k >= 55 ? raw : raw >> (55 - k); uint64_t all = k >= 55 ? 0x00FFFFFFFFFFFFFFull : (((uint64_t)1 << (k + 1)) - 1); ovf = top != 0 && top != all; }} "
                        f"r = sat(sr, r, 0, &st); {d[1]} = r; sr = flags(sr, r, ovf || st); sr = (sr & ~SR_C) | (carry ? SR_C : 0); }}")
            return (f"{{ int st = 0, k, carry; uint64_t raw = (uint64_t){s_[1]} & 0x00FFFFFFFFFFFFFFull; int64_t r; {pre}k = {k}; "
                    f"r = {s_[1]} >> (k > 63 ? 63 : k); carry = k && (raw >> (k - 1) & 1); "
                    f"r = sat(sr, r, 0, &st); {d[1]} = r; sr = flags(sr, r, st); sr = (sr & ~SR_C) | (carry ? SR_C : 0); }}")
        if op in ("bset", "bclr"):
            (_, b), o = ops
            fx = f"v | (1u << {b})" if op == "bset" else f"v & ~(1u << {b})"
            if o[0] == "mem":
                pre, (y, a) = self.ea(o)
                return f"{{ uint32_t v, aa; {pre}aa = {a}; v = rd(s, {y}, aa); wr(s, {y}, aa, {fx}); }}"
            pre, e = self.get(o)
            return f"{{ uint32_t v; {pre}v = {e}; {self.put(o, fx)} }}"
        if op in ("brset", "brclr"):
            (_, b), o, (_, t) = ops
            pre, e = self.get(o)
            want = "1" if op == "brset" else "0"
            return f"{{ uint32_t v; {pre}v = {e}; if ((v >> {b} & 1) == {want}) goto {self.lab(t)}; }}"
        if op == "bra":
            return f"goto {self.lab(ops[0][1])};"
        if op[0] == "b" and op[1:] in ("eq", "ne", "lt", "ge", "gt", "le", "mi", "pl", "cs", "cc"):
            return f"if ({self.cond(op[1:])}) goto {self.lab(ops[0][1])};"
        if op == "bsr":
            self.returns.append(nxt)
            ret = f"0x{nxt:X}u"
            pre = ""
            if nxt - 1 in self.loop_start:
                # a call ending at LA: the loop check applies to the return address (console, fx v1)
                st = self.loop_start[nxt - 1]
                self.returns.append(st)
                ret = "ret"
                pre = (f"uint32_t ret = 0x{nxt:X}u; if (sp && st_kind[sp - 1] == 1 && st_a[sp - 1] == 0x{nxt - 1:X}) "
                       f"{{ if (--st_c[sp - 1]) ret = 0x{st:X}u; else {{ sp--; ssp -= 2; }} }} ")
            return (f"{{ {pre}if (ssp + 1 > {SS_DEPTH}) {{ s->err = 40; goto out; }} st_kind[sp] = 0; st_a[sp] = {ret}; sp++; ssp++; "
                    f"goto {self.lab(ops[0][1])}; }}")
        if op == "rts":
            return "goto do_rts;"
        if op == "dor":
            c_, (_, la) = ops
            if c_[0] == "imm":
                pre, cnt = "", f"0x{c_[1]:X}u"
            else:
                pre, cnt = self.get(c_)
            after = la + 1
            return (f"{{ uint32_t c; {pre}c = {cnt}; if (!c) goto {self.lab(after)}; "
                    f"if (ssp + 2 > {SS_DEPTH}) {{ s->err = 40; goto out; }} st_kind[sp] = 1; st_a[sp] = 0x{la:X}; st_c[sp] = c; sp++; ssp += 2; }}")
        raise Unsupported(f"{addr:04X} {txt}")

    def lab(self, a):
        if a == self.end:
            return "done"
        if a not in self.at:
            raise Unsupported(f"target {a:04X} is not an instruction")
        return f"L_{a:04X}"

    def emit(self):
        # The registers live in locals: the compiler keeps them in the host's
        # own and drops what nothing reads, most flag updates among it.
        regs = [("sr", "s->sr")] + [(x, f"s->{x}") for x in sorted(REG24)] + [(x, f"s->{x[0]}[{x[1]}]") for x in sorted(AREG)]
        wide = [(x, f"s->{x}") for x in ("a", "b", "icount")]
        out = [f"static void {self.name}(dsp_t *s)", "{",
               "    int64_t " + ", ".join(f"{x} = {at}" for x, at in wide) + ";",
               "    uint32_t " + ", ".join(f"{x} = {at}" for x, at in regs) + ";",
               f"    uint32_t ea, st_a[{SS_DEPTH}], st_c[{SS_DEPTH}]; int st_kind[{SS_DEPTH}], sp = 0, ssp = 0;",
               f"    const int64_t stop = icount + {BUDGET};",
               "    (void)ea;"]
        targets = {o[1] for p in self.prog for o in p[3] if o[0] == "target"}
        # where a loop can come back to: a chain that spins stops there
        guard = targets | set(self.loop_start.values())
        rep_n = None
        for p in self.prog:
            addr, n, op, ops, cond, w0, txt, pmoves = p
            b = self.body(p)
            if cond:
                b = f"if ({self.cond(cond)}) {{ {b} }}"
            if rep_n is not None:
                if addr in targets or op in ("bra", "bsr", "rts", "dor", "rep") or op[:2] in ("br", "bs", "bc") \
                        or (op[0] == "b" and op[1:] in ("eq", "ne", "lt", "ge", "gt", "le", "mi", "pl", "cs", "cc")):
                    raise Unsupported(f"{addr:04X} repeated instruction is a branch or a target")
                b = f"{{ uint32_t rc = {rep_n}; icount += {rep_n} - 1; do {{ {b} }} while (--rc); }}"
                rep_n = None
            if op == "rep":
                c_ = ops[0]
                if c_[0] != "imm" or not c_[1]:
                    raise Unsupported(f"{addr:04X} {txt}")
                rep_n = c_[1]
            out.append(f"L_{addr:04X}: icount++; /* {txt} */")
            if addr in guard:
                out.append(f"    if (icount > stop) {{ s->err = 44; s->at = 0x{addr:X}; goto out; }}")
            if b:
                out.append(f"    {b}")
            last = addr + n - 1
            if last in self.loop_start:
                st = self.loop_start[last]
                out.append(f"    if (sp && st_kind[sp - 1] == 1 && st_a[sp - 1] == 0x{last:X}) "
                           f"{{ if (--st_c[sp - 1]) goto {self.lab(st)}; sp--; ssp -= 2; }}")
        out.append("    goto done;")
        out.append("do_rts:")
        out.append("    if (!sp) goto done;                   /* the chain's own return */")
        out.append("    if (st_kind[sp - 1] != 0) { s->err = 41; goto out; }")
        out.append("    sp--; ssp--;")
        out.append("    switch (st_a[sp]) {")
        for r in sorted(set(self.returns)):
            out.append(f"    case 0x{r:X}: goto {self.lab(r)};")
        out.append("    }")
        out.append("    s->err = 42; goto out;")
        out.append("done:")
        out.append("    if (sp) s->err = 43;")
        out.append("out:")
        out.append("    " + " ".join(f"{at} = {x};" for x, at in wide + regs))
        out.append("}")
        return "\n".join(out)


# ---------------------------------------------------------- the check

def load(path):
    d = open(path, "rb").read()
    return list(struct.unpack(f"<{len(d) // 4}I", d))


def inputs(seed, frames):
    """The 32 mixbins (X:$0C00-$0FFF), per frame."""
    rng = random.Random(seed)
    edges = [0x7FFFFF, 0x800000, 0x400000, 0xC00000, 0x000001, 0xFFFFFF, 0, 0x000800, 0x7FF800]
    out = []
    for f in range(frames):
        kind = f % 4
        if kind == 0:      # quiet
            fr = [rng.randrange(-0x200000, 0x200000) & M24 for _ in range(MIXBUF_WORDS)]
        elif kind == 1:    # full scale: overflow, limiting, saturation
            fr = [rng.randrange(0, 1 << 24) for _ in range(MIXBUF_WORDS)]
        elif kind == 2:    # edge values: exact halves for rounding, extremes
            fr = [rng.choice(edges) for _ in range(MIXBUF_WORDS)]
        else:              # coarse steps: products with low halves exactly $800000
            fr = [(rng.randrange(-256, 256) << 15) & M24 for _ in range(MIXBUF_WORDS)]
        out.append(fr)
    return out


def init_machine(state, dest=STATE_AT):
    """The GP as DirectSound's loader leaves it: state at X:dest, the rest zero."""
    m = Machine()
    for i, v in enumerate(state):
        m.x[dest + i] = v & M24
    return m


def feed(m, frame):
    m.x[MIXBUF:MIXBUF + MIXBUF_WORDS] = frame


HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#define SCRATCH (8u << 20)
static uint8_t *g_scratch;
uint8_t *apu_gp_scratch(dsp_t *s, uint32_t sa)
{
    (void)s;
    return sa <= SCRATCH - 4 ? g_scratch + sa : NULL;
}
int main(int argc, char **argv)
{
    static dsp_t s;
    FILE *f, *o;
    uint32_t frames, i, fr[GP_MIXBUF_WORDS];
    if (argc < 3 || !(f = fopen(argv[1], "rb")) || !(o = fopen(argv[2], "wb"))) return 1;
    g_scratch = calloc(SCRATCH, 1);
    if (fread(s.x, 4, XSIZE, f) != XSIZE || fread(&frames, 4, 1, f) != 1) return 2;
    for (i = 0; i < 8; i++) s.m[i] = M24;
    for (i = 0; i < frames; i++) {
        if (fread(fr, 4, GP_MIXBUF_WORDS, f) != GP_MIXBUF_WORDS) return 3;
        memcpy(&s.x[GP_MIXBUF], fr, sizeof fr);
        fx(&s);
        if (s.err) { fprintf(stderr, "frame %u: error %d\n", i, s.err); return 4; }
        fwrite(s.x, 4, XSIZE, o);
    }
    fwrite(&s.a, 8, 1, o); fwrite(&s.b, 8, 1, o);
    fwrite(&s.x0, 4, 4, o); fwrite(s.r, 4, 8, o); fwrite(s.n, 4, 8, o); fwrite(&s.sr, 4, 1, o);
    fwrite(&s.icount, 8, 1, o);
    {
        /* hash the scratch: the delay lines */
        uint64_t h = 1469598103934665603ull; uint32_t k;
        for (k = 0; k < SCRATCH; k++) h = (h ^ g_scratch[k]) * 1099511628211ull;
        fwrite(&h, 8, 1, o);
    }
    fclose(o);
    return 0;
}
"""

HERE = os.path.dirname(os.path.abspath(__file__))
INCLUDE = os.path.normpath(os.path.join(HERE, "..", "..", "src", "apu"))
VCVARS = r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"


def build_c(words, work):
    src = os.path.join(work, "fx.c")
    with open(src, "w", newline="\n") as f:
        f.write(C_HEADER)
        f.write(Emit(words, "fx").emit())
        f.write("\n")
        f.write(HARNESS)
    exe = os.path.join(work, "fx.exe" if os.name == "nt" else "fx")
    if os.name != "nt":
        r = subprocess.run(["cc", "-O2", "-I", INCLUDE, "-o", exe, src], capture_output=True, text=True)
        if r.returncode:
            sys.exit("cc failed:\n" + r.stderr[-3000:])
        return exe
    bat = os.path.join(work, "build.bat")
    with open(bat, "w") as f:
        f.write(f'@call "{VCVARS}" >nul\r\n')
        f.write(f'@cl /nologo /O2 /W3 /I"{INCLUDE}" /Fe"{exe}" /Fo"{work}\\\\" "{src}" >"{work}\\cl.log" 2>&1\r\n')
    r = subprocess.run(["cmd", "/c", bat], capture_output=True, text=True)
    if r.returncode or not os.path.exists(exe):
        sys.exit("cl failed:\n" + open(os.path.join(work, "cl.log")).read()[-3000:])
    return exe


def fnv(b):
    h = 1469598103934665603
    for c in b:
        h = ((h ^ c) * 1099511628211) & ((1 << 64) - 1)
    return h


def check(words, st, frames, seed, label="chain"):
    """Interpreter and C translation over the same frames; True if they agree."""
    ins = inputs(seed, frames)
    m = init_machine(st)
    it = Interp(words)
    py_x = []
    for fr in ins:
        feed(m, fr)
        it.run(m)
        py_x.append(list(m.x))
    work = tempfile.mkdtemp(prefix="dspfx")
    exe = build_c(words, work)
    m0 = init_machine(st)
    inp = os.path.join(work, "in.bin")
    with open(inp, "wb") as f:
        f.write(struct.pack(f"<{XSIZE}I", *m0.x))
        f.write(struct.pack("<I", frames))
        for fr in ins:
            f.write(struct.pack(f"<{MIXBUF_WORDS}I", *fr))
    outp = os.path.join(work, "out.bin")
    r = subprocess.run([exe, inp, outp], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"C run failed ({r.returncode}): {r.stderr}")
    d = open(outp, "rb").read()
    bad = 0
    for i in range(frames):
        cx = struct.unpack_from(f"<{XSIZE}I", d, i * XSIZE * 4)
        if list(cx) != py_x[i]:
            diffs = [k for k in range(XSIZE) if cx[k] != py_x[i][k]]
            print(f"  frame {i}: X differs at {len(diffs)} words, first {diffs[0]:04X}:"
                  f" C {cx[diffs[0]]:06X} Python {py_x[i][diffs[0]]:06X}")
            bad += 1
            if bad > 3:
                break
    o = frames * XSIZE * 4
    ca, cb = struct.unpack_from("<qq", d, o)
    regs = struct.unpack_from("<4I8I8II", d, o + 16)
    cicount, chash = struct.unpack_from("<qQ", d, o + 16 + 21 * 4)
    py_regs = [m.reg[k] for k in ("x0", "x1", "y0", "y1")] + [m.reg[f"r{i}"] for i in range(8)] + \
        [m.reg[f"n{i}"] for i in range(8)] + [m.sr]
    same = (ca, cb) == (m.a, m.b) and list(regs) == py_regs and cicount == m.icount and chash == fnv(m.scratch)
    if not same:
        print(f"  final state differs: acc {ca:X}/{m.a:X} {cb:X}/{m.b:X}, icount {cicount}/{m.icount},"
              f" scratch {'same' if chash == fnv(m.scratch) else 'differs'},"
              f" regs {'same' if list(regs) == py_regs else 'differ'}")
        bad += 1
    moved = sum(1 for k in range(XSIZE) if py_x[-1][k] != m0.x[k])
    print(f"{label}: {frames} frames, {m.icount} instructions"
          f" ({m.icount // frames} a frame), stack depth {m.ssmax}, X words changed {moved},"
          f" scratch {'used' if any(m.scratch) else 'untouched'}, reached {m.cover or 'no edge case'}:"
          f" {'MATCH' if not bad else 'MISMATCH'}")
    return not bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=("run", "emit", "check"))
    ap.add_argument("code")
    ap.add_argument("state", nargs="?")
    ap.add_argument("--frames", type=int, default=64)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("-o")
    a = ap.parse_args()
    words = load(a.code)
    if a.cmd == "emit":
        c = C_HEADER + Emit(words, "fx").emit() + "\n"
        if a.o:
            open(a.o, "w", newline="\n").write(c)
        else:
            sys.stdout.write(c)
    elif a.cmd == "run":
        m = init_machine(load(a.state) if a.state else [])
        it = Interp(words)
        for fr in inputs(a.seed, a.frames):
            feed(m, fr)
            it.run(m)
        print(f"{a.frames} frames, {m.icount} instructions, stack depth {m.ssmax}")
    else:
        ok = check(words, load(a.state) if a.state else [], a.frames, a.seed, os.path.basename(a.code))
        sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
