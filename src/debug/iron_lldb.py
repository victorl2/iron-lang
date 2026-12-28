"""LLDB formatters for Iron values in programs built with `iron build --debug`.

Load with `command script import <iron lib>/debug/iron_lldb.py` (the VS
Code launch configurations in the guide do it).

    enum            Ok(5), Rect(2, 3), Empty; children: the payload
    interface       the implementing type and its value
    shared T, weak T   shared Point {x = 3, y = 4} (strong=2, weak=0)
    shared [T]      shared size=2 (strong=1, weak=0); children: the elements
    closure         func __lambda_0 at main.iron:9; children: the captures
    String          "hello"
    [T]             size=3 { [0] = 1, [1] = 2, [2] = 3 }
    Map[K, V]       size=2 { [0] = "a": 1, ... }
    Set[T]          size=2 { [0] = 1, [1] = 2 }
    T?              the value, or null

The `locals` command lists the selected frame's Iron bindings without the
compiler's temporaries (see iron_variables).
"""
import lldb
import re

# Debugger script loaders do not consistently add the script directory to sys.path.
import importlib.util as _importlib
import os as _os
_simd_spec = _importlib.spec_from_file_location("iron_simd_debug", _os.path.join(_os.path.dirname(__file__), "iron_simd_debug.py"))
_simd = _importlib.module_from_spec(_simd_spec)
_simd_spec.loader.exec_module(_simd)



_ENCODED_IRON_NAME = re.compile(r"Iron__id_([0-9a-f]+)")


def _iron_name(name):
    """Decode a target-reserved C identifier back to its Iron spelling."""
    def decode(match):
        digits = match.group(1)
        if len(digits) % 2:
            return match.group(0)
        try:
            return bytes.fromhex(digits).decode("ascii")
        except (ValueError, UnicodeDecodeError):
            return match.group(0)
    return _ENCODED_IRON_NAME.sub(decode, name or "")


def _string(valobj):
    heap = valobj.GetChildMemberWithName("heap")
    flags = heap.GetChildMemberWithName("flags").GetValueAsUnsigned(0)
    err = lldb.SBError()
    process = valobj.GetProcess()
    # Heap, interned, JSON plain ASCII, and JSON valid UTF-8 (iron_runtime.h).
    if flags & ~0x0F:
        return None  # not a string yet (a binding not assigned so far)
    if flags & 1:
        n = heap.GetChildMemberWithName("byte_length").GetValueAsUnsigned(0)
        addr = heap.GetChildMemberWithName("data").GetValueAsUnsigned(0)
        if n > (1 << 28):
            return None
        data = process.ReadMemory(addr, n, err) if n else b""
    else:
        sso = valobj.GetChildMemberWithName("sso")
        n = sso.GetChildMemberWithName("len").GetValueAsUnsigned(0)
        if n > 23:
            return None
        # The value's own bytes: an element gathered from the columns of a
        # layout: soa list is not in the program's memory.
        data = sso.GetChildMemberWithName("data").GetData().ReadRawData(err, 0, n) if n else b""
    if not err.Success():
        return None
    return data.decode("utf-8", errors="replace")


def iron_quote(s):
    """A string as an Iron literal: the escapes of the manual (\\n, \\t,
    \\\\, \\"), any other control character (a zero byte too) as \\u{H}."""
    out = []
    for ch in s:
        o = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif o < 0x20 or o == 0x7f:
            out.append("\\u{%x}" % o)
        else:
            out.append(ch)
    return '"%s"' % "".join(out)


def string_summary(valobj, _dict):
    s = _string(valobj.GetNonSyntheticValue())
    return NOT_ASSIGNED if s is None else iron_quote(s)


def _list_count(v):
    """A list's element count, or None when the struct holds no list yet
    (a binding read before the statement that assigns it: the debugger
    lists it with whatever its memory holds)."""
    count = v.GetChildMemberWithName("count").GetValueAsUnsigned(0)
    cap = v.GetChildMemberWithName("capacity")
    items = v.GetChildMemberWithName("items").GetValueAsUnsigned(0)
    if count > (1 << 40) or (count and not items):
        return None
    if cap.IsValid() and cap.GetValueAsUnsigned(0) < count:
        return None
    return count


def _table_count(v):
    """A map's or set's entry count, or None when it holds no table yet."""
    count = v.GetChildMemberWithName("count").GetValueAsUnsigned(0)
    cap = v.GetChildMemberWithName("cap").GetValueAsUnsigned(0)
    st = v.GetChildMemberWithName("st").GetValueAsUnsigned(0)
    if cap > (1 << 30) or count > cap or (cap and not st):
        return None
    return count


NOT_ASSIGNED = "<not assigned yet>"


def _align(t):
    """The alignment of a C type, from its layout (SBType.GetByteAlign is
    not in every lldb): the largest alignment among a struct's members, an
    array's element alignment, and a scalar's own size."""
    t = t.GetCanonicalType()
    cls = t.GetTypeClass()
    if cls == lldb.eTypeClassArray:
        return _align(t.GetArrayElementType())
    if cls in (lldb.eTypeClassStruct, lldb.eTypeClassUnion, lldb.eTypeClassClass):
        a = 1
        for i in range(t.GetNumberOfFields()):
            a = max(a, _align(t.GetFieldAtIndex(i).GetType()))
        return a
    size = t.GetByteSize()
    return max(1, min(size, 16))


def _soa_columns(elem):
    """Where a `layout: soa` list keeps each member of its element type:
    (offset in the element, size, bytes per element of capacity before the
    member's column). Columns follow decreasing alignment, declaration
    order among equals (emit_structs.c emit_object_soa_impl)."""
    members = []
    for i in range(elem.GetNumberOfFields()):
        f = elem.GetFieldAtIndex(i)
        members.append((i, f.GetOffsetInBytes(), f.GetType().GetByteSize(), _align(f.GetType())))
    cols, before = [], 0
    for i, off, size, _a in sorted(members, key=lambda m: (-m[3], m[0])):
        cols.append((off, size, before))
        before += size
    return cols


class ListProvider:
    def __init__(self, valobj, _dict):
        self.valobj = valobj

    def update(self):
        self.count = _list_count(self.valobj) or 0
        self.items = self.valobj.GetChildMemberWithName("items")
        self.elem = self.items.GetType().GetPointeeType()
        # A list of an element type used with layout: soa has a `soa` flag;
        # when it is set, items points at one block of columns.
        flag = self.valobj.GetChildMemberWithName("soa")
        self.soa = flag.IsValid() and flag.GetValueAsUnsigned(0) != 0
        if self.soa:
            self.capacity = self.valobj.GetChildMemberWithName("capacity").GetValueAsUnsigned(0)
            self.columns = _soa_columns(self.elem.GetCanonicalType())
        return False

    def num_children(self):
        return min(self.count, 10000)

    def get_child_index(self, name):
        try:
            return int(name.strip("[]"))
        except ValueError:
            return -1

    def get_child_at_index(self, i):
        base = self.items.GetValueAsUnsigned(0)
        if not self.soa:
            addr = base + i * self.elem.GetByteSize()
            return self.valobj.CreateValueFromAddress("[%d]" % i, addr, self.elem)
        # Gather element i from its columns into a value of the element type.
        process = self.valobj.GetProcess()
        err = lldb.SBError()
        buf = bytearray(self.elem.GetByteSize())
        for off, size, before in self.columns:
            if size == 0:
                continue
            chunk = process.ReadMemory(base + self.capacity * before + i * size, size, err)
            if not err.Success():
                return None
            buf[off:off + size] = chunk
        data = lldb.SBData()
        data.SetData(err, bytes(buf), process.GetByteOrder(), process.GetAddressByteSize())
        return self.valobj.CreateValueFromData("[%d]" % i, data, self.elem)


class SlotProvider:
    """Map and Set: the full slots of an open-addressing table."""

    def __init__(self, valobj, _dict):
        self.valobj = valobj

    def update(self):
        v = self.valobj
        self.is_map = v.GetChildMemberWithName("keys").IsValid()
        self.keys = v.GetChildMemberWithName("keys" if self.is_map else "items")
        self.vals = v.GetChildMemberWithName("vals")
        cap = v.GetChildMemberWithName("cap").GetValueAsUnsigned(0)
        st = v.GetChildMemberWithName("st").GetValueAsUnsigned(0)
        err = lldb.SBError()
        if _table_count(v) is None:
            cap = 0
        states = v.GetProcess().ReadMemory(st, cap, err) if cap and st else b""
        self.full = [i for i, s in enumerate(states or b"") if s == 1]
        return False

    def num_children(self):
        return len(self.full)

    def get_child_index(self, name):
        try:
            return int(name.strip("[]"))
        except ValueError:
            return -1

    def _at(self, ptr, slot, name):
        t = ptr.GetType().GetPointeeType()
        return self.valobj.CreateValueFromAddress(
            name, ptr.GetValueAsUnsigned(0) + slot * t.GetByteSize(), t)

    def get_child_at_index(self, i):
        slot = self.full[i]
        if not self.is_map:
            return self._at(self.keys, slot, "[%d]" % i)
        key = self._at(self.keys, slot, "key")
        ksum = key.GetSummary() or key.GetValue() or "?"
        return self._at(self.vals, slot, "[%s]" % ksum)


# ── Break on panic ──────────────────────────────────────────────────────────
#
# Every Iron panic (a failed assert, an index out of bounds, a missing map
# key, out of memory) prints its message and ends in the C library's
# abort(). `iron-panic-stop` puts a breakpoint there; when it is hit, the
# stop hook selects the Iron frame that panicked. A --debug build stops
# earlier for the panics of its checks, on a trap in the Iron function
# itself (iron_trap_stop).

PANIC_FUNCTIONS = ("abort", "__abort", "raise", "__pthread_kill", "pthread_kill",
                   "__pthread_kill_implementation", "gsignal")


def iron_panic_frame(thread):
    """The index of the Iron frame a panic stopped in, or -1 when the
    thread is not stopped in a panic."""
    names = [(f.GetFunctionName() or "") for f in thread.frames[:4]]
    if not any(n.replace("__GI_", "") in PANIC_FUNCTIONS for n in names):
        return -1
    for i, f in enumerate(thread.frames):
        if (f.GetLineEntry().GetFileSpec().GetFilename() or "").endswith(".iron"):
            return i
    return -1


def iron_trap_message(frame):
    """The panic message a --debug build's debug trap left, or ""."""
    v = frame.EvaluateExpression("(const char *)iron_debug_panic_message")
    s = v.GetSummary() if v and v.IsValid() and v.GetError().Success() else None
    if not s or len(s) < 2 or not s.startswith('"'):
        return ""
    return s[1:-1]


def iron_trap_stop(thread):
    """True when the thread stopped on a --debug build's debug trap (#388):
    a check that failed under a debugger runs a breakpoint instruction in
    the Iron function, before the panic."""
    if thread.GetStopReason() not in (lldb.eStopReasonException, lldb.eStopReasonSignal):
        return False
    if thread.GetStopReason() == lldb.eStopReasonSignal and \
            thread.GetStopReasonDataAtIndex(0) != 5:  # SIGTRAP
        return False
    f = thread.GetFrameAtIndex(0)
    if not (f.GetLineEntry().GetFileSpec().GetFilename() or "").endswith(".iron"):
        return False
    return bool(iron_trap_message(f))


class PanicStopHook:
    def __init__(self, target, extra_args, _dict):
        self.target = target

    def handle_stop(self, exe_ctx, stream):
        thread = exe_ctx.GetThread()
        if iron_trap_stop(thread):
            f = thread.GetFrameAtIndex(0)
            e = f.GetLineEntry()
            stream.Print("Iron panic at %s:%d: %s\n"
                         % (e.GetFileSpec().GetFilename(), e.GetLine(), iron_trap_message(f)))
            return True
        i = iron_panic_frame(thread)
        if i >= 0:
            thread.SetSelectedFrame(i)
            e = thread.GetFrameAtIndex(i).GetLineEntry()
            stream.Print("Iron panic at %s:%d (frame #%d is selected)\n"
                         % (e.GetFileSpec().GetFilename(), e.GetLine(), i))
        return True


def panic_stop_command(debugger, command, result, _dict):
    """iron-panic-stop: stop when the program panics, on the Iron line."""
    target = debugger.GetSelectedTarget()
    if not target.IsValid():
        result.SetError("iron-panic-stop: no target")
        return
    bp = target.BreakpointCreateByName("abort")
    bp.AddName("iron-panic")
    _command(debugger, "target stop-hook add -P %s.PanicStopHook" % __name__)


def float_text(v, is_f32=False):
    """A float as Iron prints it (src/runtime/iron_fmt.c): the shortest
    digits that read back to the value, no trailing .0, inf / -inf / NaN."""
    import math
    import struct
    if math.isnan(v):
        return "NaN"
    if math.isinf(v):
        return "inf" if v > 0 else "-inf"
    if v == 0:
        return "0"

    def f32(x):
        return struct.unpack("f", struct.pack("f", x))[0]
    for p in range(1, 10 if is_f32 else 18):
        sci = "%.*e" % (p - 1, v)
        if (f32(float(sci)) == f32(v)) if is_f32 else float(sci) == v:
            break
    neg = sci.startswith("-")
    mant, e = sci.lstrip("-").split("e")
    e = int(e)
    digits = mant.replace(".", "").rstrip("0") or "0"
    n = len(digits)
    out = "-" if neg else ""
    if -6 <= e < 21:
        if e >= 0:
            out += "".join(digits[i] if i < n else "0" for i in range(e + 1))
            if n > e + 1:
                out += "." + digits[e + 1:]
        else:
            out += "0." + "0" * (-e - 1) + digits
    else:
        out += digits[0] + ("." + digits[1:] if n > 1 else "")
        out += "e%s%d" % ("-" if e < 0 else "+", abs(e))
    return out


def float_summary(valobj, _dict):
    v = valobj.GetNonSyntheticValue()
    data = v.GetData()
    err = lldb.SBError()
    if v.GetByteSize() == 4:
        return float_text(data.GetFloat(err, 0), True)
    return float_text(data.GetDouble(err, 0))


def size_summary(valobj, _dict):
    n = _table_count(valobj.GetNonSyntheticValue())
    return NOT_ASSIGNED if n is None else "size=%d" % n


def list_summary(valobj, _dict):
    """A list as Iron writes it: [1, 2, 3] (the first 20 elements)."""
    n = _list_count(valobj.GetNonSyntheticValue())
    if n is None:
        return NOT_ASSIGNED
    shown = min(n, 20)
    parts = [_text(valobj.GetChildAtIndex(i)) for i in range(shown)]
    return "[%s%s]" % (", ".join(parts), ", ..." if n > shown else "")


# ── Enums, interfaces, rc / weak rc, closures ───────────────────────────────


def _short(name):
    """An Iron type's C name as Iron writes it: Iron_Point is Point, and a
    generic instance Iron_Box__Int is Box[Int] (arguments that are plain
    type names; others keep the compiler's spelling)."""
    name = _iron_name(name[5:] if name.startswith("Iron_") else name)
    parts = name.split("__")
    if len(parts) > 1 and all(p and p[0].isalpha() and p.isalnum() for p in parts):
        return "%s[%s]" % (parts[0], ", ".join(parts[1:]))
    return name


def _text(v):
    """A value's text as the formatters show it."""
    s = v.GetSummary()
    if s:
        return s
    s = v.GetValue()
    if s is not None:
        return s
    n = v.GetNumChildren()
    if n > 0:
        parts = ["%s = %s" % (c.GetName(), _text(c))
                 for c in (v.GetChildAtIndex(i) for i in range(min(n, 8)))]
        return "{%s%s}" % (", ".join(parts), ", ..." if n > 8 else "")
    return "?"


def _is_tagless(t):
    """An enum such as Tree { Empty, Node(Tree, Tree) }, which has no tag:
    struct { <X>_data_t data; <X>_Tag tags[0]; }. Its first payload of the
    enum itself is a pointer that is null in the variant without payload;
    `tags` holds nothing and names the variants."""
    return (t.GetTypeClass() == lldb.eTypeClassStruct and t.GetNumberOfFields() == 2 and
            t.GetFieldAtIndex(0).GetName() == "data" and t.GetFieldAtIndex(1).GetName() == "tags" and
            (t.GetFieldAtIndex(0).GetType().GetName() or "").endswith("_data_t"))


def _tagless_variant(v):
    """The variant's C name."""
    t = v.GetType().GetCanonicalType()
    payload = v.GetChildMemberWithName("data").GetChildAtIndex(0)
    full = payload.GetName() or "?"
    for i in range(payload.GetNumChildren()):
        ft = payload.GetChildAtIndex(i).GetType().GetCanonicalType()
        if ft.IsPointerType() and ft.GetPointeeType().GetCanonicalType() == t:
            if payload.GetChildAtIndex(i).GetValueAsUnsigned(0) != 0:
                return full
            break
    members = t.GetFieldAtIndex(1).GetType().GetArrayElementType().GetCanonicalType().GetEnumMembers()
    for i in range(members.GetSize()):
        n = members.GetTypeEnumMemberAtIndex(i).GetName() or ""
        at = n.find("_TAG_")
        if at >= 0 and n[at + 5:] != full:
            return n[at + 5:]
    return "?"


def _variant(valobj):
    """(variant name, payload or None) of an enum with payloads or an
    interface value: struct { <X>_Tag tag; <X>_data_t data; }, or an enum
    without a tag."""
    v = valobj.GetNonSyntheticValue()
    if _is_tagless(v.GetType().GetCanonicalType()):
        raw_variant = _tagless_variant(v)
    else:
        name = v.GetChildMemberWithName("tag").GetValue() or ""
        i = name.find("_TAG_")
        raw_variant = name[i + 5:] if i >= 0 else name
    payload = v.GetChildMemberWithName("data").GetChildMemberWithName(raw_variant)
    return _iron_name(raw_variant), (payload if raw_variant and payload.IsValid() else None)


def is_tagged(sbtype, _dict):
    t = sbtype.GetCanonicalType()
    if _is_tagless(t):
        return True
    if t.GetTypeClass() != lldb.eTypeClassStruct or t.GetNumberOfFields() != 2:
        return False
    tag, data = t.GetFieldAtIndex(0), t.GetFieldAtIndex(1)
    return (tag.GetName() == "tag" and data.GetName() == "data" and
            (tag.GetType().GetName() or "").endswith("_Tag"))


def tagged_summary(valobj, _dict):
    variant, payload = _variant(valobj)
    if payload is None or payload.GetNumChildren() == 0:
        return variant
    # A variant's payload struct names its fields _0, _1, ...; an
    # interface value holds the implementing object itself.
    if payload.GetChildAtIndex(0).GetName() == "_0":
        return "%s(%s)" % (variant, ", ".join(
            _text(payload.GetChildAtIndex(i)) for i in range(payload.GetNumChildren())))
    text = _text(payload)
    if text.startswith(_short(payload.GetTypeName() or "").replace("struct ", "") + " {"):
        return text
    return "%s %s" % (variant, text)


class TaggedProvider:
    """Children of an enum or interface value: the active payload's."""

    def __init__(self, valobj, _dict):
        self.valobj = valobj
        self.payload = None

    def update(self):
        self.payload = _variant(self.valobj)[1]
        return False

    def num_children(self):
        return self.payload.GetNumChildren() if self.payload is not None else 0

    def get_child_index(self, name):
        return self.payload.GetIndexOfChildWithName(name) if self.payload is not None else -1

    def get_child_at_index(self, i):
        return self.payload.GetChildAtIndex(i)


def _rc_counts(v):
    """(strong, weak) counts of the rc block that pointer `v` points at,
    or None when it does not point at one (a plain pointer)."""
    addr = v.GetValueAsUnsigned(0)
    pointee = v.GetType().GetPointeeType()
    target = v.GetTarget()
    rch = target.FindFirstType("Iron_RcHeader")
    ahd = target.FindFirstType("IronAllocHdr")
    if not addr or not rch.IsValid() or not ahd.IsValid():
        return None
    # [Iron_RcHeader: strong, drop_fn, weak][IronAllocHdr: gen, size, ...][payload]
    base = addr - rch.GetByteSize() - ahd.GetByteSize()
    if base < 4096 or addr >= (1 << 63):
        return None
    err = lldb.SBError()
    proc = v.GetProcess()
    strong = proc.ReadUnsignedFromMemory(base, 8, err)
    weak = proc.ReadUnsignedFromMemory(base + 16, 8, err) if err.Success() else 0
    size = proc.ReadUnsignedFromMemory(base + rch.GetByteSize() + 8, 8, err) if err.Success() else 0
    if (not err.Success() or size != pointee.GetByteSize() or
            strong > (1 << 40) or weak == 0 or weak > (1 << 40)):
        return None
    return strong, weak


def is_rc_pointer(sbtype, _dict):
    if not sbtype.IsPointerType():
        return False
    p = sbtype.GetPointeeType().GetCanonicalType()
    name = (p.GetName() or "").replace("struct ", "")
    return (p.GetTypeClass() == lldb.eTypeClassStruct and name.startswith("Iron_") and
            name not in RUNTIME_TYPES and name != "Iron_Handle" and
            not (sbtype.GetPointeeType().GetName() or "").startswith("Iron_Mutex__") and
            not name.startswith(("Iron_List_", "Iron_Map_", "Iron_Set_", "Iron_Optional_")))


def _windows_binding_type(value):
    """Recover a source binding's payload when CodeView erased its typedef."""
    frame = value.GetFrame()
    name = frame.GetFunctionName() or ""
    record = value.GetTarget().FindFirstType("iron_dbg_bindings_" + name)
    for index in range(record.GetNumberOfFields()):
        field = record.GetFieldAtIndex(index)
        if field.GetName() == value.GetName():
            return field.GetType().GetPointeeType()
    return lldb.SBType()


def is_mutex_pointer(sbtype, _dict):
    if not sbtype.IsPointerType():
        return False
    pointee = sbtype.GetPointeeType().GetName() or ""
    return pointee.startswith("Iron_Mutex__") or (_os.name == "nt" and pointee == "Iron_Mutex")


def _mutex_value(valobj):
    """(the value a Mutex[T] holds, the holder's thread id) of a --debug
    build's Iron_Mutex__T pointer."""
    v = valobj.GetNonSyntheticValue()
    addr = v.GetValueAsUnsigned(0)
    if not addr:
        return None, 0
    m = v.Dereference()
    name = v.GetType().GetPointeeType().GetName() or ""
    t = (v.GetTarget().FindFirstType(name[len("Iron_Mutex__"):])
         if name.startswith("Iron_Mutex__") else _windows_binding_type(v))
    holder = m.GetChildMemberWithName("holder").GetValueAsUnsigned(0)
    p = m.GetChildMemberWithName("value").GetValueAsUnsigned(0)
    if not t.IsValid() or not p:
        return None, holder
    return valobj.CreateValueFromAddress("value", p, t), holder


def mutex_summary(valobj, _dict):
    if not valobj.GetNonSyntheticValue().GetValueAsUnsigned(0):
        return "null"
    value, holder = _mutex_value(valobj)
    text = "Mutex(%s)" % (_text(value) if value is not None else "?")
    return text + (" locked by thread %d (0x%x)" % (holder, holder) if holder else " unlocked")


class MutexProvider:
    def __init__(self, valobj, _dict):
        self.valobj = valobj
        self.value = None

    def update(self):
        self.value = _mutex_value(self.valobj)[0]
        return False

    def num_children(self):
        return 1 if self.value is not None else 0

    def get_child_index(self, name):
        return 0 if name == "value" else -1

    def get_child_at_index(self, i):
        return self.value if i == 0 else None


_rc_depth = [0]


def rc_summary(valobj, _dict):
    """An rc or weak rc value: the object and its counts. Plain pointers
    (a `self` receiver, an unchecked pointer) get no summary."""
    v = valobj.GetNonSyntheticValue()
    if not v.GetValueAsUnsigned(0):
        return "null"
    counts = _rc_counts(v)
    if counts is None:
        # A plain pointer (a method's self, a value kept by reference):
        # what it points at.
        obj = v.Dereference()
        return _text(obj) if obj.IsValid() else ""
    strong, weak = counts
    if strong == 0:
        return "dropped (a weak handle whose object was freed)"
    obj = v.Dereference()
    items = obj.GetChildMemberWithName("items")
    if _rc_depth[0] > 2:
        body = "{...}"
    else:
        _rc_depth[0] += 1
        try:
            # rc [T] holds the list in `items`.
            if obj.GetNumChildren() == 1 and items.IsValid():
                body = _text(items)
            else:
                # The object summary already starts with the type's name.
                name, text = _short(obj.GetTypeName() or ""), _text(obj)
                body = text if text.startswith(name + " ") else "%s %s" % (name, text)
        finally:
            _rc_depth[0] -= 1
    # weak counts one extra reference shared by the strong ones.
    return "shared %s (strong=%d, weak=%d)" % (body, strong, weak - 1)


def _closure_function(v):
    fn = v.GetChildMemberWithName("fn").GetValueAsUnsigned(0)
    return v.GetTarget().ResolveLoadAddress(fn).GetFunction() if fn else None


def closure_summary(valobj, _dict):
    v = valobj.GetNonSyntheticValue()
    f = _closure_function(v)
    if f is None:
        return "null"
    if not f.IsValid():
        return "func at 0x%x" % v.GetChildMemberWithName("fn").GetValueAsUnsigned(0)
    where = ""
    # The body's first instruction on an Iron line gives its location.
    insts = f.GetInstructions(v.GetTarget())
    for i in range(min(insts.GetSize(), 64)):
        e = insts.GetInstructionAtIndex(i).GetAddress().GetLineEntry()
        name = e.GetFileSpec().GetFilename() or ""
        if name.endswith(".iron"):
            where = " at %s:%d" % (name, e.GetLine())
            break
    return "func %s%s" % (f.GetName(), where)


class ClosureProvider:
    """Children of a closure: the bindings it captured (its env)."""

    def __init__(self, valobj, _dict):
        self.valobj = valobj
        self.env = None

    def update(self):
        self.env = None
        v = self.valobj.GetNonSyntheticValue()
        f = _closure_function(v)
        env = v.GetChildMemberWithName("env").GetValueAsUnsigned(0)
        if f is not None and f.IsValid() and env:
            t = v.GetTarget().FindFirstType("%s_env_t" % f.GetName())
            if t.IsValid():
                self.env = v.CreateValueFromAddress("env", env, t)
        return False

    def num_children(self):
        return self.env.GetNumChildren() if self.env is not None else 0

    def get_child_index(self, name):
        return self.env.GetIndexOfChildWithName(name) if self.env is not None else -1

    def get_child_at_index(self, i):
        c = self.env.GetChildAtIndex(i)
        t = c.GetType()
        # A captured var: a pointer to its cell (<env>_cell_<name>), shown
        # as the value it holds.
        if t.IsPointerType() and ("_cell_" in (t.GetPointeeType().GetName() or "") or
                (_os.name == "nt" and self.env.GetTarget().FindFirstType(
                    "iron_dbg_cell_%s_%s" % (self.env.GetTypeName(), c.GetName())).IsValid())):
            addr = c.GetValueAsUnsigned(0)
            if addr:
                return self.valobj.CreateValueFromAddress(_iron_name(c.GetName()), addr,
                                                          t.GetPointeeType())
        return _renamed_child(self.env, c, _iron_name(c.GetName()))


# ── Checked pointers and heap values (*T, heap T) ──────────────────────────
#
# A --debug build declares them with a typedef of Iron_FatPtr named after
# the pointee, Iron_FatPtr__Iron_Worker: shown as the value pointed at.


def is_fatptr(sbtype, _dict):
    name = sbtype.GetName() or ""
    return name.startswith("Iron_FatPtr__") or (_os.name == "nt" and name == "Iron_FatPtr")


def _fatptr_target(valobj):
    """(pointee SBValue or None, state): state is "null", "freed" or ""."""
    v = valobj.GetNonSyntheticValue()
    name = v.GetTypeName() or ""
    addr = v.GetChildMemberWithName("addr").GetValueAsUnsigned(0)
    gen = v.GetChildMemberWithName("gen").GetValueAsUnsigned(0)
    if not addr:
        return None, "null"
    t = (v.GetTarget().FindFirstType(name[len("Iron_FatPtr__"):])
         if name.startswith("Iron_FatPtr__") else _windows_binding_type(v))
    if not t.IsValid():
        return None, ""
    hdr = v.GetTarget().FindFirstType("IronAllocHdr")
    if hdr.IsValid():
        err = lldb.SBError()
        proc = v.GetProcess()
        base = addr - hdr.GetByteSize()
        hgen = proc.ReadUnsignedFromMemory(base, 8, err)
        size = proc.ReadUnsignedFromMemory(base + 8, 8, err) if err.Success() else 0
        # A heap block of this type whose generation moved on was freed (a
        # pointer to a stack value has no such header).
        if err.Success() and size == t.GetByteSize() and hgen != gen:
            return None, "freed"
    return valobj.CreateValueFromAddress("*", addr, t), ""


def fatptr_summary(valobj, _dict):
    obj, state = _fatptr_target(valobj)
    if state == "null":
        return "null"
    if state == "freed":
        return "freed (a stale pointer)"
    if obj is None:
        return None
    return _text(obj)


class FatPtrProvider:
    def __init__(self, valobj, _dict):
        self.valobj = valobj
        self.obj = None

    def update(self):
        self.obj = _fatptr_target(self.valobj)[0]
        return False

    def num_children(self):
        return self.obj.GetNumChildren() if self.obj is not None else 0

    def get_child_index(self, name):
        return self.obj.GetIndexOfChildWithName(name) if self.obj is not None else -1

    def get_child_at_index(self, i):
        return self.obj.GetChildAtIndex(i) if self.obj is not None else None


def _register_values(debugger):
    m = __name__
    ci = debugger.GetCommandInterpreter()

    def run(cmd):
        res = lldb.SBCommandReturnObject()
        ci.HandleCommand(cmd, res)
        return res.Succeeded()

    run('type summary add -e -F %s.closure_summary "Iron_Closure"' % m)
    run('type synthetic add -l %s.ClosureProvider "Iron_Closure"' % m)
    # Enums, interface values and rc pointers are recognized by their
    # shape rather than their name (LLDB 16 and later).
    for kind, fn, rec in (("summary", "-F %s.tagged_summary", "is_tagged"),
                          ("synthetic", "-l %s.TaggedProvider", "is_tagged"),
                          ("summary", "-F %s.rc_summary", "is_rc_pointer"),
                          ("summary", "-F %s.object_summary", "is_object"),
                          ("summary", "-v -F %s.enum_summary", "is_plain_enum"),
                          ("summary", "-F %s.fatptr_summary", "is_fatptr"),
                          ("summary", "-F %s.mutex_summary", "is_mutex_pointer"),
                          ("synthetic", "-l %s.MutexProvider", "is_mutex_pointer"),
                          ("synthetic", "-l %s.FatPtrProvider", "is_fatptr")):
        run('type %s add %s --recognizer-function %s.%s' % (kind, fn % m, m, rec))


def is_plain_enum(sbtype, _dict):
    t = sbtype.GetCanonicalType()
    name = (sbtype.GetName() or "").replace("enum ", "")
    return (t.GetTypeClass() == lldb.eTypeClassEnumeration and name.startswith("Iron_") and
            not name.endswith("_Tag"))


def enum_summary(valobj, _dict):
    """An enum without payloads: Green rather than Iron_Color_Green."""
    v = valobj.GetNonSyntheticValue()
    text = v.GetValue() or ""
    prefix = (v.GetTypeName() or "").replace("enum ", "") + "_"
    return text[len(prefix):] if text.startswith(prefix) else text


RUNTIME_TYPES = ("Iron_String", "Iron_RcHeader", "Iron_Closure", "Iron_Arena_RT",
                 "Iron_FatPtr", "Iron_Mutex", "Iron_Channel")


def is_object(sbtype, _dict):
    """An Iron object: a struct named Iron_<Type> that is not a runtime
    type, a collection, an optional or an enum."""
    t = sbtype.GetCanonicalType()
    name = (t.GetName() or "").replace("struct ", "")
    if t.GetTypeClass() != lldb.eTypeClassStruct or not name.startswith("Iron_"):
        return False
    if name in RUNTIME_TYPES or name.startswith(("Iron_List_", "Iron_Map_", "Iron_Set_",
                                                 "Iron_Optional_", "Iron_SplitList_")):
        return False
    return not is_tagged(sbtype, _dict) and t.GetNumberOfFields() > 0


# Objects that hold only a native handle, and the runtime call that
# describes what the handle holds.
HANDLE_TEXT = {"MysqlResult": "iron_mysql_debug_text(%d, 0)",
               "MysqlConn": "iron_mysql_debug_text(%d, 1)",
               "MysqlPool": "iron_mysql_debug_text(%d, 2)",
               "HttpClient": "iron_http_debug_text(%d)"}


def _json_text(v, budget):
    """A Json value as JSON text (at most about budget[0] characters)."""
    if budget[0] <= 0:
        return "..."
    variant, payload = _variant(v.GetNonSyntheticValue().GetChildMemberWithName("node"))
    inner = payload.GetChildMemberWithName("_0") if payload is not None else None
    if variant == "Null" or inner is None:
        out = "null"
    elif variant in ("Bool", "Int", "Float", "Str"):
        out = _text(inner)
    elif variant == "Arr":
        items = inner.Dereference().GetChildMemberWithName("items")
        n = _list_count(items.GetNonSyntheticValue()) or 0
        parts = []
        for i in range(min(n, 50)):
            if budget[0] <= 0:
                parts.append("...")
                break
            parts.append(_json_text(items.GetChildAtIndex(i), budget))
        out = "[%s]" % ", ".join(parts)
    elif variant == "Obj":
        obj = inner.Dereference()
        keys, vals = obj.GetChildMemberWithName("keys"), obj.GetChildMemberWithName("values")
        n = _list_count(keys.GetNonSyntheticValue()) or 0
        parts = []
        for i in range(min(n, 50)):
            if budget[0] <= 0:
                parts.append("...")
                break
            parts.append("%s: %s" % (_text(keys.GetChildAtIndex(i)),
                                     _json_text(vals.GetChildAtIndex(i), budget)))
        out = "{%s}" % ", ".join(parts)
    else:
        out = variant
    budget[0] -= len(out)
    return out


def _json_buffer_text(v):
    """What a JsonWriter wrote so far: its native buffer (iron_json.c)."""
    handle = v.GetChildMemberWithName("handle").GetValueAsUnsigned(0)
    t = v.GetTarget().FindFirstType("JsonWriter")
    if not handle or not t.IsValid():
        return None
    w = v.CreateValueFromAddress("w", handle, t)
    output = w.GetChildMemberWithName("output")
    if output.IsValid():
        data_field = output.GetChildMemberWithName("data")
        size_field = output.GetChildMemberWithName("length")
    else:
        data_field = w.GetChildMemberWithName("d")
        size_field = w.GetChildMemberWithName("n")
    if not data_field.IsValid() or not size_field.IsValid():
        return None
    data = data_field.GetValueAsUnsigned(0)
    n = size_field.GetValueAsUnsigned(0)
    if (n and not data) or n > (1 << 30):
        return None
    err = lldb.SBError()
    raw = v.GetProcess().ReadMemory(data, min(n, 300), err) if data and n else b""
    if not err.Success():
        return None
    return iron_quote(raw.decode("utf-8", "replace")) + (" ..." if n > 300 else "")


def _handle_text(v, call):
    handle = v.GetChildMemberWithName("handle").GetValueAsSigned(0)
    r = v.GetTarget().EvaluateExpression("(const char *)" + call % handle)
    s = r.GetSummary() if r and r.IsValid() and r.GetError().Success() else None
    return s[1:-1] if s and len(s) >= 2 and s.startswith('"') else None


def object_summary(valobj, _dict):
    """An object: Point {x = 3, y = 4}, as rc values show it. A Json value
    shows as its JSON text, a MySQL result, connection or pool and an
    HttpClient as what its handle holds (rows and columns, the server, the
    pool's counts, the origin and its connections)."""
    v = valobj.GetNonSyntheticValue()
    name = _short((v.GetType().GetCanonicalType().GetName() or "").replace("struct ", ""))
    if name == "Json":
        return "Json " + _json_text(v, [400])
    if name.startswith("MutexGuard") and v.GetChildMemberWithName("valptr").IsValid():
        p = v.GetChildMemberWithName("valptr")
        return "MutexGuard(%s)" % (_text(p.Dereference()) if p.GetValueAsUnsigned(0) else "null")
    if name in HANDLE_TEXT:
        text = _handle_text(v, HANDLE_TEXT[name])
        if text is not None:
            return "%s %s" % (name, text)
    if name in ("JsonBuffer", "JsonWriter"):
        buf = v if name == "JsonBuffer" else \
            v.GetChildMemberWithName("buf").GetNonSyntheticValue().Dereference()
        text = _json_buffer_text(buf)
        if text is not None:
            return "%s %s" % (name, text)
    n = v.GetNumChildren()
    parts = ["%s = %s" % (_iron_name(c.GetName()), _text(c))
             for c in (v.GetChildAtIndex(i) for i in range(min(n, 8)))]
    return "%s {%s%s}" % (name, ", ".join(parts), ", ..." if n > 8 else "")


def _renamed_child(parent, child, name):
    """Copy an SBValue with a display name while retaining its value."""
    if not child.IsValid() or name == child.GetName():
        return child
    addr = child.GetLoadAddress()
    if addr != lldb.LLDB_INVALID_ADDRESS:
        return parent.CreateValueFromAddress(name, addr, child.GetType())
    return parent.CreateValueFromData(name, child.GetData(), child.GetType())


class ObjectProvider:
    """Object children with C-only spellings decoded to Iron names."""

    def __init__(self, valobj, _dict):
        self.valobj = valobj

    def update(self):
        self.value = self.valobj.GetNonSyntheticValue()
        return False

    def num_children(self):
        return self.value.GetNumChildren()

    def get_child_index(self, name):
        for i in range(self.num_children()):
            if _iron_name(self.value.GetChildAtIndex(i).GetName()) == name:
                return i
        return -1

    def get_child_at_index(self, i):
        child = self.value.GetChildAtIndex(i)
        return _renamed_child(self.value, child, _iron_name(child.GetName()))


def optional_summary(valobj, _dict):
    v = valobj.GetNonSyntheticValue()
    if not v.GetChildMemberWithName("has_value").GetValueAsUnsigned(0):
        return "null"
    inner = v.GetChildMemberWithName("value")
    return inner.GetSummary() or inner.GetValue() or "?"


def iron_variables(frame):
    """The frame's parameters and locals as Iron sees them: (name, SBValue).

    In a --debug build a C local named after an Iron binding is that
    binding; a name starting with `_` is the compiler's (a temporary, a
    synthetic parameter), except `_ref_<name>`, a pointer to the Iron
    binding <name> (a var a closure captures, or a capture inside the
    closure), shown as the value it points at.
    """
    out = []
    for v in frame.GetVariables(True, True, False, True):
        name = v.GetName() or ""
        if name.startswith("_ref_") and len(name) > 5:
            t = v.GetType().GetPointeeType()
            addr = v.GetValueAsUnsigned(0)
            if addr and t.IsValid():
                out.append((name[5:], v.CreateValueFromAddress(name[5:], addr, t)))
        elif name and not name.startswith("_"):
            out.append((_iron_name(name), v))
    return out


def locals_command(debugger, command, result, _dict):
    """locals: the Iron parameters and locals of the selected frame,
    without the compiler's temporaries (`frame variable` shows them all)."""
    frame = debugger.GetSelectedTarget().GetProcess().GetSelectedThread().GetSelectedFrame()
    if not frame.IsValid():
        result.SetError("no frame selected")
        return
    for name, v in iron_variables(frame):
        result.AppendMessage("%s = %s" % (name, _text(v)))


def _command(debugger, cmd):
    """Run an LLDB command through the interpreter with a result object.
    SBDebugger.HandleCommand writes to the debugger's output stream, and
    in lldb-dap on Windows that ends the adapter (#388)."""
    res = lldb.SBCommandReturnObject()
    debugger.GetCommandInterpreter().HandleCommand(cmd, res)
    return res.Succeeded()


def view_summary(valobj, _dict):
    value = valobj.GetNonSyntheticValue()
    length = value.GetChildMemberWithName("len").GetValueAsSigned(-1)
    if length < 0:
        return None
    if value.GetTypeName() != "Iron_View_uint8_t":
        return "View(len %d)" % length
    ptr = value.GetChildMemberWithName("ptr").GetValueAsUnsigned()
    err = lldb.SBError()
    prefix = value.GetProcess().ReadMemory(ptr, min(length, 32), err) if length else b""
    return None if err.Fail() else _simd.bytes_summary(length, prefix)


def simd_summary(valobj, _dict):
    import struct
    value = valobj.GetNonSyntheticValue()
    shape = _simd.simd_type(value.GetTypeName())
    if not shape:
        return None
    prefix, bits, count = shape
    formats = {"U": "BHIQ", "I": "bhiq", "M": "bhiq"}
    fmt = ("f" if bits == 32 else "d") if prefix == "F" else formats[prefix][(8, 16, 32, 64).index(bits)]
    data = value.GetData()
    err = lldb.SBError()
    raw = data.ReadRawData(err, 0, count * bits // 8)
    if err.Fail():
        return None
    endian = ">" if data.GetByteOrder() == lldb.eByteOrderBig else "<"
    return _simd.simd_summary(shape, struct.unpack(endian + str(count) + fmt, raw))


def __lldb_init_module(debugger, _dict):
    _command(debugger, "command script add -o -f %s.panic_stop_command iron-panic-stop"
             % __name__)
    m = __name__

    def run(cmd):
        return _command(debugger, cmd)

    run('command script add -o -f %s.locals_command locals' % m)
    run('type summary add -F %s.string_summary "Iron_String"' % m)
    run('type summary add -e -x "^Iron_View_" -F %s.view_summary' % m)
    run('type summary add -x "^Iron_(Simd|Mask)_" -F %s.simd_summary' % m)
    run('type synthetic add -x "^Iron_List_" -l %s.ListProvider' % m)
    run('type summary add -e -x "^Iron_List_" -F %s.list_summary' % m)
    run('type synthetic add -x "^Iron_(Map|Set)_" -l %s.SlotProvider' % m)
    run('type summary add -e -x "^Iron_(Map|Set)_" -F %s.size_summary' % m)
    run('type summary add -x "^Iron_Optional_" -F %s.optional_summary' % m)
    # Int8 and UInt8 are numbers, not characters; floats print as Iron's
    # text (0.1, not 0.10000000000000001).
    # CodeView can preserve only the canonical C type of an element.
    run('type format add -p -r -f decimal int8_t "signed char"')
    run('type format add -p -r -f unsigned uint8_t "unsigned char"')
    run('type summary add -p -r -v -F %s.float_summary double float' % m)
    _register_values(debugger)
