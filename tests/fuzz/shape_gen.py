"""Programs that combine data shapes with operations (shape_fuzz.py).

A program is a list of probes. Each probe picks a value type from a type
grammar (lists, maps, optionals, tuples, plain objects, objects with copy
and drop blocks, enums with payloads, interfaces, closures, `shared`,
`weak`, `shared [T]`, a generic object and a generic enum, `Box[T]`, fixed
`[T; 2]` and bounded `[T; <=3]` vectors, nested up to a small depth), then
runs one operation on values of that type (a literal, destructuring,
match, interface dispatch, copy, move, drop, push and put,
a return, a capture, defer, a field assignment) and prints them with a
show function the program declares per type. The expected text comes from
a model of the same values.

Every probe is a function of its own, called from `main`, and `main`
prints `live 0` after each: the objects with a `drop` block count their
constructions and copies in the global `made` and their drops in
`dropped`, so after a probe returns every value it made must have been
dropped exactly once. Lines starting with `#` are compared only between
builds (shape_fuzz.py, parity), not with the model.

A probe may carry ill-typed variants: the same program with one written
type (an annotation, a destructuring pattern's type, a return type, the
element type of a list that is pushed to) changed so that the value it
describes no longer has it. `ironc check` must reject each one. A probe
that copies an interface value with `copy()` gets a variant with the bare
binding instead, which must be rejected with E0328 (#1376). A binding
whose value has a part with no type of its own (`null`, `[]`, `weak null`,
`Mb.No`) that nothing else in it decides also gets a variant without its
annotation, which must be rejected with E0229 (#1208).

A program may end with one more probe, `held` (#1566): a value that holds
an interface value in an enum payload, a fixed array or a bounded vector is
given a second owner with `copy()` or `take()`, and the same statement with
the bare place is a variant that must be rejected with E0328. It is drawn
from a random stream of its own, so the other probes of a seed are the ones
the seed always had.
"""
import os
import random

# Leave out the interface method that takes a list (calibration against a
# compiler from before #1171 was fixed, where every interface failed).
NO_LISTARG = bool(os.environ.get('SF_NO_LISTARG'))

BASE = ('Int', 'String', 'Bool')
INTS = [0, 1, -1, 7, 42, -300, 65536]
STRS = ['', 'a', 'bc', 'xyz', 'q r', 'Z9']

# shape names, as the coverage report shows them
SHAPES = ('scalar', 'list', 'map', 'opt', 'tuple', 'object', 'dropobj', 'enum', 'iface',
          'closure', 'shared', 'weak', 'sharedlist', 'generic', 'hkey', 'box', 'vec',
          'bvec')
OPS = ('literal', 'destructure', 'match', 'dispatch', 'copy', 'move', 'drop', 'push',
       'return', 'capture', 'defer', 'assign', 'held', 'inplace')


# the kind of the ill-typed variant that drops the annotation of a binding
# whose value has no complete type of its own: rejected with E0229 (#1208)
UNANNOTATED = 'unannotated binding'

# the kind of the variant that copies an interface value without copy():
# rejected with E0328 (#1376)
IMPLICIT_COPY = 'implicit interface copy'


class Bail(Exception):
    pass


class Probe:
    def __init__(self, op, types, code, out, alts=()):
        self.op = op
        self.types = list(types)
        self.code = list(code)
        self.out = list(out)
        # ill-typed variants: (line index in code, replacement line, kind)
        self.alts = list(alts)
        self.name = None

    def shapes(self, g):
        s = set()
        for t in self.types:
            g.shapes_of(t, s, set())
        return s


def isbase(t):
    return t[0] in BASE


class Gen:
    def __init__(self, rng, maxdepth=3):
        self.r = rng
        self.maxdepth = maxdepth
        self.objs = {}      # name -> {'kind': 'plain'|'drop', 'fields': [(mut, type)]}
        self.enums = {}     # name -> [(variant, [types])]
        self.ifaces = {}    # name -> {'impls': [(impl, type)], 'arg': type}
        self.decls = {}     # key -> text, in insertion order
        self.shows = set()
        self.probes = []
        self.k = 0
        self.uses_generics = False
        # the random stream of the `held` probe (generate() sets it), or None
        self.held_rng = None
        # likewise the stream of the `inplace` probe
        self.inplace_rng = None

    # ------------------------------------------------------------ helpers

    def fresh(self, p):
        self.k += 1
        return f'{p}{self.k}'

    def need(self, key, text):
        if key not in self.decls:
            self.decls[key] = text.strip('\n')

    def chance(self, p):
        return self.r.random() < p

    # -------------------------------------------------------------- types

    def rand_type(self, depth=0, no_tup=False, no_opt=False, listless=False, dupable=False,
                  consumable=False, no_fn=False, prefer=None):
        """A random type. listless: holds no list or map (a tuple holding one
        cannot be taken apart where it is not made); dupable: may be copied
        implicitly (listless); consumable: an init parameter of this type
        can be stored in a field (listless, or a list, map or object, which
        have copy())."""
        r = self.r
        if dupable:
            listless = True
        for _ in range(30):
            t = self._rand_type(depth, no_tup, no_opt, listless, consumable, no_fn, prefer)
            prefer = None
            if listless and self.holds_list(t):
                continue
            if consumable and not self.consumable(t):
                continue
            return t
        return ('Int',)

    def _rand_type(self, depth, no_tup, no_opt, listless, consumable, no_fn, prefer):
        r = self.r
        if prefer is None and (depth >= self.maxdepth or r.random() < 0.2 + depth * 0.2):
            return (r.choice(BASE),)
        k = prefer or r.choice(['list', 'list', 'map', 'opt', 'opt', 'tup', 'obj', 'dobj', 'dobj',
                                'enum', 'enum', 'iface', 'iface', 'fn', 'shared', 'weak',
                                'slist', 'gbox', 'genum', 'box', 'vec', 'bvec'])
        if k == 'tup' and no_tup:
            k = 'dobj'
        if k == 'opt' and no_opt:
            k = 'gbox'
        if k == 'fn' and no_fn:
            k = 'enum'
        if k in ('list', 'map') and listless:
            k = 'slist' if k == 'list' else 'enum'
        if k == 'box' and listless:
            k = 'vec'
        if k == 'box':
            # an Int, a Bool or an object in the cell: show() reads it
            # through the cell's pointer (a scalar in an interpolation, an
            # object field by field), and a pointer is not a value of T (nor
            # a `*unchecked String` one to interpolate, E0334)
            if r.random() < 0.5:
                return ('Box', (r.choice(('Int', 'Bool')),))
            kind = 'drop' if r.random() < 0.5 else 'plain'
            return ('Box', ('Obj', self.rand_obj(kind, depth, listless=True)))
        if k in ('vec', 'bvec'):
            # (vectors are values: their elements own no list, map or Box)
            return ('Vec' if k == 'vec' else 'BVec',
                    self.rand_type(depth + 1, no_tup=True, listless=True))
        if k == 'list':
            return ('List', self.rand_type(depth + 1, no_tup=True))
        if k == 'map':
            return ('Map', self.rand_type(depth + 1, no_tup=True))
        if k == 'slist':
            return ('SList', self.rand_type(depth + 1, no_tup=True))
        if k == 'opt':
            # An optional tuple where a tuple may stand (#1479; no list,
            # map or vector holds one, E0202). No `T??` (#1644) and no
            # optional function: `(func() -> Void)?` does not parse (#1643).
            if not no_tup and self.chance(0.3):
                n = 3 if r.random() < 0.2 else 2
                return ('Opt', ('Tup',) + tuple(
                    self.tuple_part(depth + 2, allow_iface=not listless) for _ in range(n)))
            inner = self.rand_type(depth + 1, no_tup=True, no_opt=True, no_fn=True,
                                   listless=listless)
            if inner[0] == 'Weak':
                inner = ('Int',)
            return ('Opt', inner)
        if k == 'tup':
            n = 3 if r.random() < 0.2 else 2
            return ('Tup',) + tuple(self.tuple_part(depth + 1, allow_iface=not listless)
                                    for _ in range(n))
        if k == 'gbox':
            self.uses_generics = True
            return ('Gb', self.rand_type(depth + 1, listless=listless))
        if k == 'genum':
            self.uses_generics = True
            return ('Mb', self.rand_type(depth + 1, listless=listless))
        if k == 'fn':
            return ('Fn',)
        if k in ('obj', 'dobj', 'shared', 'weak'):
            kind = 'drop' if k == 'dobj' or (k in ('shared', 'weak') and r.random() < 0.6) \
                else 'plain'
            name = self.rand_obj(kind, depth, listless)
            if k == 'shared':
                return ('Shared', name)
            if k == 'weak':
                return ('Weak', name)
            return ('Obj', name)
        if k == 'enum':
            return ('Enum', self.rand_enum(depth, listless))
        return ('Iface', self.rand_iface(depth, listless))

    def tuple_part(self, depth, allow_iface=True):
        # Keep the implementors copyable so the tuple can be inspected twice.
        if allow_iface and depth <= self.maxdepth and self.chance(0.2):
            return ('Iface', self.rand_iface(depth, listless=True))
        return self.rand_type(depth, listless=True)

    def rand_obj(self, kind, depth, listless=False):
        done = sorted(n for n, o in self.objs.items()
                      if o is not None and o['kind'] == kind
                      and (not listless or not self.holds_list(('Obj', n))))
        if done and self.r.random() < 0.4:
            return self.r.choice(done)
        name = ('D' if kind == 'drop' else 'P') + str(len(self.objs) + 1)
        self.objs[name] = None   # reserved: a field may not hold its own type
        fields = []
        for i in range(self.r.randint(1, 3)):
            if kind == 'drop':
                ft = self.rand_type(depth + 1, consumable=True, listless=listless)
                fields.append(('var' if self.r.random() < 0.5 else 'val', ft))
            else:
                fields.append(('val', self.rand_type(depth + 1, listless=listless)))
        self.objs[name] = {'kind': kind, 'fields': fields}
        return name

    def rand_enum(self, depth, listless=False):
        done = sorted(n for n, v in self.enums.items() if v is not None
                      and (not listless or not self.holds_list(('Enum', n))))
        if done and self.r.random() < 0.4:
            return self.r.choice(done)
        name = f'E{len(self.enums) + 1}'
        self.enums[name] = None
        vs = []
        for i in range(self.r.randint(1, 4)):
            n = self.r.choice([0, 0, 1, 1, 1, 2])
            vs.append((f'V{i}', [self.rand_type(depth + 1, listless=True)
                                 if self.r.random() < 0.3 else
                                 self.rand_type(depth + 1, no_tup=False, listless=listless)
                                 for _ in range(n)]))
        if all(ps for _, ps in vs) and self.r.random() < 0.5:
            vs.append((f'V{len(vs)}', []))
        # a tuple payload that holds a list could never be read (E0328)
        vs = [(v, [p if not (p[0] == 'Tup' and self.holds_list(p)) else ('Int',) for p in ps])
              for v, ps in vs]
        self.enums[name] = vs
        return name

    def rand_iface(self, depth, listless=False):
        done = sorted(n for n, v in self.ifaces.items() if v is not None
                      and (not listless or not self.holds_list(('Iface', n))))
        if done and self.r.random() < 0.4:
            return self.r.choice(done)
        name = f'I{len(self.ifaces) + 1}'
        self.ifaces[name] = None
        impls = []
        for j in range(self.r.randint(1, 3)):
            impls.append((f'{name}m{j}', self.rand_type(depth + 1, listless=listless)))
        arg = self.rand_type(depth + 1, no_tup=True)
        self.ifaces[name] = {'impls': impls, 'arg': arg}
        return name

    def holds_list(self, t, seen=()):
        """A value of t owns a list or map, or is or holds an interface
        value: it cannot be copied implicitly (E0328; #1376 for the
        interface value, whatever its implementors hold)."""
        k = t[0]
        if k == 'Iface':
            return True
        if k in ('List', 'Map', 'Box'):
            return True
        if k in BASE or k in ('Fn', 'Shared', 'Weak', 'SList'):
            return False
        if k == 'Obj':
            o = self.objs.get(t[1])
            return t[1] not in seen and o is not None and any(
                self.holds_list(f, seen + (t[1],)) for _, f in o['fields'])
        if k == 'Enum':
            v = self.enums.get(t[1])
            return t[1] not in seen and v is not None and any(
                self.holds_list(p, seen + (t[1],)) for _, ps in v for p in ps)
        return any(self.holds_list(x, seen) for x in t[1:])

    def consumable(self, t):
        # (a Box is nocopy: nothing holding one has copy())
        return not self.holds_list(t) or (self.has_copy(t) and not self.has(t, 'Box'))

    def has_copy(self, t):
        """x.copy() exists for a value of t that holds_list: a list, a map,
        an object, an interface value, or an optional object or interface
        value (null or a copy)."""
        return t[0] in ('List', 'Map', 'Obj', 'Gb', 'Iface', 'Tup') or (
            t[0] == 'Opt' and t[1][0] in ('Obj', 'Iface', 'Tup'))

    def shapes_of(self, t, out, seen):
        k = t[0]
        m = {'List': 'list', 'Map': 'map', 'Opt': 'opt', 'Tup': 'tuple', 'Enum': 'enum',
             'Iface': 'iface', 'Fn': 'closure', 'Shared': 'shared', 'Weak': 'weak',
             'SList': 'sharedlist', 'Gb': 'generic', 'Mb': 'generic', 'HMap': 'hkey',
             'Box': 'box', 'Vec': 'vec', 'BVec': 'bvec'}
        if k in BASE:
            out.add('scalar')
            return
        if k in ('Obj', 'Shared', 'Weak'):
            o = self.objs[t[1]]
            out.add('dropobj' if o['kind'] == 'drop' else 'object')
            if k != 'Obj':
                out.add(m[k])
            if t[1] in seen:
                return
            seen.add(t[1])
            for _, f in o['fields']:
                self.shapes_of(f, out, seen)
            return
        out.add(m[k])
        if k == 'Enum':
            if t[1] in seen:
                return
            seen.add(t[1])
            for _, ps in self.enums[t[1]]:
                for p in ps:
                    self.shapes_of(p, out, seen)
            return
        if k == 'Iface':
            if t[1] in seen:
                return
            seen.add(t[1])
            for _, it in self.ifaces[t[1]]['impls']:
                self.shapes_of(it, out, seen)
            return
        for x in t[1:]:
            self.shapes_of(x, out, seen)

    def syn(self, t):
        k = t[0]
        if k in BASE:
            return k
        if k == 'List':
            return f'[{self.syn(t[1])}]'
        if k == 'Map':
            return f'Map[String, {self.syn(t[1])}]'
        if k == 'SList':
            return f'shared [{self.syn(t[1])}]'
        if k == 'Opt':
            return f'{self.syn(t[1])}?'
        if k == 'Tup':
            return '(' + ', '.join(self.syn(x) for x in t[1:]) + ')'
        if k == 'Gb':
            return f'Gb[{self.syn(t[1])}]'
        if k == 'Mb':
            return f'Mb[{self.syn(t[1])}]'
        if k == 'Box':
            return f'Box[{self.syn(t[1])}]'
        if k == 'Vec':
            return f'[{self.syn(t[1])}; 2]'
        if k == 'BVec':
            return f'[{self.syn(t[1])}; <=3]'
        if k == 'Fn':
            return 'func() -> String'
        if k == 'Shared':
            return f'shared {t[1]}'
        if k == 'Weak':
            return f'weak {t[1]}'
        return t[1]

    def mang(self, t):
        k = t[0]
        if k in BASE:
            return k[0]
        if k in ('Obj', 'Enum', 'Iface'):
            return t[1]
        if k == 'Fn':
            return 'F'
        if k in ('Shared', 'Weak'):
            return ('H' if k == 'Shared' else 'W') + t[1] + '_'
        return {'List': 'L', 'Map': 'M', 'Opt': 'O', 'Tup': 'T', 'Gb': 'G', 'Mb': 'Q',
                'SList': 'Z', 'Box': 'X', 'Vec': 'V', 'BVec': 'U'}[k] + ''.join(self.mang(x) for x in t[1:]) + '_'

    # -------------------------------------------------------- declarations

    def declare_types(self):
        if self.uses_generics:
            self.need('Gb', 'object Gb[T] {\n    val v: T\n}')
            self.need('Mb', 'enum Mb[T] {\n    No,\n    So(T),\n}')
        for name, o in self.objs.items():
            if o['kind'] == 'plain':
                body = '\n'.join(f'    val f{i}: {self.syn(ft)}'
                                 for i, (_, ft) in enumerate(o['fields']))
                self.need('obj ' + name, f'object {name} {{\n{body}\n}}')
                continue
            lines = [f'object {name} {{']
            lines += [f'    {m} f{i}: {self.syn(ft)}' for i, (m, ft) in enumerate(o['fields'])]
            params = ', '.join(f'a{i}: {self.syn(ft)}' for i, (_, ft) in enumerate(o['fields']))
            lines.append(f'    init({params}) {{')
            for i, (_, ft) in enumerate(o['fields']):
                lines.append(f'        self.f{i} = {self.consume(f"a{i}", ft)}')
            lines += ['        made += 1', '    }', '    copy {', '        made += 1', '    }',
                      '    drop {', '        dropped += 1', '    }', '}']
            self.need('obj ' + name, '\n'.join(lines))
        for name, vs in self.enums.items():
            body = []
            for v, ps in vs:
                body.append(f'    {v}({", ".join(self.syn(p) for p in ps)}),' if ps
                            else f'    {v},')
            self.need('enum ' + name, f'enum {name} {{\n' + '\n'.join(body) + '\n}')
        for name, it in self.ifaces.items():
            at = self.syn(it['arg'])
            self.need('iface ' + name,
                      f'interface {name} {{\n    readonly func show() -> String\n'
                      + ('' if NO_LISTARG else f'    readonly func cnt(xs: [{at}]) -> Int\n')
                      + f'    readonly func tag() -> String {{\n        return "{name}"\n    }}\n}}')
            for j, (impl, ft) in enumerate(it['impls']):
                self.need('impl ' + impl,
                          f'object {impl} impl {name} {{\n    val v: {self.syn(ft)}\n'
                          f'    readonly func show() -> String {{\n'
                          f'        return "{impl}(" + {self.show_fn(ft)}(self.v) + ")"\n    }}\n'
                          + ('' if NO_LISTARG else
                             f'    readonly func cnt(xs: [{at}]) -> Int {{\n'
                             f'        return len(xs) + {j * 10}\n    }}\n')
                          + '}')

    def consume(self, name, t):
        """An expression that gives a new owner the value of binding `name`."""
        if not self.holds_list(t):
            return name
        if self.has_copy(t) and not self.has(t, 'Box'):
            return f'{name}.copy()'
        raise Bail('cannot copy ' + self.syn(t))

    # -------------------------------------------------------------- show

    def show_fn(self, t):
        name = 'sh_' + self.mang(t)
        if name in self.shows:
            return name
        self.shows.add(name)
        k = t[0]
        ts = self.syn(t)
        if k in ('Int', 'Bool'):
            body = ['    return "{x}"']
        elif k == 'String':
            body = ['    return "\'" + x + "\'"']
        elif k == 'Box':
            body = ['    if x.is_null() {', '        return "B-"', '    }']
            it = t[1]
            if it[0] in BASE:
                body.append('    return "B({x.unwrap()})"')
            else:
                o = self.objs[it[1]]
                parts = ' + "," + '.join(f'{self.show_fn(ft)}(x.unwrap().f{i})'
                                         for i, (_, ft) in enumerate(o['fields']))
                body.append(f'    return "B({it[1]}(" + {parts} + "))"')
            # (reading through the cell's unchecked pointer)
            self.need('show ' + name, f'//iron:noborrow\nfunc {name}(x: {ts}) -> String {{\n'
                      + '\n'.join(body) + '\n}')
            return name
        elif k in ('Vec', 'BVec'):
            body = ['    var s = "' + ('V[' if k == 'Vec' else 'U[') + '"', '    for e in x {',
                    f'        s = s + {self.show_fn(t[1])}(e) + ","', '    }', '    return s + "]"']
        elif k in ('List', 'SList'):
            body = ['    var s = "' + ('[' if k == 'List' else '&[') + '"', '    for e in x {',
                    f'        s = s + {self.show_fn(t[1])}(e) + ","', '    }', '    return s + "]"']
        elif k == 'Map':
            body = ['    var ks = x.keys()', '    ks.sort()', '    var s = "<"', '    for k in ks {',
                    f'        s = s + k + ":" + {self.show_fn(t[1])}(x.get(k)) + ","', '    }',
                    '    return s + ">"']
        elif k == 'Opt':
            body = ['    if x != null {', f'        return "S(" + {self.show_fn(t[1])}(x) + ")"',
                    '    }', '    return "N"']
        elif k == 'Tup':
            names = [f't{i}' for i in range(len(t) - 1)]
            parts = ' + "," + '.join(f'{self.show_fn(x)}({n})' for x, n in zip(t[1:], names))
            source = self.consume('x', t)
            body = [f'    val ({", ".join(names)}) = {source}', f'    return "(" + {parts} + ")"']
        elif k == 'Gb':
            body = [f'    return "Gb(" + {self.show_fn(t[1])}(x.v) + ")"']
        elif k == 'Mb':
            body = ['    match x {', '        Mb.No -> return "No"',
                    f'        Mb.So(p0) -> return "So(" + {self.show_fn(t[1])}(p0) + ")"', '    }',
                    '    return ""']
        elif k == 'Fn':
            body = ['    return "F(" + x() + ")"']
        elif k in ('Obj', 'Shared'):
            o = self.objs[t[1]]
            parts = ' + "," + '.join(f'{self.show_fn(ft)}(x.f{i})'
                                     for i, (_, ft) in enumerate(o['fields']))
            pre = '&' if k == 'Shared' else ''
            body = [f'    return "{pre}{t[1]}(" + {parts} + ")"']
        elif k == 'Weak':
            o = self.objs[t[1]]
            parts = ' + "," + '.join(f'{self.show_fn(ft)}(s.f{i})'
                                     for i, (_, ft) in enumerate(o['fields']))
            body = ['    val s = x.shared()', '    if s != null {',
                    f'        return "W{t[1]}(" + {parts} + ")"', '    }', '    return "W-"']
        elif k == 'Iface':
            body = ['    return x.show()']
        else:
            body = ['    match x {']
            for v, ps in self.enums[t[1]]:
                if not ps:
                    body.append(f'        {t[1]}.{v} -> return "{v}"')
                else:
                    binds = ', '.join(f'p{i}' for i in range(len(ps)))
                    parts = ' + "," + '.join(f'{self.show_fn(p)}(p{i})' for i, p in enumerate(ps))
                    body.append(f'        {t[1]}.{v}({binds}) -> return "{v}(" + {parts} + ")"')
            body += ['    }', '    return ""']
        self.need('show ' + name, f'func {name}(x: {ts}) -> String {{\n' + '\n'.join(body) + '\n}')
        return name

    def show(self, t, v):
        k = t[0]
        if k in ('Int',):
            return str(v)
        if k == 'Bool':
            return 'true' if v else 'false'
        if k == 'String':
            return "'" + v + "'"
        if k == 'List':
            return '[' + ''.join(self.show(t[1], e) + ',' for e in v[1]) + ']'
        if k == 'SList':
            return '&[' + ''.join(self.show(t[1], e) + ',' for e in v[1]) + ']'
        if k == 'Map':
            return '<' + ''.join(kk + ':' + self.show(t[1], vv) + ','
                                 for kk, vv in sorted(v[1])) + '>'
        if k == 'Opt':
            return 'N' if v is None else 'S(' + self.show(t[1], v[1]) + ')'
        if k == 'Tup':
            return '(' + ','.join(self.show(x, y) for x, y in zip(t[1:], v[1])) + ')'
        if k == 'Gb':
            return 'Gb(' + self.show(t[1], v[1]) + ')'
        if k == 'Box':
            return 'B-' if v[1] is None else 'B(' + self.show(t[1], v[1]) + ')'
        if k in ('Vec', 'BVec'):
            return ('V[' if k == 'Vec' else 'U[') + ''.join(
                self.show(t[1], e) + ',' for e in v[1]) + ']'
        if k == 'Mb':
            return 'No' if v[0] == 'No' else 'So(' + self.show(t[1], v[1]) + ')'
        if k == 'Fn':
            return 'F(' + v[1] + ')'
        if k in ('Obj', 'Shared'):
            o = self.objs[t[1]]
            return ('&' if k == 'Shared' else '') + t[1] + '(' + ','.join(
                self.show(ft, x) for (_, ft), x in zip(o['fields'], v[1])) + ')'
        if k == 'Weak':
            if v[1] is None:
                return 'W-'
            o = self.objs[t[1]]
            return 'W' + t[1] + '(' + ','.join(
                self.show(ft, x) for (_, ft), x in zip(o['fields'], v[1][1])) + ')'
        if k == 'Iface':
            impl, it = v[1], dict(self.ifaces[t[1]]['impls'])[v[1]]
            return impl + '(' + self.show(it, v[2]) + ')'
        ps = dict(self.enums[t[1]])[v[1]]
        if not ps:
            return v[1]
        return v[1] + '(' + ','.join(self.show(p, x) for p, x in zip(ps, v[2])) + ')'

    # ------------------------------------------------------------- values

    def rand_val(self, t, depth=0):
        r, k = self.r, t[0]
        n = max(0, 3 - depth)
        if k == 'Int':
            return r.choice(INTS)
        if k == 'String':
            return r.choice(STRS)
        if k == 'Bool':
            return r.random() < 0.5
        if k in ('List', 'SList'):
            return (k, [self.rand_val(t[1], depth + 1) for _ in range(r.randint(0, n))])
        if k == 'Map':
            keys = r.sample(range(9), r.randint(0, n))
            return ('M', [(f'k{i}', self.rand_val(t[1], depth + 1)) for i in keys])
        if k == 'Opt':
            return None if r.random() < 0.3 else ('S', self.rand_val(t[1], depth + 1))
        if k == 'Tup':
            return ('T', [self.rand_val(x, depth + 1) for x in t[1:]])
        if k == 'Gb':
            return ('Gb', self.rand_val(t[1], depth + 1))
        if k == 'Box':
            return ('B', None if r.random() < 0.15 else self.rand_val(t[1], depth + 1))
        if k == 'Vec':
            return ('V', [self.rand_val(t[1], depth + 1) for _ in range(2)])
        if k == 'BVec':
            return ('U', [self.rand_val(t[1], depth + 1) for _ in range(r.randint(0, 3))])
        if k == 'Mb':
            return ('No',) if r.random() < 0.3 else ('So', self.rand_val(t[1], depth + 1))
        if k == 'Fn':
            return ('F', r.choice(STRS))
        if k in ('Obj', 'Shared'):
            o = self.objs[t[1]]
            return ('O', [self.rand_val(ft, depth + 1) for _, ft in o['fields']])
        if k == 'Weak':
            return ('W', None if r.random() < 0.3 else self.rand_val(('Obj', t[1]), depth))
        if k == 'Iface':
            impl, it = r.choice(self.ifaces[t[1]]['impls'])
            return ('I', impl, self.rand_val(it, depth + 1))
        v, ps = r.choice(self.enums[t[1]])
        return ('E', v, [self.rand_val(p, depth + 1) for p in ps])

    def expr(self, t, v, pre):
        """Iron source for value v of type t in a typed position (an
        annotated binding, an argument, a field, an element of a typed
        list, a return). pre receives statements that must run first, in
        the same block."""
        k = t[0]
        if k == 'Int':
            return str(v)
        if k == 'Bool':
            return 'true' if v else 'false'
        if k == 'String':
            if v and self.r.random() < 0.15:
                # a string built at run time, not a literal
                return f'"{v[:1]}" + "{v[1:]}"'
            return '"' + v + '"'
        if k == 'List':
            return '[' + ', '.join(self.expr(t[1], e, pre) for e in v[1]) + ']'
        if k == 'SList':
            return 'shared [' + ', '.join(self.expr(t[1], e, pre) for e in v[1]) + ']'
        if k == 'Map':
            m = self.fresh('m')
            pre.append(f'var {m} = Map[String, {self.syn(t[1])}]()')
            for kk, vv in v[1]:
                pre.append(f'{m}.put("{kk}", {self.expr(t[1], vv, pre)})')
            return f'{m}.take()'
        if k == 'Opt':
            return 'null' if v is None else self.expr(t[1], v[1], pre)
        if k == 'Tup':
            return '(' + ', '.join(self.expr(x, y, pre) for x, y in zip(t[1:], v[1])) + ')'
        if k == 'Gb':
            return f'Gb[{self.syn(t[1])}](' + self.expr(t[1], v[1], pre) + ')'
        if k == 'Box':
            if v[1] is None:
                return 'Box.null()'
            return f'Box[{self.syn(t[1])}](' + self.expr(t[1], v[1], pre) + ')'
        if k in ('Vec', 'BVec'):
            return '[' + ', '.join(self.expr(t[1], e, pre) for e in v[1]) + ']'
        if k == 'Mb':
            return 'Mb.No' if v[0] == 'No' else 'Mb.So(' + self.expr(t[1], v[1], pre) + ')'
        if k == 'Fn':
            if self.r.random() < 0.5:
                return f'func() -> String {{ return "{v[1]}" }}'
            # a closure capturing a binding of the probe
            c = self.fresh('c')
            pre.append(f'val {c} = "{v[1]}"')
            return f'func() -> String {{ return {c} }}'
        if k in ('Obj', 'Shared'):
            o = self.objs[t[1]]
            args = ', '.join(self.expr(ft, x, pre) for (_, ft), x in zip(o['fields'], v[1]))
            return ('shared ' if k == 'Shared' else '') + f'{t[1]}({args})'
        if k == 'Weak':
            if v[1] is None:
                return 'weak null'
            h = self.fresh('h')
            pre.append(f'val {h} = {self.expr(("Shared", t[1]), v[1], pre)}')
            return f'{h}.weak()'
        if k == 'Iface':
            it = dict(self.ifaces[t[1]]['impls'])[v[1]]
            return f'{v[1]}({self.expr(it, v[2], pre)})'
        ps = dict(self.enums[t[1]])[v[1]]
        if not ps:
            return f'{t[1]}.{v[1]}'
        return f'{t[1]}.{v[1]}(' + ', '.join(self.expr(p, x, pre) for p, x in zip(ps, v[2])) + ')'

    def has(self, t, kind, seen=()):
        """Whether type t contains a type of the given constructor."""
        k = t[0]
        if k == kind:
            return True
        if k in BASE or k in ('Fn',):
            return False
        if k in ('Obj', 'Shared', 'Weak'):
            o = self.objs.get(t[1])
            return t[1] not in seen and o is not None and any(
                self.has(f, kind, seen + (t[1],)) for _, f in o['fields'])
        if k == 'Enum':
            v = self.enums.get(t[1])
            return t[1] not in seen and v is not None and any(
                self.has(p, kind, seen + (t[1],)) for _, ps in v for p in ps)
        if k == 'Iface':
            v = self.ifaces.get(t[1])
            return t[1] not in seen and v is not None and any(
                self.has(it, kind, seen + (t[1],)) for _, it in v['impls'])
        return any(self.has(x, kind, seen) for x in t[1:])

    def self_typed(self, t, v):
        """Whether expr(t, v) has type t without an expected type."""
        k = t[0]
        if k in BASE or k in ('Fn', 'Map', 'Gb', 'Obj', 'Shared', 'Enum'):
            return True
        if k in ('Opt', 'Iface', 'Weak', 'Vec', 'BVec'):
            # (a vector literal without its type is a list)
            return False
        if k == 'Box':
            return v[1] is not None
        if k in ('List', 'SList'):
            return bool(v[1]) and all(self.self_typed(t[1], e) for e in v[1])
        if k == 'Tup':
            return all(self.self_typed(x, y) for x, y in zip(t[1:], v[1]))
        if k == 'Mb':
            return v[0] == 'So' and self.self_typed(t[1], v[1])
        return False

    def holed(self, t, v):
        """Whether expr(t, v) without an expected type certainly leaves a
        part of its type undecided: a `null`, `[]`, `weak null` or `Mb.No`
        that no other part of it decides. False when unsure (a list whose
        elements are partly such values takes the type of the others).
        Arguments of constructions have their field types, so the holes
        that count are those outside any construction."""
        k = t[0]
        if k == 'Opt':
            return v is None or self.holed(t[1], v[1])
        if k == 'Weak':
            return v[1] is None
        if k == 'Mb':
            return v[0] == 'No' or self.holed(t[1], v[1])
        if k == 'Tup':
            return any(self.holed(x, y) for x, y in zip(t[1:], v[1]))
        if k in ('List', 'SList', 'BVec', 'Vec'):
            return all(self.holed(t[1], e) for e in v[1])
        if k == 'Box':
            return v[1] is None
        return False

    def esc(self, t, v):
        """v as it is after the function that made it returned: a weak
        handle whose strong handle was a local of that function is dead."""
        k = t[0]
        if v is None or k in BASE or k == 'Fn':
            return v
        if k == 'Weak':
            return ('W', None)
        if k in ('List', 'SList'):
            return (v[0], [self.esc(t[1], e) for e in v[1]])
        if k == 'Map':
            return ('M', [(kk, self.esc(t[1], vv)) for kk, vv in v[1]])
        if k == 'Opt':
            return ('S', self.esc(t[1], v[1]))
        if k == 'Tup':
            return ('T', [self.esc(x, y) for x, y in zip(t[1:], v[1])])
        if k == 'Gb':
            return ('Gb', self.esc(t[1], v[1]))
        if k == 'Box':
            return v if v[1] is None else ('B', self.esc(t[1], v[1]))
        if k in ('Vec', 'BVec'):
            return (v[0], [self.esc(t[1], e) for e in v[1]])
        if k == 'Mb':
            return v if v[0] == 'No' else ('So', self.esc(t[1], v[1]))
        if k in ('Obj', 'Shared'):
            return ('O', [self.esc(ft, x) for (_, ft), x in zip(self.objs[t[1]]['fields'], v[1])])
        if k == 'Iface':
            it = dict(self.ifaces[t[1]]['impls'])[v[1]]
            return ('I', v[1], self.esc(it, v[2]))
        ps = dict(self.enums[t[1]])[v[1]]
        return ('E', v[1], [self.esc(p, x) for p, x in zip(ps, v[2])])

    # ------------------------------------------------- ill-typed variants

    def mutate(self, t, v, explicit=False):
        """A type that value v of type t, written by expr(), does not have,
        or None. explicit: the expression names its type (a generic
        construction), so any change is a mismatch."""
        r = self.r
        k = t[0]
        if k in BASE:
            if v is None and not explicit:
                return None
            return (r.choice([b for b in BASE if b != k]),)
        if k in ('Obj', 'Enum', 'Iface'):
            pool = {'Obj': self.objs, 'Enum': self.enums, 'Iface': self.ifaces}[k]
            others = sorted(n for n in pool if n != t[1])
            if not others:
                return None
            return (k, r.choice(others))
        if k == 'Shared':
            others = sorted(n for n in self.objs if n != t[1])
            return ('Shared', r.choice(others)) if others else None
        if k == 'Weak':
            others = sorted(n for n in self.objs if n != t[1])
            if not others or (v is not None and v[1] is None and not explicit):
                return None
            return ('Weak', r.choice(others))
        if k in ('List', 'SList'):
            if explicit:
                inner = self.mutate(t[1], None, True)
                return (k, inner) if inner else None
            if not v[1]:
                return None
            inner = self.mutate(t[1], v[1][0])
            return (k, inner) if inner else None
        if k == 'Map':
            inner = self.mutate(t[1], None, True)
            return ('Map', inner) if inner else None
        if k == 'Opt':
            if v is None and not explicit:
                return None
            inner = self.mutate(t[1], v[1] if v is not None else None, explicit)
            return ('Opt', inner) if inner else None
        if k == 'Tup':
            i = r.randrange(1, len(t))
            inner = self.mutate(t[i], v[1][i - 1] if v is not None else None, explicit)
            return t[:i] + (inner,) + t[i + 1:] if inner else None
        if k == 'Gb':
            inner = self.mutate(t[1], None, True)
            return ('Gb', inner) if inner else None
        if k == 'Box':
            # (Box.null() takes the type the annotation gives)
            if v is not None and v[1] is None and not explicit:
                return None
            inner = self.mutate(t[1], None, True)
            return ('Box', inner) if inner else None
        if k in ('Vec', 'BVec'):
            if explicit:
                inner = self.mutate(t[1], None, True)
                return (k, inner) if inner else None
            if not v[1]:
                return None
            inner = self.mutate(t[1], v[1][0])
            return (k, inner) if inner else None
        if k == 'Mb':
            if not explicit and (v is None or v[0] == 'No'):
                return None
            inner = self.mutate(t[1], v[1] if v is not None else None, explicit)
            return ('Mb', inner) if inner else None
        return None

    # -------------------------------------------------------------- probes

    def any_type(self, **kw):
        t = self.rand_type(**kw)
        if isbase(t) and self.chance(0.75):
            t = self.rand_type(**kw)
        return t

    def p_literal(self):
        t = self.any_type()
        v = self.rand_val(t)
        pre = []
        e = self.expr(t, v, pre)
        x = self.fresh('x')
        code = pre + [f'val {x}: {self.syn(t)} = {e}', f'println({self.show_fn(t)}({x}))']
        alts = []
        mt = self.mutate(t, v)
        if mt:
            alts.append((len(pre), f'val {x}: {self.syn(mt)} = {e}', 'binding annotation'))
        if self.holed(t, v):
            alts.append((len(pre), f'val {x} = {e}', UNANNOTATED))
        return Probe('literal', [t], code, [self.show(t, v)], alts)

    def p_destructure(self):
        n = 3 if self.chance(0.2) else 2
        how = self.r.choice(['literal', 'literal', 'call', 'binding', 'annotated', 'enum'])
        listless = how in ('binding', 'enum')
        ts = [self.tuple_part(0) if listless else self.any_type() for _ in range(n)]
        vs = [self.rand_val(t) for t in ts]
        tt = ('Tup',) + tuple(ts)
        tv = ('T', vs)
        names = [self.fresh('d') for _ in range(n)]
        skip = self.r.randrange(n) if self.chance(0.25) else -1
        pat = '(' + ', '.join('_' if i == skip else nm for i, nm in enumerate(names)) + ')'
        pre = []
        code, alts = [], []
        out = []
        if how == 'literal' and not self.self_typed(tt, tv):
            # (null, [], Mb.No, weak null and interface values need the
            # type the annotation gives)
            how = 'annotated'
        if how in ('literal', 'annotated'):
            e = self.expr(tt, tv, pre)
            ann = f': {self.syn(tt)}' if how == 'annotated' else ''
            code = pre + [f'val {pat}{ann} = {e}']
            if how == 'annotated':
                mt = self.mutate(tt, tv)
                if mt:
                    alts.append((len(pre), f'val {pat}: {self.syn(mt)} = {e}',
                                 'destructuring annotation'))
                if self.holed(tt, tv):
                    alts.append((len(pre), f'val {pat} = {e}', UNANNOTATED))
        elif how == 'call':
            f = self.fresh('mk')
            tv = self.esc(tt, tv)
            vs = tv[1]
            e = self.expr(tt, tv, pre)
            body = '\n'.join('    ' + l for l in pre + [f'return {e}'])
            self.need('fn ' + f, f'func {f}() -> {self.syn(tt)} {{\n{body}\n}}')
            code = [f'val {pat} = {f}()']
        elif how == 'binding':
            e = self.expr(tt, tv, pre)
            b = self.fresh('tb')
            names2 = [self.fresh('d') for _ in range(n)]
            source = self.consume(b, tt)
            code = pre + [f'val {b}: {self.syn(tt)} = {e}', f'val {pat} = {source}',
                          f'val ({", ".join(names2)}) = {source}']
            if source != b:
                alts.append((len(pre) + 1, f'val {pat} = {b}', IMPLICIT_COPY))
            out.append(' '.join(self.show(t, v) for t, v in zip(ts, vs)))
            code.append('println(' + ' + " " + '.join(f'{self.show_fn(t)}({nm})'
                                                      for t, nm in zip(ts, names2)) + ')')
        else:
            # a tuple payload of an enum variant, taken apart in the arm
            en = f'E{len(self.enums) + 1}'
            self.enums[en] = [('A', []), ('B', [tt, ('Int',)])]
            e = self.expr(tt, tv, pre)
            w = self.fresh('w')
            pl = self.fresh('pl')
            source = self.consume(pl, tt)
            code = pre + [f'val {w}: {en} = {en}.B({e}, 3)', f'match {w} {{',
                          f'    {en}.A -> println("A")', f'    {en}.B({pl}, _) -> {{',
                          f'        val {pat} = {source}']
            if source != pl:
                alts.append((len(code) - 1, f'        val {pat} = {pl}', IMPLICIT_COPY))
            shown = [f'{self.show_fn(t)}({nm})' for i, (t, nm) in enumerate(zip(ts, names))
                     if i != skip]
            code.append('        println(' + (' + " " + '.join(shown) or '"-"') + ')')
            code += ['    }', '}']
            out = [' '.join(self.show(t, v) for i, (t, v) in enumerate(zip(ts, vs))
                            if i != skip) or '-']
            return Probe('destructure', [tt], code, out, alts)
        shown = [f'{self.show_fn(t)}({nm})' for i, (t, nm) in enumerate(zip(ts, names))
                 if i != skip]
        code.append('println(' + (' + " " + '.join(shown) or '"-"') + ')')
        out.append(' '.join(self.show(t, v) for i, (t, v) in enumerate(zip(ts, vs))
                            if i != skip) or '-')
        return Probe('destructure', [tt], code, out, alts)

    def p_match(self):
        r = self.r
        how = r.choice(['binding', 'call', 'generic', 'param', 'element', 'iface'])
        if how == 'iface':
            t = ('Iface', self.rand_iface(1))
        elif how == 'generic':
            self.uses_generics = True
            t = ('Mb', self.any_type())
        else:
            t = ('Enum', self.rand_enum(1))
        v = self.rand_val(t)
        if how in ('call', 'generic'):
            v = self.esc(t, v)
        pre = []
        e = self.expr(t, v, pre)
        arms = self.match_arms(t, v)
        code = list(pre)
        if how in ('binding', 'iface'):
            x = self.fresh('s')
            code.append(f'val {x}: {self.syn(t)} = {e}')
            subj = x
        elif how in ('call', 'generic'):
            f = self.fresh('mk')
            body = '\n'.join('    ' + l for l in pre + [f'return {e}'])
            self.need('fn ' + f, f'func {f}() -> {self.syn(t)} {{\n{body}\n}}')
            code = []
            subj = f'{f}()'
        elif how == 'param':
            f = self.fresh('use')
            body = [f'    match x {{'] + ['    ' + a for a in arms[0]] + ['    }']
            self.need('fn ' + f, f'func {f}(x: {self.syn(t)}) {{\n' + '\n'.join(body) + '\n}')
            code.append(f'{f}({e})')
            return Probe('match', [t], code, [arms[1]])
        else:
            xs = self.fresh('xs')
            code.append(f'val {xs}: [{self.syn(t)}] = [{e}]')
            subj = f'{xs}[0]'
        code.append(f'match {subj} {{')
        code += arms[0]
        code.append('}')
        return Probe('match', [t], code, [arms[1]])

    def match_arms(self, t, v):
        """(arm lines, the line the matching arm prints)."""
        lines = []
        k = t[0]
        if k == 'Mb':
            p = self.fresh('p')
            lines.append('    Mb.No -> println("no")')
            lines.append(f'    Mb.So({p}) -> println("so " + {self.show_fn(t[1])}({p}))')
            out = 'no' if v[0] == 'No' else 'so ' + self.show(t[1], v[1])
            return lines, out
        if k == 'Iface':
            impls = self.ifaces[t[1]]['impls']
            use_else = len(impls) > 1 and self.chance(0.3)
            shown = impls[:-1] if use_else else impls
            for impl, it in shown:
                b = self.fresh('o')
                lines.append(f'    {impl}({b}) -> println("{impl} " + {self.show_fn(it)}({b}.v))')
            if use_else:
                lines.append('    else -> println("other")')
            it = dict(impls)[v[1]]
            if use_else and v[1] == impls[-1][0]:
                return lines, 'other'
            return lines, f'{v[1]} ' + self.show(it, v[2])
        vs = self.enums[t[1]]
        use_else = len(vs) > 1 and self.chance(0.3)
        shown = vs[:-1] if use_else else vs
        out = 'other'
        for var, ps in shown:
            binds = [self.fresh('p') for _ in ps]
            skip = self.r.randrange(len(ps)) if ps and self.chance(0.2) else -1
            pat = ', '.join('_' if i == skip else b for i, b in enumerate(binds))
            parts = [f'{self.show_fn(p)}({b})' for i, (p, b) in enumerate(zip(ps, binds))
                     if i != skip]
            txt = ' + "," + '.join(parts) if parts else '""'
            arm = f'{t[1]}.{var}({pat})' if ps else f'{t[1]}.{var}'
            lines.append(f'    {arm} -> println("{var} " + {txt})')
            if v[1] == var:
                out = f'{var} ' + ','.join(self.show(p, x) for i, (p, x) in
                                           enumerate(zip(ps, v[2])) if i != skip)
        if use_else:
            lines.append('    else -> println("other")')
        return lines, out

    def p_dispatch(self):
        r = self.r
        name = self.rand_iface(1)
        t = ('Iface', name)
        it = self.ifaces[name]
        v1, v2 = self.rand_val(t), self.rand_val(t)
        pre = []
        e1, e2 = self.expr(t, v1, pre), self.expr(t, v2, pre)
        s, ss = self.fresh('s'), self.fresh('ss')
        sh = self.show_fn(t)
        code = pre + [f'val {s}: {name} = {e1}', f'println({s}.show() + " " + {s}.tag())']
        out = [self.show(t, v1) + ' ' + name]
        how = r.choice(['literal', 'push', 'param', 'return', 'is', 'opt'] +
                       ([] if NO_LISTARG else ['listarg']))
        # An interface value is copied only by copy() (#1376; E0286 when an
        # implementor is nocopy): the same statement with the bare binding
        # must be rejected.
        dup = not self.has(t, 'Box')
        sc = f'{s}.copy()'
        alts = []
        if how == 'literal':
            elems = [e2] + ([sc] if dup else [])
            vals = [v2] + ([v1] if dup else [])
            if dup and self.chance(0.5):
                elems.append(sc)
                vals.append(v1)
            if dup:
                alts.append((len(code), f'val {ss}: [{name}] = [{", ".join([e2, s])}]',
                             IMPLICIT_COPY))
            code.append(f'val {ss}: [{name}] = [{", ".join(elems)}]')
            code.append(f'println("{{{ss}.len()}} " + {self.show_fn(("List", t))}({ss}))')
            out.append(f'{len(vals)} ' + self.show(('List', t), ('List', vals)))
        elif how == 'push':
            code.append(f'var {ss}: [{name}] = []')
            code.append(f'{ss}.push({e2})')
            vals = [v2]
            if dup:
                alts.append((len(code), f'{ss}.push({s})', IMPLICIT_COPY))
                code.append(f'{ss}.push({sc})')
                vals.append(v1)
            code.append(f'for q in {ss} {{')
            code.append('    println(q.show())')
            code.append('}')
            out += [self.show(t, x) for x in vals]
        elif how == 'param':
            f = self.fresh('use')
            self.need('fn ' + f, f'func {f}(q: {name}) -> String {{\n'
                                 f'    return q.show() + "/" + q.tag()\n}}')
            code.append(f'println({f}({s}) + " " + {f}({e2}))')
            out.append(self.show(t, v1) + '/' + name + ' ' + self.show(t, v2) + '/' + name)
        elif how == 'listarg':
            at = it['arg']
            n = r.randint(0, 3)
            avs = [self.rand_val(at) for _ in range(n)]
            lit = '[' + ', '.join(self.expr(at, x, code) for x in avs) + ']'
            # (the pre statements of the argument were appended to code)
            j = [i for i, (impl, _) in enumerate(it['impls']) if impl == v1[1]][0]
            if self.chance(0.5):
                xs = self.fresh('xs')
                code.append(f'var {xs}: [{self.syn(at)}] = {lit}')
                code.append(f'println("{{{s}.cnt({xs})}}")')
            else:
                code.append(f'println("{{{s}.cnt({lit})}}")')
            out.append(str(n + j * 10))
        elif how == 'return':
            f = self.fresh('mk')
            pre2 = []
            v2 = self.esc(t, v2)
            e3 = self.expr(t, v2, pre2)
            body = '\n'.join('    ' + l for l in pre2 + [f'return {e3}'])
            self.need('fn ' + f, f'func {f}() -> {name} {{\n{body}\n}}')
            code.append(f'println({f}().show())')
            out.append(self.show(t, v2))
        elif how == 'is':
            impl = it['impls'][0][0]
            code.append(f'if {s} is {impl} {{')
            code.append(f'    println("is " + {self.show_fn(it["impls"][0][1])}({s}.v))')
            code.append('} else {')
            code.append('    println("not")')
            code.append('}')
            out.append('is ' + self.show(it['impls'][0][1], v1[2]) if v1[1] == impl else 'not')
        else:
            o = self.fresh('o')
            code.append(f'var {o}: {name}? = null')
            code.append(f'println({self.show_fn(("Opt", t))}({o}))')
            code.append(f'{o} = {e2}')
            code.append(f'println({self.show_fn(("Opt", t))}({o}))')
            out += ['N', 'S(' + self.show(t, v2) + ')']
            if dup:
                o2 = self.fresh('o')
                alts.append((len(code), f'val {o2}: {name}? = {s}', IMPLICIT_COPY))
                code.append(f'val {o2}: {name}? = {sc}')
                code.append(f'println({self.show_fn(("Opt", t))}({o2}.copy()))')
                out.append('S(' + self.show(t, v1) + ')')
        return Probe('dispatch', [t], code, out, alts)

    def p_copy(self):
        t = self.any_type()
        v = self.rand_val(t)
        pre = []
        e = self.expr(t, v, pre)
        x, y = self.fresh('x'), self.fresh('y')
        code = pre + [f'val {x}: {self.syn(t)} = {e}']
        k = t[0]
        out = []
        alts = []
        if k == 'List' and not self.has(t, 'Box') and self.chance(0.6):
            v2 = self.rand_val(t[1])
            code.append(f'var {y} = {x}.copy()')
            code.append(f'{y}.push({self.expr(t[1], v2, code)})')
            out = [self.show(t, v), self.show(t, ('List', v[1] + [v2]))]
        elif k == 'Obj' and self.objs[t[1]]['kind'] == 'drop' and any(
                m == 'var' for m, _ in self.objs[t[1]]['fields']) and self.chance(0.6):
            fields = self.objs[t[1]]['fields']
            i = [i for i, (m, _) in enumerate(fields) if m == 'var'][0]
            ft = fields[i][1]
            nv = self.rand_val(ft)
            code.append(f'var {y} = {self.consume(x, t)}')
            code.append(f'{y}.f{i} = {self.expr(ft, nv, code)}')
            nv_all = list(v[1])
            nv_all[i] = nv
            out = [self.show(t, v), self.show(t, ('O', nv_all))]
        else:
            try:
                bound = f'val {y} = {self.consume(x, t)}'
                if k == 'Iface' or (k == 'Opt' and t[1][0] == 'Iface') or (
                        k == 'Tup' and self.holds_list(t)):
                    alts.append((len(code), f'val {y} = {x}', IMPLICIT_COPY))
                code.append(bound)
            except Bail:
                code.append(f'val {y}: {self.syn(t)} = {self.expr(t, v, code)}')
            out = [self.show(t, v), self.show(t, v)]
        code.append(f'println({self.show_fn(t)}({x}))')
        code.append(f'println({self.show_fn(t)}({y}))')
        return Probe('copy', [t], code, out, alts)

    def p_move(self):
        r = self.r
        el = self.any_type(no_tup=True)
        kind = r.choice(['List', 'List', 'Map'])
        t = (kind, el)
        v = self.rand_val(t)
        pre = []
        e = self.expr(t, v, pre)
        x, y = self.fresh('x'), self.fresh('y')
        sh = self.show_fn(t)
        empty = (kind, [])
        code = pre + [f'var {x}: {self.syn(t)} = {e}']
        how = r.choice(['bind', 'field', 'return', 'arg'])
        if how == 'bind':
            code.append(f'val {y} = {x}.take()')
            code.append(f'println({sh}({x}) + " " + {sh}({y}))')
            out = [self.show(t, empty) + ' ' + self.show(t, v)]
        elif how == 'field':
            g = self.fresh('G')
            self.need('obj ' + g, f'object {g} {{\n    val f: {self.syn(t)}\n}}')
            code.append(f'val {y} = {g}({x}.take())')
            code.append(f'println({sh}({x}) + " " + {sh}({y}.f))')
            out = [self.show(t, empty) + ' ' + self.show(t, v)]
        elif how == 'return':
            f = self.fresh('mv')
            self.need('fn ' + f, f'func {f}(var a: {self.syn(t)}) -> {self.syn(t)} {{\n'
                                 f'    return a.take()\n}}')
            code.append(f'val {y} = {f}({x})')
            code.append(f'println({sh}({x}) + " " + {sh}({y}))')
            out = [self.show(t, empty) + ' ' + self.show(t, v)]
        else:
            code.append(f'println({sh}({x}.take()))')
            code.append(f'println({sh}({x}))')
            out = [self.show(t, v), self.show(t, empty)]
        return Probe('move', [t], code, out)

    def p_drop(self):
        r = self.r
        el = self.any_type(no_tup=True)
        how = r.choice(['pop', 'remove', 'clear', 'set', 'reassign', 'block', 'put', 'mremove'])
        pre = []
        code = []
        if how in ('put', 'mremove'):
            t = ('Map', el)
            v = self.rand_val(t)
            if not v[1]:
                v = ('M', [('k1', self.rand_val(el))])
            e = self.expr(t, v, pre)
            m = self.fresh('m')
            code = pre + [f'var {m}: {self.syn(t)} = {e}']
            key = v[1][0][0]
            if how == 'put':
                nv = self.rand_val(el)
                code.append(f'{m}.put("{key}", {self.expr(el, nv, code)})')
                ent = dict(v[1])
                ent[key] = nv
            else:
                code.append(f'println("{{{m}.remove("{key}")}}")')
                ent = dict(v[1])
                del ent[key]
            code.append(f'println({self.show_fn(t)}({m}))')
            out = (['true'] if how == 'mremove' else []) + [self.show(t, ('M', list(ent.items())))]
            return Probe('drop', [t], code, out)
        if how in ('reassign', 'block'):
            t = el
            v, v2 = self.rand_val(t), self.rand_val(t)
            x = self.fresh('x')
            if how == 'reassign':
                e = self.expr(t, v, pre)
                code = pre + [f'var {x}: {self.syn(t)} = {e}']
                code.append(f'{x} = {self.expr(t, v2, code)}')
                code.append(f'println({self.show_fn(t)}({x}))')
                return Probe('drop', [t], code, [self.show(t, v2)])
            inner = []
            e = self.expr(t, v, inner)
            code = ['{'] + ['    ' + l for l in inner + [f'val {x}: {self.syn(t)} = {e}',
                                                         f'println({self.show_fn(t)}({x}))']]
            code += ['}', 'println("after")']
            return Probe('drop', [t], code, [self.show(t, v), 'after'])
        t = ('List', el)
        v = self.rand_val(t)
        if not v[1]:
            v = ('List', [self.rand_val(el)])
        e = self.expr(t, v, pre)
        xs = self.fresh('xs')
        code = pre + [f'var {xs}: {self.syn(t)} = {e}']
        items = list(v[1])
        out = []
        if how == 'pop':
            if self.chance(0.5):
                code.append(f'{xs}.pop()')
            else:
                y = self.fresh('y')
                code.append(f'val {y} = {xs}.pop()')
                code.append(f'println({self.show_fn(el)}({y}))')
                out.append(self.show(el, items[-1]))
            items.pop()
        elif how == 'remove':
            i = r.randrange(len(items))
            code.append(f'println({self.show_fn(el)}({xs}.remove({i})))')
            out.append(self.show(el, items[i]))
            items.pop(i)
        elif how == 'clear':
            code.append(f'{xs}.clear()')
            items = []
        else:
            i = r.randrange(len(items))
            nv = self.rand_val(el)
            code.append(f'{xs}[{i}] = {self.expr(el, nv, code)}')
            items[i] = nv
        code.append(f'println({self.show_fn(t)}({xs}))')
        out.append(self.show(t, ('List', items)))
        return Probe('drop', [t], code, out)

    def p_push(self):
        r = self.r
        el = self.any_type(no_tup=True)
        pre = []
        if self.chance(0.65):
            t = ('List', el)
            xs = self.fresh('xs')
            code = [f'var {xs}: {self.syn(t)} = []']
            ann = 0
            items = []
            alts = []
            for _ in range(r.randint(1, 4)):
                nv = self.rand_val(el)
                e = self.expr(el, nv, code)
                if items and self.chance(0.3):
                    i = r.randrange(len(items) + 1)
                    code.append(f'{xs}.insert({i}, {e})')
                    items.insert(i, nv)
                else:
                    code.append(f'{xs}.push({e})')
                    items.append(nv)
                    if not alts:
                        me = self.mutate(el, nv)
                        if me:
                            alts.append((ann, f'var {xs}: [{self.syn(me)}] = []',
                                         'element type of a list pushed to'))
            code.append(f'println("{{{xs}.len()}} " + {self.show_fn(t)}({xs}))')
            out = [f'{len(items)} ' + self.show(t, ('List', items))]
            if items and self.chance(0.5):
                i = r.randrange(len(items))
                code.append(f'println({self.show_fn(el)}({xs}[{i}]))')
                out.append(self.show(el, items[i]))
            return Probe('push', [t], code, out, alts)
        if self.chance(0.4):
            return self.hkey_probe(el)
        t = ('Map', el)
        m = self.fresh('m')
        code = [f'var {m} = Map[String, {self.syn(el)}]()']
        ent = {}
        for _ in range(r.randint(1, 4)):
            key = f'k{r.randrange(4)}'
            nv = self.rand_val(el)
            code.append(f'{m}.put("{key}", {self.expr(el, nv, code)})')
            ent[key] = nv
        key = r.choice(sorted(ent))
        code.append(f'println("{{{m}.len()}} {{{m}.has("{key}")}} " + {self.show_fn(t)}({m}))')
        out = [f'{len(ent)} true ' + self.show(t, ('M', list(ent.items())))]
        code.append(f'println({self.show_fn(el)}({m}.get("{key}")))')
        out.append(self.show(el, ent[key]))
        return Probe('push', [t], code, out)

    def hkey_probe(self, el):
        """Map[Hashable, el] and Set[Hashable] keyed by two implementors whose
        hashes collide (#1214): keys of different types are never equal."""
        r = self.r
        for name, ft, hsh, cmp in (('HkA', 'Int', 'self.v % 3', 'self.v == other.v'),
                                   ('HkB', 'String', 'self.v.len() % 3', 'self.v == other.v')):
            self.need('hkey ' + name,
                      f'object {name} impl Hashable {{\n    val v: {ft}\n'
                      f'    init(v: {ft}) {{\n        self.v = v\n        made += 1\n    }}\n'
                      '    copy {\n        made += 1\n    }\n'
                      '    drop {\n        dropped += 1\n    }\n'
                      f'    pure func hash() -> Int {{\n        return {hsh}\n    }}\n'
                      '    pure func equals(other: Hashable) -> Bool {\n'
                      f'        if other is {name} {{\n            return {cmp}\n        }}\n'
                      '        return false\n    }\n}')

        def rand_key():
            if self.chance(0.5):
                return ('A', r.randrange(4))
            return ('B', r.choice(['', 'a', 'bc', 'xyz']))

        def kexpr(key):
            return f'HkA({key[1]})' if key[0] == 'A' else f'HkB("{key[1]}")'

        def khash(key):
            return (key[1] if key[0] == 'A' else len(key[1])) % 3

        def kname(key):
            return kexpr(key).replace('"', "'")

        t = ('HMap', el)
        m = self.fresh('hm')
        code = [f'var {m} = Map[Hashable, {self.syn(el)}]()']
        out = []
        ent = {}
        for _ in range(r.randint(1, 5)):
            key = rand_key()
            nv = self.rand_val(el)
            code.append(f'{m}.put({kexpr(key)}, {self.expr(el, nv, code)})')
            ent[key] = nv
        if self.chance(0.5):
            key = rand_key()
            code.append(f'println("{{{m}.remove({kexpr(key)})}}")')
            out.append('true' if key in ent else 'false')
            ent.pop(key, None)
        probe = rand_key()
        code.append(f'println("{{{m}.len()}} {{{m}.has({kexpr(probe)})}}")')
        out.append(f'{len(ent)} ' + ('true' if probe in ent else 'false'))
        for key in sorted(ent):
            code.append(f'println("{kname(key)} " + {self.show_fn(el)}({m}.get({kexpr(key)})))')
            out.append(f'{kname(key)} ' + self.show(el, ent[key]))
        n, hs = self.fresh('n'), self.fresh('h')
        alts = [(len(code) + 2, f'for (k, v) in {m} {{', IMPLICIT_COPY)]
        code += [f'var {n} = 0', f'var {hs} = 0', f'for k in {m}.keys() {{',
                 f'    {n} += 1', f'    {hs} += k.hash()', '}',
                 f'println("{{{n}}} {{{hs}}}")']
        out.append(f'{len(ent)} {sum(khash(k) for k in ent)}')
        s = self.fresh('hs')
        code.append(f'var {s} = Set[Hashable]()')
        items = set()
        adds = []
        for _ in range(r.randint(1, 5)):
            key = rand_key()
            adds.append(f'{{{s}.add({kexpr(key)})}}')
            out_add = 'false' if key in items else 'true'
            items.add(key)
            adds[-1] = (adds[-1], out_add)
        code.append('println("' + ' '.join(a for a, _ in adds) + '")')
        out.append(' '.join(o for _, o in adds))
        key = rand_key()
        code.append(f'println("{{{s}.remove({kexpr(key)})}} {{{s}.len()}}")')
        out.append(('true' if key in items else 'false') + f' {len(items - {key})}')
        items.discard(key)
        n2 = self.fresh('n')
        alts.append((len(code) + 1, f'for k in {s} {{', IMPLICIT_COPY))
        code += [f'var {n2} = 0', f'for k in {s}.values() {{', f'    {n2} += k.hash() + 1', '}',
                 f'println("{{{n2}}}")']
        out.append(str(sum(khash(k) + 1 for k in items)))
        return Probe('push', [t], code, out, alts)

    def p_return(self):
        r = self.r
        t = self.any_type()
        v, v2 = self.esc(t, self.rand_val(t)), self.esc(t, self.rand_val(t))
        how = r.choice(['plain', 'local', 'branch', 'generic', 'match'])
        if how == 'generic' and self.holds_list(t):
            how = 'plain'
        if how == 'local' and self.has(t, 'Box'):
            # (returning a binding gives its nocopy value a second owner,
            # E0286)
            how = 'plain'
        f = self.fresh('mk')
        ts = self.syn(t)
        alts = []
        pre = []
        if how == 'plain':
            e = self.expr(t, v, pre)
            body = pre + [f'return {e}']
            sig = f'func {f}() -> '
            mt = self.mutate(t, v)
            call, want = f'{f}()', v
        elif how == 'local':
            e = self.expr(t, v, pre)
            body = pre + [f'val r: {ts} = {e}', 'return r']
            sig = f'func {f}() -> '
            mt = None
            call, want = f'{f}()', v
        elif how == 'branch':
            e = self.expr(t, v, pre)
            pre2 = []
            e2 = self.expr(t, v2, pre2)
            body = ['if b {'] + ['    ' + l for l in pre + [f'return {e}']] + ['}'] + \
                pre2 + [f'return {e2}']
            sig = f'func {f}(b: Bool) -> '
            pick = self.chance(0.5)
            call, want = f'{f}({"true" if pick else "false"})', v if pick else v2
            mt = None
        elif how == 'generic':
            self.need('ident', 'func ident[T](x: T) -> T {\n    return x\n}')
            e = self.expr(t, v, pre)
            body = pre + [f'return ident[{ts}]({e})']
            sig = f'func {f}() -> '
            call, want = f'{f}()', v
            mt = None
        else:
            en = f'E{len(self.enums) + 1}'
            self.enums[en] = [('A', [t]), ('B', [])]
            e = self.expr(t, v, pre)
            pre2 = []
            e2 = self.expr(t, v2, pre2)
            body = pre + [f'val w: {en} = {en}.A({e})', 'match w {',
                          f'    {en}.A(p) -> return {self.consume("p", t)}',
                          f'    {en}.B -> {{'] + ['        ' + l for l in pre2] + \
                   [f'        return {e2}', '    }', '}'] + pre2 + [f'return {e2}']
            sig = f'func {f}() -> '
            call, want = f'{f}()', v
            mt = None
        text = sig + ts + ' {\n' + '\n'.join('    ' + l for l in body) + '\n}'
        self.need('fn ' + f, text)
        code = [f'println({self.show_fn(t)}({call}))']
        if mt and self.chance(0.5):
            # the ill-typed variant changes the function's declared result
            # type: a top-level line, keyed by its declaration
            alts.append(('decl fn ' + f, sig + self.syn(mt) + ' {\n' +
                         '\n'.join('    ' + l for l in body) + '\n}', 'return type'))
        return Probe('return', [t], code, [self.show(t, want)], alts)

    def p_capture(self):
        r = self.r
        how = r.choice(['val', 'var', 'list', 'returned', 'borrow', 'shared'])
        if how == 'var':
            n = self.fresh('n')
            f = self.fresh('f')
            k = r.randint(1, 4)
            code = [f'var {n} = 0', f'val {f}: func() -> Void = func() {{ {n} += 1 }}']
            code += [f'{f}()'] * k
            code.append(f'println("{{{n}}}")')
            missing_return = (1, code[1].replace(' -> Void', '', 1), 'missing function return type')
            return Probe('capture', [('Fn',)], code, [str(k)], [missing_return])
        if how == 'borrow':
            # a closure passed straight to a callee that only calls it may
            # capture any value, a list included
            t = self.any_type()
            v = self.rand_val(t)
            pre = []
            e = self.expr(t, v, pre)
            x = self.fresh('x')
            self.need('call1', 'func call1(f: func() -> String) -> String {\n    return f()\n}')
            code = pre + [f'val {x}: {self.syn(t)} = {e}',
                          f'println(call1(func() -> String {{ return {self.show_fn(t)}({x}) }}))']
            return Probe('capture', [t, ('Fn',)], code, [self.show(t, v)])
        if how == 'shared':
            o = self.rand_obj('drop', 1)
            fields = self.objs[o]['fields']
            t = ('Shared', o)
            v = self.rand_val(t)
            pre = []
            e = self.expr(t, v, pre)
            h, f = self.fresh('h'), self.fresh('f')
            code = pre + [f'val {h}: {self.syn(t)} = {e}',
                          f'val {f} = func() -> String {{ return {self.show_fn(t)}({h}) }}']
            out = []
            vars_ = [i for i, (m, _) in enumerate(fields) if m == 'var']
            if vars_:
                i = vars_[0]
                nv = self.rand_val(fields[i][1])
                code.append(f'{h}.f{i} = {self.expr(fields[i][1], nv, code)}')
                vals = list(v[1])
                vals[i] = nv
                v = ('O', vals)
            code.append(f'println({f}())')
            out.append(self.show(t, v))
            return Probe('capture', [t, ('Fn',)], code, out)
        t = self.any_type(dupable=True)
        v = self.rand_val(t)
        pre = []
        e = self.expr(t, v, pre)
        x = self.fresh('x')
        sh = self.show_fn(t)
        code = pre + [f'val {x}: {self.syn(t)} = {e}']
        if how == 'val':
            f = self.fresh('f')
            code.append(f'val {f} = func() -> String {{ return {sh}({x}) }}')
            code.append(f'println({f}())')
            return Probe('capture', [t, ('Fn',)], code, [self.show(t, v)])
        if how == 'list':
            fs = self.fresh('fs')
            code.append(f'val {fs}: [func() -> String] = [func() -> String {{ return {sh}({x}) }}, '
                        f'func() -> String {{ return "k" }}]')
            code.append(f'for g in {fs} {{')
            code.append('    println(g())')
            code.append('}')
            return Probe('capture', [t, ('Fn',)], code, [self.show(t, v), 'k'])
        f = self.fresh('mkf')
        self.need('fn ' + f, f'func {f}(a: {self.syn(t)}) -> func() -> String {{\n'
                             f'    return func() -> String {{ return {sh}(a) }}\n}}')
        g = self.fresh('g')
        code.append(f'val {g} = {f}({x})')
        code.append(f'println({g}() + {g}())')
        return Probe('capture', [t, ('Fn',)], code, [self.show(t, v) * 2])

    def p_defer(self):
        t = self.any_type()
        v = self.rand_val(t)
        inner = []
        e = self.expr(t, v, inner)
        x = self.fresh('x')
        sh = self.show_fn(t)
        if self.chance(0.3):
            # defer inside a loop body: runs at the end of each iteration
            code = ['for i in range(2) {'] + ['    ' + l for l in inner + [
                f'val {x}: {self.syn(t)} = {e}', f'defer println("{{i}} " + {sh}({x}))',
                'println("body {i}")']] + ['}']
            out = ['body 0', '0 ' + self.show(t, v), 'body 1', '1 ' + self.show(t, v)]
            return Probe('defer', [t], code, out)
        code = ['{'] + ['    ' + l for l in inner + [
            f'val {x}: {self.syn(t)} = {e}', f'defer println({sh}({x}))',
            'defer println("second")', 'println("body")']] + ['}', 'println("after")']
        return Probe('defer', [t], code, ['body', 'second', self.show(t, v), 'after'])

    def p_assign(self):
        """A `var` field of an object (an optional one included) assigned
        after construction, and an element of a list of objects."""
        r = self.r
        ft = self.any_type(consumable=True)
        if self.chance(0.5) and ft[0] not in ('Opt', 'Tup', 'Fn', 'Weak') and \
                not self.holds_list(ft):
            ft = ('Opt', ft)
        hn = self.fresh('Hd')
        fs = self.syn(ft)
        self.need('obj ' + hn, f'object {hn} {{\n    var f: {fs}\n    var n: Int\n'
                               f'    init(f: {fs}) {{\n        self.f = {self.consume("f", ft)}\n'
                               f'        self.n = 0\n    }}\n}}')
        v0, v1 = self.rand_val(ft), self.rand_val(ft)
        if ft[0] == 'Opt' and self.chance(0.5):
            v0 = None
        o = self.fresh('o')
        code = []
        e0 = self.expr(ft, v0, code)
        code.append(f'var {o} = {hn}({e0})')
        e1 = self.expr(ft, v1, code)
        if self.chance(0.4):
            code.append(f'val tmp: {fs} = {e1}')
            code.append(f'{o}.f = {self.consume("tmp", ft)}')
        else:
            code.append(f'{o}.f = {e1}')
        code.append(f'{o}.n += 1')
        sh = self.show_fn(ft)
        code.append(f'println({sh}({o}.f) + " {{{o}.n}}")')
        out = [self.show(ft, v1) + ' 1']
        if self.chance(0.4):
            hs = self.fresh('hs')
            v2 = self.rand_val(ft)
            code.append(f'var {hs}: [{hn}] = [{hn}({self.expr(ft, v0, code)})]')
            code.append(f'{hs}[0].f = {self.expr(ft, v2, code)}')
            code.append(f'println({sh}({hs}[0].f))')
            out.append(self.show(ft, v2))
        return Probe('assign', [ft], code, out)

    KINDS = (('literal', 3), ('destructure', 4), ('match', 4), ('dispatch', 4), ('copy', 3),
             ('move', 2), ('drop', 4), ('push', 3), ('return', 3), ('capture', 3),
             ('defer', 2), ('assign', 3))

    def held_type(self):
        """A type that holds an interface value by value in an enum payload,
        a fixed array or a bounded vector (#1566), with copyable implementors."""
        r = self.r
        for _ in range(20):
            it = ('Iface', self.rand_iface(1))
            if not self.has(it, 'Box'):
                break
        else:
            raise Bail('no copyable interface')

        def enum_of(payload):
            name = f'E{len(self.enums) + 1}'
            vs = [('V0', [payload] + ([('Int',)] if r.random() < 0.5 else []))]
            if r.random() < 0.7:
                vs.append(('V1', [('String',)] if r.random() < 0.5 else []))
            if r.random() < 0.3:
                vs.append(('V2', [payload, payload]))
            self.enums[name] = vs
            return ('Enum', name)

        k = r.choice(['enum', 'enum', 'vec', 'bvec', 'vec of enum', 'bvec of enum',
                      'enum of vec', 'enum of bvec', 'opt enum', 'opt vec', 'generic enum',
                      'object of enum', 'object of vec'])
        if k == 'enum':
            return enum_of(it)
        if k == 'vec':
            return ('Vec', it)
        if k == 'bvec':
            return ('BVec', it)
        if k == 'vec of enum':
            return ('Vec', enum_of(it))
        if k == 'bvec of enum':
            return ('BVec', enum_of(it))
        if k == 'enum of vec':
            return enum_of(('Vec', it))
        if k == 'enum of bvec':
            return enum_of(('BVec', it))
        if k == 'opt enum':
            return ('Opt', enum_of(it))
        if k == 'opt vec':
            return ('Opt', ('Vec', it))
        if k == 'generic enum':
            self.uses_generics = True
            return ('Mb', it)
        name = 'P' + str(len(self.objs) + 1)
        self.objs[name] = {'kind': 'plain', 'fields': [
            ('val', enum_of(it) if k == 'object of enum' else ('Vec', it)), ('val', ('Int',))]}
        return ('Obj', name)

    def p_held(self):
        """A value that holds an interface value in an enum payload, a fixed
        array or a bounded vector is never copied implicitly (#1566): its
        second owner is written `copy()` or `take()`, and the bare place in
        the same statement is E0328."""
        r = self.r
        t = self.held_type()
        v1, v2 = self.rand_val(t), self.rand_val(t)
        pre = []
        e1 = self.expr(t, v1, pre)
        x, y, c = self.fresh('x'), self.fresh('y'), self.fresh('xs')
        sh, ty = self.show_fn(t), self.syn(t)
        code = pre + [f'val {x}: {ty} = {e1}']
        s1, s2 = self.show(t, v1), self.show(t, v2)
        alts, out = [], []
        how = r.choice(['bind', 'take', 'assign', 'push', 'element', 'map', 'field', 'loop',
                        'return', 'argument'])
        if how == 'bind':
            alts.append((len(code), f'val {y} = {x}', IMPLICIT_COPY))
            code += [f'val {y} = {x}.copy()', f'println({sh}({x}))', f'println({sh}({y}))']
            out = [s1, s1]
        elif how == 'take':
            alts.append((len(code), f'val {y} = {x}', IMPLICIT_COPY))
            code += [f'val {y} = {x}.take()', f'println({sh}({y}))']
            out = [s1]
        elif how == 'assign':
            code.append(f'var {y}: {ty} = {self.expr(t, v2, code)}')
            code.append(f'println({sh}({y}))')
            alts.append((len(code), f'{y} = {x}', IMPLICIT_COPY))
            code += [f'{y} = {x}.copy()', f'println({sh}({y}))', f'println({sh}({x}))']
            out = [s2, s1, s1]
        elif how == 'push':
            code.append(f'var {c}: [{ty}] = []')
            code.append(f'{c}.push({self.expr(t, v2, code)})')
            alts.append((len(code), f'{c}.push({x})', IMPLICIT_COPY))
            code += [f'{c}.push({x}.copy())', f'for q in {c} {{', f'    println({sh}(q))', '}']
            out = [s2, s1]
        elif how == 'element':
            code.append(f'val {c}: [{ty}] = [{self.expr(t, v2, code)}, {x}.copy()]')
            alts.append((len(code), f'val {y} = {c}[1]', IMPLICIT_COPY))
            code += [f'val {y} = {c}[1].copy()', f'println({sh}({y}))',
                     f'println({sh}({c}[0]))', f'println({sh}({c}.get(1)))']
            out = [s1, s2, s1]
        elif how == 'map':
            code.append(f'var {c} = Map[String, {ty}]()')
            code.append(f'{c}.put("a", {self.expr(t, v2, code)})')
            alts.append((len(code), f'{c}.put("b", {x})', IMPLICIT_COPY))
            code.append(f'{c}.put("b", {x}.copy())')
            alts.append((len(code), f'val {y} = {c}.get("b")', IMPLICIT_COPY))
            code += [f'val {y} = {c}.get("b").copy()', f'println({sh}({y}))',
                     f'println({sh}({c}.get("a")))', f'println({sh}({x}))']
            out = [s1, s2, s1]
        elif how == 'field':
            self.uses_generics = True
            w = self.fresh('w')
            alts.append((len(code), f'val {w} = Gb[{ty}]({x})', IMPLICIT_COPY))
            code.append(f'val {w} = Gb[{ty}]({x}.copy())')
            alts.append((len(code), f'val {y} = {w}.v', IMPLICIT_COPY))
            code += [f'val {y} = {w}.v.copy()', f'println({sh}({y}))', f'println({sh}({w}.v))']
            out = [s1, s1]
        elif how == 'loop':
            code.append(f'val {c}: [{ty}] = [{x}.copy(), {self.expr(t, v2, code)}]')
            code.append(f'for q in {c} {{')
            alts.append((len(code), f'    val {y} = q', IMPLICIT_COPY))
            code += [f'    val {y} = q.copy()', f'    println({sh}({y}))', '}']
            out = [s1, s2]
        elif how == 'argument':
            # the copy is a value of its own in the positions that lend a
            # place: an argument, a `match` subject, a loop's sequence
            f = self.fresh('shown')
            self.need('fn ' + f, f'func {f}(a: {ty}) -> String {{\n    return {sh}(a)\n}}')
            code += [f'println({f}({x}.copy()))', f'println({sh}({x}.copy()))',
                     f'println({f}({x}))']
            out = [s1, s1, s1]
        else:
            f = self.fresh('dup')
            self.need('fn ' + f, f'func {f}(a: {ty}) -> {ty} {{\n    return a.copy()\n}}')
            g = self.fresh('dup')
            alts.append(('decl fn ' + g, f'func {g}(a: {ty}) -> {ty} {{\n    return a\n}}',
                         IMPLICIT_COPY))
            self.need('fn ' + g, f'func {g}(a: {ty}) -> {ty} {{\n    return a.copy()\n}}')
            code += [f'println({sh}({f}({x})))', f'println({sh}({g}({x})))']
            out = [s1, s1]
        return Probe('held', [t], code, out, alts)

    def p_inplace(self):
        """A value changed where it is through a place that goes through an
        element (#2322): a list inside a fixed array, a bounded vector or a
        list, bare or in a field of an object (of an object), is pushed to
        by a method call on the place or by a function that takes the place
        as a `var` parameter, and a field of an element is assigned or
        handed to a `var` parameter. The variable is then returned, or
        printed where it is: it holds every change, and every object made
        is dropped once."""
        r = self.r
        el = self.any_type(consumable=True, no_tup=True)
        if self.has(el, 'Weak'):
            # (the handle a weak one is made from is a local of the function
            # the value is returned from)
            raise Bail('weak')
        lt = ('List', el)
        if r.random() < 0.5:
            inner, cell = lt, None
        else:
            cell = 'D' + str(len(self.objs) + 1)
            self.objs[cell] = {'kind': 'drop', 'fields': [('var', lt), ('var', ('Int',))]}
            inner = ('Obj', cell)
        ck = r.choice(['Vec', 'Vec', 'BVec', 'BVec', 'List'])
        ct = (ck, inner)
        root, path = ct, ''
        for _ in range(r.choice([0, 1, 1, 2])):
            hn = 'D' + str(len(self.objs) + 1)
            self.objs[hn] = {'kind': 'drop', 'fields': [('var', root), ('var', ('Int',))]}
            root, path = ('Obj', hn), '.f0' + path
        ts = self.syn(root)

        def fresh_inner():
            xs = ('List', [self.rand_val(el, 2) for _ in range(r.randint(0, 2))])
            return xs if cell is None else ('O', [xs, r.choice(INTS)])

        n = 2 if ck == 'Vec' else r.randint(1, 3)
        elems = [fresh_inner() for _ in range(n)]
        v = ({'Vec': 'V', 'BVec': 'U', 'List': 'List'}[ck], elems)
        for _ in range(path.count('.f0')):
            v = ('O', [v, r.choice(INTS)])

        g = self.fresh('g')
        body = []
        body.append(f'var {g}: {ts} = {self.expr(root, v, body)}')
        em = self.mang(el)
        for _ in range(r.randint(1, 4)):
            i = r.randrange(n)
            place = f'{g}{path}[{i}]'
            target = elems[i]
            xs = target[1] if cell is None else target[1][0][1]
            times = 1
            lines = []
            how = r.choice(['push', 'var list', 'var cell', 'field', 'var field'])
            if cell is None and how in ('var cell', 'field', 'var field'):
                how = r.choice(['push', 'var list'])
            lp = place if cell is None else place + '.f0'
            if r.random() < 0.3:
                times = 2
            if how in ('push', 'var list', 'var cell'):
                nv = self.rand_val(el, 2)
                e = self.expr(el, nv, lines)
                for _ in range(times):
                    xs.append(nv)
            if how == 'push':
                lines.append(f'{lp}.push({e})')
            elif how == 'var list':
                self.need('fn app_' + em,
                          f'func app_{em}(var xs: {self.syn(lt)}, x: {self.syn(el)}) {{\n'
                          f'    xs.push({self.consume("x", el)})\n}}')
                lines.append(f'app_{em}({lp}, {e})')
            elif how == 'var cell':
                self.need('fn bump_' + cell,
                          f'func bump_{cell}(var c: {cell}, x: {self.syn(el)}) {{\n'
                          f'    c.f0.push({self.consume("x", el)})\n    c.f1 += 1\n}}')
                lines.append(f'bump_{cell}({place}, {e})')
                target[1][1] += times
            elif how == 'field':
                lines.append(f'{place}.f1 += 3')
                target[1][1] += 3 * times
            else:
                self.need('fn inc', 'func inc(var k: Int) {\n    k += 1\n}')
                lines.append(f'inc({place}.f1)')
                target[1][1] += times
            if times == 2:
                lines = ['for j in range(2) {'] + ['    ' + l for l in lines] + ['}']
            body += lines
        sh = self.show_fn(root)
        want = self.show(root, v)
        if r.random() < 0.7:
            f = self.fresh('mk')
            if r.random() < 0.4:
                body.append(f'println({sh}({g}))')
                out = [want, want]
            else:
                out = [want]
            body.append(f'return {g}')
            self.need('fn ' + f, f'func {f}() -> {ts} {{\n' +
                      '\n'.join('    ' + l for l in body) + '\n}')
            w = self.fresh('w')
            code = [f'val {w} = {f}()', f'println({sh}({w}))']
        else:
            code = body + [f'println({sh}({g}))']
            out = [want]
        return Probe('inplace', [root], code, out)

    def program(self, nprobes=None, only=None):
        r = self.r
        kinds = [(k, w) for k, w in self.KINDS if only is None or k in only]
        total = sum(w for _, w in kinds)
        n = nprobes if nprobes is not None else r.randint(3, 7)
        if not kinds:
            n = 0
        for _ in range(n):
            x = r.random() * total
            for k, w in kinds:
                x -= w
                if x <= 0:
                    break
            for _ in range(20):
                try:
                    p = getattr(self, 'p_' + k)()
                    break
                except Bail:
                    continue
            else:
                raise Bail('no probe')
            p.name = f'probe{len(self.probes) + 1}'
            self.probes.append(p)
        # The `held` probe comes last and from its own stream: what the
        # stream of the seed drew above is what it drew before #1566.
        hr = self.held_rng
        if hr is not None and (only is None or 'held' in only) and (
                not kinds or hr.random() < 0.5):
            # (an attempt that fails leaves the program as it was)
            keep = (dict(self.objs), dict(self.enums), dict(self.ifaces), dict(self.decls),
                    set(self.shows), self.k, self.uses_generics)
            self.r = hr
            try:
                p = self.p_held()
                p.name = f'probe{len(self.probes) + 1}'
                self.probes.append(p)
            except (Bail, RecursionError):
                (self.objs, self.enums, self.ifaces, self.decls, self.shows, self.k,
                 self.uses_generics) = keep
            finally:
                self.r = r
        # The `inplace` probe likewise, after it (#2322).
        ir = self.inplace_rng
        if ir is not None and (only is None or 'inplace' in only) and (
                not kinds or ir.random() < 0.5):
            keep = (dict(self.objs), dict(self.enums), dict(self.ifaces), dict(self.decls),
                    set(self.shows), self.k, self.uses_generics)
            self.r = ir
            try:
                p = self.p_inplace()
                p.name = f'probe{len(self.probes) + 1}'
                self.probes.append(p)
            except (Bail, RecursionError):
                (self.objs, self.enums, self.ifaces, self.decls, self.shows, self.k,
                 self.uses_generics) = keep
            finally:
                self.r = r
        self.declare_types()

    # ------------------------------------------------------------- render

    def render(self, probes=None, alt=None):
        """The program with the given probes (default all); alt: (probe,
        alt index) for an ill-typed variant."""
        probes = self.probes if probes is None else probes
        decls = dict(self.decls)
        bodies = {}
        for p in probes:
            code = list(p.code)
            if alt is not None and alt[0] is p:
                where, text, _ = p.alts[alt[1]]
                if isinstance(where, str):
                    decls[where[5:]] = text
                else:
                    code[where] = text
            bodies[p.name] = code
        lines = ['var made = 0', 'var dropped = 0', '']
        for text in decls.values():
            lines += text.split('\n') + ['']
        for p in probes:
            lines.append(f'func {p.name}() {{')
            lines += ['    ' + l for l in bodies[p.name]]
            lines += ['}', '']
        lines.append('func main() {')
        for p in probes:
            lines.append(f'    {p.name}()')
            lines.append('    println("live {made - dropped}")')
        lines.append('}')
        return '\n'.join(lines) + '\n'

    def expected(self, probes=None):
        probes = self.probes if probes is None else probes
        out = []
        for p in probes:
            out += p.out
            out.append('live 0')
        return out


# Operations to restrict generation to (`shape_fuzz.py run ... --only`).
ONLY = None


def generate(seed, maxdepth=3, nprobes=None, only=None):
    """The program of a seed (and a maximum type depth)."""
    only = only or ONLY
    for attempt in range(50):
        g = Gen(random.Random(f'shapes-{seed}-{maxdepth}-{attempt}'), maxdepth)
        g.held_rng = random.Random(f'shapes-held-{seed}-{maxdepth}-{attempt}')
        g.inplace_rng = random.Random(f'shapes-inplace-{seed}-{maxdepth}-{attempt}')
        try:
            g.program(nprobes, only)
        except (Bail, RecursionError):
            continue
        if len(g.render()) > 80000:
            continue
        return g
    raise RuntimeError(f'seed {seed}: no program')
