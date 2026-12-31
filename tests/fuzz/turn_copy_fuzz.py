#!/usr/bin/env python3
"""Random turns that copy values with `copy` blocks (#4049).

A turn makes, copies, keeps and hands on objects, lists, maps, sets, optionals,
enums, tuples, interface values, closures and tasks whose `copy` blocks write
the page with a number of the value, count the copies, or write only on some of
them. The same turns run one after the other say which pages each one writes. Two
turns with one page race: the build without the checker should refuse the loop,
and it must not refuse one whose turns do not meet.

Usage: turn_copy_fuzz.py IRONC WORKDIR FIRST COUNT [-jN]
"""
import concurrent.futures
import os
import random
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "integration"))
import turn_copy_order_matrix as order   # noqa: E402
import turn_copy_value_matrix as value   # noqa: E402

TURNS, PAGES, TOGETHER = 8, 180, 25

# (`k` is the number of the value, below 104, and `g` how often it was copied)
BLOCKS = [
 "ev(self.k)", "self.g += 1\n        ev(self.k + self.g * 20)", "self.g += 1\n        if self.g == 2 { ev(self.k) }",
 "if self.k % 2 == 0 { ev(self.k) }", "self.k += 1\n        ev(self.k)", "self.g += 1\n        if self.g > 1 { ev(self.k + self.g) }",
 "ev(self.k)\n        self.g = self.k", "if self.g == 1 { ev(self.k) }\n        self.g += 1",
]

# What an operation makes (a letter for the type, "" for nothing that is used
# again) and its text: {C} is a value of that type, {C0} one that has a name,
# {n} a number of the turn, {z} a 0 or a 1 and {v} a new name.
OPS = [
 ("C", "val {v} = Cp({n})"), ("C", "var {v} = Cp({n})"), ("C", "val {v} = {C}"), ("C", "val {v} = give({C})"), ("C", "val {v} = {C}.copy()"),
 ("L", "val {v} = [{C}, Cp({n})]"), ("L", "var {v} = [{C}]\n{v}.push({C})"), ("L", "val {v} = {L}.copy()"), ("C", "val {v} = {L}[0]"), ("C", "val {v} = {L}[{L}.len() - 1]"),
 ("L", "val {v} = {L}[0..1]"), ("L", "val {v} = {L}.filter(yes)"), ("L", "val {v} = {L}.map(give)"), ("C", "val {v} = {L}.copy()[0]"), ("C", "val {v} = mkl2({n}).get(0)"),
 ("C", "val {v} = [{C}, {C}][1]"), ("C", "val {v} = mhl2({n}).xs[0]"), ("C", "val {v} = mrc2({n}).c"), ("C", "val {v} = mpl({C}).c"), ("C", "val {v} = mrc({C}).c.copy()"),
 ("W", "val {v} = Wr({n}, {n})"), ("W", "val {v} = {W}"), ("C", "val {v} = {W}.a"), ("C", "val {v} = {W}.b.copy()"), ("C", "val {v} = gwa({W})"), ("W", "var {v} = {W}\n{v}.a = {C}"),
 ("O", "val {v}: Cp? = Cp({n})"), ("O", "val {v} = {O}"), ("O", "val {v} = giveo({O})"), ("", "if {O0} != null { val {v} = {O0} }"), ("O", "val {v} = mop({n})"),
 ("O", "val {v}: Cp? = null"), ("C", "val {v} = oret({O})"),
 ("M", "var {v}: Map[Int, Cp] = Map()\n{v}.put(1, {C})\n{v}.put(2, Cp({n}))"), ("M", "val {v} = {M}.copy()"), ("C", "val {v} = {M}.get(1)"), ("C", "val {v} = {M}.get_or(2, {C})"),
 ("C", "val {v} = {M}.get_or(5, {C})"), ("", "for (a{v}, b{v}) in {M} { val {v} = b{v} }"), ("L", "val {v} = {M}.values()"), ("O", "val {v} = {M}.find(2)"),
 ("K", "var {v}: Map[Ky, Cp] = Map()\n{v}.put(Ky({n}), {C})"), ("K", "val {v} = {K}.copy()"), ("", "for (a{v}, b{v}) in {K} { val {v} = a{v} }"), ("", "val {v} = {K}.keys()\nval b{v} = {v}[0]"),
 ("K", "var {v}: Map[Ky, Cp] = Map()\nval k{v} = Ky({n})\n{v}.put(k{v}, {C})\n{v}.put(k{v}, {C})"), ("", "val {v} = {K}.has(Ky({n}))"),
 ("E", "val {v} = E.B({C})"), ("E", "val {v} = E.A({C}, 3)"), ("E", "val {v} = E.C"), ("E", "val {v} = {E}"), ("C", "val {v} = mret({E})"),
 ("", "match {E} {\n    E.B(x{v}) -> { val {v} = x{v} }\n    E.A(x{v}, y{v}) -> { see(y{v}) }\n    E.C -> { }\n}"),
 ("T", "val {v} = ({C}, {n})"), ("C", "val ({v}, y{v}) = {T}"), ("T", "val {v} = {T}"),
 ("S", "val {v}: Sh = Q({n})"), ("S", "val {v} = {S}.copy()"), ("", "match {S} {\n    Q(x{v}) -> { val {v} = x{v} }\n    else -> { }\n}"), ("", "see(sd({S}))"),
 ("", "for x{v} in {L} { val {v} = x{v} }"), ("", "for x{v} in {L} { see(x{v}.k) }"), ("", "for q{v} in range(2) { val {v} = {L}[0] }"),
 ("F", "val {v} = func() -> Int { return {C0}.k }"), ("F", "val {v} = {F}"), ("", "see({F}())"), ("", "see(app(func() -> Int { return {C0}.k }))"),
 ("C", "var {v} = Cp({n})\nval f{v} = func() { {v} = Cp({n}) }\nf{v}()"), ("C", "var {v} = {C}\nval f{v} = func() { {v}.k = {n} }\nf{v}()"),
 ("", "val h{v} = spawn(\"t\") { return {C0}.k }\nsee(await h{v})"), 
 ("", "val {v} = tr({n})"), ("", "val {v} = tr3({n})"), ("", "val {v} = tr5({n})"), ("", "val {v} = tr9({n})"), ("", "val {v} = tr13({n})"), ("", "ev({n})"), ("", "val {v} = gl({L})"), ("", "see(par({C}))"), ("", "see(op({O}))"), ("", "see(lp({L}))"),
 ("C", "val {v} = Mutex({C}).lock().get()"), ("U", "val {v} = Ou({n})"), ("U", "val {v} = {U}"), ("V", "val {v} = Se({n})"), ("V", "val {v} = {V}"), ("V", "val {v} = gse({V})"),
 ("Z", "val {v} = [{V}, Se({n})]"), ("Z", "val {v} = {Z}.copy()"), ("V", "val {v} = {Z}[1]"), ("C", "var {v} = Cp({n})\nchg({v}, {n})"), ("", "if i % 2 == 0 { val {v} = {C} }"), ("", "if i > 1 { val {v} = {L}.copy() }"),
 ("G", "var {v}: Set[Ky] = Set()\n{v}.add(Ky({n}))\n{v}.add(Ky({n}))"), ("G", "val {v} = {G}.copy()"), ("", "for x{v} in {G} { val {v} = x{v} }"),
 ("L", "var {v} = {L}.copy()\nval p{v} = {v}.pop()\nval q{v} = p{v}"), ("L", "val {v} = {L}.map(func(x{v}: Cp) -> Cp { return x{v} })"), ("", "{L0}.forEach(func(x{v}: Cp) { val y{v} = x{v} })"),
    # One whose block only counts. Whether it is odd says if an odd turn has the page of an even one, so a count that is
    # wrong refuses a correct loop.
    ("I", "val {v} = Tl({n})"), ("I", "val {v} = {I}"), ("I", "val {v} = itl({I})"), ("I", "val {v} = {I}.copy()"), ("J", "val {v} = [{I}, Tl({n})]"),
    ("J", "val {v} = {J}.copy()"), ("I", "val {v} = {J}[0]"), ("J", "val {v} = {J}[1..2]"), ("J", "val {v} = {J}.filter(ytl)"), ("I", "val {v} = [{I}, {I}][1]"),
    ("N", "var {v}: Map[Int, Tl] = Map()\n{v}.put(1, {I})"), ("N", "val {v} = {N}.copy()"), ("J", "val {v} = {N}.values()"), ("I", "val {v} = {N}.get(1)"),
    ("I", "val {v} = {N}.get_or(1, {I})"), ("", "for (a{v}, b{v}) in {N} { ev(b{v}.k + (b{v}.m + {z}) % 2 * 12 * (i % 2)) }"), ("", "for x{v} in {J} { ev(x{v}.k + (x{v}.m + {z}) % 2 * 12 * (i % 2)) }"),
    ("", "for x{v} in {N}.values() { ev(x{v}.k + (x{v}.m + {z}) % 2 * 12 * (i % 2)) }"), ("I", "val {v} = Mutex({I}).lock().get()"), ("I", "val {v} = ctl({n}).get(0)"), ("I", "val {v} = ctl({n})[0]"),
    ("", "val f{v} = func() -> Int { return {I0}.k + ({I0}.m + {z}) % 2 * 12 * (i % 2) }\nev(f{v}())"), ("", "ev({I0}.k + ({I0}.m + {z}) % 2 * 12 * (i % 2))"), ("", "ev({I0}.k + ({I0}.m + {z}) % 2 * 12 * (i % 2))"), ("", "ev({I0}.k + ({I0}.m + {z}) % 2 * 12 * (i % 2))"),
    ("B", "val {v} = Both({C}, {I})"), ("B", "val {v} = {B}"), ("I", "val {v} = {B}.i"), ("D", "val {v} = [{B}]"), ("D", "val {v} = {D}.copy()"), ("I", "val {v} = {D}[0].i"),
    ("X", "var {v}: Map[Int, Both] = Map()\n{v}.put(1, {B})"), ("X", "val {v} = {X}.copy()"), ("B", "val {v} = {X}.get(1)"), ("", "for (a{v}, b{v}) in {X} { ev(b{v}.i.k + (b{v}.i.m + {z}) % 2 * 12 * (i % 2)) }"),
]


MORE_HEAD = '''
object Tl {
    var m: Int
    val k: Int
    init(k: Int) {
        self.m = 0
        self.k = k
    }
    copy { self.m += 1 }
}
object Both {
    val c: Cp
    val i: Tl
}
func itl(x: Tl) -> Tl { return x }
func ytl(x: Tl) -> Bool { return true }
func ctl(n: Int) -> [Tl] { return [Tl(n)] }
'''


def head(kind):
    return MORE_HEAD + order.head().replace(order.BLOCK, "copy {\n        %s\n    }" % BLOCKS[kind])


def body_of(seed):
    r = random.Random(seed)
    numbers = ["i * 12 + %d"] * 9 + ["(i % 2) * 12 + %d", "i / 2 * 12 + %d"] if seed % 3 else ["i * 12 + %d"]
    have, out, names = {}, [], 0

    def number():
        return r.choice(numbers).replace("%d", str(r.randint(0, 7)))

    def one(kind):
        if kind in have and r.random() < 0.9:
            return r.choice(have[kind])
        return {"C": "Cp(%s)" % number(), "L": "[Cp(%s), Cp(%s)]" % (number(), number()),
                "W": "Wr(%s, %s)" % (number(), number()), "I": "Tl(%s)" % number()}.get(kind)

    want = r.randint(2, 9)
    while len(out) < want:
        gives, text = r.choice(OPS)
        names += 1
        named = {}

        def fill(m):
            what = m.group(1)
            if what == "v":
                return "v%d" % names
            if what == "n":
                return number()
            if what == "z":
                return str(r.randint(0, 1))
            if len(what) == 1:
                return one(what) or "?"
            if what not in named:
                named[what] = r.choice(have[what[0]]) if what[0] in have else "?"
            return named[what]

        text = re.sub(r"\{(v|n|z|[A-Z]0?)\}", fill, text)
        if "?" in text.replace("Cp?", ""):
            continue
        out.append(text)
        if gives:
            have.setdefault(gives, []).append("v%d" % names)
    return "\n".join(out)


def pages_of(ironc, path, text, bodies):
    """What each turn of each body writes, one turn after the other; None for a
    body that stops the program or does not build."""
    if not bodies:
        return {}
    program = 'func ev(n: Int) { print("{n} ") }\n' + text
    for seed, body in bodies.items():
        program += "func turn%d(i: Int) {\n%s}\n" % (seed, value.indent(body, 4))
    program += "func main() {\n" + "".join(
        '    for i in range(%d) {\n        turn%d(i)\n        println("")\n    }\n' % (TURNS, seed) for seed in bodies) + "}\n"
    with open(path, "w") as f:
        f.write(program)
    code, out = value.call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if not code:
        code, out = value.call([path + ".out"])
    if code:
        seeds = list(bodies)
        if len(seeds) == 1:
            return {seeds[0]: None}
        half = len(seeds) // 2
        said = pages_of(ironc, path, text, {s: bodies[s] for s in seeds[:half]})
        said.update(pages_of(ironc, path, text, {s: bodies[s] for s in seeds[half:]}))
        return said
    lines = [set(x.split()) for x in out.split("\n")]
    return {seed: lines[k * TURNS:(k + 1) * TURNS] for k, seed in enumerate(bodies)}


def batch(ironc, work, seeds):
    counts, bad = {"refused": 0, "left": 0, "own": 0, "none": 0}, []
    text = head(seeds[0] // TOGETHER % len(BLOCKS))
    start = value.PAGED.replace(", ".join(["shared Page()"] * value.PAGES), ", ".join(["shared Page()"] * PAGES)) + text
    bodies = {seed: body_of(seed) for seed in seeds}
    pages = pages_of(ironc, os.path.join(work, "all%d.iron" % seeds[0]), text, bodies)
    for seed, turns in pages.items():
        if turns is None:
            counts["none"] += 1
            continue
        path = os.path.join(work, "turn%d.iron" % seed)
        program = start + "func main() {\n    for i in range(%d) parallel {\n%s    }\n}\n" % (TURNS, value.indent(bodies[seed], 8))
        is_refused, out = value.refused(ironc, path, program)
        races = any(turns[a] & turns[b] for a in range(TURNS) for b in range(a))
        if is_refused is None and set(re.findall(r"error\[(E\d+)\]", out)) == {"E0379"}:
            counts["none"] += 1   # (a rule about the text, which has no part in this)
        elif is_refused is None:
            bad.append("seed %d: another error: %s" % (seed, out[:600]))
        elif is_refused and not races:
            bad.append("seed %d: a correct program is refused: %s" % (seed, out[:600]))
        else:
            counts["refused" if is_refused else "left" if races else "own"] += 1
            os.unlink(path)
    return counts, bad


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-j")]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith("-j")), 4)
    ironc, work, first, count = os.path.abspath(args[0]), args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    parts = [list(range(k, min(k + TOGETHER, first + count))) for k in range(first, first + count, TOGETHER)]
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        done = list(pool.map(lambda p: batch(ironc, work, p), parts))
    bad = [b for _, some in done for b in some]
    refused, left, own, none = (sum(c[k] for c, _ in done) for k in ("refused", "left", "own", "none"))
    for b in bad[:20]:
        print(b)
    print("%d races refused, %d left to the checked modes, %d correct loops accepted, %d that do not run" % (refused, left, own, none))
    # (a generator that makes no programs, or a pass that follows none, must not pass)
    if bad or not own or refused < 3 * left or none * 20 > count:
        print("turn_copy_fuzz FAILED: %d wrong" % len(bad))
        return 1
    print("turn_copy_fuzz OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
