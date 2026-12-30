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
  twice, apart  what the numbers and the lists say (#4026): `xs[i % 2]`, a list
            that has one object twice, an object that is put back (reject);
            another number, another object, one turn that sends (accept);
  body      what changes the list or the field on the way (#4026): each method of a
            list, a function, a condition, a lambda, another name, and two
            objects that lead to one;
  unnamed   the channel is in a value that no name has: `Pipe(ch).put(x)`;
  gap       a race that is accepted, with the issue that holds it.

  reject, accept: E0379 or nothing, with `on` and `strict`. ThreadSanitizer
  reports every `reject` and `gap` and no `accept` (--tsan). `OVER`: correct, and
  refused.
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
        # (The run follows the inner loop: it is never left without a new one.)
        A('replaced_in_an_inner_loop', program(turns(s('b.a') + '\nvar d = false\nwhile not d {\n    b.a = shared Acc(i)\n    d = true\n}'), BOX))
        # Refused before #4005 too: what a method or a callee is given may be what was sent.
        for name, call in (('method', 'b.renew(i)'), ('callee', 'ren(b, i)')):
            A('replaced_by_a_' + name, program(turns(s('b.a') + '\n' + call), 'var b = Nd(shared Acc(0))', 'func ren(var b: Nd, i: Int) { b.renew(i) }\n'), OVER)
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
    S(ACCEPT, 'used_by_the_sender', 'proc(ch, a.recv())', decls=f'func proc(ch: {CH}, c: shared Acc) {{\n    use(c)\n    ch.send(c)\n}}\n')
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


def numbers():
    """What the turns send, by the numbers and the lists they have (#4026)."""
    two, four = ('val xs = [' + ', '.join(f'shared Acc({i})' for i in range(n)) + ']' for n in (2, 4))
    more, pair = two.replace('val', 'var'), OBJ + '\nval xs = [o, o, o, o]'
    rg = 'object Rg {\n    %s i: Int\n    init(i: Int) { self.i = i }\n}\n'
    xs, one = f'ch: {CH}, xs: [shared Acc]', f'ch: {CH}, a: shared Acc'
    other_box = '\nval e = shared Nd(shared Acc(1))'
    for by, send in SENDS.items():
        s = lambda x: send % x

        def put(into, kind):
            def add(name, text):
                into[f'{kind}.{by}.{name}'] = text
            return add
        R, A, O = put(REJECT, 'twice'), put(ACCEPT, 'apart'), put(OVER, 'apart')
        # The number comes back.
        R('element_of_two', program(turns(s('xs[i % 2]')), two))
        R('half', program(turns(s('xs[i / 2]')), two))
        R('number_with_a_name', program(turns('val j = i % 2\n' + s('xs[j]')), two))
        R('two_branches', program(turns('if i < 2 { ' + s('xs[i]') + ' } else { ' + s('xs[i - 2]') + ' }'), two))
        R('ring', program('var k = 0\n' + turns(s('xs[k]') + '\nk = (k + 1) % 2'), two))
        R('while_ring', program('var k = 0\nvar n = 0\nwhile n < 4 {\n    ' + s('xs[k]') + '\n    k += 1\n    if k == 2 { k = 0 }\n    n += 1\n}', two))
        R('outer_turn', program('for k in range(2) {\n    for i in range(2) { ' + s('xs[i]') + ' }\n}', two))
        R('of_a_parameter', function(xs, turns(s('xs[i % 2]')), 'ch, xs', two))
        R('of_a_length', function(xs + ', n: Int', 'for i in range(n) { ' + s('xs[i % xs.len()]') + ' }', 'ch, xs, 4', two))
        R('of_a_number', function(xs + ', n: Int, m: Int', 'for i in range(n) { ' + s('xs[i % m]') + ' }', 'ch, xs, 4, 2', two))
        R('beside_a_condition', function(xs + ', b: Bool', turns('if b { ' + s('xs[i % 2]') + ' }'), 'ch, xs, true', two))
        R('from_the_end', program(turns(s('xs[xs.len() - 1]')), two))
        for name, how in (('val', 'val'), ('var', 'var')):
            R(f'number_in_a_{name}_field', program(turns(s('xs[r.i]')), two + '\nval r = shared Rg(1)', rg % how))
        R('number_in_a_var', program('var k = 0\n' + turns(s('xs[k]')), two))
        A('element_of_four', program(turns(s('xs[i % 4]')), four))
        A('guarded', program(turns('if i < 2 { ' + s('xs[i % 2]') + ' }') + REST, two))
        A('every_other_turn', program('for i in range(8) {\n    if i % 2 == 0 { ' + s('xs[i / 2]') + ' }\n}', four))
        A('as_long_as_the_list', function(xs, 'for i in range(xs.len()) { ' + s('xs[i % xs.len()]') + ' }', 'ch, xs', four))
        A('replaced_by_its_number', program(turns(s('xs[i % 2]') + '\nxs[i % 2] = shared Acc(i)'), more))
        A('pushed_then_the_last', program(turns(s('xs[xs.len() - 1]') + '\nxs.push(shared Acc(i))'), more))
        A('last_taken_off', program('while xs.len() > 0 {\n    ' + s('xs[xs.len() - 1]') + '\n    val z = xs.pop()\n}', four.replace('val', 'var')))
        # One object is in the list more than once.
        R('listed', program(turns(s('xs[i]')), pair))
        R('listed_by_another_name', program(turns(s('xs[i]')), OBJ + '\nval p = o\nval xs = [o, p, shared Acc(1), shared Acc(2)]'))
        R('pushed', program(turns(s('xs[i]')), OBJ + '\nvar xs: [shared Acc] = []\nfor i in range(4) { xs.push(o) }'))
        R('each_listed', program('for c in xs { ' + s('c') + ' }', pair))
        R('listed_by_the_turn', function(one, turns('val q = [a]\n' + s('q[0]')), 'ch, o'))
        R('listed_for_a_callee', function(xs, turns(s('xs[i]')), 'ch, xs', pair))
        R('listed_at_the_call', function(xs, turns(s('xs[i]')), 'ch, [o, o, o, o]'))
        A('first_of_the_listed', function(xs, s('xs[0]'), 'ch, xs', pair, rest=REST))
        A('each_element', program('for c in xs { ' + s('c') + ' }', four))
        A('each_pushed', program('for c in xs { ' + s('c') + ' }', 'var xs: [shared Acc] = []\nfor i in range(4) { xs.push(shared Acc(i)) }'))
        # The object is put back, or another place is changed.
        R('own_field', program(turns(s('b.a') + '\nb.a = b.a'), BOX))
        R('put_back', program(turns(s('b.a') + '\nval z = b.a\nb.a = z'), BOX))
        R('put_there_each_time', program(turns('b.a = o\n' + s('b.a')), OBJ + '\n' + BOX))
        R('another_pushed', program(turns(s('xs[0]') + '\nxs.push(shared Acc(i))'), more))
        R('another_object_changed', program(turns(s('b.a') + '\ne.a = shared Acc(i)'), BOX + other_box))
        A('new_put_there', program(turns(s('b.a') + '\nval z = shared Acc(i)\nb.a = z'), BOX))
        A('old_put_back', program(turns('val z = b.a\nb.a = shared Acc(i)\n' + s('b.a') + '\nb.a = z'), BOX))
        A('var_given_a_new_one', program(turns(s('o') + '\no = shared Acc(i)'), 'var o = shared Acc(9)'))
        R('var_given_a_new_one_once', program(turns(s('o') + '\nif i == 2 { o = shared Acc(i) }'), 'var o = shared Acc(9)'))
        R('var_with_another_name', program(turns('val p = o\n' + s('o') + '\no = shared Acc(i)\nuse(p)'), 'var o = shared Acc(9)'))
        # One turn alone sends.
        for name, what, setup in (('local', 'o', OBJ), ('field', 'b.a', BOX)):
            A(f'on_one_turn_{name}', program(turns('if i == 2 { ' + s(what) + ' }') + REST, setup))
            A(f'by_a_flag_{name}', program('var sent = false\n' + turns('if not sent {\n    ' + s(what) + '\n    sent = true\n}') + REST, setup))
            R(f'on_two_turns_{name}', program(turns('if i > 1 { ' + s(what) + ' }') + REST, setup))
            R(f'on_one_turn_and_used_{name}', program(turns('if i == 2 { ' + s(what) + ' }\nuse(' + what + ')') + REST, setup))
            R(f'by_a_flag_set_back_{name}', program('var sent = false\n' + turns('if not sent {\n    ' + s(what) + '\n    sent = true\n}\nif i == 1 { sent = false }') + REST, setup))
        A('on_the_turn_it_is_given', function(one + ', n: Int, k: Int', 'for i in range(n) { if i == k { ' + s('a') + ' } }', 'ch, o, 4, 2', rest=REST))
        A('by_a_flag_in_a_long_loop', function(one + ', n: Int', 'var sent = false\nfor i in range(n) {\n    if not sent {\n        ' + s('a') + '\n        sent = true\n    }\n}', 'ch, o, 4', rest=REST))
        R('on_one_turn_of_the_inner_loop', function(one, 'for k in range(2) {\n    for i in range(4) { if i == 2 { ' + s('a') + ' } }\n}', 'ch, o', rest=REST))
        # The elements of a list that the function was given may be one object.
        O('each_of_a_parameter', function(xs, 'for c in xs { ' + s('c') + ' }', 'ch, xs', four))
    # What the run does not know (found in review: each was once believed).
    odd = 'func odd(i: Int) -> Bool { return i < 3 }\n'
    var, more = 'var o = shared Acc(9)', 'var xs = [shared Acc(0), shared Acc(1)]'
    nested = 'var xss = [[shared Acc(0), shared Acc(1)]]'

    def R(name, *parts):
        REJECT['twice.unknown.' + name] = program(*parts)

    def A(name, *parts):
        ACCEPT['apart.unknown.' + name] = program(*parts)
    R('turn_left_before_the_new_one', turns('ch.send(o)\nif odd(i) { continue }\no = shared Acc(i)'), var, odd)
    R('turn_left_with_the_send', turns('if odd(i) {\n    ch.send(o)\n    continue\n}\no = shared Acc(i)') + REST, var, odd)
    R('turn_left_in_a_match', turns('ch.send(o)\nmatch i {\n    0 -> { continue }\n    else -> { }\n}\no = shared Acc(i)'), var)
    R('turn_left_before_the_flag', 'var s = false\n' + turns('if not s {\n    ch.send(o)\n    if odd(i) { continue }\n    s = true\n}'), OBJ, odd)
    R('list_not_filled', 'for i in range(1) {\n    xs[1] = xs[0]\n    if odd(i) { break }\n    xs[1] = shared Acc(8)\n}\nfor c in xs { ch.send(c) }' + REST, more, odd)
    R('global_counted_by_a_callee', 'gk = 0\n' + turns('if i == gk { ch.send(o) }\nnx()'), OBJ, 'var gk = 0\nfunc nx() { gk += 1 }\n')
    R('global_flag_set_back', 'gs = false\n' + turns('if not gs {\n    ch.send(o)\n    gs = true\n}\nnx()'), OBJ, 'var gs = false\nfunc nx() { gs = false }\n')
    A('global_that_counts', 'gk = 0\n' + turns('ch.send(xs[gk])\nnx()'), four, 'var gk = 0\nfunc nx() { gk += 1 }\n')
    R('list_in_a_list', 'xss[0][1] = xss[0][0]\nfor c in xss[0] { ch.send(c) }' + REST, nested)
    R('pushed_to_a_list_in_a_list', 'xss[0].push(o)\nxss[0].push(o)\nfor c in xss[0] { ch.send(c) }', OBJ + '\nvar xss = [[shared Acc(0), shared Acc(1)]]')
    A('replaced_in_a_list_in_a_list', turns('ch.send(xss[0][0])\nxss[0][0] = shared Acc(i)'), nested)
    A('number_of_another_object', turns('ch.send(xs[r.i])\nr = Rg(i + 1)'), 'var r = Rg(0)\n' + four, rg % 'var')
    A('number_counted_up_by_an_init', turns('ch.send(xs[r.i])\nval z = Up(r)'), 'val r = shared Rg(0)\n' + four,
      rg % 'var' + 'object Up {\n    val n: Int\n    init(r: shared Rg) {\n        self.n = 0\n        r.i += 1\n    }\n}\n')
    A('sent_by_who_owns_it', 'for g in range(2) {\n    for i in range(4) { if own(i, g) { ch.send(xs[i]) } }\n}', four, 'func own(i: Int, g: Int) -> Bool { return i % 2 == g }\n')
    into = 'object Tw {\n    var n: shared Nd\n    init(n: shared Nd) { self.n = n }\n}\n'
    A('changed_through_another_object', 'b.n = x\n' + turns('ch.send(x.a)\nb.n.a = shared Acc(i)'), 'val x = shared Nd(shared Acc(0))\nval b = shared Tw(shared Nd(shared Acc(1)))', into)
    twice = OBJ + '\nval xs = [o, o]'
    for name, params, body, args in (('one_is_asked_for', ', n: Int', 'for i in range(n) { ch.send(xs[i]) }', ', 1'),
                                     ('the_first_in_a_match', '', 'for i in range(2) {\n    match i {\n        0 -> { ch.send(xs[i]) }\n        else -> { }\n    }\n}', ''),
                                     ('it_leaves', '', 'for i in range(2) {\n    ch.send(xs[i])\n    if odd(i) { return }\n}', ''),
                                     ('on_its_own_channel', '', f'val q = {CH}(4)\nfor i in range(2) {{ q.send(xs[i]) }}\nch.send(q.recv())', '')):
        ACCEPT['apart.unknown.listed_and_' + name] = function(xs + params, body, 'ch, xs' + args, twice, odd, REST)
    REJECT['twice.unknown.listed_and_two_are_asked_for'] = function(xs + ', n: Int', 'for i in range(n) { ch.send(xs[i]) }', 'ch, xs, 2', twice, rest=REST)
    # Two objects that are new, and lead to one.
    nds = HEAD.replace('use(ch.recv())', 'use(ch.recv().a)').replace('func work(ch: shared Channel[shared Acc])', 'func work(ch: shared Channel[shared Nd])')
    for into, name, more in ((REJECT, 'twice.unknown.part_of_two', 'b.a = a.a\n'), (OVER, 'apart.unknown.parts_of_their_own', '')):
        into[name] = nds + 'func main() {\n' + ind('val ch = shared Channel[shared Nd](8)\nval a = shared Nd(shared Acc(0))\nval b = shared Nd(shared Acc(1))\n' + more + 'val ns = [a, b]\nval t = spawn("t") { return work(ch) }\n'
            'val u = spawn("u") { return work(ch) }\nfor n in ns { ch.send(n) }\nfor i in range(2) { ch.send(shared Nd(shared Acc(i))) }\nprintln("{await t} {await u}")') + '}\n'


def bodies():
    """What a call, a method of the list or a field does to what is sent (#4026)."""
    two, four = ('var xs = [' + ', '.join(f'shared Acc({i})' for i in range(n)) + ']' for n in (2, 4))
    send = '\nfor i in range(2) { ch.send(xs[i]) }' + '\nfor i in range(2) { ch.send(shared Acc(i)) }'
    odd = 'func odd(i: Int) -> Bool { return i < 3 }\n'
    LIST = '[shared Acc]'

    def R(name, *parts):
        REJECT['body.' + name] = program(*parts)

    def A(name, *parts):
        ACCEPT['body.' + name] = program(*parts)

    def G(name, *parts):
        GAP['gap.' + name] = (4026, program(*parts))
    # Each change of a list, with an object that is there and with a new one.
    for name, change in (('set', 'xs.set(1, %s)'), ('insert', 'xs.insert(0, %s)'), ('push', 'xs.clear()\nxs.push(shared Acc(5))\nxs.push(%s)')):
        same = 'val z = xs[0]\n'
        R(f'{name}.same', same + change % 'z' + (send if name != 'push' else '\nxs[0] = z' + send), two)
        A(f'{name}.new', change % 'shared Acc(7)' + send, two)
    R('pop.same', 'val z = xs.pop()\nxs.push(xs[0])' + send, two)
    A('pop.put_back', 'val z = xs.pop()\nxs.push(z)' + send, two)
    A('pop.new', 'val z = xs.pop()\nxs.push(shared Acc(7))' + send, two)
    R('remove.same', 'xs[3] = xs[0]\nxs.remove(1)\nxs.remove(1)' + send, four)
    A('remove.apart', 'xs[1] = xs[0]\nxs.remove(1)' + send, four)
    A('clear', 'xs[1] = xs[0]\nxs.clear()\nfor i in range(2) { xs.push(shared Acc(i)) }' + send, two)
    # A function that is called.
    dup = f'func dup(var xs: {LIST}, i: Int) {{ xs[i] = xs[0] }}\n'
    R('callee.puts', 'dup(xs, 1)' + send, two, dup)
    A('callee.puts_the_same', 'dup(xs, 0)' + send, two, dup)
    A('callee.of_a_copy', 'var ys = xs.copy()\ndup(ys, 1)\nprintln("{ys.len()}")' + send, two, dup)
    R('callee.pushes', 'grow(xs, o, 2)' + send, OBJ + f'\nvar xs: {LIST} = []', f'func grow(var xs: {LIST}, o: shared Acc, n: Int) {{ for i in range(n) {{ xs.push(o) }} }}\n')
    A('callee.pushes_new', 'grow(xs, 2)' + send, f'var xs: {LIST} = []', f'func grow(var xs: {LIST}, n: Int) {{ for i in range(n) {{ xs.push(shared Acc(i)) }} }}\n')
    R('callee.makes', '\n' + send, OBJ + '\nval xs = mk(o)', f'func mk(o: shared Acc) -> {LIST} {{ return [o, o] }}\n')
    A('callee.makes_new', '\n' + send, 'val xs = mk()', f'func mk() -> {LIST} {{ return [shared Acc(1), shared Acc(2)] }}\n')
    R('callee.gives_it_back', 'val z = first(xs)\nxs[1] = z' + send, two, f'func first(xs: {LIST}) -> shared Acc {{ return xs[0] }}\n')
    R('callee.of_a_callee', 'over(xs)' + send, two, dup + f'func over(var xs: {LIST}) {{ dup(xs, 1) }}\n')
    A('callee.recursive', 'down(xs, 2)' + send, two, f'func down(var xs: {LIST}, n: Int) {{\n    if n > 0 {{\n        xs[0] = shared Acc(n)\n        down(xs, n - 1)\n    }}\n}}\n')
    A('callee.replaces_what_it_put', 'both(xs)' + send, two, f'func both(var xs: {LIST}) {{\n    xs[1] = xs[0]\n    xs[0] = shared Acc(4)\n}}\n')
    A('callee.returns_before', 'dup2(xs, 1)' + send, two, odd + f'func dup2(var xs: {LIST}, n: Int) {{\n    if n == 1 {{ return }}\n    xs[1] = xs[0]\n}}\n')
    G('changed_by_a_callee_that_asks', 'dup3(xs, 1)' + send, two, odd + f'func dup3(var xs: {LIST}, n: Int) {{ if odd(n) {{ xs[1] = xs[0] }} }}\n')
    G('changed_by_a_lambda', 'val one = [1]\none.forEach(func(i: Int) { xs[i] = xs[0] })' + send, two)
    R('copy.of_a_list', 'val xs = [o, o].copy()' + send, OBJ)
    A('copy.changed_itself', 'val xs = zs.copy()\nzs[1] = zs[0]\nprintln("{zs.len()}")' + send, two.replace('xs', 'zs'))
    # A condition before the loop.
    R('if.puts', 'if odd(1) { xs[1] = xs[0] }' + send, two, odd)
    R('if.else_puts', 'if odd(4) { println("no") } else { xs[1] = xs[0] }' + send, two, odd)
    R('if.of_two', 'if odd(9) { println("no") }\nif odd(1) { xs[1] = xs[0] }' + send, two, odd)
    A('if.one_or_the_other', 'if odd(1) { xs[0] = o } else { xs[1] = o }' + send, OBJ + '\n' + two, odd)
    A('if.never_both', 'if odd(1) { xs[0] = o }\nif not odd(1) { xs[1] = o }' + send, OBJ + '\n' + two, odd)
    # A lambda that the list runs for each.
    R('each.twice', 'for k in range(2) { xs.forEach(func(c: shared Acc) { ch.send(c) }) }', two)
    R('each.listed', 'xs.forEach(func(c: shared Acc) { ch.send(c) })', OBJ + '\nval xs = [o, o, o, o]')
    A('each.once', 'xs.forEach(func(c: shared Acc) { ch.send(c) })', four)
    A('each.of_new_ones', 'for k in range(2) {\n    val xs = [shared Acc(k), shared Acc(k)]\n    xs.forEach(func(c: shared Acc) { ch.send(c) })\n}')
    REJECT['body.each.twice_of_a_parameter'] = function(f'ch: {CH}, xs: {LIST}', 'for k in range(2) { xs.forEach(func(c: shared Acc) { ch.send(c) }) }', 'ch, xs', two)
    ACCEPT['body.each.once_of_a_parameter'] = function(f'ch: {CH}, xs: {LIST}', 'xs.forEach(func(c: shared Acc) { ch.send(c) })', 'ch, xs', four)
    # A list that goes through two functions.
    g = f'func g(ch: {CH}, xs: {LIST}, n: Int) {{ for i in range(n) {{ ch.send(xs[i]) }} }}\n'
    REJECT['body.given.two_deep'] = function(f'ch: {CH}, xs: {LIST}', 'g(ch, xs, 4)', 'ch, [o, o, o, o]', decls=g)
    ACCEPT['body.given.two_deep_the_first'] = function(f'ch: {CH}, xs: {LIST}', 'g(ch, xs, 1)', 'ch, [o, o]', decls=g, rest=REST)
    # The field of an object that has two names.
    st = 'object St {\n    var a: shared Acc\n    var s: shared Acc\n    init(a: shared Acc, s: shared Acc) {\n        self.a = a\n        self.s = s\n    }\n    func swap() {\n        val x = self.a\n        self.a = self.s\n        self.s = x\n    }\n}\n'
    R('name.put_back', turns('ch.send(b.a)\ne.a = e.s'), 'val b = shared St(shared Acc(0), shared Acc(1))\nval e = b', st)
    R('name.swapped', turns('ch.send(b.a)\nb.swap()'), 'val b = shared St(shared Acc(0), shared Acc(1))', st)
    A('name.new_by_the_other', turns('b.a = o\ne.a = shared Acc(i)\nch.send(b.a)'), OBJ + '\n' + BOX + '\nval e = b')
    boxes = f'ch: {CH}, b: shared Nd, e: shared Nd, o: shared Acc'
    ACCEPT['body.name.two_parameters'] = function(boxes, turns('b.a = o\ne.a = shared Acc(i)\nch.send(b.a)'), 'ch, b, b, o', OBJ + '\n' + BOX)
    # What is not read may change a field too (found in review): `b.a` is what
    # `b.s` was, or a new one, whatever was put there before.
    fld = '''object Bx {
    var a: shared Acc
    var s: shared Acc
    init(a: shared Acc, s: shared Acc) {
        self.a = a
        self.s = s
    }
    func back() { self.a = %s }
    func back_with(i: Int) { self.a = %s }
}
interface Bk { func go(b: shared Bx) }
object By impl Bk {
    val n: Int
    func go(b: shared Bx) { b.a = %s }
}
object Up {
    val n: Int
    init(b: shared Bx) {
        self.n = 1
        b.a = %s
    }
}
object Dd {
    val b: shared Bx
    drop { self.b.a = %s }
}
func num(b: shared Bx) -> Int {
    b.a = %s
    return 1
}
func rec(b: shared Bx, k: Int) {
    if k > 0 {
        rec(b, k - 1)
        return
    }
    b.a = %s
}
func put(b: shared Bx) { b.a = %s }
func eat(d: Dd) { println("e") }
func mk(b: shared Bx) -> Dd { return Dd(b) }
func odd(i: Int) -> Bool { return i < 3 }
enum En {
    One(Dd),
    No
}
'''
    old, new = [], []
    for value, into in (('.s', old), ('new', new)):
        v = lambda who: f'{who}.s' if value == '.s' else 'shared Acc(6)'
        into.append(fld % (v('self'), v('self'), v('b'), v('b'), v('self.b'), v('b'), v('b'), v('b')))
    for name, how in (('method', 'b.back()'), ('method_given_a_number', 'b.back_with(1)'), ('printed', 'println("{num(b)}")'), ('asked', 'if num(b) == 9 { println("x") }'),
                      ('counted', 'val k = num(b) + 1\nprintln("{k}")'), ('matched', 'match num(b) {\n    1 -> { println("1") }\n    else -> { println("2") }\n}'),
                      ('recursive', 'rec(b, 2)'), ('function_value', 'val f = put\nf(b)'), ('interface', 'var k: Bk = By(1)\nk.go(b)'), ('init', 'println("{Up(b).n}")'),
                      ('each', 'val bs = [b]\nbs.forEach(put)'), ('scope', 'if true {\n    val d = Dd(b)\n    println("{d.b.a.v}")\n}'),
                      ('cleared', 'var ds = [Dd(b)]\nds.clear()'), ('replaced', 'var ds = [Dd(b)]\nds = []\nprintln("{ds.len()}")'),
                      ('given_for_a_moment', 'eat(Dd(b))'), ('made_for_nothing', 'mk(b)'), ('result_replaced', 'var d = mk(b)\nval q = shared Bx(shared Acc(0), shared Acc(1))\nd = mk(q)'),
                      ('scope_under_a_condition', 'if odd(1) {\n    val d = Dd(b)\n    println("{d.b.a.v}")\n}'),
                      ('part_of_a_match', 'match En.One(Dd(b)) {\n    En.One(d) -> { println("m") }\n    En.No -> { println("n") }\n}')):
        setup = 'val b = shared Bx(shared Acc(0), shared Acc(1))'
        after = f'\n{how}\nval ys = [z, b.a]\nfor c in ys {{ ch.send(c) }}' + '\nfor i in range(2) { ch.send(shared Acc(i)) }'
        R('unread.' + name, 'b.a = shared Acc(2)\nb.s = shared Acc(3)\nval z = b.s' + after, setup, old[0])
        A('unread.' + name + '.new', 'val z = b.a' + after.replace('for c in ys { ch.send(c) }', 'for i in range(2) { ch.send(ys[i]) }'), setup, new[0])
    for name, value, into in (('same', 'b.s', R), ('new', 'shared Acc(6)', A)):
        text = 'for c in ys { ch.send(c) }' if into is R else 'for i in range(2) { ch.send(ys[i]) }'
        into(f'unread.deferred.{name}', f'b.a = shared Acc(2)\nb.s = shared Acc(3)\nval z = b.{"s" if into is R else "a"}\nif true {{ defer b.a = {value} }}\nval ys = [z, b.a]\n{text}'
             '\nfor i in range(2) { ch.send(shared Acc(i)) }', 'val b = shared Bx(shared Acc(0), shared Acc(1))', old[0])
    # A `var` parameter that is a field has two names in the body.
    var_fld = 'func sv(var x: shared Acc, b: shared Bx) -> shared Acc {\n    x = %s\n    return b.a\n}\n'
    for name, value, into in (('same', 'b.s', R), ('new', 'shared Acc(6)', A)):
        text = 'for c in ys { ch.send(c) }' if into is R else 'for i in range(2) { ch.send(ys[i]) }'
        into(f'unread.var_field.{name}', f'b.a = shared Acc(2)\nb.s = shared Acc(3)\nval z = b.s\nval y = sv(b.a, b)\nval ys = [z, y]\n{text}'
             '\nfor i in range(2) { ch.send(shared Acc(i)) }', 'val b = shared Bx(shared Acc(0), shared Acc(1))', old[0] + var_fld % value)
    # A condition that comes again, and a number that is a `Bool`.
    A('if.and_then_not', 'val c = odd(1)\nif c { xs[1] = xs[0] }\nif not c { for i in range(2) { ch.send(xs[i]) } }', two + REST.replace('range(3)', 'range(4)'), odd)
    gb = f'func g(ch: {CH}, xs: {LIST}, b: Bool) {{ for i in range(2) {{ if b {{ ch.send(xs[i]) }} }} }}\n'
    ACCEPT['body.given.not_asked_for'] = function(f'ch: {CH}, xs: {LIST}', 'g(ch, xs, false)', 'ch, [o, o]', decls=gb, rest='\nfor i in range(4) { ch.send(shared Acc(i)) }')
    REJECT['body.given.asked_for'] = function(f'ch: {CH}, xs: {LIST}', 'g(ch, xs, true)', 'ch, [o, o]', decls=gb, rest='\nfor i in range(2) { ch.send(shared Acc(i)) }')
    # Two objects that are new, and lead to one.
    nds = HEAD.replace('use(ch.recv())', 'use(ch.recv().a)').replace('func work(ch: shared Channel[shared Acc])', 'func work(ch: shared Channel[shared Nd])')

    def part(into, name, setup, body, decls=''):
        into['body.part.' + name] = nds + decls + 'func main() {\n' + ind(
            f'val ch = shared Channel[shared Nd](8)\n{setup}\nval t = spawn("t") {{ return work(ch) }}\nval u = spawn("u") {{ return work(ch) }}\n{body}\n'
            'println("{await t} {await u}")') + '}\n'
    rest = '\nfor i in range(2) { ch.send(shared Nd(shared Acc(i))) }'
    ns, each = 'var ns = [shared Nd(shared Acc(0)), shared Nd(shared Acc(1))]', 'for i in range(2) { ch.send(ns[i]) }' + rest
    part(REJECT, 'stored', ns + '\nns[1].a = ns[0].a', each)
    part(REJECT, 'stored_by_a_callee', ns + '\nlink(ns[1], ns[0])', each, 'func link(n: shared Nd, m: shared Nd) { n.a = m.a }\n')
    part(REJECT, 'built', OBJ + '\nval ns = [shared Nd(o), shared Nd(o)]', each)
    part(REJECT, 'of_the_turn', OBJ, turns('val n = shared Nd(shared Acc(1))\nn.a = o\nch.send(n)'))
    part(REJECT, 'of_no_name', OBJ, turns('ch.send(shared Nd(o))'))
    part(ACCEPT, 'none', ns, each)
    part(ACCEPT, 'replaced', ns + '\nns[1].a = ns[0].a\nns[1].a = shared Acc(3)', each)
    part(ACCEPT, 'replaced_by_a_method', ns + '\nns[1].a = ns[0].a\nns[1].renew(3)', each)
    given = f'func go(ch: shared Channel[shared Nd], ns: [shared Nd]) {{ for i in range(2) {{ ch.send(ns[i]) }} }}\n'
    held = {}
    part(held, 'given', OBJ + '\nval ns = [shared Nd(o), shared Nd(o)]', 'go(ch, ns)' + rest, given)
    GAP['gap.part_of_two_in_a_given_list'] = (4026, held['body.part.given'])
    # What the two lead to is a lock, or a channel: threads may share it.
    for name, typ, make, use in (('lock', 'shared Mutex[Int]', 'shared Mutex(0)', 'n.m.lock().set(n.m.lock().get())'), ('channel', 'shared Channel[Int]', 'shared Channel[Int](8)', 'n.m.send(1)')):
        use = 'val g = n.m.lock()\n        g.set(g.get() + 1)' if name == 'lock' else use
        ACCEPT[f'body.part.a_{name}'] = (f'object Bx {{\n    val m: {typ}\n    var v: Int\n    init(m: {typ}) {{\n        self.m = m\n        self.v = 0\n    }}\n}}\n'
            f'func work(ch: shared Channel[shared Bx]) -> Int {{\n    for i in range(2) {{\n        val n = ch.recv()\n        {use}\n        n.v += 1\n    }}\n    return 1\n}}\nfunc main() {{\n' + ind(
            f'val ch = shared Channel[shared Bx](8)\nval m = {make}\nval t = spawn("t") {{ return work(ch) }}\nval u = spawn("u") {{ return work(ch) }}\nfor i in range(4) {{ ch.send(shared Bx(m)) }}\nprintln("{{await t}} {{await u}}")') + '}\n')


def cells():
    for group in (REJECT, ACCEPT, OVER, GAP):
        group.clear()
    for part in (same, other, stage, unnamed, numbers, bodies):
        part()
    runner.GAPS.clear()
    runner.GAPS.update(GAP)
    return [(want, name, text) for want, group in (('reject', REJECT), ('accept', ACCEPT), ('over', OVER)) for name, text in group.items()] + \
        [('gap', name, text) for name, (_, text) in GAP.items()]


if __name__ == '__main__':
    runner.cells = cells
    sys.exit(runner.main())
