#!/usr/bin/env python3
"""An object that something other than a `send` in place sends (#3969).

    func put(ch: shared Channel[shared Acc], a: shared Acc) { ch.send(a) }
    put(c, o)
    o.v += 1      // the thread that received `o` may be writing it

`callee_channel_matrix.py` has the calls that name the object and the channel.
Here is every other way to a send:

  ways     how the function, the block or the value that sends gets the object
           and the channel. Each is written twice: the object is used after it
           was sent (reject) and before (accept);
  tasks    the same send made by a task that is awaited: the receiver goes on;
  turns    a value made of the object and the channel sends it, once or in every
           turn of a loop, with new objects and with one that has another name;
  twice    one object is given to two values whose blocks send it, so two threads
           take it (reject); each value has its own (accept);
  apart    correct: another object of the type is used;
  gap      a race that is accepted, with the issue that holds it.

  reject, accept: E0379 or nothing, with `on` and `strict`. ThreadSanitizer
  reports every `reject` and `gap` and no `accept` (--tsan), but `OVER`: correct,
  and refused.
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
    init(a: shared Acc) {{ self.a = a }}
}}
func use(a: shared Acc) {{ for i in range(100000) {{ a.v = (a.v * 31 + i) % 1000003 }} }}
func work(ch: {CH}) -> Int {{
    val a: shared Acc = ch.recv()
    use(a)
    return a.v
}}
'''
PUT = f'func put(ch: {CH}, a: shared Acc) {{ ch.send(a) }}\n'
RUN = f'func run(f: func({CH}, shared Acc) -> Void, ch: {CH}, a: shared Acc) {{ f(ch, a) }}\n'
SAME = f'func same(ch: {CH}) -> {CH} {{ return ch }}\n'
# The receiver takes from the channel of a global.
GC = f'val gc = {CH}(1)\nfunc gwork() -> Int {{ return work(gc) }}\n'
CUR = 'var cur = shared Acc(1)\n'


def pair(name, last):
    """An object with both, that sends: in a method or in its `drop` block."""
    return f'''object {name} {{
    var a: shared Acc
    val q: {CH}
    init(a: shared Acc, q: {CH}) {{
        self.a = a
        self.q = q
    }}
    {last} {{ self.q.send(self.a) }}
}}
'''


HUB, END = pair('Hub', 'func go()'), pair('End', 'drop')


def program(decls, *parts):
    return HEAD + decls + 'func main() {\n' + ''.join('    ' + l + '\n' for p in parts if p for l in p.split('\n')) + '}\n'


def way(name, decls, send, setup='', use='use(o)', work='work(c)', gap=None, over=False):
    start = (f'val c = {CH}(1)', 'val o = shared Acc(0)', setup)
    task, end = f'val t = spawn("t") {{ return {work} }}', 'println("{await t}")'
    racy = program(decls, *start, send, task, use, end)
    if gap:
        GAP[name] = (gap, racy)
    else:
        REJECT['ways.' + name] = racy
    (OVER if over else ACCEPT)['ways.' + name] = program(decls, *start, use, send, task, end)


def ways():
    # The channel has another name in the function, or none.
    way('channel_given_back', SAME + f'func put(ch: {CH}, a: shared Acc) {{ same(ch).send(a) }}\n', 'put(c, o)')
    way('channel_of_a_method', f'object Q {{\n    val q: {CH}\n    readonly func ch() -> {CH} {{ return self.q }}\n}}\n'
        'func put(q: Q, a: shared Acc) { q.ch().send(a) }\n', 'put(Q(c), o)')
    way('channel_renamed', f'func put(ch: {CH}, a: shared Acc) {{\n    val e = ch\n    val b = a\n    e.send(b)\n}}\n', 'put(c, o)')
    way('channel_of_a_field', f'object Q {{ val q: {CH} }}\nfunc put(h: Q, a: shared Acc) {{\n    val e = h.q\n    e.send(a)\n}}\n', 'put(Q(c), o)')
    way('channel_in_a_list', f'func put(cs: [{CH}], a: shared Acc) {{ cs[0].send(a) }}\n', 'put(cs, o)', 'val cs = [c]')
    # `put` sends one object on each channel of a list (#4005): correct for a list of one.
    way('every_channel_of_a_list', f'func put(cs: [{CH}], a: shared Acc) {{ for x in cs {{ x.send(a) }} }}\n', 'put(cs, o)', 'val cs = [c]', over=True)
    way('channel_in_a_channel', f'func put(cs: shared Channel[{CH}], a: shared Acc) {{\n    val ch = cs.recv()\n    ch.send(a)\n}}\n',
        'put(cs, o)', f'val cs = shared Channel[{CH}](1)\ncs.send(c)')
    way('channel_weak', 'func put(ch: weak Channel[shared Acc], a: shared Acc) {\n    val s = ch.shared()\n    if s != null { s.send(a) }\n}\n',
        'put(c.weak(), o)')
    way('channel_global_renamed', GC + 'func put(a: shared Acc) {\n    val e = gc\n    e.send(a)\n}\n', 'put(o)', work='gwork()')
    way('channel_global_given_back', GC + f'func hub() -> {CH} {{ return gc }}\nfunc put(a: shared Acc) {{ hub().send(a) }}\n', 'put(o)', work='gwork()')
    way('default_method', f'interface P {{\n    func ch() -> {CH}\n    func put(a: shared Acc) {{ self.ch().send(a) }}\n}}\n'
        f'object Q impl P {{\n    val q: {CH}\n    func ch() -> {CH} {{ return self.q }}\n}}\n', 'p.put(o)', 'var p = Q(c)')
    # One value has both.
    way('both_in_one', HUB, 'k.go()', 'var k = Hub(o, c)')
    way('both_behind_a_handle', HUB, 'k.go()', 'val k = shared Hub(o, c)')
    way('both_put_in_one', HUB + f'func put(ch: {CH}, a: shared Acc) {{\n    var g = Hub(a, ch)\n    g.go()\n}}\n', 'put(c, o)')
    # A block sends it where the value ends.
    way('drop_scope', END, 'if true { val k = End(o, c) }')
    way('drop_in_a_callee', END + f'func put(ch: {CH}, a: shared Acc) {{ val k = End(a, ch) }}\n', 'put(c, o)')
    way('drop_replaced', END, 'k = End(shared Acc(2), c2)', f'val c2 = {CH}(4)\nvar k = End(o, c)')
    way('drop_in_a_field', END + 'object Out { val k: End }\n', 'if true { val z = Out(End(o, c)) }')
    way('drop_in_a_list', END, 'xs.clear()', 'var xs = [End(o, c)]')
    way('drop_in_an_enum', END + 'enum E {\n    A(End),\n    B\n}\n', 'if true { val e = E.A(End(o, c)) }')
    way('drop_shared', END, 'if true { val z = shared End(o, c) }')
    way('drop_of_a_temporary', END + 'func nop(k: End) { }\n', 'nop(End(o, c))')
    way('drop_calls', PUT + END.replace('self.q.send(self.a)', 'put(self.q, self.a)'), 'if true { val k = End(o, c) }')
    # Slots from 60 on have one bit of the summary together.
    way('many_parameters', 'func put(' + ''.join(f'p{i}: Int, ' for i in range(70)) + f'ch: {CH}, a: shared Acc) {{ ch.send(a) }}\n', 'put(' + '1, ' * 70 + 'c, o)')
    # A function given by its name.
    way('given', PUT + RUN, 'run(put, c, o)')
    way('given_twice', PUT + RUN + RUN.replace('func run', 'func run2').replace('{ f(ch, a)', '{ run(f, ch, a)'), 'run2(put, c, o)')
    way('given_in_a_callee', PUT + RUN + f'func p2(ch: {CH}, a: shared Acc) {{ run(put, ch, a) }}\n', 'p2(c, o)')
    give = 'func give(a: shared Acc) -> Int {\n    gc.send(a)\n    return 1\n}\n'
    way('given_to_map', GC + give, 'val ns = xs.map(give)', 'val xs = [o]', work='gwork()')
    way('given_to_map_in_a_callee', GC + give + 'func all(xs: [shared Acc]) { val ns = xs.map(give) }\n', 'all(xs)', 'val xs = [o]', work='gwork()')
    way('held_by_a_global', PUT + 'val gf = put\n', 'gf(c, o)')
    # The callee finds the object in a global; here it has another name.
    way('global_object', CUR + f'func put(ch: {CH}) {{ ch.send(cur) }}\n', 'put(c)', 'cur = o')
    way('global_object_in_a_field', 'var box = Nd(shared Acc(1))\n' + f'func put(ch: {CH}) {{ ch.send(box.a) }}\n', 'put(c)', 'box.a = o')
    way('global_object_and_channel', CUR + GC + 'func put() { gc.send(cur) }\n', 'put()', 'cur = o', work='gwork()')
    way('global_object_deep', CUR + GC + f'func p0(ch: {CH}) {{ ch.send(cur) }}\nfunc put() {{ p0(gc) }}\n', 'put()', 'cur = o', work='gwork()')
    way('global_object_by_a_method', CUR + f'object H {{\n    val qs: [{CH}]\n    readonly func go() {{ self.qs[0].send(cur) }}\n}}\n', 'h.go()', 'cur = o\nval h = H([c])')
    way('global_object_by_a_block', CUR + f'object K {{\n    val q: {CH}\n    drop {{ self.q.send(cur) }}\n}}\n', 'if true { val k = K(c) }', 'cur = o')
    way('global_object_by_a_given_function', CUR + f'func ps(ch: {CH}) {{ ch.send(cur) }}\nfunc r1(f: func({CH}) -> Void, ch: {CH}) {{ f(ch) }}\n', 'r1(ps, c)', 'cur = o')
    # Which function it is is not known here.
    way('held_by_a_field', PUT + f'object F {{ val f: func({CH}, shared Acc) -> Void }}\n', 'h.f(c, o)', 'val h = F(put)', gap=4022)
    way('held_by_a_list', PUT, 'fs[0](c, o)', 'val fs = [put]', gap=4022)
    way('held_by_a_var', PUT, 'f(c, o)', f'var f = put\nif o.v > 5 {{ f = func(a: {CH}, b: shared Acc) {{ }} }}', gap=4022)
    way('made_by_a_function', f'func mk(ch: {CH}) -> func(shared Acc) -> Void {{\n    return func(a: shared Acc) {{ ch.send(a) }}\n}}\n', 'f(o)', 'val f = mk(c)', gap=4022)


def tasks():
    for name, decls, send in (('call', PUT, 'put(c, o)'), ('given', PUT + RUN, 'run(put, c, o)'), ('drop', END, 'val k = End(o, c)')):
        by = f'val u = spawn("u") {{\n    {send}\n    return 1\n}}\nprintln("{{await u}}")'
        start = (f'val c = {CH}(1)', 'val o = shared Acc(0)')
        t, end = 'val t = spawn("t") { return work(c) }', 'println("{await t}")'
        REJECT['tasks.' + name] = program(decls, *start, by, t, 'use(o)', end)
        ACCEPT['tasks.' + name] = program(decls, *start, 'use(o)', by, t, end)
    # What it sends is new: it is over when it was awaited.
    ACCEPT['tasks.new'] = program(PUT, f'val c = {CH}(1)', 'val o = shared Acc(0)', 'val u = spawn("u") {\n    use(o)\n    put(c, shared Acc(1))\n    return 1\n}\nprintln("{await u}")',
                                  'val t = spawn("t") { return work(c) }', 'use(o)', 'println("{await t}")')


def turns():
    eat = f'func eat(ch: {CH}) -> Int {{\n    var n = 0\n    for i in range(2) {{ n += work(ch) }}\n    return n\n}}\n'
    start = f'val c = {CH}(8)\nval t = spawn("t") {{ return eat(c) }}\nval u = spawn("u") {{ return eat(c) }}'
    end = 'println("{await t} {await u}")'
    for by, decls, go in (('drop', END, None), ('method', HUB, 'k.go()')):
        kind = 'val k = End(%s, c)' if go is None else 'var k = Hub(%s, c)'

        def T(into, name, *body, before='', after=''):
            loop = 'for i in range(4) {\n' + ''.join('    ' + l + '\n' for p in body for l in p.split('\n') if l) + '}'
            into[f'turns.{by}.{name}'] = program(decls + eat, start, before, loop, after, end)
        go = go or ''
        new, inner = 'val o = shared Acc(i)', lambda *p: 'if true {\n' + ''.join('    ' + l + '\n' for l in p if l) + '}'
        T(ACCEPT, 'new', new, 'use(o)', kind % 'o', go)
        T(REJECT, 'new_used_after', new, inner(kind % 'o', go), 'use(o)')
        T(REJECT, 'one_object', kind % 'o', go, before='val o = shared Acc(0)')
        T(REJECT, 'second_name', new, 'val p = o', inner(kind % 'o', go), 'use(p)')
        T(REJECT, 'name_taken_out', new, 'var p = shared Acc(9)', inner(kind % 'o', 'p = k.a', go), 'use(p)')
        T(REJECT, 'put_in_later', new, inner((kind % 'shared Acc(1)').replace('val k', 'var k'), 'k.a = o', go), 'use(o)')
        T(REJECT, 'boxed', 'val o = shared Nd(shared Acc(i))', inner(kind % 'o.a', go), 'use(o.a)')
        T(ACCEPT, 'new_beside_a_box', kind % 'shared Acc(i)', go, before='val n = shared Nd(shared Acc(0))', after='use(n.a)')
        T(ACCEPT, 'named_beside_a_box', new, kind % 'o', go, before='val n = shared Nd(shared Acc(0))', after='use(n.a)')
    REJECT['turns.method.used_through_it'] = program(HUB + eat, start, 'for i in range(4) {\n    var k = Hub(shared Acc(i), c)\n    k.go()\n    k.a.v += 1\n    use(k.a)\n}', end)


def twice():
    """`%s` is `o` twice, or two objects."""
    two = END + 'object Two {\n    val a: End\n    val b: End\n}\n'
    boxes = END + 'object Two {\n    val a: shared End\n    val b: shared End\n}\n'
    types = END + pair('Eof', 'drop') + 'object Two {\n    val a: End\n    val b: Eof\n}\n'
    both = pair('Q2', 'drop').replace('var a: shared Acc', 'var a: shared Acc\n    val b: shared Acc').replace('init(a: shared Acc', 'init(a: shared Acc, b: shared Acc') \
        .replace('self.a = a', 'self.a = a\n        self.b = b').replace('{ self.q.send(self.a) }', '{\n        self.q.send(self.a)\n        self.q.send(self.b)\n    }')
    start = (f'val c = {CH}(4)', 'val o = shared Acc(0)', 'val p = shared Acc(1)', 'val t = spawn("t") { return work(c) }', 'val u = spawn("u") { return work(c) }')
    for name, decls, body in (
            ('two_values', END, 'val k = End(%s, c)\nval j = End(%s, c)'),
            ('fields', two, 'val z = Two(End(%s, c), End(%s, c))'),
            ('fields_behind_handles', boxes, 'val z = Two(shared End(%s, c), shared End(%s, c))'),
            ('two_types', types, 'val z = Two(End(%s, c), Eof(%s, c))'),
            ('list', END, 'val xs = [End(%s, c), End(%s, c)]'),
            ('pushed', END, 'var xs: [End] = []\nxs.push(End(%s, c))\nxs.push(End(%s, c))'),
            ('map', END, 'var m = Map[String, End]()\nm.put("a", End(%s, c))\nm.put("b", End(%s, c))'),
            ('reassigned', END, 'var k = End(%s, c)\nk = End(%s, c)'),
            ('temporaries', END + 'func nop(a: End, b: End) { }\n', 'nop(End(%s, c), End(%s, c))'),
            ('one_block', both, 'val z = Q2(%s, %s, c)'),
            ('callee', END + f'func pp(a: shared Acc, b: shared Acc, ch: {CH}) {{ val z = [End(a, ch), End(b, ch)] }}\n', 'pp(%s, %s, c)')):
        # (Refused as in place, `ch.send(a)` and `ch.send(b)` of two parameters, or because what the
        # block of the value that was there first has is not followed.)
        over = name in ('callee', 'map', 'reassigned', 'temporaries', 'one_block')
        for into, args in ((REJECT, ('o', 'o')), (OVER if over else ACCEPT, ('o', 'p'))):
            into['twice.' + name] = program(decls, *start, 'if true {\n' + ''.join('    ' + l + '\n' for l in (body % args).split('\n')) + '}', 'println("{await t} {await u}")')
    REJECT['twice.second_name'] = program(END, *start, 'val q = o', 'if true { val xs = [End(o, c), End(q, c)] }', 'println("{await t} {await u}")')
    REJECT['twice.in_a_box'] = program(END + 'object Enb {\n    val n: shared Nd\n    val q: ' + CH + '\n    drop { self.q.send(self.n.a) }\n}\n', *start,
                                       'val n = shared Nd(o)', 'if true { val z = [Enb(n, c)]\n    val xs = [End(o, c)] }', 'println("{await t} {await u}")')
    for into, arg in ((REJECT, 'o'), (ACCEPT, 'shared Acc(i)')):
        into['twice.pushed_in_a_loop'] = program(END, *start, 'if true {\n    var xs: [End] = []\n    for i in range(2) { xs.push(End(%s, c)) }\n}' % arg, 'println("{await t} {await u}")')


def apart():
    def A(name, decls, *body, into=ACCEPT, one_thread=False):
        t = () if one_thread else ('val t = spawn("t") { return work(c) }',)
        send, use = body[:-1], body[-1:]
        into['apart.' + name] = program(decls, f'val c = {CH}(4)', *send, *t, *use, 'val r = c.recv()\nprintln("{r.v}")' if one_thread else 'println("{await t}")')
    o, cur = 'val o = shared Acc(0)', CUR + f'func put(ch: {CH}) {{ ch.send(cur) }}\n'
    A('drop', END, o, 'if true { val k = End(shared Acc(1), c) }', 'use(o)')
    A('drop_boxed', END, 'val n = shared Nd(shared Acc(0))', 'if true { val k = End(shared Acc(1), c) }', 'use(n.a)')
    A('drop_listed', END, 'val xs = [shared Acc(0), shared Acc(4)]', 'if true { val k = End(shared Acc(1), c) }', 'for x in xs { use(x) }')
    A('drop_in_a_callee', END + f'func eat(ch: {CH}) {{\n    val a = shared Acc(1)\n    use(a)\n    val k = End(a, ch)\n}}\n', o, 'eat(c)', 'use(o)')
    A('method', HUB, o, 'var g = Hub(shared Acc(1), c)', 'g.go()', 'use(o)')
    A('global_object', cur, o, 'put(c)', 'use(o)')
    A('given_uses_first', PUT + RUN.replace('{ f(ch, a) }', '{\n    use(a)\n    f(ch, a)\n}'), 'run(put, c, shared Acc(3))', '')
    A('given_beside', PUT + RUN.replace('a: shared Acc) { f(ch, a) }', 'a: shared Acc, b: shared Acc) {\n    f(ch, a)\n    b.v += 1\n}'), o, 'run(put, c, shared Acc(3), o)', 'use(o)')
    A('one_thread', PUT, o, 'put(c, o)', 'use(o)', one_thread=True)
    A('one_thread_channel_given_back', SAME + f'func put(ch: {CH}, a: shared Acc) {{ same(ch).send(a) }}\n', o, 'put(c, o)', 'use(o)', one_thread=True)
    # New objects in a container, and a new one of every turn.
    A('drop_map', END, o, 'if true {\n    var m = Map[String, End]()\n    m.put("a", End(shared Acc(1), c))\n    m.put("b", End(shared Acc(2), c))\n}', 'use(o)')
    A('drop_pushed_and_cleared', END, o, 'var xs: [End] = []\nfor i in range(3) {\n    xs.push(End(shared Acc(i), c))\n    xs.clear()\n}', 'use(o)')
    A('drop_var_of_a_turn', END, o, 'for i in range(3) {\n    var r = shared Acc(i)\n    use(r)\n    val k = End(r, c)\n}', 'use(o)')
    # Before the receiver starts: as after `c.send(cur)` in place.
    OVER['apart.global_object_before_the_receiver'] = program(cur, f'val c = {CH}(4)', 'put(c)', 'use(cur)', 'val t = spawn("t") { return work(c) }', 'println("{await t}")')
    # `b` is kept and not sent; the summary says of a block only that it sends of what it has.
    kept = END.replace('var a: shared Acc', 'var a: shared Acc\n    val b: shared Acc').replace('init(a: shared Acc', 'init(a: shared Acc, b: shared Acc').replace('self.a = a', 'self.a = a\n        self.b = b')
    A('drop_beside_what_it_keeps', kept, o, 'if true { val k = End(shared Acc(1), o, c) }', 'use(o)', into=OVER)
    chain = END.replace('object End {', 'object End {\n    var next: shared End?').replace(f'q: {CH}) {{', f'q: {CH}, next: shared End?) {{\n        self.next = next')
    A('drop_chain', chain, o, 'use(o)', 'if true { val k = shared End(o, c, shared End(shared Acc(1), c, null)) }', '', into=OVER)
    A('drop_boxed_of_a_turn', END, 'for i in range(3) {\n    val n = shared Nd(shared Acc(i))\n    use(n.a)\n    val k = End(n.a, c)\n}', '', into=OVER)
    # The channel is in a value that has the object too: it is not followed.
    A('one_thread_drop', END, o, 'if true { val k = End(o, c) }', 'use(o)', into=OVER, one_thread=True)
    A('one_thread_method', HUB, o, 'var g = Hub(o, c)', 'g.go()', 'use(o)', into=OVER, one_thread=True)
    A('global_object_boxed', cur, 'val n = shared Nd(shared Acc(0))', 'put(c)', 'use(n.a)')
    A('global_object_listed', cur, 'val xs = [shared Acc(0)]', 'put(c)', 'for x in xs { use(x) }')


def cells():
    for group in (REJECT, ACCEPT, OVER, GAP):
        group.clear()
    for part in (ways, tasks, turns, twice, apart):
        part()
    runner.GAPS.clear()
    runner.GAPS.update(GAP)
    return [(want, name, text) for want, group in (('reject', REJECT), ('accept', ACCEPT), ('over', OVER)) for name, text in group.items()] + \
        [('gap', name, text) for name, (_, text) in GAP.items()]


if __name__ == '__main__':
    runner.cells = cells
    sys.exit(runner.main())
