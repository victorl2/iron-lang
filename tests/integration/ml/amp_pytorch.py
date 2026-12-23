#!/usr/bin/env python3
# amp_pytorch.py -- the values MlGradScaler and MlAutocastGuard must give,
# recorded from PyTorch 2.15.0 itself (#2814).
#
#   python3 amp_pytorch.py cpu  > tests/integration/ml/amp_pytorch.out
#   python3 amp_pytorch.py cuda > tests/integration/ml/gpu/amp_pytorch_cuda.out
#
# LibTorch has no gradient scaler (torch.amp.GradScaler is Python), so the
# bridge carries a C++ copy of upstream's algorithm. The native twin of the
# frontend test (frontend/amp_ref.cpp) is a second copy of the same
# reading; this script is the check against the original: `amp pytorch
# DEVICE` (tests/integration/ml/amp.iron) must print exactly these lines.
#
# Every scenario trains y = x W^T + b with SGD on numbers with few binary
# digits (multiples of 1/4 and 1/8, a learning rate of 1/8 and scales that
# are powers of two), and every step starts from the same parameters, so
# every product and sum below is exact in Float32 and the casts to Float16
# and BFloat16 round the same way on every CPU and GPU: the lines do not
# depend on the machine, only on the algorithm. The scaler's state runs on
# from step to step. A scenario prints, for each step, the loss, the
# scaled loss, whether the optimizer stepped, the scale and the growth
# tracker after update, and the parameters the step left; then the state
# a checkpoint keeps, a second scaler loaded from it taking one more step,
# and update(new_scale). After the scenarios come the scaler's rules (each
# error by the MlErrorKind it is in Iron, the setters, two optimizers,
# checkpoints) and the autocast state inside nested regions. The cpu and
# cuda files differ only where the devices do: the sign of the NaN a NaN
# target gives and the default autocast dtype (BFloat16 on the CPU,
# Float16 on CUDA).
#
# Run with PyTorch 2.15.0 (pip: torch==2.15.0 from
# https://download.pytorch.org/whl/cpu or .../cu132). The CUDA lines need a
# CUDA device. One thread, so the CPU kernels take one path.
import math
import struct
import sys

import torch
import torch.nn.functional as F

assert torch.__version__.startswith("2.15.0"), torch.__version__

DEV = sys.argv[1] if len(sys.argv) > 1 else "cpu"
assert DEV in ("cpu", "cuda")
torch.set_num_threads(1)

NAMES = {torch.float32: "Float", torch.float16: "Half", torch.bfloat16: "BFloat16"}

W0 = [[0.5, -0.25, 0.75, 0.125], [-0.5, 0.25, 0.375, -0.75]]
B0 = [0.25, -0.125]
X0 = [[1.0, 0.5, -0.25, 2.0], [-1.5, 0.75, 1.0, -0.5], [0.25, -2.0, 0.5, 1.5], [1.25, 1.0, -1.0, 0.25]]
T0 = [[0.5, -1.0], [1.0, 0.25], [-0.75, 0.5], [0.25, 1.5]]


def bits(v):
    return struct.unpack("<Q", struct.pack("<d", float(v)))[0]


def vals(t):
    return " ".join(str(bits(v)) for v in t.detach().double().cpu().flatten().tolist())


def batch(kind):
    x = [row[:] for row in X0]
    t = [row[:] for row in T0]
    if kind == "inf":
        x[0][0] = math.inf
    if kind == "nan":
        t[1][1] = math.nan
    return torch.tensor(x, device=DEV), torch.tensor(t, device=DEV)


def found_inf(scaler, opt):
    state = scaler._per_optimizer_states[id(opt)]
    return sum(v.item() for v in state["found_inf_per_device"].values())


def train_step(name, label, kind, scaler, opt, w, b, amp_dtype):
    x, t = batch(kind)
    with torch.no_grad():
        w.copy_(torch.tensor(W0, device=DEV))
        b.copy_(torch.tensor(B0, device=DEV))
    opt.zero_grad()
    if amp_dtype is None:
        y = F.linear(x, w, b)
        loss = F.mse_loss(y, t)
    else:
        with torch.autocast(DEV, dtype=amp_dtype):
            y = F.linear(x, w, b)
            loss = F.mse_loss(y, t)
    scaled = scaler.scale(loss)
    scaled.backward()
    print(f"{name} {label} {kind}: y {NAMES[y.dtype]} loss {NAMES[loss.dtype]} {bits(loss.item())} "
          f"scaled {bits(scaled.item())} same tensor {str(scaled is loss).lower()}")
    if kind == "unscale":
        scaler.unscale_(opt)
        print(f"{name} {label} unscaled grads: w {vals(w.grad)} b {vals(b.grad)}")
    scaler.step(opt)
    stepped = (not scaler.is_enabled()) or found_inf(scaler, opt) == 0
    scaler.update()
    print(f"{name} {label} stepped {str(stepped).lower()} scale {bits(scaler.get_scale())} "
          f"tracker {scaler._get_growth_tracker()}")
    print(f"{name} {label} w {vals(w)} b {vals(b)}")


def scenario(name, amp_dtype, options, plan):
    w = torch.tensor(W0, device=DEV, requires_grad=True)
    b = torch.tensor(B0, device=DEV, requires_grad=True)
    opt = torch.optim.SGD([w, b], lr=0.125)
    scaler = torch.amp.GradScaler(DEV, **options)
    print(f"{name}: enabled {str(scaler.is_enabled()).lower()} scale {bits(scaler.get_scale())} "
          f"tracker {scaler._get_growth_tracker()}")
    for i, kind in enumerate(plan):
        train_step(name, str(i), kind, scaler, opt, w, b, amp_dtype)
    state = scaler.state_dict()
    if state:
        print(f"{name} state: scale {bits(state['scale'])} growth_factor {bits(state['growth_factor'])} "
              f"backoff_factor {bits(state['backoff_factor'])} growth_interval {state['growth_interval']} "
              f"growth_tracker {state['_growth_tracker']}")
    else:
        print(f"{name} state: empty")
    resumed = torch.amp.GradScaler(DEV, enabled=scaler.is_enabled())
    resumed.load_state_dict(state)
    print(f"{name} loaded: scale {bits(resumed.get_scale())} tracker {resumed._get_growth_tracker()} "
          f"growth_factor {bits(resumed.get_growth_factor() if resumed.is_enabled() else 0.0)} "
          f"growth_interval {resumed.get_growth_interval() if resumed.is_enabled() else 0}")
    train_step(name, "resumed", "clean", resumed, opt, w, b, amp_dtype)
    resumed.update(new_scale=512.0)
    print(f"{name} new scale: scale {bits(resumed.get_scale())} tracker {resumed._get_growth_tracker()}")


# ── The rules around the steps: errors (by the MlErrorKind each Python
# exception becomes: AssertionError InvalidArgument, RuntimeError Torch,
# ValueError Value), several optimizers, setters, checkpoints, and the
# autocast state inside nested regions.

KINDS = {"AssertionError": "InvalidArgument", "RuntimeError": "Torch", "ValueError": "Value"}


def attempt(label, f):
    try:
        f()
        print(f"{label}: ok")
    except Exception as e:
        print(f"{label}: {KINDS[type(e).__name__]}")


def model():
    w = torch.tensor(W0, device=DEV, requires_grad=True)
    b = torch.tensor(B0, device=DEV, requires_grad=True)
    return w, b, torch.optim.SGD([w, b], lr=0.125)


def scaled_backward(scaler, opt, w, b, kind):
    opt.zero_grad()
    x, t = batch(kind)
    scaler.scale(F.mse_loss(F.linear(x, w, b), t)).backward()


def step(label, scaler, opt):
    try:
        scaler.step(opt)
        print(f"{label}: stepped {str(found_inf(scaler, opt) == 0).lower()}")
    except Exception as e:
        print(f"{label}: {KINDS[type(e).__name__]}")


def show_scale(label, scaler):
    print(f"{label}: scale {bits(scaler.get_scale())} tracker {scaler._get_growth_tracker()}")


def rules():
    w, b, opt = model()
    s = torch.amp.GradScaler(DEV)
    print(f"rules defaults: enabled {str(s.is_enabled()).lower()} scale {bits(s.get_scale())} "
          f"tracker {s._get_growth_tracker()} growth {bits(s.get_growth_factor())} "
          f"backoff {bits(s.get_backoff_factor())} interval {s.get_growth_interval()}")
    attempt("unscale before scale", lambda: s.unscale_(opt))
    step("step before scale", s, opt)
    attempt("update before scale", lambda: s.update())
    scaled_backward(s, opt, w, b, "clean")
    attempt("update before any step", lambda: s.update())
    attempt("unscale", lambda: s.unscale_(opt))
    attempt("unscale again", lambda: s.unscale_(opt))
    step("step after unscale", s, opt)
    attempt("unscale after step", lambda: s.unscale_(opt))
    step("step again", s, opt)
    attempt("update", lambda: s.update())
    show_scale("after update", s)
    idle = torch.optim.SGD([torch.tensor([1.0], device=DEV, requires_grad=True)], lr=0.1)
    step("step without gradients", s, idle)
    attempt("update after it", lambda: s.update())
    h = torch.tensor([1.0, 2.0], device=DEV).half().requires_grad_()
    hopt = torch.optim.SGD([h], lr=0.1)
    s.scale(h.sum().float()).backward()
    attempt("unscale float16 gradients", lambda: s.unscale_(hopt))
    step("step float16 gradients", s, hopt)
    print(f"float16 parameter: {vals(h)}")

    # The setters, and an interval set below the tracker: the scale grows
    # only when the tracker equals the interval, so not until a skipped
    # step resets the tracker.
    w, b, opt = model()
    s = torch.amp.GradScaler(DEV, init_scale=256.0, growth_interval=2)
    scaled_backward(s, opt, w, b, "clean")
    step("first step", s, opt)
    s.update()
    show_scale("after it", s)
    s.set_growth_factor(4.0)
    s.set_backoff_factor(0.25)
    s.set_growth_interval(1)
    print(f"set: growth {bits(s.get_growth_factor())} backoff {bits(s.get_backoff_factor())} "
          f"interval {s.get_growth_interval()}")
    for kind in ["clean", "inf", "clean", "clean"]:
        scaled_backward(s, opt, w, b, kind)
        step(f"step {kind}", s, opt)
        s.update()
        show_scale("  after update", s)

    # Two optimizers: each steps on its own gradients; update backs off
    # when either had an inf.
    w2, b2, opt2 = model()
    two = torch.amp.GradScaler(DEV, init_scale=256.0, growth_interval=1)
    scaled_backward(two, opt, w, b, "clean")
    scaled_backward(two, opt2, w2, b2, "inf")
    step("two optimizers, first", two, opt)
    step("two optimizers, second", two, opt2)
    two.update()
    show_scale("  after update", two)

    # Checkpoints: an empty state (a disabled scaler's) is refused; a state
    # saved before the first scale gives the initial values.
    attempt("load an empty state", lambda: s.load_state_dict(torch.amp.GradScaler(DEV, enabled=False).state_dict()))
    off = torch.amp.GradScaler(DEV, enabled=False)
    attempt("load into a disabled scaler", lambda: off.load_state_dict({}))
    fresh = torch.amp.GradScaler(DEV, init_scale=8.0, growth_factor=3.0, backoff_factor=0.125, growth_interval=5)
    other = torch.amp.GradScaler(DEV)
    other.load_state_dict(fresh.state_dict())
    print(f"loaded before any scale: scale {bits(other.get_scale())} growth {bits(other.get_growth_factor())} "
          f"backoff {bits(other.get_backoff_factor())} interval {other.get_growth_interval()}")
    one = F.mse_loss(torch.tensor([1.0], device=DEV), torch.tensor([0.0], device=DEV))
    print(f"  first scaled loss: {bits(other.scale(one).item())}")


def show_region(label):
    a = torch.tensor([[1.0, 2.0], [3.0, 4.0]], device=DEV)
    print(f"{label}: matmul {NAMES[(a @ a).dtype]} enabled {str(torch.is_autocast_enabled(DEV)).lower()} "
          f"dtype {ENUM[torch.get_autocast_dtype(DEV)]} cache {str(torch.is_autocast_cache_enabled()).lower()}")


ENUM = {torch.float16: "Float16", torch.bfloat16: "BFloat16", torch.float32: "Float32"}


def regions():
    show_region("outside")
    with torch.autocast(DEV):
        show_region("default region")
        with torch.autocast(DEV, enabled=False):
            show_region("  disabled region inside")
        show_region("  back")
    other = torch.bfloat16 if DEV == "cuda" else torch.float16
    with torch.autocast(DEV, dtype=other):
        with torch.autocast(DEV):
            show_region("inner region without a dtype")
        show_region("  outer")
    with torch.autocast(DEV, cache_enabled=False):
        show_region("cache off")
    show_region("after the regions")


clean = ["clean", "clean", "clean", "inf", "clean", "unscale", "clean", "nan", "clean"]
scenario("float32", None, dict(init_scale=1024.0, growth_interval=3), clean)
scenario("float16", torch.float16, dict(init_scale=2.0**20, growth_interval=2),
         ["clean"] * 7 + ["inf", "unscale", "clean", "clean"])
scenario("bfloat16", torch.bfloat16, dict(enabled=False), ["clean", "clean", "unscale", "clean"])
rules()
regions()
