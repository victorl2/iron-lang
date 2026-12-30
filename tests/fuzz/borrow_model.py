"""An executable reference model of the borrow rules (#1130).

The rules of manual 6.9 written once more, small and separate from the C
implementation (src/analyzer/borrow*.c), over the core of Iron that the
`life`, `iter` and `consume` families of pf_borrow.py generate: locals and
blocks, `heap` and `free`, arenas with reset, save and restore, checked
pointers carried into optionals, objects, lists and closures, `shared`
handles and their copies, lists iterated by `for` or by a callee, list
elements lent to a call, task handles, calls read through summaries,
`//iron:noborrow`.

`model(src)` parses a program and returns, for each function, its stamp,
the rule violations it finds in the body as (line, code), and its summary
in the syntax of `--report-borrow` (manual 6.9.9). `check(src, report)`
compares that with `ironc check --report-borrow=json`: every stamp and
every summary must be equal, and the checker's reason for an unverified
function must be one of the model's violations. `prog_fuzz.py borrow` runs
it on every program of those families and fails on a difference. The
differences that are understood are in KNOWN, each with what it is, so
that a new one is a checker bug or a rule the model states wrongly;
docs/dev/BORROW-CHECK.md, "The reference model", lists the rules as the
model states them.

The model is an abstract interpreter over may-sets (State):

  loans    holder -> the origins its value may borrow from
  ended    the origins whose storage may have ended here
  freed    the bindings that may have been freed, awaited or taken (B2)
  holds    `shared` handle -> the objects it may hold; an object is ended
           when its last local handle lets go of it
  running  the tasks that may be running and can still be awaited here
  lost     the tasks that may be running and can no longer be awaited:
           a spawn reached again while its earlier task may still run
           (`running` and `lost` at a way out make `detaches`)

An origin is storage that can end: a local (`('local', binding)`, ended
with its block), a heap allocation (`('heap', line)`, ended by `free`), an
arena allocation (`('arena', arena, line)`, ended by a reset, a restore to
an earlier save point, or the arena's block), a `shared` object
(`('shared', line)`), a list element lent to one call (`('elem', list,
line)`, ended when the call returns), and what a parameter carries
(`('param', name)`, for the summary). The lists that may not change at a
point (a `for` loop over them, an element lent to a call that runs a
callback) are a stack beside the state (B3). A function is run once for
each way its conditions can come out, when nothing can change their value
between two tests (Model.paths), and any other branch the model cannot
decide runs and is joined with the other; a loop runs to a fixed point and
is joined with the state before it, except a literal `range(1)` (once) and
`range(0)` (never). A lambda runs where it is called: at a direct call of
the binding that holds it, and, joined with not running, where a callee
whose summary says `calls(f)` is given it.
"""
import itertools
import json
import re

# ---------------------------------------------------------------- parsing

TOKEN = re.compile(r'''
    (?P<ws>[ \t]+) |
    (?P<nl>\n) |
    (?P<comment>//[^\n]*|--[^\n]*) |
    (?P<str>"(?:[^"\\]|\\.)*") |
    (?P<num>\d+) |
    (?P<name>[A-Za-z_][A-Za-z_0-9]*) |
    (?P<op>->|==|!=|<=|>=|\+=|-=|\*=|&&|\|\||[{}()\[\],.:;=+\-*/%<>?!])
''', re.X)

KEYWORDS = {'func', 'val', 'var', 'object', 'nocopy', 'if', 'else', 'for', 'in', 'while',
            'return', 'defer', 'free', 'heap', 'shared', 'spawn', 'await', 'true', 'false',
            'null', 'and', 'or', 'not', 'init', 'interface', 'impl', 'readonly', 'break',
            'continue', 'self', 'global', 'pub'}


class Tok:
    __slots__ = ('kind', 'text', 'line')

    def __init__(self, kind, text, line):
        self.kind, self.text, self.line = kind, text, line

    def __repr__(self):
        return f'{self.kind}:{self.text}@{self.line}'


def tokenize(src):
    out, line, pos = [], 1, 0
    while pos < len(src):
        m = TOKEN.match(src, pos)
        if not m:
            raise SyntaxError(f'line {line}: cannot read {src[pos:pos + 20]!r}')
        kind = m.lastgroup
        text = m.group()
        pos = m.end()
        if kind == 'nl':
            out.append(Tok('nl', '\n', line))
            line += 1
        elif kind == 'comment':
            if text.startswith('//iron:noborrow'):
                out.append(Tok('hint', 'noborrow', line))
        elif kind == 'ws':
            continue
        else:
            if kind == 'name' and text in KEYWORDS:
                kind = 'kw'
            out.append(Tok(kind, text, line))
    out.append(Tok('eof', '', line))
    return out


class Node:
    """A node: kind, line, and named fields."""

    def __init__(self, kind, line, **kw):
        self.kind = kind
        self.line = line
        self.__dict__.update(kw)

    def __repr__(self):
        fields = {k: v for k, v in self.__dict__.items() if k not in ('kind', 'line')}
        return f'{self.kind}@{self.line}{fields}'


class Parser:
    def __init__(self, src):
        self.toks = tokenize(src)
        self.i = 0

    # -- tokens
    def peek(self, k=0):
        j = self.i
        n = 0
        while True:
            t = self.toks[j]
            if t.kind != 'nl':
                if n == k:
                    return t
                n += 1
            j += 1

    def next(self):
        while self.toks[self.i].kind == 'nl':
            self.i += 1
        t = self.toks[self.i]
        self.i += 1
        return t

    def at(self, text, k=0):
        return self.peek(k).text == text

    def eat(self, text):
        if self.at(text):
            return self.next()
        return None

    def expect(self, text):
        t = self.next()
        if t.text != text:
            raise SyntaxError(f'line {t.line}: expected {text!r}, got {t.text!r}')
        return t

    def newline_before_next(self):
        """Whether a newline separates the last token from the next one."""
        return self.toks[self.i].kind == 'nl'

    # -- types: kept as text
    def type_text(self):
        parts = []
        depth = 0
        while True:
            t = self.peek()
            if t.text in ('[', '('):
                depth += 1
            elif t.text in (']', ')'):
                if depth == 0:
                    break
                depth -= 1
            elif depth == 0 and (t.text in (',', '=', '{') or t.kind == 'eof'):
                break
            elif depth == 0 and self.newline_before_next() and parts:
                break
            parts.append(self.next().text)
            if parts[-1] == '->':
                continue
        return ' '.join(parts).replace(' [ ', '[').replace('[ ', '[').replace(' ]', ']') \
            .replace('? * ', '?*').replace('* ', '*').replace('( ', '(').replace(' )', ')')

    # -- program
    def program(self):
        decls = []
        while self.peek().kind != 'eof':
            noborrow = False
            while self.peek().kind == 'hint':
                self.next()
                noborrow = True
            t = self.peek()
            if t.text == 'nocopy':
                self.next()
                d = self.object_decl()
                d.nocopy = True
                decls.append(d)
            elif t.text == 'object':
                decls.append(self.object_decl())
            elif t.text == 'func':
                d = self.func_decl()
                d.noborrow = noborrow
                decls.append(d)
            elif t.text in ('var', 'val'):
                d = self.binding()
                d.kind = 'global'
                decls.append(d)
            elif t.text == 'interface':
                decls.append(self.interface_decl())
            else:
                raise SyntaxError(f'line {t.line}: unexpected {t.text!r} at top level')
        return decls

    def interface_decl(self):
        line = self.expect('interface').line
        name = self.next().text
        self.expect('{')
        sigs = []
        while not self.eat('}'):
            self.expect('func')
            mname = self.next().text
            params = self.params()
            ret = None
            if self.eat('->'):
                ret = self.type_text()
            sigs.append((mname, params, ret))
        return Node('interface', line, name=name, sigs=sigs)

    def object_decl(self):
        line = self.expect('object').line
        name = self.next().text
        impl = None
        if self.eat('impl'):
            impl = self.next().text
        self.expect('{')
        fields, methods = [], []
        while not self.eat('}'):
            noborrow = False
            while self.peek().kind == 'hint':
                self.next()
                noborrow = True
            t = self.peek()
            if t.text in ('val', 'var'):
                self.next()
                fname = self.next().text
                self.expect(':')
                fields.append((fname, self.type_text(), t.text))
            elif t.text == 'init':
                mline = self.next().line
                params = self.params()
                body = self.block()
                methods.append(Node('func', mline, name='init', params=params, ret=None,
                                    body=body, noborrow=noborrow, owner=name))
            else:
                self.eat('readonly')
                m = self.func_decl()
                m.owner = name
                m.noborrow = noborrow
                methods.append(m)
        return Node('object', line, name=name, fields=fields, methods=methods, nocopy=False,
                    impl=impl)

    def params(self):
        self.expect('(')
        ps = []
        while not self.eat(')'):
            mut = bool(self.eat('var'))
            pname = self.next().text
            self.expect(':')
            ps.append((pname, self.type_text(), mut))
            self.eat(',')
        return ps

    def func_decl(self):
        line = self.expect('func').line
        name = self.next().text
        generics = []
        if self.eat('['):
            while not self.eat(']'):
                generics.append(self.next().text)
                self.eat(',')
        params = self.params()
        ret = None
        if self.eat('->'):
            ret = self.type_text()
        body = self.block()
        return Node('func', line, name=name, params=params, ret=ret, body=body,
                    noborrow=False, owner=None, generics=generics)

    # -- statements
    def block(self):
        line = self.expect('{').line
        stmts = []
        while not self.eat('}'):
            stmts.append(self.statement())
        end = self.toks[self.i - 1].line
        return Node('block', line, stmts=stmts, end=end)

    def binding(self):
        t = self.next()
        name = self.next().text
        typ = None
        if self.eat(':'):
            typ = self.type_text()
        init = None
        if self.eat('='):
            init = self.expr()
        return Node('decl', t.line, mut=t.text == 'var', name=name, type=typ, init=init)

    def statement(self):
        t = self.peek()
        if t.text in ('val', 'var'):
            return self.binding()
        if t.text == '{':
            return self.block()
        if t.text == 'if':
            return self.if_stmt()
        if t.text == 'for':
            line = self.next().line
            var = self.next().text
            self.expect('in')
            it = self.expr()
            body = self.block()
            return Node('for', line, var=var, iter=it, body=body)
        if t.text == 'while':
            line = self.next().line
            cond = self.expr()
            body = self.block()
            return Node('while', line, cond=cond, body=body)
        if t.text == 'return':
            line = self.next().line
            value = None
            if not self.at('}') and not self.newline_before_next():
                value = self.expr()
            return Node('return', line, value=value)
        if t.text == 'defer':
            line = self.next().line
            return Node('defer', line, stmt=self.statement())
        if t.text == 'free':
            line = self.next().line
            return Node('free', line, target=self.expr())
        if t.text in ('break', 'continue'):
            return Node(self.next().text, t.line)
        e = self.expr()
        if self.peek().text in ('=', '+=', '-=', '*='):
            op = self.next().text
            value = self.expr()
            return Node('assign', t.line, target=e, op=op, value=value)
        return Node('expr', t.line, expr=e)

    def if_stmt(self):
        line = self.expect('if').line
        cond = self.expr()
        then = self.block()
        other = None
        if self.eat('else'):
            other = self.if_stmt() if self.at('if') else self.block()
        return Node('if', line, cond=cond, then=then, other=other)

    # -- expressions
    PREC = {'or': 1, 'and': 2, '==': 3, '!=': 3, '<': 4, '>': 4, '<=': 4, '>=': 4,
            '+': 5, '-': 5, '*': 6, '/': 6, '%': 6}

    def expr(self, prec=0):
        left = self.unary()
        while True:
            t = self.peek()
            p = self.PREC.get(t.text)
            if p is None or p <= prec:
                return left
            self.next()
            right = self.expr(p)
            left = Node('bin', t.line, op=t.text, left=left, right=right)

    def unary(self):
        t = self.peek()
        if t.text == 'not':
            self.next()
            return Node('not', t.line, value=self.unary())
        if t.text == '-':
            self.next()
            return Node('neg', t.line, value=self.unary())
        if t.text == 'await':
            self.next()
            return Node('await', t.line, value=self.unary())
        if t.text == 'heap':
            self.next()
            arena = None
            if self.at('('):
                self.expect('(')
                self.expect('in')
                self.expect(':')
                arena = self.expr()
                self.expect(')')
            return Node('heap', t.line, value=self.unary(), arena=arena)
        if t.text == 'shared':
            self.next()
            return Node('shared', t.line, value=self.unary())
        return self.postfix(self.primary())

    def postfix(self, e):
        while True:
            t = self.peek()
            if t.text == '.':
                self.next()
                name = self.next().text
                e = Node('field', t.line, obj=e, name=name)
            elif t.text == '(' and not self.newline_before_next():
                args = self.args()
                e = Node('call', t.line, fn=e, args=args)
            elif t.text == '[' and not self.newline_before_next():
                self.next()
                idx = self.expr()
                self.expect(']')
                e = Node('index', t.line, obj=e, index=idx)
            elif t.text == '?':
                self.next()
            else:
                return e

    def args(self):
        self.expect('(')
        args = []
        while not self.eat(')'):
            if self.peek().kind == 'name' and self.at(':', 1):
                self.next()
                self.next()
            args.append(self.expr())
            self.eat(',')
        return args

    def primary(self):
        t = self.next()
        if t.kind == 'num':
            return Node('int', t.line, value=int(t.text))
        if t.kind == 'str':
            return self.string(t)
        if t.text in ('true', 'false'):
            return Node('bool', t.line, value=t.text == 'true')
        if t.text == 'null':
            return Node('null', t.line)
        if t.text == '(':
            e = self.expr()
            self.expect(')')
            return e
        if t.text == '[':
            items = []
            while not self.eat(']'):
                items.append(self.expr())
                self.eat(',')
            return Node('list', t.line, items=items)
        if t.text == 'func':
            params = []
            self.expect('(')
            while not self.eat(')'):
                pname = self.next().text
                self.expect(':')
                params.append((pname, self.type_text(), False))
                self.eat(',')
            ret = None
            if self.eat('->'):
                ret = self.type_text()
            body = self.block()
            return Node('lambda', t.line, params=params, ret=ret, body=body)
        if t.text == 'spawn':
            self.args()
            body = self.block()
            return Node('spawn', t.line, body=body)
        if t.kind in ('name',) or t.text in ('self',):
            return Node('name', t.line, name=t.text)
        raise SyntaxError(f'line {t.line}: unexpected {t.text!r}')

    def string(self, t):
        """A string literal; its interpolations parsed as expressions."""
        text = t.text[1:-1]
        parts = []
        i = 0
        while i < len(text):
            if text[i] == '{':
                depth, j = 1, i + 1
                while depth:
                    if text[j] == '{':
                        depth += 1
                    elif text[j] == '}':
                        depth -= 1
                    j += 1
                sub = Parser(text[i + 1:j - 1])
                for tok in sub.toks:
                    tok.line = t.line
                parts.append(sub.expr())
                i = j
            else:
                i += 1
        return Node('str', t.line, parts=parts)


def name_receivers(decls):
    """`T.m(x, a)` is the call `x.m(a)` (manual 5.4, #3635): the receiver is
    the first argument. T is an object the program declares and m one of its
    methods; the calls are turned in place."""
    methods = {d.name: {m.name for m in d.methods} - {'init'} for d in decls if d.kind == 'object'}
    todo = list(decls)
    while todo:
        n = todo.pop()
        if isinstance(n, (list, tuple)):
            todo.extend(n)
        elif isinstance(n, Node):
            if (n.kind == 'call' and n.args and n.fn.kind == 'field' and n.fn.obj.kind == 'name' and
                    n.fn.name in methods.get(n.fn.obj.name, ())):
                n.fn.obj, n.args = n.args[0], n.args[1:]
            todo.extend(n.__dict__.values())
    return decls


def parse(src):
    return name_receivers(Parser(src).program())




# ---------------------------------------------------------------- programs

def strip_type(t):
    return (t or '').replace(' ', '')


class Program:
    """The declarations of a program by name."""

    def __init__(self, decls):
        self.objects, self.funcs, self.globals, self.interfaces = {}, {}, {}, {}
        self.units = []          # (report name, node) in declaration order
        for d in decls:
            if d.kind == 'object':
                self.objects[d.name] = d
                for m in d.methods:
                    self.funcs[f'{d.name}.{m.name}'] = m
                    self.units.append((f'{d.name}.{m.name}', m))
            elif d.kind == 'func':
                self.funcs[d.name] = d
                self.units.append((d.name, d))
            elif d.kind == 'global':
                self.globals[d.name] = d
                self.units.append((f'global {d.name}', d))
            elif d.kind == 'interface':
                self.interfaces[d.name] = d

    def holds_pointer(self, t, seen=()):
        """Whether a value of type t can hold a checked pointer."""
        t = strip_type(t)
        if t.startswith('?'):
            t = t[1:]
        if not t or t.startswith('shared') or t.startswith('Task'):
            return False
        if t.startswith('*') or t.startswith('func'):
            return True
        if t.startswith('['):
            return self.holds_pointer(t[1:-1], seen)
        o = self.objects.get(t.split('[')[0])
        if o and o.name not in seen:
            return any(self.holds_pointer(ft, seen + (o.name,)) for _, ft, _ in o.fields)
        return False

    def global_type(self, g):
        if g.type:
            return strip_type(g.type)
        if g.init is not None and g.init.kind == 'call' and g.init.fn.kind == 'name':
            return g.init.fn.name
        return None

    def follows_handles(self):
        """In a program with a `main`, what is read and written through
        handles and pointers is looked at only when a global can have a
        second name: a handle or a pointer, something that holds one, or a
        `var` that a pointer may be taken of."""
        def matters(g):
            t = self.global_type(g)
            if t is None or self.holds_pointer(t) or 'shared' in t:
                return t is not None
            return g.mut and self.kind_of(t) in ('value', 'list')
        return 'main' not in self.funcs or any(matters(g) for g in self.globals.values())

    def kind_of(self, t):
        """What the model follows in a binding of type t."""
        t = strip_type(t)
        if t.startswith('?'):
            t = t[1:]
        if not t:
            return 'scalar'
        if t.startswith('*'):
            return 'ptr'
        if t.startswith('func'):
            return 'func'
        if t.startswith('[Task'):
            return 'tasks'
        if t.startswith('['):
            return 'list'
        if t.startswith('shared'):
            return 'shared'
        if t.startswith('Task'):
            return 'task'
        if t.startswith('Box'):
            return 'box'
        if t == 'Arena':
            return 'arena'
        if t.split('[')[0] in self.objects:
            return 'value'
        if t in self.interfaces:
            return 'iface'
        return 'scalar'

    def field_type(self, obj, name):
        o = self.objects.get(obj)
        for fname, t, _ in (o.fields if o else ()):
            if fname == name:
                return strip_type(t)
        return None


class Outside(Exception):
    """A construct the model states no rule for: the program is not
    compared (`model_outside`)."""


# The families of pf_borrow.py the model covers.
FAMILIES = ('life', 'iter', 'consume')

# Codes of the rules (manual 6.9): B1, B2, B3, B4; B5 for a vouched body.
B1, B2, B3, B4, B5 = 'E0376', 'E0375', 'E0377', 'E0378', 'E0374'


# ---------------------------------------------------------------- summaries

class ParamFacts:
    def __init__(self, name, pointer):
        self.name = name
        self.pointer = pointer     # a pointer parameter: what it carries is a pointer
        self.to_result = False
        self.to_param = set()      # names
        self.amp = set()           # facts about the parameter's own storage ('result', name)
        self.escapes = False
        self.restructures = False
        self.resets = False
        self.releases = False
        self.consumes = False
        self.calls = False
        self.then_uses = set()
        self.writes = False
        # changed by a call that no body shows (#2453): a fact for the thread
        # rule, apart from `writes`
        self.changes = False
        # the ways through its fields to the pointers that are read
        # (`reads-within`, #3852): a fact for the thread rule as well
        self.reads = []
        self.replaces = set()
        # not in the text: a list parameter the function iterates with
        # `for` while it may call a function parameter (B3 at the caller)
        self.iterated_during = set()


class Summary:
    def __init__(self, params):
        self.params = [ParamFacts(n, p) for n, p in params]
        self.shared_types = []
        self.read_globals = []
        self.written_globals = []
        self.through_globals = []  # (global, way): as `reads` of a parameter
        self.detaches = False
        self.task_fields = set()
        # not in the text: the elements of a list parameter whose task
        # handle the function ends on every way out, as (parameter, index),
        # the index an integer literal or a value parameter (6.9.3)
        self.takes = []

    def param(self, name):
        for p in self.params:
            if p.name == name:
                return p
        return None

    def index(self, name):
        for i, p in enumerate(self.params):
            if p.name == name:
                return i
        return -1

    def read_global(self, g):
        if g not in self.read_globals:
            self.read_globals.append(g)

    def write_global(self, g):
        if g not in self.written_globals:
            self.written_globals.append(g)

    def shared_type(self, t):
        if t not in self.shared_types:
            self.shared_types.append(t)

    def text(self):
        items = []
        names = [p.name for p in self.params]
        for p in self.params:
            amp = lambda fact: '&' if (not p.pointer and fact in p.amp) else ''
            if p.to_result:
                items.append(f'{amp("result")}{p.name}>result')
            for q in names:
                if q in p.to_param:
                    items.append(f'{amp(q)}{p.name}>{q}')
            if p.escapes:
                items.append(f'escapes({p.name})')
            if p.restructures:
                items.append(f'restructures({p.name})')
            if p.resets:
                items.append(f'resets({p.name})')
            if p.releases:
                items.append(f'releases({p.name})')
            if p.consumes:
                items.append(f'consumes({p.name})')
            if p.calls:
                uses = [q for q in names if q in p.then_uses]
                items.append(f'calls({p.name}' + (': ' + ' '.join(uses) if uses else '') + ')')
            if p.writes:
                items.append(f'writes({p.name})')
            if p.changes:
                items.append(f'changes({p.name})')
            for way in p.reads:
                items.append(f'reads-within({p.name}.{way})')
            for q in names:
                if q in p.replaces:
                    items.append(f'replaces({p.name}>{q})')
        for f in sorted(self.task_fields):
            items.append(f'task-field({f})')
        for t in self.shared_types:
            items.append(f'restructures-shared({t})')
        if self.read_globals:
            items.append('globals(r: ' + ' '.join(self.read_globals) + ')')
        if self.written_globals:
            items.append('globals(w: ' + ' '.join(self.written_globals) + ')')
        if self.through_globals:
            items.append('globals(t: ' + ' '.join(f'{g}.{way}' if way else g for g, way in self.through_globals) + ')')
        if self.detaches:
            items.append('detaches')
        return ', '.join(items) or 'none'


# The built-in methods the generated programs call, as summaries of their
# receiver (manual 6.9.9, the standard library's declared summaries).
LIST_RESTRUCTURE = {'push', 'pop', 'remove', 'clear', 'insert'}


# ---------------------------------------------------------------- flow state

class State:
    """What may be true at a point of a function (see the module comment).
    Everything is a may-set, joined by union."""
    FIELDS = ('loans', 'holds', 'funcs', 'allocs', 'saves')
    SETS = ('ended', 'freed', 'untracked', 'awaited_elems', 'conditional_elems', 'running', 'lost')

    def __init__(self):
        self.loans = {}      # holder -> frozenset(origins)
        self.holds = {}      # shared handle -> frozenset(shared objects)
        self.funcs = {}      # function binding -> frozenset(lambdas)
        self.allocs = {}     # arena binding -> frozenset(origins)
        self.saves = {}      # save point binding -> (arena binding, frozenset(origins))
        self.ended = frozenset()
        self.freed = frozenset()
        self.untracked = frozenset()
        self.awaited_elems = frozenset()
        self.conditional_elems = frozenset()
        self.running = frozenset()
        self.lost = frozenset()
        # the one must-set, joined by intersection: the elements of a list
        # parameter ended on every path to here, (parameter, index)
        self.taken = frozenset()
        # also a must-set: (element key, binding uid, value) for an element a
        # call ended if the immutable binding it was given has that value
        self.qual_elems = frozenset()
        self.dead = False

    def copy(self):
        s = State()
        for f in self.FIELDS:
            setattr(s, f, dict(getattr(self, f)))
        for f in self.SETS + ('taken', 'qual_elems', 'dead'):
            setattr(s, f, getattr(self, f))
        return s

    def key(self):
        return tuple(tuple(sorted(getattr(self, f).items(), key=repr)) for f in self.FIELDS) + \
            tuple(getattr(self, f) for f in self.SETS) + (self.taken, self.qual_elems, self.dead)

    @staticmethod
    def join(a, b):
        if a.dead:
            return b.copy()
        if b.dead:
            return a.copy()
        s = State()
        for f in ('loans', 'funcs', 'allocs'):
            da, db = getattr(a, f), getattr(b, f)
            setattr(s, f, {k: da.get(k, frozenset()) | db.get(k, frozenset())
                           for k in set(da) | set(db)})
        s.saves = dict(a.saves)
        for k, (ar, objs) in b.saves.items():
            if k in s.saves:
                s.saves[k] = (ar, s.saves[k][1] | objs)
            else:
                s.saves[k] = (ar, objs)
        for f in State.SETS:
            setattr(s, f, getattr(a, f) | getattr(b, f))
        s.conditional_elems = (a.awaited_elems | a.conditional_elems) & (b.awaited_elems | b.conditional_elems)
        s.taken = a.taken & b.taken
        s.qual_elems = a.qual_elems & b.qual_elems
        # a handle that holds different objects on two paths: the object's
        # last holder is uncertain, and its release is no longer followed
        # (6.9.12). An object released on one of the paths stays ended: what
        # borrowed from it may be used after the release (6.9.5). The
        # conditions of a path are followed by running each path by itself
        # (Model.paths).
        uncertain = set()
        for k in set(a.holds) | set(b.holds):
            ha, hb = a.holds.get(k, frozenset()), b.holds.get(k, frozenset())
            if ha != hb:
                uncertain |= ha ^ hb
            s.holds[k] = ha | hb
        if uncertain:
            s.untracked = s.untracked | uncertain
        return s


class Bind:
    __slots__ = ('uid', 'name', 'kind', 'type', 'param', 'glob', 'mut', 'line', 'way', 'views')

    def __init__(self, uid, name, kind, typ, line, param=False, glob=False, mut=False):
        self.uid, self.name, self.kind, self.type, self.line = uid, name, kind, typ, line
        self.param, self.glob, self.mut = param, glob, mut
        self.way = None      # of a `val`: the place it was read from (way_to)
        self.views = None    # of a view: the global it was taken of

    def __repr__(self):
        return f'<{self.kind} {self.name}>'


class Scope:
    def __init__(self, parent=None, lam=None):
        self.parent = parent
        self.vars = {}
        self.decls = []
        self.defers = []
        self.lam = lam       # the lambda or task body this scope starts

    def find(self, name):
        s = self
        while s:
            if name in s.vars:
                return s.vars[name]
            s = s.parent
        return None


class Lam:
    """A lambda value: its node and the scope it was written in."""
    __slots__ = ('node', 'scope')

    def __init__(self, node, scope):
        self.node, self.scope = node, scope

    def __hash__(self):
        return id(self.node)

    def __eq__(self, other):
        return isinstance(other, Lam) and other.node is self.node

    def __repr__(self):
        return f'<lambda@{self.node.line}>'


class FuncRef:
    """A named function used as a value: a call of it is checked against
    its summary."""
    __slots__ = ('name', 'scope')

    def __init__(self, name, scope):
        self.name, self.scope = name, scope

    def __hash__(self):
        return hash(self.name)

    def __eq__(self, other):
        return isinstance(other, FuncRef) and other.name == self.name


def home_of(scope):
    """The lambda or task body a scope is in, None for the function's."""
    s = scope
    while s:
        if s.lam is not None:
            return s.lam.node
        s = s.parent
    return None


def version_vars(fn):
    """Gives each value of a `var` that an `if` tests a name of its own, so
    that the conditions of a path over it are as fixed as over a `val`
    (#3387): the assignment `x = e` becomes the declaration of `x#2`, which
    the statements after it mention. Done for a `var` that only assignments
    change: it is only read by operators, conditions and texts, outside
    closures and `defer`. One that is assigned in another block than the
    one that declares it is left, and named in `fn.unversioned`: the model
    does not say what is known of it where the blocks meet."""
    decls, blocks, tested, bad, assigned = {}, {}, set(), set(), {}

    def seen(e, ok, closed):
        if isinstance(e, Node) and e.kind == 'name':
            if not ok or closed:
                bad.add(e.name)
        else:
            walk(e, closed, None)

    def walk(n, closed, block):
        if isinstance(n, (list, tuple)):
            for v in n:
                seen(v, False, closed)
            return
        if not isinstance(n, Node):
            return
        k = n.kind
        if k == 'block':
            for x in n.stmts:
                walk(x, closed, n)
            return
        if k == 'decl':
            decls.setdefault(n.name, []).append(n)
            blocks[n.name] = block
        if k == 'for':
            decls.setdefault(n.var, []).append(n)
        if k == 'assign' and n.target.kind == 'name':
            assigned.setdefault(n.target.name, []).append((n, block))
        if k == 'if':
            tested.update(names_in(n.cond))
        closed = closed or k in ('lambda', 'spawn', 'defer')
        reads = {'assign': ('target',), 'bin': ('left', 'right'), 'not': ('value',), 'neg': ('value',),
                 'if': ('cond',), 'while': ('cond',)}.get(k, ())
        for key, v in n.__dict__.items():
            if key in ('kind', 'line'):
                continue
            if k == 'str' and key == 'parts':
                for x in v:
                    seen(x, True, closed)
            elif isinstance(v, Node) and v.kind == 'block':
                walk(v, closed, None)
            else:
                seen(v, key in reads, closed)

    walk(fn.body, False, None)
    fn.unversioned = set()
    params = {p[0] for p in fn.params}
    for name in sorted(tested):
        ds = decls.get(name, [])
        if name in params or name in bad or len(ds) != 1 or ds[0].kind != 'decl' or not ds[0].mut:
            continue
        home = blocks[name]
        if home is None or any(b is not home for _, b in assigned.get(name, [])):
            fn.unversioned.add(name)
            continue
        ds[0].mut = False
        now = name
        after = False
        for i, st in enumerate(home.stmts):
            if st is ds[0]:
                after = True
                continue
            if not after:
                continue
            change = st.kind == 'assign' and st.target.kind == 'name' and st.target.name == name
            for x in walk_nodes(st.value if change else st):
                if x.kind == 'name' and x.name == name:
                    x.name = now
            if change:
                value = st.value if st.op == '=' else Node('bin', st.line, op=st.op[0], right=st.value,
                                                           left=Node('name', st.line, name=now))
                now = f'{name}#{i}'
                home.stmts[i] = Node('decl', st.line, mut=False, name=now, type=ds[0].type, init=value)


def names_in(node, out=None):
    """The names an expression or statement mentions."""
    if out is None:
        out = set()
    if isinstance(node, Node):
        if node.kind == 'name':
            out.add(node.name)
        for k, v in node.__dict__.items():
            if k in ('kind', 'line'):
                continue
            names_in(v, out)
    elif isinstance(node, (list, tuple)):
        for v in node:
            names_in(v, out)
    return out


def expr_text(e):
    if e.kind == 'name':
        return e.name
    if e.kind == 'int':
        return str(e.value)
    if e.kind == 'field':
        return expr_text(e.obj) + '.' + e.name
    if e.kind == 'bin':
        return f'({expr_text(e.left)}{e.op}{expr_text(e.right)})'
    if e.kind == 'call':
        return expr_text(e.fn) + '(' + ','.join(expr_text(a) for a in e.args) + ')'
    if e.kind == 'index':
        return expr_text(e.obj) + '[' + expr_text(e.index) + ']'
    return f'<{e.kind}>'


def atom(c):
    """(text, negated) of a condition: two ways to write one question give
    one text (the generated programs compare integers). `a != b` is not
    `a == b`, in either order, `a > b` is `b < a`, `a >= b` is not `a < b`."""
    if c.kind != 'bin' or c.op not in ('==', '!=', '<', '>', '<=', '>='):
        return expr_text(c), False
    left, right = expr_text(c.left), expr_text(c.right)
    if c.op in ('==', '!='):
        left, right = sorted((left, right))
        return f'({left}=={right})', c.op == '!='
    if c.op in ('>', '<='):
        left, right = right, left
    return f'({left}<{right})', c.op in ('>=', '<=')


# ---------------------------------------------------------------- analysis

class Analysis:
    """One function: its violations of the rules and its summary."""

    def __init__(self, model, name, node):
        self.m = model
        self.prog = model.prog
        self.name = name
        self.node = node
        self.entry_truth = None
        # the conditions of the path being run: atom -> its value (paths)
        self.truth = {}
        self.turn_atoms = {}     # loop -> the atoms each of its turns decides
        self.violations = {}     # (line, code) -> message
        self.pins = []           # (place, line, what): lists that may not change now
        self.after = []          # what runs after the current point (then_uses)
        self.returns = []        # states at `return`, per lambda or function
        self.uid = 0
        self.task_body = 0
        self.moved_tasks = False
        # list parameters whose value goes somewhere the model does not
        # follow: no element of them is listed as taken
        self.take_opaque = set()
        self.take_quiet = set()  # mentions that neither refill nor hand on
        self.task_home = {}      # task handle -> the body its spawn is written in
        self.held_at_return = set()
        owner = getattr(node, 'owner', None)
        params = []
        self.param_binds = []
        if owner:
            params.append(('self', False))
            self.param_binds.append(Bind(('p', 'self'), 'self', 'value', owner, node.line,
                                         param=True, mut=True))
        for pname, ptype, mut in node.params:
            kind = self.prog.kind_of(ptype)
            params.append((pname, kind == 'ptr'))
            self.param_binds.append(Bind(('p', pname), pname, kind, strip_type(ptype),
                                         node.line, param=True, mut=mut))
        self.summary = Summary(params)
        self.init = node.name == 'init'

    # -- the conditions of a path
    def path_atoms(self):
        """{loop or None: atoms}: the conditions tested by an `if` of the
        body (not of a closure's) whose value cannot change while their
        names are in scope, by the innermost loop that declares one of the
        names: a turn of it asks a new question. `not`, `and` and `or` are
        taken apart."""
        fixed, declared, atoms = {}, {}, {}

        def declare(name, loops, mut):
            declared[name] = declared.get(name, 0) + 1
            if not mut:
                fixed[name] = loops

        def split(c):
            while c.kind == 'not':
                c = c.value
            if c.kind == 'bin' and c.op in ('and', 'or'):
                return split(c.left) + split(c.right)
            return [c]

        def plain(e):
            return e.kind == 'int' or (e.kind == 'name' and e.name in fixed) or \
                (e.kind == 'bin' and plain(e.left) and plain(e.right))

        def walk(n, loops, closure):
            if isinstance(n, (list, tuple)):
                for v in n:
                    walk(v, loops, closure)
                return
            if not isinstance(n, Node):
                return
            if n.kind == 'decl':
                walk(n.init, loops, closure)
                declare(n.name, loops, n.mut)
                return
            if n.kind == 'for':
                walk(n.iter, loops, closure)
                loops = loops + (n,)
                declare(n.var, loops, False)
                walk(n.body, loops, closure)
                return
            if n.kind == 'while':
                loops = loops + (n,)
            if n.kind == 'if' and not closure:
                for c in split(n.cond):
                    if names_in(c) and plain(c):
                        atoms.setdefault(atom(c)[0], names_in(c))
            closure = closure or n.kind in ('lambda', 'spawn')
            for k, v in n.__dict__.items():
                if k not in ('kind', 'line'):
                    walk(v, loops, closure)

        for name, _, mut in self.node.params:
            declare(name, (), mut)
        walk(self.node.body, (), False)
        out = {}
        for text, names in sorted(atoms.items()):
            if any(declared[n] != 1 for n in names):
                continue
            loops = max((fixed[n] for n in names), key=len)
            out.setdefault(id(loops[-1]) if loops else None, []).append(text)
        return {k: v for k, v in out.items() if len(v) <= 4}

    def decide(self, c):
        """The value of a condition on this path, None when it is not known."""
        if c.kind == 'not':
            v = self.decide(c.value)
            return None if v is None else not v
        if c.kind == 'bin' and c.op in ('and', 'or'):
            sides = (self.decide(c.left), self.decide(c.right))
            stop = c.op == 'or'
            return stop if stop in sides else None if None in sides else not stop
        text, negated = atom(c)
        v = self.truth.get(text)
        return None if v is None else v != negated

    # -- reporting
    def violate(self, line, code, msg, known=None):
        """A violation; `known` names a listed difference with the checker
        (KNOWN) that is the only reason for it."""
        old = self.violations.get((line, code))
        if old is None or (old[1] is not None and known is None):
            self.violations[(line, code)] = (msg, known)

    # -- places: (holder, field, ...) where holder is a binding uid or ('g', name)
    def bind_of(self, e, scope):
        if e.kind == 'name':
            b = scope.find(e.name)
            if b is None and e.name in self.prog.globals:
                return self.m.global_bind(e.name)
            return b
        return None

    def place_of(self, e, scope):
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            return (b.uid,) if b else None
        if e.kind == 'field':
            p = self.place_of(e.obj, scope)
            return p + (e.name,) if p else None
        return None

    def root_bind(self, e, scope):
        while e.kind in ('field', 'index'):
            e = e.obj
        return self.bind_of(e, scope)

    def way_to(self, e, scope):
        """The parameter or the global a place starts at, and the fields from
        there to it; a `val` stands for the place it was read from. None: some
        other value."""
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            return None if b is None else (b, []) if b.param or b.glob else b.way
        if e.kind == 'field':
            at = self.way_to(e.obj, scope)
            return at and (at[0], at[1] + [e.name])
        return None

    def reads_through(self, at):
        """What the pointer at the end of that way points to is read. The
        pointer that is itself the parameter or the global is no fact: the
        rule has it from the type."""
        if at is None or not at[1] or not self.prog.follows_handles():
            return
        b, way = at[0], '.'.join(at[1])
        if b.glob:
            if (b.name, way) not in self.summary.through_globals:
                self.summary.through_globals.append((b.name, way))
        elif b.param:
            p = self.summary.param(b.name)
            if way not in p.reads:
                p.reads.append(way)

    def points_to(self, e, scope):
        """A pointer given to a call is taken to be read through there. The
        pointer to a global, or to a part of it (`hold(gxs[1])`), is
        another name for the global."""
        if self.type_of(e, scope).startswith(('*', '?*')):
            self.reads_through(self.way_to(e, scope))
            return
        self.renamed_read(self.root_bind(e, scope) if e.kind in ('name', 'field', 'index') else None)

    def renamed_read(self, b):
        """The global is read under another name: by a pointer to a part of it,
        or by a view of it."""
        if b is not None and b.glob and self.prog.follows_handles() and \
                (b.name, '') not in self.summary.through_globals:
            self.summary.through_globals.append((b.name, ''))

    def type_of(self, e, scope):
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            return b.type if b else ''
        if e.kind == 'field':
            t = strip_type(self.type_of(e.obj, scope)).lstrip('?*')
            if t.startswith('shared'):
                t = t[len('shared'):]
            return self.prog.field_type(t, e.name) or ''
        if e.kind == 'index':
            t = strip_type(self.type_of(e.obj, scope))
            return t[1:-1] if t.startswith('[') else ''
        if e.kind == 'call':
            f = e.fn
            if f.kind == 'name':
                if f.name in self.prog.objects:
                    return f.name
                fn = self.prog.funcs.get(f.name)
                if fn:
                    return strip_type(fn.ret)
                if f.name == 'Arena':
                    return 'Arena'
                if f.name == 'Box':
                    return 'Box[' + self.type_of(e.args[0], scope) + ']'
                b = self.bind_of(f, scope)
                if b and b.kind == 'func':
                    t = b.type or ''
                    return t.split('->', 1)[1] if '->' in t else ''
                return ''
            if f.kind == 'field':
                rt = strip_type(self.type_of(f.obj, scope)).lstrip('?*')
                if rt.startswith('[') and f.name in ('pop', 'remove'):
                    return rt[1:-1]
                if rt.startswith('[') and f.name == 'view':
                    return 'view' + rt
                if rt == 'Arena' and f.name == 'save':
                    return 'ArenaSave'
                if rt.startswith('shared') and f.name == 'weak':
                    return 'weak' + rt[len('shared'):]
                if rt.startswith('weak') and f.name == 'shared':
                    return '?shared' + rt[len('weak'):]
                if rt.startswith('Box') and f.name == 'unwrap':
                    return '*' + rt[4:-1]
                if rt.startswith('Task') and f.name == 'take':
                    return rt
                fn = self.prog.funcs.get(f'{rt}.{f.name}')
                if fn:
                    return strip_type(fn.ret)
            return ''
        if e.kind == 'heap':
            return '*' + self.type_of(e.value, scope)
        if e.kind == 'shared':
            return 'shared' + self.type_of(e.value, scope)
        if e.kind == 'lambda':
            return 'func'
        if e.kind == 'spawn':
            return 'Task[Int]'
        if e.kind == 'await':
            return 'Int'
        if e.kind == 'list':
            return '[' + (self.type_of(e.items[0], scope) if e.items else '') + ']'
        if e.kind == 'int':
            return 'Int'
        return ''

    # -- uses
    def use(self, st, b, line, deref=True):
        """A read of what binding b holds (B1), or of b itself once freed
        or consumed (B2)."""
        if b is None:
            return
        if b.uid in st.freed:
            self.violate(line, B2, f'`{b.name}` is used after it was freed or consumed')
            return
        ended = st.loans.get(b.uid, frozenset()) & st.ended if deref else frozenset()
        if ended:
            self.violate(line, B1, f'`{b.name}` is used after what it borrows from ended')

    # -- what an expression carries
    def addr(self, e, st, scope, line):
        """The storage a pointer to place e points to."""
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            if b is None:
                return frozenset()
            if b.kind == 'value':
                if b.param:
                    return frozenset({('pstore', b.name)})
                if b.glob:
                    return frozenset({('global', b.name)})
                return frozenset({('local', b.uid)})
            return self.ev(e, st, scope)
        if e.kind == 'field':
            ot = strip_type(self.type_of(e.obj, scope))
            if ot.startswith('shared'):
                b = self.root_bind(e, scope)
                self.use(st, b, line)
                return st.holds.get(b.uid, frozenset()) if b else frozenset()
            if ot.startswith('?*') or ot.startswith('*'):
                return self.ev(e.obj, st, scope)
            return self.addr(e.obj, st, scope, line)
        if e.kind == 'index':
            lst = self.place_of(e.obj, scope)
            self.ev(e.obj, st, scope, deref=False)
            self.ev(e.index, st, scope)
            return frozenset({('elem', lst, line)})
        return self.ev(e, st, scope)

    def carry(self, e, ptype, st, scope, line, by_ref=False):
        """What an argument for a parameter of type ptype carries. An
        element of a list is lent to a pointer parameter and to one that
        takes the element in place (`var`, or a `nocopy` type); a plain
        parameter of an object type gets a copy."""
        k = self.prog.kind_of(ptype)
        o = self.prog.objects.get(strip_type(ptype))
        if k == 'ptr' or (k == 'value' and e.kind == 'index' and (by_ref or (o and o.nocopy))):
            et = strip_type(self.type_of(e, scope))
            if e.kind in ('name', 'field', 'index') and not et.startswith('*') \
                    and not et.startswith('?*') and not et.startswith('shared'):
                return self.addr(e, st, scope, line)
        c = self.ev(e, st, scope)
        if e.kind == 'call' and any(o[0] == 'elem' and o in st.ended for o in c):
            # a result passed straight on: reported at the call (6.9.5)
            self.violate(line, B1, 'the pointer this call returns points to an element '
                         'lent to that call only')
        return c

    def lambdas(self, e, st, scope):
        if e.kind == 'lambda':
            return frozenset({Lam(e, scope)})
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            if b is not None:
                return st.funcs.get(b.uid, frozenset())
            if e.name in self.prog.funcs:
                return frozenset({FuncRef(e.name, scope)})
        return frozenset()

    def ev(self, e, st, scope, deref=True):
        """Evaluates e for its effects and uses; returns what it carries."""
        k = e.kind
        line = e.line
        if k == 'name':
            b = self.bind_of(e, scope)
            if b is None:
                if e.name in self.prog.funcs or e.name in self.prog.objects:
                    return frozenset()
                raise Outside(f'unknown name {e.name}')
            if b.glob:
                self.summary.read_global(b.name)
            self.renamed_read(b.views)
            if b.kind == 'task':
                # a task handle used other than by `await`: it may be passed
                # on or kept, and the task outlive the call (6.9.9)
                self.moved_tasks = True
            if b.param and b.kind == 'tasks':
                # the list may get a new task at an index taken before
                st.taken = frozenset(t for t in st.taken if t[0] != b.name)
                if id(e) not in self.take_quiet:
                    self.take_opaque.add(b.name)
            self.use(st, b, line, deref=deref)
            return st.loans.get(b.uid, frozenset())
        if k in ('int', 'bool', 'null'):
            return frozenset()
        if k == 'str':
            for p in e.parts:
                self.ev(p, st, scope)
            return frozenset()
        if k == 'bin':
            self.ev(e.left, st, scope)
            self.ev(e.right, st, scope)
            return frozenset()
        if k in ('not', 'neg'):
            self.ev(e.value, st, scope)
            return frozenset()
        if k == 'field':
            return self.ev_field(e, st, scope)
        if k == 'index':
            b = self.root_bind(e.obj, scope)
            self.ev(e.obj, st, scope, deref=False)
            self.ev(e.index, st, scope)
            if b is not None:
                self.use(st, b, line)
                return st.loans.get(b.uid, frozenset())
            return frozenset()
        if k == 'list':
            out = frozenset()
            for it in e.items:
                out |= self.ev(it, st, scope)
            return out
        if k == 'call':
            res, lent = self.call(e, st, scope)
            return res
        if k == 'heap':
            self.ev(e.value, st, scope)
            if e.arena is not None:
                a = self.bind_of(e.arena, scope)
                o = ('arena', a.uid, line)
                st.allocs[a.uid] = st.allocs.get(a.uid, frozenset()) | {o}
                self.renew(o, st)
                return frozenset({o})
            o = ('heap', line)
            self.renew(o, st)
            return frozenset({o})
        if k == 'shared':
            self.ev(e.value, st, scope)
            return frozenset()
        if k == 'lambda':
            return self.capture(e, st, scope)
        if k == 'spawn':
            self.run_task(e, st, scope)
            return frozenset()
        if k == 'await':
            self.consume_task(e.value, st, scope, line)
            return frozenset()
        raise Outside(f'expression {k}')

    def capture(self, e, st, scope):
        """What a lambda carries: what the bindings it mentions from outside
        carry. A `shared` handle it mentions is no longer followed."""
        out = frozenset()
        inner = {p[0] for p in e.params} | decl_names(e.body)
        for n in names_in(e.body) - inner:
            b = scope.find(n)
            if b is None:
                continue
            out |= st.loans.get(b.uid, frozenset())
            if b.kind == 'shared' and id(e) not in self.during_call:
                st.untracked = st.untracked | st.holds.get(b.uid, frozenset())
                st.ended = st.ended - st.untracked
        return out

    def ev_field(self, e, st, scope):
        ot = strip_type(self.type_of(e.obj, scope))
        ft = strip_type(self.type_of(e, scope))
        b = self.root_bind(e.obj, scope)
        through_pointer = ot.startswith('*') or ot.startswith('?*')
        if b is not None and b.glob:
            self.summary.read_global(b.name)
        if through_pointer:
            self.reads_through(self.way_to(e.obj, scope))
        if e.obj.kind in ('name', 'field'):
            # a field that cannot hold a pointer, read from an object held by
            # value, is not a use of what the object borrows
            if through_pointer or self.prog.holds_pointer(ft):
                self.ev(e.obj, st, scope)
            else:
                self.ev(e.obj, st, scope, deref=False)
            if b is not None and self.task_body and b.name not in self.task_locals:
                self.summary.task_fields.add(f'{ot.lstrip("?*")}.{e.name}')
            if self.prog.holds_pointer(ft) and b is not None:
                return st.loans.get(b.uid, frozenset())
            return frozenset()
        self.ev(e.obj, st, scope)
        return frozenset()

    # -- calls
    def call(self, e, st, scope):
        """A call: (what its result carries, whether that is an element
        lent to the call)."""
        f = e.fn
        line = e.line
        if f.kind == 'name':
            n = f.name
            if n in ('println', 'print', 'range'):
                for a in e.args:
                    self.ev(a, st, scope)
                return frozenset(), False
            if n == 'Arena':
                return frozenset(), False
            if n == 'Box':
                for a in e.args:
                    self.ev(a, st, scope)
                return frozenset(), False
            if n in self.prog.objects:
                return self.construct(n, e.args, st, scope, line)
            if n in self.prog.funcs:
                fn = self.prog.funcs[n]
                return self.apply(self.m.summary(n), fn, e.args, None, st, scope, line)
            b = self.bind_of(f, scope)
            if b is not None and b.kind == 'func':
                for a in e.args:
                    self.ev(a, st, scope)
                self.use(st, b, line)
                if b.param:
                    self.calls_param(b.name, {}, line)
                    return frozenset(), False
                lams = st.funcs.get(b.uid, frozenset())
                self.run_lambdas(lams, st, len(lams) == 1, line)
                return frozenset(), False
            raise Outside(f'call of {n}')
        if f.kind == 'field':
            return self.method_call(e, st, scope)
        raise Outside('call of an expression')

    def construct(self, obj, args, st, scope, line):
        o = self.prog.objects[obj]
        init = self.prog.funcs.get(f'{obj}.init')
        if init is not None:
            return self.apply(self.m.summary(f'{obj}.init'), init, args, None, st, scope, line,
                              receiver=None)
        out = frozenset()
        for (fname, ftype, _), a in zip(o.fields, args):
            c = self.carry(a, ftype, st, scope, line)
            if self.prog.holds_pointer(ftype):
                out |= c
        lent = any(o[0] == 'elem' for o in out)
        self.end_lent(out, st)
        return out, False if not lent else True

    def end_lent(self, origins, st):
        lent = frozenset(o for o in origins if o[0] == 'elem')
        if lent:
            st.ended = st.ended | lent

    def method_call(self, e, st, scope):
        f = e.fn
        recv = f.obj
        m = f.name
        line = e.line
        rt = strip_type(self.type_of(recv, scope))
        base = rt.lstrip('?*')
        place = self.place_of(recv, scope)
        rb = self.root_bind(recv, scope)
        if base.startswith('['):
            # a list
            if m == 'len':
                # a use of the list, whatever storage it borrows from; it
                # puts no task back in an element
                taken = st.taken
                self.take_quiet.add(id(recv))
                self.ev(recv, st, scope)
                st.taken = taken
                return frozenset(), False
            if m == 'view':
                self.ev(recv, st, scope, deref=False)
                return frozenset(), False
            if m in LIST_RESTRUCTURE:
                self.ev(recv, st, scope)
                carried = frozenset()
                for a in e.args:
                    carried |= self.carry(a, base[1:-1], st, scope, line)
                if carried and place:
                    self.store(place, carried, False, st, line, rb, at_return=True)
                self.restructure(place, rb, st, line, base[1:-1], reads=True)
                return (st.loans.get(rb.uid, frozenset()) if rb else frozenset()), False
            raise Outside(f'list method {m}')
        if base.startswith('view'):
            self.ev(recv, st, scope)
            return frozenset(), False
        if base == 'Arena':
            self.ev(recv, st, scope, deref=False)
            if m == 'reset':
                self.reset(rb, st, None, line)
                return frozenset(), False
            if m == 'save':
                return frozenset(), False
            if m == 'restore':
                sb = self.bind_of(e.args[0], scope)
                self.reset(rb, st, sb, line)
                return frozenset(), False
            raise Outside(f'arena method {m}')
        if base.startswith('shared'):
            if m == 'weak':
                # a weak handle keeps nothing alive, and a list that holds
                # a pointer into the object is followed as any other holder
                self.ev(recv, st, scope, deref=False)
                return frozenset(), False
            raise Outside(f'shared method {m}')
        if base.startswith('weak'):
            self.ev(recv, st, scope, deref=False)
            return frozenset(), False
        if base.startswith('Task'):
            if m == 'take':
                self.consume_task(recv, st, scope, line)
                # a handle taken out of a list the function was given is
                # of a task its caller started
                rb_ = self.bind_of(recv, scope) if recv.kind == 'name' else None
                if rb_ is not None and (rb_.param or rb_.uid in self.task_home):
                    self.moved_tasks = True
                return frozenset(), False
            raise Outside(f'task method {m}')
        if base.startswith('Box'):
            self.ev(recv, st, scope, deref=False)
            if m == 'free':
                # native, neither `readonly` nor `pure`, and with no
                # declared summary: it changes its object
                b = self.root_bind(recv, scope)
                if b is not None:
                    self.change(b)
            return frozenset(), False
        key = f'{base}.{m}'
        if key in self.prog.funcs:
            return self.apply(self.m.summary(key), self.prog.funcs[key], e.args, recv, st, scope,
                              line, receiver=recv)
        raise Outside(f'method {key}')

    def apply(self, S, fn, args, recv, st, scope, line, receiver=None):
        """A call checked against the callee's summary S (manual 6.9.9)."""
        owner = getattr(fn, 'owner', None)
        exprs = ([recv] if owner else []) + list(args)
        ptypes = ([owner] if owner else []) + [pt for _, pt, _ in fn.params]
        muts = ([True] if owner else []) + [mut for _, _, mut in fn.params]
        if len(exprs) != len(S.params):
            raise Outside('argument count')
        direct = direct_store(fn)
        # the elements the callee ends in a list it is given (6.9.3): the
        # argument is a list named once in the call
        takes = []
        ended = S.takes
        # elements ended only when an immutable binding given for the entry
        # test has a value: (take, binding, value)
        quals = []
        first = fn.body.stmts[0] if fn.body and fn.body.stmts else None
        if (self.entry_truth is None and fn.ret != 'Bool' and first
                and first.kind == 'if' and first.cond.kind == 'name'):
            for name, typ, mut in fn.params:
                if name == first.cond.name and typ == 'Bool' and not mut:
                    arg = exprs[S.index(name)]
                    def specialize(truth):
                        specialized = Analysis(self.m, fn.name, fn)
                        specialized.entry_truth = truth
                        return specialized.run().summary.takes
                    if arg is not None and arg.kind == 'bool':
                        ended = specialize(arg.value)
                    elif arg is not None and arg.kind == 'name':
                        cb = self.bind_of(arg, scope)
                        if cb is not None and not cb.mut and not cb.glob:
                            on = {v: set(specialize(v)) for v in (True, False)}
                            quals = [(t, cb.uid, v) for v in (True, False)
                                     for t in sorted(on[v] - on[not v])]
                    break
        for pn, ix in list(ended) + [t for t, _, _ in quals]:
            e = exprs[S.index(pn)]
            if e is None or e.kind != 'name':
                continue
            b = self.bind_of(e, scope)
            if b is None or b.kind != 'tasks':
                continue
            if sum(1 for x in exprs if x is not None and e.name in names_in(x)) != 1:
                continue
            ie = exprs[S.index(ix)] if S.index(ix) >= 0 else None
            if S.index(ix) >= 0 and ie is None:
                continue
            conditional = (pn, ix) not in S.takes
            if conditional and ie is not None and ie.kind != 'int':
                binding = self.bind_of(ie, scope) if ie.kind == 'name' else None
                if not binding or binding.mut or binding.glob:
                    continue
            self.take_quiet.add(id(e))
            qual = next(((u, v) for t, u, v in quals if t == (pn, ix)), None)
            takes.append((b, expr_text(ie) if ie is not None else ix,
                          self.take_index(ie, scope) if ie is not None else ix, conditional, qual))
        infos = []
        for p, e, pt, mut in zip(S.params, exprs, ptypes, muts):
            if e is None:
                infos.append((frozenset(), None, None, frozenset()))
                continue
            lams = frozenset()
            if p.calls:
                lams = self.lambdas(e, st, scope)
            if direct and direct[0] == p.name and e.kind == 'name' and \
                    self.prog.kind_of(pt) == 'value':
                # the destination of a direct store is written, not read
                c = self.ev(e, st, scope, deref=False)
            else:
                c = self.carry(e, pt, st, scope, line, by_ref=mut)
            infos.append((c, self.place_of(e, scope), self.root_bind(e, scope), lams))
            if pt and strip_type(pt).startswith(('*', '?*')):
                self.points_to(e, scope)
        for b, text, own, conditional, qual in takes:
            # the call is an `await` or a `take()` of the caller's element
            key = (b.uid, text)
            if qual is not None:
                # nothing is known until a branch tests the binding
                st.qual_elems = st.qual_elems | {(key, qual[0], qual[1])}
                continue
            if key in st.awaited_elems or key in st.conditional_elems:
                self.violate(line, B2, f'`{b.name}[{text}]` was already awaited')
            if conditional:
                st.conditional_elems |= {key}
            else:
                st.awaited_elems |= {key}
            if b.param and own is not None:
                st.taken = st.taken | {(b.name, own)}
        names = [p.name for p in S.params]
        # what the callee does with the function arguments it calls
        for i, p in enumerate(S.params):
            if not p.calls:
                continue
            c, place, b, lams = infos[i]
            pins = []
            for j, q in enumerate(S.params):
                if q.name in p.then_uses or q.name in p.iterated_during:
                    cj, placej, bj, _ = infos[j]
                    for o in cj:
                        if o[0] == 'elem' and o[1]:
                            pins.append((o[1], line, 'lent'))
                    if q.name in p.iterated_during and placej:
                        pins.append((placej, line, 'iterated'))
            if b is not None and b.param and b.kind == 'func':
                mapped = set()
                for j, q in enumerate(S.params):
                    bj = infos[j][2]
                    if q.name in p.then_uses and bj is not None and bj.param:
                        mapped.add(bj.name)
                self.calls_param(b.name, mapped, line)
                for j, q in enumerate(S.params):
                    bj = infos[j][2]
                    if q.name in p.iterated_during and bj is not None and bj.param:
                        self.summary.param(b.name).iterated_during.add(bj.name)
                continue
            self.pins.extend(pins)
            try:
                self.run_lambdas(lams, st, False, line)
            finally:
                del self.pins[len(self.pins) - len(pins):]
        # what it keeps. A function whose whole body is `a.f = b` stores
        # into the one field f: when f is the only field of a that can
        # hold a pointer, the store replaces what a held
        for i, p in enumerate(S.params):
            c = infos[i][0]
            for j, q in enumerate(names):
                if q in p.to_param:
                    _, placej, bj, _ = infos[j]
                    replace = q in p.replaces
                    if direct and direct[0] == q and direct[1] == p.name:
                        dt = strip_type(ptypes[j]).lstrip('?*')
                        pf = [n for n, ty, _ in self.prog.objects[dt].fields
                              if self.prog.holds_pointer(ty)] if dt in self.prog.objects else []
                        replace = replace or pf == [direct[2]]
                    if placej is not None:
                        self.store(placej, c, replace, st, line, bj,
                                   at_return=bool(owner) and j == 0)
        for i, p in enumerate(S.params):
            c, place, b, _ = infos[i]
            if exprs[i] is None:
                continue
            if p.restructures:
                et = strip_type(self.type_of(exprs[i], scope)).lstrip('?*')
                self.restructure(place, b, st, line, et[1:-1] if et.startswith('[') else '')
            if p.resets and b is not None:
                self.reset(b, st, None, line)
            if p.releases and b is not None:
                self.release(b, st, line)
            if b is not None and b.glob and muts[i] and not (owner and i == 0):
                # a global handed to a `var` parameter counts as written,
                # whatever the summary says (6.9.8)
                self.summary.read_global(b.name)
                self.summary.write_global(b.name)
            if p.writes and b is not None and not (receiver is None and owner and i == 0):
                if b.param and not self.init:
                    self.summary.param(b.name).writes = True
                if b.glob:
                    self.summary.read_global(b.name)
                    self.summary.write_global(b.name)
            if p.changes and b is not None:
                self.change(b)
            at = self.way_to(exprs[i], scope) if p.reads else None
            for way in p.reads:
                self.reads_through(at and (at[0], at[1] + way.split('.')))
        for t in S.through_globals:
            if t not in self.summary.through_globals:
                self.summary.through_globals.append(t)
        for g in S.read_globals:
            self.summary.read_global(g)
        for g in S.written_globals:
            self.summary.write_global(g)
        for t in S.shared_types:
            self.summary.shared_type(t)
        if S.detaches:
            self.summary.detaches = True
        self.summary.task_fields |= S.task_fields
        # a list of a global changed by the callee while it is pinned here
        for pp, pline, what in self.pins:
            root = pp[0]
            if isinstance(root, tuple) and root[0] == 'g':
                gname = root[1]
                gt = strip_type(self.prog.globals[gname].type or '')
                if gname in S.written_globals or (gt.startswith('[') and gt[1:-1] in S.shared_types):
                    self.violate(line, B3, f'cannot call `{fn.name}`, which changes list `{gname}`'
                                 ', while it is in use')
        out = frozenset()
        for i, p in enumerate(S.params):
            if p.to_result:
                out |= infos[i][0]
        for c, _, _, _ in infos:
            self.end_lent(c, st)
        return out, any(o[0] == 'elem' for o in out)

    def calls_param(self, name, then_uses, line):
        p = self.summary.param(name)
        p.calls = True
        p.then_uses |= set(then_uses) | self.params_after(name)
        for lst in self.for_params:
            p.iterated_during.add(lst)

    def params_after(self, called):
        params = {p.name for p in self.summary.params} - {called}
        out = set()
        for nodes in self.after:
            out |= names_in(nodes) & params
        return out

    def run_lambdas(self, lams, st, definite, line):
        if not lams:
            return
        results = []
        for lam in lams:
            if lam in self.running:
                continue
            s = st.copy()
            if isinstance(lam, FuncRef):
                self.apply(self.m.summary(lam.name), self.prog.funcs[lam.name], [], None, s,
                           lam.scope, line)
                results.append(s)
                continue
            self.running.add(lam)
            try:
                results.append(self.run_body(lam, s))
            finally:
                self.running.discard(lam)
        if not results:
            return
        out = results[0]
        for r in results[1:]:
            out = State.join(out, r)
        if not definite:
            out = State.join(st, out)
        assign(st, out)

    def run_body(self, lam, st):
        sc = Scope(lam.scope, lam=lam)
        for p in lam.node.params if lam.node.kind == 'lambda' else ():
            b = Bind(('v', id(lam.node), p[0]), p[0], 'scalar', p[1], lam.node.line)
            sc.vars[p[0]] = b
        self.returns.append([])
        saved_after = self.after
        self.after = []
        try:
            self.exec_block(lam.node.body, st, sc, new=False)
            self.exit_scope(sc, st)
        finally:
            rets = self.returns.pop()
            self.after = saved_after
        out = st
        for r in rets:
            r.dead = False
            out = State.join(out, r) if not out.dead else r
        out.dead = False
        return out

    def run_task(self, e, st, scope):
        lam = Lam(e, scope)
        self.task_body += 1
        saved = self.task_locals
        self.task_locals = decl_names(e.body)
        try:
            s = self.run_body(lam, st.copy())
        finally:
            self.task_body -= 1
            self.task_locals = saved
        # the task's own effects on what it captured stay visible
        assign(st, State.join(s, s))

    # -- effects
    def store(self, place, origins, replace, st, line, b, at_return=False):
        if b is None:
            return
        old = st.loans.get(b.uid, frozenset())
        mine = [o for o in origins if o[0] in ('local', 'elem')]
        if b.glob:
            if any(o[0] in ('local', 'heap', 'arena') or
                   (o[0] == 'shared' and o not in st.untracked) for o in origins):
                self.violate(line, B4, f'a pointer to a local is kept in the global `{b.name}`')
            elif mine:
                self.violate(line, B1, f'a pointer to an element is kept in the global `{b.name}`')
            for o in origins:
                if o[0] in ('param', 'pstore'):
                    self.summary.param(o[1]).escapes = True
        elif b.param:
            for o in origins:
                if o[0] in ('param', 'pstore') and o[1] != b.name:
                    pf = self.summary.param(o[1])
                    pf.to_param.add(b.name)
                    if o[0] == 'pstore':
                        pf.amp.add(b.name)
            if mine and not self.init:
                if at_return:
                    # a method of the parameter itself changed it: what it
                    # holds is checked when the function returns
                    self.held_at_return.add(b)
                else:
                    self.violate(line, B1, f'a value that borrows from a local is stored in '
                                 f'what `{b.name}` points to')
        st.loans[b.uid] = frozenset(origins) if replace else old | origins

    def restructure(self, place, b, st, line, elem_type, reads=False):
        if place is None or b is None:
            return
        for pp, pline, what in self.pins:
            n = min(len(pp), len(place))
            if pp[:n] == place[:n]:
                self.violate(line, B3, f'list `{b.name}` changes while it is in use ({what})')
        if b.param and not self.init:
            self.summary.param(b.name).restructures = True
        if b.glob:
            if reads:
                self.summary.read_global(b.name)
            self.summary.shared_type(elem_type)
            self.summary.write_global(b.name)

    def reset(self, ab, st, save, line):
        if ab.param:
            self.summary.param(ab.name).resets = True
        allocs = st.allocs.get(ab.uid, frozenset())
        if save is not None and save.uid in st.saves:
            allocs = allocs - st.saves[save.uid][1]
        st.ended = st.ended | allocs

    def change(self, b):
        if b.glob:
            raise Outside('a global changed by a native method')
        if b.param and not self.init:
            self.summary.param(b.name).changes = True

    def release(self, b, st, line):
        if b.param:
            pf = self.summary.param(b.name)
            pf.releases = True
            pf.writes = True
        objs = st.holds.get(b.uid, frozenset())
        st.holds[b.uid] = frozenset()
        for o in objs:
            if o in st.untracked:
                continue
            if not any(o in hs for k, hs in st.holds.items() if k != b.uid):
                st.ended = st.ended | {o}

    def take_index(self, e, scope):
        """The index of an element a summary can name: an integer literal
        or a value parameter of the function, else None."""
        if e.kind == 'int':
            return expr_text(e)
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            if b is not None and b.param and b.kind == 'scalar' and not b.mut:
                return b.name
        return None

    def repeatable_index(self, e, names, visiting=frozenset()):
        """Integer expressions that read only the supplied bindings."""
        if e.kind == 'int':
            return True
        if e.kind == 'name':
            return e.name in names
        if e.kind == 'bin':
            return e.op in ('+', '-', '*', '/', '%') and all(
                self.repeatable_index(x, names, visiting) for x in (e.left, e.right))
        if e.kind != 'call' or e.fn.kind != 'name' or e.fn.name in visiting:
            return False
        fn = self.prog.funcs.get(e.fn.name)
        if not fn or fn.ret != 'Int' or fn.generics or any(
                mut or typ != 'Int' for _, typ, mut in fn.params):
            return False
        if len(fn.params) != len(e.args) or not all(self.repeatable_index(a, names, visiting)
                                                    for a in e.args):
            return False
        locals_ = {name for name, _, _ in fn.params}
        def pure(expr):
            return expr is not None and self.repeatable_index(expr, locals_, visiting | {fn.name})
        for i, stmt in enumerate(fn.body.stmts):
            if stmt.kind == 'return':
                return i == len(fn.body.stmts) - 1 and pure(stmt.value)
            if stmt.kind == 'decl' and not stmt.mut and pure(stmt.init):
                locals_.add(stmt.name)
            elif stmt.kind == 'if' and stmt.other is None and stmt.cond.kind == 'bin':
                c, arm = stmt.cond, stmt.then.stmts
                if not (c.op in ('==', '!=', '<', '>', '<=', '>=') and pure(c.left)
                        and pure(c.right) and len(arm) == 1 and arm[0].kind == 'return'
                        and pure(arm[0].value)):
                    return False
            else:
                return False
        return False

    def consume_task(self, e, st, scope, line):
        if e.kind == 'call':
            # the handle a call returns: nothing of this function ends
            self.ev(e, st, scope)
            return
        if e.kind == 'name':
            b = self.bind_of(e, scope)
            if b is None:
                raise Outside('await of an unknown name')
            if b.uid in st.freed:
                self.violate(line, B2, f'`{b.name}` was already awaited or taken')
            st.freed = st.freed | {b.uid}
            # an await ends the task where it is followed: in the body (of
            # the function, a lambda or a task) the spawn is written in; one
            # in a lambda runs at a time the checker does not follow
            if self.task_home.get(b.uid, 0) is home_of(scope):
                st.running = st.running - {b.uid}
            return
        if e.kind == 'index':
            b = self.root_bind(e.obj, scope)
            self.ev(e.index, st, scope)
            if e.index.kind == 'call':
                names = {n for n in names_in(e.index) if scope.find(n)}
                if not self.repeatable_index(e.index, names):
                    return
            key = (b.uid, expr_text(e.index))
            if key in st.awaited_elems or key in st.conditional_elems:
                self.violate(line, B2, f'`{expr_text(e)}` was already awaited')
            st.awaited_elems = st.awaited_elems | {key}
            own = self.take_index(e.index, scope)
            if b.param and b.kind == 'tasks' and own is not None:
                st.taken = st.taken | {(b.name, own)}
            return
        raise Outside('await of an expression')

    def forget_index(self, name, st):
        pattern = re.compile(r'\b%s\b' % re.escape(name))
        st.awaited_elems = frozenset(k for k in st.awaited_elems if not pattern.search(k[1]))
        st.conditional_elems = frozenset(k for k in st.conditional_elems if not pattern.search(k[1]))
        st.qual_elems = frozenset(q for q in st.qual_elems if not pattern.search(q[0][1]))

    # -- statements
    def exec_block(self, blk, st, scope, new=True):
        sc = Scope(scope) if new else scope
        stmts = blk.stmts
        for i, s in enumerate(stmts):
            if st.dead:
                break
            self.after.append(stmts[i + 1:])
            try:
                self.exec(s, st, sc)
            finally:
                self.after.pop()
        if new:
            self.exit_scope(sc, st)

    def exit_scope(self, sc, st):
        if st.dead:
            return
        for d in reversed(sc.defers):
            self.exec(d, st, sc)
        for b in reversed(sc.decls):
            if b.kind == 'value':
                st.ended = st.ended | {('local', b.uid)}
            elif b.kind == 'arena':
                st.ended = st.ended | st.allocs.get(b.uid, frozenset())
            elif b.kind == 'shared':
                self.release(b, st, None)

    def renew(self, o, st):
        """Storage made again at the same place of the program (a loop): the
        one that ended is renamed, what borrowed from it stays stale, and
        the new one has not ended."""
        if o in st.ended:
            prev = o + ('prev',)
            st.loans = {k: (v - {o}) | {prev} if o in v else v for k, v in st.loans.items()}
            st.ended = (st.ended - {o}) | {prev}

    def fresh(self, uid, st):
        """A declaration run again (a loop): what the previous binding was
        is renamed, and the new one starts clean."""
        self.renew(('local', uid), st)
        st.freed = st.freed - {uid}
        st.loans.pop(uid, None)
        st.holds.pop(uid, None)
        st.funcs.pop(uid, None)

    def decl_kind(self, s, scope):
        if s.type:
            return self.prog.kind_of(s.type), strip_type(s.type)
        e = s.init
        t = strip_type(self.type_of(e, scope))
        if e.kind == 'heap':
            return 'heap', t
        if e.kind == 'name':
            src = self.bind_of(e, scope)
            if src is not None and src.kind == 'heap':
                # `val c2 = c` copies the value `heap` allocated
                return 'value', t.lstrip('*')
        if e.kind == 'lambda':
            return 'func', 'func'
        if e.kind == 'spawn':
            return 'task', t
        if e.kind == 'call' and e.fn.kind == 'field' and e.fn.name == 'view':
            return 'view', t
        if t == 'ArenaSave':
            return 'save', t
        if t.startswith('weak'):
            return 'weak', t
        if t.startswith('?shared'):
            return 'shared', t[1:]
        return self.prog.kind_of(t), t

    def exec(self, s, st, scope):
        k = s.kind
        line = s.line
        if k == 'decl':
            kind, typ = self.decl_kind(s, scope)
            uid = ('d', id(s))
            b = Bind(uid, s.name, kind, typ, line, mut=s.mut)
            self.fresh(uid, st)
            init = s.init
            if init is not None and not s.mut and init.kind in ('name', 'field'):
                b.way = self.way_to(init, scope)
            if kind == 'view' and init is not None:
                b.views = self.root_bind(init.fn.obj, scope)
            if init is not None:
                if kind == 'func':
                    st.funcs[uid] = self.lambdas(init, st, scope)
                    st.loans[uid] = self.ev(init, st, scope)
                elif kind == 'shared':
                    if init.kind == 'shared':
                        self.ev(init, st, scope)
                        st.holds[uid] = frozenset({('shared', line)})
                        st.ended = st.ended - {('shared', line)}
                        if s.name in self.lambda_names:
                            st.untracked = st.untracked | {('shared', line)}
                    elif init.kind == 'name':
                        src = self.bind_of(init, scope)
                        st.holds[uid] = st.holds.get(src.uid, frozenset())
                    else:
                        self.ev(init, st, scope)
                        st.holds[uid] = frozenset()
                elif kind == 'arena':
                    self.ev(init, st, scope)
                    st.allocs[uid] = frozenset()
                elif kind == 'save':
                    ab = self.root_bind(init.fn.obj, scope)
                    self.ev(init, st, scope)
                    st.saves[uid] = (ab.uid, st.allocs.get(ab.uid, frozenset()))
                elif kind == 'task' and init.kind == 'spawn':
                    self.ev(init, st, scope)
                    if s.mut:
                        # a `var` handle may be given another task (6.9.9)
                        self.moved_tasks = True
                    # the task of an earlier turn, still running, has no
                    # handle any more: nothing can await it
                    if uid in st.running:
                        st.lost = st.lost | {uid}
                    st.running = st.running | {uid}
                    self.task_home[uid] = home_of(scope)
                elif kind == 'value' and init.kind == 'name' and \
                        getattr(self.bind_of(init, scope), 'kind', None) == 'heap':
                    self.ev(init, st, scope)
                    st.loans[uid] = frozenset()
                else:
                    st.loans[uid] = self.ev(init, st, scope)
            scope.vars[s.name] = b
            scope.decls.append(b)
            if kind == 'value':
                st.ended = st.ended - {('local', uid)}
            self.forget_index(s.name, st)
            st.qual_elems = frozenset(q for q in st.qual_elems if q[1] != uid)
            return
        if k == 'assign':
            self.assign(s, st, scope)
            return
        if k == 'expr':
            if s.expr.kind == 'spawn':
                # a spawn statement has no handle: its task is never awaited
                self.moved_tasks = True
            self.ev(s.expr, st, scope)
            return
        if k == 'block':
            self.exec_block(s, st, scope)
            return
        if k == 'if':
            self.exec_if(s, st, scope)
            return
        if k == 'for':
            self.exec_for(s, st, scope)
            return
        if k == 'while':
            self.exec_while(s, st, scope)
            return
        if k == 'return':
            if s.value is not None:
                c = self.ev(s.value, st, scope)
                for o in c:
                    if o[0] == 'param' and not self.lambda_depth(scope):
                        self.summary.param(o[1]).to_result = True
                    elif o[0] == 'pstore' and not self.lambda_depth(scope):
                        pf = self.summary.param(o[1])
                        pf.to_result = True
                        pf.amp.add('result')
                    elif o[0] in ('local', 'elem') and not self.lambda_depth(scope):
                        self.violate(line, B1, 'the result borrows from a local')
            self.returns[-1].append(st.copy())
            st.dead = True
            return
        if k == 'defer':
            scope.defers.append(s.stmt)
            return
        if k == 'free':
            b = self.bind_of(s.target, scope)
            if b is None:
                raise Outside('free of an expression')
            if b.uid in st.freed:
                self.violate(line, B2, f'`{b.name}` may already have been freed')
            st.ended = st.ended | frozenset(o for o in st.loans.get(b.uid, ()) if o[0] == 'heap')
            st.freed = st.freed | {b.uid}
            return
        raise Outside(f'statement {k}')

    def lambda_depth(self, scope):
        s = scope
        while s:
            if s.lam is not None:
                return True
            s = s.parent
        return False

    def assign(self, s, st, scope):
        line = s.line
        t = s.target
        if s.op != '=':
            self.ev(t, st, scope)
            self.ev(s.value, st, scope)
            return
        b = self.root_bind(t, scope)
        if b is None:
            raise Outside('assignment to an unknown place')
        if t.kind == 'name':
            if b.glob:
                self.summary.write_global(b.name)
            if b.kind == 'shared':
                newholds = frozenset()
                if s.value.kind == 'shared':
                    self.ev(s.value, st, scope)
                    newholds = frozenset({('shared', line)})
                    st.ended = st.ended - newholds
                elif s.value.kind == 'name':
                    newholds = st.holds.get(self.bind_of(s.value, scope).uid, frozenset())
                self.release(b, st, line)
                st.holds[b.uid] = newholds
            elif b.kind == 'func':
                st.funcs[b.uid] = self.lambdas(s.value, st, scope)
                st.loans[b.uid] = self.ev(s.value, st, scope)
                if b.param:
                    self.summary.param(b.name).writes = True
            elif b.kind in ('list', 'tasks') and s.value.kind == 'list':
                c = self.ev(s.value, st, scope)
                et = strip_type(b.type)
                self.restructure((b.uid,), b, st, line, et[1:-1] if et.startswith('[') else '')
                st.loans[b.uid] = c
            else:
                c = self.ev(s.value, st, scope)
                if b.param:
                    self.summary.param(b.name).writes = True
                self.store((b.uid,), c, True, st, line, b)
            # the binding holds something new: what was freed or consumed is
            # not reached through it any more (B2)
            st.freed = st.freed - {b.uid}
            self.forget_index(b.name, st)
            return
        if t.kind == 'field':
            place = self.place_of(t, scope)
            ft = strip_type(self.type_of(t, scope))
            if ft.startswith('['):
                c = self.ev(s.value, st, scope)
                self.restructure(place, b, st, line, ft[1:-1])
            else:
                c = self.carry(s.value, ft, st, scope, line)
            ot = strip_type(self.type_of(t.obj, scope)).lstrip('?*')
            pfields = [n for n, ty, _ in self.prog.objects[ot].fields
                       if self.prog.holds_pointer(ty)] if ot in self.prog.objects else []
            only = pfields == [t.name]
            if b.param and not self.init:
                self.summary.param(b.name).writes = True
            if b.glob:
                self.summary.read_global(b.name)
                self.summary.write_global(b.name)
            self.store(place, c, only, st, line, b)
            if only and b.param and b.name == 'self' and self.is_setter_tail(s):
                for o in c:
                    if o[0] == 'param':
                        self.summary.param(o[1]).replaces.add('self')
            return
        raise Outside('assignment target')

    def is_setter_tail(self, s):
        body = self.node.body.stmts
        return bool(body) and body[-1] is s and len(body) == 1

    def exec_if(self, s, st, scope):
        c = s.cond
        if self.entry_truth is not None and s is self.node.body.stmts[0]:
            if self.entry_truth:
                self.exec_block(s.then, st, scope)
            elif s.other is not None:
                self.exec_branch(s.other, st, scope)
            return
        if c.kind == 'bool' or (c.kind == 'name' and c.name in ('true', 'false')):
            val = c.value if c.kind == 'bool' else c.name == 'true'
            if val:
                self.exec_block(s.then, st, scope)
            elif s.other is not None:
                self.exec_branch(s.other, st, scope)
            return
        self.ev(c, st, scope)
        val = self.decide(c)
        if val is not None:
            if val:
                self.exec_block(s.then, st, scope)
            elif s.other is not None:
                self.exec_branch(s.other, st, scope)
            return
        a = st.copy()
        b = st.copy()
        # a test of a binding decides the elements a call ended under it
        test, truth = c, True
        while test.kind == 'not':
            test, truth = test.value, not truth
        tb = self.bind_of(test, scope) if test.kind == 'name' else None
        if tb is not None:
            for side, value in ((a, truth), (b, not truth)):
                for q in side.qual_elems:
                    if q[1] == tb.uid:
                        side.qual_elems = side.qual_elems - {q}
                        if q[2] == value:
                            side.conditional_elems = side.conditional_elems | {q[0]}
        self.exec_block(s.then, a, scope)
        if s.other is not None:
            self.exec_branch(s.other, b, scope)
        assign(st, State.join(a, b))

    def exec_branch(self, other, st, scope):
        if other.kind == 'if':
            self.exec_if(other, st, scope)
        else:
            self.exec_block(other, st, scope)

    def exec_for(self, s, st, scope):
        it = s.iter
        count = None
        elem_kind, elem_type, pin, loans = 'scalar', 'Int', None, frozenset()
        if it.kind == 'call' and it.fn.kind == 'name' and it.fn.name == 'range':
            self.ev(it, st, scope)
            if it.args and it.args[0].kind == 'int':
                count = it.args[0].value
        else:
            lt = strip_type(self.type_of(it, scope))
            self.ev(it, st, scope, deref=False)
            pin = self.place_of(it, scope)
            rb = self.root_bind(it, scope)
            elem_type = lt[1:-1] if lt.startswith('[') else ''
            elem_kind = self.prog.kind_of(elem_type)
            if elem_kind == 'value':
                elem_kind = 'elem'
            if rb is not None:
                loans = st.loans.get(rb.uid, frozenset())
                if rb.param:
                    self.for_params.append(rb.name)
        pins = [(pin, s.line, 'iterated')] if pin else []
        self.pins.extend(pins)
        self.after.append([s.body])
        try:
            def body(state):
                sc = Scope(scope)
                b = Bind(('d', id(s)), s.var, elem_kind, elem_type, s.line)
                sc.vars[s.var] = b
                state.loans[b.uid] = loans
                self.forget_index(s.var, state)
                self.exec_block(s.body, state, sc, new=False)
                self.exit_scope(sc, state)
                return state
            self.loop(self.each_turn(s, body), st, count)
        finally:
            self.after.pop()
            del self.pins[len(self.pins) - len(pins):]
            if pin and self.for_params and rb is not None and rb.param:
                self.for_params.pop()

    def exec_while(self, s, st, scope):
        self.after.append([s.cond, s.body])
        try:
            def body(state):
                self.ev(s.cond, state, scope)
                self.exec_block(s.body, state, scope)
                return state
            self.ev(s.cond, st, scope)
            self.loop(self.each_turn(s, body), st, None)
        finally:
            self.after.pop()

    def each_turn(self, s, body):
        """`body` for each value of the conditions a turn of loop `s`
        decides, the ends joined."""
        atoms = self.turn_atoms.get(id(s))
        if not atoms:
            return body

        def turn(state):
            out = None
            for values in assignments(atoms):
                self.truth.update(values)
                end = body(state.copy())
                out = end if out is None else State.join(out, end)
            for a in atoms:
                del self.truth[a]
            return out
        return turn

    def loop(self, body, st, count):
        """Runs a loop body to a fixed point. A literal count of 0 runs it
        never and 1 once (6.9.4: a loop with a known single iteration carries
        its final state on); the state after any other loop is joined with
        the state before it."""
        if count == 0:
            return
        cur = body(st.copy())
        if count == 1:
            assign(st, cur)
            return
        for _ in range(50):
            nxt = State.join(cur, body(cur.copy()))
            if nxt.key() == cur.key():
                break
            cur = nxt
        assign(st, State.join(st, cur))

    # -- the function
    def run(self):
        self.running = set()
        self.for_params = []
        # a `shared` handle a closure of the function mentions may have
        # another holder anywhere in it (6.9.5)
        # ... except a closure written as an argument of a function that
        # calls it and keeps it nowhere: it runs during that call only, and
        # what it does to a handle is done there (6.9.5)
        self.during_call = set()
        for n in walk_nodes(self.node.body):
            if n.kind != 'call' or n.fn.kind != 'name' or n.fn.name not in self.prog.funcs:
                continue
            if n.fn.name == self.name or n.fn.name in self.m.busy:
                continue
            S = self.m.summary(n.fn.name)
            for p, a in zip(S.params, n.args):
                if a.kind == 'lambda' and p.calls and not (p.to_result or p.to_param or p.escapes):
                    self.during_call.add(id(a))
        self.lambda_names = set()
        for n in walk_nodes(self.node.body):
            if n.kind == 'lambda' and id(n) not in self.during_call:
                self.lambda_names |= names_in(n.body)
        self.task_locals = set()
        st = State()
        scope = Scope()
        for b in self.param_binds:
            scope.vars[b.name] = b
            if b.kind == 'ptr' or (b.kind in ('value', 'list') and self.prog.holds_pointer(b.type)):
                st.loans[b.uid] = frozenset({('param', b.name)})
            if b.kind == 'arena':
                st.allocs[b.uid] = frozenset()
        self.returns.append([])
        self.exec_block(self.node.body, st, scope, new=False)
        self.exit_scope(scope, st)
        rets = self.returns.pop()
        for b in self.held_at_return:
            if any(o[0] in ('local', 'elem') for o in st.loans.get(b.uid, ())):
                self.violate(self.node.line, B1, f'the `var` parameter `{b.name}` still '
                             'borrows from a local when the function returns')
        # the elements ended on every way out, in a list parameter that
        # is used for nothing else afterwards and that no closure mentions
        outs = [r for r in rets + [st] if not r.dead]
        if outs:
            taken = frozenset.intersection(*[r.taken for r in outs])
            self.summary.takes = sorted(t for t in taken if t[0] not in self.take_opaque
                                        and t[0] not in self.lambda_names)
        # `detaches`: a task may still be running at some way out (6.9.9)
        if self.moved_tasks or any(not r.dead and (r.running or r.lost) for r in rets + [st]):
            self.summary.detaches = True
        return self


def assignments(atoms):
    """Every way to give the atoms a truth value."""
    return [dict(zip(atoms, v)) for v in itertools.product((True, False), repeat=len(atoms))]


def direct_store(fn):
    """(destination parameter, source parameter, field) when the whole body
    of fn is `dst.field = src` with both parameters."""
    stmts = fn.body.stmts
    if len(stmts) != 1 or stmts[0].kind != 'assign' or stmts[0].op != '=':
        return None
    a = stmts[0]
    if a.target.kind != 'field' or a.target.obj.kind != 'name' or a.value.kind != 'name':
        return None
    params = {p[0] for p in fn.params} | ({'self'} if getattr(fn, 'owner', None) else set())
    if a.target.obj.name in params and a.value.name in params:
        return (a.target.obj.name, a.value.name, a.target.name)
    return None


def assign(dst, src):
    for f in State.FIELDS + State.SETS + ('dead',):
        setattr(dst, f, getattr(src, f))


def decl_names(body):
    out = set()

    def walk(n):
        if isinstance(n, Node):
            if n.kind == 'decl':
                out.add(n.name)
            if n.kind == 'for':
                out.add(n.var)
            for k, v in n.__dict__.items():
                if k not in ('kind', 'line'):
                    walk(v)
        elif isinstance(n, (list, tuple)):
            for v in n:
                walk(v)
    walk(body)
    return out


# ---------------------------------------------------------------- the model

class Model:
    def __init__(self, src):
        self.prog = Program(parse(src))
        for f in self.prog.funcs.values():
            if f.body is not None:
                version_vars(f)
        self.analyses = {}
        self.busy = set()
        self.global_binds = {}
        # what only joining the paths of a function with several conditions
        # makes a violation (KNOWN `paths`)
        self.merged = {}

    def global_bind(self, name):
        b = self.global_binds.get(name)
        if b is None:
            g = self.prog.globals[name]
            t = self.prog.global_type(g)
            if t is None:
                raise Outside(f'type of global {name}')
            b = Bind(('g', name), name, self.prog.kind_of(t), t, g.line, glob=True, mut=g.mut)
            self.global_binds[name] = b
        return b

    def analysis(self, name):
        a = self.analyses.get(name)
        if a is None:
            if name in self.busy:
                raise Outside('recursion')
            self.busy.add(name)
            a = Analysis(self, name, self.prog.funcs[name]).run()
            self.busy.discard(name)
            self.analyses[name] = a
        return a

    def summary(self, name):
        return self.analysis(name).summary

    def paths(self, name):
        """The violations of a function met on some path along which its
        conditions keep their value (6.9.5): the body is run once for each
        way the conditions can come out. None when it tests none."""
        merged = self.analysis(name)
        atoms = merged.path_atoms()
        if merged.node.unversioned and merged.violations:
            raise Outside('a tested `var` that another block assigns')
        if not atoms:
            return None
        found = {}
        for values in assignments(atoms.get(None, [])):
            a = Analysis(self, name, merged.node)
            a.truth, a.turn_atoms = dict(values), atoms
            for at, why in a.run().violations.items():
                if at not in found or found[at][1] is not None:
                    found[at] = why
        if sum(len(v) for v in atoms.values()) > 1:
            self.merged[name] = sorted(set(merged.violations) - set(found))
        return found

    def results(self):
        """{report name: (stamp, summary text, sorted [(line, code)])}"""
        out = {}
        for name, node in self.prog.units:
            if node.kind == 'global':
                out[name] = ('verified', 'none', [], None)
                continue
            a = self.analysis(name)
            if node.noborrow:
                lines = [n.line for n in walk_nodes(node.body)
                         if n.kind == 'call' and n.fn.kind == 'field' and n.fn.name == 'unwrap']
                out[name] = ('vouched', a.summary.text(), [(min(lines), B5)] if lines else [], None)
                continue
            violations = self.paths(name)
            if violations is None:
                violations = a.violations
            v = sorted(violations)
            known = sorted({k for _, k in violations.values()})
            out[name] = ('unverified' if v else 'verified', a.summary.text(), v,
                         known[0] if known and None not in known else None)
        return out


def walk_nodes(n):
    if isinstance(n, Node):
        yield n
        for k, v in n.__dict__.items():
            if k not in ('kind', 'line'):
                yield from walk_nodes(v)
    elif isinstance(n, (list, tuple)):
        for v in n:
            yield from walk_nodes(v)


def model(src, merged=None):
    """The model's verdict on a program: {function: (stamp, summary,
    [(line, code)])}. Raises Outside for what it states no rule for.
    `merged` receives, per function, the violations that only joining its
    paths makes (Model.merged)."""
    merged = {} if merged is None else merged
    try:
        m = Model(src)
        out = m.results()
        merged.update(m.merged)
        return out
    except Outside:
        raise
    except (SyntaxError, KeyError, AttributeError, IndexError, TypeError) as e:
        raise Outside(f'{type(e).__name__}: {e}')


# The differences between the checker and the model that are understood:
# name -> what it is. Each is a checker behaviour the rules as written in
# the manual do not describe; docs/dev/BORROW-CHECK.md, "The reference
# model", lists them with their issues.
# An entry is `name: what the checker does`.
KNOWN = {
    'paths': 'refuses a read on a path none of whose ends reached it, in a function that '
             'tests several conditions: the checker keeps for a borrow the conditions that '
             'hold on every path that made it, the model runs each combination (#3387)',
}


def compare(result, report, merged=None):
    """Compares the model's result with the checker's `--report-borrow=json`
    report. Returns (differences, known): the differences as strings, and
    the names of the KNOWN differences that were found and set aside."""
    diffs, known = [], set()
    seen = set()
    for f in report.get('functions', []):
        if f.get('group') != 'package':
            continue
        name = f['name']
        seen.add(name)
        m = result.get(name)
        if m is None:
            diffs.append(f'{name}: not in the model')
            continue
        stamp, summary, violations, why_known = m
        why = f.get('reason') or {}
        if f['stamp'] == 'unverified' and \
                (why.get('line'), why.get('code')) in (merged or {}).get(name, ()):
            known.add('paths')
            if f.get('summary') != summary:
                diffs.append(f'{name}: summary `{f.get("summary")}`, model `{summary}`')
            continue
        if f['stamp'] != stamp:
            if f['stamp'] == 'verified' and why_known:
                known.add(why_known)
            else:
                diffs.append(f'{name}: stamp {f["stamp"]} ({why.get("code")} line '
                             f'{why.get("line")}), model {stamp} {violations[:3]}')
        elif stamp != 'verified' and (why.get('line'), why.get('code')) not in violations:
            diffs.append(f'{name}: reason {why.get("code")} line {why.get("line")}, '
                         f'model {violations[:3]}')
        theirs = f.get('summary')
        if theirs != summary:
            diffs.append(f'{name}: summary `{theirs}`, model `{summary}`')
    for name in result:
        if name not in seen:
            diffs.append(f'{name}: not in the report')
    return diffs, sorted(known)


def check(src, report_text):
    """The differential oracle for one program: ('agree' | 'known' |
    'outside' | 'disagree', details)."""
    try:
        report = json.loads(report_text)
    except ValueError:
        return 'outside', 'no report'
    try:
        merged = {}
        result = model(src, merged)
    except Outside as e:
        return 'outside', str(e)
    diffs, known = compare(result, report, merged)
    if diffs:
        return 'disagree', '\n'.join(diffs)
    if known:
        return 'known', ','.join(known)
    return 'agree', ''
