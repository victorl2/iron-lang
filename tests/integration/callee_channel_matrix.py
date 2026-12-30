#!/usr/bin/env python3
"""An object that is in a lock, or was sent, where the channel is used by
callees (#3962, #3969).

`lock_own_name_matrix.py` follows an object through a channel whose `send` and
`recv` are written in the function. Here a call makes them:

  hops     every cell of `through_a_channel` there, with the send, the receive
           or both made by a function, by one that calls another, by a generic
           one, or by a method of an object that has the channel. The answer is
           the one of the cell;
  passes   what else a callee does with the channel or with what it received;
  sent     what a function sends on a channel that another thread has may not be
           used afterwards, as after a `send` in place;
  out      the ways a callee has to send it: on the channel of a global, given
           both in one value, by another name of the function, with what it
           returns; only a part of what it is given; and a producer that puts a
           new object in the place of the one it sent;
  local    what a callee takes out of a channel of the function is the object
           the function sent, which a task or another channel has too;
  filled   a lock is sent on a channel first and an object is put in it later.

  reject, accept, over: as in lock_own_name_matrix.py. Each `over` cell says why.
The options and the runner are those of inner_lock_matrix.py.
"""
import re
import sys

import inner_lock_matrix as runner
import lock_own_name_matrix as own

REJECT, ACCEPT, OVER = {}, {}, {}
P, F, C, S = own.P, own.F, own.C, own.S

# How the callee is written: its declarations, and a send, a receive and a new
# channel (`%s`: the channel, the value).
FORMS = {
    'call': ('''func snd(ch: shared Channel[shared Cell], c: shared Cell) { ch.send(c) }
func rcv(ch: shared Channel[shared Cell]) -> shared Cell {
    val d: shared Cell = ch.recv()
    return d
}
''', 'snd(%s, %s)', 'rcv(%s)'),
    'deep': ('''func snd0(c: shared Cell, ch: shared Channel[shared Cell]) { ch.send(c) }
func rcv0(ch: shared Channel[shared Cell]) -> shared Cell { return ch.recv() }
func snd(ch: shared Channel[shared Cell], c: shared Cell) { snd0(c, ch) }
func rcv(ch: shared Channel[shared Cell]) -> shared Cell { return rcv0(ch) }
''', 'snd(%s, %s)', 'rcv(%s)'),
    'generic': ('''func snd[T](ch: shared Channel[T], c: T) { ch.send(c) }
func rcv[T](ch: shared Channel[T]) -> T { return ch.recv() }
''', 'snd(%s, %s)', 'rcv(%s)'),
    'method': ('''object Pipe {
    val q: shared Channel[shared Cell]
    readonly func put(c: shared Cell) { self.q.send(c) }
    readonly func take() -> shared Cell { return self.q.recv() }
}
''', '%s.put(%s)', '%s.take()'),
}
# Their channel is not only of Cells, or is used in some other way.
OTHER = ('channel_next', 'channel_or_stop', 'channel_of_lists', 'channel_of_nodes')
# With a channel that a call is given, a `send` in place is the send rule's.
IN_PLACE = re.compile(r'\b(ch|c2)\.send\(((?:[^()]|\([^()]*\))*)\)')


def rewrite(text, form, sends, takes):
    decls, send, take = FORMS[form]
    head, body = text[:len(own.HEAD)], text[len(own.HEAD):]
    # (An object given to a function that sends it on a plain `Channel` is
    # refused whatever comes after it: borrow_tasks.c.)
    body = re.sub(r'(?<!shared )Channel\[', 'shared Channel[', body)
    if form == 'method':
        body = body.replace('shared Channel[shared Cell](4)', 'shared Pipe(shared Channel[shared Cell](4))')
        body = body.replace('ch: shared Channel[shared Cell]', 'ch: shared Pipe')
    if sends:
        body = IN_PLACE.sub(lambda m: send % (m[1], m[2]), body)
    if takes:
        body = re.sub(r'\b(ch|c2)\.recv\(\)', lambda m: take % m[1], body)
    return head + decls + body


def hops():
    before = [set(own.REJECT), set(own.ACCEPT)]
    own.through_a_channel()
    for kind, group, had in ((REJECT, own.REJECT, before[0]), (ACCEPT, own.ACCEPT, before[1])):
        for name in [n for n in group if n not in had]:
            text, want = group.pop(name), kind
            if name in OTHER:
                continue
            # A call that is given the object counts as a use of it, whatever
            # it does: here it is in the lock by then, or a task of the
            # function takes the lock.
            if name in ('channel_stored_again', 'other_channel', 'worker', 'worker_task'):
                want = OVER
            for form in FORMS:
                want[f'{name}.{form}.both'] = rewrite(text, form, True, True)
            want[f'{name}.call.send'] = rewrite(text, 'call', True, False)
            # (A `send` in place on a channel that a call has too.)
            if group is own.REJECT:
                want[f'{name}.call.recv'] = rewrite(text, 'call', False, True)


CH = 'val ch = shared Channel[shared Cell](4)\n'
SND, RCV = 'snd(ch, c)\n', 'val d = rcv(ch)\n'
PRE = FORMS['call'][0]


def passes():
    G = lambda body, more='', **kw: F(body, pre=PRE + more, **kw)
    # The issue's program: used under the lock it was in before.
    lk = 'val l = shared Bx(Mutex(shared Cell(0)))\n'
    P(REJECT, 'other_lock', G(lk + CH + C + 'l.m.lock().set(c)\n' + SND + RCV + 'b.m.lock().set(d)\nsee(l)'))
    P(ACCEPT, 'other_lock_unused', G(lk + CH + C + 'l.m.lock().set(c)\nsee(l)\n' + SND + RCV + 'b.m.lock().set(d)'))
    P(ACCEPT, 'other_lock_has_another', G(lk + CH + C + 'see(l)\n' + SND + RCV + 'b.m.lock().set(d)\nsee(l)'))
    P(ACCEPT, 'one_thread', G(CH + C + SND + RCV + 'bump(d)\nbump(c)\n' + S))
    # What the callee does with what it took out.
    work = 'func work(ch: shared Channel[shared Cell]) {\n    val d: shared Cell = ch.recv()\n    bump(d)\n}\n'
    P(REJECT, 'callee_uses', G(CH + C + SND + S + 'work(ch)', work))
    P(REJECT, 'callee_uses_stored_first', G(CH + C + S + SND + 'work(ch)', work))
    P(ACCEPT, 'callee_uses_before', G(CH + C + SND + 'work(ch)\n' + S, work))
    P(ACCEPT, 'callee_uses_another', G(CH + C + 'snd(ch, shared Cell(1))\n' + S + 'work(ch)', work))
    look = work.replace('bump(d)', 'println("{rd(d)}")').replace('work', 'look')
    P(REJECT, 'callee_reads', G(CH + C + SND + S + 'look(ch)', look))
    drain = 'func drain(ch: shared Channel[shared Cell], b: shared Bx) {\n    val d: shared Cell = ch.recv()\n    b.m.lock().set(d)\n}\n'
    P(REJECT, 'callee_stores', G(CH + C + SND + 'drain(ch, b)\nbump(c)', drain))
    P(ACCEPT, 'callee_stores_unused', G(CH + C + 'bump(c)\n' + SND + 'drain(ch, b)', drain))
    both = 'func swap(ch: shared Channel[shared Cell], c: shared Cell) -> shared Cell {\n    ch.send(c)\n    return ch.recv()\n}\n'
    P(REJECT, 'callee_swaps', G(CH + C + 'val d = swap(ch, c)\nb.m.lock().set(d)\nbump(c)', both))
    P(REJECT, 'callee_swaps_stored', G(CH + C + S + 'val d = swap(ch, c)\nbump(d)', both))
    P(ACCEPT, 'callee_swaps_unused', G(CH + C + 'val d = swap(ch, c)\nb.m.lock().set(d)', both))
    boxed = 'func boxed(ch: shared Channel[shared Cell]) -> shared Bx { return shared Bx(Mutex(ch.recv())) }\n'
    far = 'func far(b: shared Channel[shared Bx]) {\n    val q: shared Bx = b.recv()\n    see(q)\n}\n'
    bxs = dict(mk='val b = shared Channel[shared Bx](32)', see='far(b)')
    P(REJECT, 'callee_gives_a_lock', G(CH + C + SND + 'val l = boxed(ch)\nb.send(l)\nbump(c)', boxed + far, sig='b: shared Channel[shared Bx]'), **bxs)
    fwd = 'func fwd(a: shared Channel[shared Cell], z: shared Channel[shared Cell]) { z.send(a.recv()) }\n'
    P(REJECT, 'callee_forwards', G(CH + 'val c2 = shared Channel[shared Cell](4)\n' + C + SND + 'fwd(ch, c2)\nval d = rcv(c2)\nb.m.lock().set(d)\nbump(c)', fwd))
    keeps = 'object Kp {\n    var c: shared Cell\n    init(c: shared Cell) { self.c = c }\n}\nfunc drop_in(ch: shared Channel[shared Cell], k: shared Kp) { k.c = ch.recv() }\n'
    P(REJECT, 'callee_fills', G(CH + C + SND + 'val k = shared Kp(shared Cell(0))\ndrop_in(ch, k)\nb.m.lock().set(k.c)\nbump(c)', keeps))
    # Lists, and objects that have it.
    ls = 'func put_all(ch: shared Channel[[shared Cell]], xs: [shared Cell]) { ch.send(xs.copy()) }\nfunc one(ch: shared Channel[[shared Cell]]) -> [shared Cell] { return ch.recv() }\n'
    P(REJECT, 'lists', G('val ch = shared Channel[[shared Cell]](4)\n' + C + S + 'put_all(ch, [c])\nval d = one(ch)\nbump(d[0])', ls))
    nd = 'func put_nd(ch: shared Channel[Nd], n: Nd) { ch.send(n) }\nfunc one(ch: shared Channel[Nd]) -> Nd { return ch.recv() }\n'
    P(REJECT, 'nodes', G('val ch = shared Channel[Nd](4)\n' + C + S + 'put_nd(ch, Nd(c))\nval d = one(ch)\nbump(d.c)', nd))
    mk = 'func put_nd(ch: shared Channel[Nd], c: shared Cell) { ch.send(Nd(c)) }\nfunc one(ch: shared Channel[Nd]) -> shared Cell {\n    val n: Nd = ch.recv()\n    return n.c\n}\n'
    P(REJECT, 'node_of_the_callee', G('val ch = shared Channel[Nd](4)\n' + C + S + 'put_nd(ch, c)\nbump(one(ch))', mk))
    opt = 'func maybe(ch: shared Channel[shared Cell]) -> shared Cell? { return ch.recv_or_stop() }\n'
    P(REJECT, 'optional', G(CH + C + S + SND + 'val d = maybe(ch)\nif d != null { bump(d) }', opt))
    # The channel gets a second name, or another thread.
    P(REJECT, 'second_name', G(CH + 'val e = ch\n' + C + SND + 'val d = rcv(e)\nb.m.lock().set(d)\nbump(c)'))
    P(REJECT, 'taken_by_a_task', G(CH + 'val u = spawn("u") {\n    b.m.lock().set(rcv(ch))\n    return 1\n}\n' + C + SND + 'bump(c)\nprintln("{await u}")'))
    P(ACCEPT, 'taken_by_a_task_unused', G(CH + 'val u = spawn("u") {\n    b.m.lock().set(rcv(ch))\n    return 1\n}\n' + C + 'bump(c)\n' + SND + 'println("{await u}")'))
    iface = '''interface Port { readonly func give(c: shared Cell) }
object Po impl Port {
    val q: shared Channel[shared Cell]
    readonly func give(c: shared Cell) { self.q.send(c) }
}
func via(p: Port, c: shared Cell) { p.give(c) }
'''
    P(REJECT, 'interface', G(CH + 'val p: Port = Po(ch)\n' + C + 'via(p, c)\n' + RCV + 'b.m.lock().set(d)\nbump(c)', iface))


def sent():
    """`o` is sent by a function; a task takes it out and uses it."""
    work = PRE + '''func work(ch: shared Channel[shared Cell]) {
    val a = rcv(ch)
    bump(a)
}
object Hub {
    val q: shared Channel[shared Cell]
    readonly func give(c: shared Cell) { self.q.send(c) }
}
func snd_all(ch: shared Channel[shared Cell], xs: [shared Cell]) { ch.send(xs[0]) }
func snd_new(ch: shared Channel[shared Cell], c: shared Cell) { ch.send(shared Cell(c.v)) }
'''

    go = '''func go(o: shared Cell, ch: shared Channel[shared Cell]) {
    snd(ch, o)
    bump(o)
}
'''
    go_before = '''func go_before(o: shared Cell, ch: shared Channel[shared Cell]) {
    bump(o)
    snd(ch, o)
}
'''

    def M(into, name, *lines, pre=''):
        into['sent.' + name] = own.HEAD + work + pre + 'func main() {\n    val ch = shared Channel[shared Cell](64)\n' + \
            ''.join('    ' + s + '\n' for line in lines for s in line.split('\n')) + '}\n'
    t = 'val t = spawn("t") {\n    for i in range(20) { work(ch) }\n    return 1\n}'
    end = 'println("{await t}")'
    more = 'for i in range(19) { snd(ch, shared Cell(i)) }'
    o = 'val o = shared Cell(0)'
    M(REJECT, 'used', o, 'snd(ch, o)', more, t, 'bump(o)', end)
    M(REJECT, 'read', o, 'snd(ch, o)', more, t, 'println("{rd(o)}")', end)
    M(REJECT, 'other_name', o, 'val p = o', 'snd(ch, o)', more, t, 'bump(p)', end)
    M(REJECT, 'method', o, 'val h = Hub(ch)', 'h.give(o)', more, t, 'bump(o)', end)
    M(REJECT, 'from_a_list', 'val xs = [shared Cell(0)]', 'snd(ch, xs[0])', more, t, 'bump(xs[0])', end)
    M(REJECT, 'list', 'val xs = [shared Cell(0)]', 'snd_all(ch, xs)', more, t, 'bump(xs[0])', end)
    M(REJECT, 'parameter', t, 'for i in range(20) { go(shared Cell(0), ch) }', end, pre=go)
    M(REJECT, 'turns', o, t, 'for i in range(20) {\n    bump(o)\n    snd(ch, o)\n}', end)
    M(ACCEPT, 'before', o, 'bump(o)', 'snd(ch, o)', more, t, end)
    M(ACCEPT, 'parameter_before', t, 'for i in range(20) { go_before(shared Cell(0), ch) }', end, pre=go_before)
    M(ACCEPT, 'turns_of_their_own', t, 'for i in range(20) {\n    val o = shared Cell(i)\n    bump(o)\n    snd(ch, o)\n}', end)
    M(ACCEPT, 'made_there', 'val o = shared Cell(0)', t, 'for i in range(20) { snd(ch, shared Cell(i)) }', 'bump(o)', end)
    M(ACCEPT, 'sent_a_new_one', o, 'snd_new(ch, o)', more, t, 'bump(o)', end)


OUT = PRE + '''val GC = shared Channel[shared Cell](64)
object Nod {
    var c: shared Cell
    var n: Int
    init(c: shared Cell, n: Int) {
        self.c = c
        self.n = n
    }
}
object Job {
    val q: shared Channel[shared Cell]
    val c: shared Cell
    val n: Int
    readonly func go() { self.q.send(self.c) }
    readonly func again() { self.go() }
}
func work(ch: shared Channel[shared Cell]) { bump(ch.recv()) }
func work_g() { bump(GC.recv()) }
func snd_g(c: shared Cell) { GC.send(c) }
func snd_g2(c: shared Cell) { snd_g(c) }
func part_g(p: shared Nod) { GC.send(p.c) }
func part(ch: shared Channel[shared Cell], p: shared Nod) { ch.send(p.c) }
func back(ch: shared Channel[shared Cell], c: shared Cell) -> shared Cell {
    ch.send(c)
    return c
}
func count(ch: shared Channel[shared Cell], c: shared Cell) -> Int {
    ch.send(c)
    return 3
}
'''
PRODUCER = '''object Prod {
    val q: shared Channel[shared Cell]
    var c: shared Cell
    var i: Int
    init(q: shared Channel[shared Cell]) {
        self.q = q
        self.c = shared Cell(0)
        self.i = 0
    }
    func add() { bump(self.c) }
    func set(c: shared Cell) { self.c = c }
BODY}
'''


def out():
    def M(into, name, body, pre='', takes='work(ch)', times=1):
        into['out.' + name] = own.HEAD + OUT + pre + 'func main() {\n    val ch = shared Channel[shared Cell](64)\n    val t = spawn("t") {\n' + \
            f'        for i in range({times}) {{ {takes} }}\n        return 1\n    }}\n' + \
            ''.join('    ' + s + '\n' for s in body.split('\n')) + '    println("{await t}")\n}\n'
    o, nd = 'val o = shared Cell(0)\n', 'val o = shared Cell(0)\nval p = shared Nod(o, 1)\n'
    for name, body in (('global', o + 'snd_g(o)'), ('global_deep', o + 'snd_g2(o)'), ('global_part', nd + 'part_g(p)')):
        M(REJECT, name, body + '\nbump(o)', takes='work_g()')
        M(ACCEPT, name + '_before', body.replace('snd_g', 'bump(o)\nsnd_g').replace('part_g', 'bump(o)\npart_g'), takes='work_g()')
    M(ACCEPT, 'global_part_other_field', nd + 'part_g(p)\np.n += 1\nprintln("{p.n}")', takes='work_g()')
    M(REJECT, 'part', nd + 'part(ch, p)\nbump(p.c)')
    M(REJECT, 'part_other_name', nd + 'part(ch, p)\nbump(o)')
    M(ACCEPT, 'part_other_field', nd + 'part(ch, p)\np.n += 1\nprintln("{p.n}")')
    M(ACCEPT, 'part_of_a_list', 'val xs = [shared Cell(0)]\nfirst(ch, xs)\nprintln("{xs.len()}")',
      'func first(ch: shared Channel[shared Cell], xs: [shared Cell]) { ch.send(xs[0]) }\n')
    M(REJECT, 'job', o + 'val j = Job(ch, o, 1)\nj.go()\nbump(o)')
    M(REJECT, 'job_deep', o + 'val j = Job(ch, o, 1)\nj.again()\nbump(j.c)')
    M(ACCEPT, 'job_other_field', o + 'val j = Job(ch, o, 1)\nj.go()\nprintln("{j.n}")')
    M(ACCEPT, 'job_another', o + 'val e = shared Cell(4)\nval j = Job(ch, o, 1)\nj.go()\nbump(e)')
    M(REJECT, 'returned', 'val p = back(ch, shared Cell(1))\nbump(p)')
    M(REJECT, 'returned_named', o + 'val p = back(ch, o)\nbump(o)')
    M(ACCEPT, 'returned_number', o + 'val n = count(ch, shared Cell(1))\nbump(o)\nprintln("{n}")')
    M(REJECT, 'function_in_a_val', o + 'val f = snd\nf(ch, o)\nbump(o)')
    M(ACCEPT, 'function_in_a_val_unused', o + 'val f = snd\nbump(o)\nf(ch, o)')
    # What it sends on every turn, it used on the turn before, or not.
    turns, pr = 'for i in range(3) {\n    %s\n}', 'val p = shared Prod(ch)\n'
    flush = '    func flush() {\n        self.q.send(self.c)\n        self.c = shared Cell(1)\n    }\n'
    pump = '    func pump() {\n        self.i += 1\n        self.c = shared Cell(self.i)\n        bump(self.c)\n        self.q.send(self.c)\n    }\n'
    step = '    func step() {\n        bump(self.c)\n        self.q.send(self.c)\n    }\n'
    late = '    func late() {\n        self.c = shared Cell(5)\n        self.q.send(self.c)\n        self.i += 1\n        self.add()\n    }\n'
    kept = '    func flush() {\n        val k = self.c\n        self.q.send(self.c)\n        self.c = k\n    }\n'
    maybe = '    func pump() {\n        if self.i > 1 { self.c = shared Cell(self.i) }\n        bump(self.c)\n        self.q.send(self.c)\n    }\n'
    def B(into, name, methods, body, times=3):
        M(into, 'producer.' + name, pr + body, PRODUCER.replace('BODY', methods), times=times)
    B(ACCEPT, 'flush', flush, turns % 'p.add()\n    p.flush()')
    B(ACCEPT, 'flush_then_use', flush, 'for i in range(3) { p.flush() }\np.add()\nbump(p.c)')
    B(ACCEPT, 'pump', pump, turns % 'p.pump()')
    B(REJECT, 'pump_then_use', pump, turns % 'p.pump()' + '\np.add()')
    B(REJECT, 'step', step, turns % 'p.step()')
    B(REJECT, 'late', late, turns % 'p.late()')
    B(REJECT, 'puts_the_same', kept, turns % 'p.flush()\n    p.add()')
    B(REJECT, 'puts_a_new_one_at_times', maybe, turns % 'p.pump()')
    B(REJECT, 'another_name', flush, 'val k = p.c\nfor i in range(3) { p.flush() }\nbump(k)')
    again = flush.replace('        self.c = shared Cell(1)\n', '        self.c = shared Cell(1)\n        self.c = k\n').replace('        self.q', '        val k = self.c\n        self.q')
    B(REJECT, 'puts_it_back', again, 'p.flush()\nbump(p.c)', 1)
    B(REJECT, 'put_back_by_the_caller', flush, 'val k = p.c\np.flush()\np.c = k\nbump(p.c)', 1)
    keep = 'object Keep {\n    val p: shared Prod\n    val c: shared Cell\n}\n'
    M(REJECT, 'producer.beside_another_field', pr + 'val h = Keep(p, p.c)\nh.p.flush()\nbump(h.c)', PRODUCER.replace('BODY', flush) + keep)
    M(REJECT, 'producer.two_in_a_list', o + 'val ps = [shared Prod(ch), shared Prod(ch)]\nps[0].set(o)\nps[1].set(o)\nps[0].flush()\nbump(ps[1].c)', PRODUCER.replace('BODY', flush))
    old = '    func pump(o: shared Cell) {\n        self.c = shared Cell(0)\n        bump(o)\n        self.q.send(self.c)\n    }\n'
    B(REJECT, 'given_the_old_one', old, turns % 'val k = p.c\n    p.pump(k)')
    node = '    func pump(o: shared Nod) {\n        self.c = shared Cell(0)\n        bump(o.c)\n        o.c = self.c\n        self.q.send(self.c)\n    }\n'
    B(REJECT, 'keeps_it_in_another', node, 'val n = shared Nod(shared Cell(0), 1)\n' + turns % 'p.pump(n)')
    # The body of the interface is not the one that runs.
    way = 'interface Way {\n    func go(ch: shared Channel[shared Cell], n: shared Nod) { ch.send(n.c) }\n}\nobject Uses impl Way {\n    val k: Int\n' \
          '    func go(ch: shared Channel[shared Cell], n: shared Nod) {\n        bump(n.c)\n        ch.send(n.c)\n    }\n}\n'
    M(REJECT, 'default_body', 'val n = shared Nod(shared Cell(0), 1)\nvar f: Way = Uses(1)\n' + turns % 'f.go(ch, n)', way, times=3)
    B(REJECT, 'given_by_the_caller', flush, o + 'p.set(o)\nfor i in range(3) { p.flush() }\nbump(o)')


def local():
    pipe = 'object Pp {\n    val q: shared Channel[shared Cell]\n    readonly func put(c: shared Cell) { self.q.send(c) }\n    readonly func work() { bump(self.q.recv()) }\n}\n'
    look = 'func look(ch: shared Channel[shared Cell]) { println("{rd(ch.recv())}") }\n'

    def M(into, name, *lines, pre='', task='bump(c)'):
        into['local.' + name] = own.HEAD + OUT + pipe + look + pre + 'func main() {\n' + ''.join(
            '    ' + s + '\n' for l in lines for s in l.replace('TASK', 'val t = spawn("t") {\n    ' + task + '\n    return 1\n}').rstrip('\n').split('\n')) + \
            '    println("{await t}")\n}\n'
    far = 'val far = shared Channel[shared Cell](4)'
    M(REJECT, 'task', CH, C, SND, 'TASK', 'work(ch)')
    M(REJECT, 'task_reads', CH, C, SND, 'TASK', 'work(ch)', task='println("{rd(c)}")')
    M(REJECT, 'callee_reads', CH, C, SND, 'TASK', 'look(ch)')
    M(REJECT, 'method', 'val p = Pp(shared Channel[shared Cell](4))', C, 'p.put(c)', 'TASK', 'p.work()')
    M(REJECT, 'sent_on', CH, far, 'TASK', C, SND, 'snd(far, c)', 'work(ch)', task='work(far)')
    M(REJECT, 'sent_on_in_place', CH, far, 'TASK', C, SND, 'far.send(c)', 'work(ch)', task='work(far)')
    fill = 'func feed_in(ch: shared Channel[shared Cell], n: shared Nod) {\n    val c = shared Cell(0)\n    n.c = c\n    ch.send(c)\n}\n'
    new = 'func feed_in(ch: shared Channel[shared Cell], n: shared Nod) {\n    n.n += 1\n    ch.send(shared Cell(n.n))\n}\n'
    for name, into, how in (('made_and_kept_by_a_callee', REJECT, fill), ('made_by_a_callee', ACCEPT, new)):
        M(into, name, CH, 'val n = shared Nod(shared Cell(1), 1)', 'feed_in(ch, n)', 'TASK', 'work(ch)', pre=how, task='bump(n.c)')
    M(ACCEPT, 'both_read', CH, C, SND, 'TASK', 'look(ch)', task='println("{rd(c)}")')
    M(ACCEPT, 'before', CH, C, SND, 'work(ch)', 'TASK')
    M(ACCEPT, 'new_ones', CH, C, 'snd(ch, shared Cell(1))', 'TASK', 'work(ch)')
    M(ACCEPT, 'a_name_each', CH, C, 'val e = shared Cell(1)\nsnd(ch, e)', 'TASK', 'work(ch)')
    M(ACCEPT, 'sent_on_before', CH, far, 'TASK', C, SND, 'work(ch)', 'snd(far, c)', task='work(far)')


def filled():
    """The lock `l` goes to the other thread, and `c` into the lock after it."""
    mk = dict(mk='val b = shared Channel[shared Bx](32)')
    sig = 'b: shared Channel[shared Bx]'
    use = 'func usep(p: shared Channel[shared Bx]) {\n    val q: shared Bx = p.recv()\n    see(q)\n}\n'
    give = 'func give(p: shared Channel[shared Bx], l: shared Bx) { p.send(l) }\n'
    lk = 'val l = shared Bx(Mutex(shared Cell(0)))\n'
    st, by = 'l.m.lock().set(c)\n', own.ST.replace('b', 'l')
    deep = 'func next(p: shared Channel[shared Bx]) -> shared Bx { return p.recv() }\nfunc usep2(p: shared Channel[shared Bx]) { see(next(p)) }\n'
    field = 'object Hb { val q: shared Channel[shared Bx] }\nfunc useh(h: shared Hb) { see(h.q.recv()) }\n'

    def L(into, name, body, pre='', **kw):
        P(into, 'filled.' + name, F(body, sig=kw.pop('sig', sig), pre=use + pre), **dict(dict(mk, see='usep(b)'), **kw))
    L(REJECT, 'after', lk + C + 'b.send(l)\n' + st + 'bump(c)')
    L(REJECT, 'before', lk + C + st + 'b.send(l)\nbump(c)')
    L(REJECT, 'read', lk + C + 'b.send(l)\n' + st + 'println("{rd(c)}")')
    L(REJECT, 'store_callee', lk + C + 'b.send(l)\nstole(l, c)\nbump(c)', own.ST.replace('store', 'stole'))
    L(REJECT, 'send_callee', lk + C + 'give(b, l)\n' + st + 'bump(c)', give)
    L(REJECT, 'taken_deep', lk + C + 'b.send(l)\n' + st + 'bump(c)', deep, see='usep2(b)')
    L(REJECT, 'taken_from_a_field', lk + C + 'b.q.send(l)\n' + st + 'bump(c)', field, sig='b: shared Hb',
      mk='val b = shared Hb(shared Channel[shared Bx](32))', see='useh(b)')
    by_ = 'object By {\n    val b: shared Bx\n    readonly func put(c: shared Cell) { self.b.m.lock().set(c) }\n    readonly func give(p: shared Channel[shared Bx]) { p.send(self.b) }\n}\n'
    ly = 'val l = shared By(shared Bx(Mutex(shared Cell(0))))\n'
    L(REJECT, 'a_field_of_it', ly + C + 'b.send(l.b)\nl.put(c)\nbump(c)', by_)
    L(REJECT, 'a_field_of_it_in_place', ly + C + 'b.send(l.b)\nl.b.m.lock().set(c)\nbump(c)', by_)
    L(REJECT, 'given_by_a_method', ly + C + 'l.give(b)\nl.put(c)\nbump(c)', by_)
    L(ACCEPT, 'a_field_used_first', ly + C + 'bump(c)\nb.send(l.b)\nl.put(c)', by_)
    make = 'func make(p: shared Channel[shared Bx]) -> shared Bx {\n    val l = shared Bx(Mutex(shared Cell(0)))\n    p.send(l)\n    return l\n}\n'
    L(REJECT, 'made_and_sent', C + 'val l = make(b)\n' + st + 'bump(c)', make)
    L(REJECT, 'made_and_sent_store_callee', C + 'val l = make(b)\nstole(l, c)\nbump(c)', make + own.ST.replace('store', 'stole'))
    L(ACCEPT, 'made_and_sent_used_first', C + 'val l = make(b)\nbump(c)\n' + st.strip(), make)
    pipe = 'func sb(q: shared Channel[shared Bx], l: shared Bx) { q.send(l) }\nfunc rb(q: shared Channel[shared Bx]) -> shared Bx { return q.recv() }\n'
    through = 'val q = shared Channel[shared Bx](4)\n' + C + 'sb(q, b)\nval l = rb(q)\n'
    P(REJECT, 'filled.out_of_a_channel', F(through + st + 'bump(c)', pre=pipe))
    P(ACCEPT, 'filled.out_of_a_channel_used_first', F(through + 'bump(c)\n' + st.strip(), pre=pipe))
    L(ACCEPT, 'used_first', lk + C + 'bump(c)\nb.send(l)\n' + st.strip())
    L(ACCEPT, 'used_before_the_store', lk + C + 'b.send(l)\nbump(c)\n' + st.strip())
    L(ACCEPT, 'under_the_guard', lk + C + 'b.send(l)\nval g = l.m.lock()\ng.set(c)\nbump(c)')


def cells():
    own.REJECT.clear()
    own.ACCEPT.clear()
    for part in (hops, passes, sent, out, local, filled):
        part()
    return [(want, name, text) for want, group in (('reject', REJECT), ('accept', ACCEPT), ('over', OVER)) for name, text in group.items()]


if __name__ == '__main__':
    runner.cells = cells
    sys.exit(runner.main())
