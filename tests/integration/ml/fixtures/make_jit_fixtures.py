#!/usr/bin/env python3
# make_jit_fixtures.py -- the TorchScript archives MlScriptModule is tested
# on, written by PyTorch 2.15.0 itself, and the lines `jit pytorch` must
# print (#2815).
#
#   python3 make_jit_fixtures.py write DIR    writes the archives into DIR
#                                             (tests/integration/ml/fixtures)
#   python3 make_jit_fixtures.py print DIR cpu  > tests/integration/ml/jit_pytorch.out
#   python3 make_jit_fixtures.py print DIR cuda > tests/integration/ml/gpu/jit_pytorch_cuda.out
#
# The archives:
#   jit_model_2_15.pt   a scripted module: a Sequential of a Linear and a
#                       ReLU, a submodule with its own Linear, a buffer,
#                       Int, Float and String attributes, a forward that
#                       branches on training mode, and exported methods
#                       that take and return Bools, Ints, Floats, strings,
#                       None, tuples, lists and dicts, and change an
#                       attribute
#   jit_traced_2_15.pt  a traced Conv1d, ReLU, flatten and Linear
#   jit_lstm_2_15.pt    a scripted LSTM, LayerNorm and Linear with tanh, in
#                       PyTorch's random initialization (seed 0): the model
#                       frontend/jit.iron runs against native C++
#                       (frontend/jit_ref.cpp)
#   state_dict_2_15.pt  torch.save of a state_dict: not a TorchScript
#                       archive, which MlScriptModule.load refuses
#
# The parameters of the first two and every input below are numbers with
# few binary digits (multiples of 1/8 and 1/4), so every product and sum
# the methods and their gradients compute is exact in Float32: the printed
# lines do not depend on the machine, the kernels or the device, only on
# what the methods do. `print` loads the archives back with torch.jit.load
# and prints what PyTorch computes with them; `jit pytorch DIR DEVICE`
# (tests/integration/ml/jit.iron) must print exactly these lines.
#
# Run with PyTorch 2.15.0 (pip: torch==2.15.0 from
# https://download.pytorch.org/whl/cpu or .../cu132). One thread.
import os
import struct
import sys
from typing import Dict, List, Optional, Tuple

import torch
import torch.nn as nn

assert torch.__version__.startswith("2.15.0"), torch.__version__
torch.set_num_threads(1)


def dyadic(rows, cols, salt, den=8.0):
    """Values k/den with k in -3..3, from a fixed pattern."""
    return [[float(((r * cols + c) * 5 + salt) % 7 - 3) / den for c in range(cols)] for r in range(rows)]


class Head(nn.Module):
    def __init__(self):
        super().__init__()
        self.fc = nn.Linear(3, 2)

    def forward(self, h):
        return self.fc(h)


class Model(nn.Module):
    steps: int
    label: str
    scale: float

    def __init__(self):
        super().__init__()
        self.body = nn.Sequential(nn.Linear(4, 3), nn.ReLU())
        self.head = Head()
        self.register_buffer("offset", torch.tensor([0.5, -0.25]))
        self.steps = 0
        self.label = "trading"
        self.scale = 2.0

    def forward(self, x):
        out = self.head(self.body(x))
        if self.training:
            out = out * self.scale
        else:
            out = out + self.offset
        return out

    @torch.jit.export
    def summary(self, x: torch.Tensor, k: int, w: float, tag: str) -> Tuple[torch.Tensor, int, float, str, bool]:
        return x.sum() * w, k + 1, w * 2.0, tag + "!", k > 2

    @torch.jit.export
    def split(self, x: torch.Tensor) -> List[torch.Tensor]:
        return [x[0], x[1] * 2.0]

    @torch.jit.export
    def named(self, x: torch.Tensor) -> Dict[str, torch.Tensor]:
        return {"double": x * 2.0, "neg": -x}

    @torch.jit.export
    def total(self, xs: List[torch.Tensor]) -> torch.Tensor:
        out = torch.zeros_like(xs[0])
        for t in xs:
            out = out + t
        return out

    @torch.jit.export
    def lookup(self, d: Dict[str, torch.Tensor], key: str) -> torch.Tensor:
        return d[key] * self.scale

    @torch.jit.export
    def counts(self, d: Dict[str, int]) -> List[int]:
        out: List[int] = []
        for k in sorted(d.keys()):
            out.append(d[k] * 10)
        return out

    @torch.jit.export
    def bump(self) -> int:
        self.steps += 1
        return self.steps

    @torch.jit.export
    def maybe(self, x: Optional[torch.Tensor]) -> torch.Tensor:
        if x is None:
            return torch.full([2], -1.0)
        return x + 1.0

    @torch.jit.export
    def nested(self, x: torch.Tensor) -> Tuple[List[torch.Tensor], Dict[str, int], Optional[int]]:
        return [x, x.t()], {"rows": x.size(0), "cols": x.size(1)}, None

    @torch.jit.export
    def argmax_rows(self, x: torch.Tensor) -> torch.Tensor:
        return x.argmax(dim=1)


class Traced(nn.Module):
    def __init__(self):
        super().__init__()
        self.conv = nn.Conv1d(2, 3, kernel_size=2)
        self.fc = nn.Linear(15, 2)

    def forward(self, x):
        return self.fc(torch.relu(self.conv(x)).flatten(1))


class Lstm(nn.Module):
    def __init__(self):
        super().__init__()
        self.lstm = nn.LSTM(4, 8, batch_first=True)
        self.norm = nn.LayerNorm(8)
        self.fc = nn.Linear(8, 1)

    def forward(self, x):
        out, _ = self.lstm(x)
        return torch.tanh(self.fc(self.norm(out[:, -1])))


def set_dyadic(module, salt):
    with torch.no_grad():
        for i, (_, p) in enumerate(module.named_parameters()):
            flat = p.view(-1)
            vals = dyadic(1, flat.numel(), salt + 3 * i)[0]
            flat.copy_(torch.tensor(vals))


def write(d):
    m = Model()
    set_dyadic(m, 3)
    torch.jit.save(torch.jit.script(m), os.path.join(d, "jit_model_2_15.pt"))

    t = Traced()
    set_dyadic(t, 2)
    t.eval()
    example = torch.tensor(dyadic(2, 6, 4, 4.0)).view(1, 2, 6)
    torch.jit.save(torch.jit.trace(t, example), os.path.join(d, "jit_traced_2_15.pt"))

    torch.manual_seed(0)
    lstm = Lstm()
    torch.jit.save(torch.jit.script(lstm), os.path.join(d, "jit_lstm_2_15.pt"))

    torch.save(m.state_dict(), os.path.join(d, "state_dict_2_15.pt"))


def bits(v):
    return struct.unpack("<Q", struct.pack("<d", float(v)))[0]


NAMES = {torch.float32: "Float", torch.float64: "Double", torch.int64: "Long", torch.bool: "Bool"}


def show(t):
    t = t.detach().cpu()
    sizes = ",".join(str(s) for s in t.shape)
    if t.dtype in (torch.int64, torch.bool):
        vals = " ".join(str(int(v)) for v in t.flatten().tolist())
    else:
        vals = " ".join(str(bits(v)) for v in t.double().flatten().tolist())
    return f"{NAMES[t.dtype]} [{sizes}] {vals}"


def lower(b):
    return "true" if b else "false"


def print_lines(d, dev):
    m = torch.jit.load(os.path.join(d, "jit_model_2_15.pt"), map_location=dev)
    print(f"type {m._c._type().qualified_name()}")
    print(f"training {lower(m.training)}")
    for name, p in m.named_parameters():
        print(f"parameter {name}: {show(p)} requires_grad {lower(p.requires_grad)}")
    for name, b in m.named_buffers():
        print(f"buffer {name}: {show(b)}")
    for name, c in m.named_children():
        print(f"child {name}: {c._c._type().qualified_name()}")
    for name, _ in m.named_modules():
        if name:
            print(f"module {name}")
    print(f"attributes: label {m.label} steps {m.steps} scale {bits(m.scale)}")

    x = torch.tensor(dyadic(2, 4, 3, 4.0), device=dev)
    print(f"forward train: {show(m(x))}")
    m.eval()
    print(f"training {lower(m.training)} body.0 {lower(getattr(m.body, '0').training)}")
    print(f"forward eval: {show(m(x))}")

    s, k, w, tag, big = m.summary(x, 3, 0.5, "abc")
    print(f"summary: {show(s)} {k} {bits(w)} {tag} {lower(big)}")
    print("split: " + " | ".join(show(t) for t in m.split(x)))
    named = m.named(x)
    print("named: " + " | ".join(f"{key} {show(v)}" for key, v in named.items()))
    print(f"total: {show(m.total([x, x * 2.0, -x]))}")
    print(f"lookup: {show(m.lookup({'a': x, 'b': x * 0.5}, 'b'))}")
    print(f"counts: {m.counts({'b': 2, 'a': 1, 'c': 3})}")
    print(f"bump: {m.bump()} {m.bump()} steps {m.steps}")
    print(f"maybe None: {show(m.maybe(None))}")
    print(f"maybe x: {show(m.maybe(x[0]))}")
    ts, dims, nothing = m.nested(x)
    print("nested: " + " | ".join(show(t) for t in ts) + f" rows {dims['rows']} cols {dims['cols']} none {lower(nothing is None)}")
    print(f"argmax_rows: {show(m.argmax_rows(x))}")

    # One training step's gradients, of the loaded parameters.
    m.train()
    xg = x.clone().requires_grad_(True)
    m(xg).sum().backward()
    for name, p in m.named_parameters():
        print(f"grad {name}: {show(p.grad)}")
    print(f"grad x: {show(xg.grad)}")

    t = torch.jit.load(os.path.join(d, "jit_traced_2_15.pt"), map_location=dev)
    xt = torch.tensor(dyadic(2, 6, 5, 4.0), device=dev).view(1, 2, 6)
    print(f"traced type {t._c._type().qualified_name()}")
    for name, p in t.named_parameters():
        print(f"traced parameter {name}: {show(p)}")
    print(f"traced forward: {show(t(xt))}")
    t.eval()
    frozen = torch.jit.freeze(t)
    print(f"frozen forward: {show(frozen(xt))} parameters {len(list(frozen.parameters()))}")


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("write", "print"):
        print(__doc__ or "usage: make_jit_fixtures.py write|print DIR [cpu|cuda]")
        return 2
    if sys.argv[1] == "write":
        write(sys.argv[2])
    else:
        dev = sys.argv[3] if len(sys.argv) > 3 else "cpu"
        assert dev in ("cpu", "cuda")
        print_lines(sys.argv[2], dev)
    return 0


if __name__ == "__main__":
    sys.exit(main())
