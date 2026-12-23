#!/usr/bin/env python3
"""The matrix behind accept/collections/narrowed_optional_returned.iron and
accept/objects/narrowed_optional_returned.iron (#2752): kinds of value by
ways of returning an optional local that a null test narrowed.

Usage: narrowed_return_matrix.py fixtures CORPUS_DIR   rewrites the two .iron files
                                                       (their .expected is the output of a
                                                       run that valgrind finds clean)
       narrowed_return_matrix.py programs OUT_DIR      one program for each cell, also the
                                                       cells a fixture cannot hold (a
                                                       parameter, a global, a field, a
                                                       captured binding), for comparing two
                                                       compilers
"""
import os
import re
import sys

PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Res {
    val id: Int
    drop { println("drop res {self.id}") }
}
nocopy object Tok {
    val id: Int
    drop { println("drop tok {self.id}") }
}
interface Shape {
    readonly func area() -> Int
}
object Square impl Shape {
    val side: Int
    val label: String
    readonly func area() -> Int { return self.side * self.side }
    drop { println("drop square {self.side}") }
}
object Bag {
    val items: [String]
    val n: Int
}
object Wrap {
    val t: Tok
    val n: Int
}
func make(n: Int) -> Shape { return Square(n, name(n)) }
enum Source {
    Feed(String),
    Order(Int),
    System,
}
enum Hold {
    Has(Tok),
    Empty,
}
func show_source(s: Source) -> String {
    match s {
        Source.Feed(t) -> { return t }
        Source.Order(n) -> { return "order {n}" }
        Source.System -> { return "system" }
    }
}
func show_hold(h: Hold) -> Int {
    match h {
        Hold.Has(t) -> { return t.id }
        Hold.Empty -> { return 0 }
    }
}
func mk_set(i: Int) -> Set[String] {
    var s = Set[String]()
    s.add(name(i))
    return s
}
func counter(n: Int) -> func() -> Int {
    val s = name(n)
    return func() -> Int { return s.len() + n }
}
'''
# kind: (type, ctor(i), show(r))
KINDS = {
 'list_string': ('[String]', lambda i: f'[name({i}), name({i}0)]', '{r.len()} {r[0]}'),
 'list_res':    ('[Res]', lambda i: f'[Res({i}), Res({i}0)]', '{r.len()} {r[0].id}'),
 'list_tok':    ('[Tok]', lambda i: f'[Tok({i})]', '{r.len()} {r[0].id}'),
 'list_list':   ('[[String]]', lambda i: f'[[name({i})]]', '{r.len()} {r[0][0]}'),
 'iface':       ('Shape', lambda i: f'make({i})', '{r.area()}'),
 'tok':         ('Tok', lambda i: f'Tok({i})', '{r.id}'),
 'res':         ('Res', lambda i: f'Res({i})', '{r.id}'),
 'bag':         ('Bag', lambda i: f'Bag([name({i})], {i})', '{r.items[0]} {r.n}'),
 'wrap':        ('Wrap', lambda i: f'Wrap(Tok({i}), {i})', '{r.t.id} {r.n}'),
 'tuple':       ('([String], Int)', lambda i: f'([name({i})], {i})', 'TUPLE'),
 'tuple_tok':   ('(Tok, Int)', lambda i: f'(Tok({i}), {i})', 'TUPLE'),
 'string':      ('String', lambda i: f'name({i})', '{r}'),
 'map':         ('Map[String, [String]]', lambda i: f'mk_map({i})', '{r.len()}'),
 'shared_res':  ('shared Res', lambda i: f'shared Res({i})', '{r.id}'),
 'enum':        ('Source', lambda i: f'Source.Feed(name({i}))', '{show_source(r)}'),
 'enum_tok':    ('Hold', lambda i: f'Hold.Has(Tok({i}))', '{show_hold(r)}'),
 'farr':        ('[String; 2]', lambda i: f'[name({i}), name({i}0)]', '{r[0]}'),
 'farr_res':    ('[Res; 2]', lambda i: f'[Res({i}), Res({i}0)]', '{r[0].id}'),
 'set':         ('Set[String]', lambda i: f'mk_set({i})', '{r.len()}'),

 'int':         ('Int', lambda i: f'{i}', '{r}'),
}
MAP = '''func mk_map(i: Int) -> Map[String, [String]] {
    var m = Map[String, [String]]()
    m.put("k", [name(i)])
    return m
}
'''
def body(way, T, C):
    c1, c2 = C(1), C(2)
    if way == 'then':       return f'-> {T}', f'    val o: {T}? = {c1}\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'then_var':   return f'-> {T}', f'    var o: {T}? = null\n    o = {c1}\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'early':      return f'-> {T}', f'    val o: {T}? = {c1}\n    if o == null {{ return {c2} }}\n    return o'
    if way == 'opt':        return f'-> {T}?', f'    val o: {T}? = {c1}\n    if o != null {{ return o }}\n    return null'
    if way == 'opt_early_var': return f'-> {T}?', f'    var o: {T}? = null\n    o = {c1}\n    if o == null {{ return null }}\n    return o'
    if way == 'cleanup':    return f'-> {T}', f'    val extra = [name(9)]\n    val o: {T}? = {c1}\n    val more = Res(77)\n    if o != null {{ return o }}\n    println("{{extra.len()}} {{more.id}}")\n    return {c2}'
    if way == 'defer_other':return f'-> {T}', f'    defer println("deferred")\n    val o: {T}? = {c1}\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'defer_named':return f'-> {T}', f'    var o: {T}? = null\n    o = {c1}\n    defer println("deferred {{o != null}}")\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'defer_named_val':return f'-> {T}', f'    val o: {T}? = {c1}\n    defer println("deferred {{o != null}}")\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'defer_writes':return f'-> {T}', f'    var o: {T}? = null\n    o = {c1}\n    defer {{ o = {C(3)} }}\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'loop':       return f'-> {T}', f'    var o: {T}? = null\n    var i = 0\n    while i < 3 {{\n        if o != null {{ return o }}\n        o = {c1}\n        i += 1\n    }}\n    return {c2}'
    if way == 'reassigned': return f'-> {T}', f'    var o: {T}? = {c1}\n    o = {C(4)}\n    if o != null {{ return o }}\n    return {c2}'
    if way == 'and_cond':   return f'-> {T}', f'    val o: {T}? = {c1}\n    val k = 3\n    if o != null and k > 2 {{ return o }}\n    return {c2}'
    if way == 'nested':     return f'-> {T}', f'    val o: {T}? = {c1}\n    if o != null {{\n        val inner = [name(8)]\n        if inner.len() > 0 {{ return o }}\n    }}\n    return {c2}'
    if way == 'param':      return f'-> {T}', None
    raise SystemExit(way)
WAYS = ['then','then_var','early','opt','opt_early_var','cleanup','defer_other','defer_named','defer_named_val','defer_writes','loop','reassigned','and_cond','nested','lambda_own','destructured','lambda_captured','param','global_val','field']
def program(kind, way):
    T, C, show = KINDS[kind]
    pre = PRE + (MAP if kind == 'map' else '')
    opt = way.startswith('opt')
    if show == 'TUPLE':
        use = ('    val r = get()\n    println("got {r != null}")\n' if opt else '    val (ra, rb) = get()\n    println("got {rb}")\n')
    else:
      use = (f'    val r = get()\n    if r != null {{ println("got {show}") }}\n' if opt else f'    val r = get()\n    println("got {show}")\n')
    if way == 'lambda_own':
        _, b = body('then', T, C)
        b = b.replace('\n', '\n    ')
        return pre + f'func run(f: func() -> {T}) -> {T} {{ return f() }}\nfunc get() -> {T} {{\n    return run(func() -> {T} {{\n    {b}\n    }})\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'
    if way == 'lambda_captured':
        return pre + f'func run(f: func() -> {T}) -> {T} {{ return f() }}\nfunc get() -> {T} {{\n    val o: {T}? = {C(1)}\n    return run(func() -> {T} {{\n        if o != null {{ return o }}\n        return {C(2)}\n    }})\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'
    if way == 'param':
        return pre + f'func pick(o: {T}?) -> {T} {{\n    if o != null {{ return o }}\n    return {C(2)}\n}}\nfunc get() -> {T} {{ return pick({C(1)}) }}\nfunc main() {{\n{use}    println("end")\n}}\n'
    if way == 'global_val':
        return pre + f'val g: {T}? = {C(1)}\nfunc get() -> {T} {{\n    if g != null {{ return g }}\n    return {C(2)}\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'
    if way == 'destructured':
        return pre + f'func pair() -> ({T}?, Int) {{ return ({C(1)}, 7) }}\nfunc get() -> {T} {{\n    val (o, n) = pair()\n    println("with {{n}}")\n    if o != null {{ return o }}\n    return {C(2)}\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'
    if way == 'field':
        return pre + f'object Slot {{\n    val o: {T}?\n}}\nfunc get() -> {T} {{\n    val s = Slot({C(1)})\n    if s.o != null {{ return s.o }}\n    return {C(2)}\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'
    sig, b = body(way, T, C)
    return pre + f'func get() {sig} {{\n{b}\n}}\nfunc main() {{\n{use}    println("end")\n}}\n'

ALL = ['list_string','list_res','list_tok','list_list','iface','tok','res','bag','wrap','tuple','tuple_tok','string','map','set','enum','enum_tok','farr','farr_res','shared_res']
FIXTURE_WAYS = ['then','then_var','early','opt','opt_early_var','cleanup','defer_other','defer_named_val','defer_named','defer_writes','loop','reassigned','and_cond','nested','lambda_own','destructured']
NOCOPY = {'tok','wrap','tuple_tok','enum_tok'}
HEAD = '''// An optional local that a null test narrowed is returned: `return o` moves
// the binding to the caller, as it moves a local that is not optional
// (#2752, #2162). The value is given to the caller once: a list is not
// freed with the local, an interface value is not copied, and a `nocopy`
// value has one owner and is dropped once. Kinds of value by ways of
// reaching the return (a part of a destructuring `val` is such a local); each line of a `drop` block is printed once for
// each value. A `var` that a deferred statement names does not move
// (#2743): its list is taken and any other value is copied.
'''


def fixture(area):
    out = [HEAD, PRE, MAP if area == 'collections' else '']
    main = []
    for k in [x for x in ALL if x.startswith(('list', 'farr', 'map', 'set', 'string', 'tuple')) == (area == 'collections')]:
        for w in FIXTURE_WAYS:
            if w in ('defer_named', 'defer_writes') and k in NOCOPY:
                continue   # E0286: the reject fixtures
            p = program(k, w)
            text = p[len(PRE) + (len(MAP) if k == 'map' else 0):]
            tag = f'{k}_{w}'
            text = re.sub(r'\bget\b', f'get_{tag}', text)
            text = re.sub(r'\brun\b', f'run_{tag}', text)
            text = re.sub(r'\bpair\b', f'pair_{tag}', text)
            text = text.replace('func main() {', f'func use_{tag}() {{')
            out.append(text)
            main.append(f'    println("-- {k} {w}")\n    use_{tag}()\n')
    out.append('func main() {\n' + ''.join(main) + '}\n')
    return '\n'.join(out)


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ('fixtures', 'programs'):
        print(__doc__)
        return 2
    if sys.argv[1] == 'fixtures':
        for area in ('collections', 'objects'):
            path = os.path.join(sys.argv[2], 'accept', area, 'narrowed_optional_returned.iron')
            with open(path, 'w', encoding='utf-8') as f:
                f.write(fixture(area))
        return 0
    os.makedirs(sys.argv[2], exist_ok=True)
    for k in KINDS:
        for w in WAYS:
            with open(os.path.join(sys.argv[2], f'{k}__{w}.iron'), 'w', encoding='utf-8') as f:
                f.write(program(k, w))
    return 0


if __name__ == '__main__':
    sys.exit(main())
