# make_pickle_fixtures.py -- files torch.save wrote in Python, for
# Ml.pickle_load (#2815).
#
#   python make_pickle_fixtures.py write DIR [cuda]   write the files below to DIR
#   python make_pickle_fixtures.py print DIR DEVICE   load them back with torch.load
#                                                     (map_location=DEVICE) and print
#                                                     every value
#
#   pickle_tensors_2_15.pt    tensors of eight element types, a 0-d tensor, a
#                             transposed view and two slices of one storage
#   pickle_state_dict_2_15.pt dict(model.state_dict()) of a small model with a
#                             batch norm (Float parameters and buffers, a Long
#                             counter)
#   pickle_ordered_2_15.pt    model.state_dict() itself, an OrderedDict, which
#                             LibTorch does not read
#   pickle_optimizer_2_15.pt  the state_dict of Adam after two steps on it (int
#                             keys, nested dicts, tuples, None)
#   pickle_nested_2_15.pt     numbers, strings, Bool, None, lists, tuples and
#                             dicts around tensors
#   pickle_legacy_2_15.pt     a tensor in torch.save's legacy format, which
#                             LibTorch does not read
#   pickle_module_2_15.pt     a whole nn.Module (a Python class), which LibTorch
#                             does not read
#   pickle_lazy_2_15.pt       a complex tensor, its lazy conjugate, and a lazy
#                             negative (the imaginary part of a conjugate)
#   pickle_cuda_2_15.pt       (write ... cuda) saved on cuda:0: a tensor, a slice
#                             and a transposed view of its storage, one tensor
#                             under two names, and a tensor on the CPU
#
# `print` is what `pickle pytorch DIR DEVICE` (tests/integration/ml/pickle.iron)
# must print; on a CUDA device it also loads pickle_cuda_2_15.pt without a
# map_location. Floats are printed as the bits of their double value. Run with
# PyTorch 2.15.0 (pip: torch==2.15.0 from https://download.pytorch.org/whl/cpu
# or .../cu132). One thread.
import os
import struct
import sys

import torch
import torch.nn as nn

assert torch.__version__.startswith("2.15.0"), torch.__version__
torch.set_num_threads(1)


def dyadic(n, salt, den=8.0):
    """Values k/den with k in -3..3, from a fixed pattern."""
    return [float((i * 5 + salt) % 7 - 3) / den for i in range(n)]


class Model(nn.Module):
    def __init__(self):
        super().__init__()
        self.fc1 = nn.Linear(4, 3)
        self.norm = nn.BatchNorm1d(3)
        self.fc2 = nn.Linear(3, 2)

    def forward(self, x):
        return self.fc2(torch.relu(self.norm(self.fc1(x))))


def model():
    m = Model()
    with torch.no_grad():
        for i, (_, p) in enumerate(m.named_parameters()):
            p.view(-1).copy_(torch.tensor(dyadic(p.numel(), 3 * i + 1)))
    return m


def tensors():
    base = torch.tensor(dyadic(12, 2)).view(3, 4)
    return {
        "f32": torch.tensor(dyadic(6, 1)).view(2, 3),
        "f64": torch.tensor(dyadic(4, 3), dtype=torch.float64),
        "i64": torch.tensor([3, -1, 4, 1, -5, 9], dtype=torch.int64).view(3, 2),
        "bool": torch.tensor([True, False, True]),
        "f16": torch.tensor(dyadic(4, 4), dtype=torch.float16),
        "bf16": torch.tensor(dyadic(4, 5), dtype=torch.bfloat16),
        "i8": torch.tensor([-128, 0, 127], dtype=torch.int8),
        "u8": torch.tensor([0, 7, 255], dtype=torch.uint8),
        "scalar": torch.tensor(2.5),
        "view": base.t(),
        "base": base,
        "row": base[1],
    }


def lazy():
    z = torch.complex(torch.tensor([1.0, 2.0]), torch.tensor([3.0, -4.0]))
    w = torch.complex(torch.tensor([0.5, 0.25]), torch.tensor([-8.0, 16.0]))
    return {"z": z, "conj": z.conj(), "neg": w.conj().imag}


def on_cuda():
    base = torch.tensor(dyadic(12, 2), device="cuda:0").view(3, 4)
    return {"weight": base, "row": base[1], "view": base.t(), "tied": [base, base[1]],
            "alone": torch.tensor(dyadic(2, 4), device="cuda:0"), "on_cpu": torch.tensor(dyadic(2, 3))}


def nested():
    t = torch.tensor(dyadic(3, 6))
    return {
        "name": "trading",
        "steps": 3,
        "lr": 0.375,
        "flag": True,
        "nothing": None,
        "ints": [1, 2, 3],
        "pair": (7, "seven", 0.5),
        "by_id": {1: "one", 2: "two"},
        "inner": {"tensors": [t, t * 2.0], "depth": {"level": 2}},
    }


def optimizer():
    torch.manual_seed(0)
    m = model()
    opt = torch.optim.Adam(m.parameters(), lr=0.125)
    x = torch.tensor(dyadic(8, 2)).view(2, 4)
    for _ in range(2):
        opt.zero_grad()
        m(x).sum().backward()
        opt.step()
    return opt.state_dict()


def write(d, cuda):
    torch.save(tensors(), os.path.join(d, "pickle_tensors_2_15.pt"))
    # LibTorch reads a dict, not the OrderedDict state_dict() returns.
    torch.save(dict(model().state_dict()), os.path.join(d, "pickle_state_dict_2_15.pt"))
    torch.save(model().state_dict(), os.path.join(d, "pickle_ordered_2_15.pt"))
    torch.save(optimizer(), os.path.join(d, "pickle_optimizer_2_15.pt"))
    torch.save(nested(), os.path.join(d, "pickle_nested_2_15.pt"))
    torch.save(torch.tensor(dyadic(3, 1)), os.path.join(d, "pickle_legacy_2_15.pt"),
               _use_new_zipfile_serialization=False)
    torch.save(model(), os.path.join(d, "pickle_module_2_15.pt"))
    torch.save(lazy(), os.path.join(d, "pickle_lazy_2_15.pt"))
    if cuda:
        torch.save(on_cuda(), os.path.join(d, "pickle_cuda_2_15.pt"))


def bits(v):
    return struct.unpack("<Q", struct.pack("<d", float(v)))[0]


NAMES = {torch.float32: "Float", torch.float64: "Double", torch.int64: "Long", torch.bool: "Bool",
         torch.float16: "Half", torch.bfloat16: "BFloat16", torch.int8: "Char", torch.uint8: "Byte",
         torch.complex64: "ComplexFloat"}


def show_tensor(t):
    on = "" if t.device.type == "cpu" else f" device={t.device}"
    c = t.detach().cpu()
    sizes = ",".join(str(s) for s in c.shape)
    strides = ",".join(str(s) for s in t.stride())
    if c.dtype in (torch.int64, torch.bool, torch.int8, torch.uint8):
        vals = " ".join(str(int(v)) for v in c.flatten().tolist())
    elif c.is_complex():
        vals = " ".join(str(bits(v)) for v in torch.view_as_real(c.resolve_conj()).double().flatten().tolist())
    else:
        vals = " ".join(str(bits(v)) for v in c.double().flatten().tolist())
    bit = (" conj" if t.is_conj() else "") + (" neg" if t.is_neg() else "")
    return f"Tensor {NAMES[c.dtype]}{on} [{sizes}] strides [{strides}]{bit} {vals}"


def key(k):
    if isinstance(k, str):
        return k
    if isinstance(k, bool):
        return "true" if k else "false"
    return str(k)


def show(v, pad, label):
    """One line per value, nested values indented under their container."""
    p = "  " * pad + label
    if v is None:
        print(p + "None")
    elif isinstance(v, bool):
        print(p + ("Bool true" if v else "Bool false"))
    elif isinstance(v, int):
        print(p + f"Int {v}")
    elif isinstance(v, float):
        print(p + f"Double {bits(v)}")
    elif isinstance(v, str):
        print(p + f"String {v}")
    elif isinstance(v, torch.Tensor):
        print(p + show_tensor(v))
    elif isinstance(v, tuple):
        print(p + f"Tuple {len(v)}")
        for x in v:
            show(x, pad + 1, "")
    elif isinstance(v, list):
        print(p + f"List {len(v)}")
        for x in v:
            show(x, pad + 1, "")
    elif isinstance(v, dict):
        print(p + f"Dict {len(v)}")
        for k, x in v.items():
            show(x, pad + 1, key(k) + ": ")
    else:
        raise TypeError(type(v))


def print_shared(d, dev, label):
    v = torch.load(os.path.join(d, "pickle_cuda_2_15.pt"), map_location=dev, weights_only=True)
    print(f"== cuda, {label}")
    show(v, 0, "")
    at = v["weight"].untyped_storage().data_ptr()
    print("share the storage of weight: " + " ".join(
        f"{k} {'true' if t.untyped_storage().data_ptr() == at else 'false'}"
        for k, t in [("row", v["row"]), ("view", v["view"]), ("tied.0", v["tied"][0]), ("tied.1", v["tied"][1]),
                     ("alone", v["alone"]), ("on_cpu", v["on_cpu"])]))


def print_lines(d, dev):
    for name in ("tensors", "state_dict", "optimizer", "nested", "lazy"):
        v = torch.load(os.path.join(d, f"pickle_{name}_2_15.pt"), map_location=dev, weights_only=True)
        print(f"== {name}")
        show(v, 0, "")
    t = torch.load(os.path.join(d, "pickle_tensors_2_15.pt"), map_location=dev, weights_only=True)
    same = t["row"].untyped_storage().data_ptr() == t["base"].untyped_storage().data_ptr()
    view = t["view"].untyped_storage().data_ptr() == t["base"].untyped_storage().data_ptr()
    print(f"row shares the storage of base: {'true' if same else 'false'}; view: {'true' if view else 'false'}")
    print_shared(d, dev, "to the device")
    if torch.device(dev).type == "cuda":
        print_shared(d, None, "where it was saved")
        print_shared(d, "cpu", "to the CPU")


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("write", "print"):
        print(__doc__)
        return 2
    if sys.argv[1] == "write":
        write(sys.argv[2], len(sys.argv) > 3 and sys.argv[3] == "cuda")
    else:
        print_lines(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "cpu")
    return 0


if __name__ == "__main__":
    sys.exit(main())
