"""Type tests and what they narrow (manual 3.9; #2022).

`x is T` narrows the binding `x` to `T` only where nothing the block cannot
see can replace it. The rule is read from the declaration of `x`:

    narrowed        a `val` (local, global, captured by a closure), a
                    read-only parameter, a local `var` no closure mentions
    not narrowed    a global `var`, a local `var` a closure mentions (read
                    or written, tested in the closure or outside it), a
                    `var` parameter of interface type, in every function

On a binding that is not narrowed a field or a method that only `T` has is
E0348; the test itself, the interface's own methods and `match` are
accepted everywhere.

A program is a few scenarios, each a function called from `main` that
prints one or two lines. A scenario draws a binding, a form of the test
(`if`, an early return, a condition joined with `and`, `match`), what the
block uses, and code that replaces the variable from where the block cannot
see: a closure run directly or by a callee, a named function that assigns
the global, the same variable given to a second `var` parameter, a write
through a `shared` handle. A near miss replaces another variable.

The model is exact. A program with one use that needs a narrowing the
binding does not have must not build (E0348). Every other program builds
and prints what the model computes: an interface method called after the
replacement answers for the new value, and a `match` arm goes on reading
the value it matched. One more verdict is modelled, the every-build rule
of manual 6.9.7: an arm that reads its binding after the subject was
replaced where the compiler sees it (by name in the arm, or by a local
closure the arm calls directly) is E0377; a replacement through a callee
that is given the closure is accepted and the arm keeps the value. Run the area with --valgrind or --asan: a block that
read the new value as the old type reads outside the object.

Not drawn: a read-only parameter whose caller's variable is replaced during
the call (#2023), a loop variable whose element is replaced (rejected, #1538), a
narrowed local given to a `var` parameter that rebinds it (a defined
panic), field paths (#2080).
"""
from pf_lang import Expected

HELPERS = '''interface Shape {
    readonly func area() -> Int
}

object Circle impl Shape {
    val r: Int
    val marks: [Int]
    readonly func area() -> Int { return self.r }
    readonly func twice() -> Int { return self.r * 2 }
}

object Square impl Shape {
    val s: Int
    val t: Int
    val u: Int
    readonly func area() -> Int { return self.s }
    readonly func twice() -> Int { return self.s * 2 }
}

object Holder {
    var shape: Shape
    init(s: Shape) { self.shape = s.copy() }
}

func run(f: func() -> Void) { f() }
func hand_on(f: func() -> Void) { run(f) }
'''

# binding kinds: (name, narrowed by `is`)
KINDS = {
    'val_local': True,
    'var_local': True,
    'val_captured': True,
    'global_val': True,
    'ro_param': True,
    'var_captured': False,
    'global_var': False,
    'var_param': False,
}
FORMS = ('if', 'early', 'and', 'match')
USES = ('field', 'method', 'iface', 'test')       # with form `match`: the arm's binding
NEEDS_NARROWING = ('field', 'method')


class Val:
    """A Shape value: a Circle(r, marks) or a Square(s, t, t)."""

    def __init__(self, r, ty=None):
        self.ty = ty or r.choice(('Circle', 'Circle', 'Square'))
        self.n = r.randint(1, 9)
        self.marks = [r.randint(1, 9) for _ in range(r.randint(1, 3))]
        self.t = r.choice((4096, 8192, 65536))

    def lit(self):
        if self.ty == 'Circle':
            return f'Circle({self.n}, [{", ".join(map(str, self.marks))}])'
        return f'Square({self.n}, {self.t}, {self.t})'

    def area(self):
        return self.n

    def twice(self):
        return self.n * 2

    def field(self):
        if self.ty == 'Circle':
            return sum(self.marks) * 10 + self.n
        return self.n * 10 + self.t


def field_expr(x, ty):
    if ty == 'Circle':
        return f'{x}.marks.sum() * 10 + {x}.r'
    return f'{x}.s * 10 + {x}.t'


class Scenario:
    def __init__(self, g, idx, kind, form, use, variant):
        self.g, self.r = g, g.r
        self.tag = f's{idx}'
        self.kind, self.form, self.use, self.variant = kind, form, use, variant
        r = self.r
        self.v = Val(r)                         # the value tested
        self.tested = r.choice(('Circle', 'Circle', 'Square'))
        # the replacement is of the other type than the one tested, so that
        # a read of it as the tested type is a read of the wrong object
        self.w = Val(r, 'Square' if self.tested == 'Circle' else 'Circle')
        self.top = []                           # declarations outside the function
        self.body = []                          # the scenario function's body
        self.lines = []                         # expected output
        self.replaced = False                   # the variable holds w when the block reads it
        self.returned = False                   # the scenario function returned early
        self.arm_replaces = False               # a match arm visibly replaces its subject
        self.build()

    # -- verdict

    def bad(self):
        """A use that needs a narrowing the binding does not have."""
        if self.form == 'match':
            return False
        needs = self.use in NEEDS_NARROWING or self.form == 'and'
        return needs and not KINDS[self.kind]

    # -- the test and its block

    def use_expr(self, x):
        return {'field': field_expr(x, self.tested), 'method': f'{x}.twice()',
                'iface': f'{x}.area()', 'test': '1'}[self.use]

    def use_value(self):
        now = self.w if self.replaced else self.v
        return {'field': now.field, 'method': now.twice, 'iface': now.area,
                'test': lambda: 1}[self.use]()

    def block(self, x, replacer, can_return=True, replaces=True, in_callee=False):
        """The statements that test `x` and print one line; `replacer` runs
        in the block, before the use, and replaces `x` unless it is a near
        miss (`replaces` false)."""
        tag, t = self.tag, self.tested
        form = self.form
        if form == 'early' and not can_return:
            form = 'if'
        hit = self.v.ty == t
        if hit and replacer and replaces:
            self.replaced = True
        if form == 'early' and not hit and not in_callee:
            self.returned = True
        rep = [f'    {s}' for s in replacer]
        if form == 'match':
            # the arm reads the value it matched, the name the value that is there
            out = [f'match {x} {{', f'    {t}(c) -> {{'] + [f'    {s}' for s in rep]
            out += [f'        println("{tag} {{{field_expr("c", t)}}} {{{x}.area()}}")', '    }',
                    f'    else -> {{ println("{tag} other") }}', '}']
            if hit:
                now = self.w if self.replaced else self.v
                self.lines.append(f'{tag} {self.v.field()} {now.area()}')
            else:
                self.lines.append(f'{tag} other')
            return out
        show = f'println("{tag} {{{self.use_expr(x)}}}")'
        if form == 'early':
            out = [f'if not ({x} is {t}) {{', f'    println("{tag} no")', '    return', '}']
            out += replacer + [show]
        else:
            cond = f'{x} is {t}'
            if form == 'and':
                # the condition itself reads the binding as the tested type
                cond += f' and {field_expr(x, t)} > 0'
            out = [f'if {cond} {{'] + rep + [f'    {show}', f'}} else {{ println("{tag} no") }}']
        self.lines.append(f'{tag} {self.use_value()}' if hit else f'{tag} no')
        return out

    def after(self, x):
        """One more line: the value the variable holds when the block is over."""
        now = self.w if self.replaced else self.v
        self.body.append(f'println("{self.tag} after {{{x}.area()}}")')
        if not self.returned:
            self.lines.append(f'{self.tag} after {now.area()}')

    # -- one builder per kind

    def build(self):
        getattr(self, 'build_' + self.kind)()

    def decoy(self):
        """Another variable and a closure that replaces it: the near miss."""
        if self.variant % 2 == 0:
            return []
        o = Val(self.r)
        self.body += [f'var other: Shape = {o.lit()}',
                      f'val swap_other = func() {{ other = {self.w.lit()} }}']
        return [self.r.choice(('run(swap_other)', 'swap_other()', 'hand_on(swap_other)'))]

    def build_val_local(self):
        self.body.append(f'val x: Shape = {self.v.lit()}')
        rep = self.decoy()
        self.body += self.block('x', rep, replaces=False)

    def build_var_local(self):
        first = Val(self.r)
        self.body += [f'var x: Shape = {first.lit()}', f'x = {self.v.lit()}']
        rep = self.decoy()
        self.body += self.block('x', rep, replaces=False)
        self.after('x')

    def build_val_captured(self):
        self.body.append(f'val x: Shape = {self.v.lit()}')
        inner = self.block('x', [], can_return=False)
        self.body += ['run(func() {'] + [f'    {s}' for s in inner] + ['})']

    def build_global_val(self):
        gname = f'g_{self.tag}'
        self.top.append(f'val {gname}: Shape = {self.v.lit()}')
        self.body += self.block(gname, [])

    def build_ro_param(self):
        go = f'{self.tag}_go'
        inner = self.block('a', [], in_callee=True)
        self.top += [f'func {go}(a: Shape, var count: Int) {{', '    count += 1']
        self.top += [f'    {s}' for s in inner] + ['}']
        self.body += [f'var x: Shape = {self.v.lit()}', 'var count = 0', f'{go}(x, count)']

    def build_var_captured(self):
        self.body.append(f'var x: Shape = {self.v.lit()}')
        how = self.variant % 4
        if how == 0:        # the closure assigns it
            self.body.append(f'val f = func() {{ x = {self.w.lit()} }}')
        elif how == 1:      # the closure hands it to a `var` parameter
            put = f'{self.tag}_put'
            self.top.append(f'func {put}(var p: Shape) {{ p = {self.w.lit()} }}')
            self.body.append(f'val f = func() {{ {put}(x) }}')
        elif how == 2:      # the closure only reads it: captured all the same
            self.body += ['var seen = 0', 'val f = func() { seen += x.area() }']
        else:               # the test is in the closure that also replaces it
            inner = self.block('x', [f'x = {self.w.lit()}'], can_return=False)
            self.arm_replaces = self.form == 'match'
            self.body += ['val f = func() {'] + [f'    {s}' for s in inner] + ['}', 'run(f)']
            self.after('x')
            return
        call = self.r.choice(('run(f)', 'f()', 'hand_on(f)'))
        rep = [call] if self.variant % 3 else []
        writes = how in (0, 1)
        self.arm_replaces = self.form == 'match' and writes and rep == ['f()']
        self.body += self.block('x', rep, replaces=writes)
        if not rep:
            self.body.append(call)
            self.replaced = writes
        self.after('x')

    def build_global_var(self):
        gname, swap = f'g_{self.tag}', f'{self.tag}_swap'
        self.top += [f'var {gname}: Shape = {self.v.lit()}',
                     f'func {swap}() {{ {gname} = {self.w.lit()} }}']
        rep = [f'{swap}()'] if self.variant % 3 else []
        self.body += self.block(gname, rep)
        self.after(gname)

    def build_var_param(self):
        go, w = f'{self.tag}_go', self.w.lit()
        how = self.variant % 6
        if how == 0:        # alone, and the function calls nothing
            params, rep, args = 'var a: Shape', [], 'x'
            self.body.append(f'var x: Shape = {self.v.lit()}')
            name = 'x'
        elif how == 1:      # the same variable given twice
            params, rep, args = 'var a: Shape, var b: Shape', [f'b = {w}'], 'x, x'
            self.body.append(f'var x: Shape = {self.v.lit()}')
            name = 'x'
        elif how == 2:      # a global, replaced by a named function
            name, swap = f'g_{self.tag}', f'{self.tag}_swap'
            self.top += [f'var {name}: Shape = {self.v.lit()}',
                         f'func {swap}() {{ {name} = {w} }}']
            params, rep, args = 'var a: Shape', [f'{swap}()'], name
        elif how in (3, 4):  # a closure of the caller's, called or handed on
            params, args = 'var a: Shape, f: func() -> Void', 'x, f'
            rep = [self.r.choice(('f()', 'run(f)'))] if how == 3 else ['hand_on(f)']
            self.body += [f'var x: Shape = {self.v.lit()}', f'val f = func() {{ x = {w} }}']
            name = 'x'
        else:               # a field behind a `shared` handle
            params, rep, args = 'var a: Shape, b: shared Holder', [f'b.shape = {w}'], 'h.shape, h'
            self.body.append(f'val h = shared Holder({self.v.lit()})')
            name = 'h.shape'
        inner = self.block('a', rep, in_callee=True)
        self.top += [f'func {go}({params}) {{'] + [f'    {s}' for s in inner] + ['}']
        self.body.append(f'{go}({args})')
        self.after(name)

    def render(self):
        out = list(self.top)
        out += [f'func {self.tag}() {{'] + [f'    {s}' for s in self.body] + ['}', '']
        return out


class TypeTestGen:
    def __init__(self, rng):
        self.r = rng
        self.scenarios = []

    def draw(self, idx, want_bad):
        r = self.r
        for _ in range(200):
            kind = r.choice(tuple(KINDS))
            form = r.choice(FORMS)
            use = r.choice(USES)
            s = Scenario(self, idx, kind, form, use, r.randint(0, 11))
            if s.bad() == want_bad:
                return s
            # the draws of a scenario that is not kept still advance the
            # stream; the program stays a function of the seed
        raise RuntimeError('no scenario')

    def program(self):
        r = self.r
        n = r.randint(2, 5)
        bad_at = r.randrange(n) if r.random() < 0.35 else -1
        for i in range(n):
            self.scenarios.append(self.draw(i + 1, i == bad_at))

    def render(self):
        out = [HELPERS]
        for s in self.scenarios:
            out += s.render()
        out.append('func main() {')
        out += [f'    {s.tag}()' for s in self.scenarios]
        out.append('}')
        return '\n'.join(out) + '\n'

    def model(self):
        if any(s.bad() for s in self.scenarios):
            # (the other rule may be broken in another scenario)
            also = {'E0377'} if any(s.arm_replaces for s in self.scenarios) else None
            return Expected([], errors={'E0348'}, also=also)
        if any(s.arm_replaces for s in self.scenarios):
            return Expected([], errors={'E0377'})
        lines = []
        for s in self.scenarios:
            lines += s.lines
        return Expected(lines)


def generate(rng):
    g = TypeTestGen(rng)
    g.program()
    return g
