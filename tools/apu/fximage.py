"""Read a DirectSound effects image (a game's *.bin, or one embedded in
its XBE) and descramble each effect's DSP code.

    python fximage.py <file> [--dump DIR]

Layout, as read from the files: a 0x818-byte header, then each effect's
code and state; near the end a table (count, ?, then 32 bytes per effect:
code offset, code size, state offset, state size, ...) and the trailer
8 scrambled bytes per effect. Effect code is scrambled; the scheme below
is DirectSound's own routine, read from a title's XBE (x86): a 64-bit
LFSR from a fixed seed gives an 8-byte key; with an 8-byte table T and
the LFSR restarted from the key, byte i becomes
key[i%8] ^ lfsr ^ (in[i] - lo8(T[i%8] * key[i%8])). The bytes after the
table go through it with T = the key and give each effect's T; each
effect's code then goes through it with its own T. The table is found
by the first per-effect word, 0x2861D278 in every image seen so far.

The images are game data: run this on local files only, and keep its
output out of git.
"""
import argparse
import os
import struct
import sys

TRAILER = 0x2861D278
CODE_MAGIC = struct.pack("<I", 0xEF23440D)


class Lfsr:
    def __init__(self, lo, hi):
        self.lo, self.hi = lo, hi

    def step(self):
        lo, hi = self.lo, self.hi
        fb = (hi >> 31 ^ lo ^ lo >> 2 ^ lo >> 3) & 1
        self.lo = (lo >> 1 | hi << 31) & 0xFFFFFFFF
        self.hi = (fb << 31 | hi >> 1) & 0xFFFFFFFF

    def bytes8(self):
        return struct.pack("<II", self.lo, self.hi)


def key():
    g = Lfsr(0x49DE12BA, 0x7FA49BCA)
    g.step()
    for _ in range(0x50):
        g.step()
    return g.bytes8()


KEY = key()


def descramble(src, table):
    """DirectSound's routine with its flag 0: table = the 8 bytes given."""
    lo, hi = struct.unpack("<II", KEY)
    g = Lfsr(lo, hi)
    g.step()
    out = bytearray()
    for i, c in enumerate(src):
        k = KEY[i & 7]
        prod = (_s8(table[i & 7]) * _s8(k)) & 0xFF
        v = (c - prod) & 0xFF
        g.step()
        out.append(k ^ (g.lo & 0xFF) ^ v)
    return bytes(out)


def _s8(b):
    return b - 256 if b & 0x80 else b


def find_images(data):
    """Yield (image start, [effects]) for each image in data."""
    pos = 0
    mk = struct.pack("<I", TRAILER)
    while True:
        m = data.find(mk, pos)
        if m < 0:
            return
        pos = m + 4
        for n in range(1, 64):
            o = m - (8 + n * 32)
            if o < 0:
                break
            if struct.unpack_from("<I", data, o)[0] != n:
                continue
            ents = [struct.unpack_from("<8I", data, o + 8 + e * 32) for e in range(n)]
            base = _locate(data, o, ents)
            if base is None:
                continue
            yield base, ents, m
            break


def _locate(data, table_at, ents):
    co0 = ents[0][0]
    i = table_at
    while True:
        i = data.rfind(CODE_MAGIC, 0, i)
        if i < 0:
            return None
        base = i - co0
        if base >= 0 and all(data[base + e[0]:base + e[0] + 4] == CODE_MAGIC for e in ents):
            return base


def effects(data):
    for base, ents, after in find_images(data):
        # After the table: 8 scrambled bytes per effect, unscrambled with
        # the key itself; each is then that effect's code table.
        tables = descramble(data[after:after + 8 * len(ents)], KEY)
        out = []
        for k, e in enumerate(ents):
            co, cs, so, ss = e[:4]
            code = descramble(data[base + co:base + co + cs], tables[8 * k:8 * k + 8])
            words = list(struct.unpack(f"<{len(code) // 4}I", code[:len(code) // 4 * 4]))
            state = list(struct.unpack(f"<{ss // 4}I", data[base + so:base + so + ss]))
            out.append(dict(entry=e, code=words, state=state))
        yield base, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--dump")
    a = ap.parse_args()
    data = open(a.file, "rb").read()
    for base, fx in effects(data):
        print(f"image at 0x{base:X}: {len(fx)} effects")
        for k, f in enumerate(fx):
            w = f["code"]
            bad = sum(x >> 24 != 0 for x in w)
            print(f"  fx{k}: {len(w)} code words ({bad} not 24-bit), {len(f['state'])} state words,"
                  f" entry {' '.join(f'{x:X}' for x in f['entry'])}")
            if a.dump:
                os.makedirs(a.dump, exist_ok=True)
                stem = os.path.join(a.dump, f"img{base:X}_fx{k}")
                open(stem + ".code", "wb").write(struct.pack(f"<{len(w)}I", *w))
                open(stem + ".state", "wb").write(struct.pack(f"<{len(f['state'])}I", *f["state"]))


if __name__ == "__main__":
    main()
