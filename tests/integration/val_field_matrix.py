"""What a task may share through a `shared` handle (manual 6.9.8), by what the
object holds and by how both threads use it (#1839, #4169).

A `shared` handle to an object nothing can write is shared freely. Whether
something can is a question of the types in its fields: a list, a map or a set
in a `val` cannot be changed there (E0235), one behind a handle of its own can,
and an interface or a function value is what the program puts in it. Every cell
is a function that starts a task doing one thing in a loop while it does another
itself. `ok` cells must be accepted by every mode; `race` cells have a write on
one side at least, and must be E0379 with `on` and `strict`.

The second half is a function given the handle that returns a value of each
kind to one of two tasks of a `spawn`: it keeps the handle only when the value can hold one.

The accepted cells are then built as one program and run: each cell adds what
its two threads computed and compares it with what one thread computes.

    val_field_matrix.py IRONC [--jobs N] [--keep DIR]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

ROUNDS = 40

# `@` is the name of the cell, so that all of them fit in one program.
CELL = '''object Cell@ {
    var v: Int
    init(v: Int) {
        self.v = v
    }
    func bump() -> Int {
        self.v = self.v + 1
        return self.v
    }
    readonly func get() -> Int {
        return self.v
    }
}
'''
STEP = '''interface Step@ {
    func step() -> Int
}
'''
PEEK = '''interface Peek@ {
    readonly func peek() -> Int
}
'''
MUT = '''object Mut@ impl %s {
    var n: Int
    init(n: Int) {
        self.n = n
    }
    func step() -> Int {
        self.n = self.n + 1
        return self.n
    }
    readonly func peek() -> Int {
        return self.n
    }
}
'''
FIX = '''object Fix@ impl Step@ {
    val ns: [Int]
    func step() -> Int {
        return self.ns[0]
    }
}
'''


def holder(ty):
    return 'object M@ {\n    val f: %s\n}\n' % ty


def go(body):
    return 'func go@(m: shared M@) -> Int {\n%s    return 0\n}\n' % body


CELLS = []


def cell(name, want, decls, make, task, here=None, pre=''):
    CELLS.append((name, want, decls, make, task, here or task, pre))


def ok(*a, **k):
    cell(a[0], 'ok', *a[1:], **k)


def race(*a, **k):
    cell(a[0], 'race', *a[1:], **k)


# What a `val` field keeps in the object itself.
ok('Ints', holder('[Int]'), 'shared M@([1, 2])', 'm.f[0] + m.f.len()')
ok('Fixed', holder('[Int; 3]'), 'shared M@([1, 2, 3])', 'm.f[2]')
ok('Strings', holder('[String]'), 'shared M@(["a", "bb"])', 'm.f[1].len()')
ok('Grid', holder('[[Int]]') + go('''    for r in m.f {
        for x in r {
            return x + r.len()
        }
    }
'''), 'shared M@([[4], [2, 3]])', 'go@(m)')
ok('Objects', 'object Bar@ {\n    val xs: [Int]\n}\n' + holder('[Bar@]'),
   'shared M@([Bar@([1, 2])])', 'm.f[0].xs[1]')
ok('Handles', 'object Bar@ {\n    val xs: [Int]\n}\n' + holder('[shared Bar@]'),
   'shared M@([shared Bar@([1, 2])])', 'm.f[0].xs[1]')
ok('Table', holder('Map[String, Int]') + go('''    var n = m.f.keys().len()
    for (k, v) in m.f {
        n += v + k.len()
    }
    n += m.f.get("a")
    if m.f.has("b") {
        n += 1
    }
    if n > 0 {
        return n
    }
'''), 'shared M@(tab.take())', 'go@(m)',
   pre='    var tab = Map[String, Int]()\n    tab.put("a", 4)\n    tab.put("b", 5)\n')
ok('TableOfLists', holder('Map[String, [Int]]') + go('''    val g = m.f.get("a")
    if g.len() > 0 {
        return g.len() + g[0]
    }
'''), 'shared M@(tab.take())', 'go@(m)',
   pre='    var tab = Map[String, [Int]]()\n    tab.put("a", [4, 5])\n')
ok('Members', holder('Set[Int]') + go('''    if m.f.has(2) {
        return m.f.len()
    }
'''), 'shared M@(tab.take())', 'go@(m)',
   pre='    var tab = Set[Int]()\n    tab.add(2)\n')
ok('Payload', 'enum E@ {\n    A([Int]),\n    B,\n}\n' + holder('E@') + go('''    match m.f {
        E@.A(xs) -> return xs[1]
        E@.B -> return 0
    }
'''), 'shared M@(E@.A([1, 2]))', 'go@(m)')
ok('View', holder('[Int]') + 'func sum@(v: View[Int]) -> Int {\n    var n = 0\n    for x in v {\n'
   '        n += x\n    }\n    return n\n}\n', 'shared M@([1, 2])', 'sum@(m.f.view()) + sum@(m.f)')
ok('Callback', holder('[Int]'), 'shared M@([1, 2])',
   'm.f.map(func(x: Int) -> Int { return x * 2 }).sum() + m.f.sum()')
ok('Generic', 'object Bx@[T] {\n    val f: [T]\n}\n', 'shared Bx@[Int]([1, 2])', 'm.f[1]')

# What can still be written: behind a handle, or in an object with a `var`.
race('VarList', '''object M@ {
    var f: [Int]
    init(n: Int) {
        self.f = [n]
    }
}
''' + go('    m.f.push(1)\n'), 'shared M@(1)', 'go@(m)')
race('SharedList', holder('shared [Int]') + go('    m.f.push(1)\n'), 'shared M@(shared [1])', 'go@(m)')
race('SharedListRead', holder('shared [Int]'), 'shared M@(shared [1])', 'm.f.len()', 'push@(m)')
CELLS[-1] = CELLS[-1][:2] + (CELLS[-1][2] + 'func push@(m: shared M@) -> Int {\n    m.f.push(1)\n'
                             '    return 0\n}\n',) + CELLS[-1][3:]
race('SharedTable', holder('shared Map[String, Int]') + go('    m.f.put("a", 1)\n'),
     'shared M@(shared Map[String, Int]())', 'go@(m)')
race('SharedLists', holder('[shared [Int]]') + go('    m.f[0].push(1)\n'),
     'shared M@([shared [1]])', 'go@(m)')
race('Cells', CELL + holder('[shared Cell@]'), 'shared M@([shared Cell@(1)])', 'm.f[0].bump()')
race('OptCells', CELL + holder('[shared Cell@?]') + go('''    val c = m.f[0]
    if c != null {
        return c.bump()
    }
'''), 'shared M@([shared Cell@(1)])', 'go@(m)')
race('WeakCells', CELL + holder('[weak Cell@]') + go('''    val c = m.f[0].shared()
    if c != null {
        return c.bump()
    }
'''), 'shared M@([c.weak()])', 'go@(m)', pre='    val c = shared Cell@(1)\n')
race('PayloadCells', CELL + 'enum E@ {\n    A(shared Cell@),\n    B,\n}\n' + holder('[E@]') + go(
    '''    match m.f[0] {
        E@.A(c) -> return c.bump()
        E@.B -> return 0
    }
'''), 'shared M@([E@.A(shared Cell@(1))])', 'go@(m)')
race('TableOfCells', CELL + holder('Map[String, shared Cell@]') + go('''    val c = m.f.get("a")
    if c.get() > 0 {
        return c.bump()
    }
'''), 'shared M@(tab.take())', 'go@(m)',
     pre='    var tab = Map[String, shared Cell@]()\n    tab.put("a", shared Cell@(1))\n')
race('OwnCells', CELL + holder('[Cell@]'), 'shared M@([Cell@(1)])', 'm.f[0].bump()')
race('Functions', CELL + holder('[func() -> Int]'),
     'shared M@([func() -> Int { return c.bump() }])', 'm.f[0]()', 'c.bump()',
     pre='    val c = shared Cell@(1)\n')

# An interface value is one of the objects that implement it (#4169).
RUNS = STEP + PEEK + MUT % 'Step@, Peek@'
race('Iface', RUNS + holder('Step@'), 'shared M@(Mut@(1))', 'm.f.step()')
race('IfaceCallee', RUNS + holder('Step@') + 'func call@(m: shared M@) -> Int {\n'
     '    return m.f.step()\n}\n', 'shared M@(Mut@(1))', 'call@(m)')
race('IfaceNested', RUNS + holder('Step@') + 'object N@ {\n    val m: M@\n}\n',
     'shared N@(M@(Mut@(1)))', 'm.m.f.step()')
race('IfaceGeneric', RUNS + 'object Bx@[T] {\n    val f: T\n}\n', 'shared Bx@[Step@](Mut@(1))',
     'm.f.step()')
race('IfaceList', RUNS + holder('[Step@]'), 'shared M@([Mut@(1)])', 'm.f[0].step()')
race('IfaceSafe', 'threadsafe ' + RUNS + holder('Step@'), 'shared M@(Mut@(1))', 'm.f.step()')
race('IfacePatch', STEP + PEEK + MUT.replace(' impl %s', '') +
     'patch object Mut@ impl Step@ {\n}\n' + holder('Step@'), 'shared M@(Mut@(1))', 'm.f.step()')
race('IfaceOfGeneric', CELL + STEP + '''object Hold@[T] impl Step@ {
    val c: T
    func step() -> Int {
        return 1
    }
}
''' + holder('Step@') + 'func call@(m: shared M@) -> Int {\n    return m.f.step()\n}\n',
     'shared M@(Hold@[shared Cell@](c))', 'call@(m)', 'c.bump()', pre='    val c = shared Cell@(1)\n')
# (`peek` writes nothing, and the cell it reads has another name)
race('IfaceReads', CELL + PEEK + '''object R@ impl Peek@ {
    val c: shared Cell@
    readonly func peek() -> Int {
        return self.c.v
    }
}
''' + holder('Peek@') + 'func call@(m: shared M@) -> Int {\n    return m.f.peek()\n}\n',
     'shared M@(R@(c))', 'call@(m)', 'c.bump()', pre='    val c = shared Cell@(1)\n')
ok('IfaceFixed', STEP + FIX + holder('Step@'), 'shared M@(Fix@([3]))', 'm.f.step()')
ok('IfaceFixedList', STEP + FIX + holder('[Step@]'), 'shared M@([Fix@([3])])', 'm.f[0].step()')
ok('IfaceReadonly', RUNS + holder('Peek@'), 'shared M@(Mut@(2))', 'm.f.peek()')

# A `static func` has no `self` to write.
ok('IfaceStatic', PEEK.replace('{\n', '{\n    static func make() -> Self\n', 1) +
   MUT.replace('%s', 'Peek@').replace('    func step', '    static func make() -> Self {\n'
                                      '        return Mut@(1)\n    }\n    func step') + holder('Peek@'),
   'shared M@(Mut@(2))', 'm.f.peek()')
# Neither thread touches the field that hides the counter.
ok('IfaceBeside', RUNS + 'object M@ {\n    val f: Step@\n    val n: [Int]\n}\n',
   'shared M@(Mut@(1), [3])', 'm.n[0]')
BESIDE = RUNS + 'object M@ {\n    val f: Step@\n    val n: [Int]\n}\n'
ok('IfaceBesideCallee', BESIDE + 'func in@(m: shared M@) -> Int {\n    return m.n[0]\n}\n'
   'func out@(m: shared M@) -> Int {\n    return in@(m) + 1\n}\n', 'shared M@(Mut@(1), [3])', 'out@(m)')
# The function that starts the task is the callee: `two` reads the other field
# in both threads; when it runs the value instead, two callers of it race.
STARTS = ('func %s@(m: shared M@) -> Int {\n    val t = spawn("w") {\n        var n = 0\n'
          '        for i in range(2000) {\n            n += %s\n        }\n        return n\n    }\n'
          '    var k = 0\n    for i in range(2000) {\n        k += %s\n    }\n    return k + await t\n}\n')
ok('IfaceBesideStarts', BESIDE + STARTS % ('two', 'm.n[0]', 'm.n[0]'), 'shared M@(Mut@(1), [3])', 'two@(m)')
race('IfaceBesideStartsRuns', BESIDE + STARTS % ('two', 'm.n[0]', 'm.f.step()'), 'shared M@(Mut@(1), [3])',
     'two@(m)')
# The same through a method, where the receiver comes first: the parameter the
# task runs is the second one, then the first (its neighbour is only read).
TWICE = BESIDE + 'object T@ {\n    val z: Int\n' + ''.join(
    '    ' + l + '\n' for l in (STARTS % ('two', '%s.n[0]', '%s')).replace('two@(m: shared M@)', 'two@(a: shared M@, b: shared M@)')
    .splitlines()) + '}\n'
ok('IfaceBesideMethod', TWICE % ('a', 'b.n[0]'), 'shared M@(Mut@(1), [3])', 'T@(1).two@(m, m)')
race('IfaceBesideMethodSecond', TWICE % ('a', 'b.f.step()'), 'shared M@(Mut@(1), [3])', 'T@(1).two@(m, m)')
race('IfaceBesideMethodFirst', TWICE % ('b', 'a.f.step()'), 'shared M@(Mut@(1), [3])', 'T@(1).two@(m, m)')
# A task that calls a function that reads, left running by the callee.
LEFT = BESIDE + ('func in@(m: shared M@) -> Int {\n    return %s\n}\nfunc left@(m: shared M@) -> Task[Int] {\n'
                 '    val t = spawn("w") {\n        var n = 0\n        for i in range(2000) {\n'
                 '            n += in@(m)\n        }\n        return n\n    }\n    return t.take()\n}\n'
                 'func both@(m: shared M@) -> Int {\n    val t = left@(m)\n    var k = 0\n'
                 '    for i in range(2000) {\n        k += in@(m)\n    }\n    return k + await t\n}\n')
ok('IfaceBesideLeft', LEFT % 'm.n[0]', 'shared M@(Mut@(1), [3])', 'both@(m)')
race('IfaceBesideLeftRuns', LEFT % 'm.f.step()', 'shared M@(Mut@(1), [3])', 'both@(m)')
# Every turn of a parallel `for` holds the handle.
TURNS = BESIDE + ('func in@(m: shared M@) -> Int {\n    return %s\n}\nfunc turns@(m: shared M@) -> Int {\n'
                  '    for i in range(64) parallel {\n        val q = in@(m)\n    }\n    return in@(m)\n}\n')
ok('IfaceBesideTurns', TURNS % 'm.n[0]', 'shared M@(Mut@(1), [3])', 'turns@(m)')
# The default body reads, the one that runs does not.
race('IfaceBesideDefault', BESIDE + 'interface Go@ {\n    readonly func go(m: shared M@) -> Int {\n'
     '        return m.n[0]\n    }\n}\nobject A@ impl Go@ {\n    val z: Int\n'
     '    readonly func go(m: shared M@) -> Int {\n        return m.f.step()\n    }\n}\n'
     'object B@ impl Go@ {\n    val z: Int\n}\nfunc run@(g: Go@, m: shared M@) -> Int {\n    return g.go(m)\n}\n',
     'shared M@(Mut@(1), [3])', 'run@(A@(1), m)')
race('IfaceBesideCalleeRuns', BESIDE + 'func in@(m: shared M@) -> Int {\n    return m.f.step()\n}\n'
     'func out@(m: shared M@) -> Int {\n    return in@(m) + 1\n}\n', 'shared M@(Mut@(1), [3])', 'out@(m)')
race('IfaceBesideKept', BESIDE + 'func in@(m: shared M@) -> Int {\n    val a = m\n    return a.f.step()\n}\n',
     'shared M@(Mut@(1), [3])', 'in@(m)')
race('IfaceBesideCall', RUNS + 'object M@ {\n    val f: Step@\n    val n: [Int]\n}\n',
     'shared M@(Mut@(1), [3])', 'm.n[0] + m.f.step()')
race('IfaceBesideAlias', RUNS + 'object M@ {\n    val f: Step@\n    val n: [Int]\n}\n',
     'shared M@(Mut@(1), [3])', 'm.n[0] + a.f.step()', pre='')
CELLS[-1] = CELLS[-1][:3] + (CELLS[-1][3] + '\n    val a = m',) + CELLS[-1][4:]
# A closure cannot write the copy it has of a `val`.
ok('ClosureOfCopy', CELL + 'object M@ {\n    val f: func(Int) -> Int\n    val n: Int\n}\n'
   'func other@() -> Int {\n    val c = Cell@(3)\n    val g = func(x: Int) -> Int { return c.get() * x }\n'
   '    return g(2)\n}\n', 'shared M@(func(x: Int) -> Int { return x + 1 }, 4)', 'm.n + other@()', 'm.n + m.f(1)')

# The standard library keeps the state of these in C, behind a number (#4177).
race('Hash', holder('Hasher') + go('    m.f.update("x")\n'),
     'shared M@(Hasher.new(HashAlgorithm.Sha256))', 'go@(m)')
race('HashList', holder('[Hasher]') + go('    m.f[0].update("x")\n'), 'shared M@(l.take())', 'go@(m)',
     pre='    var l: [Hasher] = []\n    l.push(Hasher.new(HashAlgorithm.Sha256))\n')
race('Writer', holder('JsonWriter') + go('    m.f.string("x")\n'),
     'shared M@(JsonWriter.compact())', 'go@(m)')
race('WriterTable', holder('[JsonWriter]') + go('    m.f[0].string("x")\n'),
     'shared M@([JsonWriter.compact()])', 'go@(m)')

# A function given the handle, by what it returns.
KINDS = '''object In@ {
    val a: Int
    val b: String
}
enum Out@ {
    Done(Int),
    Named(String, Float),
    Nothing,
}
enum Gen@[T] {
    Some(T),
    Nil,
}
enum Tree@ {
    Leaf(Int),
    Node([Tree@]),
}
enum Deep@ {
    D(In@, [Int], Out@),
    N,
}
object Has@ {
    val e: Out@
}
'''


def look(name, want, ty, value, use, decls='', pre='', shares='shared [Int]', make='shared [7, 8]'):
    fns = '''func look@(data: %s) -> %s {
%s    return %s
}
func use@(data: %s) -> Int {
    val r = look@(data)
%s    return 0
}
''' % (shares, ty, pre, value, shares, use)
    CELLS.append((name, want, KINDS + decls + fns, make, 'use@(m)', None, ''))


def arms(*lines):
    return '    match r {\n' + ''.join('        %s\n' % a for a in lines) + '    }\n'


PUSH = '{\n            v.push(1)\n        }'
look('GivesInt', 'ok', 'Int', 'data[0]', '    return r\n')
look('GivesEnum', 'ok', 'Out@', 'Out@.Done(data[0])', arms('Out@.Done(v) -> return v', 'else -> return 0'))
look('GivesResult', 'ok', 'Result[Int, String]', 'Result.Ok(data[0])',
     arms('Result.Ok(v) -> return v', 'Result.Err(e) -> return e.len()'))
look('GivesGeneric', 'ok', 'Gen@[Int]', 'Gen@.Some(data[0])',
     arms('Gen@.Some(v) -> return v', 'Gen@.Nil -> return 0'))
look('GivesDeep', 'ok', 'Deep@', 'Deep@.D(In@(data[0], "a"), [1], Out@.Nothing)',
     arms('Deep@.D(a, b, c) -> return a.a', 'Deep@.N -> return 0'))
look('GivesObject', 'ok', 'Has@', 'Has@(Out@.Done(data[0]))',
     '    match r.e {\n        Out@.Done(v) -> return v\n        else -> return 0\n    }\n')
look('GivesList', 'ok', '[Out@]', '[Out@.Done(data[0])]', '    return r.len()\n')
look('GivesTree', 'ok', 'Tree@', 'Tree@.Leaf(data[0])',
     arms('Tree@.Leaf(v) -> return v', 'Tree@.Node(l) -> return l.len()'))
look('GivesTable', 'ok', 'Map[String, Int]', 'tab.take()', '    return r.len()\n',
     pre='    var tab = Map[String, Int]()\n    tab.put("a", data[0])\n')
look('GivesSet', 'ok', 'Set[Int]', 'tab.take()', '    return r.len()\n',
     pre='    var tab = Set[Int]()\n    tab.add(data[0])\n')
look('GivesHandle', 'race', 'Bad@', 'Bad@.H(data)', arms('Bad@.H(v) -> ' + PUSH, 'Bad@.N -> return 0'),
     'enum Bad@ {\n    H(shared [Int]),\n    N,\n}\n')
look('GivesHolder', 'race', 'Bad@', 'Bad@.H(Keep@(data))',
     arms('Bad@.H(v) -> ' + PUSH.replace('v.', 'v.k.'), 'Bad@.N -> return 0'),
     'object Keep@ {\n    val k: shared [Int]\n}\nenum Bad@ {\n    H(Keep@),\n    N,\n}\n')
look('GivesTreeOfHandles', 'race', 'Bad@', 'Bad@.H(data)',
     arms('Bad@.H(v) -> ' + PUSH, 'Bad@.L(l) -> return l.len()'),
     'enum Bad@ {\n    L([Bad@]),\n    H(shared [Int]),\n}\n')
look('GivesFunction', 'race', 'Bad@', 'Bad@.H(func() -> Int { data.push(1)\n        return 1 })',
     arms('Bad@.H(v) -> return v()', 'Bad@.N -> return 0'),
     'enum Bad@ {\n    H(func() -> Int),\n    N,\n}\n')
look('GivesTableOfHandles', 'race', 'Map[String, shared [Int]]', 'tab.take()',
     '    val g = r.get("a")\n    g.push(1)\n',
     pre='    var tab = Map[String, shared [Int]]()\n    tab.put("a", data)\n')
look('GivesWeak', 'race', 'Bad@', 'Bad@.H(data.weak())', arms('''Bad@.H(v) -> {
            val s = v.shared()
            if s != null {
                s.bump()
            }
        }''', 'Bad@.N -> return 0'), CELL + 'enum Bad@ {\n    H(weak Cell@),\n    N,\n}\n',
     shares='shared Cell@', make='shared Cell@(1)')
# A lock beside the handle: the function may leave the handle in it only when
# what the lock holds has a place for one. (Asked of a function that is given
# the handle and hands it on.)
def beside(name, want, held, make, leave, decls=''):
    CELLS.append((name, want, decls + 'object St@ {\n    val l: %s\n}\nfunc take@(d: shared [Int], s: St@) -> Int {\n'
                  '    if true {\n%s    }\n    return d[0]\n}\nfunc work@(d: shared [Int], s: St@) -> Int {\n'
                  '    return take@(d, s)\n}\n' % (held, leave),
                  'shared [7, 8]', 'work@(m, s)', None, '    val s = St@(%s)\n' % make))


beside('LockOfInt', 'ok', 'shared Mutex[Int]', 'shared Mutex(1)',
       '    val g = s.l.lock()\n    g.set(g.get() + 1)\n')
beside('LockOfTable', 'ok', 'shared Mutex[Map[String, [Int]]]', 'shared Mutex(Map[String, [Int]]())',
       '    val g = s.l.lock()\n    var t = g.get()\n    t.put("a", [d[0]])\n    g.set(t.take())\n')
beside('LockOfOther', 'ok', 'shared Mutex[shared In@]', 'shared Mutex(shared In@(1, "a"))',
       '    val g = s.l.lock()\n    g.set(shared In@(d[0], "b"))\n', KINDS)
beside('ChannelOfInt', 'ok', 'shared Channel[Int]', 'shared Channel[Int](1)',
       '    s.l.send(d[1])\n    val q = s.l.recv()\n')
beside('LockOfList', 'race', 'shared Mutex[shared [Int]]', 'shared Mutex(shared [1])',
       '    val g = s.l.lock()\n    g.set(d)\n    g.get().push(1)\n')
beside('LockOfHolder', 'race', 'shared Mutex[K@]', 'shared Mutex(K@(shared [1]))',
       '    val g = s.l.lock()\n    g.set(K@(d))\n    g.get().k.push(1)\n', 'object K@ {\n    val k: shared [Int]\n}\n')
beside('ChannelOfList', 'race', 'shared Channel[shared [Int]]', 'shared Channel[shared [Int]](1)',
       '    s.l.send(d)\n    s.l.recv().push(1)\n')
look('WritesFirst', 'race', 'Out@', 'Out@.Done(1)', arms('Out@.Done(v) -> return v', 'else -> return 0'),
     pre='    data.push(2)\n')


def function(c):
    name, _, decls, make, task, here, pre = c
    if here is None:
        # Two tasks of one `spawn`, and the code around them reads nothing.
        return (decls + '''
func cell@() -> Bool {
%s    val m = %s
    val one = %s
    var tasks: [Task[Int]] = []
    for w in range(2) {
        val h = spawn("task") {
            var n = 0
            for i in range(%d) {
                n += %s
            }
            return n
        }
        tasks.push(h.take())
    }
    var sum = 0
    for i in range(tasks.len()) {
        sum += await tasks[i]
    }
    return sum == one * %d
}
''' % (pre, make, task, ROUNDS, task, 2 * ROUNDS)).replace('@', name)
    return (decls + '''
func cell@() -> Bool {
%s    val m = %s
    val one = %s
    val two = %s
    val t = spawn("task") {
        var n = 0
        for i in range(%d) {
            n += %s
        }
        return n
    }
    var k = 0
    for i in range(%d) {
        k += %s
    }
    val r = await t
    return r == one * %d and k == two * %d
}
''' % (pre, make, task, here, ROUNDS, task, ROUNDS, here, ROUNDS, ROUNDS)).replace('@', name)


def imports(c):
    text = c[2] + c[3] + c[6]
    return ('import crypto\n' if 'Hasher' in text else '') + ('import json\n' if 'JsonWriter' in text else '')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--keep')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    tmp = None if args.keep else tempfile.TemporaryDirectory()
    work = os.path.abspath(args.keep) if args.keep else tmp.name
    os.makedirs(work, exist_ok=True)

    def check(job):
        c, mode = job
        path = os.path.join(work, '%s_%s.iron' % (c[0], mode))
        with open(path, 'w') as f:
            f.write(imports(c) + function(c) + '\nfunc main() {\n    println("{cell%s()}")\n}\n' % c[0])
        r = subprocess.run([ironc, 'check', '--borrow-check=' + mode, path], capture_output=True, text=True)
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr)))
        want = ['E0379'] if c[1] == 'race' and mode != 'off' else []
        if want and 'E0380' in codes:
            codes.remove('E0380')   # (a task may not call a function value of a plain type either)
        if codes == want and (r.returncode == 0) == (not want):
            return None
        return '%s %s: expected %s, got %s (exit %d)' % (c[0], mode, want or 'accepted', codes or 'accepted',
                                                       r.returncode)

    jobs = [(c, m) for c in CELLS for m in ('off', 'on', 'strict')]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        bad = [b for b in ex.map(check, jobs) if b]

    good = [c for c in CELLS if c[1] == 'ok']
    path = os.path.join(work, 'all.iron')
    with open(path, 'w') as f:
        f.write('\n'.join(function(c) for c in good) + '\nfunc main() {\n' +
                ''.join('    println("%s {cell%s()}")\n' % (c[0], c[0]) for c in good) + '}\n')
    exe = os.path.join(work, 'all')
    r = subprocess.run([ironc, 'build', path, '-o', exe], capture_output=True, text=True, cwd=work)
    if r.returncode:
        bad.append('the accepted cells do not build:\n' + (r.stdout + r.stderr)[:3000])
    else:
        r = subprocess.run([exe], capture_output=True, text=True)
        want = ''.join('%s true\n' % c[0] for c in good)
        if r.returncode or r.stdout != want:
            bad.append('the accepted cells run wrong (exit %d):\n%s%s' % (r.returncode, r.stdout, r.stderr[:2000]))
    for b in bad:
        print('FAIL ' + b)
    if bad:
        return 1
    print('val_field_matrix OK: %d accepted cells, %d races' % (len(good), len(CELLS) - len(good)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
