#!/usr/bin/env python3
# make_crafted_pickles.py -- files in torch.save's format that torch.save
# does not write, for the checks of Ml.pickle_load (#2815). Python's standard
# library only.
#
#   python3 make_crafted_pickles.py DIR    writes DIR/crafted_*.pt
#
#   crafted_ring.pt       a list that contains itself
#   crafted_ring_dict.pt  a dict that contains itself inside a tuple
#   crafted_deep.pt       a list in a list, 200,000 levels
#   crafted_deep_tuple.pt a tuple in a tuple, 200,000 levels
#   crafted_shared.pt     one list held twice: not a ring
#   crafted_zero.pt       dict keys that differ after a zero byte
#   crafted_good.pt       a tensor of 4 Floats, whose record holds 4
#   crafted_long.pt       the same record under a tensor of 4,000 Floats
#   crafted_negative.pt   the same with a storage of -4 Floats
#   crafted_sparse.pt     a sparse tensor of 4 values as LibTorch pickles one
#   crafted_sparse_far.pt the same with an index of 2^44
#   crafted_empty.pt      an empty OrderedDict, which LibTorch reads as None
import os
import pickle
import struct
import sys
import zipfile
from collections import OrderedDict

STAMP = (1980, 1, 1, 0, 0, 0)


def write(out, name, data, records=()):
    with zipfile.ZipFile(os.path.join(out, name + ".pt"), "w", zipfile.ZIP_DEFLATED) as z:
        entries = [("data.pkl", data), ("byteorder", b"little")]
        entries += [("data/" + k, v) for k, v in records] + [("version", b"3\n")]
        for key, body in entries:
            z.writestr(zipfile.ZipInfo(name + "/" + key, STAMP), body, zipfile.ZIP_DEFLATED)


def text(s):
    return b"X" + struct.pack("<I", len(s)) + s


def num(i):
    return b"J" + struct.pack("<i", i)


def tensor(numel, size):
    return (b"\x80\x02ctorch._utils\n_rebuild_tensor_v2\n((" + text(b"storage") + b"ctorch\nFloatStorage\n" +
            text(b"0") + text(b"cpu") + num(numel) + b"tQ" + num(0) + num(size) + b"\x85" + num(1) +
            b"\x85\x89ccollections\nOrderedDict\n)RtR.")


def sparse(name, index):
    """A 1-d COO tensor of size 4 with the values 1 and 2 at index and 1."""

    def part(key, kind, size, stride):
        return (b"ctorch._utils\n_rebuild_tensor_v2\n((" + text(b"storage") + b"ctorch\n" + kind + b"\n" + text(key) +
                text(b"cpu") + num(2) + b"tQ" + num(0) + b"(" + b"".join(map(num, size)) + b"t(" +
                b"".join(map(num, stride)) + b"t\x89ccollections\nOrderedDict\n)RtR")

    return name, (b"\x80\x02ctorch._utils\n_rebuild_sparse_tensor\n(" + num(1) + b"(" + num(4) + b"t\x89" +
                  part(b"0", b"LongStorage", [1, 2], [2, 1]) + part(b"1", b"FloatStorage", [2], [1]) +
                  b"ccollections\nOrderedDict\n)RtR."), [("0", struct.pack("<2q", index, 1)),
                                                          ("1", struct.pack("<2f", 1.0, 2.0))]


def main():
    out = sys.argv[1]
    ring = [1, "x"]
    ring.append(ring)
    write(out, "crafted_ring", pickle.dumps(ring, protocol=2))
    d = {"k": 1}
    d["me"] = (d, 2)
    write(out, "crafted_ring_dict", pickle.dumps(d, protocol=2))
    n = 200000
    write(out, "crafted_deep", b"\x80\x02" + b"]" * n + b"a" * (n - 1) + b".")
    write(out, "crafted_deep_tuple", b"\x80\x02)" + b"\x85" * (n - 1) + b".")
    one = [1, 2]
    write(out, "crafted_shared", pickle.dumps([one, one], protocol=2))
    write(out, "crafted_zero", pickle.dumps({"ab\0cd": 1, "ab": 2}, protocol=2))
    record = [("0", struct.pack("<4f", 1.0, 2.0, 3.0, 4.0))]
    write(out, "crafted_good", tensor(4, 4), record)
    write(out, "crafted_long", tensor(4000, 4000), record)
    write(out, "crafted_negative", tensor(-4, 4), record)
    write(out, *sparse("crafted_sparse", 3))
    write(out, *sparse("crafted_sparse_far", 1 << 44))
    write(out, "crafted_empty", pickle.dumps({"model": OrderedDict(), "n": 1}, protocol=2))


main()
