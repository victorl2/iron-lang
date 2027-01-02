#!/usr/bin/env python3
"""A check that leaves out the functions it knows about reports what a full
one does, after any edit (#3515, src/analyzer/check_reuse.h).

    check_reuse_edits.py IRONC SRC_DIR [-j N] [--programs N] [--edits N]
                         [--seed N] [--project DIR --iron IRON]

Programs of the corpus (tests/, examples/, apps/ of SRC_DIR), drawn at
random, are edited at random, one edit on top of another: a line of a body, a
constant, a name, a signature, a default, a field, a handle, a `drop` block, an
`impl`, a patch, a method of an interface, a variant of an enum, a modifier, a
global, `comptime`, an import, a directive, a whole declaration taken out,
doubled, moved or brought from another program, the file's name, the command
line; and the pairs of check_reuse_probes.py, where an edit makes a function
report something that does not name what was edited. After every
edit the program is checked by a full check and by one with the table of all
the states before. Exit status, standard output and standard error have to be
the same, byte for byte. Every fourth edit it is also checked with
IRON_CHECK_REUSE=verify, which looks at every function and fails if one it
would have left out has something to say. An edit that breaks the program is
mostly undone, and some of the others: only a program without errors adds to
the table, and it meets states it has seen.

The other direction is the one that matters most: a function that had nothing
to report and has now, because of an edit somewhere else. So a program with an
error in one function is edited in its *other* declarations until it has none;
the check of that state fills the table, the edit is taken back, and the error
has to be reported again. The programs the compiler has to refuse
(tests/compile_fail and the others of the corpus) are where these come from.

A package of two files and a vendored library goes through the same with
`iron check`, and with edits of its manifest, new files and files renamed;
--project does it with a copy of another package.

At the end the table is damaged (cut short, a byte changed, emptied): the
check is then a full one. The test fails if it left out no function.

A file added to the corpus leaves the programs of a seed as they are, unless it
is drawn itself (Corpus), so that a failure is seldom met first by a change that
only adds a fixture (#4272).
"""
import argparse
import concurrent.futures
import hashlib
import os
import random
import re
import shutil
import subprocess
import tempfile

from check_reuse_probes import PROBES, numbered
from stdlib_elide_parity import corpus

TIMEOUT = 600
LEAVE_OUT = []
TRACE = re.compile(rb"^check-reuse: (\d+) functions, (\d+) left out\n", re.M)
OURS = re.compile(rb"^check-reuse: (?!WRONG).*\n", re.M)
FLAGS = [[], ["--borrow-check=on"], ["--borrow-check=off"], ["--borrow-check=strict"],
         ["--target=web"], ["--format=json"], ["--warnings-as-errors"], ["--no-borrow-check"],
         ["--no-strict-v3"], ["--borrow-check=on", "--elide-checks"],
         ["--borrow-check=on", "--caps-limit=vendor/lib/=none"]]
TYPES = ["Int", "String", "Bool", "Float", "Int32", "UInt64", "[Int]", "Int?", "func(Int) -> Int"]
HEAD = re.compile(r"^(?:pub )?(?:nocopy )?(?:threadsafe )?(?:func|object|patch|interface|enum|val|var|test)\b")


def run(cmd, cwd, **extra):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("IRON_CHECK_REUSE", "IRON_CHECK_IFACES"))}
    env.update(extra, IRON_BORROW_CACHE_MIN_FUNCS="0")
    if LEAVE_OUT:
        env["IRON_CHECK_REUSE_LEAVE_OUT"] = LEAVE_OUT[0]
    try:
        p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return None, b"", b"timeout"
    return p.returncode, p.stdout, p.stderr


# ── Programs of the corpus ─────────────────────────────────────────────────

def place_of(path, salt):
    """A number for `path` that no other file of the corpus changes."""
    return int.from_bytes(hashlib.blake2b(path.encode(), digest_size=8,
                                          key=salt.to_bytes(8, "little")).digest(), "little")


class Corpus:
    """The programs of the repository, by path. A draw takes the path with the
    highest hash beside a number of the generator: with one file more, one draw
    in as many as there are files takes another program, and the generator goes
    on as it did. An index into the list moved every draw with every new file."""

    def __init__(self, texts):
        self.texts = texts

    def draw(self, salt):
        return self.texts[max(self.texts, key=lambda path: place_of(path, salt))]


class Draws(random.Random):
    def choice(self, seq):
        return seq.draw(self.getrandbits(64)) if isinstance(seq, Corpus) else super().choice(seq)


# ── Edits of a text ────────────────────────────────────────────────────────

def blocks(lines):
    """The top-level declarations, each (first line, line after the last)."""
    starts = [i for i, l in enumerate(lines) if HEAD.match(l)]
    return [(s, starts[k + 1] if k + 1 < len(starts) else len(lines)) for k, s in enumerate(starts)]


def pick(rng, lines, pattern):
    found = [i for i, l in enumerate(lines) if re.search(pattern, l)]
    return rng.choice(found) if found else None


def swap_word(rng, line, pattern, new):
    found = list(re.finditer(pattern, line))
    if not found:
        return line
    m = rng.choice(found)
    return line[:m.start()] + new + line[m.end():]


def e_constant(rng, lines, others):
    i = pick(rng, lines, r"\b\d+\b")
    if i is not None:
        lines[i] = swap_word(rng, lines[i], r"\b\d+\b", str(rng.choice([0, 1, 7, 64, 100000])))


def e_drop_line(rng, lines, others):
    i = pick(rng, lines, r"^\s+\S")
    if i is not None:
        del lines[i]


def e_double_line(rng, lines, others):
    i = pick(rng, lines, r"^\s+[^{}]*$")
    if i is not None:
        lines.insert(i, lines[i])


def e_swap_lines(rng, lines, others):
    i = pick(rng, lines, r"^\s+[^{}]*$")
    if i is not None and i + 1 < len(lines):
        lines[i], lines[i + 1] = lines[i + 1], lines[i]


def e_name(rng, lines, others):
    names = re.findall(r"\b[A-Za-z_]\w*\b", "\n".join(lines))
    i = pick(rng, lines, r"\b[A-Za-z_]\w*\b")
    if i is not None:
        lines[i] = swap_word(rng, lines[i], r"\b[A-Za-z_]\w*\b", rng.choice(names))


def e_type(rng, lines, others):
    i = pick(rng, lines, r"(: |-> )[A-Z]\w*")
    if i is not None:
        lines[i] = swap_word(rng, lines[i], r"(?<=: )[A-Z]\w*|(?<=-> )[A-Z]\w*", rng.choice(TYPES))


def e_parameter(rng, lines, others):
    i = pick(rng, lines, r"\bfunc \w+\(")
    if i is not None:
        extra = rng.choice(["extra: Int", "var extra: Int", "extra: String"])
        lines[i] = re.sub(r"(\bfunc \w+\()(\)?)",
                          lambda m: m[1] + extra + (")" if m[2] else ", "), lines[i], count=1)


def e_modifier(rng, lines, others):
    i = pick(rng, lines, r"\b(pub|var|val|readonly|pure|nocopy|shared|copy)\b")
    if i is not None:
        lines[i] = swap_word(rng, lines[i], r"\b(pub |var |val |readonly |pure |nocopy |shared )",
                             rng.choice(["", "var ", "val ", "readonly "]))


def e_member(rng, lines, others):
    i = pick(rng, lines, r"^(pub )?(nocopy )?object \w+.*\{\s*$")
    if i is not None:
        lines.insert(i + 1, rng.choice([
            "    var added_field: Int = 1", "    val added_list: [Int] = []",
            '    drop { println("gone") }', "    func added() -> Int { return 3 }",
            "    pub func len() -> Int { return 0 }"]))


def e_impl(rng, lines, others):
    names = re.findall(r"^(?:pub )?interface (\w+)", "\n".join(lines), re.M)
    i = pick(rng, lines, r"^(pub )?object \w+ \{")
    if names and i is not None:
        lines[i] = re.sub(r"(object \w+) \{", r"\1 impl %s {" % rng.choice(names), lines[i])


def e_global(rng, lines, others):
    at = rng.choice([b[0] for b in blocks(lines)] or [0])
    names = re.findall(r"\b[a-z_]\w*\b", "\n".join(lines)) or ["x"]
    lines.insert(at, rng.choice(["var %s: Int = 5", "val %s: [Int] = [1, 2]", 'val %s = "text"',
                                 "func %s(a: Int) -> Int { return a }"]) % rng.choice(names))


def e_import(rng, lines, others):
    i = pick(rng, lines, r"^import \w+")
    if i is not None and rng.random() < 0.5:
        del lines[i]
    else:
        lines.insert(0, "import " + rng.choice(["math", "json", "time", "io", "log", "sync", "nowhere"]))


def e_directive(rng, lines, others):
    at = blocks(lines)
    if at:
        lines.insert(rng.choice(at)[0], rng.choice(["//iron:noborrow", "//iron:borrow",
                                                    "//iron:inline", "// only a comment", ""]))


def e_remove(rng, lines, others):
    at = blocks(lines)
    if len(at) > 1:
        a, b = rng.choice(at)
        del lines[a:b]


def e_double(rng, lines, others):
    at = blocks(lines)
    if at:
        a, b = rng.choice(at)
        copy = lines[a:b]
        m = re.search(r"\b(func|object|interface|enum) (\w+)", copy[0])
        if m and rng.random() < 0.7:
            copy = [re.sub(r"\b%s\b" % m[2], m[2] + "_2", l) for l in copy]
        lines[b:b] = copy


def e_move(rng, lines, others):
    at = blocks(lines)
    if len(at) > 1:
        a, b = rng.choice(at)
        moved = lines[a:b]
        del lines[a:b]
        to = rng.choice([x for x, _ in blocks(lines)] or [0])
        lines[to:to] = moved


def e_bring(rng, lines, others):
    other = rng.choice(others)
    at = blocks(other)
    if at:
        a, b = rng.choice(at)
        lines += other[a:b]


def e_task(rng, lines, others):
    i = pick(rng, lines, r"^\s+\w+\(.*\)\s*$")
    if i is not None:
        body = lines[i].strip()
        lines[i] = rng.choice(['    spawn("t") { %s }', "    parallel for t in 0..4 { %s }"]) % body


def e_probe(rng, lines, others):
    """A function that gets something to report by an edit it does not name
    (check_reuse_probes.py): first the program without it, later the edit."""
    text = "\n".join(lines)
    there = [(p, int(n)) for p in PROBES for n in
             (re.findall(r"^// probe %s (\d+)$" % re.escape(p.name), text, re.M) if p.base else [])]
    if there and rng.random() < 0.75:
        p, n = rng.choice(there)
        old, new = numbered(p.old, n), numbered(p.new, n)
        if old:
            text = text.replace(old, new) if old in text else text.replace(new, old)
        elif new in text:
            text = text.replace(new, "")
        else:
            text += "\n" + new
    else:
        p, n = rng.choice([p for p in PROBES if p.base]), rng.randrange(1000, 9999)
        text += "\n// probe %s %d\n%s" % (p.name, n, numbered(p.base, n))
    lines[:] = text.split("\n")


def e_attribute(rng, lines, others):
    """A word in front of a declaration, or taken from it."""
    i = pick(rng, lines, r"^\s*(\w+ )*(func|object|interface|var|val) \w+")
    if i is None:
        return
    m = re.match(r"^(\s*)((?:pub |threadsafe |nocopy |readonly |pure |static )*)(.*)$", lines[i])
    words = m[2].split()
    word = rng.choice(["pub", "threadsafe", "nocopy", "readonly", "pure"])
    words = [w for w in words if w != word] if word in words else \
        sorted(words + [word], key=["pub", "static", "threadsafe", "nocopy", "readonly", "pure"].index)
    lines[i] = m[1] + "".join(w + " " for w in words) + m[3]


def e_handle(rng, lines, others):
    """A field, parameter or result behind a handle, or no longer."""
    i = pick(rng, lines, r"(: |-> )(shared |weak |\*)?[A-Z]\w*")
    if i is not None:
        lines[i] = re.sub(r"(: |-> )(shared |weak |\*)?([A-Z]\w*)",
                          lambda m: m[1] + rng.choice(["", "shared ", "*", "?"]) + m[3],
                          lines[i], count=1)


def e_default(rng, lines, others):
    """The default of a parameter or field: given, changed or taken away."""
    i = pick(rng, lines, r"\b\w+: (Int|String|Bool)\b( = [^,){]+)?")
    if i is not None:
        value = {"Int": "7", "String": '"d"', "Bool": "true"}
        lines[i] = re.sub(r"(\b\w+: (Int|String|Bool)\b)( = [^,){]+)?",
                          lambda m: m[1] + ("" if m[3] and rng.random() < 0.5 else
                                            " = " + value[m[2]]), lines[i], count=1)


def e_enum(rng, lines, others):
    i = pick(rng, lines, r"^(pub )?enum \w+.*\{\s*$")
    if i is not None and i + 1 < len(lines):
        if rng.random() < 0.5:
            lines.insert(i + 1, rng.choice(["    Added,", "    Added(Int),", "    Added = 9,"]))
        else:
            lines[i + 1] = re.sub(r"(\w+)( = \d+|\([^)]*\))?", lambda m: m[1] + rng.choice(
                ["", " = 3", "(Int)", "([Int])"]), lines[i + 1], count=1)


def e_comptime(rng, lines, others):
    i = pick(rng, lines, r"^\s*(pub )?(val|var) \w+(: \w+)? = ")
    if i is not None:
        lines[i] = lines[i].replace(" = comptime ", " = ") if " = comptime " in lines[i] else \
            lines[i].replace(" = ", " = comptime ", 1)


def e_interface(rng, lines, others):
    """A method of an interface, with and without a default body."""
    i = pick(rng, lines, r"^(pub )?(threadsafe )?interface \w+ \{")
    if i is not None:
        method = rng.choice(["func asked() -> Int", "func given() -> Int { return 4 }",
                             "readonly func given() -> Int { return 5 }"])
        head, _, rest = lines[i].partition("{")
        lines[i:i + 1] = [head + "{ " + method] + ([rest] if rest.strip() else [])


def e_patch(rng, lines, others):
    """Something is added to a type from outside its declaration."""
    text = "\n".join(lines)
    types = re.findall(r"^(?:\w+ )*object (\w+) ", text, re.M) + ["Int", "String"]
    faces = re.findall(r"^(?:\w+ )*interface (\w+) ", text, re.M)
    lines += rng.choice([
        "patch object %s { readonly func patched() -> Int { return 1 } }",
        "patch object %s { drop { println(\"gone\") } }",
        "patch object %s { pub func to_string() -> String { return \"p\" } }",
        "patch object %%s impl %s { }" % rng.choice(faces or ["Hashable"]),
    ]).replace("%s", rng.choice(types)).split("\n")


EDITS = [e_probe] * 5 + [
         e_attribute, e_attribute, e_handle, e_default, e_enum, e_comptime, e_interface, e_patch,
         e_constant, e_constant, e_drop_line, e_drop_line, e_double_line, e_swap_lines, e_name,
         e_name, e_type, e_type, e_parameter, e_modifier, e_member, e_member, e_impl, e_global,
         e_global, e_import, e_directive, e_remove, e_double, e_move, e_bring, e_bring, e_task]


# ── One program ────────────────────────────────────────────────────────────

class Result:
    def __init__(self):
        self.problems, self.checks, self.left_out, self.reused, self.broken = [], 0, 0, 0, 0
        self.last_failed, self.turned = False, 0


def compare(res, what, full_cmd, cmd, cwd, verify, forget=None):
    full = run(full_cmd, cwd, IRON_CHECK_REUSE="off")
    if forget:
        forget()
    kept = run(cmd, cwd, IRON_CHECK_REUSE_TRACE="1")
    res.checks += 1
    res.last_failed = full[0] != 0
    res.broken += full[0] != 0
    # An analysis done again says so twice: the last one counts.
    left = [int(m[1]) for m in TRACE.findall(kept[2])]
    if left and left[-1]:
        res.left_out += left[-1]
        res.reused += 1
    kept = (kept[0], kept[1], OURS.sub(b"", kept[2]))
    if full != kept or full[0] is None or full[0] < 0:
        res.problems.append("%s\n--- full: exit %s\n%s\n--- with the table: exit %s\n%s" % (
            what, full[0], b"".join(full[1:])[-1500:].decode(errors="replace"),
            kept[0], b"".join(kept[1:])[-1500:].decode(errors="replace")))
    if verify:
        if forget:
            forget()
        held = run(cmd, cwd, IRON_CHECK_REUSE="verify")
        if held != full:
            res.problems.append("%s\n--- verify: exit %s\n%s" % (
                what, held[0], held[2][-1500:].decode(errors="replace")))


def one_program(ironc, texts, seed, edits):
    rng, res = Draws(seed), Result()
    lines, flags, name = [], FLAGS[1], "prog.iron"
    done, history = [], []
    with tempfile.TemporaryDirectory(prefix="iron-reuse-") as cwd:
        table = os.path.join(cwd, "table")
        for _ in range(40):   # a program without errors to start from
            lines = list(rng.choice(texts))
            with open(os.path.join(cwd, name), "w", encoding="utf-8") as f:
                f.write("\n".join(lines))
            if run([ironc, "check", "--borrow-check=on", name], cwd)[0] == 0:
                break
        for step in range(edits + 1):
            if step:
                history.append((list(lines), flags, name))
                roll = rng.random()
                if roll < 0.06:
                    flags = rng.choice(FLAGS)
                    done.append("flags %s" % flags)
                elif roll < 0.10:
                    name = rng.choice(["prog.iron", "other.iron"])
                    done.append("name %s" % name)
                else:
                    edit = rng.choice(EDITS)
                    edit(rng, lines, texts)
                    done.append(edit.__name__)
            with open(os.path.join(cwd, name), "w", encoding="utf-8") as f:
                f.write("\n".join(lines))
            cmd = [ironc, "check"] + flags + ["--borrow-cache-dir=" + table, name]
            full = [ironc, "check"] + flags + ["--no-borrow-cache", name]
            before = len(res.problems)
            compare(res, "seed %d, after %s" % (seed, ", ".join(done) or "nothing"), full, cmd, cwd,
                    step % 4 == 3)
            if len(res.problems) > before:
                res.problems[before] += "\n--- the program\n" + "\n".join(lines)
                break
            if history and rng.random() < (0.85 if res.last_failed else 0.2):
                lines, flags, name = history.pop()
                lines = list(lines)
                done.append("undone")
        file = os.path.join(table, "check-v1.bin")
        if not res.problems and os.path.exists(file):
            data = open(file, "rb").read()
            at = rng.randrange(len(data))
            for damage, bad in (("cut short", data[:at]), ("emptied", b""), ("longer", data + b"x"),
                                ("changed", data[:at] + bytes([data[at] ^ 16]) + data[at + 1:])):
                with open(file, "wb") as f:
                    f.write(bad)
                kept = Result()
                compare(kept, "seed %d, table %s" % (seed, damage), full, cmd, cwd, False)
                res.problems += kept.problems
                if kept.left_out:
                    res.problems.append("seed %d: a table %s was used" % (seed, damage))
    return res


# ── A package ──────────────────────────────────────────────────────────────

PACKAGE = {
    "iron.toml": '[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\nlib = "vendor/lib"\n',
    "src/main.iron": """\
import shapes
func main() {
    val b = make_box(3)
    println("{b.area()} {lib_twice(b.w)} {total([b, make_box(4)])}")
}
""",
    "src/shapes.iron": """\
pub interface Shape { func area() -> Int }
pub object Box impl Shape {
    pub val w: Int
    func area() -> Int { return self.w * self.w }
}
pub func make_box(w: Int) -> Box { return Box(w) }
pub func total(list: [Box]) -> Int {
    var sum = 0
    for b in list { sum += b.area() }
    return sum
}
""",
    "vendor/lib/iron.toml": '[package]\nname = "lib"\nversion = "0.1.0"\ntype = "lib"\n',
    "vendor/lib/src/lib.iron": """\
val factor: Int = 2
pub func lib_twice(x: Int) -> Int { return x * factor }
""",
}


def one_turn(ironc, path, seed):
    """`path` has an error: found again after an edit elsewhere hid it?"""
    rng, res = random.Random(seed), Result()
    with open(path, encoding="utf-8", errors="replace") as f:
        wrong = f.read().split("\n")
    with tempfile.TemporaryDirectory(prefix="iron-reuse-") as cwd:
        table, prog = os.path.join(cwd, "table"), os.path.join(cwd, "prog.iron")
        cmd = [ironc, "check", "--borrow-check=on", "--borrow-cache-dir=" + table, "prog.iron"]
        full = [ironc, "check", "--borrow-check=on", "--no-borrow-cache", "prog.iron"]

        def put(lines):
            with open(prog, "w", encoding="utf-8") as f:
                f.write("\n".join(lines))

        put(wrong)
        said = run(full, cwd, IRON_CHECK_REUSE="off")
        at = [int(n) for n in re.findall(rb"^\S*prog\.iron:(\d+)", said[2], re.M)] or \
             [int(n) for n in re.findall(rb"prog\.iron:(\d+)", said[2])]
        if said[0] != 1 or not at:
            return res
        here = [b for b in blocks(wrong) if any(b[0] < n <= b[1] for n in at)]
        others = [b for b in blocks(wrong) if b not in here]
        # Best one that the function with the error names.
        words = set(re.findall(r"\w+", " ".join("\n".join(wrong[a:b]) for a, b in here)))
        others = [b for b in others if words & set(re.findall(
            r"\b(?:func|object|interface|enum|val|var) (?:\w+\.)?(\w+)", "\n".join(wrong[b[0]:b[1]])))] \
            or others
        found = 0
        for _ in range(20 if others else 0):
            a, b = rng.choice(others)
            part = wrong[a:b]
            edit = rng.choice(EDITS + [e_drop_line, e_type, e_modifier] * 4)
            edit(rng, part, [wrong])
            right = wrong[:a] + part + wrong[b:]
            if right == wrong:
                continue
            put(right)
            if run(cmd, cwd)[0] != 0:
                continue
            put(wrong)
            compare(res, "%s: right after %s of line %d, then as it was" % (path, edit.__name__, a + 1),
                    full, cmd, cwd, False)
            res.turned += 1
            found += 1
            if res.problems:
                res.problems[0] += "\n--- the right program\n" + "\n".join(right)
            if res.problems or found == 3:
                break
    return res


def one_package(iron, texts, seed, edits, project):
    rng, res = Draws(seed), Result()
    done, history = [], []
    with tempfile.TemporaryDirectory(prefix="iron-reuse-") as top:
        root = os.path.join(top, "app")
        if project:
            shutil.copytree(project, root, ignore=shutil.ignore_patterns("target", ".git"))
        else:
            for rel, text in PACKAGE.items():
                os.makedirs(os.path.dirname(os.path.join(root, rel)), exist_ok=True)
                with open(os.path.join(root, rel), "w", encoding="utf-8") as f:
                    f.write(text)

        def forget():
            """The kept results of whole commands (cli/result_cache.h)."""
            cache = os.path.join(root, "target", ".iron-cache")
            for entry in os.listdir(cache) if os.path.isdir(cache) else []:
                if entry != "borrow":
                    shutil.rmtree(os.path.join(cache, entry), ignore_errors=True)

        def sources():
            return sorted(os.path.join(d, f) for d, _, fs in os.walk(root) for f in fs
                          if f.endswith(".iron") and "/target" not in d[len(root):])

        def undo():
            for path, text in reversed(history.pop()):
                if text is None:
                    os.unlink(path)
                else:
                    with open(path, "w", encoding="utf-8") as f:
                        f.write(text)

        def write(change, path, text):
            old = open(path, encoding="utf-8").read() if os.path.exists(path) else None
            change.append((path, old))
            if text is None:
                os.unlink(path)
            else:
                with open(path, "w", encoding="utf-8") as f:
                    f.write(text)

        flags = []
        for step in range(edits + 1):
            if step:
                change, roll, files = [], rng.random(), sources()
                path = rng.choice(files)
                if roll < 0.06:
                    flags = rng.choice(FLAGS[:4])
                    done.append("flags %s" % flags)
                elif roll < 0.14:
                    toml = os.path.join(root, "iron.toml")
                    extra = rng.choice(['\n[borrow]\ncheck = "strict"\n', '\n[borrow]\ncheck = "off"\n',
                                        "\n# a comment\n"])
                    write(change, toml, open(toml, encoding="utf-8").read() + extra)
                    done.append("iron.toml")
                elif roll < 0.22:
                    text = open(path, encoding="utf-8").read()
                    write(change, path, None)
                    write(change, path[:-5] + "_moved.iron", text)
                    done.append("renamed " + os.path.basename(path))
                elif roll < 0.28:
                    write(change, os.path.join(root, "src", "added_%d.iron" % step),
                          "pub func make_box(w: Int) -> Int { return w }\n")
                    done.append("a new file")
                else:
                    edit = rng.choice(EDITS)
                    lines = open(path, encoding="utf-8").read().split("\n")
                    edit(rng, lines, texts)
                    write(change, path, "\n".join(lines))
                    done.append("%s in %s" % (edit.__name__, os.path.basename(path)))
                history.append(change)
            before = len(res.problems)
            compare(res, "seed %d, package, after %s" % (seed, ", ".join(done) or "nothing"),
                    [iron, "check", "--no-cache"] + flags, [iron, "check"] + flags, root,
                    step % 4 == 3, forget)
            if len(res.problems) > before:
                break
            while history and rng.random() < (0.85 if res.last_failed else 0.2):
                undo()
                done.append("undone")
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--programs", type=int, default=60)
    ap.add_argument("--packages", type=int, default=6)
    ap.add_argument("--turns", type=int, default=400, help="programs with an error to try; 0: all")
    ap.add_argument("--edits", type=int, default=12)
    ap.add_argument("--seed", type=int, default=3515)
    ap.add_argument("--iron", default="")
    ap.add_argument("--project", default="")
    ap.add_argument("--leave-out", help="with ironc_reuse_mutant: the part of the key to do "
                    "without; the test should fail (check_reuse_parts.py)")
    a = ap.parse_args()
    LEAVE_OUT.extend([a.leave_out] if a.leave_out else [])
    ironc = os.path.abspath(a.ironc)
    iron = os.path.abspath(a.iron or os.path.join(os.path.dirname(ironc), "iron"))
    texts, files = {}, corpus(a.src)
    refused = [f for f in files if "fail" in f or "error" in f or "reject" in f]
    refused.sort(key=lambda f: place_of(f, a.seed))
    if a.turns:
        refused = refused[:a.turns]
    for rel in files:
        with open(os.path.join(a.src, rel), encoding="utf-8", errors="replace") as f:
            text = f.read()
        if 3 <= text.count("func ") and len(text) < 60000:
            texts[rel] = text.split("\n")
    texts = Corpus(texts)
    total = Result()
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        work = [ex.submit(one_program, ironc, texts, a.seed + i, a.edits) for i in range(a.programs)]
        work += [ex.submit(one_package, iron, texts, a.seed + i, a.edits, a.project)
                 for i in range(a.packages)]
        work += [ex.submit(one_turn, ironc, os.path.join(os.path.abspath(a.src), rel), place_of(rel, a.seed + 1))
                 for rel in refused]
        for f in concurrent.futures.as_completed(work):
            r = f.result()
            for p in r.problems:
                print("FAIL " + p, flush=True)
            total.problems += r.problems
            for k in ("checks", "left_out", "reused", "broken", "turned"):
                setattr(total, k, getattr(total, k) + getattr(r, k))
    if not total.reused or (refused and not total.turned):
        print("FAIL no function was left out, or no error hidden and found: the test shows nothing")
        raise SystemExit(1)
    if total.problems:
        raise SystemExit(1)
    print("check_reuse_edits OK: %d states checked (%d with errors), %d of them with functions left "
          "out, %d functions in all; %d errors hidden by an edit elsewhere and found again" %
          (total.checks, total.broken, total.reused, total.left_out, total.turned))


if __name__ == "__main__":
    main()
