#!/usr/bin/env python3
# tied_pytorch.py -- what a model with a tied weight and a shared submodule
# trains to under PyTorch 2.15.0 itself (#2839).
#
#   python3 tied_pytorch.py cpu  > tests/integration/ml/frontend/tied_pytorch.out
#   python3 tied_pytorch.py cuda > tests/integration/ml/gpu/tied_pytorch_cuda.out
#
# PyTorch lists a tensor registered under two names once (named_parameters
# and named_buffers remove duplicates), so an optimizer made from
# parameters() steps a tied weight once. LibTorch's C++ Module lists it
# under each name; the ml module follows PyTorch. `tied write PATH DEVICE`
# (frontend/tied.iron) must print exactly these lines, and so must
# tied_ref.cpp, which removes the duplicates from LibTorch's list itself.
#
# The model: an embedding whose weight is also the weight of the output
# projection (head.weight is embed.weight), and one submodule `norm`
# registered under two parents (encoder.norm and decoder.norm), holding a
# parameter and a buffer; a buffer `table` is registered on the model and
# on the head. It trains with Adam and then, from the same start, with SGD
# with momentum; both keep a state per parameter, which a tied weight
# listed twice would update twice a step.
#
# Adam runs with beta1 = 0: PyTorch updates the first moment with lerp_ and
# LibTorch with mul_ and add_, which round differently for other values;
# with beta1 = 0 both give the gradient exactly, and the second moment
# still carries the state. Every other operation is the same ATen kernel
# in the same order on both sides, so the bits agree. One thread, so the
# CPU kernels take one path.
#
# Run with PyTorch 2.15.0 (pip: torch==2.15.0 from
# https://download.pytorch.org/whl/cpu or .../cu132). The cuda lines need a
# CUDA device.
import struct
import sys

import torch
import torch.nn as nn
import torch.nn.functional as F

assert torch.__version__.startswith("2.15.0"), torch.__version__

DEV = sys.argv[1] if len(sys.argv) > 1 else "cpu"
assert DEV in ("cpu", "cuda")
torch.set_num_threads(1)

W0 = [0.5, -0.25, 0.75, 0.125, -0.5, 0.25, 0.375, -0.75, 0.625, 0.125, -0.375, 0.5,
      -0.125, 0.875, 0.25, -0.625, 0.25, -0.5, -0.125, 0.375]
GAIN0 = [1.0, 0.75, 1.25, 0.5]
OFFSET0 = [0.125, -0.25, 0.0, 0.25]
BIAS0 = [0.25, -0.125, 0.0, 0.375, -0.25]
TABLE0 = [0.0, 0.5, -0.5, 0.25, 0.0]
IDX = [0, 3, 1, 4, 2, 3]
TARGET = [1, 2, 4, 0, 3, 1]


def bits(v):
    return struct.unpack("<Q", struct.pack("<d", float(v)))[0]


def show(label, t):
    vals = " ".join(str(bits(v)) for v in t.detach().double().cpu().flatten().tolist())
    print(f"{label}: [{vals}]")


def f32(values, sizes):
    return torch.tensor(values, dtype=torch.float32, device=DEV).reshape(sizes)


class Norm(nn.Module):
    def __init__(self):
        super().__init__()
        self.gain = nn.Parameter(f32(GAIN0, [4]))
        self.register_buffer("offset", f32(OFFSET0, [4]))


class Holder(nn.Module):
    pass


# Registration order is the C++ side's: the model's buffer, then embed,
# encoder, decoder and head; head registers weight, bias and its buffer.
def model():
    m = Holder()
    table = f32(TABLE0, [5])
    m.register_buffer("table", table)
    embed = Holder()
    embed.weight = nn.Parameter(f32(W0, [5, 4]))
    m.embed = embed
    norm = Norm()
    encoder = Holder()
    encoder.norm = norm
    m.encoder = encoder
    decoder = Holder()
    decoder.norm = norm
    m.decoder = decoder
    head = Holder()
    head.weight = embed.weight
    head.bias = nn.Parameter(f32(BIAS0, [5]))
    head.register_buffer("table", table)
    m.head = head
    return m


def loss_of(m):
    idx = torch.tensor(IDX, dtype=torch.int64, device=DEV)
    target = torch.tensor(TARGET, dtype=torch.int64, device=DEV)
    w = m.embed.weight
    norm = m.encoder.norm
    e = torch.embedding(w, idx)
    h = torch.tanh(e * norm.gain + norm.offset)
    h = h * m.decoder.norm.gain + m.decoder.norm.offset
    logits = torch.matmul(h, m.head.weight.t()) + m.head.bias + m.table
    return F.cross_entropy(logits, target)


def step(m, opt, label):
    opt.zero_grad()
    loss = loss_of(m)
    loss.backward()
    opt.step()
    show(f"{label} loss", loss)


def show_params(label, m):
    for name, p in m.named_parameters():
        show(f"{label} {name}", p)


m = model()
print("parameters: " + " ".join(n for n, _ in m.named_parameters()))
print("buffers: " + " ".join(n for n, _ in m.named_buffers()))
opt = torch.optim.Adam(m.parameters(), lr=0.1, betas=(0.0, 0.75), foreach=False)
for i in range(3):
    step(m, opt, f"adam {i}")
show_params("adam", m)
step(m, opt, "next step")
show_params("next step", m)

m = model()
opt = torch.optim.SGD(m.parameters(), lr=0.125, momentum=0.5, foreach=False)
for i in range(3):
    step(m, opt, f"sgd {i}")
show_params("sgd", m)
