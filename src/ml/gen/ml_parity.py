"""ml_parity.py -- the parity programs of the generated ml operators (#1100).

parity_cases.txt names calls of generated overloads; this module writes,
for each call, the same call twice:

  tests/integration/ml/parity/parity.iron      through `import ml`
  tests/integration/ml/parity/parity_ref.cpp   through LibTorch's C++
                                               operator (at::_ops::<op>::call)

Both print, per case, every result tensor's defined state, sizes, strides,
storage offset, element type, device, requires_grad, which inputs it
aliases and the bit pattern of every value (as Float64); scalar results;
inputs an in-place or out= call changed; gradients after backward(); or
the error class and message. run_parity.sh builds both, runs them on one
device and compares the two outputs case by case. The global generator is
seeded with the case number before each case, so random operators agree.

Case lines:   NAME | ID | ARG=VALUE ... | FLAGS
  values      f64[3,3] f32[2] p64[3] (positive) u64[3] (in (0, 1))
              i64[4] x64[3] (0, 1, 2)
              b8[4]; .t transposes a 2-d tensor (a strided view), .g
              makes it a leaf that requires grad; null; 3; -1.5; true;
              [0,1]; "mean"; int:2 float:0.5 bool:true (Scalar);
              Float32 (dtype), Strided (layout), Contiguous (memory
              format), dev (the test device), gen:SEED (a generator);
              [f64[2],f64[2]] (tensor list), [x64[2],null] (Tensor?[])
  flags       backward: sum the first result and backpropagate, then
              print the gradient of every .g input
Auto lines:   auto        a case for every declared overload without a hand
              case, except those an `auto-skip PATTERN` line names.
              Each required argument gets a value by its type and name
              (auto_value): tensors u64[3,3] (f64[3,3] for an output, a
              list of two for a list output; x64[3] for an index, b8[3,3]
              for a mask), Scalars float:0.5, optionals null, integers,
              sizes and dims small valid values, Float 0.5, Bool false,
              element types Float64. Most of them exercise the error path
              of a shape check; the comparison is the same.
Device twins: every case of an overload with a `device` argument that
              names no device gets a second case NAME_dev with device=dev, so a
              factory is also checked on the test device.
"""

import fnmatch
import re
from dataclasses import dataclass, field
from typing import Dict, List, Optional


class CaseError(Exception):
    pass


@dataclass
class Case:
    name: str
    id: str
    args: Dict[str, str]
    flags: set
    op: object = None
    index: int = 0


def split_values(text: str) -> List[str]:
    out, depth, cur, quote = [], 0, "", False
    for ch in text:
        if ch == '"':
            quote = not quote
        if not quote:
            if ch == "[":
                depth += 1
            elif ch == "]":
                depth -= 1
        if ch == " " and depth == 0 and not quote:
            if cur:
                out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur:
        out.append(cur)
    return out


# Values in (0, 1): valid probabilities, logarithms and square roots, so an
# operator that checks its input on the device (bernoulli on a GPU, whose
# failed assertion ends the process) gets an accepted one.
AUTO_TYPES = {"Tensor": "u64[3,3]", "MlScalar": "float:0.5", "[Tensor]": "[u64[3,3],u64[3,3]]"}

# Index-like tensors hold 0, 1, 2 (valid indices into a 3x3 tensor) and
# masks are booleans; integer arguments take a value by their name.
AUTO_TENSOR_NAMES = {"index": "x64[3]", "indices": "x64[3]", "target": "x64[3]", "mask": "b8[3,3]"}
AUTO_INT_NAMES = {"dim": "0", "dim0": "0", "dim1": "1", "groups": "1", "reduction": "1",
                  "n": "3", "steps": "3", "window_length": "3", "high": "3", "num_layers": "1",
                  "num_classes": "3", "start": "0", "end": "2", "length": "2", "k": "1",
                  "num_samples": "2", "size": "3", "chunks": "1", "sections": "1", "offset": "0"}
AUTO_INTS_NAMES = {"size": "[3,3]", "output_size": "[3,3]", "input_size": "[3,3]", "shape": "[3,3]",
                   "padding": "[0]", "output_padding": "[0]", "dim": "[0]", "dims": "[0]",
                   "kernel_size": "[1]", "stride": "[1]", "dilation": "[1]"}
AUTO_SCALAR_NAMES = {"start": "int:0", "end": "int:3", "step": "int:1", "low": "int:0", "high": "int:3"}


def auto_value(p) -> Optional[str]:
    """The automatic case value of a required argument, or None when the
    argument has no automatic value (the overload then gets no auto case)."""
    ity = p.lo.iron_type
    t = p.arg.type
    name = p.arg.name
    if t.mutable:
        return "[f64[3,3],f64[3,3]]" if ity == "[Tensor]" else "f64[3,3]"
    if ity.endswith("?") and not ity.startswith("[Tensor?]"):
        return "gen:1" if ity == "MlGenerator?" else "null"
    if ity == "Tensor":
        return AUTO_TENSOR_NAMES.get(name, AUTO_TYPES["Tensor"])
    if ity == "[Tensor]":
        return AUTO_TYPES["[Tensor]"]
    if ity == "[Tensor?]":
        return "[x64[3]]" if name == "indices" else "[u64[3,3]]"
    if ity == "MlScalar":
        return AUTO_SCALAR_NAMES.get(name, AUTO_TYPES["MlScalar"])
    if ity == "[MlScalar]":
        return "[float:0.5]"
    if ity == "Int":
        return AUTO_INT_NAMES.get(name, "1")
    if ity == "[Int]":
        if t.size:
            return "[" + ",".join(["1"] * t.size) + "]"
        return AUTO_INTS_NAMES.get(name, "[1]")
    if ity == "Float":
        return "0.5"
    if ity == "[Float]":
        return "[0.5]"
    if ity == "Bool":
        return "false"
    if ity == "[Bool]":
        return "[" + ",".join(["true"] * (t.size or 3)) + "]"
    if ity == "String":
        return '"sum"' if name == "reduce" else '"none"'
    if ity == "MlDtype":
        return "Float64"
    if ity == "MlLayout":
        return "Strided"
    if ity == "MlMemoryFormat":
        return "Contiguous"
    if ity == "MlDevice":
        return "dev"
    return None


def read_cases(path: str, ops) -> List[Case]:
    by_id = {op.row["id"]: op for op in ops}
    cases: List[Case] = []
    skips: List[str] = []
    auto = False
    seen = set()
    missing = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip() if not line.lstrip().startswith('"') else line.strip()
            if not line:
                continue
            if line.startswith("auto-skip "):
                skips.extend(line.split()[1:])
                continue
            if line == "auto":
                auto = True
                continue
            parts = [p.strip() for p in line.split("|")]
            if len(parts) < 3:
                raise CaseError("parity_cases.txt:%d: NAME | ID | ARGS [| FLAGS]" % n)
            name, sid, args = parts[0], parts[1], parts[2]
            flags = set(parts[3].split()) if len(parts) > 3 else set()
            if sid not in by_id:
                missing.append("parity_cases.txt:%d: %s is not a declared operator" % (n, sid))
                continue
            if name in seen:
                raise CaseError("parity_cases.txt:%d: case %s twice" % (n, name))
            seen.add(name)
            kv = {}
            for item in split_values(args):
                k, _, v = item.partition("=")
                kv[k] = v
            cases.append(Case(name, sid, kv, flags, by_id[sid]))
    if missing:
        raise CaseError("\n  ".join(missing))
    if auto:
        manual = {c.id for c in cases}
        for op in ops:
            sid = op.row["id"]
            if sid in manual or any(fnmatch.fnmatchcase(sid, p) for p in skips):
                continue
            req = ([op.receiver] if op.receiver else []) + op.params
            kv = {p.arg.name: auto_value(p) for p in req}
            if None in kv.values():
                continue
            name = "auto_" + sid.replace(".", "_")
            cases.append(Case(name, sid, kv, set(), op))
    # A factory makes its result where its tensor options say, on the CPU
    # when they say nothing: a case that names no device runs on the CPU
    # whatever the test device is. Each such case gets a twin on the test
    # device, after every other case so that the numbers (the seeds) of the
    # cases before them stay what they were (#2812).
    names = {c.name for c in cases}
    for c in list(cases):
        if "device" not in c.args and any(a.name == "device" for a in c.op.schema.args):
            twin = c.name + "_dev"
            if twin in names:
                raise CaseError("case %s: %s is the name of its twin on the test device" % (twin, twin))
            names.add(twin)
            kv = dict(c.args)
            kv["device"] = "dev"
            cases.append(Case(twin, c.id, kv, set(c.flags), c.op))
    for i, c in enumerate(cases):
        c.index = i + 1
        check_case(c)
    return cases


def check_case(c: Case) -> None:
    op = c.op
    names = {p.arg.name for p in ([op.receiver] if op.receiver else []) + op.params + op.options}
    if op.tensor_options:
        names |= {"dtype", "layout", "device", "pin_memory"}
    for k in c.args:
        if k not in names:
            raise CaseError("case %s: %s has no argument %s" % (c.name, c.id, k))
    for p in ([op.receiver] if op.receiver else []) + op.params:
        if p.arg.name not in c.args:
            raise CaseError("case %s: argument %s of %s is required" % (c.name, p.arg.name, c.id))


# ── Values ──────────────────────────────────────────────────────────────────

TENSOR_RE = re.compile(r"^(f64|f32|p64|p32|u64|i64|x64|b8)\[([0-9,]*)\]((?:\.[tg])*)$")


@dataclass
class TSpec:
    kind: str
    sizes: List[int]
    transpose: bool
    grad: bool


def parse_tensor(v: str) -> TSpec:
    m = TENSOR_RE.match(v)
    if not m:
        raise CaseError("not a tensor value: " + v)
    sizes = [int(x) for x in m.group(2).split(",") if x]
    sfx = m.group(3)
    return TSpec(m.group(1), sizes, ".t" in sfx, ".g" in sfx)


def list_items(v: str) -> List[str]:
    if not (v.startswith("[") and v.endswith("]")):
        raise CaseError("not a list: " + v)
    inner = v[1:-1]
    out, depth, cur = [], 0, ""
    for ch in inner:
        if ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def default_value(iron_default: Optional[str]) -> str:
    """The case spelling of an upstream default, from its Iron spelling."""
    d = iron_default
    if d is None or d == "null":
        return "null"
    m = re.match(r"^MlScalar\.(int|float)\((.*)\)$", d)
    if m:
        return "%s:%s" % (m.group(1), m.group(2))
    m = re.match(r"^Ml(?:Dtype|Layout|MemoryFormat)\.(\w+)$", d)
    if m:
        return m.group(1)
    return d.replace(" ", "")


DTYPE_CPP = {"Float32": "at::kFloat", "Float64": "at::kDouble", "Float16": "at::kHalf",
             "BFloat16": "at::kBFloat16", "Int8": "at::kChar", "Int16": "at::kShort",
             "Int32": "at::kInt", "Int64": "at::kLong", "UInt8": "at::kByte", "Bool": "at::kBool",
             "Complex64": "at::kComplexFloat", "Complex128": "at::kComplexDouble"}
LAYOUT_CPP = {"Strided": "at::kStrided", "Sparse": "at::kSparse", "SparseCsr": "at::kSparseCsr"}
MEMFMT_CPP = {"Contiguous": "c10::MemoryFormat::Contiguous", "Preserve": "c10::MemoryFormat::Preserve",
              "ChannelsLast": "c10::MemoryFormat::ChannelsLast",
              "ChannelsLast3d": "c10::MemoryFormat::ChannelsLast3d"}


class Emitter:
    """Iron and C++ expressions for the case values of one call."""

    def __init__(self, case: Case):
        self.case = case
        self.seed = 0
        self.inputs: List[tuple] = []   # (label, iron var, cpp var)
        self.grads: List[tuple] = []
        self.iron: List[str] = []
        self.cpp: List[str] = []

    def tensor(self, v: str, label: str, var: str):
        t = parse_tensor(v)
        self.seed += 1
        sizes = ", ".join(str(s) for s in t.sizes)
        self.iron.append('    val %s = P.t("%s", [%s], %d, %s, %s, dev)' % (
            var, t.kind, sizes, self.seed, "true" if t.transpose else "false", "true" if t.grad else "false"))
        self.cpp.append('    at::Tensor %s = mk("%s", {%s}, %d, %s, %s, dev);' % (
            var, t.kind, sizes, self.seed, "true" if t.transpose else "false", "true" if t.grad else "false"))
        self.inputs.append((label, var, var))
        if t.grad:
            self.grads.append((label, var, var))
        return var, var

    def value(self, p, v: str, var: str):
        """(Iron expression, C++ expression) of value text v for param p."""
        ity = p.lo.iron_type
        t = p.arg.type
        base = t.base
        opt = ity.endswith("?") and not ity.startswith("[Tensor?]")
        if v == "null":
            if not opt:
                raise CaseError("case %s: %s cannot be null" % (self.case.name, p.arg.name))
            return "null", "std::nullopt"
        if base == "Tensor":
            if t.is_list:
                ivs, cvs = [], []
                for j, item in enumerate(list_items(v)):
                    if item == "null":
                        ivs.append("null")
                        cvs.append("std::nullopt")
                    else:
                        iv, cv = self.tensor(item, "%s.%d" % (p.arg.name, j), "%s_%d" % (var, j))
                        ivs.append(iv)
                        cvs.append(cv)
                if t.elem_optional:
                    self.cpp.append("    c10::List<std::optional<at::Tensor>> %s;" % var)
                    for cv in cvs:
                        self.cpp.append("    %s.push_back(%s);" % (var, "std::optional<at::Tensor>()" if cv == "std::nullopt" else "std::optional<at::Tensor>(%s)" % cv))
                    return "[" + ", ".join(ivs) + "]", var
                self.cpp.append("    std::vector<at::Tensor> %s = {%s};" % (var, ", ".join(cvs)))
                return "[" + ", ".join(ivs) + "]", var
            iv, cv = self.tensor(v, p.arg.name, var)
            if t.optional:
                return iv, "std::optional<at::Tensor>(%s)" % cv
            return iv, cv
        if base in ("int", "SymInt"):
            sym = base == "SymInt"
            if t.is_list:
                items = [str(int(x)) for x in list_items(v)]
                ctype = "c10::SymInt" if sym else "int64_t"
                self.cpp.append("    std::vector<%s> %s = {%s};" % (ctype, var, ", ".join(
                    ("c10::SymInt(%s)" % x) if sym else x for x in items)))
                ref = "c10::SymIntArrayRef(%s)" % var if sym else "at::IntArrayRef(%s)" % var
                if t.optional:
                    ref = ("at::OptionalSymIntArrayRef(%s)" if sym else "at::OptionalIntArrayRef(%s)") % ref
                return "[" + ", ".join(items) + "]", ref
            x = str(int(v))
            c = "c10::SymInt(int64_t(%s))" % x if sym else "int64_t(%s)" % x
            if t.optional:
                c = "std::optional<%s>(%s)" % ("c10::SymInt" if sym else "int64_t", c)
            return x, c
        if base == "float":
            if t.is_list:
                items = [fmt_float(x) for x in list_items(v)]
                self.cpp.append("    std::vector<double> %s = {%s};" % (var, ", ".join(items)))
                return "[" + ", ".join(items) + "]", "std::optional<at::ArrayRef<double>>(%s)" % var
            x = fmt_float(v)
            return x, ("std::optional<double>(%s)" % x) if t.optional else x
        if base == "bool":
            if t.is_list:
                items = [b for b in list_items(v)]
                self.cpp.append("    std::array<bool, %d> %s = {%s};" % (len(items), var, ", ".join(items)))
                return "[" + ", ".join(items) + "]", var
            return v, ("std::optional<bool>(%s)" % v) if t.optional else v
        if base == "str":
            s = v.strip('"')
            self.cpp.append('    std::string %s = "%s";' % (var, s))
            c = "c10::string_view(%s)" % var
            return '"%s"' % s, ("std::optional<c10::string_view>(%s)" % c) if t.optional else c
        if base == "Scalar" and t.is_list:
            ivs, cvs = [], []
            for item in list_items(v):
                kind, _, x = item.partition(":")
                if kind == "int":
                    ivs.append("MlScalar.int(%d)" % int(x))
                    cvs.append("at::Scalar(int64_t(%d))" % int(x))
                elif kind == "float":
                    ivs.append("MlScalar.float(%s)" % fmt_float(x))
                    cvs.append("at::Scalar(double(%s))" % fmt_float(x))
                else:
                    raise CaseError("case %s: Scalar value %s" % (self.case.name, item))
            self.cpp.append("    std::vector<at::Scalar> %s = {%s};" % (var, ", ".join(cvs)))
            return "[" + ", ".join(ivs) + "]", "at::ArrayRef<at::Scalar>(%s)" % var
        if base == "Scalar":
            kind, _, x = v.partition(":")
            if kind == "int":
                iv, cv = "MlScalar.int(%d)" % int(x), "at::Scalar(int64_t(%d))" % int(x)
            elif kind == "float":
                iv, cv = "MlScalar.float(%s)" % fmt_float(x), "at::Scalar(double(%s))" % fmt_float(x)
            elif kind == "bool":
                iv, cv = "MlScalar.bool(%s)" % x, "at::Scalar(bool(%s))" % x
            else:
                raise CaseError("case %s: Scalar value %s" % (self.case.name, v))
            return iv, ("std::optional<at::Scalar>(%s)" % cv) if t.optional else cv
        if base == "ScalarType":
            return "MlDtype." + v, ("std::optional<at::ScalarType>(%s)" if t.optional else "%s") % DTYPE_CPP[v]
        if base == "Layout":
            return "MlLayout." + v, ("std::optional<at::Layout>(%s)" if t.optional else "%s") % LAYOUT_CPP[v]
        if base == "MemoryFormat":
            return "MlMemoryFormat." + v, ("std::optional<c10::MemoryFormat>(%s)" if t.optional else "%s") % MEMFMT_CPP[v]
        if base == "Device":
            if v != "dev":
                raise CaseError("case %s: a device is `dev`" % self.case.name)
            return "dev", ("std::optional<at::Device>(dev)" if t.optional else "dev")
        if base == "Generator":
            m = re.match(r"^gen:(\d+)$", v)
            if not m:
                raise CaseError("case %s: generator value %s" % (self.case.name, v))
            self.iron.append("    val %s = P.gen(%s, dev)" % (var, m.group(1)))
            self.cpp.append("    at::Generator %s = make_gen(%s, dev);" % (var, m.group(1)))
            return var, "std::optional<at::Generator>(%s)" % var
        raise CaseError("case %s: no value form for %s" % (self.case.name, t.text))


def fmt_float(x: str) -> str:
    v = float(x)
    from decimal import Decimal
    s = format(Decimal(repr(v)), "f")
    return s if "." in s else s + ".0"


# ── Program text ─────────────────────────────────────────────────────────────

def emit_case(c: Case):
    op = c.op
    e = Emitter(c)
    ml = __import__("ml_ops")
    params_req = op.params
    # Values of every schema argument, in schema order.
    iron_vals: Dict[str, str] = {}
    cpp_args: List[str] = []
    topt = {}
    for k in ("dtype", "layout", "device", "pin_memory"):
        topt[k] = None
    all_params = ([op.receiver] if op.receiver else []) + op.params + op.options
    for a in op.schema.args:
        if op.tensor_options and a.name in topt:
            p = ml.TOPT[a.name]
            fake = type("P", (), {})()
            fake.lo = p
            fake.arg = a
            v = c.args.get(a.name, "null")
            iv, cv = e.value(fake, v, "a_" + a.name)
            topt[a.name] = iv if a.name in c.args else None
            cpp_args.append(cv)
            continue
        p = next(p for p in all_params if p.arg is a)
        given = a.name in c.args
        v = c.args[a.name] if given else default_value(p.lo.default)
        iv, cv = e.value(p, v, "a_" + a.name)
        cpp_args.append(cv)
        if given or p in params_req or p is op.receiver:
            iron_vals[a.name] = iv
    # The Iron call.
    opts_given = [p for p in op.options if p.arg.name in iron_vals] or any(topt[k] for k in topt)
    args = [iron_vals[p.arg.name] for p in op.params]
    target = ("a_self." if op.method else "Ml.")
    if opts_given:
        e.iron.append("    var o = %s.defaults()" % op.options_type)
        for p in op.options:
            if p.arg.name in iron_vals:
                e.iron.append("    o.%s = %s" % (p.name, iron_vals[p.arg.name]))
        if any(topt[k] for k in topt):
            vals = ", ".join(topt[k] or "null" for k in ("dtype", "layout", "device", "pin_memory"))
            if op.options_type == "MlTensorOptions":
                e.iron.append("    o = MlTensorOptions(%s)" % vals)
            else:
                e.iron.append("    o.tensor = MlTensorOptions(%s)" % vals)
        call = "%s%s(%s)" % (target, ml.with_name(op.iron), ", ".join(args + ["o"]))
    else:
        call = "%s%s(%s)" % (target, op.iron, ", ".join(args))
    cpp_call = "%s::call(%s)" % (ml.ops_struct(op.schema), ", ".join(cpp_args))

    labels = ", ".join('"%s"' % l for l, _, _ in e.inputs)
    iv_in = ", ".join(i for _, i, _ in e.inputs)
    cv_in = ", ".join(cv for _, _, cv in e.inputs)
    mutated = []
    for a in op.schema.args:
        if a.type.mutable and a.type.base == "Tensor":
            for l, i, cv in e.inputs:
                if l == a.name or l.startswith(a.name + "."):
                    mutated.append((l, i, cv))
    I = ["func case_%d(dev: MlDevice) {" % c.index,
         '    P.begin(%d, "%s", "%s")' % (c.index, c.name, c.id)]
    I += e.iron
    I.append("    val ins: [Tensor] = [%s]" % iv_in)
    I.append("    val names: [String] = [%s]" % labels)
    C = ["static void case_%d(const at::Device &dev) {" % c.index,
         '    begin(%d, "%s", "%s");' % (c.index, c.name, c.id)]
    C += e.cpp
    C.append("    std::vector<at::Tensor> ins = {%s};" % cv_in)
    C.append("    std::vector<std::string> names = {%s};" % labels)
    C.append("    try {")
    r = op.result
    k = r.kind
    after_i = ['P.tensor("after:%s", %s, ins, names)' % (l, i) for l, i, _ in mutated]
    after_c = ['show_tensor("after:%s", %s, ins, names);' % (l, cv) for l, _, cv in mutated]
    back_i, back_c = [], []
    if "backward" in c.flags:
        back_i.append("P.backward(r0)")
        back_c.append("backward(r0);")
        for l, i, cv in e.grads:
            back_i.append('P.grad("%s", %s)' % (l, i))
            back_c.append('show_grad("%s", %s);' % (l, cv))
    if k == "void":
        I.append("    match %s {" % call)
        I.append("        Result.Ok(_) -> {")
        I.append('            println("  ok")')
        I += ["            " + x for x in after_i]
        I.append("        }")
        I.append("        Result.Err(err) -> P.error(err)")
        I.append("    }")
        C.append("        %s;" % cpp_call)
        C.append('        std::printf("  ok\\n");')
        C += ["        " + x for x in after_c]
    else:
        I.append("    match %s {" % call)
        I.append("        Result.Ok(v) -> {")
        body_i = []
        body_c = []
        if k == "tensor":
            body_i.append("val r0 = v")
            body_i.append('P.tensor("r0", r0, ins, names)')
            body_c.append("at::Tensor r0 = %s;" % cpp_call)
            body_c.append('show_tensor("r0", r0, ins, names);')
        elif k == "tensors":
            body_i.append("val (%s) = v" % ", ".join("r%d" % j for j in range(r.count)))
            body_c.append("auto rt = %s;" % cpp_call)
            for j in range(r.count):
                body_i.append('P.tensor("r%d", r%d, ins, names)' % (j, j))
                body_c.append("at::Tensor r%d = std::get<%d>(rt);" % (j, j))
                body_c.append('show_tensor("r%d", r%d, ins, names);' % (j, j))
        elif k == "tensor_list":
            body_i.append("P.tensors(v, ins, names)")
            body_i.append("val r0 = v[0]") if "backward" in c.flags else None
            body_c.append("std::vector<at::Tensor> rl = %s;" % cpp_call)
            body_c.append("show_tensors(rl, ins, names);")
            if "backward" in c.flags:
                body_c.append("at::Tensor r0 = rl[0];")
        elif k == "scalar":
            body_i.append("P.scalar(v)")
            body_c.append("show_scalar(%s);" % cpp_call)
        elif k == "dtype":
            body_i.append('println("  dtype {P.dtype(v)}")')
            body_c.append('std::printf("  dtype %%s\\n", c10::toString(%s));' % cpp_call)
        elif k == "bool":
            body_i.append('println("  bool {v}")')
            body_c.append('std::printf("  bool %%s\\n", bool_value(%s) ? "true" : "false");' % cpp_call)
        elif k == "qscheme":
            body_i.append('println("  qscheme {P.qscheme(v)}")')
            body_c.append('std::printf("  qscheme %%d\\n", (int)%s);' % cpp_call)
        elif k == "mixed":
            if r.object_name:
                # Fields of the result object (a tuple holding a list cannot
                # be taken apart in a match arm).
                el = ["v.%s" % n for n in r.names]
            else:
                body_i.append("val (%s) = v" % ", ".join("r%d" % j for j in range(r.count)))
                el = ["r%d" % j for j in range(r.count)]
            body_c.append("auto rt = %s;" % cpp_call)
            for j, ch in enumerate(r.shape):
                if ch == "T":
                    body_i.append('P.tensor("r%d", %s, ins, names)' % (j, el[j]))
                    body_c.append("at::Tensor r%d = std::get<%d>(rt);" % (j, j))
                    body_c.append('show_tensor("r%d", r%d, ins, names);' % (j, j))
                elif ch == "L":
                    body_i.append("P.tensors(%s, ins, names)" % el[j])
                    body_c.append("std::vector<at::Tensor> r%d = std::get<%d>(rt);" % (j, j))
                    body_c.append("show_tensors(r%d, ins, names);" % j)
                elif ch == "F":
                    body_i.append('println("  float {%s.to_bits()}")' % el[j])
                    body_c.append('std::printf("  float %%llu\\n", (unsigned long long)bits(std::get<%d>(rt)));' % j)
                else:
                    body_i.append('println("  int {%s}")' % el[j])
                    body_c.append('std::printf("  int %%lld\\n", (long long)int_value(std::get<%d>(rt)));' % j)
        elif k == "int":
            body_i.append('println("  int {v}")')
            body_c.append('std::printf("  int %%lld\\n", (long long)int_value(%s));' % cpp_call)
        elif k == "float":
            body_i.append('println("  float {v.to_bits()}")')
            body_c.append('std::printf("  float %%llu\\n", (unsigned long long)bits(%s));' % cpp_call)
        body_i += after_i + back_i
        body_c += after_c + back_c
        I += ["            " + x for x in body_i if x]
        I.append("        }")
        I.append("        Result.Err(err) -> P.error(err)")
        I.append("    }")
        C += ["        " + x for x in body_c]
    C.append("    } catch (...) {")
    C.append("        show_error();")
    C.append("    }")
    C.append("}")
    I.append("}")
    return I, C


def emit(cases: List[Case], iron_path: str, cpp_path: str, list_path: str) -> Dict[str, str]:
    note = "generated by src/ml/gen/ml_ops.py from src/ml/gen/parity_cases.txt; do not edit"
    I = ["// parity.iron -- the Iron side of the ml operator parity cases (#1100).",
         "// " + note + ".",
         "// tests/integration/ml/parity/run_parity.sh compares its output with",
         "// parity_ref.cpp's, case by case; see src/ml/gen/ml_parity.py.",
         "import ml",
         "import os",
         ""]
    I += IRON_PRELUDE.strip("\n").split("\n")
    I.append("")
    C = ["// parity_ref.cpp -- the native C++ side of the ml operator parity cases",
         "// (#1100); " + note + ".",
         ""]
    C += CPP_PRELUDE.strip("\n").split("\n")
    C.append("")
    for c in cases:
        i, cc = emit_case(c)
        I += i + [""]
        C += cc + [""]
    I.append("func main() {")
    I.append("    val dev = P.device()")
    I.append('    println("device {dev.to_string()}")')
    for c in cases:
        I.append("    case_%d(dev)" % c.index)
    I.append('    println("live tensors at exit: {Ml.live_tensors()}")')
    I.append("}")
    C.append("int main() {")
    C.append("    at::Device dev = test_device();")
    C.append('    std::printf("device %s\\n", device_name(dev).c_str());')
    for c in cases:
        C.append("    case_%d(dev);" % c.index)
    C.append('    std::printf("live tensors at exit: 0\\n");')
    C.append("    return 0;")
    C.append("}")
    L = ["# The parity cases (" + note + "): index, name, overload.", "index\tname\tid"]
    for c in cases:
        L.append("%d\t%s\t%s" % (c.index, c.name, c.id))
    return {iron_path: "\n".join(I) + "\n", cpp_path: "\n".join(C) + "\n", list_path: "\n".join(L) + "\n"}


IRON_PRELUDE = r'''
// Inputs and the canonical output format, shared by every case.
object P {
    static func device() -> MlDevice {
        val d = OS.env_or("IRON_ML_PARITY_DEVICE", "cpu")
        if d == "cuda" {
            if not Ml.cuda_is_available() {
                println("SKIP no CUDA device")
                OS.exit(0)
            }
            return MlDevice.cuda(0)
        }
        return MlDevice.cpu()
    }

    static func begin(index: Int, name: String, id: String) {
        println("case {name} {id}")
        val _ = Ml.manual_seed(index)
    }

    // The value of element k of a test tensor of the given kind.
    static func value(kind: String, k: Int, seed: Int) -> Float {
        val m = (k * 7 + seed * 3) % 11
        if kind == "p64" or kind == "p32" {
            return Float(m + 1) * 0.25
        }
        if kind == "u64" {
            return Float(m + 1) / 12.0
        }
        if kind == "i64" {
            return Float(m - 5)
        }
        if kind == "x64" {
            return Float((k * 7 + seed * 3) % 3)
        }
        return Float(m - 5) * 0.25
    }

    static func made(kind: String, sizes: [Int], seed: Int, dev: MlDevice) -> Tensor {
        var n = 1
        for s in sizes {
            n = n * s
        }
        if kind == "f64" or kind == "p64" or kind == "u64" {
            var vs: [Float] = []
            for k in range(n) {
                vs.push(P.value(kind, k, seed))
            }
            return P.ok(Ml.from_floats(vs, sizes, dev))
        }
        if kind == "f32" or kind == "p32" {
            var vs: [Float32] = []
            for k in range(n) {
                vs.push(Float32(P.value(kind, k, seed)))
            }
            return P.ok(Ml.from_float32s(vs, sizes, dev))
        }
        if kind == "i64" or kind == "x64" {
            var vs: [Int] = []
            for k in range(n) {
                vs.push(Int(P.value(kind, k, seed)))
            }
            return P.ok(Ml.from_ints(vs, sizes, dev))
        }
        var vs: [Bool] = []
        for k in range(n) {
            vs.push((k * 7 + seed * 3) % 3 == 0)
        }
        return P.ok(Ml.from_bools(vs, sizes, dev))
    }

    static func t(kind: String, sizes: [Int], seed: Int, transpose: Bool, grad: Bool, dev: MlDevice) -> Tensor {
        var t = P.made(kind, sizes, seed, dev)
        if transpose {
            t = P.ok(t.transpose_int(0, 1))
        }
        if grad {
            t = P.ok(t.requires_grad_())
        }
        return t
    }

    // The tensor of a successful input step; a failed one ends the program
    // (the recursive return only satisfies the result check: OS.exit does
    // not return).
    static func ok(r: Result[Tensor, MlError]) -> Tensor {
        match r {
            Result.Ok(t) -> return t
            Result.Err(e) -> {
                println("input failed: {e.to_string()}")
                OS.exit(2)
            }
        }
        return P.ok(r)
    }

    static func gen(seed: Int, dev: MlDevice) -> MlGenerator {
        match MlGenerator.new(dev, seed) {
            Result.Ok(g) -> return g
            Result.Err(e) -> {
                println("generator failed: {e.to_string()}")
                OS.exit(2)
            }
        }
        return P.gen(seed, dev)
    }

    static func ints(xs: [Int]) -> String {
        var parts: [String] = []
        for x in xs {
            parts.push("{x}")
        }
        return "[" + ", ".join(parts) + "]"
    }

    static func tensor(label: String, t: Tensor, ins: [Tensor], names: [String]) {
        if not t.defined() {
            println("  {label} undefined")
            return
        }
        var aliases: [String] = []
        for i in range(ins.len()) {
            if t.is_alias_of(ins[i]) {
                aliases.push(names[i])
            }
        }
        var grad = 0
        if t.requires_grad() {
            grad = 1
        }
        var line = "  {label} sizes={P.ints(t.sizes())} strides={P.ints(t.strides())} offset={t.storage_offset()} dtype={t.dtype_name()} device={t.device().to_string()} grad={grad} alias=[{",".join(aliases)}] values="
        match t.to_floats() {
            Result.Ok(vs) -> {
                var bits: [String] = []
                for v in vs {
                    bits.push("{v.to_bits()}")
                }
                line = line + "[" + " ".join(bits) + "]"
            }
            Result.Err(e) -> line = line + "error"
        }
        println(line)
    }

    static func tensors(ts: [Tensor], ins: [Tensor], names: [String]) {
        println("  list {ts.len()}")
        for i in range(ts.len()) {
            P.tensor("r{i}", ts[i], ins, names)
        }
    }

    static func qscheme(q: MlQScheme) -> Int {
        match q {
            MlQScheme.PerTensorAffine -> return 0
            MlQScheme.PerChannelAffine -> return 1
            MlQScheme.PerTensorSymmetric -> return 2
            MlQScheme.PerChannelSymmetric -> return 3
            MlQScheme.PerChannelAffineFloatQParams -> return 4
        }
    }

    static func scalar(s: MlScalar) {
        println("  scalar kind={s.kind} i={s.i} f={s.f.to_bits()}")
    }

    static func dtype(d: MlDtype) -> String {
        match d {
            MlDtype.Float32 -> return "Float"
            MlDtype.Float64 -> return "Double"
            MlDtype.Float16 -> return "Half"
            MlDtype.BFloat16 -> return "BFloat16"
            MlDtype.Int8 -> return "Char"
            MlDtype.Int16 -> return "Short"
            MlDtype.Int32 -> return "Int"
            MlDtype.Int64 -> return "Long"
            MlDtype.UInt8 -> return "Byte"
            MlDtype.Bool -> return "Bool"
            MlDtype.Complex64 -> return "ComplexFloat"
            MlDtype.Complex128 -> return "ComplexDouble"
            MlDtype.Other -> return "Other"
        }
    }

    static func kind(k: MlErrorKind) -> String {
        match k {
            MlErrorKind.Torch -> return "Torch"
            MlErrorKind.Index -> return "Index"
            MlErrorKind.Value -> return "Value"
            MlErrorKind.Type -> return "Type"
            MlErrorKind.NotImplemented -> return "NotImplemented"
            MlErrorKind.OutOfMemory -> return "OutOfMemory"
            MlErrorKind.InvalidArgument -> return "InvalidArgument"
            MlErrorKind.Backend -> return "Backend"
            MlErrorKind.DeviceUnavailable -> return "DeviceUnavailable"
        }
    }

    static func error(e: MlError) {
        println("  error kind={P.kind(e.kind)} message={e.message}")
    }

    static func backward(r: Tensor) {
        match r.sum() {
            Result.Ok(s) -> {
                match s.backward() {
                    Result.Ok(_) -> {}
                    Result.Err(err) -> P.error(err)
                }
            }
            Result.Err(e) -> P.error(e)
        }
    }

    static func grad(label: String, t: Tensor) {
        val g = t.grad()
        if g == null {
            println("  grad:{label} none")
        } else {
            val none: [Tensor] = []
            val no_names: [String] = []
            P.tensor("grad:{label}", g, none, no_names)
        }
    }
}
'''

CPP_PRELUDE = r'''
#include <torch/torch.h>
#include <ATen/Operators.h>

#include <dlfcn.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// As the bridge (iron_ml_bridge.cpp): without cuDNN's engine libraries,
// cuDNN is turned off.
static void cudnn_check() {
    void *front = dlopen("libcudnn.so.9", RTLD_LAZY | RTLD_NOLOAD);
    if (!front) return;
    void *graph = dlopen("libcudnn_graph.so.9", RTLD_LAZY);
    if (graph) {
        dlclose(graph);
    } else {
        at::globalContext().setUserEnabledCuDNN(false);
    }
    dlclose(front);
}

static at::Device test_device() {
    cudnn_check();
    const char *d = std::getenv("IRON_ML_PARITY_DEVICE");
    if (d && std::string(d) == "cuda") {
        if (!torch::cuda::is_available()) {
            std::printf("SKIP no CUDA device\n");
            std::exit(0);
        }
        return at::Device(at::kCUDA, 0);
    }
    return at::Device(at::kCPU);
}

static std::string device_name(const at::Device &d) {
    return d.is_cuda() ? "cuda:" + std::to_string(static_cast<int>(d.index())) : "cpu";
}

static void begin(int index, const char *name, const char *id) {
    std::printf("case %s %s\n", name, id);
    torch::manual_seed(static_cast<uint64_t>(index));
}

static double value(const std::string &kind, int64_t k, int64_t seed) {
    int64_t m = (k * 7 + seed * 3) % 11;
    if (kind == "p64" || kind == "p32") return static_cast<double>(m + 1) * 0.25;
    if (kind == "u64") return static_cast<double>(m + 1) / 12.0;
    if (kind == "i64") return static_cast<double>(m - 5);
    if (kind == "x64") return static_cast<double>((k * 7 + seed * 3) % 3);
    return static_cast<double>(m - 5) * 0.25;
}

static at::Tensor mk(const std::string &kind, std::vector<int64_t> sizes, int64_t seed,
                     bool transpose, bool grad, const at::Device &dev) {
    int64_t n = 1;
    for (int64_t s : sizes) n *= s;
    at::Tensor t;
    if (kind == "f64" || kind == "p64" || kind == "u64") {
        t = at::empty(sizes, at::kDouble);
        for (int64_t k = 0; k < n; k++) t.data_ptr<double>()[k] = value(kind, k, seed);
    } else if (kind == "f32" || kind == "p32") {
        t = at::empty(sizes, at::kFloat);
        for (int64_t k = 0; k < n; k++) t.data_ptr<float>()[k] = static_cast<float>(value(kind, k, seed));
    } else if (kind == "i64" || kind == "x64") {
        t = at::empty(sizes, at::kLong);
        for (int64_t k = 0; k < n; k++) t.data_ptr<int64_t>()[k] = static_cast<int64_t>(value(kind, k, seed));
    } else {
        t = at::empty(sizes, at::kBool);
        for (int64_t k = 0; k < n; k++) t.data_ptr<bool>()[k] = (k * 7 + seed * 3) % 3 == 0;
    }
    if (!dev.is_cpu()) t = t.to(dev);
    if (transpose) t = t.transpose(0, 1);
    if (grad) t = t.requires_grad_(true);
    return t;
}

static at::Generator make_gen(uint64_t seed, const at::Device &dev) {
    at::Generator g = at::globalContext().defaultGenerator(dev).clone();
    std::lock_guard<std::mutex> lock(g.mutex());
    g.set_current_seed(seed);
    return g;
}

static std::string ints(at::IntArrayRef xs) {
    std::string s = "[";
    for (size_t i = 0; i < xs.size(); i++) {
        if (i) s += ", ";
        s += std::to_string(xs[i]);
    }
    return s + "]";
}

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

static int64_t int_value(int64_t v) { return v; }
static int64_t int_value(const c10::SymInt &v) { return v.expect_int(); }
static bool bool_value(bool v) { return v; }
static bool bool_value(const c10::SymBool &v) { return v.guard_bool(__FILE__, __LINE__); }

// As the bridge: inspection of a sparse or nested tensor reports no
// strides, offset 0; an alias check that throws is no alias.
static void show_tensor(const std::string &label, const at::Tensor &t,
                        const std::vector<at::Tensor> &ins, const std::vector<std::string> &names) {
    if (!t.defined()) {
        std::printf("  %s undefined\n", label.c_str());
        return;
    }
    bool strided = t.layout() == at::kStrided && !t.is_nested();
    std::string aliases;
    for (size_t i = 0; i < ins.size(); i++) {
        bool a = false;
        if (ins[i].defined()) {
            try {
                a = t.is_alias_of(ins[i]);
            } catch (...) {
                a = false;
            }
        }
        if (a) aliases += (aliases.empty() ? "" : ",") + names[i];
    }
    std::string line = "  " + label + " sizes=" + ints(t.sizes()) +
                       " strides=" + (strided ? ints(t.strides()) : std::string("[]")) +
                       " offset=" + std::to_string(strided ? t.storage_offset() : 0) +
                       " dtype=" + c10::toString(t.scalar_type()) +
                       " device=" + device_name(t.device()) +
                       " grad=" + (t.requires_grad() ? "1" : "0") + " alias=[" + aliases + "] values=";
    try {
        int64_t n = t.numel();
        at::Tensor c = t.detach().to(torch::kCPU, torch::kDouble).contiguous();
        std::vector<double> vs(static_cast<size_t>(n));
        if (n > 0) std::memcpy(vs.data(), c.data_ptr(), static_cast<size_t>(n) * sizeof(double));
        line += "[";
        for (int64_t i = 0; i < n; i++) {
            if (i) line += " ";
            line += std::to_string(bits(vs[static_cast<size_t>(i)]));
        }
        line += "]";
    } catch (...) {
        line += "error";
    }
    std::printf("%s\n", line.c_str());
}

static void show_tensors(const std::vector<at::Tensor> &ts, const std::vector<at::Tensor> &ins,
                         const std::vector<std::string> &names) {
    std::printf("  list %zu\n", ts.size());
    for (size_t i = 0; i < ts.size(); i++) show_tensor("r" + std::to_string(i), ts[i], ins, names);
}

// The bridge's own checks (iron_ml_bridge_internal.h).
struct ArgumentError {
    std::string text;
};

static void show_scalar(const at::Scalar &s) {
    int kind = 1;
    int64_t i = 0;
    double f = 0.0;
    if (s.isBoolean()) {
        kind = 2;
        i = s.toBool() ? 1 : 0;
        f = static_cast<double>(i);
    } else if (s.isIntegral(false)) {
        kind = 0;
        i = s.toLong();
        f = static_cast<double>(i);
    } else if (s.isFloatingPoint()) {
        f = s.toDouble();
        i = static_cast<int64_t>(f);
    } else {
        throw ArgumentError{"the scalar is complex, which the ml module does not represent yet"};
    }
    std::printf("  scalar kind=%d i=%lld f=%llu\n", kind, (long long)i, (unsigned long long)bits(f));
}

// The error classes in the bridge's order (iron_ml_bridge_internal.h).
static void show_error() {
    try {
        throw;
    } catch (const ArgumentError &e) {
        std::printf("  error kind=InvalidArgument message=%s\n", e.text.c_str());
    } catch (const c10::IndexError &e) {
        std::printf("  error kind=Index message=%s\n", e.what_without_backtrace());
    } catch (const c10::ValueError &e) {
        std::printf("  error kind=Value message=%s\n", e.what_without_backtrace());
    } catch (const c10::TypeError &e) {
        std::printf("  error kind=Type message=%s\n", e.what_without_backtrace());
    } catch (const c10::NotImplementedError &e) {
        std::printf("  error kind=NotImplemented message=%s\n", e.what_without_backtrace());
    } catch (const c10::OutOfMemoryError &e) {
        std::printf("  error kind=OutOfMemory message=%s\n", e.what_without_backtrace());
    } catch (const c10::Error &e) {
        std::printf("  error kind=Torch message=%s\n", e.what_without_backtrace());
    } catch (const std::bad_alloc &) {
        std::printf("  error kind=OutOfMemory message=out of memory\n");
    } catch (const std::exception &e) {
        std::printf("  error kind=Backend message=%s\n", e.what());
    }
}

static void backward(const at::Tensor &r) {
    try {
        r.sum().backward();
    } catch (...) {
        show_error();
    }
}

static void show_grad(const std::string &label, const at::Tensor &t) {
    const at::Tensor &g = t.grad();
    if (!g.defined()) {
        std::printf("  grad:%s none\n", label.c_str());
        return;
    }
    show_tensor("grad:" + label, g, {}, {});
}
'''
