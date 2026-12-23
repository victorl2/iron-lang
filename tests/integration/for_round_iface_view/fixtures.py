#!/usr/bin/env python3
"""Writes the fixtures of tests/integration/for_round_iface_view{,_stops} (#2505)."""
import os, sys, textwrap
root = sys.argv[1]
def pre(sweep_dot='', sweep_slab='', extra=''):
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
interface Shape {{
    readonly func label() -> String
    func retag(n: Int)
    func grow(n: Int)
    func sweep()
}}
// Lies in the interface value.
object Dot impl Shape {{
    var tag: String
    var names: [String]
    var pts: [Int]
    var pair: [String; 2]
    init(s: Int) {{
        self.tag = name(s)
        self.names = [name(s + 10), name(s + 20)]
        self.pts = [s, s + 1]
        self.pair = [name(s + 30), name(s + 40)]
    }}
    readonly func label() -> String {{ return self.tag }}
    func retag(n: Int) {{
        self.tag = name(n)
        self.names[0] = name(n + 1)
        self.pair = [name(n + 2), name(n + 3)]
    }}
    func grow(n: Int) {{
        self.names = [name(n), name(n + 1), name(n + 2)]
        for k in range(40) {{ self.pts.push(n + k) }}
    }}
    func sweep() {{{sweep_dot}
    }}
}}
// Kept in the column of its implementor.
object Slab impl Shape {{
    var tag: String
    var names: [String]
    var pts: [Int]
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    init(s: Int) {{
        self.tag = name(s)
        self.names = [name(s + 10), name(s + 20)]
        self.pts = [s, s + 1]
        self.a = s
        self.b = 0
        self.c = 0
        self.d = 0
        self.e = 0
        self.f = 0
    }}
    readonly func label() -> String {{ return self.tag }}
    func retag(n: Int) {{
        self.tag = name(n)
        self.names[0] = name(n + 1)
    }}
    func grow(n: Int) {{
        self.names = [name(n), name(n + 1), name(n + 2)]
        for k in range(40) {{ self.pts.push(n + k) }}
    }}
    func sweep() {{{sweep_slab}
    }}
}}
var xs: [Shape] = [Dot(1), Slab(2), Dot(3)]
func touch(n: Int) {{
    for i in range(xs.len()) {{ xs[i].retag(n + i) }}
}}
func swell(n: Int) {{
    for i in range(xs.len()) {{ xs[i].grow(n + i) }}
}}
var fs: [func(Int) -> Void] = [touch, swell]
func show() {{
    for i in range(xs.len()) {{ println(xs[i].label()) }}
}}
{extra}'''
def ind(body, n):
    return '\n' + textwrap.indent(textwrap.dedent(body).strip('\n'), ' ' * n)
def write(d, name, head, body, **kw):
    src = '\n'.join('// ' + l for l in textwrap.dedent(head).strip().split('\n')) + '\n' + pre(**kw) + \
          'func main() {' + ind(body, 4) + '\n}\n'
    os.makedirs(os.path.join(root, d), exist_ok=True)
    open(os.path.join(root, d, name + '.iron'), 'w').write(src)
K = 'for_round_iface_view'
S = 'for_round_iface_view_stops'

both = lambda inner: f'''
for x in xs {{
    if x is Dot {{
{textwrap.indent(textwrap.dedent(inner).strip(chr(10)), '        ')}
    }}
    if x is Slab {{
{textwrap.indent(textwrap.dedent(inner).strip(chr(10)), '        ')}
    }}
}}
show()'''

write(K, 'kept_bytes_by_function', '''
    A view of the String of the `for` variable is read after a function the
    round calls replaced the String, for an implementor that lies in the
    interface value and for one kept in its column: the view reads the text
    it was made of, the variable reads what the method left.''', both('''
    val b = x.tag.bytes()
    touch(50)
    println(b.to_string())
    println(x.tag)'''))
write(K, 'kept_bytes_by_function_value', '''
    The same with the change made by a function value read out of a list.''', both('''
    val b = x.tag.bytes()
    fs[0](60)
    println(b.to_string())
    println(x.tag)'''))
sw = lambda t: ind(f'''
    for x in xs {{
        if x is {t} {{
            val b = x.tag.bytes()
            self.retag(70)
            println(b.to_string())
            self.tag = name(80)
            println(b.to_string())
            println(x.tag)
        }}
    }}''', 8)
write(K, 'kept_bytes_under_method', '''
    The round runs inside a method of its own element, which replaces the
    String through `self`, by a method of the receiver and by a statement
    (#2505 as filed, for both layouts of the implementor).''', '''
    xs[0].sweep()
    xs[1].sweep()
    show()''', sweep_dot=sw('Dot'), sweep_slab=sw('Slab'))
write(K, 'kept_match_binding', '''
    The view is made through the binding of an arm of a type match on the
    variable.''', '''
    for x in xs {
        match x {
            Dot(d) -> {
                val b = d.tag.bytes()
                touch(90)
                println(b.to_string())
                println(d.tag)
            }
            Slab(s) -> {
                val b = s.tag.bytes()
                fs[0](95)
                println(b.to_string())
                println(s.tag)
            }
        }
    }
    show()''')
write(K, 'kept_view_made_after_change', '''
    The element is changed, a view is made of the String it has by then,
    and the element is changed again: the view is of the second String,
    which a keep taken when the round started would not hold.''', both('''
    touch(100)
    val b = x.tag.bytes()
    touch(110)
    println(b.to_string())
    touch(120)
    println(b.to_string())'''))
write(K, 'kept_function_returns_view', '''
    A function that returns a view of its String argument is given the
    String of the variable.''', both('''
    val b = head(x.tag)
    touch(130)
    println(b.to_string())'''), extra='func head(s: String) -> View[UInt8] { return s.bytes().slice(0, 11) }\n')
write(K, 'kept_string_in_list_and_array', '''
    The String is an element of a list of the variable (the method assigns
    that element, the list stays) and an element of an array of fixed size
    in it (the method replaces the array).''', '''
    for x in xs {
        if x is Dot {
            val b = x.names[0].bytes()
            val c = x.pair[1].bytes()
            touch(140)
            println(b.to_string())
            println(c.to_string())
        }
        if x is Slab {
            val b = x.names[0].bytes()
            touch(150)
            println(b.to_string())
        }
    }
    show()''')
write(K, 'kept_inner_loop_over_bytes', '''
    A loop over the bytes of the String of the variable, whose body
    replaces the String.''', both('''
    var sum = 0
    var first = true
    for c in x.tag.bytes() {
        if first { touch(160) }
        first = false
        sum += Int(c)
    }
    println("{sum}")'''))
write(K, 'kept_several_views_alive', '''
    A view made in each turn of an inner loop is read in the next turn,
    after the String was replaced: every String a view was made of is kept
    until the round ends, however often the call is run.''', both('''
    var prev = x.tag.bytes()
    for k in range(3) {
        val cur = x.tag.bytes()
        touch(170 + 10 * k)
        println(prev.to_string())
        prev = cur
    }
    println(prev.to_string())'''))
write(K, 'kept_ways_out_of_the_round', '''
    The round is left by `continue`, by `break` and by `return` while a
    view has its keep: the keep ends on every way out (nothing is leaked,
    and the lists that were viewed can change afterwards).''', '''
    println("{scan(0)}")
    println("{scan(1)}")
    println("{scan(2)}")
    swell(300)
    show()''', extra='''func scan(how: Int) -> Int {
    var n = 0
    for x in xs {
        if x is Dot {
            val b = x.tag.bytes()
            val v = x.pts.view()
            n += v[0]
            touch(180 + how)
            n += b.len()
            if how == 0 { continue }
            if how == 1 { break }
            return n
        }
    }
    return n
}
''')
write(K, 'kept_nested_rounds', '''
    Two rounds over the list, one inside the other, each with a view of
    its own variable.''', '''
    for x in xs {
        if x is Dot {
            val b = x.tag.bytes()
            for y in xs {
                if y is Slab {
                    val c = y.tag.bytes()
                    touch(190)
                    println(c.to_string())
                }
            }
            println(b.to_string())
        }
    }
    show()''')
write(K, 'kept_slice_of_bytes', '''
    A slice of the bytes, and the length of the view, read after the
    change.''', both('''
    val b = x.tag.bytes().slice(5, 11)
    fs[0](200)
    println("{b.to_string()} {b.len()}")'''))
fa_body = lambda src: f'''
for x in {src} {{
    if x is Dot {{
        ftouch(210)
        val b = x.tag.bytes()
        ftouch(220)
        println(b.to_string())
    }}
    if x is Slab {{
        ftouch(230)
        val b = x.tag.bytes()
        ftouch(240)
        println(b.to_string())
    }}
}}'''
write(K, 'kept_fixed_array_of_interfaces', '''
    The loop is over an array of fixed size of interface values (the loop
    reads its own copy of the array), and over a view of it (the variable
    of an implementor kept behind a pointer reads the element where it
    lies).''', fa_body('fa') + fa_body('fa.view()') + '''
println(fa[0].label())
println(fa[1].label())''', extra='var fa: [Shape; 2] = [Dot(5), Slab(6)]\nfunc ftouch(n: Int) {\n    fa[0].retag(n)\n    fa[1].retag(n + 1)\n}\n')
write(K, 'runs_list_view_read_before_change', '''
    A view of a list of the variable is read, and the list is replaced and
    grows afterwards in the same round: every mode accepts it, and the
    keep ends where the view is last read, so nothing stops.''', '''
    for x in xs {
        match x {
            Dot(d) -> {
                val v = d.names.view()
                val p = d.pts.view()
                println("{v[0]} {p[0]} {p.len()}")
                swell(250)
            }
            Slab(s) -> {
                val v = s.names.view()
                val p = s.pts.view()
                var total = 0
                for q in p { total += q }
                println("{v[0]} {total} {p.len()}")
                swell(255)
            }
        }
    }
    show()''')
write(K, 'runs_view_read_in_condition', '''
    A view of a list of the variable is read in a condition, in the
    subject of a match, in one operand of a statement or in an arm of a
    match on something else, and the list is replaced in the branch or in
    a later operand: every mode accepts it, and the keep ends where the
    view was read.''', '''
    for x in xs {
        match x {
            Dot(d) -> {
                if d.names.view().len() > 0 { swell(300) }
            }
            Slab(s) -> {
                if s.names.view().len() > 0 { swell(310) }
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                val v = d.names.view()
                if v.len() > 100000 { println(v[1]) } else { swell(320) }
            }
            Slab(s) -> {
                val v = s.names.view()
                if v.len() > 100000 { println(v[1]) } else { swell(330) }
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                match d.names.view().len() {
                    2 -> { swell(340) }
                    else -> { swell(340 + 5) }
                }
            }
            Slab(s) -> {
                match s.names.view().len() {
                    2 -> { swell(350) }
                    else -> { swell(350 + 5) }
                }
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                println("{d.names.view().len() + swellr(360)}")
            }
            Slab(s) -> {
                println("{s.names.view().len() + swellr(370)}")
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                println("{two(d.names.view()[0], swellr(380))}")
            }
            Slab(s) -> {
                println("{two(s.names.view()[0], swellr(390))}")
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                val v = d.names.view()
                println("{twoi(v[1].len(), swellr(400))}")
            }
            Slab(s) -> {
                val v = s.names.view()
                println("{twoi(v[1].len(), swellr(410))}")
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                match pick(d.pts.len()) {
                    Side.Left -> { println("left") }
                    else -> { if d.names.view().len() > 0 { swell(420) } }
                }
            }
            Slab(s) -> {
                match pick(s.pts.len()) {
                    Side.Left -> { println("left") }
                    else -> { if s.names.view().len() > 0 { swell(430) } }
                }
            }
        }
    }
    for x in xs {
        match x {
            Dot(d) -> {
                val v = d.names.view()
                match pick(v[0].len()) {
                    Side.Left -> { println("left") }
                    else -> { swell(440) }
                }
            }
            Slab(s) -> {
                val v = s.names.view()
                match pick(v[0].len()) {
                    Side.Left -> { println("left") }
                    else -> { swell(450) }
                }
            }
        }
    }
    show()''', extra='''enum Side { Left, Right }
func pick(n: Int) -> Side { if n < 0 { return Side.Left }  return Side.Right }
func swellr(n: Int) -> Int { swell(n)  return 1 }
func two(s: String, k: Int) -> Int { return s.len() + k }
func twoi(a: Int, k: Int) -> Int { return a + k }
''')
write(K, 'kept_bytes_of_element_of_view', '''
    The bytes of a String that is read out of a view of a list, an array
    of fixed size or the variable of an inner loop over a list of the
    variable: the method assigns the element or replaces the array.''', '''
    for x in xs {
        if x is Dot {
            val v = x.names.view()
            val b = v[0].bytes()
            val w = x.pair.view()
            val c = w[1].bytes()
            touch(500)
            println(b.to_string())
            println(c.to_string())
        }
        if x is Slab {
            val v = x.names.view()
            val b = v[0].bytes()
            touch(510)
            println(b.to_string())
            for s in x.names {
                val e = s.bytes()
                touch(520)
                println(e.to_string())
            }
            var w = x.pts.view().len()
            var u = x.names.view()
            u = x.names.view().slice(0, 1)
            val f = u[0].bytes()
            touch(530)
            println("{f.to_string()} {w}")
        }
    }
    show()''')
write(K, 'kept_element_assigned_under_view', '''
    An element of a list of the variable is given another value where it
    sits while a view of the list is read: the view reads the element that
    is there, as a view of any list does.''', both('''
    val v = x.names.view()
    touch(260)
    println(v[0])'''))
write(K, 'quiet_no_change', '''
    A round that changes nothing but its own locals keeps nothing: the
    generated C has no keep.''', '''
    var total = 0
    for x in xs {
        if x is Dot {
            val b = x.tag.bytes()
            val v = x.pts.view()
            total += b.len() + v[0]
        }
    }
    println("{total}")''')

write(S, 'list_replaced_by_function', '''
    A view of a list of the variable is read after a function replaced the
    list: the program stops at the pin of the view's keep.''', both('''
    val v = x.names.view()
    swell(400)
    println(v[0])'''))
write(S, 'list_grows_by_function_value', '''
    The list grows out of its buffer, by a function value.''', both('''
    val v = x.pts.view()
    fs[1](410)
    println("{v[0]}")'''))
sw2 = lambda t: ind(f'''
    for x in xs {{
        if x is {t} {{
            val v = x.pts.view()
            self.grow(420)
            println("{{v[0]}}")
        }}
    }}''', 8)
write(S, 'list_grows_under_method_small', '''
    The round runs inside a method of its own element, which grows the
    list through `self` (the implementor lies in the interface value).''', '''
    xs[0].sweep()''', sweep_dot=sw2('Dot'))
write(S, 'list_grows_under_method_large', '''
    The same for an implementor kept in its column.''', '''
    xs[1].sweep()''', sweep_slab=sw2('Slab'))
write(S, 'list_given_to_function_that_returns_view', '''
    A function that returns a view of its list argument is given a list of
    the variable.''', both('''
    val v = tail(x.pts)
    swell(430)
    println("{v[0]}")'''), extra='func tail(p: [Int]) -> View[Int] { return p.view().slice(1, 2) }\n')
write(S, 'view_assigned_on_a_branch', '''
    The view is assigned to a `var` on one branch and read after the list
    was replaced.''', both('''
    var w = ys.view()
    if ys.len() > 0 { w = x.pts.view() }
    swell(440)
    println("{w[0]}")'''), extra='var ys: [Int] = [9, 9]\n')
write(S, 'match_binding_list', '''
    The view is made through the binding of an arm of a type match.''', '''
    for x in xs {
        match x {
            Dot(d) -> {
                val v = d.names.view()
                swell(450)
                println(v[0])
            }
            Slab(s) -> {
                val v = s.names.view()
                swell(460)
                println(v[0])
            }
        }
    }''')

open(os.path.join(root, K, 'kept_issue_as_filed.iron'), 'w').write('''// #2505 as it was filed: a view of the String of the `for` variable, taken
// in a round that runs inside a method of its own element, is read after
// the method replaced the String through `self`. The view keeps the text it
// was made of until the round ends.
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape {
    readonly func label() -> String
    func sweep()
}
object Dot impl Shape {
    var tag: String
    init(s: Int) { self.tag = name(s) }
    readonly func label() -> String { return self.tag }
    func sweep() {
        for x in xs {
            if x is Dot {
                val b = x.tag.bytes()
                self.tag = name(100)
                println(b.to_string())
            }
        }
    }
}
var xs: [Shape] = [Dot(1), Dot(2)]
func main() {
    xs[0].sweep()
    println(xs[0].label())
    println(xs[1].label())
}
''')

open(os.path.join(root, K, 'kept_fixed_array_one_owner.iron'), 'w').write('''// A loop over an array of fixed size of interface values, over a view of
// it made in the loop header and over a view bound before the loop, where
// one implementor owns memory and lies behind a pointer: the loop over the
// array reads the copy it took of the cell when it started and a round of
// a loop over a view the copy it took when the round started (#2359), and
// a view of the String of the variable is read after the String of the
// element was replaced twice.
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape {
    readonly func label() -> String
    func retag(n: Int)
}
object Slab impl Shape {
    var tag: String
    var pts: [Int]
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    init(s: Int) {
        self.tag = name(s)
        self.pts = [s, s + 1]
        self.a = 0
        self.b = 0
        self.c = 0
        self.d = 0
        self.e = 0
        self.f = 0
    }
    readonly func label() -> String { return self.tag }
    func retag(n: Int) { self.tag = name(n) }
}
object Sq impl Shape {
    var n: Int
    init(s: Int) { self.n = s }
    readonly func label() -> String { return "sq" }
    func retag(n: Int) { self.n += n }
}
var fa: [Shape; 2] = [Slab(1), Sq(2)]
func touch(n: Int) { fa[0].retag(n) }
func main() {
    for x in fa {
        if x is Slab {
            touch(10)
            val v = x.tag.bytes()
            touch(11)
            println(v.to_string())
        }
    }
    for x in fa.view() {
        if x is Slab {
            touch(20)
            val v = x.tag.bytes()
            touch(21)
            println(v.to_string())
        }
    }
    val w = fa.view()
    for x in w {
        if x is Slab {
            touch(30)
            val v = x.tag.bytes()
            touch(31)
            println(v.to_string())
        }
    }
    println(fa[0].label())
}
''')

open(os.path.join(root, S, 'list_of_element_of_view.iron'), 'w').write('''// A view of a list that is read out of a view of a list of the variable
// (a row of a grid, the list of an object in a list): the inner list is
// replaced by a function, and the program stops at the pin of the keep.
interface Shape {
    readonly func label() -> String
    func regrid(n: Int)
}
object Inner {
    var pts: [Int]
    init(s: Int) { self.pts = [s, s + 1] }
}
object Dot impl Shape {
    var grid: [[Int]]
    var kids: [Inner]
    init(s: Int) {
        self.grid = [[s, s + 1], [s + 2, s + 3]]
        self.kids = [Inner(s + 1), Inner(s + 2)]
    }
    readonly func label() -> String { return "dot {self.grid[0].len()} {self.kids[0].pts.len()}" }
    func regrid(n: Int) {
        self.grid[0] = [n, n, n, n, n, n, n, n, n]
        self.kids[0] = Inner(n)
    }
}
object Sq impl Shape {
    var n: Int
    init(s: Int) { self.n = s }
    readonly func label() -> String { return "sq" }
    func regrid(n: Int) { self.n += n }
}
var xs: [Shape] = [Sq(1), Dot(2)]
func touch(n: Int) {
    for i in range(xs.len()) { xs[i].regrid(n + i) }
}
func main() {
    for x in xs {
        if x is Dot {
            val kv = x.kids.view()
            val p = kv[0].pts.view()
            println("{p[0]}")
            val g = x.grid.view()
            val v = g[0].view()
            touch(100)
            println("{v[0]}")
        }
    }
    println(xs[1].label())
}
''')
