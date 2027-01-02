#!/usr/bin/env python3
"""A copy of a global handle, held against what the program does (#1826).

`val k = h` copies the global `var` handle `h`: `k` names one object for good,
`h` names that object until `h` is assigned. A `for` loop over the list behind
one of the names and a change through the other is E0377 up to an assignment
of `h`, and correct after it.

  matrix   named shapes. Each is checked in `off`, `on` and `strict` and is
           run, built without the checker: a shape that the run-time check of
           the list (or of the map) stops must be refused in `on` and `strict`, and one that
           runs to its end must be accepted. KNOWN holds the shapes that are
           accepted and stop, each with its cause; a line that is no longer
           true fails too.
  random   programs of loops, copies, calls, lambdas and assignments without
           conditions, so that every statement runs; with --later also
           conditions that hold from the second turn of a loop on. What is refused must stop
           when it is run. What is accepted and stops is counted, and must not
           pass the share given by --gap-limit: `h = g` with an object that
           came under another name is not followed.

usage: global_handle_copy_matrix.py IRONC WORK_DIR [-jN] [--random A B [--later]]
       [--only NAME,...] [-v]
"""
import argparse, collections, concurrent.futures as cf, os, random, shutil, subprocess, sys

PRE='''object G {
    var list: [Int]
    init() {
        self.list = [1, 2]
    }
}
var h: shared G = shared G()
func hw() {
    h.list = []
}
func swap() {
    h = shared G()
}
func hw_swap() {
    h.list = []
    h = shared G()
}
func swap_hw() {
    h = shared G()
    h.list = []
}
func run(f: func() -> Void) {
    f()
}
func walk(g: shared G) {
    for x in g.list {
        hw()
        println("{x}")
    }
}
func walk_swap(g: shared G) {
    for x in g.list {
        swap()
        hw()
        println("{x}")
    }
}
func each(f: func(Int) -> Void) {
    val k = h
    for x in k.list {
        f(x)
    }
}
func each_late(f: func(Int) -> Void) {
    swap()
    val k = h
    h = shared G()
    for x in k.list {
        f(x)
    }
}
func each_twice(f: func(Int) -> Void) {
    each(f)
}
func each_swap(f: func(Int) -> Void) {
    val k = h
    h = shared G()
    for x in k.list {
        f(x)
    }
}
func hx(x: Int) {
    h.list = []
}
func sx(x: Int) {
    h = shared G()
    h.list = []
}
func nx(x: Int) {
    println("{x}")
}
func via_copy() {
    val k = h
    k.list = []
    h = shared G()
}
func via_late_copy() {
    h = shared G()
    val k = h
    k.list = []
    h = shared G()
}
'''
# name: (declarations, body of `main`, stopped by the check of the list?)
S={}
def a(n,traps,body,extra=''): S[n]=(extra,body,traps)
L='    for x in k.list {\n%s\n        println("{x}")\n    }\n'
T='    h = shared G()\n'
K='    val k = h\n'
def loop(b): return L%'\n'.join('        '+l for l in b.split('\n'))
a('later',1,K+loop('hw()')+T)
a('later_direct',1,K+loop('h.list = []')+T)
a('later_push',1,K+loop('for q in range(40) {\n    h.list.push(q)\n}')+T)
a('later_callee',1,K+loop('hw()')+'    swap()\n')
a('before',0,K+T+loop('hw()'))
a('before_callee',0,K+'    swap()\n'+loop('hw()'))
a('between_swap',1,K+loop('hw()')+T+'    val j = h\n    for x in j.list {\n        println("{x}")\n    }\n'+T)
a('second_copy',1,T+K+loop('hw()')+T)
a('two_copies',1,K+'    val j = h\n'+loop('j.list = []')+T)
a('two_copies_apart',0,K+T+'    val j = h\n'+loop('j.list = []')+T)
a('own',1,K+loop('k.list = []')+T)
a('rev',1,K+'    for x in h.list {\n        k.list = []\n        println("{x}")\n    }\n'+T)
a('rev_after',0,K+T+'    for x in h.list {\n        k.list = []\n        println("{x}")\n    }\n'+T)
a('chain',1,K+'    val j = k\n    for x in j.list {\n        hw()\n        println("{x}")\n    }\n'+T)
a('in_loop_after',1,K+loop('hw()\nh = shared G()'))
a('in_loop_before',0,K+loop('h = shared G()\nhw()'))
a('callee_change_swap',1,K+loop('hw_swap()'))
a('callee_swap_change',0,K+loop('swap_hw()'))
a('callee_change_swap_later',1,K+loop('hw_swap()')+T)
a('callee_swap_change_later',0,K+loop('swap_hw()')+T)
a('turns',1,'    for i in range(2) {\n        val k = h\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n        h = shared G()\n    }\n')
a('turns_out',1,K+'    for i in range(2) {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n        h = shared G()\n    }\n')
a('turns_out_cond',0,K+'    for i in range(3) {\n        if i > 0 {\n            for x in k.list {\n                hw()\n                println("{x}")\n            }\n        }\n        h = shared G()\n    }\n')
a('turns_continue',0,K+'    for i in range(3) {\n        if i == 0 {\n            h = shared G()\n            continue\n        }\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    }\n')
a('turns_in_cond',1,'    for i in range(2) {\n        val k = h\n        for x in k.list {\n            if x > 0 {\n                hw()\n            }\n            println("{x}")\n        }\n        h = shared G()\n    }\n')
a('while_turns',1,'    var i = 0\n    while i < 2 {\n        val k = h\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n        h = shared G()\n        i = i + 1\n    }\n')
a('if_else',1,'    val c = 1\n'+K+'    if c > 5 {\n        h = shared G()\n    } else {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    }\n'+T)
a('if_return',1,'    val c = h.list.len()\n'+K+'    if c > 5 {\n        h = shared G()\n        return\n    }\n'+loop('hw()'))
a('if_may',0,'    val c = h.list.len()\n'+K+'    if c > 1 {\n        h = shared G()\n    }\n'+loop('hw()'))
a('lambda_named',1,K+'    for x in h.list {\n        run(func() {\n            k.list = []\n        })\n        println("{x}")\n    }\n')
a('lambda_named_apart',0,K+T+'    for x in h.list {\n        run(func() {\n            k.list = []\n        })\n        println("{x}")\n    }\n')
a('lambda_h',1,K+loop('run(func() {\n    h.list = []\n})')+T)
a('lambda_h_swap',0,K+loop('run(func() {\n    h = shared G()\n    h.list = []\n})')+T)
a('lambda_change_swap',1,K+loop('run(func() {\n    h.list = []\n    h = shared G()\n})')+T)
a('bound_h',1,K+'    val w = func() {\n        h.list = []\n    }\n'+loop('w()')+T)
a('bound_h_given',1,K+'    val w = func() {\n        h.list = []\n    }\n'+loop('run(w)')+T)
a('bound_h_after',0,K+'    val w = func() {\n        h.list = []\n    }\n'+T+loop('w()')+T)
a('bound_swap',0,K+'    val w = func() {\n        h = shared G()\n        h.list = []\n    }\n'+loop('w()')+T)
a('bound_k',1,K+'    val w = func() {\n        k.list = []\n    }\n    for x in h.list {\n        w()\n        println("{x}")\n    }\n')
a('bound_k_after',0,K+'    val w = func() {\n        k.list = []\n    }\n'+T+'    for x in h.list {\n        w()\n        println("{x}")\n    }\n')
a('named_given',1,K+loop('run(hw)')+T)
a('named_given_swap',0,K+loop('run(swap_hw)')+T)
a('walk',1,K+'    walk(k)\n'+T)
a('walk_after',0,K+T+'    walk(k)\n'+T)
a('walk_swap',0,K+'    walk_swap(k)\n'+T)
a('each',1,'    each(hx)\n')
a('each_lambda',1,'    each(func(x: Int) {\n        h.list = []\n    })\n')
a('each_swap_first',0,'    each(sx)\n')
a('each_none',0,'    each(nx)\n')
a('each_twice',1,'    each_twice(hx)\n')
a('each_swap',0,'    each_swap(hx)\n')
a('each_late',0,'    each_late(hx)\n')
a('effect_copy',1,'    for x in h.list {\n        via_copy()\n        println("{x}")\n    }\n')
a('effect_copy_k',1,K+loop('via_copy()')+T)
a('effect_late_copy_k',0,K+loop('via_late_copy()')+T)
a('kept_lambda',0,K+'    fs.push(func() {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    })\n    swap()\n    val f = fs[0]\n    f()\n','var fs: [func() -> Void] = []\n')
a('defer_after',0,K+'    defer hw()\n'+'    for x in k.list {\n        println("{x}")\n    }\n'+T)
a('match_arm',1,'    val c = 1\n'+K+'    match c {\n        1 -> {\n            for x in k.list {\n                hw()\n                println("{x}")\n            }\n        }\n        else -> {\n            h = shared G()\n        }\n    }\n'+T)
# A lent element, other containers, methods, optional handles, drop blocks.
a('element',1,K+'    look(k.list[0])\n'+T,'func look(var p: Int) {\n    hw()\n    println("{p}")\n}\n')
a('val_fn_given',1,K+'    val w = hw\n'+loop('run(w)')+T)
a('val_fn_called',1,K+'    val w = hw\n'+loop('w()')+T)
a('val_fn_swap',0,K+'    val w = swap_hw\n'+loop('w()')+T)
a('method_loop',1,'    val k = h9\n    k.go(func() {\n        h9.list = []\n    })\n    h9 = shared Q()\n','object Q {\n    var list: [Int]\n    init() {\n        self.list = [1, 2]\n    }\n    func go(f: func() -> Void) {\n        for x in self.list {\n            f()\n            println("{x}")\n        }\n    }\n}\nvar h9: shared Q = shared Q()\n')
a('nested_fn',1,K+loop('outer()')+T,'func outer() {\n    hw()\n    swap()\n}\n')
a('nested_fn_swap',0,K+loop('outer()')+T,'func outer() {\n    swap()\n    hw()\n}\n')
a('nested_cond_swap',0,K+loop('outer(1)')+T,'func outer(c: Int) {\n    if c > 0 {\n        swap()\n    }\n    hw()\n}\n')
a('recursive',1,K+loop('rec(1)')+T,'func rec(n: Int) {\n    h.list = []\n    if n > 0 {\n        rec(n - 1)\n    }\n    h = shared G()\n}\n')
a('recursive_swap',0,K+loop('rec(1)')+T,'func rec(n: Int) {\n    h = shared G()\n    if n > 0 {\n        rec(n - 1)\n    }\n    h.list = []\n}\n')
a('each_nested_swap',0,'    each(func(x: Int) {\n        val z = func() {\n            h = shared G()\n        }\n        z()\n        h.list = []\n    })\n')
a('each_relay_swap',0,'    r2(hx)\n','func r2(f: func(Int) -> Void) {\n    each_swap(f)\n}\n')
a('each_inner',1,'    r3(hx)\n','func r3(f: func(Int) -> Void) {\n    val k = h\n    for x in k.list {\n        run(func() {\n            f(x)\n        })\n        println("{x}")\n    }\n}\n')
a('each_after_other',0,'    r4(sx, hx)\n','func r4(p: func(Int) -> Void, f: func(Int) -> Void) {\n    val k = h\n    p(1)\n    for x in k.list {\n        f(x)\n    }\n}\n')
a('each_after_quiet',1,'    r4(nx, hx)\n','func r4(p: func(Int) -> Void, f: func(Int) -> Void) {\n    val k = h\n    p(1)\n    for x in k.list {\n        f(x)\n    }\n}\n')
a('each_k_caller',1,K+'    eachk(func(x: Int) {\n        k.list = []\n    })\n'+T,'func eachk(f: func(Int) -> Void) {\n    for x in h.list {\n        f(x)\n    }\n}\n')
a('each_k_caller_after',0,K+T+'    eachk(func(x: Int) {\n        k.list = []\n    })\n'+T,'func eachk(f: func(Int) -> Void) {\n    for x in h.list {\n        f(x)\n    }\n}\n')
a('clash_copy_in_callee',1,'    wc(h)\n','func wc(g: shared G) {\n    val k = h\n    for x in k.list {\n        g.list = []\n        println("{x}")\n    }\n    h = shared G()\n}\n')
a('clash_late_copy_in_callee',0,K+'    wc(k)\n','func wc(g: shared G) {\n    h = shared G()\n    val k = h\n    for x in k.list {\n        g.list = []\n        println("{x}")\n    }\n    h = shared G()\n}\n')
a('clash_swap_in_callee',0,K+'    wc(k)\n'+T,'func wc(g: shared G) {\n    h = shared G()\n    for x in h.list {\n        g.list = []\n        println("{x}")\n    }\n}\n')
a('nullable',1,'    val n = o\n    if n != null {\n        for x in n.list {\n            ow()\n            println("{x}")\n        }\n    }\n    o = null\n','var o: shared G? = shared G()\nfunc ow() {\n    val t = o\n    if t != null {\n        t.list = []\n    }\n}\n')
a('drop_block',1,K+'    for x in k.list {\n        val d = D(1)\n        println("{x} {d.n}")\n    }\n'+T,'object D {\n    val n: Int\n    drop {\n        h.list = []\n    }\n}\n')
a('drop_block_after',0,K+T+'    for x in k.list {\n        val d = D(1)\n        println("{x} {d.n}")\n    }\n'+T,'object D {\n    val n: Int\n    drop {\n        h.list = []\n    }\n}\n')
a('and_swap',0,K+loop('if x > 0 and sw() {\n    hw()\n}')+T,'func sw() -> Bool {\n    h = shared G()\n    return true\n}\n')
a('arg_swap',0,K+loop('two(sn(), 1)')+T,'func sn() -> Int {\n    h = shared G()\n    return 1\n}\nfunc two(a: Int, b: Int) {\n    h.list = []\n}\n')
a('assign_value_swap',0,K+loop('h.list = mk()')+T,'func mk() -> [Int] {\n    h = shared G()\n    return []\n}\n')
a('shared_list',1,'    val k = sl\n    for x in k {\n        sl.push(x)\n        sl.push(x)\n        sl.push(x)\n        sl.push(x)\n        sl.push(x)\n        if sl.len() > 60 {\n            break\n        }\n    }\n    sl = shared [1]\n','var sl: shared [Int] = shared [1, 2]\n')
a('map',1,'    val k = hm\n    for (a, b) in k.m {\n        hm.m.clear()\n        println("{a} {b}")\n    }\n    hm = shared M()\n','object M {\n    var m: Map[Int, Int]\n    init() {\n        self.m = Map[Int, Int]()\n        self.m.put(1, 2)\n        self.m.put(3, 4)\n    }\n}\nvar hm: shared M = shared M()\n')
a('while_break',1,'    var i = 0\n    while true {\n        val k = h\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n        if i > 1 {\n            break\n        }\n        swap()\n        i = i + 1\n    }\n')
a('two_globals',0,'    val k = h\n    for x in k.list {\n        h2.list = []\n        println("{x}")\n    }\n    h = shared G()\n    h2 = shared G()\n','var h2: shared G = shared G()\n')
a('two_globals_both',1,'    val k = h\n    val j = h2\n    for x in j.list {\n        h2.list = []\n        k.list.push(x)\n        println("{x}")\n    }\n    h = shared G()\n    h2 = shared G()\n','var h2: shared G = shared G()\n')
a('exchange',0,'    val a = h\n    val b = h2\n    h = b\n    h2 = a\n    for x in a.list {\n        h.list = []\n        println("{x}")\n    }\n    for x in b.list {\n        h2.list = []\n        println("{x}")\n    }\n','var h2: shared G = shared G()\n')
a('restore_not',0,'    val old = h\n    h = shared G()\n    val o2 = h\n    h = old\n    for x in o2.list {\n        h.list = []\n        println("{x}")\n    }\n')
a('restore_again',0,'    val old = h\n    h = shared G()\n    h = old\n    h = shared G()\n    for x in old.list {\n        h.list = []\n        println("{x}")\n    }\n')
a('made_here',1,'    val k = shared G()\n    h = k\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n')
a('restore',1,'    val old = h\n    h = shared G()\n    println("{h.list.len()}")\n    h = old\n    for x in old.list {\n        h.list = []\n        println("{x}")\n    }\n')
a('method_change',1,'    val k = h9\n    for x in k.list {\n        h9.wipe()\n        println("{x}")\n    }\n    h9 = shared Q()\n','object Q {\n    var list: [Int]\n    init() {\n        self.list = [1, 2]\n    }\n    func wipe() {\n        self.list = []\n    }\n}\nvar h9: shared Q = shared Q()\n')
a('method_after',0,'    val k = h9\n    h9 = shared Q()\n    for x in k.list {\n        h9.wipe()\n        println("{x}")\n    }\n    h9 = shared Q()\n','object Q {\n    var list: [Int]\n    init() {\n        self.list = [1, 2]\n    }\n    func wipe() {\n        self.list = []\n    }\n}\nvar h9: shared Q = shared Q()\n')
a('interface_call',1,'    val w = W(1)\n'+K+'    dow(w, k)\n'+T,'interface I {\n    readonly func wipe()\n}\nobject W impl I {\n    val n: Int\n    readonly func wipe() {\n        h.list = []\n    }\n}\nfunc dow(i: I, g: shared G) {\n    for x in g.list {\n        i.wipe()\n        println("{x}")\n    }\n}\n')
a('task_wait',0,K+'    val t = spawn("t") {\n        println("in")\n    }\n    await t\n    for x in k.list {\n        println("{x}")\n    }\n'+T)
TWO='func both(p: func() -> Void, q: func() -> Void) {\n    q()\n    p()\n}\n'
a('two_given',0,K+loop('both(func() {\n    h.list = []\n}, func() {\n    h = shared G()\n})')+T,TWO)
a('two_given_named',0,K+loop('both(hw, swap)')+T,TWO)
a('two_given_quiet',1,K+loop('both(func() {\n    h.list = []\n}, func() {\n    println("q")\n})')+T,TWO)
a('given_change_swap',1,K+loop('run(hw_swap)')+T)
a('each_change_swap',1,'    each(func(x: Int) {\n        h.list = []\n        h = shared G()\n    })\n')
a('each_change_swap_named',1,'    each(cs)\n','func cs(x: Int) {\n    h.list = []\n    h = shared G()\n}\n')
a('each_first_then_loop',0,'    e2(func(x: Int) {\n        h.list = []\n        h = shared G()\n    })\n','func e2(f: func(Int) -> Void) {\n    val k = h\n    f(1)\n    h.list.push(1)\n    for x in k.list {\n        f(x)\n    }\n}\n')
a('h_loop_change_swap',1,'    for x in h.list {\n        hw()\n        h = shared G()\n        println("{x}")\n    }\n')
a('h_loop_swap_change',1,'    for x in h.list {\n        h = shared G()\n        hw()\n        println("{x}")\n    }\n')
# What only a later turn does (the first turn is the one that is about the
# object of the copy), wherever the condition is.
CLR = 'func clear_if(c: Bool) {\n    if c {\n        h.list = []\n    }\n}\n'
NEW = '\n        h = shared G()\n    }\n'
def turns(b): return '    for i in range(2) {\n' + '\n'.join('        ' + l for l in b.split('\n')) + NEW
def held(b): return 'for x in k.list {\n' + '\n'.join('    ' + l for l in b.split('\n')) + '\n    println("{x}")\n}'
a('later_inner_range',0,K+loop('for q in range(x - 1) {\n    h.list = []\n}\nprintln("a")\nh = shared G()'))
a('first_inner_range',1,K+loop('for q in range(2) {\n    h.list = []\n}\nprintln("a")\nh = shared G()'))
a('later_inner_while',0,K+loop('var n = x - 1\nwhile n > 0 {\n    h.list = []\n    n = n - 1\n}\nh = shared G()'))
a('later_break',0,K+turns('for q in range(1) {\n    if i == 0 {\n        break\n    }\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n}'))
a('later_return_in_lambda',0,K+turns('run(func() {\n    if i == 0 {\n        return\n    }\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n})'))
a('first_in_lambda',1,K+turns('run(func() {\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n})'))
a('later_in_callee',0,K+loop('clear_if(x > 1)\nprintln("a")\nh = shared G()'),CLR)
a('same_turn_in_callee',1,'    for i in range(2) {\n        val k = h\n        for x in k.list {\n            clear_if(i == 0)\n            println("{x}")\n        }\n        h = shared G()\n    }\n',CLR)
a('later_early_return',0,K+loop('late(x)\nprintln("a")\nh = shared G()'),'func late(x: Int) {\n    if x == 1 {\n        return\n    }\n    h.list = []\n}\n')
a('later_try',0,K+turns(held('println("{tried(i).is_err()}")')),'func part(i: Int) -> Result[Int, String] {\n    if i == 0 {\n        return Result.Err("e")\n    }\n    return Result.Ok(2)\n}\nfunc tried(i: Int) -> Result[Int, String] {\n    val v = try part(i)\n    h.list = []\n    return Result.Ok(v)\n}\n')
a('later_callee_holds',0,K+turns('w(k, i)'),'func w(g: shared G, i: Int) {\n    for x in g.list {\n        if i > 0 {\n            hw()\n        }\n        println("{x}")\n    }\n}\n')
a('first_callee_holds',1,K+turns('w(k, i)'),'func w(g: shared G, i: Int) {\n    for x in g.list {\n        hw()\n        println("{x}")\n    }\n}\n')
a('later_through_param',0,K+loop('clr(h, x > 1)\nprintln("a")\nh = shared G()'),'func clr(g: shared G, c: Bool) {\n    if c {\n        g.list = []\n    }\n}\n')
a('first_through_param',1,K+loop('clr(h)\nprintln("a")\nh = shared G()'),'func clr(g: shared G) {\n    g.list = []\n}\n')
a('copy_through_param',1,K+'    for x in h.list {\n        clr(k, x > 0)\n        println("{x}")\n        h = shared G()\n    }\n','func clr(g: shared G, c: Bool) {\n    if c {\n        g.list = []\n    }\n}\n')
a('later_method',0,'    val k = h9\n    for x in k.list {\n        h9.wipe(x > 1)\n        println("{x}")\n        h9 = shared Q()\n    }\n','object Q {\n    var list: [Int]\n    init() {\n        self.list = [1, 2]\n    }\n    func wipe(c: Bool) {\n        if c {\n            self.list = []\n        }\n    }\n}\nvar h9: shared Q = shared Q()\n')
a('later_run_if',0,K+turns(held('run_if(i > 0, func() {\n    h.list = []\n})')),'func run_if(c: Bool, f: func() -> Void) {\n    if c {\n        f()\n    }\n}\n')
a('later_run_if_bound',0,K+'    val w = func() {\n        h.list = []\n    }\n'+turns(held('run_if(i > 0, w)')),'func run_if(c: Bool, f: func() -> Void) {\n    if c {\n        f()\n    }\n}\n')
a('later_given_name',0,'    each(cl)\n','func cl(x: Int) {\n    if x > 1 {\n        h.list = []\n    }\n    println("{x}")\n    h = shared G()\n}\n')
a('later_bound_lambda',0,K+loop('val w = func() {\n    if x > 1 {\n        hw()\n    }\n}\nw()\nprintln("a")\nh = shared G()'))
a('later_bound_loop',0,K+loop('val w = func() {\n    for q in range(x - 1) {\n        hw()\n    }\n}\nw()\nprintln("a")\nh = shared G()'))
a('later_given_back',0,K+turns('val j = h\nif i > 0 {\n    h = j\n    for x in k.list {\n        h.list = []\n        println("{x}")\n    }\n}'))
a('later_copy_of_the_turn',0,K+turns('val j = h\nif i > 0 {\n    for x in k.list {\n        j.list = []\n        println("{x}")\n    }\n}'))
a('same_turn_copy',1,'    for i in range(2) {\n        val j = h\n        if i > 0 {\n            for x in j.list {\n                hw()\n                println("{x}")\n            }\n        }\n        h = shared G()\n    }\n')
a('later_builtin_map',0,K+turns('val r = range_to(i).map(func(q: Int) -> Int {\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n    return q\n})\nprintln("{r.len()}")'),'func range_to(n: Int) -> [Int] {\n    var out: [Int] = []\n    for i in range(n) {\n        out.push(i)\n    }\n    return out\n}\n')
a('later_other_list',0,'    var todo: [Int] = []\n'+K+turns('for x in k.list {\n    for q in todo {\n        h.list = []\n    }\n    println("{x}")\n}\ntodo.push(1)'))
a('break_of_the_loop',1,K+turns(held('hw()')+'\nif i > 5 {\n    break\n}'))
# Where a value of the scope ends.
DE = 'object D {\n    val n: Int\n    drop {\n        h = shared G()\n    }\n}\nobject E {\n    val n: Int\n    drop {\n        h.list = []\n    }\n}\n'
a('drop_order_away',0,K+loop('ff()\nprintln("a")'),DE+'func ff() {\n    val e = E(1)\n    val d = D(1)\n    println("{d.n} {e.n}")\n}\n')
a('drop_order_here',0,K+loop('val e = E(1)\nval d = D(1)\nprintln("{d.n} {e.n}")'),DE)
a('drop_order_change_first',1,K+loop('ff()\nprintln("a")'),DE+'func ff() {\n    val d = D(1)\n    val e = E(1)\n    println("{d.n} {e.n}")\n}\n')
# The hold is in the lambda, or the lambda runs in two places.
HOLDS = '    val w = func() {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    }\n'
a('bound_holds',1,K+HOLDS+'    w()\n')
a('bound_holds_given',1,K+HOLDS+'    run(w)\n'+T)
a('bound_holds_after',0,K+HOLDS+T+'    w()\n')
a('bound_twice_in_callee',1,K+loop('f(1)'),'func f(c: Int) {\n    val w = func() {\n        h.list = []\n    }\n    if c > 5 {\n        h = shared G()\n        w()\n    } else {\n        w()\n    }\n}\n')
a('bound_twice_back',1,K+'    val w = func() {\n        h.list = []\n    }\n'+loop('h = shared G()\nw()\nh = k\nw()'))
a('elif_assigns',1,K+'    val c = 1\n    if c == 1 {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    } elif sw() {\n        println("b")\n    }\n','func sw() -> Bool {\n    h = shared G()\n    return true\n}\n')
a('elif_assigns_after',0,K+'    val c = 1\n    if c == 2 {\n        println("b")\n    } elif sw() {\n        for x in k.list {\n            hw()\n            println("{x}")\n        }\n    }\n','func sw() -> Bool {\n    h = shared G()\n    return true\n}\n')
# A block that runs at once, and a value that ends with its scope.
EO = 'object E {\n    val n: Int\n    drop {\n        h.list = []\n    }\n}\n'
a('drop_temporary',1,K+loop('println("{E(1).n}")\nprintln("a")\nh = shared G()'),EO)
a('drop_replaced',1,K+loop('var e = E(1)\ne = E(2)\nprintln("{e.n}")\nh = shared G()'),EO)
a('drop_at_scope_end',0,K+loop('val e = E(1)\nprintln("{e.n}")\nh = shared G()'),EO)
a('drop_temporary_in_callee',1,K+loop('ff()\nprintln("a")'),EO+'func ff() {\n    println("{E(1).n}")\n    h = shared G()\n}\n')
a('copy_block',1,'    val c = C(1)\n'+K+loop('val d = c.copy()\nprintln("{d.n}")\nh = shared G()'),'object C {\n    val n: Int\n    copy {\n        h.list = []\n    }\n}\n')
a('condition_outside',1,K+'    if k.list.len() > 0 {\n        for i in range(1) {\n            val j = h\n            for x in j.list {\n                k.list = []\n                println("{x}")\n            }\n            h = shared G()\n        }\n    }\n')
a('inner_loop_counted',1,'    val n = 2\n    for q in range(1) {\n        val j = h\n        for i in range(n) {\n            for x in j.list {\n                hw()\n                println("{x}")\n            }\n            h = shared G()\n        }\n    }\n')
a('later_filled_list',0,K+turns(held('drain()')+'\ngl.push(1)'),'var gl: [Int] = []\nfunc drain() {\n    for q in gl {\n        h.list = []\n        println("d{q}")\n    }\n}\n')
a('later_filled_by_callee',0,K+turns(held('for q in gl {\n    h.list = []\n    println("d{q}")\n}')+'\nfill_up()'),'var gl: [Int] = []\nfunc fill_up() {\n    gl.push(1)\n}\n')
a('later_filled_behind_handle',0,K+turns(held('for q in b.xs {\n    hw()\n    println("d{q}")\n}')+'\nfill_b()'),'object B {\n    var xs: [Int]\n    init() {\n        self.xs = []\n    }\n}\nvar b: shared B = shared B()\nfunc fill_b() {\n    b.xs.push(1)\n}\n')
a('later_before_sure_after',0,K+loop('f(x > 1)'),'func f(c: Bool) {\n    if c {\n        h.list = []\n    }\n    h = shared G()\n    h.list = []\n}\n')
a('later_callee_loop',0,K+turns('eif(i > 0, func(x: Int) {\n    k.list = []\n    println("{x}")\n})'),'func eif(c: Bool, f: func(Int) -> Void) {\n    if c {\n        for x in h.list {\n            f(x)\n        }\n    }\n}\n')
a('later_callee_loop_copy',0,K+turns('eif(i > 0, func(x: Int) {\n    k.list = []\n    println("{x}")\n})'),'func eif(c: Bool, f: func(Int) -> Void) {\n    if c {\n        val j = h\n        for x in j.list {\n            f(x)\n        }\n    }\n}\n')
a('first_callee_loop',1,K+turns('eif(func(x: Int) {\n    k.list = []\n    println("{x}")\n})'),'func eif(f: func(Int) -> Void) {\n    for x in h.list {\n        f(x)\n    }\n}\n')
# Many functions that hand on what they are given: an answer in good time.
RING = ''.join('func m%d(f: func() -> Void, n: Int) {\n    if n > 0 {\n%s        f()\n    }\n}\n' % (i, ''.join('        m%d(f, n - 1)\n' % j for j in range(14) if j != i)) for i in range(14))
a('later_in_a_ring',0,K+turns('m0(func() {\n    for x in k.list {\n        hw()\n        println("{x}")\n    }\n}, i)'),RING)

# Accepted, and stopped when run: the cause of each is not the copy.
KNOWN = {
    'bound_twice_in_callee': 'the function assigns the global in the loop and makes the change under a condition',
    'drop_order_change_first': 'two values of one scope end in the reverse of the order they are made in',
    'h_loop_swap_change': 'the assignment ends the object whose list the loop is over (#4180)',
    'method_loop': 'the list is held through `self` of the method',
    'interface_call': 'the change is made by a method of an interface',
    'made_here': 'the local is not a copy of the global: `h = k` gave it to the global',
}

HEAD='''object G {
    var list: [Int]
    init() {
        self.list = [1, 2]
    }
}
var h: shared G = shared G()
func run(f: func() -> Void) {
    f()
}
func twice(f: func() -> Void) {
    f()
    f()
}
func run_if(c: Bool, f: func() -> Void) {
    if c {
        f()
    }
}
func clear_if(c: Bool) {
    if c {
        h.list = [1, 2]
    }
}
func under(f: func() -> Void) {
    val kk = h
    for x in kk.list {
        f()
    }
}
func under_g(g: shared G, f: func() -> Void) {
    for x in g.list {
        f()
    }
}
'''
class Program:
    # `later`: with conditions that hold in the second turn of a loop and not in
    # the first, never one and its contrary, so that every statement runs once
    # a loop has had two turns.
    def __init__(s, seed, later):
        s.r=random.Random(seed); s.n=0; s.later=later; s.turn=[]; s.leave=[]
    def new(s,p): s.n+=1; return f'{p}{s.n}'
    def block(s,ind,depth,ks,ws,size,infn,lam):
        out=[]; ks=list(ks); ws=list(ws)
        for _ in range(s.r.randint(1,size)): out+=s.stmt(ind,depth,ks,ws,infn,lam)
        return out
    # The body of a lambda: what leaves it is a `return`.
    def nested(s, ind, depth, ks, ws, size, infn):
        was=s.leave
        s.leave=['return']*len(was)
        out=s.block(ind,depth,ks,ws,size,infn,True)
        s.leave=was
        return out
    def stmt(s,ind,depth,ks,ws,infn,lam):
        r=s.r; I='    '*ind
        c=['swap','chg','copy','call']
        if ks: c+=['loopk']*3+['chgk','back','callg']
        if ws: c+=['w','rw']
        if depth<3 and r.random()<.3: c+=['looph']
        if depth<3: c+=['lam','range','mk','under']
        if s.turn: c+=['later','later','leave','clearif','callif']
        k=r.choice(c)
        if k=='swap': return [I+'h = shared G()']
        if k=='chg': return [I+'h.list = [1, 2]']
        if k=='copy':
            v=s.new('k'); ks.append(v); return [I+f'val {v} = h']
        if k=='call':
            return [I+f'{r.choice(infn)}()'] if infn else [I+'h.list = [1, 2]']
        if k=='callg':
            g=[f for f in s.gf if f in s.vis]
            return [I+f'{r.choice(g)}({r.choice(ks)})'] if g else [I+'h = shared G()']
        if k=='chgk': return [I+f'{r.choice(ks)}.list = [1, 2]']
        if k=='back': return [I+f'h = {r.choice(ks)}']
        if k in('loopk','looph'):
            if depth>=3: return [I+'h.list = [1, 2]']
            v=s.new('x'); o=r.choice(ks) if k=='loopk' else 'h'
            b=s.block(ind+1,depth+1,ks,ws,3,infn,lam)
            return [I+f'for {v} in {o}.list {{']+b+[I+f'    println("{{{v}}}")',I+'}']
        if k=='range':
            v=s.new('i')
            if s.later: s.turn.append(v); s.leave.append('continue')
            b=s.block(ind+1,depth+1,ks,ws,3,infn,lam)
            if s.later: s.turn.pop(); s.leave.pop()
            return [I+f'for {v} in range(2) {{']+b+[I+f'    println("{{{v}}}")',I+'}']
        if k=='later':
            if depth>=3: return [I+f'if {r.choice(s.turn)} > 0 {{', I+'    h.list = [1, 2]', I+'}']
            return [I+f'if {r.choice(s.turn)} > 0 {{']+s.block(ind+1,depth+1,ks,ws,2,infn,lam)+[I+'}']
        if k=='leave': return [I+f'if {s.turn[-1]} == 0 {{', I+f'    {s.leave[-1]}', I+'}']
        if k=='clearif': return [I+f'clear_if({r.choice(s.turn)} > 0)']
        if k=='callif':
            t=r.choice(s.turn)
            return [I+f'run_if({t} > 0, func() {{']+s.nested(ind+1,depth+1,ks,ws,2,infn)+[I+'})']
        if k=='lam':
            b=s.nested(ind+1,depth+1,ks,ws,3,infn)
            return [I+f'{r.choice(["run","twice"])}(func() {{']+b+[I+'})']
        if k=='under':
            b=s.nested(ind+1,depth+1,ks,ws,2,infn)
            w='under(' if not ks or r.random()<.6 else f'under_g({r.choice(ks)}, '
            return [I+w+'func() {']+b+[I+'})']
        if k=='mk':
            v=s.new('w'); b=s.nested(ind+1,depth+1,ks,ws,3,infn); ws.append(v)
            return [I+f'val {v} = func() {{']+b+[I+'}',I+f'{v}()']
        if k=='w': return [I+f'{r.choice(ws)}()']
        if k=='rw': return [I+f'run({r.choice(ws)})']
    def make(s):
        s.gf=[]; s.vis=[]; t=''; plain=[]
        for i in range(s.r.randint(1,4)):
            g=s.r.random()<.4; n=f'f{i}'
            b=s.block(1,1,['g'] if g else [],[],3,plain,False)
            t+=f'func {n}({"g: shared G" if g else ""}) {{\n'+'\n'.join(b)+'\n}\n'
            if g: s.gf.append(n)
            else: plain.append(n)
            s.vis.append(n)
        if s.later:
            # One loop whose turns end with the assignment: few statements,
            # so that what a later turn does is not hidden by another stop.
            s.turn, s.leave = ['i0'], ['continue']
            s.gf, s.vis = [], []
            t = ''
            b = ['    val k0 = h', '    for i0 in range(2) {']
            b += s.block(2, 1, ['k0'], [], 2, [], False)
            b += ['        for y in k0.list {'] + s.block(3, 2, ['k0'], [], 2, [], False)
            b += ['            println("{y}")', '        }', '        h = shared G()', '    }']
            return HEAD+'func main() {\n'+'\n'.join(b)+'\n}\n'
        b=s.block(1,0,[],[],6,plain,False)
        b+=['    '+f+('(shared G())' if f in s.gf else '()') for f in s.vis]
        return HEAD+t+'func main() {\n'+'\n'.join(b)+'\n}\n'

def check(ironc, mode, f):
    p = subprocess.run([ironc, 'check', '--no-cache', f'--borrow-check={mode}', f],
                       capture_output=True, text=True)
    o = p.stdout + p.stderr
    if p.returncode == 0:
        return 'ok'
    codes = sorted({w[:5] for w in o.split('error[')[1:]})
    return '+'.join(codes) if codes else 'ERR ' + o[:300]


def runs(ironc, f):
    exe = f[:-5] + '.out'
    p = subprocess.run([ironc, 'build', '--borrow-check=off', f, '-o', exe],
                       capture_output=True, text=True)
    if p.returncode:
        return 'no build: ' + (p.stdout + p.stderr)[:400]
    try:
        q = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return 'time limit'
    finally:
        os.remove(exe)
    if q.returncode == 0:
        return 'runs'
    # (A loop over a map that lost its entries stops at the entry it reads.)
    stop = 'list changed' in q.stderr or 'key not found in map' in q.stderr
    return 'stops' if stop else f'exit {q.returncode}: {q.stderr[:200]}'


def cell(job):
    ironc, work, n = job
    extra, body, stops = S[n]
    f = os.path.join(work, n + '.iron')
    with open(f, 'w') as o:
        o.write(PRE + extra + 'func main() {\n' + body + '}\n')
    got = [check(ironc, m, f) for m in ('off', 'on', 'strict')]
    ran = runs(ironc, f)
    want = 'E0377' if stops and n not in KNOWN else 'ok'
    bad = []
    if ran != ('stops' if stops else 'runs'):
        bad.append('the program: ' + ran)
    if got != ['ok', want, want]:
        bad.append('KNOWN is stale' if n in KNOWN and got[1:] == ['E0377'] * 2 else f'want {want}')
    return n, ran, got, bad


def drawn(job):
    ironc, work, seed, later = job
    f = os.path.join(work, f'random_{seed}.iron')
    with open(f, 'w') as o:
        o.write(Program(seed, later).make())
    return seed, check(ironc, 'on', f), runs(ironc, f)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=2)
    ap.add_argument('--random', nargs=2, type=int, metavar=('A', 'B'))
    ap.add_argument('--gap-limit', type=float, default=0.10)
    ap.add_argument('--later', action='store_true')
    ap.add_argument('--only', default='')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    fails = 0
    with cf.ThreadPoolExecutor(a.j) as ex:
        if a.random:
            count = collections.Counter()
            for seed, got, ran in ex.map(drawn, [(ironc, work, s, a.later) for s in range(*a.random)]):
                count[got, ran] += 1
                if got not in ('ok', 'E0377') or ran not in ('runs', 'stops') or (got, ran) == ('E0377', 'runs'):
                    fails += 1
                    print(f'FAIL random_{seed}: {got}, the program: {ran}')
            for (got, ran), n in sorted(count.items()):
                print(f'  {got:6} {ran:6} {n}')
            total = sum(count.values())
            gap = count['ok', 'stops']
            if gap > a.gap_limit * total:
                fails += 1
                print(f'FAIL accepted and stopped: {gap} of {total}, more than {a.gap_limit:.0%}')
            if not count['E0377', 'stops'] or not count['ok', 'runs']:
                fails += 1
                print('FAIL the programs do not reach both verdicts')
        else:
            names = a.only.split(',') if a.only else list(S)
            for n, ran, got, bad in ex.map(cell, [(ironc, work, n) for n in names]):
                if bad:
                    fails += 1
                    print(f'FAIL {n}: {"; ".join(bad)} (off/on/strict {got})')
                elif a.v:
                    print(f'  {n:28} {ran:6} {got[1]}')
            print(f'{len(names)} shapes, {sum(n in KNOWN for n in names)} known gaps')
    print('global_handle_copy_matrix ' + (f'{fails} FAILED' if fails else 'OK'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
