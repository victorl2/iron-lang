#!/usr/bin/env python3
"""Generated programs for #2546, compared with a model.

A program loops over a list of a library's interface values. In each round
the library changes elements where they are (`xs[i].grow(n)`), replaces
them by the same or by another implementor, and the program reverses the
list. The body reads the loop variable, half of the programs through the
binding of an arm of a type match that runs the changes.

The model is the rule of the language: the variable of a round is the
element the round started with. A change of that element where it is shows
in the variable; a replacement does not, and the variable goes on reading
the value it started with; a reverse changes which element a later round
and a position name, and nothing a round already reads.

Each program is built against the library, which is a build of its own, and
as one program with the library's source. In half of the programs the
program lends an element itself (to a `var` parameter of the library). No
element is lent while the list is reversed, so every program runs to the
end in both builds (#2884: a build that lent an element anywhere used to
stop the reverse under the loop). A stop, a memory error, a leak or a line
that differs from the model fails the test.

usage: library_iface_elements_model.py IRONC FROM TO
"""
import concurrent.futures
import os
import random
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXTRA = """
pub func bumpn(var xs: [Order], i: Int, n: Int) { xs[i].grow(n) }
pub func setm(var xs: [Order], i: Int, n: Int) { xs[i] = Market(name(n)) }
pub func setl(var xs: [Order], i: Int, n: Int) { xs[i] = Limit(name(n)) }
pub func tweakn(var o: Order, n: Int) { o.grow(n) }
pub func putm(var o: Order, n: Int) { o = Market(name(n)) }
"""


def name(n):
    return "name number %d long enough for the heap" % n


class Limit:
    def __init__(self, n):
        self.tag = name(n)

    def grow(self, n):
        self.tag = name(n)

    def label(self):
        return "L:" + self.tag

    def arm(self):
        return "limit " + self.tag


class Market:
    def __init__(self, n):
        self.tag, self.a, self.pts = name(n), 1, 3

    def grow(self, n):
        self.tag = name(n)
        self.pts += 1
        self.a += n

    def label(self):
        return "M:%s %d %d" % (self.tag, self.a + 9, self.pts)

    def arm(self):
        return "market %s %d %d" % (self.tag, self.pts, self.a)


def generate(seed):
    """The program of `seed` and what it prints."""
    r = random.Random(seed)
    lends = seed % 2 == 0
    arm = r.random() < 0.5
    kinds = ["setm", "setl", "reverse", "bumpn", "bumpn"]
    if lends:
        kinds += ["tweakn", "putm"]
    rounds, k = [], 100
    for _ in range(4):
        ops = []
        for _ in range(r.randint(0, 3)):
            k += 1
            ops.append((r.choice(kinds), r.randrange(4), k))
        rounds.append(ops)

    def stmt(op):
        kind, p, n = op
        if kind == "reverse":
            return "os.reverse()"
        if kind in ("tweakn", "putm"):
            return "%s(os[%d], %d)" % (kind, p, n)
        return "%s(os, %d, %d)" % (kind, p, n)

    def body(ind, i):
        return [ind + "if i == %d {" % i] + [ind + "    " + stmt(o) for o in rounds[i]] + [ind + "}"]

    src = ["func main() {",
           "    var os: [Order] = [Limit(name(1)), Market(name(2)), Limit(name(3)), Market(name(4))]",
           "    var i = 0", "    for x in os {"]
    if arm:
        src.append("        match x {")
        for pat, show in (("Limit(l)", 'println("limit {l.tag}")'),
                          ("Market(m)", 'println("market {m.tag} {m.pts.len()} {m.a}")')):
            src.append("            %s -> {" % pat)
            for i in range(4):
                if rounds[i]:
                    src += body("                ", i)
            src += ["                " + show, "            }"]
        src.append("        }")
    else:
        for i in range(4):
            if rounds[i]:
                src += body("        ", i)
    src += ["        println(x.label())", "        i += 1", "    }",
            "    for x in os { println(x.label()) }", "}"]

    os_ = [Limit(1), Market(2), Limit(3), Market(4)]
    out = []
    for i in range(4):
        x = os_[i]
        for kind, p, n in rounds[i]:
            if kind == "reverse":
                os_.reverse()
            elif kind in ("bumpn", "tweakn"):
                os_[p].grow(n)
            elif kind in ("setm", "putm"):
                os_[p] = Market(n)
            else:
                os_[p] = Limit(n)
        if arm:
            out.append(x.arm())
        out.append(x.label())
    out += [e.label() for e in os_]
    text = "\n".join(src) + "\n"
    return text, "\n".join(out) + "\n"


def main():
    ironc, first, last = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    if not shutil.which("valgrind"):
        print("library_iface_elements_model SKIPPED (no valgrind)")
        return 0
    bindir = os.path.dirname(os.path.abspath(ironc))
    work = tempfile.mkdtemp()
    try:
        lib = os.path.join(work, "wares")
        os.makedirs(os.path.join(lib, "src"))
        shutil.copy(os.path.join(HERE, "library_iface_elements", "wares", "iron.toml"), lib)
        with open(os.path.join(HERE, "library_iface_elements", "wares", "src", "lib.iron")) as f:
            source = f.read()
        with open(os.path.join(lib, "src", "lib.iron"), "w") as f:
            f.write(source + EXTRA)
        env = dict(os.environ, PATH=bindir + os.pathsep + os.environ["PATH"])
        r = subprocess.run([os.path.join(bindir, "iron"), "build", "--borrow-check=off"], cwd=lib, env=env,
                           capture_output=True, text=True, timeout=600)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            print("FAIL: the library does not build")
            return 1
        with open(os.path.join(lib, "target", "wares.iron-stub")) as f:
            stub = f.read()
        # (The library's source in the program: nothing in it is `pub`.)
        inside = "\n".join(line.replace("pub ", "", 1) if line.lstrip().startswith("pub ") else line
                           for line in (source + EXTRA).split("\n"))

        def one(job):
            seed, linked = job
            text, expected = generate(seed)
            name = "s%d_%s" % (seed, "library" if linked else "one")
            with open(os.path.join(work, name + ".iron"), "w") as f:
                if linked:
                    f.write('-- @file: "wares.iron-stub" @line: 1 @lines: %d\n%s'
                            '-- @file: "app.iron" @line: 1\n%s' % (stub.count("\n"), stub, text))
                else:
                    f.write(inside + "\n" + text)
            flavor = [[], ["--release"], ["--no-optimize"]][seed % 3]
            source_args = ["--packed-source", name + ".iron", "-Lwares/target", "-lwares"] if linked else [name + ".iron"]
            r = subprocess.run([ironc, "build", "--borrow-check=off"] + flavor + source_args + ["-o", name + ".bin"],
                               cwd=work, capture_output=True, text=True, timeout=600)
            if r.returncode != 0:
                return "%s%s%s\nFAIL: %s does not build" % (text, r.stdout, r.stderr, name)
            r = subprocess.run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                                "--errors-for-leak-kinds=definite", "./" + name + ".bin"],
                               cwd=work, capture_output=True, text=True, timeout=600)
            os.remove(os.path.join(work, name + ".bin"))
            if r.returncode != 0 or r.stderr.strip() or r.stdout != expected:
                return "%s\n-- expected\n%s-- printed\n%s%s\nFAIL: %s (%s, exit %d)" % (
                    text, expected, r.stdout, r.stderr, name, " ".join(flavor) or "default", r.returncode)
            return None
        jobs = [(seed, linked) for seed in range(first, last + 1) for linked in (True, False)]
        with concurrent.futures.ThreadPoolExecutor(4) as ex:
            bad = [b for b in ex.map(one, jobs) if b]
        if bad:
            print("\n".join(bad[:3]))
            print("FAIL: %d of %d programs" % (len(bad), len(jobs)))
            return 1
        print("library_iface_elements_model OK (%d programs print what the model says, each against "
              "the library and as one program)" % (last - first + 1))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
