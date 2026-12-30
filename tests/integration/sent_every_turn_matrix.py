#!/usr/bin/env python3
"""One object that every turn of a loop sends (#4005).

    for i in range(4) { ch.send(self.cur) }      // two threads take one object

`sent_by_callee_matrix.py` has the ways to a send. Here the send is in a loop,
and the question is whether the next turn sends the same object:

  same      the place that is sent (a parameter, a field, an element, a global,
            a `val` read from one of them, what a method sends of its value) by
            the way it is sent (in place, by a callee) and the loop (reject);
  other     correct: another object is there on each turn, whoever puts it
            there: the turn, a method, a callee, another name (accept);
  stage     a turn that receives an object, uses it and sends it on: correct,
            unless the object was sent twice or is kept (reject);
  unnamed   the channel is in a value that no name has: `Pipe(ch).put(x)`;
  gap       a race that is accepted, with the issue that holds it.

  reject, accept: E0379 or nothing, with `on` and `strict`. ThreadSanitizer
  reports every `reject` and `gap` and no `accept` (--tsan), but `OVER`: correct,
  and refused, as the same send of a local is.
The options and the runner are those of inner_lock_matrix.py.
"""
import sys

import inner_lock_matrix as runner

REJECT, ACCEPT, OVER, GAP = {}, {}, {}, {}
CH = 'shared Channel[shared Acc]'
HEAD = f'''object Acc {{
    var v: Int
    init(v: Int) {{ self.v = v }}
}}
object Nd {{
    var a: shared Acc
    var n: Int
    init(a: shared Acc) {{
        self.a = a
        self.n = 0
    }}
    func tick() {{ self.n += 1 }}
    func renew(i: Int) {{ self.a = shared Acc(i) }}
}}
func use(a: shared Acc) {{ for i in range(400000) {{ a.v = (a.v * 31 + i) % 1000003 }} }}
func work(ch: {CH}) -> Int {{
    for i in range(2) {{ use(ch.recv()) }}
    return 1
}}
func snd(ch: {CH}, a: shared Acc) {{ ch.send(a) }}
'''
SENDS = {'place': 'ch.send(%s)', 'call': 'snd(ch, %s)'}
OBJ = 'val o = shared Acc(0)'
BOX = 'val b = shared Nd(shared Acc(0))'
REST = '\nfor i in range(3) { ch.send(shared Acc(i)) }'


def ind(text):
    return ''.join('    ' + line + '\n' for line in text.split('\n') if line)


def program(body, setup='', decls=''):
    """`body` sends four objects on `ch`, which two threads take from."""
    return HEAD + decls + 'func main() {\n' + ind(
        f'val ch = {CH}(8)\n{setup}\nval t = spawn("t") {{ return work(ch) }}\nval u = spawn("u") {{ return work(ch) }}\n'
        f'{body}\nprintln("{{await t}} {{await u}}")') + '}\n'


def function(params, body, args, setup=OBJ, decls='', rest=''):
    return program(f'f({args}){rest}', setup, decls + f'func f({params}) {{\n{ind(body)}}}\n')


def turns(body):
    return 'for i in range(4) {\n' + ind(body) + '}'


def same():
    param = f'ch: {CH}, a: shared Acc'
    for by, send in SENDS.items():
        def R(name, text):
            REJECT[f'same.{by}.{name}'] = text
        s = lambda x: send % x
        R('parameter', function(param, turns(s('a')), 'ch, o'))
        R('parameter_while', function(param, 'var i = 0\nwhile i < 4 {\n    i += 1\n    ' + s('a') + '\n}', 'ch, o'))
        R('parameter_nested', function(param, 'for i in range(2) {\n    for j in range(2) { ' + s('a') + ' }\n}', 'ch, o'))
        R('parameter_parallel', function(param, 'for i in range(4) parallel { ' + s('a') + ' }', 'ch, o'))
        R('parameter_lambda', function(param, 'val g = func() { ' + s('a') + ' }\n' + turns('g()'), 'ch, o'))
        R('parameter_task', function(param, turns('val p = spawn("p") {\n    ' + s('a') + '\n    return 1\n}\nprintln("{await p}")'), 'ch, o'))
        R('parameter_optional', function(f'ch: {CH}, a: shared Acc?', turns('if a != null { ' + s('a') + ' }'), 'ch, o'))
        R('parameter_renamed', function(param, turns('val d = a\n' + s('d')), 'ch, o'))
        R('field', function(f'ch: {CH}, b: shared Nd', turns(s('b.a')), 'ch, b', BOX))
        R('field_of_a_value', function(f'ch: {CH}, b: Nd', turns(s('b.a')), 'ch, Nd(o)'))
        R('field_of_self', program('q.go()', f'{OBJ}\nval q = Q(o, ch)', f'object Q {{\n    val a: shared Acc\n    val q: {CH}\n    readonly func go() {{ for i in range(4) {{ '
                                   + s('self.a').replace('ch', 'self.q') + ' } }\n}\n'))
        R('field_of_a_local', program(turns(s('b.a')), BOX))
        R('field_beside_a_change', program(turns(s('b.a') + '\nb.n += 1\nb.tick()'), 'var b = Nd(shared Acc(0))'))
        R('field_renamed', program(turns('val k = b\nval d = k.a\n' + s('d')), BOX))
        R('field_of_a_renamed', program(turns('val k = b\n' + s('k.a')), BOX))
        R('field_changed_once', program(turns(s('b.a') + '\nif i == 1 { b.a = shared Acc(i) }'), BOX))
        R('element', program(turns(s('xs[0]')), 'val xs = [shared Acc(0)]'))
        R('element_by_a_name', program(turns(s('xs[k]')), 'val k = 0\nval xs = [shared Acc(0)]'))
        R('element_of_the_outer_turn', program('for k in range(1) {\n' + ind(turns(s('xs[k]'))) + '}', 'val xs = [shared Acc(0)]'))
        # What `k` was read from may change: `k` does not.
        R('element_by_a_name_read_before', program(turns(s('xs[k]') + '\nq += 1'), 'var q = 0\nval k = q\nval xs = [shared Acc(0)]'))
        R('field_of_a_box_read_before', program(turns(s('k.a') + '\nb = shared Nd(shared Acc(i))'), 'var b = shared Nd(shared Acc(0))\nval k = b'))
        R('field_beside_a_closure', program(turns(s('b.a') + '\nup()'), BOX + '\nvar n = 0\nval up = func() { n += 1 }'))
        R('field_beside_a_task', program(turns(s('b.a') + '\nval p = spawn("p") { return 1 }\nprintln("{await p}")'), BOX))
        R('element_got', program(turns(s('xs.get(0)')), 'val xs = [shared Acc(0)]'))
        R('field_of_an_element', program(turns('val k = bs[0]\n' + s('k.a')), 'val bs = [shared Nd(shared Acc(0))]'))
        R('global', program(turns(s('g')), '', 'val g = shared Acc(0)\n'))
    nds = HEAD.replace('use(ch.recv())', 'use(ch.recv().a)').replace('func work(ch: shared Channel[shared Acc])', 'func work(ch: shared Channel[Nd])')
    REJECT['same.whole_value'] = nds + 'func f(ch: shared Channel[Nd], b: Nd) { for i in range(4) { ch.send(b) } }\nfunc main() {\n' + ind(
        'val ch = shared Channel[Nd](8)\nval t = spawn("t") { return work(ch) }\nval u = spawn("u") { return work(ch) }\nf(ch, Nd(shared Acc(0)))\nprintln("{await t} {await u}")') + '}\n'
    # Each channel has a thread of its own: both take the one object.
    REJECT['same.each_channel'] = HEAD + f'func f(cs: [{CH}], a: shared Acc) {{ for c in cs {{ c.send(a) }} }}\nfunc one(ch: {CH}) -> Int {{\n    use(ch.recv())\n    return 1\n}}\nfunc main() {{\n' + ind(
        f'val a = {CH}(1)\nval b = {CH}(1)\nval t = spawn("t") {{ return one(a) }}\nval u = spawn("u") {{ return one(b) }}\nf([a, b], shared Acc(0))\nprintln("{{await t}} {{await u}}")') + '}\n'
    REJECT['same.or_stop'] = function(param, turns('val z = ch.send_or_stop(a)'), 'ch, o')


SENDER = f'''object Q {{
    var a: shared Acc
    val q: {CH}
    var n: Int
    init(a: shared Acc, q: {CH}) {{
        self.a = a
        self.q = q
        self.n = 0
    }}
    func go() {{
        self.q.send(self.a)
        self.n += 1
    }}
    func next() {{
        self.q.send(self.a)
        self.a = shared Acc(1)
    }}
}}
'''


def other():
    for by, send in SENDS.items():
        def A(name, text, into=ACCEPT):
            into[f'other.{by}.{name}'] = text
        s = lambda x: send % x
        param = f'ch: {CH}, a: shared Acc'
        four = 'val xs = [shared Acc(0), shared Acc(1), shared Acc(2), shared Acc(3)]'
        A('once', function(param, s('a'), 'ch, o', rest=REST))
        A('then_returns', function(param, turns('if i == 2 {\n    ' + s('a') + '\n    return\n}'), 'ch, o', rest=REST))
        A('then_leaves_the_loop', function(param, turns(s('a') + '\nbreak'), 'ch, o', rest=REST))
        A('element_of_the_turn', function(f'ch: {CH}, xs: [shared Acc]', turns(s('xs[i]')), 'ch, xs', four))
        A('element_counted', program('var k = 0\nwhile k < 4 {\n    ' + s('xs[k]') + '\n    k += 1\n}', four))
        A('element_taken_off', program('while xs.len() > 0 {\n    ' + s('xs[0]') + '\n    xs.remove(0)\n}', four.replace('val', 'var')))
        A('element_replaced', program(turns(s('xs[0]') + '\nxs[0] = shared Acc(i)'), 'var xs = [shared Acc(0)]'))
        A('new', program(turns('val c = shared Acc(i)\nuse(c)\n' + s('c'))))
        A('in_a_new_box', program(turns('val b = shared Nd(shared Acc(i))\n' + s('b.a'))))
        A('replaced_after', program(turns(s('b.a') + '\nb.a = shared Acc(i)'), 'var b = Nd(shared Acc(0))'))
        A('replaced_before', program(turns('b.a = shared Acc(i)\n' + s('b.a')), BOX))
        A('replaced_by_another_name', program(turns(s('b.a') + '\ne.a = shared Acc(i)'), BOX + '\nval e = b'))
        A('box_replaced', program(turns(s('b.a') + '\nb = Nd(shared Acc(i))'), 'var b = Nd(shared Acc(0))'))
        A('next_of_a_chain', program('while n != null {\n    ' + s('n.a') + '\n    n = n.next\n}', 'var n: shared Ln? = null\nfor i in range(4) { n = shared Ln(shared Acc(i), n) }',
                                     'object Ln {\n    val a: shared Acc\n    val next: shared Ln?\n}\n'))
        # The number of the element is counted up by someone else.
        count = 'object Rg {\n    var i: Int\n    init(i: Int) { self.i = i }\n    func up() { self.i += 1 }\n}\n'
        for name, decls, setup, num, up in (
                ('field', count, 'var r = Rg(0)', 'r.i', 'r.i += 1'), ('field_of_a_handle', count, 'val r = shared Rg(0)', 'r.i', 'r.up()'),
                ('ring', count, 'var r = Rg(0)', 'r.i', 'r.i = (r.i + 1) % 4'), ('callee', 'func bump(var k: Int) { k += 1 }\n', 'var k = 0', 'k', 'bump(k)'),
                ('closure', '', 'var k = 0\nval up = func() { k += 1 }', 'k', 'up()'), ('element', '', 'var q = [0]', 'q[0]', 'q[0] = i + 1'),
                ('global', 'var gk = 0\n', '', 'gk', 'gk += 1'), ('global_by_a_callee', 'var gk = 0\nfunc nx() { gk += 1 }\n', '', 'gk', 'nx()')):
            A('counted_in_a_' + name, program(turns(s(f'xs[{num}]') + '\n' + up), four + '\n' + setup, decls))
            A('read_from_a_' + name, program(turns(f'val j = {num}\n' + s('xs[j]') + '\n' + up), four + '\n' + setup, decls))
        A('reversed', program('for i in range(2) {\n    ' + s('xs[0]') + '\n    xs.reverse()\n}\nfor i in range(2) { ch.send(shared Acc(i)) }', 'var xs = [shared Acc(0), shared Acc(1)]'))
        A('replaced_by_a_task', program(turns(s('b.a') + '\nval p = spawn("p") {\n    b.a = shared Acc(i)\n    return 1\n}\nprintln("{await p}")'), BOX))
        A('on_a_channel_of_its_own', program(turns((send % 'b.a').replace('ch', 'a') + '\nval z = dr(a)') + '\nfor i in range(4) { ch.send(shared Acc(i)) }', f'val a = {CH}(8)\n' + BOX,
                                             f'func dr(x: {CH}) -> Int {{\n    val c = x.recv()\n    return 1\n}}\n'))
        # The way around the loop that does not replace it is never taken.
        A('replaced_in_an_inner_loop', program(turns(s('b.a') + '\nvar d = false\nwhile not d {\n    b.a = shared Acc(i)\n    d = true\n}'), BOX), OVER)
        for name, body in (('own_field', 'b.a = b.a'), ('put_back', 'val z = b.a\nb.a = z')):
            GAP[f'{by}.replaced_by_its_{name}'] = (4026, program(turns(s('b.a') + '\n' + body), BOX))
        GAP[f'{by}.element_counted_from_the_end'] = (4026, program(turns(s('xs[xs.len() - 1]')), 'val xs = [shared Acc(0)]'))
        # Refused before #4005 too: what a method or a callee is given may be what was sent.
        for name, call in (('method', 'b.renew(i)'), ('callee', 'ren(b, i)')):
            A('replaced_by_a_' + name, program(turns(s('b.a') + '\n' + call), 'var b = Nd(shared Acc(0))', 'func ren(var b: Nd, i: Int) { b.renew(i) }\n'), OVER)
        # The way to the send is not followed by the value of a condition: as for a local.
        A('on_one_turn', function(param, turns('if i == 2 { ' + s('a') + ' }'), 'ch, o', rest=REST), OVER)
        A('local_on_one_turn', program(turns('if i == 2 { ' + s('o') + ' }') + REST, OBJ), OVER)
        # Two elements may be one object.
        A('each_element', program('for c in xs { ' + s('c') + ' }', four), OVER)
        GAP[f'{by}.element_of_two'] = (4026, program(turns(s('xs[i % 2]')), 'val xs = [shared Acc(0), shared Acc(1)]'))
        GAP[f'{by}.element_there_twice'] = (4026, program(turns(s('xs[i]')), OBJ + '\nval xs = [o, o, o, o]'))
    for kind, param, arg, setup in (('var', 'var q: Q', 'q', f'{OBJ}\nvar q = Q(o, ch)'), ('handle', 'q: shared Q', 'shared Q(o, ch)', OBJ)):
        REJECT[f'same.method.{kind}'] = function(param, turns('q.go()'), arg, setup, SENDER)
        ACCEPT[f'other.method.{kind}'] = function(param, turns('q.next()'), arg, setup, SENDER)
    ACCEPT['other.method.each_its_own'] = program('for q in qs { q.go() }', 'val qs = [' + ', '.join(f'shared Q(shared Acc({i}), ch)' for i in range(4)) + ']', SENDER)


def stage():
    up = f'val a = {CH}(8)'
    new, one = 'for i in range(4) { a.send(shared Acc(i)) }', 'for i in range(4) { a.send(o) }'

    def S(into, name, body, feed=new, more='', args='', setup='', decls=''):
        into['stage.' + name] = function(f'a: {CH}, ch: {CH}{more}', turns(body), f'a, ch{args}', f'{up}\n{OBJ}\n{setup}\n{feed}', decls)
    take = 'val c = a.recv()\nuse(c)\n'
    for by, send in SENDS.items():
        S(ACCEPT, by, take + send % 'c')
        S(REJECT, by + '.used_after', take + send % 'c' + '\nuse(c)')
        S(REJECT, by + '.sent_twice', take + send % 'c' + '\n' + send % 'c')
        S(REJECT, by + '.fed_twice', take + send % 'c', one)
        S(REJECT, by + '.kept', 'val c = a.recv()\nuse(last)\nlast = c\n' + send % 'c', more=', var last: shared Acc', args=', l', setup='var l = shared Acc(9)')
        S(REJECT, by + '.kept_in_a_list', 'val c = a.recv()\nfor x in xs { use(x) }\nxs.push(c)\n' + send % 'c', more=', var xs: [shared Acc]', args=', l', setup='var l: [shared Acc] = []')
        S(REJECT, by + '.beside_another_name', take + send % 'c' + '\nuse(d)', 'a.send(o)\nfor i in range(3) { a.send(shared Acc(i)) }', ', d: shared Acc', ', o')
        # A channel that stays in the function: what is sent on it is not handed over there.
        for name, frm, decl in (('', 'a', ''), ('.renamed', 'e', 'val e = a')):
            REJECT[f'stage.{by}.in_one_function{name}'] = program(turns(f'val c = {frm}.recv()\n' + send % 'c'), f'{up}\n{OBJ}\n{one}\n{decl}')
    S(ACCEPT, 'fans_out', take + 'if i % 2 == 0 { ch.send(c) } else { snd(ch, c) }')
    S(ACCEPT, 'or_stop', 'val c = a.recv_or_stop()\nif c != null {\n    use(c)\n    ch.send(c)\n}')
    # What a call receives and gives on has no name to follow: `val c = a.recv()` has.
    S(OVER, 'used_by_the_sender', 'proc(ch, a.recv())', decls=f'func proc(ch: {CH}, c: shared Acc) {{\n    use(c)\n    ch.send(c)\n}}\n')
    S(ACCEPT, 'named_then_used_by_the_sender', 'val c = a.recv()\nproc(ch, c)', decls=f'func proc(ch: {CH}, c: shared Acc) {{\n    use(c)\n    ch.send(c)\n}}\n')
    boxes = f'func f(a: shared Channel[shared Nd], ch: {CH}) {{\n    for i in range(4) {{\n        val n = a.recv()\n        ch.send(n.a)\n    }}\n}}\n'
    for into, what in ((ACCEPT, 'shared Acc(i)'), (REJECT, 'o')):
        into['stage.out_of_a_box'] = program('f(a, ch)', f'val a = shared Channel[shared Nd](8)\n{OBJ}\nfor i in range(4) {{ a.send(shared Nd({what})) }}', boxes)


def unnamed():
    pipe = f'''interface Sink {{ readonly func put(a: shared Acc) }}
object Pipe impl Sink {{
    val q: {CH}
    readonly func put(a: shared Acc) {{ self.q.send(a) }}
}}
func feed(s: Sink, a: shared Acc) {{ s.put(a) }}
'''
    for name, body in (('receiver', 'Pipe(ch).put(a)'), ('argument', 'feed(Pipe(ch), a)'), ('handle', '(shared Pipe(ch)).put(a)'), ('named', 'val p = Pipe(ch)\np.put(a)')):
        d = pipe + f'func w(ch: {CH}, a: shared Acc) {{\n{ind(body)}}}\n'
        REJECT['unnamed.' + name] = program('w(ch, o)\nuse(o)' + REST, OBJ, d)
        ACCEPT['unnamed.' + name] = program('use(o)\nw(ch, o)' + REST, OBJ, d)


def cells():
    for group in (REJECT, ACCEPT, OVER, GAP):
        group.clear()
    for part in (same, other, stage, unnamed):
        part()
    runner.GAPS.clear()
    runner.GAPS.update(GAP)
    return [(want, name, text) for want, group in (('reject', REJECT), ('accept', ACCEPT), ('over', OVER)) for name, text in group.items()] + \
        [('gap', name, text) for name, (_, text) in GAP.items()]


if __name__ == '__main__':
    runner.cells = cells
    sys.exit(runner.main())
