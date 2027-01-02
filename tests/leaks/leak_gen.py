#!/usr/bin/env python3
"""Generator of the leak programs (#1785).

A leak program runs a set of *scenarios* over one *kind* of value, each
scenario a function `sN(i: Int) -> Int` that creates values of the kind,
uses, passes, stores, replaces and drops them, and returns to its caller
with nothing left alive. `main` calls the scenarios in a loop:

    prog ITERS [SCENARIO]

and prints one line when it is done:

    LEAKRUN iters=N early=PAGES late=PAGES made=A dropped=B acc=C

`early` and `late` are the resident pages of the process after a quarter of
the iterations and after the last one: the second field of
/proc/self/statm, and where there is no such file (macOS) the number the
runner answers when the program, started with LEAK_RSS=ask, writes the line
`LEAKRSS?` (-1 when nothing answers). `made` and `dropped` count the
constructions and copies of the objects with a `drop` block and the runs of
that block: they are equal when every value was destroyed exactly once.
tests/leaks/leak_run.py builds the programs, runs them natively for the
resident memory and the counts, and under valgrind for what is still
allocated at exit.

A kind is a type with three operations: `mk_K(i)` makes a fresh value,
`use_K(x)` reads one and returns an Int, and a way to give a value a second
owner (`x` where the language copies implicitly, `x.copy()` where it does
not). Kinds are built from base kinds (strings, objects with and without
`drop`, an object owning a list and a map, an interface value, an enum with
payloads, closures, shared and weak handles) by wrappers (list, optional,
map value, map key, set, object field, generic object, enum payload, tuple,
shared, closure capture, interface implementor, and by name only an array
of fixed size), so the fixed list below and the random kinds of `--seed` are compositions the generator did not
write out by hand.

    leak_gen.py --list                     the names of the fixed programs
    leak_gen.py NAME                       print the program NAME
    leak_gen.py --manifest NAME            its scenarios, as JSON
    leak_gen.py --seed N [--manifest]      a program over a random kind
"""
import json
import random
import re
import sys

# ------------------------------------------------------------------ kinds


class Kind:
    """A type of the generated program and how to make, read and copy it."""

    def __init__(self, kid, ty, decls, deps=(), implicit=True, capture=True,
                 hashable=False, listable=True, obj=False, counted=False,
                 nullable=False, depth=0, copy=True, optcopy=False, inline=None,
                 single=False, io=False):
        self.id = kid
        self.ty = ty
        self.own_decls = decls
        self.deps = list(deps)
        self.implicit = implicit    # `val b = a` copies
        self.copy = copy            # otherwise `a.copy()` does, if anything
        self.optcopy = optcopy      # `a.copy()` also works on a `T?` of it
        self.inline = inline        # reads a value through a shared handle
        self.capture = capture      # a stored closure may capture a binding
        self.hashable = hashable    # may be a map key or a set item
        self.listable = listable    # may be a list element or a map value
        self.obj = obj              # an object type (heap, shared T(...))
        self.counted = counted      # holds an object that counts its drops
        self.nullable = nullable    # the type is already a `T?`
        self.depth = depth
        # one owner: no copy of a value, or of a list or a map of them, and a
        # function returns one it makes, not one it bound (manual 6.7)
        self.single = single or any(d.single for d in self.deps)
        # reading one is I/O, which a `readonly` method may not do (E0278)
        self.io = io or any(d.io for d in self.deps)

    def mk(self, e):
        return 'mk_%s(%s)' % (self.id, e)

    def use(self, x):
        return 'use_%s(%s)' % (self.id, x)

    def dup(self, x):
        """A second owner of the value in x; None when the language has no
        way to write one (an enum that holds a list has no copy())."""
        if self.implicit:
            return x
        return '%s.copy()' % x if self.copy else None

    def give(self, x):
        """The value in x, given to the caller."""
        return self.mk('i + 11') if self.single else x

    def opt_ty(self):
        return self.ty + '?'

    def optable(self):
        # `func() -> Int?` returns an optional and there is no way to write
        # an optional function or an optional weak handle.
        return not (self.nullable or self.ty.startswith('func') or self.ty.startswith('weak'))

    def decls(self, seen=None):
        seen = seen if seen is not None else []
        for d in self.deps:
            d.decls(seen)
        for text in self.own_decls:
            if text not in seen:
                seen.append(text)
        return seen


PRELUDE = '''import atomic
import io
import os
import time

val made = AtomicInt.new(0)
val dropped = AtomicInt.new(0)

// Tasks that nothing awaits: counted when started and as their last
// statement, so that main can wait for them before it reads the counts
// and lets the globals go.
val expected = AtomicInt.new(0)
val finished = AtomicInt.new(0)

func text(i: Int) -> String {
    return "payload-string-number-{i}-{i * 7919}"
}'''

RES_DECL = '''object Res {
    val name: String
    val n: Int
    copy {
        made.add(1)
    }
    drop {
        dropped.add(1)
    }
}

func mk_res(i: Int) -> Res {
    made.add(1)
    return Res(text(i), i)
}

func use_res(x: Res) -> Int {
    return x.name.len() + x.n % 7
}'''


def k_str():
    return Kind('str', 'String', ['''func mk_str(i: Int) -> String {
    return text(i)
}

func use_str(x: String) -> Int {
    return x.len()
}'''], hashable=True)


def k_res():
    return Kind('res', 'Res', [RES_DECL], obj=True, counted=True, optcopy=True,
                inline=lambda x: '%s.name.len() + %s.n %% 7' % (x, x))


def k_plain():
    return Kind('plain', 'Plain', ['''object Plain {
    val a: String
    val b: String
    val n: Int
}

func mk_plain(i: Int) -> Plain {
    return Plain(text(i), "b{i}", i)
}

func use_plain(x: Plain) -> Int {
    return x.a.len() + x.b.len() + x.n % 3
}'''], obj=True, optcopy=True,
                inline=lambda x: '%s.a.len() + %s.b.len() + %s.n %% 3' % (x, x, x))


def k_bag():
    return Kind('bag', 'Bag', [RES_DECL, '''object Bag {
    var label: String
    var items: [String]
    var tags: Map[String, Int]
    var res: Res
    init(i: Int) {
        self.label = text(i)
        self.items = [text(i), text(i + 1)]
        self.tags = Map()
        self.tags.put(text(i), i)
        self.res = mk_res(i)
    }
}

func mk_bag(i: Int) -> Bag {
    return Bag(i)
}

func use_bag(x: Bag) -> Int {
    return x.label.len() + x.items.len() + x.tags.len() + use_res(x.res)
}'''], implicit=False, capture=False, obj=True, counted=True, optcopy=True,
                inline=lambda x: '%s.label.len() + %s.items.len() + %s.tags.len()' % (x, x, x))


def k_shape():
    return Kind('shape', 'Shape', [RES_DECL, '''interface Shape {
    readonly func area() -> Int
}

object Circle impl Shape {
    val name: String
    val r: Int
    readonly func area() -> Int {
        return self.name.len() + self.r % 5
    }
}

object Crate impl Shape {
    val inner: Res
    val sides: [Int]
    readonly func area() -> Int {
        return use_res(self.inner) + self.sides.len()
    }
}

func mk_shape(i: Int) -> Shape {
    if i % 2 == 0 {
        return Circle(text(i), i)
    }
    return Crate(mk_res(i), [i, i + 1, i + 2])
}

func use_shape(x: Shape) -> Int {
    return x.area()
}'''], implicit=False, capture=False, counted=True, optcopy=True,
                inline=lambda x: '%s.area()' % x)


def k_ev():
    return Kind('ev', 'Ev', [RES_DECL, '''enum Ev {
    Quiet,
    Note(String),
    Item(Res),
    Many([String]),
    Both(String, Res),
}

func mk_ev(i: Int) -> Ev {
    if i % 5 == 0 {
        return Ev.Quiet
    }
    if i % 5 == 1 {
        return Ev.Note(text(i))
    }
    if i % 5 == 2 {
        return Ev.Item(mk_res(i))
    }
    if i % 5 == 3 {
        return Ev.Many([text(i), text(i + 1)])
    }
    return Ev.Both(text(i), mk_res(i))
}

func use_ev(x: Ev) -> Int {
    match x {
        Ev.Quiet -> return 1
        Ev.Note(s) -> return s.len()
        Ev.Item(r) -> return use_res(r)
        Ev.Many(xs) -> return xs.len()
        Ev.Both(s, r) -> return s.len() + use_res(r)
    }
    return 0
}'''], implicit=False, capture=False, counted=True, copy=False)


def k_clo():
    return Kind('clo', 'func() -> Int', [RES_DECL, '''func mk_clo(i: Int) -> func() -> Int {
    val s = text(i)
    val r = mk_res(i)
    val h = shared mk_res(i + 1)
    var calls = 0
    return func() -> Int {
        calls += 1
        return s.len() + use_res(r) + h.name.len() + calls
    }
}

func use_clo(x: func() -> Int) -> Int {
    return x()
}'''], counted=True)


def k_shres():
    return Kind('shres', 'shared Res', [RES_DECL, '''func mk_shres(i: Int) -> shared Res {
    return shared mk_res(i)
}

func use_shres(x: shared Res) -> Int {
    return x.name.len() + x.n % 7
}'''], counted=True)


def k_shlist():
    return Kind('shlist', 'shared [String]', ['''func mk_shlist(i: Int) -> shared [String] {
    val xs: shared [String] = shared [text(i), text(i + 1)]
    xs.push(text(i + 2))
    return xs
}

func use_shlist(x: shared [String]) -> Int {
    return x.len() + x[0].len()
}'''])


def k_weak():
    return Kind('weak', 'weak Res', [RES_DECL, '''func mk_weak(i: Int) -> weak Res {
    val s = shared mk_res(i)
    return s.weak()
}

func use_weak(x: weak Res) -> Int {
    val s = x.shared()
    if s != null {
        return s.name.len()
    }
    return 1
}'''], counted=True)


# Kinds with a single owner (#2456): no scenario copies one. A value is moved
# into what keeps it, and lent to what reads it.

def k_own():
    """An object declared `nocopy`, with a `drop` block and a list."""
    return Kind('own', 'Own', [RES_DECL, '''nocopy object Own {
    var items: [String]
    var res: Res
    init(i: Int) {
        self.items = [text(i), text(i + 1)]
        self.res = mk_res(i)
        made.add(1)
    }
    drop {
        dropped.add(1)
    }
}

func mk_own(i: Int) -> Own {
    return Own(i)
}

func use_own(x: Own) -> Int {
    return x.items.len() + x.res.name.len()
}'''], single=True, implicit=False, capture=False, copy=False, obj=True, counted=True,
                inline=lambda x: '%s.items.len() + %s.res.name.len()' % (x, x))


def k_mtx():
    return Kind('mtx', 'Mutex[Res]', [RES_DECL, '''func mk_mtx(i: Int) -> Mutex[Res] {
    return Mutex(mk_res(i))
}

func use_mtx(x: Mutex[Res]) -> Int {
    x.lock().set(mk_res(3))
    return use_res(x.lock().get())
}'''], single=True, implicit=False, copy=False, counted=True,
                inline=lambda x: '%s.lock().get().name.len()' % x)


def k_rwl():
    return Kind('rwl', 'RWLock[[String]]', ['''func mk_rwl(i: Int) -> RWLock[[String]] {
    return RWLock([text(i)])
}

func use_rwl(x: RWLock[[String]]) -> Int {
    x.write().set([text(1), text(2)])
    return x.read().get().len()
}'''], single=True, implicit=False, copy=False,
                inline=lambda x: '%s.read().get().len()' % x)


def k_chn():
    """A channel, which keeps one item more each time it is used."""
    return Kind('chn', 'Channel[Res]', [RES_DECL, '''func mk_chn(i: Int) -> Channel[Res] {
    return Channel[Res](64)
}

func use_chn(x: Channel[Res]) -> Int {
    x.send(mk_res(7))
    x.send(mk_res(8))
    val r = x.recv()
    return use_res(r)
}'''], single=True, implicit=False, copy=False, counted=True)


# A file that is not closed is one descriptor less: a run of some thousand
# rounds stops when there is none left (`expect`).
def k_file():
    return Kind('file', 'shared FileHandle', ['import filehandle', '''func mk_file(i: Int) -> shared FileHandle {
    return FileHandle.open("/dev/null", OpenMode.Read).expect("a file")
}

func use_file(x: shared FileHandle) -> Int {
    return x.read(4).expect("a read").len() + 1
}'''], io=True)


def k_rdr():
    """A reader of lines, which has a file and a buffer."""
    return Kind('rdr', 'LineReader', ['import filehandle', '''func mk_rdr(i: Int) -> LineReader {
    return LineReader.open("/dev/null").expect("a file")
}

func use_rdr(x: LineReader) -> Int {
    return x.at % 7 + 1
}'''], single=True, io=True, implicit=False, capture=False, copy=False, obj=True,
                inline=lambda x: '%s.at %% 7' % x)


BASE = {
    'str': k_str, 'res': k_res, 'plain': k_plain, 'bag': k_bag,
    'shape': k_shape, 'ev': k_ev, 'clo': k_clo, 'shres': k_shres,
    'shlist': k_shlist, 'weak': k_weak,
    'own': k_own, 'mtx': k_mtx, 'rwl': k_rwl, 'chn': k_chn, 'file': k_file,
    'rdr': k_rdr,
}


def w_list(k):
    kid = 'l_' + k.id
    ty = '[%s]' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    var xs: %(ty)s = []
    xs.push(%(mk0)s)
    xs.push(%(mk1)s)
    xs.push(%(mk2)s)
    return xs
}

func use_%(id)s(xs: %(ty)s) -> Int {
    var t = xs.len()
    for x in xs {
        t += %(use)s
    }
    return t
}''' % dict(id=kid, ty=ty, mk0=k.mk('i'), mk1=k.mk('i + 1'), mk2=k.mk('i + 2'),
            use=k.use('x'))], deps=[k], implicit=False, capture=False,
                counted=k.counted, depth=k.depth + 1, copy=k.dup('x') is not None,
                inline=lambda x: '%s.len()' % x)


def w_opt(k):
    kid = 'o_' + k.id
    ty = k.opt_ty()
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    if i %% 3 == 0 {
        return null
    }
    return %(mk)s
}

func use_%(id)s(x: %(ty)s) -> Int {
    if x != null {
        return %(use)s
    }
    return 0
}''' % dict(id=kid, ty=ty, mk=k.mk('i'), use=k.use('x'))], deps=[k],
                implicit=k.implicit, capture=k.capture, listable=k.listable,
                counted=k.counted, nullable=True, depth=k.depth + 1, copy=k.optcopy)


def w_mapv(k):
    kid = 'm_' + k.id
    ty = 'Map[String, %s]' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    var m: %(ty)s = Map()
    m.put(text(i), %(mk0)s)
    m.put("k{i %% 4}", %(mk1)s)
    m.put(text(i), %(mk2)s)
    return m
}

func use_%(id)s(m: %(ty)s) -> Int {
    var t = m.len()
    for (k, v) in m {
        t += k.len() + %(use)s
    }
    return t
}''' % dict(id=kid, ty=ty, mk0=k.mk('i'), mk1=k.mk('i + 1'), mk2=k.mk('i + 2'),
            use=k.use('v'))], deps=[k], implicit=False, capture=False,
                counted=k.counted, depth=k.depth + 1, copy=k.dup('x') is not None,
                inline=lambda x: '%s.len()' % x)


def w_mapk(k):
    kid = 'mk_' + k.id
    ty = 'Map[%s, Int]' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    var m: %(ty)s = Map()
    m.put(%(mk0)s, i)
    m.put(%(mk1)s, i + 1)
    m.put(%(mk0)s, i + 2)
    return m
}

func use_%(id)s(m: %(ty)s) -> Int {
    var t = m.len()
    for (k, v) in m {
        t += %(use)s + v %% 3
    }
    return t
}''' % dict(id=kid, ty=ty, mk0=k.mk('i'), mk1=k.mk('i + 1'), use=k.use('k'))],
                deps=[k], implicit=False, capture=False, counted=k.counted,
                depth=k.depth + 1, inline=lambda x: '%s.len()' % x)


def w_set(k):
    kid = 'set_' + k.id
    ty = 'Set[%s]' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    var s: %(ty)s = Set()
    s.add(%(mk0)s)
    s.add(%(mk1)s)
    s.add(%(mk0)s)
    return s
}

func use_%(id)s(s: %(ty)s) -> Int {
    var t = s.len()
    if s.has(%(mk2)s) {
        t += 1
    }
    return t
}''' % dict(id=kid, ty=ty, mk0=k.mk('i'), mk1=k.mk('i + 1'), mk2=k.mk('1'))], deps=[k],
                implicit=False, capture=False, counted=k.counted,
                depth=k.depth + 1, inline=lambda x: '%s.len()' % x)


def w_hold(k):
    kid = 'h_' + k.id
    ty = 'Hold_%s' % k.id
    return Kind(kid, ty, ['''object %(ty)s {
    val slot: %(kty)s
    val n: Int
}

func mk_%(id)s(i: Int) -> %(ty)s {
    return %(ty)s(%(mk)s, i)
}

func use_%(id)s(x: %(ty)s) -> Int {
    return %(use)s + x.n %% 3
}''' % dict(id=kid, ty=ty, kty=k.ty, mk=k.mk('i'), use=k.use('x.slot'))],
                deps=[k], implicit=k.implicit, capture=k.capture and not k.single, obj=True,
                counted=k.counted, depth=k.depth + 1, copy=k.dup('x') is not None,
                optcopy=k.dup('x') is not None,
                inline=lambda x: '%s + %s.n %% 3' % (k.use(x + '.slot'), x))


def w_cell(k):
    kid = 'g_' + k.id
    ty = 'Cell[%s]' % k.ty
    return Kind(kid, ty, ['''object Cell[T] {
    val v: T
    val n: Int
}''', '''func mk_%(id)s(i: Int) -> %(ty)s {
    return Cell(%(mk)s, i)
}

func use_%(id)s(x: %(ty)s) -> Int {
    return %(use)s + x.n %% 3
}''' % dict(id=kid, ty=ty, mk=k.mk('i'), use=k.use('x.v'))], deps=[k],
                implicit=k.implicit, capture=k.capture and not k.single, obj=True,
                counted=k.counted, depth=k.depth + 1, copy=k.dup('x') is not None,
                optcopy=k.dup('x') is not None,
                inline=lambda x: '%s + %s.n %% 3' % (k.use(x + '.v'), x))


def w_enum(k):
    kid = 'e_' + k.id
    ty = 'En_%s' % k.id
    return Kind(kid, ty, ['''enum %(ty)s {
    Empty,
    Full(%(kty)s),
    Pair(%(kty)s, Int),
}

func mk_%(id)s(i: Int) -> %(ty)s {
    if i %% 3 == 0 {
        return %(ty)s.Empty
    }
    if i %% 3 == 1 {
        return %(ty)s.Full(%(mk)s)
    }
    return %(ty)s.Pair(%(mk)s, i)
}

func use_%(id)s(x: %(ty)s) -> Int {
    match x {
        %(ty)s.Empty -> return 1
        %(ty)s.Full(v) -> return %(use)s
        %(ty)s.Pair(v, n) -> return %(use)s + n %% 3
    }
    return 0
}''' % dict(id=kid, ty=ty, kty=k.ty, mk=k.mk('i'), use=k.use('v'))], deps=[k],
                implicit=k.implicit, capture=k.capture and not k.single, counted=k.counted,
                depth=k.depth + 1, copy=False)


def w_tuple(k):
    kid = 't_' + k.id
    ty = '(%s, Int)' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    return (%(mk)s, i)
}

func use_%(id)s(x: %(ty)s) -> Int {
    val (a, n) = %(dup)s
    return %(use)s + n %% 3
}''' % dict(id=kid, ty=ty, mk=k.mk('i'), use=k.use('a'),
            dup='x' if k.implicit else 'x.copy()')], deps=[k],
                implicit=k.implicit, capture=k.capture, listable=False,
                counted=k.counted, depth=k.depth + 1, copy=True, optcopy=True)


def w_shared(k):
    """`shared` of an object or a list kind."""
    kid = 'sh_' + k.id
    ty = 'shared %s' % k.ty
    return Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    return shared %(mk)s
}

func use_%(id)s(x: %(ty)s) -> Int {
    return %(use)s
}''' % dict(id=kid, ty=ty, mk=k.mk('i'), use=k.inline('x'))], deps=[k],
                counted=k.counted, depth=k.depth + 1)


def w_clo(k):
    """A closure that captured a value of the kind."""
    kid = 'c_' + k.id
    return Kind(kid, 'func() -> Int', ['''func mk_%(id)s(i: Int) -> func() -> Int {
    val a = %(mk)s
    return func() -> Int {
        return %(use)s
    }
}

func use_%(id)s(x: func() -> Int) -> Int {
    return x() + x()
}''' % dict(id=kid, mk=k.mk('i'), use=k.use('a'))], deps=[k],
                counted=k.counted, depth=k.depth + 1)


def w_iface(k):
    """An interface value whose implementor holds a value of the kind."""
    kid = 'i_' + k.id
    ty = 'Carrier_%s' % k.id
    return Kind(kid, ty, ['''interface %(ty)s {
    readonly func weight() -> Int
}

object Load_%(kid)s impl %(ty)s {
    val slot: %(kty)s
    readonly func weight() -> Int {
        return %(use)s
    }
}

object Bare_%(kid)s impl %(ty)s {
    val n: Int
    readonly func weight() -> Int {
        return self.n %% 3
    }
}

func mk_%(id)s(i: Int) -> %(ty)s {
    if i %% 4 == 0 {
        return Bare_%(kid)s(i)
    }
    return Load_%(kid)s(%(mk)s)
}

func use_%(id)s(x: %(ty)s) -> Int {
    return x.weight()
}''' % dict(id=kid, kid=k.id, ty=ty, kty=k.ty, mk=k.mk('i'),
            use=k.use('self.slot'))], deps=[k], implicit=False, capture=False,
                counted=k.counted, depth=k.depth + 1, copy=k.dup('x') is not None,
                optcopy=k.dup('x') is not None, inline=lambda x: '%s.weight()' % x)


def w_fixed(k):
    """An array of fixed size of the kind. Reached by name only (the
    fixed programs `f_*`), so the random kinds of `--seed` are the same
    as before it existed."""
    kid = 'f_' + k.id
    ty = '[%s; 3]' % k.ty
    f = Kind(kid, ty, ['''func mk_%(id)s(i: Int) -> %(ty)s {
    val xs: %(ty)s = [%(mk0)s, %(mk1)s, %(mk2)s]
    return xs
}

func use_%(id)s(xs: %(ty)s) -> Int {
    var t = xs.len()
    for x in xs {
        t += %(use)s
    }
    return t
}''' % dict(id=kid, ty=ty, mk0=k.mk('i'), mk1=k.mk('i + 1'), mk2=k.mk('i + 2'),
            use=k.use('x'))], deps=[k], implicit=k.implicit, capture=k.capture,
                listable=False, counted=k.counted, depth=k.depth + 1,
                copy=k.dup('x') is not None)
    # A value of the kind is read by its elements where it is used, so that
    # a closure that captured one reads an element of the captured array.
    f.use = lambda x: '(%s + %s)' % (k.use('%s[0]' % x), k.use('%s[2]' % x))
    return f


def wrappers_for(k):
    """The wrappers that apply to a kind, by the rules of the manual."""
    out = [w_opt, w_hold, w_cell, w_enum, w_tuple, w_iface]
    if k.listable:
        out += [w_list, w_mapv]
    if k.hashable:
        out += [w_mapk, w_set]
    if k.inline is not None and (k.single or k.dup('x') is not None):
        out.append(w_shared)
    if k.capture:
        out.append(w_clo)
    if not k.optable():
        out.remove(w_opt)
    if k.io:
        out.remove(w_iface)
    if k.dup('x') is None:
        # a tuple is taken apart from a copy of it
        out.remove(w_tuple)
    return out


WRAP = {
    'l': w_list, 'o': w_opt, 'm': w_mapv, 'mk': w_mapk, 'set': w_set,
    'h': w_hold, 'g': w_cell, 'e': w_enum, 't': w_tuple, 'sh': w_shared,
    'c': w_clo, 'i': w_iface, 'f': w_fixed,
}


def kind_by_name(name):
    """'l_o_res' is a list of optional Res."""
    parts = name.split('_')
    k = BASE[parts[-1]]()
    for w in reversed(parts[:-1]):
        f = WRAP[w]
        if f not in wrappers_for(k) and not (f is w_fixed and k.listable):
            raise ValueError('%s does not apply to %s' % (w, k.id))
        k = f(k)
    return k


def random_kind(seed):
    rng = random.Random(seed)
    k = BASE[rng.choice(sorted(BASE))]()
    for _ in range(rng.randint(2, 3)):
        ws = wrappers_for(k)
        k = rng.choice(sorted(ws, key=lambda f: f.__name__))(k)
    return k


# -------------------------------------------------------------- scenarios

class Scenario:
    def __init__(self, name, body, decls='', when=None, slow=False):
        self.name = name
        self.body = body
        self.decls = decls
        self.when = when or (lambda k: True)
        self.slow = slow
        self.reads_in_readonly = re.search(r'readonly func [^\n]*\n[^\n]*\buse\(', decls) is not None


def any_kind(k):
    return True


def listable(k):
    return k.listable


def list_copyable(k):
    return k.listable and not k.single


def capturable(k):
    return k.capture


def implicit(k):
    return k.implicit


def pub_field(k):
    # A `pub` field whose type holds an interface value or a function is
    # E0280 today (the getter made for it is readonly, #1834, #1835).
    return list_copyable(k) and not set(k.id.split('_')) & {'shape', 'clo', 'c', 'i'}


SCENARIOS = []


def scenario(name, body, decls='', when=None, slow=False):
    SCENARIOS.append(Scenario(name, body.strip('\n'), decls.strip('\n'), when, slow))


# Bindings, calls and results.

scenario('local', '''
    val a = mk(i)
    return use(a)
''')

scenario('temporary', '''
    return use(mk(i)) + use(mk(i + 1))
''')

scenario('returned', '''
    val a = relay_$ID(i)
    val b = relay_$ID(i + 1)
    return use(a) + use(b)
''', decls='''
func relay_$ID(i: Int) -> $T {
    val a = mk(i)
    val spare = mk(i + 1)
    return $GIVE(a)
}
''')

scenario('result_unused', '''
    mk(i)
    relay2_$ID(i)
    return 1
''', decls='''
func relay2_$ID(i: Int) -> $T {
    return mk(i)
}
''')

scenario('rebind', '''
    var a = mk(i)
    a = mk(i + 1)
    a = mk(i + 2)
    return use(a)
''')

scenario('second_owner', '''
    val a = mk(i)
    val b = $DUP(a)
    var c = mk(i + 1)
    c = $DUP(b)
    return use(a) + use(b) + use(c)
''')

scenario('var_param', '''
    var a = mk(i)
    swap_in_$ID(a, i)
    swap_in_$ID(a, i + 1)
    return use(a)
''', decls='''
func swap_in_$ID(var slot: $T, i: Int) {
    slot = mk(i + 3)
}
''')

scenario('shadow_blocks', '''
    var t = 0
    {
        val a = mk(i)
        {
            val b = mk(i + 1)
            t += use(b)
        }
        t += use(a)
    }
    return t
''')

# Control flow that leaves a scope owning values.

scenario('early_return', '''
    val a = mk(i)
    if i % 2 == 0 {
        return use(a)
    }
    val b = mk(i + 1)
    if i % 3 == 0 {
        val c = mk(i + 2)
        return use(b) + use(c)
    }
    return use(a) + use(b)
''')

scenario('loop_break_continue', '''
    var t = 0
    for j in range(5) {
        val a = mk(i + j)
        if j == 1 {
            continue
        }
        val b = mk(i + j + 1)
        if j == 3 {
            break
        }
        t += use(a) + use(b)
    }
    var j = 0
    while true {
        val a = mk(i + j)
        j += 1
        if j % 2 == 0 {
            continue
        }
        val b = mk(j)
        if j > 4 {
            break
        }
        t += use(b)
    }
    return t
''')

scenario('return_from_loop', '''
    for j in range(4) {
        val a = mk(i + j)
        var held = mk(j)
        if j == i % 4 {
            held = mk(j + 1)
            return use(a) + use(held)
        }
    }
    return 0
''')

scenario('error_path', '''
    var t = 0
    match checked_$ID(i) {
        Result.Ok(v) -> t += use(v)
        Result.Err(why) -> t += why.len()
    }
    match outer_$ID(i + 1) {
        Result.Ok(n) -> t += n
        Result.Err(why) -> t += why.len()
    }
    return t
''', decls='''
func checked_$ID(i: Int) -> Result[$T, String] {
    val a = mk(i)
    val scratch = mk(i + 1)
    if i % 2 == 0 {
        return Result.Err("refused {text(i)}")
    }
    return Result.Ok($DUP(a))
}

func outer_$ID(i: Int) -> Result[Int, String] {
    val before = mk(i)
    match checked_$ID(i) {
        Result.Ok(v) -> {
            val after = mk(i + 2)
            return Result.Ok(use(v) + use(after) + use(before))
        }
        Result.Err(why) -> return Result.Err("outer: {why}")
    }
    return Result.Ok(0)
}
''')

scenario('match_temporary', '''
    match checked2_$ID(i) {
        Result.Ok(v) -> {
            if i % 4 == 1 {
                return use(v)
            }
        }
        Result.Err(why) -> return why.len()
    }
    for j in range(3) {
        match checked2_$ID(i + j) {
            Result.Ok(v) -> {
                if j == 1 {
                    break
                }
            }
            Result.Err(why) -> continue
        }
    }
    return 2
''', decls='''
func checked2_$ID(i: Int) -> Result[$T, String] {
    if i % 2 == 0 {
        return Result.Err(text(i))
    }
    return Result.Ok(mk(i))
}
''')

# `try` (#2037): the Err leaves in the middle of an expression. What was
# evaluated before it (an argument, a part of an interpolation, the value
# of an earlier `try`) and every binding in scope is dropped on that path.
scenario('try_propagates', '''
    var t = 0
    match try_chain_$ID(i) {
        Result.Ok(n) -> t += n
        Result.Err(why) -> t += why.len()
    }
    match try_operands_$ID(i) {
        Result.Ok(n) -> t += n
        Result.Err(why) -> t += why.len()
    }
    match try_loop_$ID(i) {
        Result.Ok(n) -> t += n
        Result.Err(why) -> t += why.len()
    }
    return t
''', decls='''
func try_source_$ID(i: Int) -> Result[$T, String] {
    val scratch = mk(i + 1)
    if i % 3 == 0 {
        return Result.Err("refused {text(i)}")
    }
    return Result.Ok(mk(i))
}

func try_pair_$ID(a: $T, b: $T) -> Int {
    return use(a) + use(b)
}

func try_chain_$ID(i: Int) -> Result[Int, String] {
    val before = mk(i)
    val v = try try_source_$ID(i)
    val after = mk(i + 2)
    val w = try try_source_$ID(i + 1)
    return Result.Ok(use(v) + use(w) + use(after) + use(before))
}

func try_operands_$ID(i: Int) -> Result[Int, String] {
    val held = mk(i)
    val n = try_pair_$ID(mk(i + 1), try try_source_$ID(i + 1)) + try_pair_$ID(try try_source_$ID(i + 2), try try_source_$ID(i))
    return Result.Ok(n + use(held) + "{text(i)}{use(try try_source_$ID(i + 4))}".len())
}

func try_loop_$ID(i: Int) -> Result[Int, String] {
    var t = 0
    for j in range(4) {
        val a = mk(i + j)
        var kept = try try_source_$ID(i + j + 1)
        if j == 2 {
            kept = try try_source_$ID(i + j)
        }
        t += use(a) + use(kept)
    }
    return Result.Ok(t)
}
''')

scenario('defer', '''
    val a = mk(i)
    defer note_$ID(a)
    val b = mk(i + 1)
    if i % 2 == 0 {
        return use(b)
    }
    return use(a)
''', decls='''
func note_$ID(x: $T) {
    val n = use(x)
}
''')

# Containers.

scenario('list_push_drop', '''
    var xs: [$T] = []
    for j in range(6) {
        xs.push(mk(i + j))
    }
    return xs.len() + use(xs[2])
''', when=listable)

scenario('list_replace', '''
    var xs: [$T] = [mk(i), mk(i + 1)]
    xs[0] = mk(i + 2)
    xs.set(1, mk(i + 3))
    xs.insert(1, mk(i + 4))
    xs[2] = $DUP(xs[0])
    return xs.len() + use(xs[1])
''', when=listable)

# An element of an array of fixed size and of a bounded vector replaced
# with an index, with `set` and with `set_unchecked`: the vector owns what
# it is given and releases the element it replaces (#2373).
scenario('inline_replace', '''
    var xs: [$T; 2] = [mk(i), mk(i + 1)]
    xs[0] = mk(i + 2)
    xs.set(1, mk(i + 3))
    xs.set_unchecked(0, mk(i + 4))
    var bv: [$T; <=3] = [mk(i), mk(i + 1)]
    bv.set(0, mk(i + 5))
    bv.set_unchecked(1, mk(i + 6))
    bv.set(0, $DUP(xs[1]))
    return xs.len() + bv.len() + use(xs[0]) + use(bv[0]) + use(bv[1])
''', when=listable)

# An element handed to a `var` parameter is replaced where it is. For a
# list of interface values the new element can be of another implementor,
# which moves it between the list's per-type arrays (#2114). An element
# that is a `shared` handle does not build yet (#2109).
def element_to_var_param(k):
    return listable(k) and not k.ty.startswith('shared ')


scenario('list_element_var_param', '''
    var xs: [$T] = [mk(i), mk(i + 1)]
    swap_elem_$ID(xs[0], i)
    swap_elem_$ID(xs[1], i)
    swap_elem_$ID(xs[0], i + 1)
    return xs.len() + use(xs[0]) + use(xs[1])
''', decls='''
func swap_elem_$ID(var slot: $T, i: Int) {
    slot = mk(i + 3)
}
''', when=element_to_var_param)

scenario('list_pop_remove', '''
    var xs: [$T] = [mk(i), mk(i + 1), mk(i + 2), mk(i + 3)]
    val a = xs.pop()
    val b = xs.remove(0)
    xs.remove(0)
    xs.pop()
    return use(a) + use(b) + xs.len()
''', when=listable)

scenario('list_clear_reuse', '''
    var xs: [$T] = []
    for round in range(3) {
        xs.push(mk(i + round))
        xs.push(mk(i))
        xs.clear()
    }
    xs.push(mk(i))
    return xs.len()
''', when=listable)

scenario('list_copy_take', '''
    var xs: [$T] = [mk(i), mk(i + 1)]
    val ys = xs.copy()
    val zs = xs.take()
    xs.push(mk(i + 2))
    return xs.len() + ys.len() + zs.len()
''', when=list_copyable)

scenario('list_take', '''
    var xs: [$T] = [mk(i), mk(i + 1)]
    val ys = xs.take()
    xs.push(mk(i + 2))
    val zs = take_$ID(xs)
    return xs.len() + ys.len() + use(ys[0]) + zs.len()
''', decls='''
func take_$ID(var xs: [$T]) -> [$T] {
    return xs.take()
}
''', when=listable)

scenario('list_loops', '''
    val xs: [$T] = [mk(i), mk(i + 1), mk(i + 2)]
    var t = 0
    for x in xs {
        if t > 1000000 {
            break
        }
        t += use(x)
    }
    for x in xs {
        if use(x) % 2 == 0 {
            return t
        }
    }
    return t + 1
''', when=listable)

scenario('list_of_lists', '''
    var rows: [[$T]] = []
    rows.push([mk(i), mk(i + 1)])
    rows.push([])
    rows[1].push(mk(i + 2))
    rows[0] = [mk(i + 3)]
    val last = rows.pop()
    return rows.len() + last.len()
''', when=listable)

scenario('map_put_replace_remove', '''
    var m: Map[Int, $T] = Map()
    m.put(1, mk(i))
    m.put(2, mk(i + 1))
    m.put(1, mk(i + 2))
    m.remove(2)
    m.remove(7)
    m.put(3, mk(i + 3))
    return m.len()
''', when=listable)

scenario('map_grow_clear', '''
    var m: Map[String, $T] = Map()
    for j in range(40) {
        m.put("key-{j}-{i % 5}", mk(i + j))
    }
    for j in range(20) {
        m.remove("key-{j}-{i % 5}")
    }
    var t = m.len()
    m.clear()
    m.put(text(i), mk(i))
    for (k, v) in m {
        t += k.len() + use(v)
    }
    return t
''', when=listable)

scenario('map_lend', '''
    var m: Map[String, $T] = Map()
    m.put("a", mk(i))
    m.put("b", mk(i + 1))
    var t = 0
    if m.has("a") {
        t += use(m.get("a"))
    }
    for (k, v) in m {
        if k == "b" {
            break
        }
        t += use(v)
    }
    return t
''', when=listable)

scenario('map_key', '''
    var m: Map[$T, String] = Map()
    m.put(mk(i), text(i))
    m.put(mk(i + 1), text(i + 1))
    m.put(mk(i), text(i + 2))
    m.remove(mk(i + 1))
    val probe = mk(i)
    var t = m.len()
    if m.has(probe) {
        t += m.get(probe).len()
    }
    return t
''', when=lambda k: k.hashable)

scenario('set_items', '''
    var s: Set[$T] = Set()
    for j in range(12) {
        s.add(mk(i + j % 6))
    }
    s.remove(mk(i))
    s.remove(mk(i + 100))
    var t = s.len()
    if s.has(mk(i + 1)) {
        t += 1
    }
    s.clear()
    s.add(mk(i))
    return t + s.len()
''', when=lambda k: k.hashable)

scenario('optional', '''
    var o: $OPT = null
    o = mk(i)
    o = mk(i + 1)
    var t = 0
    if o != null {
        t += use(o)
    }
    o = null
    o = mk(i + 2)
    return t
''', when=lambda k: k.optable())

scenario('tuple', '''
    val (a, n) = pair_$ID(i)
    val whole = pair_$ID(i + 1)
    return use(a) + n % 3
''', decls='''
func pair_$ID(i: Int) -> ($T, Int) {
    return (mk(i), i)
}
''')

# Objects that own the value.

scenario('field_positional', '''
    val h = Slot_$ID(mk(i), i)
    var hs: [Slot_$ID] = []
    hs.push(Slot_$ID(mk(i + 1), 1))
    hs[0] = Slot_$ID(mk(i + 2), 2)
    return use(h.slot) + use(hs[0].slot)
''', decls='''
object Slot_$ID {
    val slot: $T
    val n: Int
}
''', when=listable)

scenario('field_replace', '''
    var h = Var_$ID(i)
    h.slot = mk(i + 1)
    h.slot = mk(i + 2)
    h.put(i + 3)
    h.other = $DUP(h.slot)
    return use(h.slot) + use(h.other)
''', decls='''
object Var_$ID {
    var slot: $T
    var other: $T
    init(i: Int) {
        self.slot = mk(i)
        self.other = mk(i + 1)
    }
    func put(i: Int) {
        self.slot = mk(i)
    }
}
''')

# `reduce` with an accumulator that owns storage: the result is a value of
# its own, every intermediate accumulator is ended, and over an empty list
# the result is a copy of the initial value, which its caller keeps
# (#1841: only a String accumulator was handled).
scenario('reduce_owning_accumulator', '''
    val xs: [$T] = [mk(i), mk(i + 1), mk(i + 2)]
    val none: [$T] = []
    val start: [$T] = [mk(i + 3)]
    val all = xs.reduce(start, func(acc: [$T], x: $T) -> [$T] {
        var next = acc.copy()
        next.push(mk(acc.len()))
        return next
    })
    var kept: [$T] = [mk(i + 4)]
    var same = none.reduce(kept, func(acc: [$T], x: $T) -> [$T] {
        return acc.copy()
    })
    same.push(mk(i + 5))
    kept.push(mk(i + 6))
    val one = xs.reduce(mk(i + 7), func(acc: $T, x: $T) -> $T {
        return mk(use(acc) + use(x))
    })
    val unused = none.reduce(mk(i + 8), func(acc: $T, x: $T) -> $T {
        return mk(use(acc))
    })
    val table = xs.reduce(Map[String, $T](), func(acc: Map[String, $T], x: $T) -> Map[String, $T] {
        var next = acc.copy()
        next.put("k{acc.len()}", mk(acc.len()))
        return next
    })
    val ns = [i, i + 1, i + 2, i + 3]
    val from_ints = ns.reduce(start, func(acc: [$T], n: Int) -> [$T] {
        var next = acc.copy()
        next.push(mk(n))
        return next
    })
    return all.len() + same.len() + kept.len() + use(one) + use(unused) + table.len() + from_ints.len()
''', when=list_copyable)

# A place reached through a `shared` handle that a call made for the
# statement (#1861): the handle is evaluated once, the store goes to the
# shared object and not to a copy, and the handle is released after it.
scenario('store_through_temporary_handle', '''
    val h = shared Tgt_$ID(i)
    tgt_same_$ID(h).slot = mk(i + 1)
    tgt_same_$ID(h).inner.slot = mk(i + 2)
    tgt_same_$ID(h).items[0] = mk(i + 3)
    tgt_same_$ID(h).items = [mk(i + 4), mk(i + 5)]
    tgt_same_$ID(h).n = i
    tgt_fresh_$ID(i).slot = mk(i + 6)
    tgt_fresh_$ID(i).inner.slot = mk(i + 7)
    val m = Mutex(shared Tgt_$ID(i + 8))
    m.lock().get().slot = mk(i + 9)
    m.lock().get().inner.slot = mk(i + 10)
    m.lock().get().items[0] = mk(i + 11)
    m.lock().get().n = i
    val rw = RWLock(shared Tgt_$ID(i + 12))
    rw.write().get().inner.slot = mk(i + 13)
    rw.write().get().items = []
    val g = m.lock()
    val a = g.get()
    val r = rw.read()
    val b = r.get()
    return use(h.slot) + use(h.inner.slot) + h.items.len() + h.n + use(a.inner.slot) + a.n + use(b.inner.slot) + b.items.len()
''', decls='''
object TgtIn_$ID {
    var slot: $T
    init(i: Int) {
        self.slot = mk(i)
    }
}

object Tgt_$ID {
    var slot: $T
    var inner: TgtIn_$ID
    var items: [$T]
    var n: Int
    init(i: Int) {
        self.slot = mk(i)
        self.inner = TgtIn_$ID(i + 1)
        self.items = [mk(i + 2)]
        self.n = i
    }
}

func tgt_fresh_$ID(i: Int) -> shared Tgt_$ID {
    return shared Tgt_$ID(i)
}

func tgt_same_$ID(h: shared Tgt_$ID) -> shared Tgt_$ID {
    return h
}
''', when=listable)

# A place reached through a `shared` handle that a call made for the
# statement is the receiver of a method that replaces a field, is bound to
# a `var` parameter, is a list that is added to (#2029): the change goes to
# the shared object, what it replaces is released once, and the handle is
# released at the end of the statement. A temporary that is not behind a
# handle is changed and dropped as one value.
scenario('method_through_temporary_handle', '''
    val h = shared Mth_$ID(i)
    var n = mth_same_$ID(h).inner.refill(i + 1)
    mth_same_$ID(h).inner.refill(i + 2)
    mth_same_$ID(h).items.push(mk(i + 3))
    mth_var_$ID(mth_same_$ID(h).inner, i + 4)
    n += mth_fresh_$ID(i).inner.refill(i + 5)
    mth_fresh_$ID(i).items.push(mk(i + 6))
    mth_var_$ID(mth_fresh_$ID(i).inner, i + 7)
    n += mth_make_$ID(i).refill(i + 8)
    n += mth_whole_$ID(i).inner.refill(i + 9)
    val m = Mutex(shared Mth_$ID(i + 10))
    n += m.lock().get().inner.refill(i + 11)
    m.lock().get().items.push(mk(i + 12))
    val g = m.lock()
    val a = g.get()
    return n + use(h.inner.slot) + h.items.len() + use(a.inner.slot) + a.items.len()
''', decls='''
object MthIn_$ID {
    var slot: $T
    init(i: Int) {
        self.slot = mk(i)
    }
    func refill(i: Int) -> Int {
        self.slot = mk(i)
        return 1
    }
}

object Mth_$ID {
    var inner: MthIn_$ID
    var items: [$T]
    init(i: Int) {
        self.inner = MthIn_$ID(i)
        self.items = [mk(i + 1)]
    }
}

func mth_fresh_$ID(i: Int) -> shared Mth_$ID {
    return shared Mth_$ID(i)
}

func mth_same_$ID(h: shared Mth_$ID) -> shared Mth_$ID {
    return h
}

func mth_make_$ID(i: Int) -> MthIn_$ID {
    return MthIn_$ID(i)
}

func mth_whole_$ID(i: Int) -> Mth_$ID {
    return Mth_$ID(i)
}

func mth_var_$ID(var x: MthIn_$ID, i: Int) {
    x.slot = mk(i)
}
''', when=listable)

# A `pub var` field is written in place (#2880) and through the setter the
# compiler makes for it, called by name, which keeps a copy of its argument
# (#1827: the copy was missing for a list, and the field and the caller's
# temporary freed one buffer).
scenario('pub_field_setter', '''
    var h = Pub_$ID(i)
    h.slot = mk(i + 1)
    h.set_slot(mk(i + 2))
    h.items = [mk(i + 3), mk(i + 4)]
    h.set_items([mk(i + 5)])
    val ys: [$T] = [mk(i + 6), mk(i + 7), mk(i + 8)]
    h.items = ys.copy()
    h.rows = [[mk(i + 9)], []]
    h.maybe = [mk(i + 10)]
    h.maybe = null
    h.maybe = [mk(i + 11), mk(i + 12)]
    return use(h.slot) + use(h.items[0]) + h.items.len() + ys.len() + h.rows.len()
''', decls='''
object Pub_$ID {
    pub var slot: $T
    pub var items: [$T]
    pub var rows: [[$T]]
    pub var maybe: [$T]?
    init(i: Int) {
        self.slot = mk(i)
        self.items = [mk(i + 1)]
        self.rows = []
        self.maybe = null
    }
}
''', when=pub_field)

scenario('field_drop_block', '''
    val h = Loud_$ID(mk(i), i)
    var g = Loud_$ID(mk(i + 1), i)
    g = Loud_$ID(mk(i + 2), i)
    return use(h.slot) + use(g.slot)
''', decls='''
object Loud_$ID {
    val slot: $T
    val n: Int
    drop {
        dropped.add(self.n - self.n)
    }
}
''')

scenario('heap_free', '''
    val h = heap Slot2_$ID(mk(i), i)
    defer free h
    val g = heap Slot2_$ID(mk(i + 1), i)
    val t = use(g.slot)
    free g
    if i % 2 == 0 {
        return t
    }
    return use(h.slot)
''', decls='''
object Slot2_$ID {
    val slot: $T
    val n: Int
}
''')

scenario('enum_payload', '''
    val e = Wrap_$ID.Full(mk(i))
    var f = Wrap_$ID.Empty
    f = Wrap_$ID.Pair(mk(i + 1), i)
    f = Wrap_$ID.Full(mk(i + 2))
    var t = 0
    match e {
        Wrap_$ID.Full(x) -> t += use(x)
        else -> t += 1
    }
    match f {
        Wrap_$ID.Empty -> t += 1
        Wrap_$ID.Full(x) -> {
            if i % 2 == 0 {
                return t + use(x)
            }
        }
        Wrap_$ID.Pair(x, n) -> t += n
    }
    return t
''', decls='''
enum Wrap_$ID {
    Empty,
    Full($T),
    Pair($T, Int),
}
''')

scenario('generic', '''
    val a = mk(i)
    val c = Gen_$ID[$T](mk(i + 1), i)
    var cs: [Gen_$ID[$T]] = []
    cs.push(Gen_$ID(mk(i + 2), i))
    return use(a) + use(c.v) + cs.len()
''', decls='''
object Gen_$ID[T] {
    val v: T
    val n: Int
}
''', when=listable)

scenario('interface_holder', '''
    val a: Hauler_$ID = Truck_$ID(mk(i))
    var xs: [Hauler_$ID] = []
    xs.push(Truck_$ID(mk(i + 1)))
    xs.push(Cart_$ID(i))
    xs[0] = Cart_$ID(i + 1)
    var t = a.haul()
    for x in xs {
        t += x.haul()
    }
    return t
''', decls='''
interface Hauler_$ID {
    readonly func haul() -> Int
}

object Truck_$ID impl Hauler_$ID {
    val load: $T
    readonly func haul() -> Int {
        return use(self.load)
    }
}

object Cart_$ID impl Hauler_$ID {
    val n: Int
    readonly func haul() -> Int {
        return self.n % 3
    }
}
''')

# An object given where a parameter has an interface type is converted for
# the call (#2280). A wagon is kept behind a pointer in the interface value
# (it is large next to a sled), so the conversion makes a cell: the callee is
# lent the value and the caller frees the cell, also when the callee copies
# the parameter to keep it (#2318). The same for an optional of the interface
# and for the receiver given on.

scenario('interface_argument', '''
    val a = Wagon_$ID(mk(i), 1, 2, 3, 4, 5, 6, 7, i)
    var t = pull_$ID(a) + pull_$ID(Wagon_$ID(mk(i + 1), 1, 2, 3, 4, 5, 6, 7, i))
    t += pull_$ID(Sled_$ID(i)) + pull_$ID(a)
    val team: Team_$ID = Pair_$ID(i)
    t += team.drive(a, Wagon_$ID(mk(i + 2), 1, 2, 3, 4, 5, 6, 7, i))
    t += Solo_$ID(i).drive(Sled_$ID(i), a)
    t += maybe_$ID(a) + maybe_$ID(Wagon_$ID(mk(i + 3), 1, 2, 3, 4, 5, 6, 7, i)) + maybe_$ID(null)
    return t + pull_twice_$ID(a, 2) + a.hitched()
''', decls='''
interface Puller_$ID {
    readonly func pull() -> Int
}

object Wagon_$ID impl Puller_$ID {
    val load: $T
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val f: Int
    val g: Int
    val n: Int
    readonly func pull() -> Int {
        return use(self.load) + self.n % 3
    }
    readonly func hitched() -> Int {
        return pull_$ID(self) + maybe_$ID(self)
    }
}

object Sled_$ID impl Puller_$ID {
    val n: Int
    readonly func pull() -> Int {
        return self.n % 3
    }
}

interface Team_$ID {
    readonly func drive(p: Puller_$ID, q: Puller_$ID) -> Int
}

object Pair_$ID impl Team_$ID {
    val n: Int
    readonly func drive(p: Puller_$ID, q: Puller_$ID) -> Int {
        return p.pull() + q.pull() + self.n % 2
    }
}

object Solo_$ID impl Team_$ID {
    val n: Int
    readonly func drive(p: Puller_$ID, q: Puller_$ID) -> Int {
        return q.pull() + self.n % 2
    }
}

func pull_$ID(p: Puller_$ID) -> Int {
    return p.pull()
}

func maybe_$ID(p: Puller_$ID?) -> Int {
    if p != null {
        return p.pull()
    }
    return 0
}

func pull_twice_$ID(p: Puller_$ID, n: Int) -> Int {
    if n == 0 {
        return p.pull()
    }
    return pull_twice_$ID(p, n - 1) + pull_$ID(p)
}
''')

scenario('interface_argument_kept', '''
    val a = Van_$ID(mk(i), 1, 2, 3, 4, 5, 6, 7, i)
    val first = Garage_$ID(a)
    val second = Garage_$ID(Van_$ID(mk(i + 1), 1, 2, 3, 4, 5, 6, 7, i))
    var lot = Lot_$ID()
    lot.park(a)
    lot.park(Van_$ID(mk(i + 2), 1, 2, 3, 4, 5, 6, 7, i))
    lot.park(Bike_$ID(i))
    var t = first.kept.haul() + second.kept.haul()
    for v in lot.kept {
        t += v.haul()
    }
    return t
''', decls='''
interface Mover_$ID {
    readonly func haul() -> Int
}

object Van_$ID impl Mover_$ID {
    val load: $T
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val f: Int
    val g: Int
    val n: Int
    readonly func haul() -> Int {
        return use(self.load) + self.n % 3
    }
}

object Bike_$ID impl Mover_$ID {
    val n: Int
    readonly func haul() -> Int {
        return self.n % 3
    }
}

object Garage_$ID {
    val kept: Mover_$ID
    init(m: Mover_$ID) {
        self.kept = m.copy()
    }
}

object Lot_$ID {
    var kept: [Mover_$ID]
    init() {
        self.kept = []
    }
    func park(m: Mover_$ID) {
        self.kept.push(m.copy())
    }
}
''', when=lambda k: k.copy)

# Closures.

scenario('closure_capture', '''
    val a = mk(i)
    val f = func() -> Int {
        return use(a)
    }
    val g = f
    return f() + g()
''', when=capturable)

scenario('closure_var_capture', '''
    var a = mk(i)
    val f = func() -> Int {
        a = mk(i + 1)
        return use(a)
    }
    val t = f() + f()
    a = mk(i + 2)
    return t + use(a)
''', when=capturable)

scenario('closure_lent', '''
    val a = mk(i)
    return call_$ID(func() -> Int {
        return use(a)
    })
''', decls='''
func call_$ID(f: func() -> Int) -> Int {
    return f() + f()
}
''')

scenario('closure_stored', '''
    var fs: [func() -> Int] = []
    for j in range(3) {
        fs.push(maker_$ID(i + j))
    }
    fs[0] = maker_$ID(i)
    val b = Button_$ID(maker_$ID(i + 5))
    var t = b.on()
    for f in fs {
        t += f()
    }
    return t
''', decls='''
func maker_$ID(i: Int) -> func() -> Int {
    val a = mk(i)
    var calls = 0
    return func() -> Int {
        calls += 1
        return use(a) + calls
    }
}

object Button_$ID {
    val on: func() -> Int
}
''', when=capturable)

# Shared and weak handles.

scenario('shared_handles', '''
    val h = shared Node_$ID(mk(i), i)
    val h2 = h
    var hs: [shared Node_$ID] = [h, h2]
    hs.push(shared Node_$ID(mk(i + 1), i))
    hs[0] = hs[2]
    val w = h.weak()
    var t = 0
    val up = w.shared()
    if up != null {
        t += use(up.slot)
    }
    return t + hs.len()
''', decls='''
object Node_$ID {
    val slot: $T
    val n: Int
}
''')

scenario('weak_outlives', '''
    var w: weak Node2_$ID = weak null
    {
        val h = shared Node2_$ID(mk(i), i)
        w = h.weak()
        val live = w.shared()
        if live == null {
            return -1
        }
    }
    val gone = w.shared()
    if gone != null {
        return -2
    }
    return 1
''', decls='''
object Node2_$ID {
    val slot: $T
    val n: Int
}
''')

scenario('weak_cycle', '''
    val root = shared Tree_$ID(i)
    for j in range(3) {
        val kid = shared Tree_$ID(i + j)
        kid.up = root.weak()
        root.kids.push(kid)
    }
    val grandkid = shared Tree_$ID(i + 9)
    grandkid.up = root.kids[0].weak()
    root.kids[0].kids.push(grandkid)
    var t = root.kids.len()
    val back = grandkid.up.shared()
    if back != null {
        t += use(back.slot)
    }
    return t
''', decls='''
object Tree_$ID {
    var slot: $T
    var kids: [shared Tree_$ID]
    var up: weak Tree_$ID
    init(i: Int) {
        self.slot = mk(i)
        self.kids = []
        self.up = weak null
    }
}
''')

# Temporaries: the values no binding names.

scenario('temporaries_in_conditions', '''
    var t = 0
    if use(mk(i)) > 0 and use(mk(i + 1)) > 0 {
        t += 1
    }
    if use(mk(i)) < 0 or use(mk(i + 2)) > 0 {
        t += 1
    }
    if use(mk(i)) < 0 and use(mk(i + 3)) > 0 {
        t += 1
    }
    var n = 0
    while use(mk(i + n)) > 0 and n < 3 {
        n += 1
    }
    return t + n
''')

scenario('temporaries_as_arguments', '''
    val a = both_$ID(mk(i), mk(i + 1), i)
    val b = both_$ID(mk(i + 2), mk(i + 3), i + 1)
    return a + b + first_$ID(relay3_$ID(mk(i)), mk(i + 4))
''', decls='''
func both_$ID(x: $T, y: $T, i: Int) -> Int {
    if i % 2 == 0 {
        return use(x)
    }
    return use(x) + use(y)
}

func first_$ID(n: Int, y: $T) -> Int {
    return n + use(y)
}

func relay3_$ID(x: $T) -> Int {
    val mine = mk(1)
    return use(x) + use(mine)
}
''')

scenario('temporary_holders', '''
    var t = Pack_$ID(mk(i), i).n
    t += Pack_$ID(mk(i + 1), i).weigh()
    t += use(Pack_$ID(mk(i + 2), i).slot)
    t += [mk(i), mk(i + 1)].len()
    return t
''', decls='''
object Pack_$ID {
    val slot: $T
    val n: Int
    readonly func weigh() -> Int {
        return use(self.slot) + self.n % 3
    }
}
''', when=listable)

scenario('interpolated', '''
    val a = mk(i)
    val s = "{use(a)}:{use(mk(i + 1))}:{text(i)}"
    val t = "{s}/{use(mk(i + 2))}"
    return s.len() + t.len()
''')

# Places that outlive the call.

scenario('global_slot', '''
    slot_$ID = mk(i)
    slot_$ID = mk(i + 1)
    store_$ID.push(mk(i))
    store_$ID.push(mk(i + 1))
    val t = use(slot_$ID) + store_$ID.len()
    store_$ID.clear()
    slot_$ID = mk(0)
    return t
''', decls='''
var slot_$ID: $T = mk(0)
var store_$ID: [$T] = []
''', when=listable)

scenario('element_fields', '''
    var hs: [Cell_$ID] = []
    hs.push(Cell_$ID(i))
    hs.push(Cell_$ID(i + 1))
    hs[0].slot = mk(i + 2)
    hs[1].refill(i + 3)
    var m: Map[String, Cell_$ID] = Map()
    m.put("a", Cell_$ID(i))
    m.put("a", Cell_$ID(i + 1))
    var t = 0
    for h in hs {
        t += use(h.slot)
    }
    return t + m.len()
''', decls='''
object Cell_$ID {
    var slot: $T
    var n: Int
    init(i: Int) {
        self.slot = mk(i)
        self.n = i
    }
    func refill(i: Int) {
        self.slot = mk(i)
        self.n += 1
    }
}
''', when=listable)

scenario('shared_field_replace', '''
    val h = shared Cell2_$ID(i)
    val other = h
    h.slot = mk(i + 1)
    other.slot = mk(i + 2)
    other.refill(i + 3)
    val f = func() -> Int {
        h.slot = mk(i + 4)
        return h.n
    }
    return f() + use(other.slot)
''', decls='''
object Cell2_$ID {
    var slot: $T
    var n: Int
    init(i: Int) {
        self.slot = mk(i)
        self.n = i
    }
    func refill(i: Int) {
        self.slot = mk(i)
        self.n += 1
    }
}
''')

scenario('optional_field', '''
    var h = Maybe_$ID()
    h.slot = mk(i)
    h.slot = mk(i + 1)
    var t = h.peek()
    h.slot = null
    t += h.peek()
    h.slot = mk(i + 2)
    return t
''', decls='''
object Maybe_$ID {
    var slot: $OPT
    init() {
        self.slot = null
    }
    func peek() -> Int {
        val s = self.slot
        if s != null {
            return use(s)
        }
        return 0
    }
}
''', when=lambda k: k.optable() and k.implicit)

scenario('methods', '''
    var w = Wrap2_$ID(i)
    val a = w.make(i + 1)
    val n = w.take_in(mk(i + 2))
    w.swap(mk(i + 3), i)
    return use(a) + n + w.total()
''', decls='''
object Wrap2_$ID {
    var slot: $T
    init(i: Int) {
        self.slot = mk(i)
    }
    func make(i: Int) -> $T {
        val fresh = mk(i)
        return $GIVE(fresh)
    }
    func take_in(x: $T) -> Int {
        return use(x) + use(self.slot)
    }
    func swap(x: $T, i: Int) {
        self.slot = $DUP(x)
    }
    readonly func total() -> Int {
        return use(self.slot)
    }
}
''')

scenario('recursion', '''
    return deep_$ID(i, 6)
''', decls='''
func deep_$ID(i: Int, n: Int) -> Int {
    val a = mk(i + n)
    if n == 0 {
        return use(a)
    }
    val below = deep_$ID(i, n - 1)
    if below % 5 == 0 {
        return below
    }
    return below + use(a) % 3
}
''')

scenario('defer_in_loops', '''
    var t = 0
    for j in range(4) {
        val a = mk(i + j)
        defer bump_$ID(a)
        if j == 2 {
            continue
        }
        if j == 3 {
            break
        }
        t += use(a)
    }
    return t
''', decls='''
func bump_$ID(x: $T) {
    val n = use(x)
}
''')

scenario('list_rearranged', '''
    var xs: [$T] = [mk(i), mk(i + 1), mk(i + 2)]
    xs.push(xs.pop())
    xs.insert(0, xs.remove(1))
    xs[0] = xs.pop()
    xs.reverse()
    var ys: [$T] = []
    while xs.len() > 0 {
        ys.push(xs.pop())
    }
    return ys.len() + use(ys[0])
''', when=listable)

# Locks, channels and tasks.

scenario('mutex', '''
    val m = Mutex(mk(i))
    m.lock().set(mk(i + 1))
    var t = 0
    {
        val g = m.lock()
        g.set(mk(i + 2))
        val seen = $DUP(g.get())
        t += use(seen)
    }
    val l = RWLock(mk(i))
    l.write().set(mk(i + 3))
    val r = $DUP(l.read().get())
    return t + use(r)
''')

scenario('channel', '''
    val ch = Channel[$T](4)
    ch.send(mk(i))
    ch.send(mk(i + 1))
    ch.send(mk(i + 2))
    val a = ch.recv()
    val b = ch.recv()
    return use(a) + use(b)
''')

scenario('task_result', '''
    val h = spawn("make") {
        val scratch = mk(i + 1)
        return mk(i)
    }
    val a = await h
    return use(a)
''', slow=True)

scenario('task_capture', '''
    val a = mk(i)
    val h = spawn("read") {
        return use(a)
    }
    val n = await h
    return n + use(a)
''', slow=True)

scenario('task_channel', '''
    val ch = Channel[$T](2)
    val h = spawn("produce") {
        for j in range(5) {
            ch.send(mk(i + j))
        }
        return 5
    }
    var t = 0
    for j in range(4) {
        val v = ch.recv()
        t += use(v)
    }
    val sent = await h
    return t + sent
''', slow=True)

scenario('task_unawaited_result', '''
    expected.add(2)
    val h = spawn("dropped") {
        val v = mk(i)
        finished.add(1)
        return v
    }
    val k = spawn("kept") {
        val v = mk(i + 1)
        finished.add(1)
        return v
    }
    val jobs = [k.take()]
    return jobs.len()
''', slow=True)

scenario('task_global_pool', '''
    expected.add(1)
    val a = mk(i)
    spawn("background") {
        val n = use(a) + use(mk(i + 1))
        finished.add(1)
    }
    return use(a)
''', when=capturable, slow=True)

scenario('task_outlives_function', '''
    val h = launch_$ID(i)
    val k = launch_var_$ID(i + 1)
    val a = await h
    val n = await k
    return use(a) + n
''', decls='''
func launch_$ID(i: Int) -> Task[$T] {
    val a = mk(i)
    val spare = mk(i + 1)
    val h = spawn("outlives") {
        val n = use(spare)
        return $GIVE(a)
    }
    return h.take()
}

func launch_var_$ID(i: Int) -> Task[Int] {
    var a = mk(i)
    val h = spawn("outlives-var") {
        a = mk(i + 1)
        return use(a)
    }
    return h.take()
}
''', when=capturable, slow=True)

scenario('task_mutex', '''
    val m = Mutex(mk(i))
    val h = spawn("writer") {
        m.lock().set(mk(i + 1))
        return 1
    }
    m.lock().set(mk(i + 2))
    val n = await h
    val seen = $DUP(m.lock().get())
    return n + use(seen)
''', slow=True)

scenario('pool_jobs', '''
    val done = Channel[$T](8)
    {
        val workers = Pool("leak", 2)
        for j in range(4) {
            spawn("job", workers) {
                done.send(mk(i + j))
            }
        }
    }
    var t = 0
    for j in range(3) {
        val v = done.recv()
        t += use(v)
    }
    return t
''', slow=True)

# (What the closure in an implementor does is not in view there: E0380.)
def no_function_behind_interface(k):
    return re.search(r'(^|_)i_(\w+_)?(c|clo)(_|$)', k.id) is None


scenario('parallel_for', '''
    val total = AtomicInt.new(0)
    for j in range(8) parallel {
        val a = mk(i + j)
        total.add(use(a) % 3)
    }
    return total.get()
''', when=no_function_behind_interface, slow=True)

# ------------------------------------------------- features of one type
#
# What is not a holder of an arbitrary value: the operations of strings,
# of lists, of locks and of arenas. A feature program has its own
# declarations and scenarios and the same `main`.

FEATURES = {}


def feature(name, decls, scenarios):
    FEATURES[name] = (decls.strip('\n'), [Scenario(n, b.strip('\n'), slow=n.startswith('task_'))
                                          for n, b in scenarios])


feature('strings', RES_DECL + '''

func shout(s: String) -> String {
    return s.upper() + "!"
}

object Line {
    var text: String
    var parts: [String]
    init(s: String) {
        self.text = s
        self.parts = s.split("-")
    }
    func extend(s: String) {
        self.text += s
        self.parts.push(s)
    }
}''', [
    ('concat_interpolate', '''
    val a = text(i)
    var b = a + "-" + a
    b += "-tail-{i}"
    b = "{a}:{b}:{i * 3}:{a.len()}"
    val c = "{shout(a)} {shout(b)}"
    return b.len() + c.len()
'''),
    ('slices_and_search', '''
    val a = text(i)
    val b = a.substring(2, 9) + a[1..4] + a.char_at(3) + a[0]
    val c = a.byte_slice(0, 5) + String.from_byte(65 + i % 20)
    var t = a.count("-")
    val first = a.index_of("number")
    if first != null {
        t += first
    }
    val last = a.rindex_of("-")
    if last != null {
        t += last
    }
    if a.index_of("absent") == null {
        t += 1
    }
    if a.contains("string") and a.starts_with("pay") and not a.ends_with("zz") {
        t += 1
    }
    return t + b.len() + c.len()
'''),
    ('case_trim_pad_replace', '''
    val a = "  {text(i)}  "
    val b = a.trim().upper().lower()
    val c = b.replace("-", "::").replace("payload", "p")
    val d = c.pad_left(60, "*").pad_right(70, "+")
    val e = "ab{i}".repeat(6)
    return b.len() + c.len() + d.len() + e.len()
'''),
    ('split_join_chars', '''
    val a = text(i)
    val parts = a.split("-")
    val back = "+".join(parts)
    val cs = "héllo{i}".chars()
    val none = a.split("")
    var t = 0
    for p in parts {
        t += p.len()
    }
    return t + back.len() + cs.len() + none.len()
'''),
    ('parse_and_format', '''
    val n = "{i}".to_int_or(0)
    var t = n % 5
    match " {i} ".to_int() {
        Result.Ok(v) -> t += v % 3
        Result.Err(e) -> t += 1
    }
    match "{i}x".to_int() {
        Result.Ok(v) -> t += v
        Result.Err(e) -> t += 2
    }
    match "{i}.5".to_float() {
        Result.Ok(f) -> t += 1
        Result.Err(e) -> t += 2
    }
    val s = i.to_string() + (Float(i) * 1.5).to_string()
    return t + s.len() + "x".to_int().value_or(4)
'''),
    ('builder', '''
    var sb = StringBuilder.with_capacity(8)
    for j in range(12) {
        sb.push_str(text(i + j))
        sb.push_int(j)
        sb.push_byte(UInt8(45))
    }
    val first = sb.finish()
    sb.push_str("again")
    sb.clear()
    sb.push_str(text(i))
    val second = sb.finish()
    var unused = StringBuilder.new()
    unused.push_str(text(i))
    return first.len() + second.len() + unused.len()
'''),
    ('string_fields', '''
    var l = Line(text(i))
    l.extend("more-{i}")
    l.text = text(i + 1)
    l.parts[0] = l.text + "!"
    var ls: [Line] = []
    ls.push(Line(text(i)))
    ls[0].extend("x")
    return l.text.len() + l.parts.len() + ls[0].parts.len()
'''),
    ('string_compare_keys', '''
    val a = text(i)
    val b = text(i + 1)
    var t = 0
    if a == b or a < b or a != "x" {
        t += 1
    }
    var m: Map[String, String] = Map()
    m.put(a, b)
    m.put(a + "", b + b)
    t += m.get_or(a, "none").len() + m.get_or("zz", a).len()
    var seen: Set[String] = Set()
    seen.add(a)
    seen.add(a.upper().lower())
    return t + seen.len()
'''),
    ('string_in_loops', '''
    var acc = ""
    for j in range(20) {
        acc += "{j},"
        if j % 7 == 6 {
            acc = ""
        }
    }
    var words: [String] = []
    var j = 0
    while j < 8 {
        words.push("w{j}-{i}")
        j += 1
    }
    words.sort()
    words.reverse()
    return acc.len() + words[0].len()
'''),
])

feature('lists', RES_DECL + '''

func double(x: Int) -> Int {
    return x * 2
}''', [
    ('map_filter', '''
    val xs = [i, i + 1, i + 2, i + 3, i + 4, i + 5]
    val a = xs.map(func(x: Int) -> Int { return x * 2 })
    val b = xs.filter(func(x: Int) -> Bool { return x % 2 == 0 })
    val c = xs.map(func(x: Int) -> String { return text(x) })
    val d = c.filter(func(s: String) -> Bool { return s.len() > 3 })
    val e = xs.map(double).filter(func(x: Int) -> Bool { return x > i }).map(func(x: Int) -> String { return "n{x}" })
    return a.len() + b.len() + c.len() + d.len() + e.len()
'''),
    ('reduce_scalars_strings', '''
    val xs = [i, i + 1, i + 2, i + 3]
    val total = xs.reduce(0, func(acc: Int, x: Int) -> Int { return acc + x % 7 })
    val joined = xs.reduce("", func(acc: String, x: Int) -> String { return acc + "{x}," })
    var t = 0
    xs.forEach(func(x: Int) { t += x % 3 })
    return total + joined.len() + t + xs.sum() % 5
'''),
    ('map_objects', '''
    val xs = [i, i + 1, i + 2]
    val rs = xs.map(func(x: Int) -> Res { return mk_res(x) })
    val names = rs.map(func(r: Res) -> String { return r.name })
    val kept = rs.filter(func(r: Res) -> Bool { return r.n % 2 == 0 })
    var t = 0
    rs.forEach(func(r: Res) { t += use_res(r) })
    return names.len() + kept.len() + t
'''),
    ('sort_reverse_contains', '''
    var xs: [String] = []
    for j in range(9) {
        xs.push(text((i + j * 7) % 13))
    }
    xs.sort()
    xs.reverse()
    var t = 0
    if xs.contains(text(i % 13)) {
        t += 1
    }
    var ns = [5, 3, i % 9, 1]
    ns.sort()
    return t + xs.len() + ns[0]
'''),
    ('slices_fill', '''
    val xs = [text(i), text(i + 1), text(i + 2), text(i + 3)]
    val a = xs[1..3]
    val b = xs[0..0]
    val c = fill(5, text(i))
    val d = fill(3, mk_res(i))
    var rows = fill(2, [i, i + 1])
    rows[0].push(i)
    return a.len() + b.len() + c.len() + d.len() + rows[0].len()
'''),
    ('bounded_and_fixed', '''
    var v: [String; <=4] = [text(i)]
    v.push(text(i + 1))
    v.push(text(i + 2))
    v.pop()
    v[0] = text(i + 3)
    val fixed: [String; 3] = [text(i), text(i + 1), text(i + 2)]
    var rs: [Res; <=3] = [mk_res(i)]
    rs.push(mk_res(i + 1))
    rs.clear()
    rs.push(mk_res(i + 2))
    val grid: [[String; 2]; 2] = [[text(i), "a"], ["b", text(i + 1)]]
    return v.len() + fixed[2].len() + rs.len() + grid[1][1].len()
'''),
    ('growth', '''
    var xs: [String] = []
    for j in range(200) {
        xs.push(text(j))
    }
    while xs.len() > 3 {
        xs.pop()
    }
    for j in range(50) {
        xs.insert(0, text(j))
    }
    for j in range(20) {
        xs.remove(xs.len() / 2)
    }
    var ns: [Int] = []
    for j in range(1000) {
        ns.push(j)
    }
    ns.clear()
    return xs.len() + ns.len()
'''),
    ('nested_tables', '''
    var by_name: Map[String, [Res]] = Map()
    for j in range(6) {
        val key = "k{j % 3}"
        var bucket: [Res] = []
        if by_name.has(key) {
            bucket = by_name.get(key).copy()
        }
        bucket.push(mk_res(i + j))
        by_name.put(key, bucket.take())
    }
    var counts: Map[Int, Map[String, Int]] = Map()
    var inner: Map[String, Int] = Map()
    inner.put(text(i), i)
    counts.put(1, inner.copy())
    counts.put(2, inner.take())
    counts.put(1, Map())
    var t = 0
    for (k, rs) in by_name {
        t += rs.len()
    }
    val ks = by_name.keys()
    return t + ks.len() + counts.len()
'''),
    ('set_ops', '''
    var a: Set[String] = Set()
    var b: Set[Int] = Set()
    for j in range(30) {
        a.add("item-{(i + j) % 17}")
        b.add((i + j) % 11)
    }
    for j in range(10) {
        a.remove("item-{j}")
        b.remove(j)
    }
    val c = a.copy()
    var t = 0
    for x in c {
        t += x.len()
    }
    return t + a.len() + b.len()
'''),
])

feature('locks', RES_DECL + '''

object Counter {
    val hits: Mutex[Int]
    val names: Mutex[[String]]
    val state: RWLock[Res]
    val inbox: Channel[String]
}

func mk_counter(i: Int) -> Counter {
    return Counter(Mutex(i), Mutex([text(i)]), RWLock(mk_res(i)), Channel[String](4))
}

object Shared {
    var n: Int
    var label: String
    init(i: Int) {
        self.n = i
        self.label = text(i)
    }
}''', [
    ('lock_fields', '''
    val c = mk_counter(i)
    c.hits.lock().set(i + 1)
    c.names.lock().set([text(i), text(i + 1)])
    c.state.write().set(mk_res(i + 1))
    c.inbox.send(text(i))
    c.inbox.send(text(i + 1))
    val got = c.inbox.recv()
    return c.hits.lock().get() % 5 + got.len() + use_res(c.state.read().get())
'''),
    ('lock_holders_in_list', '''
    var cs: [Counter] = []
    cs.push(mk_counter(i))
    cs.push(mk_counter(i + 1))
    val last = cs.pop()
    cs[0].inbox.send(text(i))
    return cs.len() + last.hits.lock().get() % 3
'''),
    ('guard_scopes', '''
    val m = Mutex([text(i)])
    {
        val g = m.lock()
        var xs = g.get().copy()
        xs.push(text(i + 1))
        g.set(xs.take())
    }
    val n = m.lock().get().len()
    val l = RWLock(text(i))
    var t = 0
    {
        val r1 = l.read()
        val r2 = l.read()
        t += r1.get().len() + r2.get().len()
    }
    l.write().set(text(i + 1))
    return n + t
'''),
    ('shared_under_mutex', '''
    val store = Mutex(shared Shared(i))
    val h = store.lock().get()
    h.n += 1
    store.lock().get().n += 2
    store.lock().set(shared Shared(i + 1))
    return store.lock().get().n % 7 + h.label.len()
'''),
    ('channel_leftovers', '''
    val ch = Channel[[String]](8)
    for j in range(5) {
        ch.send([text(i + j), text(j)])
    }
    val a = ch.recv()
    val objs = Channel[Res](4)
    objs.send(mk_res(i))
    objs.send(mk_res(i + 1))
    val fs = Channel[func() -> Int](2)
    val s = text(i)
    fs.send(func() -> Int { return s.len() })
    return a.len()
'''),
    ('atomics', '''
    val n = AtomicInt.new(i)
    val flag = AtomicBool.new(false)
    val again = n
    again.add(2)
    flag.set(true)
    var t = 0
    if flag.get() and n.compare_and_set(i + 2, 1) {
        t += n.swap(5)
    }
    return t
'''),
    ('task_lock_fields', '''
    val c = mk_counter(i)
    val h = spawn("hit") {
        val g = c.hits.lock()
        g.set(g.get() + 1)
        c.inbox.send(text(i))
        return 1
    }
    val n = await h
    val got = c.inbox.recv()
    return n + got.len() + c.hits.lock().get() % 3
'''),
    ('task_many_handles', '''
    var jobs: [Task[String]] = []
    for j in range(4) {
        val h = spawn("job") {
            return text(i + j)
        }
        jobs.push(h.take())
    }
    var t = 0
    while jobs.len() > 1 {
        val s = await jobs.pop()
        t += s.len()
    }
    return t
'''),
    ('task_shared_state', '''
    val state = Mutex(shared Shared(i))
    val total = AtomicInt.new(0)
    val a = spawn("a") {
        val h = state.lock().get()
        total.add(h.n % 3)
        return h.label.len()
    }
    val b = spawn("b") {
        state.lock().set(shared Shared(i + 1))
        return 1
    }
    val x = await a
    val y = await b
    return x + y + total.get()
'''),
])

feature('arenas', RES_DECL + '''

object Particle {
    var x: Int
    var y: Int
    init(x: Int, y: Int) {
        self.x = x
        self.y = y
    }
}

object Big {
    var cells: [Int]
    var name: String
    init(i: Int) {
        self.cells = [i, i + 1, i + 2]
        self.name = text(i)
    }
}

//iron:noborrow
func boxed_len(b: Box[Big]) -> Int {
    val p: *unchecked Big = b.unwrap()
    return p.cells.len() + p.name.len()
}''', [
    ('arena_block', '''
    val frame = Arena(4096)
    var t = 0
    in frame {
        val p = heap Particle(i, i + 1)
        val q = heap Particle(i + 2, i + 3)
        t += p.x % 3 + q.y % 3
    }
    return t + frame.used() % 2
'''),
    ('arena_save_restore_reset', '''
    val a = Arena(8192)
    val p = heap(in: a) Particle(i, 1)
    val mark = a.save()
    for j in range(20) {
        val q = heap(in: a) Particle(j, i)
    }
    a.restore(mark)
    val t = p.x % 5
    a.reset()
    for j in range(20) {
        val q = heap(in: a) Particle(j, i)
    }
    return t + a.capacity() % 2
'''),
    ('heap_values', '''
    val b = heap Big(i)
    defer free b
    var c = heap Big(i + 1)
    c.cells.push(i)
    c.name = text(i + 2)
    val t = c.cells.len() + c.name.len()
    free c
    val r = heap mk_res(i)
    free r
    if i % 2 == 0 {
        return t
    }
    return t + b.cells.len()
'''),
    ('heap_arena_value', '''
    val a = heap Arena(1024)
    val p = heap(in: a) Particle(i, i)
    val t = p.x % 3
    free a
    return t
'''),
    ('box', '''
    val b = Box(Big(i))
    val t = boxed_len(b)
    b.free()
    val e: Box[Big] = Box.null()
    if e.is_null() {
        return t + 1
    }
    return t
'''),
])


# A value read through a pointer stays where it is (#2395): a String
# method called through `*String` and a pointer interpolated into a text
# released the caller's String, which was read afterwards. Every scenario
# reads the value again after the call that was given its address.
feature('pointers', RES_DECL + '''

var banner: String = ""

object Label {
    val text: *String
    readonly func width() -> Int {
        return self.text.len()
    }
    readonly func show() -> String {
        return "<{self.text}>"
    }
}

object Owner {
    val name: String
}

func width(p: *String) -> Int {
    return p.len()
}

func framed(p: *String) -> String {
    return "[{p}]"
}

func maybe(p: ?*String) -> Int {
    if p != null {
        return p.len()
    }
    return 0
}

func steps(p: *String) -> Int {
    var n = 0
    while n < p.len() {
        n += 7
    }
    for c in p.chars() {
        n += 1
    }
    if p.contains("no such part") {
        return 0
    }
    return n + p.trim().len() + p.split("-").len()
}

func same(p: *String, q: *String) -> Bool {
    return p.len() == q.len() and "{p}" == "{q}"
}

func res_len(p: *Res) -> Int {
    return p.name.len() + p.n % 7
}

func replace_banner(i: Int) -> String {
    banner = text(i + 1)
    return "number"
}

func had(p: *String, i: Int) -> Bool {
    return p.contains(replace_banner(i))
}

func was(p: *String, i: Int) -> String {
    return "{p}/{replace_banner(i)}"
}

//iron:noborrow
func boxed_text(b: Box[String]) -> Int {
    val p: *unchecked String = b.unwrap()
    return p.byte_len() + p.upper().len() + p.len()
}''', [
    ('method_through_parameter', '''
    val s = text(i)
    var t = 0
    t += width(s)
    t += steps(s) + maybe(s)
    return t + s.len()
'''),
    ('interpolated_through_parameter', '''
    val s = text(i)
    val a = framed(s)
    val b = "{framed(s)}{framed(a)}"
    return a.len() + b.len() + s.len()
'''),
    ('local_pointer', '''
    val s = text(i)
    val p: *String = s
    var t = p.len() + p.upper().len()
    val a = "{p}:{p}"
    for j in range(3) {
        t += p.len() + "{p}".len()
    }
    return t + a.len() + s.len()
'''),
    ('pointer_in_field', '''
    val s = text(i)
    val l = Label(s)
    val a = l.show()
    return l.width() + a.len() + l.width() + s.len()
'''),
    ('pointer_in_closure', '''
    val s = text(i)
    val p: *String = s
    val f = func() -> Int {
        return p.len() + "{p}".len()
    }
    return f() + f() + s.len()
'''),
    ('field_of_handle', '''
    val a = shared Owner(text(i))
    val h = heap Owner(text(i + 1))
    val t = width(a.name) + framed(h.name).len() + steps(a.name)
    val u = a.name.len() + h.name.len()
    free h
    return t + u
'''),
    ('list_elements', '''
    var names: [String] = []
    var owners: [Owner] = []
    for j in range(4) {
        names.push(text(i + j))
        owners.push(Owner(text(i - j)))
    }
    var t = 0
    for j in range(4) {
        t += width(names[j]) + framed(owners[j].name).len()
    }
    for n in names {
        t += width(n) + framed(n).len()
    }
    return t + names[3].len() + owners[3].name.len()
'''),
    ('two_pointers', '''
    val s = text(i)
    val u = s.trim()
    val v = text(i + 1)
    var t = 0
    if same(s, u) {
        t += 1
    }
    if same(s, v) {
        t += 2
    }
    return t + s.len() + u.len() + v.len()
'''),
    ('pointee_replaced_under_method', '''
    banner = text(i)
    var t = 0
    if had(banner, i) {
        t += 1
    }
    t += banner.len()
    banner = ""
    return t
'''),
    ('pointee_replaced_under_interpolation', '''
    banner = text(i)
    val a = was(banner, i)
    val t = a.len() + banner.len()
    banner = ""
    return t
'''),
    ('object_through_pointer', '''
    val r = mk_res(i)
    val t = res_len(r) + res_len(r)
    return t + use_res(r)
'''),
    ('unchecked_pointer', '''
    val b = Box(text(i))
    val t = boxed_text(b) + boxed_text(b)
    b.free()
    return t
'''),
])

# Not a feature: three scenarios that lose memory on purpose, which the
# runner's --self-test must report (a string no one releases, a handle
# cycle with no weak link, an object whose drop block never runs).
SELFTEST = 'selftest_leaks'

feature(SELFTEST, RES_DECL + '''

object Blob {
    var name: String
    var cells: [Int]
    init(i: Int) {
        self.name = text(i)
        self.cells = [i, i + 1, i + 2, i + 3]
    }
}

object Ring {
    var next: [shared Ring]
    var label: String
    init(i: Int) {
        self.next = []
        self.label = text(i)
    }
}''', [
    ('leaked_heap_value', '''
    val b = heap Blob(i)
    leak b
    return b.cells.len()
'''),
    ('strong_cycle', '''
    val a = shared Ring(i)
    val b = shared Ring(i + 1)
    a.next.push(b)
    b.next.push(a)
    return a.label.len()
'''),
    ('drop_never_runs', '''
    val r = heap mk_res(i)
    leak r
    return use_res(r)
'''),
])


# take() of an optional place (#1473): the value moves to a new owner and
# the place keeps null, so nothing is copied (`made` counts the makes only)
# and every value is dropped once.
feature('takes', RES_DECL + '''

interface Item {
    readonly func weight() -> Int
}

object Crate impl Item {
    val r: Res
    var notes: [Int]
    init(i: Int) {
        self.r = mk_res(i)
        self.notes = [i, i + 1]
    }
    readonly func weight() -> Int {
        return use_res(self.r) + self.notes.len()
    }
}

func mk_item(i: Int) -> Item {
    return Crate(i)
}

object Shelf {
    var slot: Item?
    var spare: Crate?
    var kept: [Item]
    init(i: Int) {
        self.slot = mk_item(i)
        self.spare = Crate(i + 1)
        self.kept = []
    }
    func file() -> Int {
        if self.slot != null {
            self.kept.push(self.slot.take())
        }
        return self.kept.len()
    }
    func release() -> Item? {
        return self.slot.take()
    }
    func refill(i: Int) {
        self.slot = mk_item(i)
    }
}

var parked: Item? = null

func claim(var from: Item?, var into: [Item]) -> Int {
    if from != null {
        into.push(from.take())
        return 1
    }
    return 0
}

func pass_on(var from: Item?) -> Item? {
    return from.take()
}

func weigh(x: Item?) -> Int {
    if x != null {
        return x.weight()
    }
    return 0
}''', [
    ('field_into_list', '''
    var shelf = Shelf(i)
    var t = shelf.file()
    t += shelf.file()
    shelf.refill(i + 2)
    t += shelf.file()
    return t + weigh(shelf.slot)
'''),
    ('field_whole_and_dropped', '''
    var shelf = Shelf(i)
    val out = shelf.release()
    val nothing = shelf.release()
    shelf.slot.take()
    shelf.refill(i + 1)
    shelf.slot.take()
    return weigh(out) + weigh(nothing) + weigh(shelf.slot)
'''),
    ('field_of_local', '''
    var shelf = Shelf(i)
    val a = shelf.slot.take()
    val b = shelf.spare.take()
    var t = weigh(a)
    if b != null {
        t += b.weight()
    }
    shelf.slot = a.take()
    return t + weigh(shelf.slot)
'''),
    ('into_shared', '''
    var shelf = Shelf(i)
    var t = 0
    val crate = shelf.spare.take()
    if crate != null {
        val h = shared crate.take()
        val again = h
        t += again.weight()
    }
    return t + weigh(shelf.slot)
'''),
    ('element', '''
    var slots: [Item?] = [mk_item(i), null, mk_item(i + 1)]
    var into: [Item] = []
    var n = 0
    for k in range(slots.len()) {
        val found = slots[k].take()
        if found != null {
            into.push(found.take())
            n += 1
        }
    }
    slots.push(mk_item(i + 2))
    val last = slots[3].take()
    return n + into.len() + weigh(last) + weigh(slots[0])
'''),
    ('var_parameter', '''
    var shelf = Shelf(i)
    var into: [Item] = []
    var n = claim(shelf.slot, into)
    n += claim(shelf.slot, into)
    var loose: Item? = mk_item(i + 1)
    n += claim(loose, into)
    var other: Item? = mk_item(i + 2)
    val moved = pass_on(other)
    return n + into.len() + weigh(moved) + weigh(other)
'''),
    ('global', '''
    parked = mk_item(i)
    val a = parked.take()
    parked = mk_item(i + 1)
    var into: [Item] = []
    val n = claim(parked, into)
    parked = mk_item(i + 2)
    parked.take()
    return n + weigh(a) + weigh(parked) + into.len()
'''),
    ('branches_and_loop', '''
    var shelf = Shelf(i)
    var t = 0
    for k in range(4) {
        if k % 2 == 0 {
            val x = shelf.slot.take()
            t += weigh(x)
        } else {
            shelf.refill(i + k)
        }
        if k == 3 {
            break
        }
    }
    return t
'''),
])


def feature_names():
    return sorted(n for n in FEATURES if n != SELFTEST)


def feature_program(name):
    decls, scen = FEATURES[name]
    out = [PRELUDE, decls]
    for n, s in enumerate(scen):
        out.append('// %s\nfunc s%d(i: Int) -> Int {\n%s\n}' % (s.name, n, s.body))
    return finish(out, scen, name, 'feature')


FAST_PER_SLOW = 64     # an "all" run calls the slow scenarios this rarely


def expand(text, name, with_):
    """`text` with each call `name...)` replaced by with_(its argument)."""
    out = []
    pos = 0
    while True:
        at = text.find(name, pos)
        if at < 0:
            out.append(text[pos:])
            return ''.join(out)
        out.append(text[pos:at])
        depth = 0
        end = at + len(name) - 1
        while True:
            if text[end] == '(':
                depth += 1
            elif text[end] == ')':
                depth -= 1
                if depth == 0:
                    break
            end += 1
        out.append(with_(text[at + len(name):end]))
        pos = end + 1


def subst(text, k):
    text = expand(text, '$DUP(', lambda x: k.dup(x) or k.mk('i + 11'))
    text = expand(text, '$GIVE(', k.give)
    text = text.replace('$ID', k.id).replace('$OPT', k.opt_ty()).replace('$T', k.ty)
    text = re.sub(r'\bmk\(', 'mk_%s(' % k.id, text)
    text = re.sub(r'\buse\(', 'use_%s(' % k.id, text)
    return text


MAIN = '''func rss_asked() -> Int {
    // No /proc/self/statm (macOS): whoever started the program answers.
    match IO.write_stdout("LEAKRSS?\\n") {
        Result.Ok(_) -> {}
        Result.Err(e) -> return -1
    }
    val line = IO.read_line()
    if line != null {
        return line.trim().to_int_or(-1)
    }
    return -1
}

func rss_pages() -> Int {
    val how = OS.env_or("LEAK_RSS", "")
    if how == "ask-only" {
        return rss_asked()
    }
    match IO.read_file("/proc/self/statm") {
        Result.Ok(t) -> {
            val parts = t.split(" ")
            if parts.len() > 1 {
                return parts[1].to_int_or(-1)
            }
        }
        Result.Err(e) -> {}
    }
    if how == "ask" {
        return rss_asked()
    }
    return -1
}

func main(args: [String]) {
    var iters = 1000
    var which = -1
    if args.len() > 0 {
        iters = args[0].to_int_or(1000)
    }
    if args.len() > 1 {
        which = args[1].to_int_or(-1)
    }
    // What the globals hold when main starts is alive at the end as well.
    val at_start = made.get() - dropped.get()
    var acc = 0
    var early = -1
    val early_at = iters / 4
    for it in range(iters) {
        if it == early_at {
            early = rss_pages()
        }
        if which < 0 {
            acc += all_fast(it)
            if it % %(per)d == 0 {
                acc += all_slow(it)
            }
        } else {
            acc += one(which, it)
        }
    }
    // Tasks nothing awaited: wait for their last statement, then for the
    // drop of their results, which follows it.
    var waited = 0
    while finished.get() != expected.get() and waited < 20000 {
        Time.sleep(1)
        waited += 1
    }
    waited = 0
    while expected.get() > 0 and made.get() != dropped.get() + at_start and waited < 20000 {
        Time.sleep(1)
        waited += 1
    }
    val late = rss_pages()
    println("LEAKRUN iters={iters} early={early} late={late} made={made.get()} dropped={dropped.get() + at_start} acc={acc}")
}'''


def program(k, only=None):
    """The text of the program over kind k and its manifest."""
    scen = [s for s in SCENARIOS if s.when(k) and not (k.io and s.reads_in_readonly)]
    if only is not None:
        scen = [s for s in scen if s.name in only]
    decls = k.decls()
    imports = [d + '\n' for d in decls if d.startswith('import ')]
    out = [''.join(imports) + PRELUDE]
    out += [d for d in decls if not d.startswith('import ')]
    funcs = []
    for n, s in enumerate(scen):
        if s.decls:
            out.append(subst(s.decls, k))
        funcs.append('// %s\nfunc s%d(i: Int) -> Int {\n%s\n}' % (s.name, n, subst(s.body, k)))
    out += funcs
    return finish(out, scen, k.id, k.ty)


def finish(out, scen, kid, ty):
    fast = ['    t += s%d(i)' % n for n, s in enumerate(scen) if not s.slow]
    slow = ['    t += s%d(i)' % n for n, s in enumerate(scen) if s.slow]
    out.append('func all_fast(i: Int) -> Int {\n    var t = 0\n%s\n    return t\n}' % '\n'.join(fast))
    out.append('func all_slow(i: Int) -> Int {\n    var t = 0\n%s\n    return t\n}' % '\n'.join(slow))
    one = ['    if which == %d {\n        return s%d(i)\n    }' % (n, n) for n in range(len(scen))]
    out.append('func one(which: Int, i: Int) -> Int {\n%s\n    return 0\n}' % '\n'.join(one))
    out.append(MAIN.replace('%(per)d', str(FAST_PER_SLOW)))
    manifest = {
        'kind': kid,
        'type': ty,
        'fast_per_slow': FAST_PER_SLOW,
        'scenarios': [{'index': n, 'name': s.name, 'slow': s.slow} for n, s in enumerate(scen)],
    }
    return '\n\n'.join(out) + '\n', manifest


def program_by_name(name):
    """A feature program, a fixed kind or `seedN`."""
    if name in FEATURES:
        return feature_program(name)
    if name.startswith('seed'):
        return program(random_kind(int(name[4:])))
    return program(kind_by_name(name))


# The fixed programs: every base kind, every wrapper over the kinds it says
# something new about, and the nestings a trading program is made of (rows
# of records, tables of lists, optional handles, queues of closures).
FIXED = [
    'str', 'res', 'plain', 'bag', 'shape', 'ev', 'clo', 'shres', 'shlist', 'weak',
    'l_str', 'l_res', 'l_bag', 'l_shape', 'l_ev', 'l_clo', 'l_shres',
    'o_str', 'o_res', 'o_bag', 'o_shape', 'o_shres',
    'm_str', 'm_res', 'm_bag', 'm_shape', 'm_clo',
    'mk_str', 'set_str',
    'h_str', 'h_res', 'h_bag', 'h_shape', 'h_weak',
    'g_str', 'g_bag',
    'e_str', 'e_res', 'e_bag', 'e_shape',
    't_str', 't_res', 't_bag',
    'sh_bag', 'sh_plain', 'sh_l_str', 'sh_l_res',
    'c_str', 'c_res', 'c_shres',
    'i_str', 'i_res', 'i_bag',
    'l_l_str', 'm_l_res', 'l_m_str', 'o_l_res', 'l_o_res', 'h_o_bag',
    'own', 'mtx', 'rwl', 'chn', 'file', 'rdr',
    'l_own', 'o_own', 'm_own', 'h_own', 'e_own', 'g_own', 'sh_own', 'i_own', 'l_h_own',
    'l_mtx', 'm_chn', 'h_mtx', 'c_mtx', 'c_chn', 'o_l_own', 'l_file',
    'l_h_l_res', 'm_e_res', 'e_l_shape', 'sh_h_l_res', 'h_l_ev', 'l_c_res', 'o_h_shres',
    # an array of fixed size, and one captured by a closure (#1768)
    'f_str', 'f_res', 'f_bag', 'f_shape', 'c_f_str', 'c_f_res', 'h_f_str',
]

# A few programs that together reach every scenario, and the ones that
# have failed before (a captured tuple, a cleared bounded vector): what
# every pull request runs.
QUICK = ['res', 'l_bag', 'm_shape', 't_str', 'c_shres', 'lists']


def main(argv):
    if not argv or argv[0] in ('-h', '--help'):
        print(__doc__)
        return 0
    if argv[0] == '--list':
        print('\n'.join(feature_names() + FIXED))
        return 0
    if argv[0] == '--quick-list':
        print('\n'.join(QUICK))
        return 0
    want_manifest = '--manifest' in argv
    argv = [a for a in argv if a != '--manifest']
    if argv[0] == '--seed':
        text, manifest = program(random_kind(int(argv[1])))
    else:
        text, manifest = program_by_name(argv[0])
    if want_manifest:
        print(json.dumps(manifest, indent=1))
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
