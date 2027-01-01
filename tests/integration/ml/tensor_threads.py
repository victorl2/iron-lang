#!/usr/bin/env python3
"""Tensors and modules that two threads use at once (#4184).

Each case is a program in which a task and the code beside it, two tasks of
one loop or two turns of a parallel `for` use tensors. `race` programs change
a storage that the other side uses and must be refused (E0379); `ok` programs
are their correct twins and must be accepted. A case marked `gap` is a race
that is accepted today: the reason stands beside it, and the test fails when
it is refused, so that the mark goes. `held` programs are correct for this rule
and refused by another: `MlFunctional` keeps a function that is not
`threadsafe`, so no task may call a layer through `MlLayer` (E0380). `over`
programs are correct and refused by this rule, which does not see what keeps
the two apart; the test fails when one is accepted, so that the mark goes.

More programs stand in tensor_threads_shapes.txt, tensor_threads_hidden.txt,
tensor_threads_more.txt, tensor_threads_handed.txt and
tensor_threads_left.txt.

usage: tensor_threads.py IRONC [--part K/N] [NAME...]
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = '''import ml
import os

object Weights {
    val v: Tensor
}

object Pair {
    val a: Tensor
    val b: Tensor
}

// (Readonly methods call it, so it prints nothing: an error ends the program
// at the index.)
func need[T](r: MlResult[T]) -> T {
    match r {
        MlResult.Ok(t) -> return t
        MlResult.Err(e) -> {}
    }
    val none: [Int] = []
    val stop = none[0]
    return need(r)
}

func ok(r: MlResult[Tensor]) -> Tensor {
    return need(r)
}

func zeros() -> Tensor {
    return ok(Ml.zeros([4]))
}

func bump(m: shared Weights) -> Int {
    val _ = ok(m.v.add_scalar_(MlScalar.int(1)))
    return 0
}

func bump_t(t: Tensor) -> Int {
    val _ = ok(t.add_scalar_(MlScalar.int(1)))
    return 0
}

func bump_all(ts: [Tensor]) -> Int {
    for t in ts {
        bump_t(t)
    }
    return 0
}

func total(t: Tensor) -> Float {
    val s: MlScalar = need(ok(t.sum()).item())
    return s.to_float()
}

func scaled(t: Tensor) -> Tensor {
    return ok(t.mul_scalar(MlScalar.int(2)))
}

func half(t: Tensor) -> Tensor {
    return ok(t.narrow(0, 0, 2))
}

func apply(f: func(Tensor) -> Int, t: Tensor) -> Int {
    return f(t)
}

func linear() -> MlLinear {
    return need(MlLinear.new(4, 1))
}

func must(e: MlError?) {
    if e != null {
        println(e.to_string())
        OS.exit(2)
    }
}

'''

# A global that a task changes without a lock is E0380, also when the task is
# awaited first: the rule for every global.
RACE = {"E0379", "E0380"}

# name -> (verdict, body of main, declarations before main)
CASES = {}


def case(name, verdict, body, decls="", why=""):
    CASES[name] = (verdict, body, decls, why)


def beside(name, setup, task, here, verdict, decls="", first="ok"):
    """A task, and what the function does while it runs. The twin awaits first."""
    case(name, verdict, setup + [
        'val t = spawn("w") {', "    " + task, "    return 0", "}", here, "val done = await t"], decls)
    if verdict == "race":
        case(name + ", awaited first", first, setup + [
            'val t = spawn("w") {', "    " + task, "    return 0", "}", "val done = await t", here], decls)


W = ["val w = zeros()"]
WRITE, READ = "bump_t(w)", "val s1 = total(w)"

# What each side does.
beside("write, write", W, WRITE, WRITE, "race")
beside("write, read", W, WRITE, "val s = total(w)", "race")
beside("read, write", W, READ, WRITE, "race")
beside("read, read", W, READ, "val s = total(w)", "ok")
beside("operator in the task itself", W, "val _ = ok(w.add_scalar_(MlScalar.int(1)))", "val s = total(w)", "race")
beside("operand of an operator", W + ["val acc = zeros()"], "val _ = ok(acc.add_tensor_(w))", "val s = total(w)", "ok")
beside("the target of an operator", W + ["val acc = zeros()"], "val _ = ok(acc.add_tensor_(w))", "val s = total(acc)", "race")
beside("out argument", W + ["val out = zeros()"], "val _ = ok(Ml.abs_out(w, out))", "val s = total(out)", "race")
beside("beside the out argument", W + ["val out = zeros()"], "val _ = ok(Ml.abs_out(w, out))", "val s = total(w)", "ok")
beside("set_grad", W, "must(w.set_grad(null))", "val g = w.grad()", "race")
beside("host view", W + ["val h = w.host_float32s()"], WRITE,
       "match h { MlResult.Ok(f) -> println(\"{f.get(0)}\") MlResult.Err(e) -> println(e.to_string()) }", "race")

# How the storage is held.
beside("shared object", ["val m = shared Weights(zeros())"], "bump(m)", "bump(m)", "race")
beside("shared object, read", ["val m = shared Weights(zeros())"], "val s1 = total(m.v)", "val s = total(m.v)", "ok")
beside("copy of the value", W + ["val u = w"], "bump_t(u)", "val s = total(w)", "race")
beside("in an object", W + ["val p = Pair(w, zeros())"], "bump_t(p.a)", "val s = total(w)", "race")
beside("in a list", W + ["val ts = [w, zeros()]"], "bump_all(ts)", "val s = total(w)", "race")
beside("pushed on a list", W + ["var ts: [Tensor] = []", "ts.push(w)", "val us = ts.copy()"], "bump_all(us)", "val s = total(w)", "race")
beside("lists read", W + ["val ts = [w, zeros()]"], "val s1 = total(ts[0])", "val s = total(w)", "ok")
beside("destructured", ["val (a, b) = (zeros(), zeros())"], "bump_t(a)", "val s = total(a)", "race")
beside("destructured, the other", ["val (a, b) = (zeros(), zeros())"], "bump_t(a)", "val s = total(b)", "ok")

# Other names of one storage.
for name, view in [("view", "ok(w.view([2, 2]))"), ("detach", "ok(w.detach())"), ("reshape", "ok(w.reshape([2, 2]))"),
                   ("type_as", "ok(w.type_as(w))"), ("callee's view", "half(w)"), ("view of a view", "half(half(w))")]:
    beside("alias by " + name, W + ["val v = " + view], "bump_t(v)", "val s = total(w)", "race")
    beside("alias by " + name + ", written here", W + ["val v = " + view], "val s1 = total(v)", WRITE, "race")
beside("chunk", W + ["val cs = w.chunk(2)"], WRITE,
       "match cs { MlResult.Ok(ts) -> println(\"{total(ts[0])}\") MlResult.Err(e) -> println(e.to_string()) }", "race")
for name, new in [("clone", "ok(w.clone())"), ("an operator", "ok(w.mul_tensor(w))"), ("a callee's operator", "scaled(w)")]:
    beside("new by " + name, W + ["val v = " + new], "bump_t(v)", "val s = total(w)", "ok")

# Two tensors.
beside("two tensors", W + ["val u = zeros()"], WRITE, "bump_t(u)", "ok")
case("the task's own", "ok", W + ['val t = spawn("w") {', "    val acc = zeros()", "    for i in range(3) {",
     "        val _ = ok(acc.add_tensor_(w))", "    }", "    return 0", "}", "val s = total(w)", "val done = await t"])

# Several tasks.
case("tasks of a loop write one", "race", W + ["var ts: [Task[Int]] = []", "for i in range(3) {",
     '    val t = spawn("w") { return bump_t(w) }', "    ts.push(t.take())", "}",
     "for i in range(3) {", "    val r = await ts[i]", "}"])
case("tasks of a loop read one", "ok", W + ["var ts: [Task[Int]] = []", "for i in range(3) {",
     '    val t = spawn("w") {', "        val s = total(w)", "        return 0", "    }", "    ts.push(t.take())", "}",
     "for i in range(3) {", "    val r = await ts[i]", "}"])
case("tasks of a loop, each its own", "ok", ["var ts: [Task[Int]] = []", "for i in range(3) {", "    val w = zeros()",
     '    val t = spawn("w") { return bump_t(w) }', "    ts.push(t.take())", "}",
     "for i in range(3) {", "    val r = await ts[i]", "}"])
case("tasks of a loop, kept outside", "race", ["var ws: [Tensor] = []", "var ts: [Task[Int]] = []",
     "for i in range(3) {", "    val w = zeros()", "    ws.push(w)", '    val t = spawn("w") { return bump_t(w) }',
     "    ts.push(t.take())", "    val s = total(ws[0])", "}", "for i in range(3) {", "    val r = await ts[i]", "}"])
case("two tasks", "race", W + ['val a = spawn("a") { return bump_t(w) }', 'val b = spawn("b") { return bump_t(w) }',
     "val r = await a + await b"])
case("two tasks, one after the other", "ok", W + ['val a = spawn("a") { return bump_t(w) }', "val ra = await a",
     'val b = spawn("b") { return bump_t(w) }', "val rb = await b"])

# A parallel `for`.
case("turns write one", "race", W + ["for i in range(4) parallel {", "    bump_t(w)", "}"])
case("turns read one", "ok", W + ["for i in range(4) parallel {", "    val s = total(w)", "}"])
case("turns, each its own", "ok", W + ["for i in range(4) parallel {", "    val acc = zeros()",
     "    val _ = ok(acc.add_tensor_(w))", "}"])

# Callees.
beside("function value", W, "val r = apply(func(x: Tensor) -> Int { return bump_t(x) }, w)", "val s = total(w)", "race")
beside("function value, read", W, "val r = apply(func(x: Tensor) -> Int { return x.dim() }, w)", "val s = total(w)", "ok")
beside("captured by a closure", W + ["val f = func() -> Int { return bump_t(w) }"], "val r = f()", "val s = total(w)", "race")
beside("captured by a closure, read", W + ["val f = func() -> Int { return w.dim() }"], "val r = f()", "val s = total(w)", "ok")
START = '''func start(m: shared Weights) -> Task[Int] {
    val t = spawn("inner") { return bump(m) }
    return t.take()
}

func look(m: shared Weights) -> Task[Int] {
    val t = spawn("inner") {
        val s = total(m.v)
        return 0
    }
    return t.take()
}

'''
for fn, verdict in [("start", "race"), ("look", "ok")]:
    case("task of a callee, " + fn, verdict, ["val m = shared Weights(zeros())", "val t = %s(m)" % fn,
         "val s = total(m.v)", "val r = await t"], START)
case("task of a callee, awaited first", "ok", ["val m = shared Weights(zeros())", "val t = start(m)", "val r = await t",
     "val s = total(m.v)"], START)
case("parameters", "race", ["both(zeros(), zeros())"], '''func both(a: Tensor, b: Tensor) {
    val t = spawn("w") { return bump_t(a) }
    val s = total(b)
    val r = await t
}

''')
case("parameters, read", "ok", ["both(zeros(), zeros())"], '''func both(a: Tensor, b: Tensor) {
    val t = spawn("w") {
        val s = total(a)
        return 0
    }
    val s = total(b)
    val r = await t
}

''')
case("parameter and a new one", "ok", ["work(zeros())"], '''func work(a: Tensor) {
    val u = zeros()
    val t = spawn("w") { return bump_t(u) }
    val s = total(a)
    val r = await t
}

''')
beside("global", [], "bump_t(G)", "val s = total(G)", "race", "val G: Tensor = zeros()\n\n", "race")
beside("global, read", [], "val s1 = total(G)", "val s = total(G)", "ok", "val G: Tensor = zeros()\n\n")
beside("global in a callee", [], "poke()", "val s = total(G)", "race",
       "val G: Tensor = zeros()\n\nfunc poke() {\n    bump_t(G)\n}\n\n", "race")

# Locks and channels.
beside("in a lock", ["val m = shared Mutex(zeros())"], "val g = m.lock()\n    bump_t(g.get())",
       "val h = m.lock()\nbump_t(h.get())", "ok")
beside("in a lock, and by its name", W + ["val m = shared Mutex(w)"], "val g = m.lock()\n    bump_t(g.get())",
       "val s = total(w)", "race")
beside("put in a lock, and by its name", W + ["val m = shared Mutex(zeros())", "if true {", "    val g0 = m.lock()", "    g0.set(w)", "}"],
       "val g = m.lock()\n    bump_t(g.get())", "val s = total(w)", "race")
beside("in a lock, and another", W + ["val m = shared Mutex(zeros())"], "val g = m.lock()\n    bump_t(g.get())",
       "val s = total(w)", "ok")
beside("in two locks", W + ["val m = shared Mutex(w)", "val n = shared Mutex(w)"], "val g = m.lock()\n    bump_t(g.get())",
       "val h = n.lock()\nbump_t(h.get())", "race")
beside("model in a lock", ["val m = shared Mutex(linear())", "val x = ok(Ml.ones([1, 4]))"],
       "val g = m.lock()\n    bump_all(g.get().parameters())", "val h = m.lock()\nval y = ok(h.get().forward(x))", "ok")
case("sent", "ok", ["val ch = Channel[Tensor](4)", 'val t = spawn("w") {', "    for i in range(3) {", "        val x = zeros()",
     "        bump_t(x)", "        ch.send(x)", "    }", "    return 0", "}", "for i in range(3) {", "    val y = ch.recv()",
     "    if y != null {", "        bump_t(y)", "    }", "}", "val r = await t"])
case("used after it is sent", "race", ["val ch = Channel[Tensor](4)", 'val t = spawn("w") {', "    val x = zeros()",
     "    ch.send(x)", "    bump_t(x)", "    return 0", "}", "val y = ch.recv()", "if y != null {", "    bump_t(y)", "}",
     "val r = await t"])

# Modules.
M = ["val m = linear()", "val x = ok(Ml.ones([1, 4]))"]
FWD = "val y%d = ok(m.forward(x))"
beside("forward, forward", M, FWD % 1, FWD % 2, "ok")
beside("forward, a parameter is written", M + ["val ps = m.parameters()"], FWD % 1, "bump_all(ps)", "race")
beside("forward, a parameter is read", M + ["val ps = m.parameters()"], FWD % 1, "val s = total(ps[0])", "ok")
beside("forward, zero_grad", M, FWD % 1, "m.zero_grad()", "race")
beside("two models", M + ["val n = linear()"], FWD % 1, "bump_all(n.parameters())", "ok")
O = M + ["val opt = need(MlOptimizer.sgd(m.parameters(), MlSGDOptions.of(0.1)))"]
beside("forward, step", O, FWD % 1, "must(opt.step())", "race")
beside("step of another model", O + ["val n = linear()", "val opn = need(MlOptimizer.sgd(n.parameters(), MlSGDOptions.of(0.1)))"], FWD % 1,
       "must(opn.step())", "ok")
TRAIN = ["val m%d = linear()", "val o%d = need(MlOptimizer.sgd(m%d.parameters(), MlSGDOptions.of(0.1)))", "val x%d = ok(Ml.ones([1, 4]))",
         "must(ok(ok(m%d.forward(x%d)).sum()).backward())", "must(o%d.step())"]
case("two tasks that train a model each", "ok",
     ['val a = spawn("a") {'] + ["    " + l.replace("%d", "1") for l in TRAIN] + ["    return 0", "}"] +
     [l.replace("%d", "2") for l in TRAIN] + ["val r = await a"])
BN = ["val m = need(MlBatchNorm1d.new(4))", "val x = ok(Ml.ones([2, 4]))"]
beside("running statistics", BN, FWD % 1, FWD % 2, "race")
beside("a layer that keeps no statistics", ["val m = need(MlInstanceNorm1d.new(4))", "val x = ok(Ml.ones([2, 4, 3]))"],
       FWD % 1, FWD % 2, "ok")
A = M + ["val a = MlOutputArchive.new()", "must(m.module().save(a))"]
beside("an archive written to a file, forward", A, 'must(a.save_to("none.pt"))', FWD % 1, "ok")
beside("an archive written to a file, step", A + ["val opt = need(MlOptimizer.sgd(m.parameters(), MlSGDOptions.of(0.1)))"],
       'must(a.save_to("none.pt"))', "must(opt.step())", "race")
beside("two that write one archive", M + ["val a = MlOutputArchive.new()"], "must(m.module().save(a))", "must(m.module().save(a))", "race")
TWO = M + ["val l1 = ok(ok(m.forward(x)).sum())", "val l2 = ok(ok(m.forward(x)).sum())",
           'val t = spawn("w") {', "    must(l1.backward())", "    return 0", "}"]
# LibTorch adds the gradients of a leaf up under a lock of its own.
case("backward of two losses of one model", "ok", TWO + ["must(l2.backward())", "val r = await t"])
case("backward, and the gradients cleared", "race", TWO + ["m.zero_grad()", "val r = await t"])
case("given to a function value that is not in view", "race", ["both(func(x: Tensor) -> Int { return bump_t(x) }, zeros())"],
     """func both(f: threadsafe func(Tensor) -> Int, w: Tensor) {
    val t = spawn("w") { return f(w) }
    val s = total(w)
    val r = await t
}

""")


# Containers, and names that change.
beside("in a map", W + ["var ps = Map[String, Tensor]()", 'ps.put("a", w)'], WRITE,
       'val q = ps.get("a")\nval s = total(q)', "race")
beside("in a tuple", W + ["val p = (w, 1)", "val (q, n) = p"], WRITE, "val s = total(q)", "race")
beside("optional", W + ["val p: Tensor? = w"], WRITE, "if p != null {\n    val s = total(p)\n}", "race")
beside("assigned", ["var v = zeros()"] + W + ["v = w"], WRITE, "val s = total(v)", "race")
beside("assigned to a field", W + ["var b = Bag(zeros())", "b.t = w"], WRITE, "val s = total(b.t)", "race",
       "object Bag {\n    var t: Tensor\n    init(t: Tensor) {\n        self.t = t\n    }\n}\n\n")
beside("set in a list", W + ["var ts = [zeros(), zeros()]", "ts[0] = w"], WRITE, "val s = total(ts[0])", "race")
beside("walked by a loop", W + ["val ts = [w]"], WRITE, "for t1 in ts {\n    val s = total(t1)\n}", "race")
beside("one or the other", W + ["val u = zeros()", "var v = u", "if total(u) > 1.0 {", "    v = w", "}"], WRITE,
       "val s = total(v)", "race")
beside("from a task", ['val t0 = spawn("make") { return zeros() }', "val w = await t0"], WRITE, "val s = total(w)", "race")
beside("generic function", W + ["val v = same(w)"], WRITE, "val s = total(v)", "race",
       "func same[T](x: T) -> T {\n    return x\n}\n\n")
beside("kept by a callee", W + ["val m = shared Kept()", "m.keep(w)"], WRITE, "val s = total(m.ts[0])", "race",
       "object Kept {\n    var ts: [Tensor]\n    init() {\n        self.ts = []\n    }\n"
       "    func keep(t: Tensor) {\n        self.ts.push(t)\n    }\n}\n\n")
beside("a method that writes its own", ["val c = shared Acc(zeros())"], "c.add()", "val s = total(c.t)", "race",
       "object Acc {\n    val t: Tensor\n    readonly func add() {\n        bump_t(self.t)\n    }\n}\n\n")
beside("through an interface", ["val k: Step = Up(zeros())", "val u = k.copy()"], "u.run()", "k.run()", "race",
       "interface Step {\n    readonly func run()\n}\n\nobject Up impl Step {\n    val t: Tensor\n"
       "    readonly func run() {\n        bump_t(self.t)\n    }\n}\n\n")
beside("through an interface, read", ["val k: Step = Up(zeros())", "val u = k.copy()"], "u.run()", "k.run()", "ok",
       "interface Step {\n    readonly func run()\n}\n\nobject Up impl Step {\n    val t: Tensor\n"
       "    readonly func run() {\n        val s = total(self.t)\n    }\n}\n\n")

# Models of a program's own, and of any layers.
NET = """object Net impl MlLayer {
    val core: MlModule
    val a: MlLinear
    val b: MlLinear

    static func new() -> Net {
        val core = MlModule.new("Net")
        val a = need(MlLinear.new(4, 4))
        val b = need(MlLinear.new(4, 1))
        must(core.register_module("a", a.module()))
        must(core.register_module("b", b.module()))
        return Net(core, a, b)
    }

    readonly func module() -> MlModule {
        return self.core
    }

    readonly func forward(x: Tensor) -> MlResult[Tensor] {
        return self.b.forward(ok(ok(self.a.forward(x)).relu()))
    }
}

"""
N = ["val m = Net.new()", "val x = ok(Ml.ones([1, 4]))"]
OPT = ["val opt = need(MlOptimizer.sgd(m.parameters(), MlSGDOptions.of(0.1)))"]
beside("own model, forward", N, FWD % 1, FWD % 2, "ok", NET)
beside("own model, step", N + OPT, FWD % 1, "must(opt.step())", "race", NET)
beside("own model, a layer's parameters", N, FWD % 1, "bump_all(m.a.parameters())", "race", NET)
beside("own models", N + ["val n = Net.new()"], FWD % 1, "bump_all(n.parameters())", "ok", NET)
S = ["var m = MlSequential.new()", "must(m.push(linear()))", "val x = ok(Ml.ones([1, 4]))"]
beside("sequential, forward", S, FWD % 1, FWD % 2, "held")
beside("sequential, step", S + OPT, FWD % 1, "must(opt.step())", "race", first="held")
beside("sequential, the layer it was given", ["val a = linear()", "var m = MlSequential.new()", "must(m.push(a))",
       "val x = ok(Ml.ones([1, 4]))"], FWD % 1, "bump_all(a.parameters())", "race", first="held")
beside("a layer by its interface", ["val a = linear()", "val m: MlLayer = a", "val x = ok(Ml.ones([1, 4]))"], FWD % 1,
       "bump_all(a.parameters())", "race", first="held")
beside("forward, load", M, FWD % 1, 'must(m.load_from("none.pt"))', "race")
beside("forward, save", M, FWD % 1, 'must(m.save_to("none.pt"))', "ok")
beside("forward, eval", M, FWD % 1, "must(m.eval())", "race")
beside("forward, clip", M + ["val ps = m.parameters()"], FWD % 1, "val n = need(Ml.clip_grad_norm(ps, 1.0, 2.0))", "race")
beside("forward, init", M + ["val ps = m.parameters()"], FWD % 1, "val _ = need(MlInit.xavier_normal(ps[0], 1.0))", "race")
beside("step, step", O, "must(opt.step())", "must(opt.step())", "race")
beside("step, state read", O, "must(opt.step())", 'must(opt.save_to("none.pt"))', "race")
beside("forward under a scheduler", O + ["val sch = need(MlScheduler.step_lr(opt, 1, 0.5))"], "must(opt.step())",
       "must(sch.step())", "race")
case("a loop that trains while a task looks", "race", O + ['val t = spawn("w") {', "    " + FWD % 1, "    return 0", "}",
     "for i in range(3) {", "    must(opt.zero_grad())", "    must(ok(ok(m.forward(x)).sum()).backward())",
     "    must(opt.step())", "}", "val r = await t"])
case("a loop that trains, then tasks that look", "ok", O + ["for i in range(3) {", "    must(opt.step())",
     '    val t = spawn("w") {', "        " + FWD % 1, "        return 0", "    }", "    " + FWD % 2, "    val r = await t", "}"])


def read_shapes(file):
    given, name, into = {}, None, []
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), file)) as f:
        lines = [line for line in f.read().split("\n") if not line.startswith("#")]
    for line in lines + ["== end end"]:
        if line.startswith((":: ", "== ")):
            text = "\n".join(into).strip("\n")
            if name and name[0] == "::":
                given[name[1]] = text
            elif name:
                decls, _, body = ("\n" + text).partition("\n--\n")
                decls = given.get(name[2], decls.strip("\n"))
                assert name[1] not in CASES, name[1]
                case(name[1], name[0], body.split("\n"), decls + "\n\n" if decls else "")
            if line.startswith("::"):
                name = ("::", line[3:])
            else:
                verdict, _, rest = line[3:].partition(" ")
                rest, _, at = rest.partition(" @")
                name = (verdict, rest, at)
            into = []
        elif name:
            into.append(line)


read_shapes("tensor_threads_shapes.txt")
read_shapes("tensor_threads_hidden.txt")
read_shapes("tensor_threads_more.txt")
read_shapes("tensor_threads_handed.txt")
read_shapes("tensor_threads_left.txt")


def program(name):
    verdict, body, decls, why = CASES[name]
    lines = "\n".join(body).split("\n")
    return PRELUDE + decls + \
        "func main() {\n" + "\n".join("    " + l for l in lines) + "\n}\n"


def check(ironc, name, mode, tmp):
    path = os.path.join(tmp, re.sub(r"\W+", "_", name) + "_" + mode + ".iron")
    with open(path, "w") as f:
        f.write(program(name))
    r = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True,
                       timeout=300, cwd=tmp)
    return r.returncode, r.stdout + r.stderr


def main():
    ironc = os.path.abspath(sys.argv[1])
    names, args = list(CASES), sys.argv[2:]
    if args[:1] == ["--part"]:
        k, n = map(int, args[1].split("/"))
        names = names[k - 1::n]
    elif args:
        names = args
    jobs = min(4, int(os.environ.get("IRON_TEST_JOBS", "4")))
    bad = 0
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        runs = [(n, m, pool.submit(check, ironc, n, m, tmp)) for n in names for m in ("on", "strict")]
        for name, mode, run in runs:
            code, out = run.result()
            codes = set(re.findall(r"error\[(E\d+)\]", out))
            want = CASES[name][0]
            good = (codes and codes <= RACE if want == "race" else codes == {"E0380"} if want == "held"
                    else codes == {"E0379"} if want == "over" else code == 0 and not codes)
            if not good:
                bad += 1
                if codes - RACE - {"E0840"}:
                    print("FAIL %-6s %-45s does not compile: %s" % (mode, name, "; ".join(
                        l for l in re.sub(r"(error\[E\d+\]:.*)\n *--> [^:]*:(\d+).*", r"\1 (line \2)", out).splitlines()
                        if l.startswith("error"))[:400]))
                    continue
                errors = [l for l in out.splitlines() if "error" in l][:3]
                print("FAIL %-6s %-45s want %s, exit %d: %s" % (mode, name, want, code, " | ".join(errors)[:400]))
    count = {v: sum(1 for n in names if CASES[n][0] == v) for v in ("race", "ok", "gap", "held", "over")}
    print("%d programs in 2 modes: %d races, %d correct, %d known gaps, %d held by another rule, %d refused; %d wrong verdicts" % (
        len(names), count["race"], count["ok"], count["gap"], count["held"], count["over"], bad))
    print("tensor_threads %s" % ("FAIL" if bad else "OK"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
