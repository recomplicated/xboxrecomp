"""Render a mixbin capture (RECOMP_APU_MIXBIN_CAPTURE) to a stereo WAV, to
hear what a title puts in its mixbins before the effects use them.

  mixcap_render.py cap.bin out.wav [--bins 17,18 | --mode all|front]
                   [--gains "11=0,12=0:0.5"] [--start S] [--secs N]

--bins renders the bins named: two go to left and right, one to both. Without
it, --mode all is the runtime's mixdown when no effects run (even bins left,
odd bins right, clipped at full scale) and --mode front is bins 0 and 1 alone.
--gains sets a bin's left:right gain on top. Every run prints each bin's
level and peak over the stretch rendered.
"""
import argparse
import struct
import sys
import wave

import numpy as np

BINS, FRAME, RATE = 32, 32, 48000


def read_capture(path):
    with open(path, 'rb') as f:
        hdr = f.read(32)
        if hdr[:8] != b'XRMIXCAP':
            sys.exit('%s: not a mixbin capture' % path)
        ver, bins, frame, rate = struct.unpack_from('<4I', hdr, 8)
        if (ver, bins, frame, rate) != (1, BINS, FRAME, RATE):
            sys.exit('%s: unsupported layout %r' % (path, (ver, bins, frame, rate)))
        raw = np.fromfile(f, dtype=np.uint8)
    rec = 4 + BINS * FRAME * 4
    n = len(raw) // rec
    raw = raw[:n * rec].reshape(n, rec)
    seq = raw[:, :4].copy().view('<u4').ravel()
    data = raw[:, 4:].copy().view('<f4').reshape(n, BINS, FRAME)
    if n == 0:
        sys.exit('%s: no frames' % path)
    total = int(seq[-1] - seq[0]) + 1
    if total != n:
        full = np.zeros((total, BINS, FRAME), np.float32)
        full[seq - seq[0]] = data
        print('note: %d frames missing (dropped by the writer), rendered as silence'
              % (total - n))
        data = full
    return data


def table(mode, bins, gains):
    g = np.zeros((BINS, 2), np.float32)
    if bins:
        if len(bins) == 1:
            g[bins[0]] = (1, 1)
        else:
            g[bins[0], 0] = 1
            g[bins[1], 1] = 1
    elif mode == 'front':
        g[0, 0] = g[1, 1] = 1
    else:
        for b in range(BINS):
            g[b, b & 1] = 1
    for item in filter(None, (gains or '').split(',')):
        b, v = item.split('=')
        l, _, r = v.partition(':')
        g[int(b)] = (np.float32(float(l)), np.float32(float(r or l)))
    return g


def mixdown(data, g):
    """data: frames x bins x 32 -> frames x 32 x 2, summed bin by bin."""
    mix = np.zeros((data.shape[0], FRAME, 2), np.float32)
    for b in range(BINS):
        if g[b, 0] == 0 and g[b, 1] == 0:
            continue
        mix[:, :, 0] += data[:, b, :] * g[b, 0]
        mix[:, :, 1] += data[:, b, :] * g[b, 1]
    return mix


def db(v):
    return 10 * np.log10(v) if v > 1e-15 else -150.0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('capture')
    ap.add_argument('out')
    ap.add_argument('--bins', help='one or two bins, e.g. 17,18')
    ap.add_argument('--mode', default='all', choices=('all', 'front'))
    ap.add_argument('--gains')
    ap.add_argument('--start', type=float, default=0)
    ap.add_argument('--secs', type=float)
    a = ap.parse_args()

    data = read_capture(a.capture)
    f0 = int(a.start * RATE / FRAME)
    f1 = len(data) if a.secs is None else f0 + int(a.secs * RATE / FRAME)
    data = data[f0:f1]
    for b in range(BINS):
        x = data[:, b, :]
        e = float((x.astype(np.float64) ** 2).mean())
        if e > 1e-15:
            print('  bin %2d: level %+6.1f dBFS, peak %+5.1f dBFS'
                  % (b, db(e), 20 * np.log10(max(float(np.abs(x).max()), 1e-9))))
    bins = [int(v) for v in a.bins.split(',')] if a.bins else []
    if len(bins) > 2:
        sys.exit('--bins takes one or two bins')
    mix = mixdown(data, table(a.mode, bins, a.gains)).reshape(-1, 2)
    peak = float(np.abs(mix).max())
    clipped = int((np.abs(mix) > 1).sum())
    pcm = (np.clip(mix, -1, 1) * np.float32(32767)).astype(np.int16)
    print('%s: %.1f s, peak %+.1f dBFS, %d samples over full scale (clipped)'
          % (a.out, len(pcm) / RATE, 20 * np.log10(max(peak, 1e-9)), clipped))
    with wave.open(a.out, 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(pcm.tobytes())


if __name__ == '__main__':
    main()
