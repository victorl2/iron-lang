#!/usr/bin/env python3
"""A function that frees the `Box` its receiver or its `var` parameter lies in
(#4368).

The caller gave it an address in the cell of the `Box`, and nothing holds the
`Box` for the length of the call. Where the function uses the address after the
`Box` is gone, the program stops with a message. Where it does not (the `Box`
ends last, what is still needed was read before, another `Box` was replaced),
the program runs and gives what is written here.

The cells are the ways to reach the place (WAYS) by what frees the `Box`
(FREES) by what the function does next (THEN), and single programs (ALONE).
One program holds every cell and is built once, with the borrow checker off
(with it on, an unchecked pointer is E0374). Each cell runs under valgrind.

    matrix.py IRONC [-j N] [--only TEXT] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")
STOP = "iron: a Box was freed while a pointer into it is in use"

# What frees the box `g`, with the name of the object a method is called on.
FREES = {
    "replace": "g = Box[Node](Node(8))",
    "free": "g.free()",
    "helper": "swap()",
    "closure": "hook()",
    "interface": "doer.go()",
    "task": "val h = spawn(\"s\") { swap() }\n        await h",
    "drop_block": "ender = Ender(2)",
    "through_var": "wipe(g)",
    "two_deep": "swap_deep(3)",
    "other": "other = Box[Node](Node(8))",        # not the box of the place
    "nothing": "if g.is_null() { swap() }",
}
HARMLESS = {"other", "nothing"}

# What a method of Node does before (B) and after (A) the free, and whether it
# uses the receiver afterwards. The box holds Node(3).
THEN = {
    "write": ("", "self.k += 1\n        return self.k", True, "4"),
    "read": ("", "return self.k", True, "3"),
    "read_text": ("", "return self.s.len()", True, "1"),
    "push": ("", "self.xs.push(1)\n        return self.xs.len()", True, "2"),
    "count": ("", "return self.xs.len()", True, "1"),
    "loop": ("", "var t = 0\n        for x in self.xs { t += x }\n        return t", True, "3"),
    "method": ("", "return self.more(1)", True, "4"),
    "readonly": ("", "return self.seen()", True, "3"),
    "part": ("", "return self.p.add(1)", True, "4"),
    "lend_var": ("", "return bump(self.k)", True, "4"),
    "lend_list": ("", "return total(self.xs)", True, "3"),
    "print": ("", "val t = \"{self.k}{self.s}\"\n        return t.len()", True, "2"),
    "match": ("", "match self.c {\n            Hue.One(v) -> { return v }\n            Hue.Two -> { return 0 }\n        }\n        return 9",
              True, "3"),
    "assign_text": ("", "self.s = \"ab\" + self.s\n        return self.s.len()", True, "3"),
    "optional": ("", "if self.o != null { return 7 }\n        return 8", True, "7"),
    "branch_used": ("", "if n > 0 { return self.k }\n        return 9", True, "3"),
    "branch_not": ("", "if n < 0 { return self.k }\n        return 9", False, "9"),
    "last": ("", "return 9", False, "9"),
    "read_before": ("val had = self.k\n        ", "return had + 1", False, "4"),
    "text_before": ("val had = self.s\n        ", "return had.len()", False, "1"),
    "object_before": ("val had = self.p\n        ", "return had.k", False, "3"),
    "enum_before": ("val had = self.c\n        ", "match had {\n            Hue.One(v) -> { return v }\n            Hue.Two -> { return 0 }\n        }\n        return 9",
                    False, "3"),
    "optional_before": ("val had = self.o\n        ", "if had != null { return had }\n        return 8", False, "3"),
    "array_before": ("val had = self.a\n        ", "return had[1].k", False, "3"),
    "self_before": ("val had = self.copy()\n        ", "return had.k + had.xs[0]", False, "6"),
    "list_before": ("val had = self.xs.copy()\n        ", "return had.len() + had[0]", False, "4"),
    "view": ("val b = self.s.bytes()\n        ", "return Int(b[0])", True, "51"),
    "view_before": ("val b = self.s.bytes()\n        val had = Int(b[0])\n        ", "return had", False, "51"),
    "lambda_made_after": ("", "val ys = [1, 2].map(func(x: Int) -> Int { return x + self.k })\n        return ys[0]", True, "4"),
}

HEAD = """
import os
import atomic
object Plain {
    var k: Int
    init(k: Int) { self.k = k }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
}
enum Hue {
    One(Int),
    Two,
}
interface Doer { func go() -> Void }
object Swapper impl Doer {
    var n: Int
    init(n: Int) { self.n = n }
    func go() -> Void { swap() }
}
object Ender {
    var n: Int
    init(n: Int) { self.n = n }
    drop { if self.n == 1 { swap() } }
}
object Node {
    var k: Int
    var s: String
    var xs: [Int]
    var p: Plain
    var c: Hue
    var o: Int?
    var a: [Plain; 2]
    var b: [Plain; <=4]
    init(k: Int) {
        self.k = k
        self.s = "{k}"
        self.xs = [k]
        self.p = Plain(k)
        self.c = Hue.One(k)
        self.o = k
        self.a = [Plain(k), Plain(k)]
        self.b = [Plain(k)]
    }
    func more(n: Int) -> Int {
        self.k += n
        return self.k
    }
    readonly func seen() -> Int { return self.k }
    func narrowed_40() -> Int {
        if self.o != null { return f40(self.o) }
        return 0
    }
    func narrowed_41() -> Int {
        if self.o != null { return f41(self.o) }
        return 0
    }
    func narrowed_42() -> Int {
        if self.o != null { return f42(self.o) }
        return 0
    }
METHODS
}
var g = Box[Node](Node(3))
var other = Box[Node](Node(5))
var ender = Ender(1)
var hook: func() -> Void = func() { swap() }
var doer: Doer = Swapper(1)
func swap() { g = Box[Node](Node(8)) }
func swap_deep(n: Int) { if n == 0 { swap() } else { swap_deep(n - 1) } }
func wipe(var b: Box[Node]) { b.free() }
func bump(var n: Int) -> Int {
    n += 1
    return n
}
func total(xs: [Int]) -> Int {
    var t = 0
    for x in xs { t += x }
    return t
}
"""

# A program of its own: declarations, the body of a function that returns what
# is printed, and what is expected (STOP or the text).
ALONE = {
    "var_number": ("func f1(var n: Int) -> Int {\n    swap()\n    n += 1\n    return n\n}", "return f1(g.unwrap().k)", STOP),
    "var_number_last": ("func f2(var n: Int) -> Int {\n    n += 1\n    val r = n\n    swap()\n    return r\n}",
                        "return f2(g.unwrap().k)", "4"),
    "var_number_local": ("func f3(var n: Int) -> Int {\n    swap()\n    n += 1\n    return n\n}", "var n = 1\n    return f3(n)", "2"),
    "var_text": ("func f4(var s: String) -> Int {\n    swap()\n    s = s + \"abc\"\n    return s.len()\n}",
                 "return f4(g.unwrap().s)", STOP),
    "var_list": ("func f5(var xs: [Int]) -> Int {\n    swap()\n    xs.push(4)\n    return xs.len()\n}",
                 "return f5(g.unwrap().xs)", STOP),
    "var_list_read": ("func f6(var xs: [Int]) -> Int {\n    swap()\n    return xs[0]\n}", "return f6(g.unwrap().xs)", STOP),
    "var_object": ("func f7(var p: Plain) -> Int {\n    swap()\n    return p.add(1)\n}", "return f7(g.unwrap().p)", STOP),
    "var_object_whole": ("func f8(var p: Plain) -> Int {\n    swap()\n    p = Plain(1)\n    return 1\n}",
                         "return f8(g.unwrap().p)", STOP),
    "var_optional": ("func f9(var o: Int?) -> Int {\n    swap()\n    o = null\n    return 1\n}", "return f9(g.unwrap().o)", STOP),
    "var_enum": ("func f10(var c: Hue) -> Int {\n    swap()\n    c = Hue.Two\n    return 1\n}", "return f10(g.unwrap().c)", STOP),
    "var_array": ("func f12(var a: [Plain; 2]) -> Int {\n    swap()\n    a[1].k = 4\n    return a[1].k\n}",
                  "return f12(g.unwrap().a)", STOP),
    "var_bounded": ("func f13(var b: [Plain; <=4]) -> Int {\n    swap()\n    b.push(Plain(2))\n    return b.len()\n}",
                    "return f13(g.unwrap().b)", STOP),
    "var_second": ("func f14(a: Int, var n: Int) -> Int {\n    swap()\n    n += a\n    return n\n}",
                   "return f14(2, g.unwrap().k)", STOP),
    "var_handed_on": ("func f15(var n: Int) -> Int { return f15b(n) + 1 }\n"
                      "func f15b(var n: Int) -> Int {\n    swap()\n    n += 1\n    return n\n}", "return f15(g.unwrap().k)", STOP),
    "var_handed_on_used_above": ("func f16(var n: Int) -> Int {\n    val r = f16b(n)\n    n += 1\n    return n + r\n}\n"
                                 "func f16b(var n: Int) -> Int {\n    n += 1\n    swap()\n    return 1\n}",
                                 "return f16(g.unwrap().k)", STOP),
    "var_handed_on_last": ("func f17(var n: Int) -> Int { return f17b(n) + 1 }\n"
                           "func f17b(var n: Int) -> Int {\n    n += 1\n    swap()\n    return 1\n}",
                           "return f17(g.unwrap().k)", "2"),
    "part": ("extend_part", "return g.unwrap().p.swapped(1)", STOP),
    "array_element": ("", "return g.unwrap().a[1].swapped(1)", STOP),
    "bounded_element": ("", "return g.unwrap().b[0].swapped(1)", STOP),
    "named_pointer": ("", "val p = g.unwrap()\n    return p.m_replace_write(1)", STOP),
    "named_pointer_last": ("", "val p = g.unwrap()\n    return p.m_replace_last(1)", "9"),
    "in_a_list": ("object Row {\n    var k: Int\n    init(k: Int) { self.k = k }\n    func go() -> Int {\n        rows.clear()\n"
                  "        return self.k\n    }\n}\nvar rows: [Box[Row]] = []",
                  "rows.push(Box[Row](Row(3)))\n    return rows[0].unwrap().go()", STOP),
    "in_a_map": ("object Cell {\n    var k: Int\n    init(k: Int) { self.k = k }\n    func go() -> Int {\n        cells.clear()\n"
                 "        return self.k\n    }\n}\nvar cells: Map[Int, Box[Cell]] = Map()",
                 "cells.put(1, Box[Cell](Cell(3)))\n    return cells.get(1).unwrap().go()", None),
    "in_a_field": ("object Leaf {\n    var k: Int\n    init(k: Int) { self.k = k }\n    func go() -> Int {\n"
                   "        hold = Hold(2)\n        return self.k\n    }\n}\n"
                   "nocopy object Hold {\n    var b: Box[Leaf]\n    init(k: Int) { self.b = Box[Leaf](Leaf(k)) }\n}\nvar hold = Hold(1)",
                   "return hold.b.unwrap().go()", STOP),
    "box_in_a_box": ("object Deep {\n    var k: Int\n    init(k: Int) { self.k = k }\n    func go() -> Int {\n"
                     "        bb = Box[Box[Deep]](Box[Deep](Deep(2)))\n        return self.k\n    }\n}\n"
                     "var bb = Box[Box[Deep]](Box[Deep](Deep(1)))", "return bb.unwrap().unwrap().go()", STOP),
    "interface_small": ("interface Shape { func go() -> Int }\nobject Dot impl Shape {\n    var k: Int\n    init(k: Int) { self.k = k }\n"
                        "    func go() -> Int {\n        shape = Box[Shape](Dot(2))\n        self.k += 1\n        return self.k\n    }\n}\n"
                        "var shape = Box[Shape](Dot(1))", "return shape.unwrap().go()", None),
    "interface_large": ("interface Big { func go() -> Int }\nobject Wide impl Big {\n    var k: [Int; 10]\n"
                        "    init(k: Int) { self.k = [k, k, k, k, k, k, k, k, k, k] }\n    func go() -> Int {\n        big = Box[Big](Wide(2))\n"
                        "        self.k[3] += 1\n        return self.k[3]\n    }\n}\nvar big = Box[Big](Wide(1))",
                        "return big.unwrap().go()", None),
    "var_interface": ("interface Able { func add(n: Int) -> Int }\nobject Unit impl Able {\n    var k: Int\n    init(k: Int) { self.k = k }\n"
                      "    func add(n: Int) -> Int {\n        self.k += n\n        return self.k\n    }\n}\n"
                      "object Two {\n    var u: Unit\n    init(k: Int) { self.u = Unit(k) }\n}\nvar unit = Box[Two](Two(1))\nfunc use_able(var a: Able) -> Int {\n    unit = Box[Two](Two(5))\n    return a.add(1)\n}",
                      "return use_able(unit.unwrap().u)", STOP),
    "var_interface_last": ("func use_able_last(var a: Able) -> Int {\n    val r = a.add(1)\n    unit = Box[Two](Two(5))\n    return r\n}",
                           "return use_able_last(unit.unwrap().u)", "2"),
    "array_element_last": ("", "return g.unwrap().a[1].swapped_last(1)", "4"),
    "bounded_element_last": ("", "return g.unwrap().b[0].swapped_last(1)", "4"),
    "bounded_element_task": ("", "return g.unwrap().b[0].swapped_by_task(1)", STOP),
    "bounded_element_task_last": ("", "return g.unwrap().b[0].swapped_by_task_last(1)", "4"),
    "narrowed": ("func f40(var n: Int) -> Int {\n    swap()\n    n += 1\n    return n\n}",
                 "return g.unwrap().narrowed_40()", STOP),
    "narrowed_last": ("func f41(var n: Int) -> Int {\n    n += 1\n    swap()\n    return 1\n}",
                      "return g.unwrap().narrowed_41()", "1"),
    "narrowed_task_last": ("func f42(var n: Int) -> Int {\n    n += 1\n    val h = spawn(\"s\") { swap() }\n    await h\n    return 1\n}",
                           "return g.unwrap().narrowed_42()", "1"),
    "operand_object": ("func two(p: Plain, n: Int) -> Int { return p.k + n }\nfunc f50(var p: Plain) -> Int { return two(p, swapped_7()) }",
                       "return f50(g.unwrap().p)", "10"),
    "operand_by_address": ("func raise(var n: Int, by: Int) -> Int {\n    n += by\n    return n\n}\nfunc f51(var n: Int) -> Int { return raise(n, swapped_7()) }",
                           "return f51(g.unwrap().k)", STOP),
    "operand_element": ("func f52(var a: [Plain; 2]) -> Int { return a[swapped_7() - 6].k }", "return f52(g.unwrap().a)", STOP),
    "loop_over_array_part": ("func f53(var a: [Plain; 2]) -> Int {\n    var t = 0\n    for x in a {\n        t += x.k\n        if t == 6 { swap() }\n    }\n    return t\n}",
                             "return f53(g.unwrap().a)", "6"),
    "task_then_branches": ("func f54(var n: Int, m: Int) -> Int {\n    val a = Channel[Int](2)\n    val h = spawn(\"s\") {\n        swap()\n        a.send(1)\n    }\n"
                           "    if m > 0 { print(\"\") }\n    a.recv()\n    if m > 1 { print(\"\") }\n    await h\n    return n\n}", "return f54(g.unwrap().k, 1)", STOP),
    "task_by_atomic": ("func f55(var n: Int) -> Int {\n    val done = AtomicInt.new(0)\n    val h = spawn(\"s\") {\n        swap()\n        done.set(1)\n    }\n"
                       "    while done.get() == 0 { }\n    val r = n\n    await h\n    return r\n}", "return f55(g.unwrap().k)", STOP),
    "lambda_after": ("object Num {\n    var k: Int\n    init(k: Int) { self.k = k }\n    func go() -> Int {\n"
                     "        val f = func() -> Int { return self.k }\n        nswap()\n        return f()\n    }\n"
                     "    func early() -> Int {\n        val f = func() -> Int { return self.k }\n        val r = f()\n        nswap()\n        return r\n    }\n"
                     "    func inside() -> Int {\n        val f = func() -> Int {\n            nswap()\n            return self.k\n        }\n        return f()\n    }\n"
                     "    func each() -> Int {\n        [1, 2].forEach(func(x: Int) {\n            nswap()\n            self.k += x\n        })\n        return 1\n    }\n"
                     "    func in_task() -> Int {\n        val h = spawn(\"s\") {\n            nswap()\n            print(\"{self.k}\")\n        }\n        await h\n        return 1\n    }\n}\n"
                     "var nb = Box[Num](Num(3))\nfunc nswap() { nb = Box[Num](Num(8)) }", "return nb.unwrap().go()", STOP),
    "lambda_run_by_another": ("object Run {\n    var k: Int\n    init(k: Int) { self.k = k }\n"
                              "    func given() -> Int { return late(func() -> Int { return self.k }) }\n"
                              "    func rounds() -> Int {\n        [1, 2, 3].forEach(func(x: Int) {\n            self.k += x\n"
                              "            if x == 1 { rswap() }\n        })\n        return 1\n    }\n"
                              "    func last_round() -> Int {\n        [1, 2, 3].forEach(func(x: Int) {\n            self.k += x\n"
                              "            if x == 3 { rswap() }\n        })\n        return 1\n    }\n"
                              "    func replaced() -> Int {\n        var f = func() -> Int { return self.k }\n        val a = f()\n"
                              "        f = func() -> Int { return 1 }\n        rswap()\n        return f() + a\n    }\n"
                              "    func nested() -> Int {\n        val f = func() -> Int {\n            val h = func() -> Int { return self.k }\n"
                              "            return late(h)\n        }\n        return f()\n    }\n"
                              "    func awaited() -> Int {\n        val f = func() -> Int { return self.k }\n        rswap()\n"
                              "        val t = spawn(\"a\") { return f() }\n        return await t\n    }\n}\n"
                              "var rb = Box[Run](Run(3))\nfunc rswap() { rb = Box[Run](Run(8)) }\n"
                              "func late(f: func() -> Int) -> Int {\n    rswap()\n    return f()\n}\n"
                              "func late_v(f: func() -> Void) {\n    swap()\n    f()\n}", "return rb.unwrap().given()", STOP),
    "lambda_rounds": ("", "return rb.unwrap().rounds()", STOP),
    "lambda_last_round": ("", "return rb.unwrap().last_round()", "1"),
    "lambda_replaced": ("", "return rb.unwrap().replaced()", "4"),
    "lambda_nested": ("", "return rb.unwrap().nested()", STOP),
    "lambda_in_task": ("", "return rb.unwrap().awaited()", STOP),
    "lambda_var_run_by_another": ("func f57(var n: Int) -> Int {\n    late_v(func() { n += 1 })\n    return 1\n}",
                                  "return f57(g.unwrap().k)", STOP),
    "task_runs_late": ("func f62(var n: Int) -> Int {\n    val a = Channel[Int](2)\n    val h = spawn(\"s\") {\n"
                       "        a.recv()\n        print(\"{n}\")\n    }\n    swap()\n    a.send(1)\n    await h\n    return 1\n}",
                       "return f62(g.unwrap().k)", STOP),
    "task_runs_first": ("func f63(var n: Int) -> Int {\n    val h = spawn(\"s\") { return n }\n    val r = await h\n    swap()\n    return r\n}",
                        "return f63(g.unwrap().k)", "3"),
    "view_in_lambda": ("func f64(var s: String) -> Int {\n    val b = s.bytes()\n    return late_g(func() -> Int { return Int(b[0]) })\n}\n"
                       "func late_g(f: func() -> Int) -> Int {\n    swap()\n    return f()\n}", "return f64(g.unwrap().s)", STOP),
    "view_in_task": ("func f65(var s: String) -> Int {\n    val b = s.bytes()\n    swap()\n    val h = spawn(\"s\") { return Int(b[0]) }\n"
                     "    return await h\n}", "return f65(g.unwrap().s)", STOP),
    "view_in_task_before": ("func f68(var s: String) -> Int {\n    val b = s.bytes()\n    val h = spawn(\"s\") { return Int(b[0]) }\n"
                            "    val r = await h\n    swap()\n    return r\n}", "return f68(g.unwrap().s)", "51"),
    "view_length": ("func f69(var s: String) -> Int {\n    val b = s.bytes()\n    swap()\n    return b.len()\n}", "return f69(g.unwrap().s)", "1"),
    "view_of_another_at_k": ("func f70(var n: Int) -> Int {\n    val z = [1, 2, 3, 4, 5, 6]\n    val b = z.view().slice(n, 5)\n    swap()\n"
                             "    return b[0]\n}", "return f70(g.unwrap().k)", "4"),
    "view_assigned_again": ("func f71(var s: String) -> Int {\n    var b = s.bytes()\n    val q = Int(b[0])\n    swap()\n    b = \"a\".bytes()\n"
                            "    return q + Int(b[0])\n}", "return f71(g.unwrap().s)", "148"),
    "view_of_itself": ("func f72(var s: String) -> Int {\n    var b = s.bytes()\n    b = b.slice(0, 1)\n    swap()\n    return Int(b[0])\n}",
                       "return f72(g.unwrap().s)", STOP),
    "lambda_of_two": ("func f66(var n: Int, var m: Int) -> Int {\n    return late_g(func() -> Int { return n + m })\n}",
                      "var one = 1\n    return f66(one, g.unwrap().k)", STOP),
    "lambda_of_the_other": ("func f67(var n: Int, var m: Int) -> Int {\n    val a = m\n    return late_g(func() -> Int { return n + a })\n}",
                            "var one = 1\n    return f67(one, g.unwrap().k)", "4"),
    "view_of_array": ("func f58(var a: [Int; 4]) -> Int {\n    val b = a.view()\n    vswap()\n    return b.len() + b[0]\n}\n"
                      "object Flat {\n    var m: [Int; 4]\n    var b: [Int; <=4]\n    init(k: Int) {\n        self.m = [k, k, k, k]\n"
                      "        self.b = [k, k, k]\n    }\n}\nvar fb = Box[Flat](Flat(1))\nfunc vswap() { fb = Box[Flat](Flat(5)) }",
                      "return f58(fb.unwrap().m)", STOP),
    "view_of_bounded": ("func f59(var a: [Int; <=4]) -> Int {\n    val b = a.view()\n    vswap()\n    return b.len() + b[0]\n}",
                        "return f59(fb.unwrap().b)", STOP),
    "view_of_text": ("func f60(var s: String) -> Int {\n    val b = s.bytes()\n    swap()\n    return Int(b[0])\n}", "return f60(g.unwrap().s)", STOP),
    "view_passed": ("func vsum(b: Bytes, n: Int) -> Int { return Int(b[0]) + n }\n"
                    "func f61(var s: String) -> Int { return vsum(s.bytes(), swapped_7()) }", "return f61(g.unwrap().s)", STOP),
    "lambda_called_before": ("", "return nb.unwrap().early()", "3"),
    "lambda_frees": ("", "return nb.unwrap().inside()", STOP),
    "lambda_given_to_a_method": ("", "return nb.unwrap().each()", STOP),
    "task_body": ("", "return nb.unwrap().in_task()", STOP),
    "lambda_changes_var": ("func f56(var n: Int) -> Int {\n    [1, 2].forEach(func(x: Int) {\n        swap()\n        n += x\n    })\n    return 1\n}",
                           "return f56(g.unwrap().k)", STOP),
    "generic": ("object Pair[T] {\n    var a: T\n    var k: Int\n    init(a: T, k: Int) {\n        self.a = a\n        self.k = k\n    }\n"
                "    func go() -> Int {\n        pair = Box[Pair[Int]](Pair[Int](4, 4))\n        self.k += 1\n        return self.k\n    }\n}\n"
                "var pair = Box[Pair[Int]](Pair[Int](1, 1))", "return pair.unwrap().go()", STOP),
    "loop_second_round": ("func f20(var n: Int) -> Int {\n    for i in range(3) {\n        n += 1\n        if i == 1 { swap() }\n    }\n    return 1\n}",
                          "return f20(g.unwrap().k)", STOP),
    "loop_last_round": ("func f21(var n: Int) -> Int {\n    for i in range(3) {\n        n += 1\n        if i == 2 { swap() }\n    }\n    return 1\n}",
                        "return f21(g.unwrap().k)", "1"),
    "while_last_round": ("func f22(var n: Int) -> Int {\n    while true {\n        n += 1\n        if n == 5 {\n            swap()\n            return 1\n        }\n    }\n    return 0\n}",
                         "return f22(g.unwrap().k)", "1"),
    "defer_uses": ("func f23(var n: Int) -> Int {\n    defer bump(n)\n    swap()\n    return 1\n}", "return f23(g.unwrap().k)", STOP),
    "defer_frees": ("func f24(var n: Int) -> Int {\n    defer swap()\n    n += 1\n    return n\n}", "return f24(g.unwrap().k)", "4"),
    "operand_before": ("func f25(var n: Int) -> Int { return n + swapped_7() }\nfunc swapped_7() -> Int {\n    swap()\n    return 7\n}",
                       "return f25(g.unwrap().k)", "10"),
    "operand_after": ("func f26(var n: Int) -> Int { return swapped_7() + n }", "return f26(g.unwrap().k)", STOP),
    "assign_value_frees": ("func f27(var n: Int) -> Int {\n    n = swapped_7()\n    return 1\n}", "return f27(g.unwrap().k)", STOP),
    "text_operand": ("func f28(var s: String) -> Int {\n    val t = s + swapped_s()\n    return t.len()\n}\n"
                     "func swapped_s() -> String {\n    swap()\n    return \"ab\"\n}", "return f28(g.unwrap().s)", "3"),
    "text_lent": ("func f29(var s: String) -> Int { return joined(s, swapped_s()) }\n"
                  "func joined(a: String, b: String) -> Int { return a.len() + b.len() }", "return f29(g.unwrap().s)", "3"),
    "match_arm_frees": ("func f30(var c: Hue) -> Int {\n    match c {\n        Hue.One(v) -> {\n            swap()\n            return v\n        }\n"
                        "        Hue.Two -> { return 0 }\n    }\n    return 9\n}", "return f30(g.unwrap().c)", "3"),
    "lambda_reads": ("func f31(var n: Int) -> Int {\n    val m = n\n    val f = func() -> Int { return m }\n    swap()\n    return f()\n}",
                     "return f31(g.unwrap().k)", "3"),
    "close": ("object Conn {\n    var k: Int\n    var xs: [Int]\n    init(k: Int) {\n        self.k = k\n        self.xs = [k]\n    }\n"
              "    func close() { conn.free() }\n}\nvar conn = Box[Conn](Conn(1))",
              "conn.unwrap().close()\n    if conn.is_null() { return 1 }\n    return 0", "1"),
    "chain": ("object Link {\n    var k: Int\n    var next: Box[Link]\n    init(k: Int) {\n        self.k = k\n        self.next = Box.null()\n    }\n"
              "    func clear() -> Int {\n        var n = 1\n        if not self.next.is_null() {\n            n += self.next.unwrap().clear()\n"
              "            self.next.free()\n        }\n        self.k = 0\n        return n\n    }\n"
              "    func grow(n: Int) {\n        self.next = Box[Link](Link(n))\n        if n > 0 { self.next.unwrap().grow(n - 1) }\n    }\n}",
              "var top = Link(0)\n    top.grow(500)\n    return top.clear()", "502"),
    "twice": ("", "g.unwrap().m_other_write(1)\n    return g.unwrap().m_nothing_write(1)", "5"),
    "try_leaves": ("func f33(var n: Int) -> Result[Int, String] {\n    val r = try failing()\n    n += r\n    return Result.Ok(n)\n}\n"
                   "func failing() -> Result[Int, String] {\n    swap()\n    return Result.Err(\"no\")\n}",
                   "match f33(g.unwrap().k) {\n        Ok(v) -> { return v }\n        Err(e) -> { return 2 }\n    }\n    return 0", "2"),
}

# Cells an open issue holds: name -> issue.
KNOWN = {}


def cells():
    """(name, declarations, body of a func() -> Int, expected), and the methods of Node."""
    made, methods = [], []
    for f, free in FREES.items():
        for t, (before, after, uses, value) in THEN.items():
            m = "m_%s_%s" % (f, t)
            methods.append("    func %s(n: Int) -> Int {\n        %s%s\n        %s\n    }" % (m, before, free, after))
            made.append(("%s/%s" % (f, t), "", "return g.unwrap().%s(1)" % m,
                         STOP if uses and f not in HARMLESS else value))
    for name, (decl, body, want) in ALONE.items():
        made.append((name, "" if decl == "extend_part" else decl, body, want))
    return made, methods


def program(made, methods):
    head = HEAD.replace("METHODS", "\n".join(methods))
    head = head.replace("        return self.k\n    }\n}\nenum Hue", "        return self.k\n    }\n    func swapped(n: Int) -> Int {\n"
                        "        swap()\n        self.k += n\n        return self.k\n    }\n"
                        "    func swapped_last(n: Int) -> Int {\n        self.k += n\n        val r = self.k\n        swap()\n        return r\n    }\n"
                        "    func swapped_by_task(n: Int) -> Int {\n        val h = spawn(\"s\") { swap() }\n        await h\n"
                        "        self.k += n\n        return self.k\n    }\n"
                        "    func swapped_by_task_last(n: Int) -> Int {\n        self.k += n\n        val r = self.k\n"
                        "        val h = spawn(\"s\") { swap() }\n        await h\n        return r\n    }\n}\nenum Hue", 1)
    src, arms = [head], []
    for i, (_, decl, body, _) in enumerate(made):
        src.append("%s\nfunc cell%d() -> Int {\n    %s\n}" % (decl, i, body))
        # Nothing is left noted: a box freed afterwards stops nothing.
        arms.append("    if cell == \"%d\" {\n        println(\"{cell%d()}\")\n        g = Box[Node](Node(4))\n        println(\"end\")\n    }" % (i, i))
    return "\n".join(src) + "\nfunc main() {\n    val cell = OS.env_or(\"CELL\", \"\")\n" + "\n".join(arms) + "\n}\n"


def check(job):
    exe, i, name, want = job
    cmd = [VALGRIND, "-q", "--error-exitcode=9", "--leak-check=full"] if VALGRIND else []
    r = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300, env=dict(os.environ, CELL=str(i)))
    stop = re.search(r"(?m)^iron: .*$", r.stderr)
    bad = re.search(r"Invalid (read|write|free)|uninitialised", r.stderr)
    lines = r.stdout.splitlines()
    got = bad.group(0) if bad else stop.group(0) if stop else lines[0] if lines else ""
    if want is None:        # either end is right, freed memory is not
        return None if not bad and (stop or lines[-1:] == ["end"]) else "%s: %s\n%s" % (name, got, r.stderr[:1200])
    if want == STOP and "view" in name and stop and not bad:
        return None         # the guard of the view may come first, in the drop block or the function that frees
    if got == want and (want == STOP or (r.returncode == 0 and lines[-1] == "end")):
        return None
    return "%s: wanted %r, got %r, exit code %d\n%s" % (name, want, got, r.returncode, r.stderr[:1200])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--part", default="0/1", help="I/N: every Nth cell from I on")
    ap.add_argument("--optimize", action="store_true", help="build without --dev")
    ap.add_argument("--keep")
    a = ap.parse_args()
    where = a.keep or tempfile.mkdtemp()
    os.makedirs(where, exist_ok=True)
    made, methods = cells()
    try:
        path, exe = os.path.join(where, "cells.iron"), os.path.join(where, "cells")
        with open(path, "w") as f:
            f.write(program(made, methods))
        b = subprocess.run([os.path.abspath(a.ironc), "build"] + ([] if a.optimize else ["--dev"]) +
                           ["--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300)
        if b.returncode:
            print("FAIL the program does not build:\n" + (b.stdout + b.stderr)[:20000])
            return 1
        jobs = [(exe, i, n, w) for i, (n, _, _, w) in enumerate(made) if a.only in n]
        jobs = jobs[int(a.part.split("/")[0])::int(a.part.split("/")[1])]
        with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
            results = list(pool.map(check, jobs))
    finally:
        if not a.keep:
            shutil.rmtree(where, ignore_errors=True)
    fails = [r for (_, _, n, _), r in zip(jobs, results) if r and n not in KNOWN]
    fails += ["%s: passes, take it out of KNOWN" % n for (_, _, n, _), r in zip(jobs, results) if not r and n in KNOWN]
    for f in fails:
        print("FAIL " + f)
    if fails:
        print("box_freed_in_call: %d wrong of %d" % (len(fails), len(jobs)))
        return 1
    stops = sum(w == STOP for _, _, _, w in jobs)
    print("box_freed_in_call OK: %d cells, %d stop%s" % (len(jobs), stops, "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
