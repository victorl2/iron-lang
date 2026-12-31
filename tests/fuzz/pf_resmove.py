"""Values moved out of a Result that nothing else owns (#2245, manual 4.7.1
and 9.1.1): `call().expect(message)` and a `match` that gives a value, for
a value that is never copied implicitly (a `nocopy` object with a
destructor, a list, an object that holds a list and a value with a
destructor, an interface value, a tuple and an enum that own a list). The
Result is the result of a function, a method or a static method. The
payload of an arm may have the name of the binding the match initializes.

The model follows each value to the one binding that ends up owning it and
prints its destructor there, once: where the binding's block ends (in
reverse order of declaration), where the statement ends for a value that
is an argument or is not used, where a `var` is assigned again (also by a
closure, which puts the binding in a counted cell), and never for the
binding of a match whose arm returned or left the loop before giving a value.
expect() on an Err ends the program with its message. The programs that
must not build: a Result kept in a binding (E0286 / E0328) and a payload
used by a deferred block after it moved (E0337).

`check_modes` makes prog_fuzz ask `ironc check` with the borrow checker on
and strict for the same verdict as the build.
"""
from pf_probe import Probe, ProbeGen

DECLS = '''enum RmErr {
    Missing,
    Denied(String),
}

nocopy object RmJ {
    var name: String
    var lines: Int
    init(name: String) {
        self.name = name
        self.lines = 0
    }
    drop {
        println("drop j {self.name} {self.lines}")
    }
    func write() {
        self.lines = self.lines + 1
    }
}

nocopy object RmD {
    val n: String
    drop {
        println("drop d {self.n}")
    }
}

object RmW {
    var d: RmD
    var xs: [Int]
    init(name: String) {
        self.d = RmD(name)
        self.xs = [1, 2]
    }
}

interface RmS {
    readonly func id() -> String
}

nocopy object RmC impl RmS {
    val n: String
    readonly func id() -> String {
        return "c" + self.n
    }
    drop {
        println("drop c {self.n}")
    }
}

object RmDesk {
    var tag: String
    init(tag: String) {
        self.tag = tag
    }
    readonly func j(name: String, ok: Bool) -> Result[RmJ, RmErr] {
        if ok {
            return Result.Ok(RmJ(name))
        }
        return Result.Err(RmErr.Denied("no " + self.tag))
    }
    readonly func list(name: String, ok: Bool) -> Result[[String], RmErr] {
        if ok {
            return Result.Ok([name, name + "+"])
        }
        return Result.Err(RmErr.Denied("no " + self.tag))
    }
    readonly func w(name: String, ok: Bool) -> Result[RmW, RmErr] {
        if ok {
            return Result.Ok(RmW(name))
        }
        return Result.Err(RmErr.Denied("no " + self.tag))
    }
    static func sj(name: String, ok: Bool) -> Result[RmJ, RmErr] {
        if ok {
            return Result.Ok(RmJ(name))
        }
        return Result.Err(RmErr.Missing)
    }
}

func rm_j(name: String, ok: Bool) -> Result[RmJ, RmErr] {
    if ok {
        return Result.Ok(RmJ(name))
    }
    return Result.Err(RmErr.Missing)
}

func rm_list(name: String, ok: Bool) -> Result[[String], RmErr] {
    if ok {
        return Result.Ok([name, name + "+"])
    }
    return Result.Err(RmErr.Denied("no " + name))
}

func rm_w(name: String, ok: Bool) -> Result[RmW, RmErr] {
    if ok {
        return Result.Ok(RmW(name))
    }
    return Result.Err(RmErr.Missing)
}

func rm_s(name: String, ok: Bool) -> Result[RmS, RmErr] {
    if ok {
        return Result.Ok(RmC(name))
    }
    return Result.Err(RmErr.Denied("no " + name))
}

enum RmB {
    Rows([String]),
    Empty,
}

func rm_tup(name: String, ok: Bool) -> Result[([String], Int), RmErr] {
    if ok {
        return Result.Ok(([name, name + "+"], 2))
    }
    return Result.Err(RmErr.Missing)
}

func rm_en(name: String, ok: Bool) -> Result[RmB, RmErr] {
    if ok {
        return Result.Ok(RmB.Rows([name, name + "+"]))
    }
    return Result.Err(RmErr.Denied("no " + name))
}

func rm_name_tup(p: ([String], Int)) -> String {
    return "tup"
}

func rm_name_en(b: RmB) -> String {
    match b {
        RmB.Rows(xs) -> return xs[0]
        RmB.Empty -> return "empty"
    }
}

func rm_name_j(j: RmJ) -> String {
    return j.name
}

func rm_name_list(xs: [String]) -> String {
    return xs[0]
}

func rm_name_w(w: RmW) -> String {
    return w.d.n
}

func rm_name_s(s: RmS) -> String {
    return s.id()
}'''

KINDS = ('j', 'list', 'w', 's', 'tup', 'en')
TYPES = {'j': 'RmJ', 'list': '[String]', 'w': 'RmW', 's': 'RmS',
         'tup': '([String], Int)', 'en': 'RmB'}
# (An enum that owns a list is copied where it is named, list and all: its
# programs are here for the memory checker.)
NEVER_COPIED = ('j', 'list', 'w', 's', 'tup')
# The kinds a `var` binding is changed through.
MUTABLE = ('j', 'list', 'w')


def label(v):
    """What rm_name_<kind> returns for the value."""
    return {'s': f'c{v.name}', 'tup': 'tup'}.get(v.kind, v.name)


class Val:
    """One value of a kind, as the model follows it."""

    def __init__(self, kind, name):
        self.kind, self.name = kind, name
        self.lines = 0      # j: write() calls
        self.extra = 0      # list, w: elements pushed

    def drop(self):
        if self.kind == 'j':
            return [f'drop j {self.name} {self.lines}']
        if self.kind == 'w':
            return [f'drop d {self.name}']
        if self.kind == 's':
            return [f'drop c {self.name}']
        return []


class ResMoveGen(ProbeGen):
    NPROBES = (3, 7)
    check_modes = True
    panic_rate = 0.12
    error_rate = 0.12

    def __init__(self, rng):
        super().__init__(rng)
        self.need('decls', DECLS)

    def t(self):
        return self.fresh('n')

    def call(self, kind, name, ok):
        """A Result nothing else owns: (statements before it, expression)."""
        r = self.r
        okt = 'true' if ok else 'false'
        form = r.choice(['func', 'func', 'method', 'static'])
        # (a readonly method does not return a Result holding an interface
        # value, E0280)
        if (form == 'static' and kind != 'j') or (form == 'method' and kind not in MUTABLE):
            form = 'func'
        if form == 'func':
            return [], f'rm_{kind}("{name}", {okt})'
        if form == 'static':
            return [], f'RmDesk.sj("{name}", {okt})'
        d = self.fresh('desk')
        return [f'val {d} = RmDesk("{d}")'], f'{d}.{kind}("{name}", {okt})'

    def fresh_value(self, kind, name):
        """A value of the kind made in place."""
        return {'j': f'RmJ("{name}")', 'list': f'["{name}", "{name}+"]',
                'w': f'RmW("{name}")', 's': f'RmC("{name}")',
                'tup': f'(["{name}"], 1)', 'en': f'RmB.Rows(["{name}"])'}[kind]

    def use(self, b, v, mutable):
        """Statements that read (and, for a var, change) the value: (code, out)."""
        r = self.r
        code, out = [], []
        if v.kind == 'j':
            if mutable:
                for _ in range(r.randint(0, 3)):
                    code.append(f'{b}.write()')
                    v.lines += 1
            code.append(f'println("{{{b}.name}} {{{b}.lines}}")')
            out.append(f'{v.name} {v.lines}')
        elif v.kind == 'list':
            if mutable:
                for _ in range(r.randint(0, 2)):
                    code.append(f'{b}.push("p")')
                    v.extra += 1
            code.append(f'println("{{{b}.len()}} {{{b}[0]}}")')
            out.append(f'{2 + v.extra} {v.name}')
        elif v.kind == 'w':
            if mutable:
                for _ in range(r.randint(0, 2)):
                    code.append(f'{b}.xs.push(7)')
                    v.extra += 1
            code.append(f'println("{{{b}.d.n}} {{{b}.xs.len()}}")')
            out.append(f'{v.name} {2 + v.extra}')
        elif v.kind == 's':
            code.append(f'println("{{{b}.id()}}")')
            out.append(f'c{v.name}')
        else:
            code.append(f'println("{{rm_name_{v.kind}({b})}}")')
            out.append(label(v))
        return code, out

    # ── expect ───────────────────────────────────────────────────────────

    def p_expect_bind(self):
        """Bindings initialized by expect(): dropped in reverse order."""
        r = self.r
        code, out, drops = [], [], []
        for _ in range(r.randint(1, 3)):
            kind = r.choice(KINDS)
            v = Val(kind, self.t())
            b = self.fresh('b')
            mutable = kind in MUTABLE and r.random() < 0.5
            pre, call = self.call(kind, v.name, True)
            code += pre
            ann = f': {TYPES[kind]}' if r.random() < 0.3 else ''
            code.append(f'{"var" if mutable else "val"} {b}{ann} = {call}.expect("m {b}")')
            c, o = self.use(b, v, mutable)
            if mutable and len(c) == 1:
                c = [self.touch(b, kind, v)] + c
                o = self.shown(v)
            code += c
            out += o
            drops.append(v)
        for v in reversed(drops):
            out += v.drop()
        return Probe(code, out)

    def p_expect_arg(self):
        """The value is an argument, or not used: dropped with its statement."""
        r = self.r
        kind = r.choice(KINDS)
        v = Val(kind, self.t())
        pre, call = self.call(kind, v.name, True)
        if r.random() < 0.6:
            code = pre + [f'println("{{rm_name_{kind}({call}.expect("an argument"))}}")']
            # (an interface value given as an argument is released when
            # the call returns, before the line is printed: the same as for
            # an argument made by any other call)
            out = v.drop() + [label(v)] if kind == 's' else [label(v)] + v.drop()
        else:
            code = pre + [f'{call}.expect("not used")', 'println("after")']
            out = v.drop() + ['after']
        return Probe(code, out)

    def p_expect_loop(self):
        r = self.r
        kind = r.choice(KINDS)
        n = r.randint(1, 3)
        name = self.t()
        b = self.fresh('b')
        v = Val(kind, name)
        pre, call = self.call(kind, name, True)
        body, o = self.use(b, v, False)
        code = pre + [f'for i in range({n}) {{', f'    val {b} = {call}.expect("turn {{i}}")']
        code += ['    ' + l for l in body] + ['}']
        out = []
        for _ in range(n):
            out += o + v.drop()
        return Probe(code, out)

    def p_expect_err(self):
        """expect() on an Err: the program stops with the message."""
        r = self.r
        kind = r.choice(KINDS)
        b = self.fresh('b')
        msg = f'stopped at {b}'
        keep = Val('j', self.t())
        pre, call = self.call(kind, self.t(), False)
        code = [f'val {b}k = RmJ("{keep.name}")', f'println("{{{b}k.name}}")'] + pre
        code += [f'val {b} = {call}.expect("{msg}")', f'println("not reached {{rm_name_{kind}({b})}}")']
        return Probe(code, [keep.name], panic=msg)

    # ── a match that gives a value ───────────────────────────────────────

    def match_lines(self, b, kind, call, ok_arm, err_arm, mutable, ann):
        decl = f'{"var" if mutable else "val"} {b}{": " + TYPES[kind] if ann else ""}'
        return [f'{decl} = match {call} {{'] + ['    ' + l for l in ok_arm + err_arm] + ['}']

    def p_match_func(self):
        """A function of its own, so that an arm can return: called with a
        Result that is Ok and with one that is Err."""
        r = self.r
        kind = r.choice(KINDS)
        f = self.fresh('rm_f')
        b = 'got'
        name, other, kept = self.t(), self.t(), self.t()
        mutable = kind in MUTABLE and r.random() < 0.5
        ann = r.random() < 0.3
        keep = r.random() < 0.4
        early = r.random() < 0.25          # the Ok arm returns before its value
        err_form = r.choice(['return', 'return', 'block', 'default'])
        ok_block = early or r.random() < 0.3
        reassign = mutable and r.random() < 0.4
        # ... by a closure: the binding then lives in a counted cell, which
        # is made once the match has given its value (a closure does not
        # capture a value that owns a list, E0328)
        by_closure = reassign and kind == 'j' and r.random() < 0.5
        # The payload may have the name of the binding itself.
        x = b if r.random() < 0.3 else 'x'

        if ok_block:
            ok_arm = [f'Result.Ok({x}) -> {{', f'    println("{f} ok arm")']
            if early:
                ok_arm += ['    if stop {', '        return 7', '    }']
            ok_arm += [f'    {x}', '}']
        else:
            ok_arm = [f'Result.Ok({x}) -> {x}']
        if err_form == 'return':
            err_arm = ['Result.Err(_) -> return -1']
        elif err_form == 'block':
            err_arm = ['Result.Err(_) -> {', f'    println("{f} err arm")', '    return -1', '}']
        else:
            err_arm = [f'Result.Err(_) -> {self.fresh_value(kind, other)}']

        body = []
        if keep:
            body += [f'val keep = RmJ("{kept}")', 'println("{keep.name}")']
        okv, errv = Val(kind, name), Val(kind, other)
        body += self.match_lines(b, kind, f'rm_{kind}("{name}", ok)', ok_arm, err_arm, mutable, ann)
        # The uses are the same source for both values: draw them once.
        state = r.getstate()
        use_code, ok_out = self.use(b, okv, mutable)
        r.setstate(state)
        _, err_out = self.use(b, errv, mutable)
        if mutable and len(use_code) == 1 and not reassign:
            use_code = [self.touch(b, kind, okv, errv)] + use_code
            ok_out = self.shown(okv)
            err_out = self.shown(errv)
        body += use_code
        again = Val(kind, self.t())
        if reassign and by_closure:
            body += ['val swap = func() {', f'    {b} = {self.fresh_value(kind, again.name)}', '}',
                     'swap()'] + self.use(b, again, False)[0]
        elif reassign:
            body += [f'{b} = {self.fresh_value(kind, again.name)}'] + self.use(b, again, False)[0]
        body += ['return 1']
        params = 'ok: Bool, stop: Bool' if early else 'ok: Bool'
        self.need(f, '\n'.join([f'func {f}({params}) -> Int {{'] + ['    ' + l for l in body] + ['}']))

        def run(ok, stop):
            out = [kept] if keep else []
            code = 1
            if ok:
                if ok_block:
                    out.append(f'{f} ok arm')
                if early and stop:
                    # the matched value still owns the payload
                    out += Val(kind, name).drop() + (Val('j', kept).drop() if keep else [])
                    return out, 7
                v, uo = okv, ok_out
            else:
                if err_form == 'block':
                    out.append(f'{f} err arm')
                if err_form != 'default':
                    out += Val('j', kept).drop() if keep else []
                    return out, -1
                v, uo = errv, err_out
            out += uo
            if reassign:
                out += v.drop() + self.shown(again) + again.drop()
            else:
                out += v.drop()
            out += Val('j', kept).drop() if keep else []
            return out, code

        code, out = [], []
        calls = [(True, False), (False, False)]
        if early:
            calls.append((True, True))
        r.shuffle(calls)
        for ok, stop in calls[:r.randint(1, len(calls))]:
            args = ('true' if ok else 'false') + ((', true' if stop else ', false') if early else '')
            res = self.fresh('r')
            code += [f'val {res} = {f}({args})', f'println("{f} {{{res}}}")']
            o, c = run(ok, stop)
            out += o + [f'{f} {c}']
        return Probe(code, out)

    def touch(self, b, kind, *vals):
        """One change of a `var`, so that it does not warn as never assigned."""
        for v in vals:
            if kind == 'j':
                v.lines += 1
            else:
                v.extra += 1
        return {'j': f'{b}.write()', 'list': f'{b}.push("p")', 'w': f'{b}.xs.push(7)'}[kind]

    def shown(self, v):
        if v.kind == 'j':
            return [f'{v.name} {v.lines}']
        if v.kind == 'list':
            return [f'{2 + v.extra} {v.name}']
        if v.kind == 'w':
            return [f'{v.name} {2 + v.extra}']
        return [label(v)]

    def p_match_inline(self):
        """Every arm gives a value: no function of its own is needed."""
        r = self.r
        kind = r.choice(KINDS)
        ok = r.random() < 0.6
        name, other = self.t(), self.t()
        b = self.fresh('b')
        pre, call = self.call(kind, name, ok)
        v = Val(kind, name if ok else other)
        x = b if r.random() < 0.3 else 'x'
        code = pre + self.match_lines(b, kind, call, [f'Result.Ok({x}) -> {x}'],
                                      [f'Result.Err(_) -> {self.fresh_value(kind, other)}'],
                                      False, r.random() < 0.3)
        c, out = self.use(b, v, False)
        return Probe(code + c, out + v.drop())

    def p_match_arg(self):
        """The match is an argument: its binding lives to the end of the block."""
        r = self.r
        kind = r.choice(KINDS)
        ok = r.random() < 0.6
        name, other = self.t(), self.t()
        pre, call = self.call(kind, name, ok)
        v = Val(kind, name if ok else other)
        t = self.fresh('t')
        code = pre + [f'val {t} = rm_name_{kind}(match {call} {{',
                      '    Result.Ok(x) -> x',
                      f'    Result.Err(_) -> {self.fresh_value(kind, other)}',
                      '})', f'println("{{{t}}}")', 'println("after")']
        return Probe(code, [label(v), 'after'] + v.drop())

    def p_loop_arm(self):
        kind = self.r.choice(['j', 'w'])
        b = self.fresh('b')
        v = Val(kind, self.t())
        leave = self.r.choice(['break', 'continue'])
        code = ['for i in range(3) {', f'    val {b} = match rm_{kind}("{v.name}", i != 1) {{',
                '        Result.Ok(x) -> x', f'        Result.Err(_) -> {leave}', '    }',
                f'    println("{{rm_name_{kind}({b})}}")', '}']
        return Probe(code, ([label(v)] + v.drop()) * (1 if leave == 'break' else 2))

    # ── what must not build ──────────────────────────────────────────────

    def e_kept_result(self):
        r = self.r
        kind = r.choice(NEVER_COPIED)
        b = self.fresh('b')
        code = [f'val {b}r = rm_{kind}("{self.t()}", true)']
        if r.random() < 0.5:
            code.append(f'val {b} = {b}r.expect("kept")')
        else:
            code += [f'val {b} = match {b}r {{', '    Result.Ok(x) -> x',
                     f'    Result.Err(_) -> {self.fresh_value(kind, self.t())}', '}']
        code.append(f'println("{{rm_name_{kind}({b})}}")')
        return Probe(code, [], errors={'E0286', 'E0328'})

    def e_deferred_use(self):
        kind = self.r.choice(NEVER_COPIED)
        b = self.fresh('b')
        code = [f'val {b} = match rm_{kind}("{self.t()}", true) {{', '    Result.Ok(x) -> {',
                '        defer {', f'            println("{{rm_name_{kind}(x)}}")', '        }',
                '        x', '    }', f'    Result.Err(_) -> {self.fresh_value(kind, self.t())}', '}',
                f'println("{{rm_name_{kind}({b})}}")']
        return Probe(code, [], errors={'E0337'})

    def probe_kinds(self):
        return [(3, self.p_expect_bind), (2, self.p_expect_arg), (1, self.p_expect_loop),
                (5, self.p_match_func), (2, self.p_match_inline), (1, self.p_match_arg),
                (2, self.p_loop_arm)]

    def panic_kinds(self):
        return [self.p_expect_err]

    def error_kinds(self):
        return [self.e_kept_result, self.e_deferred_use]


def generate(rng):
    g = ResMoveGen(rng)
    g.program()
    return g
