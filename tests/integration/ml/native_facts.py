#!/usr/bin/env python3
"""What the native entries of the ml library say of the tensors they are given
(#4184), which the thread rule believes.

  native_facts.py            every entry that takes the number of a tensor, a
                             module, an optimizer or an archive has a
                             `//iron:summary` line
  native_facts.py REF_OUT    and what LibTorch does in the parity cases of the
                             operators is in the lines: REF_OUT is what
                             parity/parity_ref.cpp prints. A result that is an
                             alias of an argument is handed on
                             (`hands-part(a>result)`). A line `  changed NAME`
                             of a case, which a copy of the program can print
                             after comparing its arguments with what they
                             were, needs `writes-within` or `updates`.
"""
import collections
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(ROOT, "src", "ml", "gen"))
import ml_ops  # noqa: E402

# Parameters that are a plain number, by name. A new name that is neither one
# of these nor has a line fails: say what the entry does with it.
NUMBERS = set("""
    values sizes size device_type device_index seed data i index flag precision n dtype code kind stat replicas rank
    nonlinearity growth_interval end_i start_i step_i window_length layout memory_format physical_layout stride
    m steps base high low generator row col offset from_ to type1 type2 scalar1_i scalar2_i s_i size_i min max
    fill_value_i end_kind start_kind step_kind fill_value_kind scalar1_kind scalar2_kind s_kind size_kind mode
""".split())


def parameters(text):
    """[name, type] of each parameter of what follows the `(` of a declaration."""
    parts, depth = [""], 1
    for ch in text:
        depth += ch in "(["
        depth -= ch in ")]"
        if depth == 0:
            break
        if ch == "," and depth == 1:
            parts.append("")
        else:
            parts[-1] += ch
    return [p.strip().split(": ", 1) for p in parts if p.strip()]


def declarations():
    """(file, line, name, parameters, summary or None) of every native entry."""
    for path in sorted(glob.glob(os.path.join(ROOT, "src", "stdlib", "ml*.iron"))):
        inside, above = False, ""
        with open(path, encoding="utf-8") as f:
            for number, line in enumerate(f, 1):
                if re.match(r"(patch )?object MlNative\b", line):
                    inside = True
                elif line.startswith("}"):
                    inside = False
                m = re.match(r"    static func (\w+)\((.*) \{\}$", line)
                if inside and m:
                    params = parameters(m[2])
                    said = re.match(r"\s*//iron:summary (.*)", above)
                    yield os.path.basename(path), number, m[1], params, said and said[1].strip()
                above = line


def check_lines():
    bad = total = 0
    for name, number, entry, params, said in declarations():
        total += 1
        known = {p[0] for p in params}
        for word in re.findall(r"[(>](\w+)", said or ""):
            if word != "result" and word not in known:
                bad += 1
                print("FAIL %s:%d: %s: the summary names `%s`, which is no parameter" % (name, number, entry, word))
        unknown = [p for p, t in params if re.fullmatch(r"\[?Int\??\]?", t) and p not in NUMBERS]
        # `m` is a size of `eye` and a module of a layer: the prefix tells them apart.
        if not entry.startswith("op_"):
            unknown += [p for p, t in params if p == "m"]
        if said is None and unknown:
            bad += 1
            print("FAIL %s:%d: %s takes %s and has no //iron:summary line" % (name, number, entry, ", ".join(unknown)))
    print("%d native entries" % total)
    return bad


def check_cases(path):
    ops = {op.schema.id: op for op in ml_ops.plan(ml_ops.read_inventory(), ml_ops.read_policy())}
    policy = ml_ops.read_policy()
    seen = collections.defaultdict(lambda: (set(), set()))
    cases, sid = 0, None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("case "):
                sid = line.split()[2]
                cases += 1
            elif re.match(r"  r\d+ ", line):
                found = re.search(r" alias=\[(.*?)\] values=", line)
                seen[sid][0].update(n for n in (found[1].split(",") if found else []) if n)
            elif line.startswith("  changed "):
                seen[sid][1].add(line.split()[1])
    bad = 0
    for sid, (aliases, changed) in sorted(seen.items()):
        slots, said = ml_ops.tensor_slots(ops[sid]), ml_ops.storage_facts(ops[sid], policy)
        for what, names, facts in (("returns the storage of", aliases, ["hands-part(%s>result)"]),
                                   ("changes", changed, ["writes-within(%s)", "updates(%s)"])):
            for name in sorted(names):
                slot = slots[re.sub(r"\W.*", "", name)][1]
                if not any(f % slot in said for f in facts):
                    bad += 1
                    print("FAIL %s: LibTorch %s `%s`, and the entry says: %s" % (sid, what, name, said))
    print("%d parity cases of %d operators, %d with an alias, %d that change an argument" % (
        cases, len(seen), sum(1 for a, _ in seen.values() if a), sum(1 for _, c in seen.values() if c)))
    if not cases:
        print("FAIL no parity case in %s" % path)
        bad += 1
    return bad


def main():
    bad = check_lines()
    if len(sys.argv) > 1:
        bad += check_cases(sys.argv[1])
    print("native facts: %s" % ("%d wrong" % bad if bad else "OK"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
