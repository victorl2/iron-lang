#!/usr/bin/env python3
"""Which function is a function value? (#4022, #4023, #4005)

`h.g(get())`: the function is in a field, and what it does to the object it is
given is a race all the same. Each way to hold a function is crossed with what
the function does. The call is in a function `run` that main calls beside a
task (`callee`), or in main itself (`place`). A race must be E0379 or E0380 in
every checked mode. The twin holds a function that touches nothing and must
pass, but for those of which_function_refused.txt.

    which_function_matrix.py IRONC [--jobs N] [-k TEXT] [--keep DIR] [--list] [--tsan]

With --tsan the programs are built with the checker off and run: a race must be
reported in the racy ones and none in their twins.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

CH = 'shared Channel[shared Acc]'
PRELUDE = f'''object Acc {{
    var v: Int
    init(v: Int) {{ self.v = v }}
}}
var cur = shared Acc(0)
func get() -> shared Acc {{ return cur }}
func bump(a: shared Acc) {{ for i in range(20000) {{ a.v += 1 }} }}
func see(a: shared Acc) {{
    var s = 0
    for i in range(20000) {{ s += a.v }}
    println("{{s}}")
}}
func peek() -> Int {{
    var s = 0
    for i in range(20000) {{ s += cur.v }}
    return s
}}
val hub = {CH}(4)
func work(c: {CH}) {{
    val a: shared Acc = c.recv()
    bump(a)
}}
'''
PEEK = 'val t = spawn("t") {\n    println("{peek()}")\n    return 0\n}'
BUMP = 'val z = shared Acc(0)\ncur = z\nval t = spawn("t") {\n    bump(z)\n    return 0\n}'
TAKE = 'val t = spawn("t") {\n    work(ch)\n    return 0\n}'
# What the function does: its type, the racy one and the harmless one with
# their declarations, the call ({G} is the function), what else `run` is given,
# and main around the call.
EFFECTS = {
    'writes':  dict(T='func(shared Acc) -> Void', bad='bump', ok='nop', call='{G}(get())', before=PEEK),
    'reads':   dict(T='func(shared Acc) -> Void', bad='see', ok='nop', call='{G}(get())', before=BUMP),
    'returns': dict(T='func() -> shared Acc', bad='get', ok='fresh', call='bump({G}())', before=PEEK),
    'returns_read': dict(T='func() -> shared Acc', bad='get', ok='fresh', call='see({G}())', before=BUMP),
    'global':  dict(T='func() -> Void', bad='fire', ok='nop0', call='{G}()', before=PEEK),
    'takes':   dict(T=f'func({CH}) -> Void', bad='take', ok='nop3', call='{G}(ch)', params=f'ch: {CH}',
                    before=f'val ch = {CH}(4)\nch.send(cur)\n' + PEEK),
    'sends':   dict(T=f'func({CH}, shared Acc) -> Void', bad='put', ok='nop2', call='{G}(ch, o)', params=f'ch: {CH}, o: shared Acc',
                    before=f'val ch = {CH}(4)\nval o = shared Acc(0)', after=TAKE + '\nbump(o)'),
    'sends_out': dict(T='func(shared Acc) -> Void', bad='out', ok='nop', call='{G}(o)', params='o: shared Acc',
                    before='val o = shared Acc(0)', after=TAKE.replace('(ch)', '(hub)') + '\nbump(o)'),
    'sends_global': dict(T=f'func({CH}) -> Void', bad='putcur', ok='nop3', call='{G}(ch)', params=f'ch: {CH}',
                    before=f'val ch = {CH}(4)\nval o = shared Acc(0)\ncur = o', after=TAKE + '\nbump(o)'),
    'sends_gives': dict(T='func(shared Acc) -> Void', bad='out', ok='nop', call='{G}(get())', before='val o = shared Acc(0)\ncur = o',
                    after=TAKE.replace('(ch)', '(hub)') + '\nbump(o)'),
    'sends_hub': dict(T=f'func({CH}, shared Acc) -> Void', bad='put', ok='nop2', call='{G}(hub, o)', params='o: shared Acc',
                    before='val o = shared Acc(0)', after=TAKE.replace('(ch)', '(hub)') + '\nbump(o)'),
    'starts':  dict(T='func(shared Acc) -> Void', bad='leave', ok='nop', call='{G}(o)', params='o: shared Acc',
                    before='val o = shared Acc(0)', after='bump(o)', task=False),
}
FNS = {
    'nop': 'func nop(a: shared Acc) { }\n', 'fresh': 'func fresh() -> shared Acc { return shared Acc(1) }\n',
    'nop0': 'func nop0() { }\n', 'fire': 'func fire() { bump(cur) }\n',
    'put': f'func put(c: {CH}, a: shared Acc) {{ c.send(a) }}\n', 'nop2': f'func nop2(c: {CH}, a: shared Acc) {{ }}\n',
    'take': f'func take(c: {CH}) {{ bump(c.recv()) }}\n', 'nop3': f'func nop3(c: {CH}) {{ }}\n',
    'out': f'func out(a: shared Acc) {{ hub.send(a) }}\n', 'putcur': f'func putcur(c: {CH}) {{ c.send(cur) }}\n',
    'leave': 'func leave(a: shared Acc) { spawn("l") { bump(a) } }\n',
}
HOOK = 'object Hook {\n    var g: {T}\n    init(g: {T}) { self.g = g }\n}\n'
VHOOK = 'object Hook { val g: {T} }\n'
MK = 'func mk() -> {T} { return {B} }\n'
# How the function is held: (declarations, parameter of `run`, statements before
# the call, the function at the call, statements in main, what `run` is given).
# {B} the function, {N} the harmless one, {T} the type.
WAYS = {
    'param':          ('', 'g: {T}', '', 'g', '', '{B}'),
    'param_val':      ('', 'g: {T}', 'val k = g', 'k', '', '{B}'),
    'lambda':         ('', 'g: {T}', '', 'g', '', '{L}'),
    'named':          ('', '', '', '{B}', '', ''),
    'val':            ('', '', 'val g = {B}', 'g', '', ''),
    'var':            ('', '', 'var g: {T} = {N}\ng = {B}', 'g', '', ''),
    'var_branch':     ('', '', 'var g: {T} = {B}\nval n = [1].len()\nif n > 1 { g = {N} }', 'g', '', ''),
    'var_param':      ('', 'k: {T}', 'var g: {T} = {N}\ng = k', 'g', '', '{B}'),
    'field_val':      (VHOOK, 'h: Hook', 'val g = h.g', 'g', '', 'Hook({B})'),
    'field':          (VHOOK, 'h: Hook', '', 'h.g', '', 'Hook({B})'),
    'field_init':     (HOOK, 'h: Hook', '', 'h.g', '', 'Hook({B})'),
    'field_shared':   (HOOK, 'h: shared Hook', '', 'h.g', '', 'shared Hook({B})'),
    'field_named':    (VHOOK, 'h: Hook', '', 'h.g', 'val h = Hook({B})', 'h'),
    'field_assigned': (HOOK, 'h: shared Hook', '', 'h.g', 'val h = shared Hook({N})\nh.g = {B}', 'h'),
    'field_deep':     (VHOOK + 'object Out { val h: Hook }\n', 'o2: Out', '', 'o2.h.g', '', 'Out(Hook({B}))'),
    'field_local':    (VHOOK, '', 'val h = Hook({B})', 'h.g', '', ''),
    'field_local_assigned': (HOOK, '', 'var h = Hook({N})\nh.g = {B}', 'h.g', '', ''),
    'field_given':    (VHOOK + 'func low({P}g: {T}) { {C:g} }\n', 'h: Hook', '', 'low!h.g', '', 'Hook({B})'),
    'field_lambda':   (VHOOK, 'h: Hook', '', 'h.g', '', 'Hook({L})'),
    'field_generic':  ('object Keep[E] { val g: E }\n', 'h: Keep[{T}]', '', 'h.g', '', 'Keep({B})'),
    'list':           ('', 'l: [{T}]', '', 'l[0]', '', '[{B}]'),
    'list_get':       ('', 'l: [{T}]', '', 'l.get(0)', '', '[{B}]'),
    'list_val':       ('', 'l: [{T}]', 'val g = l[0]', 'g', '', '[{B}]'),
    'list_local':     ('', '', 'val l: [{T}] = [{B}]', 'l[0]', '', ''),
    'list_pushed':    ('', 'l: [{T}]', '', 'l[0]', 'var l: [{T}] = []\nl.push({B})', 'l'),
    'list_loop':      ('', 'l: [{T}]', 'for!g in l', 'g', '', '[{B}]'),
    'list_field':     ('object Hook { val l: [{T}] }\n', 'h: Hook', '', 'h.l[0]', '', 'Hook([{B}])'),
    'tuple':          ('', 'p: ({T}, Int)', 'val (g, n) = p', 'g', '', '({B}, 1)'),
    'enum':           ('enum E {\n    A({T}),\n    Z\n}\n', 'e: E', 'match!e', 'g', '', 'E.A({B})'),
    'map':            ('', 'm: Map[Int, {T}]', 'val g = m.get(1)\nif g == null { return }', 'g', 'var m = Map[Int, {T}]()\nm.put(1, {B})', 'm'),
    'global_val':     ('val held: {T} = {B}\n', '', '', 'held', '', ''),
    'global_var':     ('var held: {T} = {B}\n', '', '', 'held', '', ''),
    'global_assigned': ('var held: {T} = {N}\n', '', '', 'held', 'held = {B}', ''),
    'global_assigned_val': ('var held: {T} = {N}\n', '', 'val g = held', 'g', 'held = {B}', ''),
    'global_assigned_deep': ('var held: {T} = {N}\nfunc set(g: {T}) { held = g }\n', '', '', 'held', 'set({B})', ''),
    'global_field':   (HOOK + 'var held = Hook({N})\n', '', '', 'held.g', 'held.g = {B}', ''),
    'global_shared_field': (HOOK + 'val held = shared Hook({N})\n', '', '', 'held.g', 'held.g = {B}', ''),
    'global_list':    ('var held: [{T}] = []\n', '', '', 'held[0]', 'held.push({B})', ''),
    'global_list_init': ('val held: [{T}] = [{B}]\n', '', '', 'held[0]', '', ''),
    'made':           (MK, '', 'val g = mk()', 'g', '', ''),
    'made_direct':    (MK, '', '', 'mk()', '', ''),
    'made_lambda':    ('func mk() -> {T} { return {L} }\n', '', 'val g = mk()', 'g', '', ''),
    'made_from':      ('func same(g: {T}) -> {T} { return g }\n', 'k: {T}', 'val g = same(k)', 'g', '', '{B}'),
    'made_from_named': ('func same(g: {T}) -> {T} { return g }\n', '', 'val g = same({B})', 'g', '', ''),
    'made_from_field': (VHOOK + 'func of(h: Hook) -> {T} { return h.g }\n', 'h: Hook', 'val g = of(h)', 'g', '', 'Hook({B})'),
    'made_in_field':  (VHOOK + 'func mk() -> Hook { return Hook({B}) }\n', '', 'val h = mk()', 'h.g', '', ''),
    'made_method':    ('object Hook {\n    val g: {T}\n    func out() -> {T} { return self.g }\n}\n', 'var h: Hook', 'val g = h.out()', 'g', 'var h = Hook({B})', 'h'),
    'made_main':      (MK, 'g: {T}', '', 'g', '', 'mk()'),
    'returned':       (MK, 'm: func() -> {T}', 'val g = m()', 'g', '', 'mk'),
    'returned_lambda': ('', 'm: func() -> {T}', 'val g = m()', 'g', '', 'func() -> {T} { return {B} }'),
    'returned_direct': (MK, 'm: func() -> {T}', '', 'm()', '', 'mk'),
    'returned_global_val': ('val held: {T} = {B}\nfunc now() -> {T} { return held }\n', 'm: func() -> {T}', 'val g = m()', 'g', '', 'now'),
    'returned_global_assigned': ('var held: {T} = {N}\nfunc now() -> {T} { return held }\n', 'm: func() -> {T}', 'val g = m()', 'g', 'held = {B}', 'now'),
    'returned_global_list': ('var held: [{T}] = []\nfunc now() -> {T} { return held[0] }\n', 'm: func() -> {T}', 'val g = m()', 'g', 'held.push({B})', 'now'),
    'channel':        ('', 'q: shared Channel[{T}]', 'val g = q.recv()', 'g', 'val q = shared Channel[{T}](1)\nq.send({B})', 'q'),
    'interface':      ('interface Gives { func out() -> {T} }\nobject One impl Gives {\n    val n: Int\n    func out() -> {T} { return {B} }\n}\n',
                       'var i: Gives', 'val g = i.out()', 'g', 'var i: Gives = One(1)', 'i'),
    'interface_calls': ('interface Runs { func go({Q}) }\nobject One impl Runs {\n    val g: {T}\n    func go({Q}) { {C:self.g} }\n}\n',
                        'var i: Runs', '', 'i.go!', 'var i: Runs = One({B})', 'i'),
    'self':           ('object One {\n    val g: {T}\n    func go({Q}) { {C:self.g} }\n}\n', 'var i: One', '', 'i.go!', 'var i = One({B})', 'i'),
    'self_deep':      ('object One {\n    val g: {T}\n    func low({Q}) { {C:self.g} }\n    func go({Q}) { self.low({A}) }\n}\n', 'var i: One', '', 'i.go!', 'var i = One({B})', 'i'),
    'by_value':       ('func pass({P}g: {T}) { {C:g} }\n', 'k: func({PT}{T}) -> Void', '', 'k!{B}', '', 'pass'),
    'by_value_val':   ('func pass({P}g: {T}) { {C:g} }\n', '', 'val k = pass', 'k!{B}', '', ''),
    'by_value_param': ('func pass({P}g: {T}) { {C:g} }\n', 'k: func({PT}{T}) -> Void, f: {T}', '', 'k!f', '', 'pass, {B}'),
    'by_value_field': ('func pass({P}g: {T}) { {C:g} }\nobject Pass { val k: func({PT}{T}) -> Void }\n', 'p: Pass', '', 'p.k!{B}', '', 'Pass(pass)'),
    'by_value_list':  ('func pass({P}g: {T}) { {C:g} }\n', 'p: [func({PT}{T}) -> Void]', '', 'p[0]!{B}', '', '[pass]'),
    'by_value_made':  ('func made() -> func({PT}{T}) -> Void { return func({P}g: {T}) { {C:g} } }\n', '', '', 'made()!{B}', '', ''),
    'by_value_deep':  ('func pass({P}g: {T}) { {C:g} }\nfunc r2(k: func({PT}{T}) -> Void{R}) { {K:{B}} }\n', '', '', 'r2!pass', '', ''),
    'by_value_lambda': ('', 'k: func({PT}{T}) -> Void', '', 'k!{B}', '', 'func({P}g: {T}) { {C:g} }'),
}
# With two of them to choose from, the one that is called.
APART = {
    'field':      ('object Hook {\n    val g: {T}\n    val n: {T}\n}\n', 'h: Hook', '', 'h.n', '', 'Hook({B}, {N})'),
    'given':      ('', 'g: {T}, n: {T}', '', 'n', '', '{B}, {N}'),
    'two_hooks':  (VHOOK, 'h: Hook', '', 'h.g', 'val h2 = Hook({B})\nif h2.g == null { }', 'Hook({N})'),
    'local':      ('', '', 'val f = {B}\nval g = {N}', 'g', '', ''),
}


def pad(text, n=4):
    return '\n'.join(' ' * n + l for l in text.strip('\n').split('\n'))


def subst(text, e, fn):
    """`{C:x}`: the call of `x`; `{K:x}`: `k` is given `x` and what the effect needs."""
    params = e.get('params', '')
    names = [p.split(':')[0].strip() for p in params.split(',')] if params else []
    types = [p.split(':', 1)[1].strip() for p in params.split(',')] if params else []
    calls = e['call']
    ret = e['T'].split('->')[1].strip()
    kinds = e['T'][e['T'].index('(') + 1:e['T'].index(')')]
    kinds = [k.strip() for k in kinds.split(',')] if kinds else []
    lam = 'func(' + ', '.join(f'x{i}: {k}' for i, k in enumerate(kinds)) + ')' + ('' if ret == 'Void' else ' -> ' + ret) + ' { ' + \
          ('' if ret == 'Void' else 'return ') + fn + '(' + ', '.join(f'x{i}' for i in range(len(kinds))) + ') }'
    text = (text.replace('{L}', lam).replace('{T}', e['T']).replace('{B}', fn).replace('{N}', e['ok']).replace('{Q}', params)
            .replace('{A}', ', '.join(names)).replace('{P}', params + ', ' if params else '')
            .replace('{PT}', ', '.join(types) + ', ' if types else '').replace('{R}', ', ' + params if params else ''))
    for tag in ('{C:', '{K:'):
        while tag in text:
            at = text.index(tag)
            end = text.index('}', at)
            x = text[at + 3:end]
            new = calls.replace('{G}', x) if tag == '{C:' else 'k(' + ', '.join(names + [x]) + ')'
            text = text[:at] + new + text[end + 1:]
    return text


def program(way, effect, kind, place):
    e = EFFECTS[effect]
    sends = effect.startswith('sends')
    fn = e['ok'] if kind == 'own' and way in WAYS and not sends else e['bad']
    params = e.get('params', '')
    names = [p.split(':')[0].strip() for p in params.split(',')] if params else []
    decls, param, before, at, setup, arg = (subst(x, e, fn) for x in (WAYS.get(way) or APART[way[6:]]))
    if '!' in at:
        f, x = at.split('!')
        if f == 'r2':
            call = 'r2(' + ', '.join([x] + names) + ')'
        else:
            call = f'{f}(' + ', '.join(names + ([x] if x else [])) + ')'
    else:
        call = e['call'].replace('{G}', at)
    if before.startswith('for!'):
        body = 'for ' + before[4:] + ' { ' + call + ' }'
    elif before.startswith('match!'):
        body = 'match ' + before[6:] + ' {\n    E.A(g) -> { ' + call + ' }\n    E.Z -> { }\n}'
    else:
        body = (before + '\n' if before else '') + call
    fns = ''.join(FNS.get(f, '') for f in dict.fromkeys([e['bad'], e['ok']]))
    end = e.get('after', '') + ('\nawait t' if e.get('task', True) else '')
    if sends and kind == 'own' and way in WAYS:
        # (The twin uses the object before it is sent.)
        end = end.replace('bump(o)\n', '')
        e = dict(e, before=e['before'] + '\nbump(o)')
    elif sends and kind == 'own':
        end = ('hub' if effect in ('sends_out', 'sends_gives', 'sends_hub') else 'ch') + '.send(shared Acc(1))\n' + end
    if place == 'callee':
        run = 'func run(' + ', '.join(x for x in (param, params) if x) + ') {\n' + pad(body) + '\n}\n'
        go = 'run(' + ', '.join(x for x in (arg, ', '.join(names)) if x) + ')'
        parts = (setup, e['before'], go, end)
    else:
        run, given = '', ''
        # (`run`'s parameters are values of main)
        for p, a in zip(split(param), split(arg)):
            name = p.split(':')[0]
            if name.replace('var ', '') != a:
                given += ('var ' if name.startswith('var ') else 'val ') + name.replace('var ', '') + ':' + p.split(':', 1)[1] + ' = ' + a + '\n'
        parts = (setup, given, e['before'], body.replace('{ return }', '{ return }'), end)
    return PRELUDE + fns + decls + run + 'func main() {\n' + pad('\n'.join(x.strip('\n') for x in parts if x.strip('\n'))) + '\n}\n'


def split(text):
    out, depth, cur = [], 0, ''
    for i, ch in enumerate(text):
        depth += ch in '([{'
        depth -= ch in ')]}'
        if ch == ',' and not depth:
            out.append(cur.strip())
            cur = ''
        else:
            cur += ch
    return out + [cur.strip()] if cur.strip() else out


def cells():
    for effect in EFFECTS:
        for way in WAYS:
            for place in ('callee', 'place'):
                for kind in ('race', 'own'):
                    yield kind, f'{effect}.{way}.{place}', program(way, effect, kind, place)
        for way in APART:
            yield 'own', f'{effect}.apart_{way}.callee', program('apart_' + way, effect, 'own', 'callee')
    yield from exact()


def main_with(setup, call):
    return ('func main() {\n' + (pad(setup) + '\n' if setup else '') +
            '    val t = spawn("t") {\n        println("{peek()}")\n        return 0\n    }\n' + pad(call) + '\n    await t\n}\n')


PASS = 'func pass(g: func(shared Acc) -> Void) { g(get()) }\n'
MADE = ('func made(k: func() -> shared Acc) -> func(func(shared Acc) -> Void) -> Void {\n'
        '    return func(g: func(shared Acc) -> Void) { g(k()) }\n}\n')
RESULT = 'func run(g: func() -> func() -> shared Acc) {\n    val k = g()\n    bump(k())\n}\nfunc fresh() -> shared Acc { return shared Acc(1) }\n'

# Programs of the issues that no cell above has: what `bump` stands for is
# `nop` in the twin, and `get` is `fresh` where the global is replaced.
EXACT = {
    'pass_by_param': (PASS + 'func run(k: func(func(shared Acc) -> Void) -> Void) { k(@) }\n', '', 'run(pass)'),
    'pass_in_field': (PASS + 'object Hold { val k: func(func(shared Acc) -> Void) -> Void }\n'
                      'func run(h: Hold) { h.k(@) }\n', '', 'run(Hold(pass))'),
    'pass_in_list': (PASS + 'func run(l: [func(func(shared Acc) -> Void) -> Void]) { l[0](@) }\n', 'val l = [pass]', 'run(l)'),
    'pass_through': (PASS + 'func low(k: func(func(shared Acc) -> Void) -> Void, g: func(shared Acc) -> Void) { k(g) }\n'
                     'func run(k: func(func(shared Acc) -> Void) -> Void) { low(k, @) }\n', '', 'run(pass)'),
    'made_of_get': (MADE, '', 'made(get)(@)'),
    'made_in_callee': (MADE + 'func run(k: func() -> shared Acc) { made(k)(@) }\n', '', 'run(get)'),
    'own_method': ('object Hook {\n    val g: func(shared Acc) -> Void\n    func go() { self.g(get()) }\n}\n'
                   'func run(var h: Hook) { h.go() }\n', 'var h = Hook(@)', 'run(h)'),
    'global_var_result': ('var held: func() -> shared Acc = func() -> shared Acc { return shared Acc(1) }\n'
                          'func now() -> func() -> shared Acc { return held }\n' + RESULT, 'held = $', 'run(now)'),
    'global_field_result': ('object Hook {\n    var f: func() -> shared Acc\n    init(f: func() -> shared Acc) { self.f = f }\n}\n'
                            'var hook = Hook(fresh)\nfunc now() -> func() -> shared Acc { return hook.f }\n' + RESULT, 'hook.f = $', 'run(now)'),
    'global_list_result': ('var held: [func() -> shared Acc] = []\n'
                           'func now() -> func() -> shared Acc { return held[0] }\n' + RESULT, 'held.push($)', 'run(now)'),
}


# Where the function was put: aliases, setters, callees that change the object,
# captured variables, recursion. `@` as above.
PLACED = {
    'var_param_set': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc set(var h: Hook) { h.g = @ }\nfunc run(h: Hook) { h.g(get()) }\n',
        'var h = Hook(nop)\nset(h)', 'run(h)'),
    'var_param_set_in': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc set(var h: Hook) { h.g = @ }\nfunc run() {\n var h = Hook(nop)\n set(h)\n h.g(get()) }\n',
        '', 'run()'),
    'alias': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run() {\n val a = shared Hook(nop)\n val b = a\n b.g = @\n a.g(get()) }\n',
        '', 'run()'),
    'alias_callee': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc set(h: shared Hook) { h.g = @ }\nfunc run() {\n val a = shared Hook(nop)\n set(a)\n a.g(get()) }\n',
        '', 'run()'),
    'alias_global': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nvar G = shared Hook(nop)\nfunc set() { G.g = @ }\nfunc run() {\n val a = shared Hook(nop)\n G = a\n set()\n a.g(get()) }\n',
        '', 'run()'),
    'setter': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n    func set_g(g: func(shared Acc) -> Void) { self.g = g }\n    func fire() { self.g(get()) }\n}\nfunc run() {\n var h = Hook(nop)\n h.set_g(@)\n h.g(get()) }\n',
        '', 'run()'),
    'setter_param': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n    func set_g(g: func(shared Acc) -> Void) { self.g = g }\n    func fire() { self.g(get()) }\n}\nfunc run(g: func(shared Acc) -> Void) {\n var h = Hook(nop)\n h.set_g(g)\n h.fire() }\n',
        '', 'run(@)'),
    'fire': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n    func set_g(g: func(shared Acc) -> Void) { self.g = g }\n    func fire() { self.g(get()) }\n}\nfunc run(var h: Hook) { h.fire() }\n',
        'var h = Hook(@)', 'run(h)'),
    'captured_var': (
        'func run() {\n var f = nop\n val s = func() { f = @ }\n s()\n f(get()) }\n',
        '', 'run()'),
    'nested_set': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nobject Out {\n var h: Hook\n init(h: Hook) { self.h = h }\n}\nfunc run() {\n var o = Out(Hook(nop))\n o.h.g = @\n o.h.g(get()) }\n',
        '', 'run()'),
    'nested_copy': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nobject Out {\n var h: Hook\n init(h: Hook) { self.h = h }\n}\nfunc run(o: Out) {\n val h = o.h\n h.g(get()) }\n',
        '', 'run(Out(Hook(@)))'),
    'list_l_push': (
        'func run() {\n var l: [func(shared Acc) -> Void] = [nop]\n l.push(@)\n l[1](get()) }\n',
        '', 'run()'),
    'list_l_0': (
        'func run() {\n var l: [func(shared Acc) -> Void] = [nop]\n l[0] = @\n l[0](get()) }\n',
        '', 'run()'),
    'list_l_set': (
        'func run() {\n var l: [func(shared Acc) -> Void] = [nop]\n l.set(0, @)\n l[0](get()) }\n',
        '', 'run()'),
    'list_l_insert': (
        'func run() {\n var l: [func(shared Acc) -> Void] = [nop]\n l.insert(0, @)\n l[0](get()) }\n',
        '', 'run()'),
    'list_val_v_l_view': (
        'func run() {\n var l: [func(shared Acc) -> Void] = [nop]\n val v = l.view_mut()\n v[0] = @\n l[0](get()) }\n',
        '', 'run()'),
    'init_default': (
        'object Hook {\n var g: func(shared Acc) -> Void\n init() { self.g = @ }\n}\nfunc run(h: Hook) { h.g(get()) }\n',
        '', 'run(Hook())'),
    'drop_block': (
        'object Hook {\n val g: func(shared Acc) -> Void\n drop { self.g(get()) }\n}\nfunc run() { val h = Hook(@) }\n',
        '', 'run()'),
    'drop_block_param': (
        'object Hook {\n val g: func(shared Acc) -> Void\n drop { self.g(get()) }\n}\nfunc run(f: func(shared Acc) -> Void) { val h = Hook(f) }\n',
        '', 'run(@)'),
    'iface_default': (
        'interface Runs {\n func hook(a: shared Acc)\n func go() { self.hook(get()) }\n}\nobject One impl Runs {\n val g: func(shared Acc) -> Void\n func hook(a: shared Acc) { self.g(a) }\n}\nfunc run(var r: Runs) { r.go() }\n',
        'var r: Runs = One(@)', 'run(r)'),
    'generic': (
        'interface Runs { func go() }\nobject One impl Runs {\n val g: func(shared Acc) -> Void\n func go() { self.g(get()) }\n}\nfunc run[T: Runs](var r: T) { r.go() }\n',
        'var r = One(@)', 'run(r)'),
    'generic_box': (
        'object Bx[T] { val v: T }\nfunc run(b: Bx[func(shared Acc) -> Void]) { b.v(get()) }\n',
        '', 'run(Bx(@))'),
    'tuple_ret': (
        'func two() -> (func(shared Acc) -> Void, Int) { return (@, 1) }\nfunc run() {\n val (f, n) = two()\n f(get()) }\n',
        '', 'run()'),
    'mutex': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nval M = Mutex[Hook](Hook(@))\nfunc run() {\n val g = M.lock()\n val f = g.get().g\n f(get()) }\n',
        '', 'run()'),
    'two_params': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(a: Hook, b: Hook) {\n var h = a\n h = b\n h.g(get()) }\n',
        '', 'run(Hook(nop), Hook(@))'),
    'swap': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(var a: Hook, var b: Hook) {\n val t = a.g\n a.g = b.g\n b.g = t\n a.g(get()) }\n',
        'var a = Hook(nop)\nvar b = Hook(@)', 'run(a, b)'),
    'alias_global_field': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nobject Out { val h: shared Hook }\nvar G = shared Hook(nop)\nfunc set() { G.g = @ }\nfunc low(o: Out) { o.h.g(get()) }\nfunc run() {\n val a = shared Hook(nop)\n G = a\n set()\n low(Out(a)) }\n',
        '', 'run()'),
    'alias_global_list': (
        'var G: shared [func(shared Acc) -> Void] = shared [nop]\nfunc set() { G[0] = @ }\nfunc run() {\n val a: shared [func(shared Acc) -> Void] = shared [nop]\n G = a\n set()\n a[0](get()) }\n',
        '', 'run()'),
    'alias_nested': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nobject Out {\n var h: Hook\n init(h: Hook) { self.h = h }\n}\nvar G = shared Out(Hook(nop))\nfunc set() { G.h = Hook(@) }\nfunc run() {\n val a = shared Out(Hook(nop))\n G = a\n set()\n val b = a.h\n b.g(get()) }\n',
        '', 'run()'),
    'alias_varparam': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nvar G = shared Hook(nop)\nfunc put(var f: func(shared Acc) -> Void) { f = @ }\nfunc set() { put(G.g) }\nfunc run() {\n val a = shared Hook(nop)\n G = a\n set()\n a.g(get()) }\n',
        '', 'run()'),
    'alias_param': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nvar G = shared Hook(nop)\nfunc set() { G.g = @ }\nfunc run(a: shared Hook) {\n G = a\n set()\n a.g(get()) }\n',
        '', 'run(shared Hook(nop))'),
    'alias_captured': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run() {\n val a = shared Hook(nop)\n val s = func() { a.g = @ }\n s()\n a.g(get()) }\n',
        '', 'run()'),
    'alias_method': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n    func set_g(g: func(shared Acc) -> Void) { self.g = g }\n    func fire() { self.g(get()) }\n}\nfunc run() {\n val a = shared Hook(nop)\n val b = a\n b.set_g(@)\n a.fire() }\n',
        '', 'run()'),
    'alias_obj': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nobject Out { val h: shared Hook\n func set() { self.h.g = @ } }\nfunc run() {\n val a = shared Hook(nop)\n var o = Out(a)\n o.set()\n a.g(get()) }\n',
        '', 'run()'),
    'recursion': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(h: Hook, n: Int) {\n if n == 0 { h.g(get()) } else { run(h, n - 1) } }\n',
        '', 'run(Hook(@), 3)'),
    'mutual': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc ra(h: Hook, n: Int) { if n == 0 { h.g(get()) } else { rb(n - 1, h) } }\nfunc rb(n: Int, k: Hook) { ra(k, n) }\n',
        '', 'ra(Hook(@), 3)'),
    'two_fields_swap': (
        'object Two {\n val a: func(shared Acc) -> Void\n val b: func(shared Acc) -> Void\n}\nfunc low(t: Two) { t.a(get()) }\nfunc run(t: Two) { low(Two(t.b, t.a)) }\n',
        '', 'run(Two(nop, @))'),
    'two_fields_both': (
        'object Two {\n val a: func(shared Acc) -> Void\n val b: func(shared Acc) -> Void\n}\nfunc run(t: Two) {\n t.a(get())\n t.b(get()) }\n',
        '', 'run(Two(nop, @))'),
    'two_fields_deep': (
        'object Two {\n val a: func(shared Acc) -> Void\n val b: func(shared Acc) -> Void\n}\nobject Wrap { val t: Two }\nfunc low(t: Two) { t.b(get()) }\nfunc run(w: Wrap) { low(w.t) }\n',
        '', 'run(Wrap(Two(nop, @)))'),
    'field_view': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(l: View[Hook]) { l[0].g(get()) }\n',
        'val l = [Hook(@)]', 'run(l.view())'),
    'for_hooks': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(l: [Hook]) { for h in l { h.g(get()) } }\n',
        'val l = [Hook(nop), Hook(@)]', 'run(l)'),
    'given_result': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc pick(h: Hook) -> func(shared Acc) -> Void { return h.g }\nfunc run(h: Hook) { pick(h)(get()) }\n',
        '', 'run(Hook(@))'),
    'given_result2': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc pick(h: Hook) -> func(shared Acc) -> Void { return h.g }\nfunc run(h: Hook) {\n val f = pick(h)\n f(get()) }\n',
        '', 'run(Hook(@))'),
    'obj_result': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc mk(f: func(shared Acc) -> Void) -> Hook { return Hook(f) }\nfunc run(f: func(shared Acc) -> Void) { mk(f).g(get()) }\n',
        '', 'run(@)'),
    'init_swapped': (
        'object Two {\n var a: func(shared Acc) -> Void\n var b: func(shared Acc) -> Void\n init(b: func(shared Acc) -> Void, a: func(shared Acc) -> Void) {\n self.a = a\n self.b = b\n }\n}\nfunc run(t: Two) { t.a(get()) }\n',
        '', 'run(Two(nop, @))'),
    'named_init': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n init of(n: Int, g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(h: Hook) { h.g(get()) }\n',
        '', 'run(Hook.of(1, @))'),
    'later_field': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(h: Hook) { h.g(get()) }\n',
        'var h = Hook(nop)\nh.g = @', 'run(h)'),
    'loop_carried': (
        'func run() {\n var f = nop\n for i in range(2) {\n f(get())\n f = @ } }\n',
        '', 'run()'),
    'defer': (
        'object Hook {\n    var g: func(shared Acc) -> Void\n    init(g: func(shared Acc) -> Void) { self.g = g }\n}\nfunc run(h: Hook) { defer h.g(get()) }\n',
        '', 'run(Hook(@))'),
}

# A lambda that sends what it is given on a channel it captured (SEND).
CAPTURED = {
    'mk': (
        'func mk(ch: shared Channel[shared Acc]) -> func(shared Acc) -> Void { return func(a: shared Acc) { SEND } }\n',
        'val f = mk(ch)', 'f(o)'),
    'mk_field': (
        'object K { val f: func(shared Acc) -> Void }\nfunc run(k: K, o: shared Acc) { k.f(o) }\n',
        'val k = K(func(a: shared Acc) { SEND })', 'run(k, o)'),
    'mk_alias': (
        'func mk(ch0: shared Channel[shared Acc]) -> func(shared Acc) -> Void { return func(a: shared Acc) {\n val ch = ch0\n SEND } }\n',
        'val f = mk(ch)', 'f(o)'),
    'mk_holder': (
        'object Q { val c: shared Channel[shared Acc] }\nfunc mk(q: Q) -> func(shared Acc) -> Void { return func(a: shared Acc) {\n val ch = q.c\n SEND } }\n',
        'val f = mk(Q(ch))', 'f(o)'),
    'mk_list': (
        'func mk(ch: shared Channel[shared Acc]) -> func(shared Acc) -> Void { return func(a: shared Acc) { SEND } }\n',
        'val f = [mk(ch)]', 'f[0](o)'),
    'mk_two': (
        'func mk(ch: shared Channel[shared Acc]) -> func(shared Acc) -> Void { return func(a: shared Acc) { SEND } }\nfunc low(f: func(shared Acc) -> Void, a: shared Acc) { f(a) }\nfunc run(f: func(shared Acc) -> Void, a: shared Acc) { low(f, a) }\n',
        'val f = mk(ch)', 'run(f, o)'),
    'mk_method': (
        'object B {\n val ch: shared Channel[shared Acc]\n func mk() -> func(shared Acc) -> Void {\n val ch = self.ch\n return func(a: shared Acc) { SEND } }\n}\n',
        'var b = B(ch)\nval f = b.mk()', 'f(o)'),
    'mk_wrap': (
        'object W { val a: shared Acc }\nfunc mk(ch: shared Channel[shared Acc]) -> func(W) -> Void { return func(w: W) {\n val a = w.a\n SEND } }\n',
        'val f = mk(ch)', 'f(W(o))'),
    'mk_run': (
        'func mk(ch: shared Channel[shared Acc]) -> func(shared Acc) -> Void { return func(a: shared Acc) { SEND } }\nfunc run(f: func(shared Acc) -> Void, a: shared Acc) { f(a) }\n',
        '', 'run(mk(ch), o)'),
}


# Checked as a library, where a function value may be one that is not in view:
# what a data set gives to its function may be on several threads as it is.
LIBRARY = {
    'mapped': """threadsafe object Tag { val n: Int }
object Item { val v: shared Tag }
threadsafe interface Src { readonly func get(i: Int) -> Item }
threadsafe object Mapped impl Src {
    val inner: [Src]
    val f: threadsafe func(Item) -> Item
    readonly func get(i: Int) -> Item {
        val f = self.f
        return f(self.inner[0].get(i))
    }
}
func start(d: Src, jobs: shared Channel[Int], done: shared Channel[Item]) -> Task[Int] {
    val ds = shared d.copy()
    val h = spawn("w") {
        for i in range(3) { done.send(ds.get(jobs.recv())) }
        return 1
    }
    return h.take()
}
pub func many(d: Src, jobs: shared Channel[Int], done: shared Channel[Item]) {
    var ts: [Task[Int]] = []
    for i in range(2) { ts.push(start(d, jobs, done)) }
}
""",
}


def shapes():
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'which_function_shapes.txt')) as f:
        for part in f.read().split('\n== ')[1:]:
            head, text = part.split('\n', 1)
            yield (*head.split(), text + '\n')


def exact():
    for name, (decls, setup, call) in {**EXACT, **PLACED}.items():
        for kind in ('race', 'own'):
            text = PRELUDE + 'func nop(a: shared Acc) { }\n' + decls + main_with(setup, call)
            yield kind, 'exact.' + name, text.replace('@', 'bump' if kind == 'race' else 'nop').replace('$', 'get' if kind == 'race' else 'fresh')
    for name, text in LIBRARY.items():
        yield 'own', 'library.' + name, text
    for name, bad, ok, text in shapes():
        text = PRELUDE + 'func nop(a: shared Acc) { }\nfunc fresh() -> shared Acc { return shared Acc(1) }\nfunc out(a: shared Acc) { hub.send(a) }\n' + text
        yield 'race', 'shape.' + name, text.replace('@', bad)
        yield 'own', 'shape.' + name, text.replace('@', ok)
    for name, (decls, setup, call) in CAPTURED.items():
        for kind in ('race', 'own'):
            text = (PRELUDE + decls + 'func main() {\n    val ch = shared Channel[shared Acc](4)\n    val o = shared Acc(0)\n' +
                    (pad(setup) + '\n' if setup else '') + pad(call) + '\n' + ('' if kind == 'race' else '    ch.send(shared Acc(1))\n') +
                    '    val t = spawn("t") {\n        work(ch)\n        return 0\n    }\n    bump(o)\n    await t\n}\n')
            yield kind, 'captured.' + name, text.replace('SEND', 'ch.send(a)' if kind == 'race' else 'bump(a)')


# The correct programs that are refused: no name in the code says which
# function it is, or the same call of a function by its name is refused too.
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'which_function_refused.txt')) as f:
    REFUSED = {f'own.{line.split(":")[0]}.{cell}' for line in f if line.strip() and line[0] != '#' for cell in line.split(':')[1].split()}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--modes', default='default,strict')
    ap.add_argument('--part', default='0/1', help='I/N: every Nth program, from the Ith')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split('/'))
    todo = [c for c in cells() if a.k in f'{c[0]}.{c[1]}' and not (a.tsan and c[1].startswith('library'))][part::parts]
    tmp = a.keep or tempfile.mkdtemp(prefix='which_function_')
    os.makedirs(tmp, exist_ok=True)

    def one(c):
        kind, cell, text = c
        name = f'{kind}.{cell}'
        where = os.path.join(tmp, name)
        os.makedirs(where, exist_ok=True)
        path = os.path.join(where, 'p.iron')
        with open(path, 'w') as f:
            f.write(text)
        if a.tsan:
            env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0')
            exe = os.path.join(where, 'p')
            r = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', exe], cwd=where, env=env,
                               capture_output=True, text=True, timeout=300)
            if r.returncode:
                return [(False, name, 'build', (r.stdout + r.stderr)[-300:])]
            seen = False
            for _ in range(60 if kind == 'race' else 2):
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                seen = seen or 'data race' in r.stderr
                if seen:
                    break
            os.remove(exe)
            return [(seen == (kind == 'race'), name, 'tsan', 'race' if seen else 'none')]
        out = []
        for mode in a.modes.split(','):
            cmd = [ironc, 'check', path] + ([] if mode == 'default' else [f'--borrow-check={mode}'])
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            codes = sorted({l[6:11] for l in (r.stdout + r.stderr).split('\n') if l.startswith('error[')})
            if kind == 'race' or name in REFUSED:
                ok = r.returncode != 0 and bool(codes) and set(codes) <= {'E0379', 'E0380'}
            else:
                ok = r.returncode == 0
            out.append((ok, name, mode, ','.join(codes) or ('accepted' if r.returncode == 0 else f'rc {r.returncode} ' + (r.stdout + r.stderr)[:200])))
        return out

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = [x for r in ex.map(one, todo) for x in r]
    wrong = 0
    for ok, name, mode, got in res:
        if a.list or not ok:
            print('ok  ' if ok else 'FAIL', name, f'[{mode}]', got)
        wrong += not ok
    print(f'which_function_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, {len(todo)} programs')
    if not a.keep:
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
