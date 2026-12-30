#!/usr/bin/env python3
"""c_parity.py WHOLE.c PRUNED.c -- the C of a program checked against the
whole ml operator file and against the operators it names (#1250).

The emitter writes a declaration for every type the program declares, so
the whole file brings thousands of declarations nothing uses. The C is
compared declaration by declaration (top-level chunks, order aside):

  - every declaration of the pruned C is in the whole C, byte for byte;
  - every declaration only in the whole C names something the pruned C
    never mentions (a type or function of a pruned operator), or is a
    helper of a type the pruned C has too (an optional's copy and drop, a
    list's free and clone) that only left-out code called.

A type tag's value (`#define IRON_TAG_T n`) is its place among the
program's types, which moves with the types before it; it is compared
without the number (the C uses the macro). A string literal's id
(`_iron_lit_n`) is likewise its place among the literals; it is replaced
by one derived from the body of the literal's getter. Block labels carry a counter
that runs over the whole program; they are numbered within each
declaration.

Exit 0 when both hold, else print the offending declarations and exit 1.
"""
import hashlib
import re
import sys

IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
# The value helpers the emitter writes for a type when some code uses them.
# A list type's declaration and implementation macros, written when some
# code uses the list type.
LIST_DECL = re.compile(r"^IRON_LIST_\w+\((\w+),")
TYPE_HELPER = re.compile(r"^(?:static )?(?:inline )?[\w ]+?\*? ?(Iron_(?:Optional|List)_\w+_(?:copied|drop|free|clone))\(")
# A question about calls that are still running, defined away in a program
# whose code sets none up (emit_pin_questions in emit_c.c). Fewer operators
# can leave a program with nothing to ask where the whole file has something;
# test_optional_pin_memcheck holds the definitions to that.
NO_QUESTION = re.compile(r"^\s*#define (IRON_\w+)\(.*/\* (?:nothing|no call) here .*\*/\s*$")
# The value names of a function's boxed slots are macros, undefined after its
# body (emit_func_body_into in emit_c.c). Such a line belongs to the function, whose
# own text, with the #define, is compared: by itself it names nothing, and the
# last one of its number may stand after a function the pruned C leaves out.
VALUE_UNDEF = re.compile(r"^\s*#undef _v\d+(?:_box)?\s*$")
# A type's tag is its place among the program's types: the C names it by
# the macro, whose value moves with the types before it.
TAG = re.compile(r"^(#define IRON_TAG_\w+) \d+$", re.M)


# A literal's getter, whatever it returns: static bytes since #2820, a
# call of iron_string_from_literal before.
LIT_DEF = re.compile(r"_iron_lit_(\d+)_get\(void\) \{\n(.*?)\n\}", re.S)
LIT_USE = re.compile(r"\b_iron_lit_(\d+)(?![0-9])")


def canon_literals(text):
    """A string literal's id is its place among the program's literals;
    name each by its content instead."""
    names = {}
    for m in LIT_DEF.finditer(text):
        body = LIT_USE.sub("_iron_lit_N", m.group(2))
        names[m.group(1)] = "L" + hashlib.sha1(body.encode()).hexdigest()[:12]
    return LIT_USE.sub(lambda m: "_iron_lit_" + names.get(m.group(1), m.group(1)), text)


TASK = re.compile(r"\b__(spawn|lambda|pfor)_(\d+)(?![0-9])")
TASK_DEF = re.compile(r"\b__(spawn|lambda|pfor)_(\d+)\([^;{]*\) \{\n")
SITE = re.compile(r'#define IRON_SITE ("(?:[^"\\]|\\.)*", \d+)')


def canon_tasks(text):
    """The function of a spawned block (`__spawn_86`), of a lambda or of the
    body of a `parallel for` is numbered among all of the program's, the
    library's included. Name each by the source line its body starts at
    instead (the first IRON_SITE of its definition), so that a library
    lambda the whole file keeps and the pruned one does not leaves the
    others' names alone; one without a site is numbered by first use in
    the file."""
    ids = {}
    seen = {}
    for m in TASK_DEF.finditer(text):
        key = (m.group(1), m.group(2))
        if key in ids:
            continue
        site = SITE.search(text, m.end())
        if not site:
            continue
        h = hashlib.sha1(site.group(1).encode()).hexdigest()[:12]
        n = seen.get((m.group(1), h), 0)
        seen[(m.group(1), h)] = n + 1
        ids[key] = "S%s_%d" % (h, n)

    def sub(m):
        key = (m.group(1), m.group(2))
        if key not in ids:
            ids[key] = "T%d" % len(ids)
        return "__%s_%s" % (m.group(1), ids[key])
    return TASK.sub(sub, text)


LABEL = re.compile(r"\b([a-z][a-z_]*?)_(\d+)_b(\d+)\b")


def canon_labels(chunk):
    """Block labels (`if_then_567_b2`) carry a counter that runs over the
    whole program; number them by first use within the declaration."""
    ids = {}

    def sub(m):
        k = ids.setdefault(m.group(2), str(len(ids)))
        return "%s_%s_b%s" % (m.group(1), k, m.group(3))
    return LABEL.sub(sub, chunk)


def chunks(path):
    out, cur, depth = [], [], 0
    with open(path, errors="replace") as f:
        text = canon_tasks(canon_literals(f.read()))
        for line in text.splitlines(keepends=True):
            cur.append(line)
            depth += line.count("{") - line.count("}")
            s = line.rstrip()
            # A runtime macro line (IRON_LIST_DECL(T, T)) ends a
            # declaration too, though it has no semicolon: glued to the
            # next one, a type declared elsewhere in the other C would
            # make both differ.
            macro = s.startswith("IRON_") and s.endswith(")")
            if depth <= 0 and (s.endswith(";") or s.endswith("}") or s == "" or s.startswith("#") or macro):
                text = canon_labels(TAG.sub(r"\1 N", "".join(cur)))
                if text.strip():
                    out.append(text)
                cur, depth = [], 0
    if cur and "".join(cur).strip():
        out.append("".join(cur))
    return out


# The hold of a parameter for the length of the call, taken at the entry and
# given back at each exit.
HOLD = re.compile(r"^    (?:Iron_\w+_(copied|drop)|iron_string_(retain|release))\(&(_v\d+)\);$")
VALUE = re.compile(r"\b_v\d+\b")


def numbered(chunk):
    """The values of a function numbered by first use: a hold takes numbers
    of its own, so those after it differ."""
    ids = {}
    return VALUE.sub(lambda m: ids.setdefault(m.group(0), "_v#%d" % len(ids)), chunk)


def without_holds(whole, pruned):
    """A function takes no hold of a parameter that every caller of the
    program holds (#3526). A caller that does not may be a left-out operator:
    then the whole C has the hold and the pruned C does not. `whole` without
    the holds of the parameters that `pruned` holds nowhere, when it takes
    and gives back each of them."""
    w = whole.split("\n")
    params = set(VALUE.findall(next(l for l in w if l.strip())))
    kinds = {}
    for m in filter(None, map(HOLD.match, w)):
        if m.group(3) in params:
            kinds.setdefault(m.group(3), set()).add(m.group(1) or m.group(2))
    held = {m.group(3) for m in map(HOLD.match, pruned.split("\n")) if m}
    gone = {v for v, k in kinds.items() if k in ({"copied", "drop"}, {"retain", "release"}) and v not in held}
    return "\n".join(l for l in w if not (HOLD.match(l) and HOLD.match(l).group(3) in gone))


def signature(chunk):
    first = next((l for l in chunk.split("\n") if l.strip()), "")
    return first if first.endswith(") {") else None


def held_alike(whole, pruned):
    """The declarations of the whole C, each function that differs from the
    pruned one only by such holds as the pruned C has it."""
    fewer = {signature(c): c for c in set(pruned) - set(whole) if signature(c)}
    out = []
    for c in whole:
        p = fewer.get(signature(c))
        out.append(p if p and numbered(without_holds(c, p)) == numbered(p) else c)
    return out


def main():
    whole, pruned = chunks(sys.argv[1]), chunks(sys.argv[2])
    whole = held_alike(whole, pruned)
    # Sets: a declaration repeated (a prototype before each helper that
    # calls it) says nothing more the second time.
    ws, ps = ({c for c in cs if not VALUE_UNDEF.match(c)} for cs in (whole, pruned))
    bad = 0
    unasked = {m.group(1) for m in map(NO_QUESTION.match, ps) if m}
    for c in sorted(ps - ws):
        undefined = re.match(r"^\s*#undef (\w+)\s*$", c)
        if NO_QUESTION.match(c) or (undefined and undefined.group(1) in unasked):
            continue
        bad += 1
        print("only in the pruned C:\n" + c[:1500])
    known = set()
    for c in ps:
        known.update(IDENT.findall(c))
    for c in sorted(ws - ps):
        if c.strip() in ("#else", "#endif") or c.strip().startswith("#if defined(IRON_SIMD_BASELINE) ||"):
            # Between the two forms of a declaration (a vector type, a clone):
            # what the arms declare is compared by itself.
            continue
        h = TYPE_HELPER.match(c.strip())
        if h and h.group(1).rsplit("_", 1)[0] in known:
            continue
        ld = LIST_DECL.match(c.strip())
        if ld and ld.group(1) in known:
            continue
        if not set(IDENT.findall(c)) - known:
            bad += 1
            print("only in the whole C, naming nothing pruned:\n" + c[:1500])
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
