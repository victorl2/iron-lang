#!/usr/bin/env python3
"""Generated variants of the conventional corpus (#1782).

One ordinary use of the language (a list, a map, an optional, a field, a
generic container, an enum payload, closures, a channel, a mutex, a tuple, a
shared list, a `var` parameter, a list of records) is written once and
instantiated for every kind of value a program stores: numbers, strings,
objects, enums, optionals, lists, shared handles, interface values and
functions. What each program prints is worked out here, not taken from a run.

A value that is never copied implicitly (a list, an interface value, section
6.8 of the manual) is written with its `.copy()` where a new owner is made,
as the manual asks; `own()` below is that spelling.

Usage: generate.py CORPUS_DIR          writes accept/generated and reject/generated
       generate.py --check CORPUS_DIR  fails when they differ from what would be written
"""
import os
import sys


class Kind:
    def __init__(self, key, typ, decls, vals, shown, show_body, copy=False, nullable=False,
                 sendable=True, capturable=True):
        self.key = key
        self.typ = typ
        self.decls = decls
        self.vals = vals
        self.shown = shown
        self.show_body = show_body
        self.copy = copy            # a new owner is written `.copy()`
        self.nullable = nullable    # already a `T?`: no `T??`
        self.sendable = sendable    # may cross to another task (7.5, 6.9.8)
        self.capturable = capturable  # a stored closure may capture a `val` of it (3.7)

    def own(self, expr):
        return expr + ".copy()" if self.copy else expr

    def prelude(self):
        return self.decls + "func show(x: %s) -> String {\n%s}\n" % (self.typ, self.show_body)


KINDS = [
    Kind("int", "Int", "", ["3", "14", "15"], ["3", "14", "15"], '    return "{x}"\n'),
    Kind("float", "Float", "", ["1.5", "2.25", "4.0"], ["1.5", "2.25", "4"], '    return "{x}"\n'),
    Kind("bool", "Bool", "", ["true", "false", "true"], ["yes", "no", "yes"],
         '    if x {\n        return "yes"\n    }\n    return "no"\n'),
    Kind("string", "String", "", ['"ann"', '"bob"', '"cy"'], ["<ann>", "<bob>", "<cy>"],
         '    return "<" + x + ">"\n'),
    Kind("point", "Point",
         "object Point {\n    val x: Int\n    val y: Int\n}\n\n",
         ["Point(1, 2)", "Point(3, 4)", "Point(5, 6)"], ["1:2", "3:4", "5:6"],
         '    return "{x.x}:{x.y}"\n'),
    Kind("account", "Account",
         "object Account {\n    val owner: String\n    var balance: Int\n\n"
         "    init(owner: String, balance: Int) {\n        self.owner = owner\n        self.balance = balance\n    }\n\n"
         "    readonly func label() -> String {\n        return \"{self.owner}={self.balance}\"\n    }\n}\n\n",
         ['Account("ann", 10)', 'Account("bob", 20)', 'Account("cy", 30)'], ["ann=10", "bob=20", "cy=30"],
         "    return x.label()\n"),
    Kind("side", "Side",
         "enum Side {\n    Buy,\n    Sell,\n    Hold,\n}\n\n",
         ["Side.Buy", "Side.Sell", "Side.Hold"], ["buy", "sell", "hold"],
         '    return match x {\n        Side.Buy -> "buy"\n        Side.Sell -> "sell"\n'
         '        Side.Hold -> "hold"\n    }\n'),
    Kind("figure", "Figure",
         "enum Figure {\n    Circle(Int),\n    Rect(Int, Int),\n    Named(String),\n}\n\n",
         ["Figure.Circle(2)", "Figure.Rect(2, 3)", 'Figure.Named("dot")'], ["circle 2", "rect 2x3", "named dot"],
         '    return match x {\n        Figure.Circle(r) -> "circle {r}"\n        Figure.Rect(w, h) -> "rect {w}x{h}"\n'
         '        Figure.Named(n) -> "named {n}"\n    }\n'),
    Kind("optint", "Int?", "", ["7", "null", "9"], ["7", "none", "9"],
         '    if x != null {\n        return "{x}"\n    }\n    return "none"\n', nullable=True),
    Kind("intlist", "[Int]", "", ["[1, 2]", "[3]", "[4, 5, 6]"], ["2/3", "1/3", "3/15"],
         '    return "{len(x)}/{x.sum()}"\n', copy=True, capturable=False),
    Kind("basket", "Basket",
         "object Basket {\n    val name: String\n    var items: [String]\n\n"
         "    init(name: String) {\n        self.name = name\n        self.items = []\n        self.items.push(name + \"-1\")\n    }\n}\n\n",
         ['Basket("a")', 'Basket("b")', 'Basket("c")'], ["a[a-1]", "b[b-1]", "c[c-1]"],
         '    return "{x.name}[{x.items[0]}]"\n', copy=True, capturable=False),
    Kind("shared", "shared Wallet",
         "object Wallet {\n    var cash: Int\n\n    init(cash: Int) {\n        self.cash = cash\n    }\n}\n\n",
         ["shared Wallet(5)", "shared Wallet(6)", "shared Wallet(7)"], ["$5", "$6", "$7"],
         '    return "${x.cash}"\n', sendable=False),
    Kind("shape", "Shape",
         "interface Shape {\n    readonly func area() -> Int\n}\n\n"
         "object Circle impl Shape {\n    val r: Int\n\n    readonly func area() -> Int {\n        return 3 * self.r * self.r\n    }\n}\n\n"
         "object Square impl Shape {\n    val side: Int\n\n    readonly func area() -> Int {\n        return self.side * self.side\n    }\n}\n\n",
         ["Circle(2)", "Square(3)", "Circle(1)"], ["area 12", "area 9", "area 3"],
         '    return "area {x.area()}"\n', copy=True, sendable=False, capturable=False),
    Kind("func", "func(Int) -> Int", "",
         ["func(n: Int) -> Int { return n + 1 }", "func(n: Int) -> Int { return n * 2 }",
          "func(n: Int) -> Int { return n - 3 }"], ["f=11", "f=20", "f=7"],
         '    return "f={x(10)}"\n', sendable=False),
]


def t_list_basic(k):
    v, s = k.vals, k.shown
    body = """func main() {
    var xs: [T] = [V0, V1]
    xs.push(V2)
    for x in xs {
        println(show(x))
    }
    println("{len(xs)} {show(xs[1])}")
    xs[0] = V2
    println(show(xs[0]))
    val last = xs.pop()
    println("{show(last)} {len(xs)}")
    xs.insert(0, V1)
    val gone = xs.remove(1)
    println("{show(gone)} {show(xs[0])} {xs.len()}")
    xs.reverse()
    println(show(xs[0]))
    xs.clear()
    println("{xs.len()}")
}
"""
    out = [s[0], s[1], s[2], "3 " + s[1], s[2], s[2] + " 2", "%s %s 2" % (s[2], s[1]), s[1], "0"]
    return body, out


def t_list_funcs(k):
    s = k.shown
    body = """func count(xs: [T]) -> Int {
    var n = 0
    for x in xs {
        n += 1
    }
    return n
}

func add_two(var xs: [T]) {
    xs.push(V0)
    xs.push(V1)
}

func last_of(xs: [T]) -> T {
    return OWN(xs[len(xs) - 1])
}

func build() -> [T] {
    var out: [T] = []
    out.push(V2)
    add_two(out)
    return out
}

func describe(xs: [T]) -> String {
    var text = ""
    for x in xs {
        text = text + show(x) + ";"
    }
    return text
}

func main() {
    var xs = build()
    println(describe(xs))
    println("{count(xs)} {show(last_of(xs))}")
    val ys = xs.copy()
    xs.push(V2)
    println("{len(xs)} {len(ys)} {describe(ys)}")
    val zs = xs.take()
    println("{len(xs)} {len(zs)}")
}
"""
    d = "%s;%s;%s;" % (s[2], s[0], s[1])
    return body, [d, "3 " + s[1], "4 3 " + d, "0 4"]


def t_map_values(k):
    s = k.shown
    body = """func main() {
    var m = Map[String, T]()
    m.put("a", V0)
    m.put("b", V1)
    println("{m.len()} {m.has("a")} {m.has("z")}")
    println(show(m.get("a")))
    m.put("a", V2)
    println(show(m.get("a")))
    var keys = m.keys()
    keys.sort()
    for key in keys {
        println("{key}={show(m.get(key))}")
    }
    var n = 0
    for (name, value) in m {
        n += 1
        if name == "b" {
            println(show(value))
        }
    }
    println("{n}")
    println("{m.remove("a")} {m.remove("a")} {m.len()}")
}
"""
    return body, ["2 true false", s[0], s[2], "a=" + s[2], "b=" + s[1], s[1], "2", "true false 1"]


def t_optional(k):
    # No `T??`; and an optional function type cannot be written (#1643).
    if k.nullable or k.key == "func":
        return None
    s = k.shown
    body = """func pick(xs: [T], i: Int) -> T? {
    if i < 0 or i >= len(xs) {
        return null
    }
    return OWN(xs[i])
}

func show_opt(x: T?) -> String {
    if x == null {
        return "none"
    }
    return show(x)
}

object Slot {
    var item: T?

    init() {
        self.item = null
    }

    func fill(v: T) {
        self.item = OWN(v)
    }

    readonly func label() -> String {
        if self.item != null {
            return show(self.item)
        }
        return "empty"
    }
}

func main() {
    val xs: [T] = [V0, V1, V2]
    println(show_opt(pick(xs, 1)))
    println(show_opt(pick(xs, 9)))
    val got = pick(xs, 2)
    if got != null {
        println(show(got))
    } else {
        println("?")
    }
    var cur: T? = null
    println(show_opt(cur))
    cur = V0
    println(show_opt(cur))
    var slot = Slot()
    println(slot.label())
    slot.fill(V1)
    println(slot.label())
}
"""
    return body, [s[1], "none", s[2], "none", s[0], "empty", s[1]]


def t_field(k):
    s = k.shown
    body = """object Holder {
    var item: T
    var items: [T]
    var count: Int

    init(first: T) {
        self.item = OWN(first)
        self.items = []
        self.count = 0
    }

    func add(v: T) {
        self.items.push(OWN(v))
        self.count += 1
    }

    func replace(v: T) {
        self.item = OWN(v)
    }

    readonly func describe() -> String {
        var text = show(self.item) + "|"
        for x in self.items {
            text = text + show(x) + ","
        }
        return text
    }

    func newest() -> T {
        return OWN(self.items[len(self.items) - 1])
    }
}

func main() {
    var h = Holder(V0)
    h.add(V1)
    h.add(V2)
    println(h.describe())
    h.replace(V2)
    println("{h.describe()} {h.count}")
    println(show(h.newest()))
    println(show(h.item))
    println(show(h.items[0]))
}
"""
    return body, ["%s|%s,%s," % (s[0], s[1], s[2]), "%s|%s,%s, 2" % (s[2], s[1], s[2]), s[2], s[2], s[1]]


def t_generic(k):
    # A generic body cannot store a parameter of a type that is never copied
    # implicitly, and cannot write `.copy()` for the types that are (#1846).
    if k.copy:
        return None
    s = k.shown
    body = """object Stack[E] {
    var items: [E]

    init() {
        self.items = []
    }

    func push(v: E) {
        self.items.push(v)
    }

    func pop() -> E {
        return self.items.pop()
    }

    readonly func size() -> Int {
        return len(self.items)
    }

    readonly func is_empty() -> Bool {
        return len(self.items) == 0
    }
}

func drain[E](var st: Stack[E]) -> Int {
    var n = 0
    while not st.is_empty() {
        st.pop()
        n += 1
    }
    return n
}

func main() {
    var st = Stack[T]()
    st.push(V0)
    st.push(V1)
    st.push(V2)
    println("{st.size()}")
    val top = st.pop()
    println(show(top))
    println("{st.size()} {st.is_empty()}")
    println("{drain(st)} {st.is_empty()}")
}
"""
    return body, ["3", s[2], "2 false", "2 true"]


def t_enum_payload(k):
    s = k.shown
    body = """enum Maybe {
    Just(T),
    Nothing,
}

enum Outcome[V, E] {
    Ok(V),
    Err(E),
}

func find(xs: [T], i: Int) -> Maybe {
    if i < len(xs) {
        return Maybe.Just(OWN(xs[i]))
    }
    return Maybe.Nothing
}

func fetch(ok: Bool) -> Outcome[T, String] {
    if ok {
        return Outcome.Ok(V0)
    }
    return Outcome.Err("missing")
}

func render(m: Maybe) -> String {
    return match m {
        Maybe.Just(v) -> show(v)
        Maybe.Nothing -> "nothing"
    }
}

func report(o: Outcome[T, String]) -> String {
    return match o {
        Outcome.Ok(v) -> "ok " + show(v)
        Outcome.Err(e) -> "error " + e
    }
}

func main() {
    val xs: [T] = [V0, V1]
    println(render(find(xs, 1)))
    println(render(find(xs, 5)))
    println(report(fetch(true)))
    println(report(fetch(false)))
    var all: [Maybe] = [Maybe.Just(V2), Maybe.Nothing]
    all.push(find(xs, 0))
    for m in all {
        println(render(m))
    }
}
"""
    return body, [s[1], "nothing", "ok " + s[0], "error missing", s[2], "nothing", s[0]]


def t_closures(k):
    s = k.shown
    keep = """    val held: T = V2
    val keep = func() -> String { return show(held) }
    println(keep())
""" if k.capturable else ""
    body = """func apply(f: func(T) -> String, x: T) -> String {
    return f(x)
}

func make_labeler(prefix: String) -> func(T) -> String {
    return func(x: T) -> String { return prefix + show(x) }
}

func main() {
    val xs: [T] = [V0, V1, V2]
    val labels = xs.map(func(x: T) -> String { return show(x) })
    println("{labels[0]} {labels[2]} {len(labels)}")
    var n = 0
    xs.forEach(func(x: T) { n += 1 })
    println("{n}")
    val kept = xs.filter(func(x: T) -> Bool { return show(x) != "S1" })
    println("{len(kept)}")
    val joined = xs.reduce("", func(acc: String, x: T) -> String { return acc + show(x) + "/" })
    println(joined)
    val lab = make_labeler(">")
    println(apply(lab, V1))
    println(lab(xs[0]))
KEEP}
"""
    body = body.replace("KEEP", keep).replace("S1", s[1])
    distinct = sum(1 for x in s if x != s[1])
    out = ["%s %s 3" % (s[0], s[2]), "3", str(distinct), "%s/%s/%s/" % (s[0], s[1], s[2]), ">" + s[1], ">" + s[0]]
    if k.capturable:
        out.append(s[2])
    return body, out


def t_channel(k):
    if not k.sendable:
        return None
    s = k.shown
    body = """func main() {
    val ch = Channel[T](4)
    val producer = spawn("producer") {
        ch.send(V0)
        ch.send(V1)
        ch.send(V2)
        return 3
    }
    var seen: [String] = []
    for i in range(3) {
        val x: T = ch.recv()
        seen.push(show(x))
    }
    val sent = await producer
    println("{sent} {seen[0]} {seen[1]} {seen[2]}")
}
"""
    return body, ["3 %s %s %s" % (s[0], s[1], s[2])]


def t_mutex(k):
    if not k.sendable:
        return None
    s = k.shown
    body = """func main() {
    val m: Mutex[T] = Mutex(V0)
    val writer = spawn("writer") {
        val g = m.lock()
        g.set(V1)
        return 1
    }
    val done = await writer
    {
        val g = m.lock()
        val now: T = g.get()
        println("{done} {show(now)}")
    }
    m.lock().set(V2)
    val g = m.lock()
    println(show(g.get()))
}
"""
    return body, ["1 " + s[1], s[2]]


def t_tuple(k):
    s = k.shown
    body = """func pair(i: Int) -> (T, Int) {
    if i == 0 {
        return (V0, 10)
    }
    return (V1, 20)
}

func tagged(a: T, n: Int) -> (Int, T) {
    return (n + 1, OWN(a))
}

func main() {
    val (a, n) = pair(0)
    println("{show(a)} {n}")
    val (b, m) = pair(1)
    println("{show(b)} {m}")
    val (j, c) = tagged(V2, 4)
    println("{j} {show(c)}")
    val t: (T, Int) = pair(1)
    val (d, q) = t.copy()
    println("{show(d)} {q}")
}
"""
    return body, [s[0] + " 10", s[1] + " 20", "5 " + s[2], s[1] + " 20"]


def t_shared_list(k):
    s = k.shown
    body = """func total(xs: shared [T]) -> Int {
    return xs.len()
}

func main() {
    val xs: shared [T] = shared [V0, V1]
    val alias = xs
    alias.push(V2)
    println("{xs.len()} {show(xs[2])} {total(alias)}")
    val counter = func() -> Int { return len(xs) }
    xs.push(V0)
    println("{counter()}")
    for x in xs {
        println(show(x))
    }
}
"""
    return body, ["3 %s 3" % s[2], "4", s[0], s[1], s[2], s[0]]


def t_var_param(k):
    s = k.shown
    body = """func set_to(var slot: T, v: T) {
    slot = OWN(v)
}

func rotate(var xs: [T]) {
ROTATE}

func main() {
    var cur: T = V0
    set_to(cur, V1)
    println(show(cur))
    var xs: [T] = [V0, V1, V2]
    rotate(xs)
    println("{show(xs[0])} {show(xs[2])}")
    var i = 0
    var seen = ""
    while i < len(xs) {
        seen = seen + show(xs[i]) + " "
        i += 1
    }
    println(seen)
}
"""
    # A value that is never copied implicitly moves only as a fresh value.
    rotate = "    xs.push(xs.remove(0))\n" if k.copy else "    val first = xs.remove(0)\n    xs.push(first)\n"
    body = body.replace("ROTATE", rotate)
    return body, [s[1], "%s %s" % (s[1], s[0]), "%s %s %s " % (s[1], s[2], s[0])]


def t_records(k):
    s = k.shown
    body = """object Row {
    val id: Int
    var value: T

    init(id: Int, value: T) {
        self.id = id
        self.value = OWN(value)
    }
}

func find(rows: [Row], id: Int) -> Int? {
    var i = 0
    while i < len(rows) {
        if rows[i].id == id {
            return i
        }
        i += 1
    }
    return null
}

func main() {
    var rows: [Row] = []
    rows.push(Row(1, V0))
    rows.push(Row(2, V1))
    rows[0].value = V2
    val at = find(rows, 2)
    if at != null {
        rows[at].value = V0
        println("{at}")
    }
    for r in rows {
        println("{r.id} {show(r.value)}")
    }
    println("{find(rows, 7) == null}")
}
"""
    return body, ["1", "1 " + s[2], "2 " + s[0], "true"]


def t_optional_found(k):
    # A function that fills an optional local and returns what it found: the
    # null test narrows the local and `return found` moves it (#2752).
    if k.nullable or k.key == "func":
        return None
    s = k.shown
    body = """func first_found(want: Bool) -> T {
    var found: T? = null
    if want {
        found = V0
    }
    if found != null {
        return found
    }
    return V1
}

func found_or_none(want: Bool) -> T? {
    val found: T? = V2
    if found == null {
        return null
    }
    if want {
        return found
    }
    return null
}

func found_late(rounds: Int) -> T {
    var found: T? = null
    var notes: [String] = []
    defer println("searched")
    var i = 0
    while i < rounds {
        if found != null {
            return found
        }
        notes.push("round {i}")
        if len(notes) == 2 {
            found = V1
        }
        i += 1
    }
    return V0
}

func main() {
    println(show(first_found(true)))
    println(show(first_found(false)))
    val a = found_or_none(true)
    if a != null {
        println(show(a))
    }
    val b = found_or_none(false)
    if b == null {
        println("none")
    }
    println(show(found_late(5)))
    println(show(found_late(1)))
}
"""
    return body, [s[0], s[1], s[2], "none", "searched", s[1], "searched", s[0]]


TEMPLATES = [
    ("list_basic", t_list_basic), ("list_funcs", t_list_funcs), ("map_values", t_map_values),
    ("optional", t_optional), ("field", t_field), ("generic", t_generic),
    ("enum_payload", t_enum_payload), ("closures", t_closures), ("channel", t_channel),
    ("mutex", t_mutex), ("tuple", t_tuple), ("shared_list", t_shared_list),
    ("var_param", t_var_param), ("records", t_records), ("optional_found", t_optional_found),
]


# Ordinary mistakes, each for every kind of value: the checker's verdict must
# not depend on what the list, the map or the binding holds.
MISTAKES = {
"loop_helper": ("E0377", """func grow(var xs: [T]) {
    xs.push(V0)
}

func main() {
    var xs: [T] = [V0, V1]
    for x in xs {
        grow(xs)
        println(show(x))
    }
}
"""),
"loop_method": ("E0377", """object Bag {
    var items: [T]

    init() {
        self.items = [V0, V1]
    }

    func add(v: T) {
        self.items.push(OWN(v))
    }

    func double() {
        for x in self.items {
            self.add(x)
        }
    }
}

func main() {
    var b = Bag()
    b.double()
    println("{len(b.items)}")
}
"""),
"loop_shared_alias": ("E0377", """func main() {
    val xs: shared [T] = shared [V0, V1]
    val alias = xs
    for x in xs {
        alias.push(V2)
        println(show(x))
    }
}
"""),
"loop_clear_nested": ("E0377", """object Store {
    var rows: [T]

    init() {
        self.rows = [V0, V1, V2]
    }

    func reset() {
        self.rows.clear()
    }
}

func audit(var s: Store) {
    for r in s.rows {
        if show(r) == "S1" {
            s.reset()
        }
        println(show(r))
    }
}

func main() {
    var s = Store()
    audit(s)
}
"""),
"map_remove_in_loop": ("E0377", """func main() {
    var m = Map[String, T]()
    m.put("a", V0)
    m.put("b", V1)
    for (k, v) in m {
        if k == "a" {
            m.remove("b")
        }
        println(show(v))
    }
}
"""),
"task_race_var": ("E0379", """func main() {
    var cur: T = V0
    val t = spawn("writer") {
        cur = V1
        return 1
    }
    println(show(cur))
    await t
}
"""),
"task_race_list": ("E0379", """func main() {
    var xs: [T] = [V0]
    val t = spawn("writer") {
        xs.push(V1)
        return 1
    }
    println("{len(xs)}")
    await t
}
"""),
"elem_pointer_kept": ("E0330", """func main() {
    var xs: [T] = [V0, V1]
    val p: *T = xs[0]
    xs.push(V2)
    println(show(p))
}
"""),
"pointer_outlives_block": ("E0376", """func main() {
    var hold: ?*T = null
    {
        val inner: T = V0
        hold = inner
    }
    if hold != null {
        println(show(hold))
    }
}
"""),
}


def mistakes():
    for name, (code, body) in MISTAKES.items():
        for k in KINDS:
            # The address of a shared handle is not taken at all (E0296).
            if k.key == "shared" and "*T" in body:
                continue
            b = body.replace("OWN(x)", k.own("x")).replace("OWN(v)", k.own("v")).replace("S1", k.shown[1])
            for i in (0, 1, 2):
                b = b.replace("V%d" % i, k.vals[i])
            for a, c in (("[T]", "[%s]" % k.typ), ("?*T", "?*" + k.typ), ("*T", "*" + k.typ),
                         (": T", ": " + k.typ), ("[String, T]", "[String, %s]" % k.typ)):
                b = b.replace(a, c)
            text = ("// expect: %s\n// Generated by tests/conventional/generate.py: do not edit.\n" % code
                    + k.prelude() + "\n" + b)
            yield "%s_%s" % (name, k.key), text


def programs():
    for tname, fn in TEMPLATES:
        for k in KINDS:
            made = fn(k)
            if made is None:
                continue
            body, out = made
            body = body.replace("OWN(", "\0(")
            # OWN(expr) with balanced parentheses
            while "\0(" in body:
                at = body.index("\0(")
                depth = 0
                end = at + 1
                while True:
                    if body[end] == "(":
                        depth += 1
                    elif body[end] == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    end += 1
                body = body[:at] + k.own(body[at + 2:end]) + body[end + 1:]
            for i in (0, 1, 2):
                body = body.replace("V%d" % i, k.vals[i])
            body = body.replace("[T]", "[%s]" % k.typ).replace(": T?", ": %s?" % k.typ)
            for a, b in ((": T", ": " + k.typ), ("-> T", "-> " + k.typ), ("(T)", "(%s)" % k.typ),
                         ("(T,", "(%s," % k.typ), (", T)", ", %s)" % k.typ), ("[T,", "[%s," % k.typ), ("Mutex[T]", "Mutex[%s]" % k.typ),
                         ("Just(T)", "Just(%s)" % k.typ), ("[String, T]", "[String, %s]" % k.typ)):
                body = body.replace(a, b)
            text = "// Generated by tests/conventional/generate.py: do not edit.\n" + k.prelude() + "\n" + body
            yield "%s_%s" % (tname, k.key), text, "".join(line + "\n" for line in out)


def main():
    check = len(sys.argv) == 3 and sys.argv[1] == "--check"
    root = sys.argv[2] if check else sys.argv[1]
    want = {}
    for name, text, expected in programs():
        want["accept/generated/" + name + ".iron"] = text
        want["accept/generated/" + name + ".expected"] = expected
    for name, text in mistakes():
        want["reject/generated/" + name + ".iron"] = text
    have = set()
    for sub in ("accept/generated", "reject/generated"):
        d = os.path.join(root, sub)
        if os.path.isdir(d):
            have.update(sub + "/" + n for n in os.listdir(d))
    if check:
        bad = sorted(set(want) ^ have)
        for name in sorted(set(want) & have):
            with open(os.path.join(root, name), encoding="utf-8") as f:
                if f.read() != want[name]:
                    bad.append(name)
        if bad:
            print("FAIL: %s differs from generate.py: %s" % (root, " ".join(bad[:10])))
            return 1
        print("generated corpus up to date (%d files)" % len(want))
        return 0
    for name in have - set(want):
        os.remove(os.path.join(root, name))
    for name, text in want.items():
        os.makedirs(os.path.dirname(os.path.join(root, name)), exist_ok=True)
        with open(os.path.join(root, name), "w", encoding="utf-8") as f:
            f.write(text)
    print("%d files" % len(want))
    return 0


if __name__ == "__main__":
    sys.exit(main())
