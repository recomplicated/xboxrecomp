"""Real-ESRGAN's small model (realesr-general-wdn-x4v3.pth, BSD-3-Clause, from
github.com/xinntao/Real-ESRGAN's releases) as net.c reads it.

    python tools/texture_upscale/weights.py realesr-general-wdn-x4v3.pth <game>/bin/upscale.bin

The file: "XUP1", how many convolutions; then of each, channels in and out, its
weights by out, in, row and column, its biases and its slopes, all half floats.
Only plain tensors are read from the .pth, never code."""
import collections, io, pickle, struct, sys, zipfile


def tensors(path):
    z = zipfile.ZipFile(path)
    top = next(n for n in z.namelist() if n.endswith("data.pkl"))[:-len("data.pkl")]

    def rebuild(storage, offset, size, stride, *_):
        data = z.read(top + "data/" + storage[2])
        code, width = {"FloatStorage": ("f", 4), "HalfStorage": ("e", 2)}[storage[1]]
        count = 1
        for n, step in zip(reversed(size), reversed(stride)):
            if step != count:
                raise SystemExit("a tensor not in rows")
            count *= n
        return size, struct.unpack_from("<%d%s" % (count, code), data, offset * width)

    class Plain(pickle.Unpickler):
        def find_class(self, module, name):
            if name == "_rebuild_tensor_v2":
                return rebuild
            if name in ("FloatStorage", "HalfStorage"):
                return name
            if name == "OrderedDict":
                return collections.OrderedDict
            raise pickle.UnpicklingError(module + "." + name)

        def persistent_load(self, pid):
            return pid

    d = Plain(io.BytesIO(z.read(top + "data.pkl"))).load()
    return d.get("params_ema", d.get("params"))


def main(source, target):
    p = tensors(source)
    places = sorted({int(k.split(".")[1]) for k in p})
    out, count = [], 0
    for at in places:
        size, w = p["body.%d.weight" % at]
        if len(size) != 4:
            continue                    # slopes: taken with the convolution before them
        if size[2:] != (3, 3):
            raise SystemExit("not a 3x3 convolution: %r" % (size,))
        slope = p.get("body.%d.weight" % (at + 1), (None, (1.0,) * size[0]))[1]
        out.append(struct.pack("<2I", size[1], size[0]))
        for v in (w, p["body.%d.bias" % at][1], slope):
            out.append(struct.pack("<%de" % len(v), *v))
        count += 1
    with open(target, "wb") as f:
        f.write(b"XUP1" + struct.pack("<I", count) + b"".join(out))
    print("%d convolutions, %d bytes" % (count, sum(map(len, out)) + 8))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(*sys.argv[1:])
