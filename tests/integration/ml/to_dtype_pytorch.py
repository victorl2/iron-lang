#!/usr/bin/env python3
# to_dtype_pytorch.py -- what Module.to(dtype) does to parameters,
# gradients and buffers under PyTorch 2.15.0 itself (#4159).
#
#   python3 to_dtype_pytorch.py > tests/integration/ml/to_dtype_pytorch.out
#
# PyTorch converts the floating point and complex parameters and buffers and
# the gradients, and leaves an integer or Bool tensor as it is; LibTorch's
# C++ Module::to(dtype) converts every tensor and leaves the gradients. The
# ml module follows PyTorch: `to_dtype pytorch DEVICE` (to_dtype.iron) must
# print exactly these lines. Every value is exact in Float16, so no kernel
# decides a bit, and one file serves the CPU and a CUDA device.
import warnings

import torch
import torch.nn as nn

assert torch.__version__.startswith("2.15.0"), torch.__version__
warnings.simplefilter("ignore")  # complex modules, complex to real

SHORT = {"torch.float32": "Float", "torch.float64": "Double", "torch.float16": "Half",
         "torch.bfloat16": "BFloat16", "torch.int64": "Long", "torch.int32": "Int",
         "torch.bool": "Bool", "torch.complex64": "ComplexFloat"}


def text(t):
    if t is None:
        return "none"
    name = SHORT[str(t.dtype)]
    if t.is_complex():
        return name
    if t.is_floating_point():
        return f"{name} " + " ".join(f"{v:g}" for v in t.double().flatten().tolist())
    return f"{name} " + " ".join(str(int(v)) for v in t.flatten().tolist())


def show(m, label):
    print(label)
    for n, p in m.named_parameters():
        print(f"  {n}: {text(p)}, grad {text(p.grad)}")
    for n, b in m.named_buffers():
        print(f"  {n}: {text(b)}")


class Inner(nn.Module):
    def __init__(self):
        super().__init__()
        self.register_buffer("index", torch.tensor([2, 0]))
        self.register_buffer("wide", torch.tensor([9007199254740993]))
        self.register_buffer("mask", torch.tensor([True, False]))
        self.register_buffer("small", torch.tensor([70000, -3], dtype=torch.int32))
        self.register_buffer("table", torch.tensor([0.5, 1.5, 2.5], dtype=torch.float64))


class Model(nn.Module):
    def __init__(self):
        super().__init__()
        self.weight = nn.Parameter(torch.tensor([[1.0, 2.0], [3.0, 4.0]]))
        self.scale = nn.Parameter(torch.tensor([0.25]), requires_grad=False)
        self.inner = Inner()
        self.norm = nn.BatchNorm1d(2, momentum=0.5)


def train(m, opt):
    opt.zero_grad()
    x = torch.tensor([[1.0, 2.0]], dtype=m.weight.dtype)
    (x @ m.weight).sum().backward()
    opt.step()


m = Model()
with torch.no_grad():
    for _ in range(3):
        m.norm(torch.tensor([[1.0, 2.0], [3.0, 6.0]]))
    m.norm.num_batches_tracked += 4096
opt = torch.optim.SGD(m.parameters(), lr=0.5, momentum=0.5)
train(m, opt)
show(m, "start")
held = m.weight
for name, dtype in (("Float16", torch.float16), ("Float64", torch.float64),
                    ("BFloat16", torch.bfloat16), ("Float32", torch.float32)):
    m.to(dtype)
    show(m, f"to {name}")
    print(f"  picked: {text(m.inner.table[m.inner.index])}")
    print(f"  same parameter: {str(held is m.weight).lower()}")
m.to(torch.float64)
opt.step()  # no zero_grad between: the gradient follows the parameter
show(m, "step after to Float64")
train(m, opt)
show(m, "trained as Float64")
for name, dtype in (("Int64", torch.int64), ("Int32", torch.int32), ("Bool", torch.bool)):
    try:
        m.to(dtype)
        print(f"to {name}: accepted")
    except TypeError:
        print(f"to {name}: refused")
show(m, "after the refusals")

c = nn.Module()
c.register_parameter("phase", nn.Parameter(torch.complex(torch.tensor([1.0]), torch.tensor([2.0]))))
c.register_buffer("spectrum", torch.complex(torch.tensor([3.0]), torch.tensor([4.0])))
c.register_buffer("count", torch.tensor([7]))
show(c, "complex")
c.to(torch.float32)
show(c, "complex to Float32")
c.to(torch.complex64)
show(c, "to Complex64")
