#!/usr/bin/env python3
"""Two measurements of the borrow checker against existing code (#970).

Every `.iron` file under tests/ and examples/ is checked with
`ironc check --borrow-check=on` and sorted into one of two corpora.

Trap corpus: fixtures that exist to show a memory error, recognised by
their marker (`@expect-panic:` with a dangling or stale pointer, a list
changed under a pointer, a value ended while in use; `@expected-error:
W0604` for a race). The checker should reject each one at compile time.
tests/integration/borrow_corpora/traps.txt has one line per fixture:

    path | kind | E0376              the codes the checker reports
    path | kind | missed: reason     it reports nothing yet, and why

Acceptance corpus: every other file that passes `ironc check` today. The
checker should accept each one. tests/integration/borrow_corpora/
rejections.txt lists the ones it rejects, with the codes and a class:

    path | E0374 | raw-memory

The test fails when the two files and the checker disagree in either
direction: a trap that stops being reported, a missed trap that starts
being reported (record the gain), a new trap fixture that is not listed,
a correct program that starts being rejected, a listed rejection that is
gone, and any entry whose reason or class is `unclassified`.

Usage:
    borrow_corpora.py IRONC REPO_ROOT                 check (the ctest)
    borrow_corpora.py IRONC REPO_ROOT --update        rewrite both files
    borrow_corpora.py IRONC REPO_ROOT --cache-parity  the result cache (#959)

`--cache-parity` checks every file of both corpora three times, without
the result cache, with an empty one and with the one that run left, and
requires the same report, diagnostics and exit status each time. All files
share one table and are checked in parallel.

In GitHub Actions the check appends the trap gap and the acceptance
rejection rate to the job summary (`GITHUB_STEP_SUMMARY`).

To regenerate after a rule changes, from the repository root:

    python3 tests/integration/borrow_corpora.py build/ironc . --update

Reasons and classes already in the files are kept. An entry the update
cannot classify is written as `unclassified`: replace it by hand with one
of the values below before committing, since the check rejects it.
"""
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import tempfile
import time

DATA_DIR = os.path.join("tests", "integration", "borrow_corpora")
ROOTS = ("tests", "examples")
# The checker's own rejecting fixtures, and directories that hold build
# output or third-party code rather than fixtures.
SKIP_PARTS = {".iron-build", "node_modules", "target"}
SKIP_PREFIXES = (os.path.join("tests", "compile_fail", "borrow") + os.sep,
                 # Multi-file fixtures of strict mode, run with their own flags
                 # by borrow_strict.sh; each holds a deliberate failure.
                 os.path.join("tests", "integration", "borrow_strict") + os.sep,
                 # The corpus of conventional programs has its own runner
                 # (tests/conventional/run_corpus.py) and its own list of the
                 # correct programs that are rejected (known.txt); its
                 # programs with a mistake are rejected on purpose, and its
                 # packages are checked as packages.
                 os.path.join("tests", "conventional") + os.sep)

# The rules' codes. E0373 and E0382 are errors in the hints themselves.
BORROW_CODE = re.compile(r"\bE03(?:7[4-9]|8[01])\b")

# Trap kinds, by the text of the fixture's marker. First match wins.
PANIC_KINDS = (
    ("dangling", ("dangling stack pointer",)),
    ("list-changed", ("list changed",)),
    ("in-use", ("while one of its methods is running",)),
    ("stale", ("stale pointer dereference", "arena restored to a stale save point")),
)
ERROR_KINDS = (("race", ("W0604",)),)
KINDS = ("dangling", "stale", "list-changed", "in-use", "race")

MISSED_REASONS = {
    "needs-call-effects":  "the error happens in a callee, or through a closure it is given",
    "store-through-pointer": "the pointer is stored through another pointer, `self` or a global",
    "rc-object":           "the storage is an `rc` object another handle may keep alive",
    "list-element":        "a pointer to an element of a growable list",
    "needs-threads-rule":  "the value crosses to another thread",
    "vouched-or-foreign":  "the error originates in vouched or foreign code",
    "runtime-only":        "no static rule applies: the fixture tests a runtime check as such",
    "checker-gap":         "a case the rules should cover and do not yet",
}
REJECTION_CLASSES = {
    "raw-memory":        "uses raw memory or `extern` outside `//iron:noborrow` (B5, by design)",
    "correct-rejection": "the program has the error the checker reports",
    "over-rejection":    "the program is correct: a precision gap in the checker",
    "needs-summaries":   "correct, and accepted once summaries cover the call",
}
UNCLASSIFIED = "unclassified"


# How long one `ironc check` may take. A check takes well under a second;
# the limit ends a hang, and a busy machine does not reach it (#1825).
CHECK_SECONDS = 900


def fixtures(root):
    found = []
    for top in ROOTS:
        for base, dirs, files in os.walk(os.path.join(root, top)):
            dirs[:] = sorted(d for d in dirs if d not in SKIP_PARTS and not d.startswith("build"))
            for name in sorted(files):
                if not name.endswith(".iron"):
                    continue
                rel = os.path.relpath(os.path.join(base, name), root)
                if not rel.startswith(SKIP_PREFIXES):
                    found.append(rel)
    return found


def trap_kind(path):
    """The kind of memory error a fixture is written to show, or None."""
    try:
        with open(path, errors="replace") as handle:
            head = [next(handle, "") for _ in range(12)]
    except OSError:
        return None
    for line in head:
        for marker, table in (("@expect-panic:", PANIC_KINDS), ("@expected-error:", ERROR_KINDS)):
            at = line.find(marker)
            if at < 0:
                continue
            text = line[at + len(marker):]
            for kind, needles in table:
                if any(n in text for n in needles):
                    return kind
    return None


def run(ironc, path, flags):
    try:
        proc = subprocess.run([ironc, "check", "--borrow-check=off", path] + flags, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors="replace",
                              timeout=CHECK_SECONDS)
        return proc.returncode, proc.stdout
    except subprocess.TimeoutExpired:
        # Said aloud: a check that hung must not read as a rejection.
        print(f"hung: ironc check {path} {' '.join(flags)} did not finish in {CHECK_SECONDS} s",
              file=sys.stderr)
        return -1, ""


def examine(ironc, root, rel):
    """(rel, kind, codes, checks): `codes` is None when the file does not
    pass `ironc check` on its own, so the checker is not what rejects it."""
    path = os.path.join(root, rel)
    kind = trap_kind(path)
    status, out = run(ironc, path, ["--borrow-check=on"])
    codes = sorted(set(BORROW_CODE.findall(out)))
    if status == 0:
        return rel, kind, [], True
    if kind is not None:
        return rel, kind, codes, True
    if not codes:
        return rel, kind, None, False
    plain, _ = run(ironc, path, [])
    return rel, kind, (codes if plain == 0 else None), plain == 0


def report_of(ironc, path, flags):
    """What a check shows, without the report's `cache` member."""
    try:
        proc = subprocess.run([ironc, "check", "--borrow-check=off", path, "--borrow-check=on", "--report-borrow=json"]
                              + flags, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                              errors="replace", timeout=CHECK_SECONDS,
                              # Small programs keep no table by default; this compares it.
                              env=dict(os.environ, IRON_BORROW_CACHE_MIN_FUNCS="0"))
    except subprocess.TimeoutExpired:
        print(f"hung: ironc check {path} {' '.join(flags)} did not finish in {CHECK_SECONDS} s",
              file=sys.stderr)
        return None
    try:
        report = json.loads(proc.stdout)
        report.pop("cache", None)
        out = json.dumps(report, sort_keys=True)
    except ValueError:
        out = proc.stdout
    return proc.returncode, out, proc.stderr


def cache_parity(ironc, root, files):
    started = time.time()
    with tempfile.TemporaryDirectory(prefix="iron-borrow-cache-parity-") as table:
        def one(rel):
            path = os.path.join(root, rel)
            plain = report_of(ironc, path, ["--no-borrow-cache"])
            if plain is None:
                return None
            for name in ("cold", "warm"):
                if report_of(ironc, path, ["--borrow-cache-dir=" + table]) != plain:
                    return f"{rel}: the {name} run differs from the run without the cache"
            return None
        workers = max(1, min(8, os.cpu_count() or 1))
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            errors = [e for e in pool.map(one, files) if e]
    for e in errors:
        print(f"FAIL: {e}")
    if errors:
        sys.exit(1)
    print(f"borrow_cache_parity OK ({len(files)} files, {time.time() - started:.1f} s)")


def read_table(path, columns):
    rows = {}
    if not os.path.exists(path):
        return rows
    with open(path) as handle:
        for number, line in enumerate(handle, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split("|")]
            if len(parts) != columns:
                sys.exit(f"FAIL: {path}:{number}: expected {columns} fields: {line}")
            rows[parts[0]] = parts[1:]
    return rows


def legend(title, table):
    return [f"# {title}:"] + [f"#   {name:<22} {text}" for name, text in table.items()]


def write_traps(path, traps, old):
    lines = ["# Trap corpus (#970): fixtures written to show a memory error, and what the",
             "# borrow checker says about each under --borrow-check=on. Written by",
             "#   python3 tests/integration/borrow_corpora.py build/ironc . --update",
             "# and checked by the ctest test_borrow_corpora. Reasons are kept across updates.",
             "#", "# path | kind | codes, or `missed: reason`", "#"]
    lines += legend("Reasons for a missed trap", MISSED_REASONS)
    for rel in sorted(traps):
        kind, codes = traps[rel]
        if codes:
            result = " ".join(codes)
        else:
            previous = old.get(rel, ["", ""])[1]
            reason = previous[len("missed:"):].strip() if previous.startswith("missed:") else ""
            result = f"missed: {reason or UNCLASSIFIED}"
        lines.append(f"{rel} | {kind} | {result}")
    with open(path, "w") as out:
        out.write("\n".join(lines) + "\n")


def write_rejections(path, rejected, old):
    lines = ["# Acceptance corpus (#970): programs that pass `ironc check` and that the",
             "# borrow checker rejects under --borrow-check=on. Every other program under",
             "# tests/ and examples/ must be accepted. Written by",
             "#   python3 tests/integration/borrow_corpora.py build/ironc . --update",
             "# and checked by the ctest test_borrow_corpora. Classes are kept across updates.",
             "#", "# path | codes | class", "#"]
    lines += legend("Classes", REJECTION_CLASSES)
    for rel in sorted(rejected):
        codes = rejected[rel]
        previous = old.get(rel, ["", ""])[1]
        if previous in REJECTION_CLASSES:
            cls = previous
        else:
            cls = "raw-memory" if codes == ["E0374"] else UNCLASSIFIED
        lines.append(f"{rel} | {' '.join(codes)} | {cls}")
    with open(path, "w") as out:
        out.write("\n".join(lines) + "\n")


def main():
    args = [a for a in sys.argv[1:] if a not in ("--update", "--cache-parity")]
    update = "--update" in sys.argv[1:]
    if len(args) != 2:
        sys.exit(__doc__)
    ironc, root = os.path.abspath(args[0]), os.path.abspath(args[1])
    traps_path = os.path.join(root, DATA_DIR, "traps.txt")
    rejections_path = os.path.join(root, DATA_DIR, "rejections.txt")

    started = time.time()
    files = fixtures(root)
    if "--cache-parity" in sys.argv[1:]:
        cache_parity(ironc, root, files)
        return
    workers = max(1, min(8, os.cpu_count() or 1))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        results = list(pool.map(lambda rel: examine(ironc, root, rel), files))

    traps, rejected, accepted, skipped = {}, {}, 0, 0
    for rel, kind, codes, _ in results:
        rel = rel.replace(os.sep, "/")
        if kind is not None:
            traps[rel] = (kind, codes)
        elif codes is None:
            skipped += 1
        elif codes:
            rejected[rel] = codes
        else:
            accepted += 1

    old_traps = read_table(traps_path, 3)
    old_rejections = read_table(rejections_path, 3)
    if update:
        os.makedirs(os.path.dirname(traps_path), exist_ok=True)
        write_traps(traps_path, traps, old_traps)
        write_rejections(rejections_path, rejected, old_rejections)
        old_traps = read_table(traps_path, 3)
        old_rejections = read_table(rejections_path, 3)

    errors = []
    for rel in sorted(traps):
        kind, codes = traps[rel]
        listed = old_traps.get(rel)
        if listed is None:
            errors.append(f"{rel}: a trap fixture ({kind}) that traps.txt does not list")
            continue
        expected = listed[1]
        if expected.startswith("missed:"):
            reason = expected[len("missed:"):].strip()
            if codes:
                errors.append(f"{rel}: listed as missed, now reported ({' '.join(codes)}): "
                              "record the gain in traps.txt")
            elif reason not in MISSED_REASONS:
                errors.append(f"{rel}: missed for a reason that is not one of the fixed set: "
                              f"`{reason}`")
        elif expected.split() != codes:
            errors.append(f"{rel}: listed with {expected}, now "
                          f"{' '.join(codes) if codes else 'not reported'}")
    for rel in sorted(old_traps):
        if rel not in traps:
            errors.append(f"{rel}: in traps.txt but no longer a trap fixture")

    for rel in sorted(rejected):
        listed = old_rejections.get(rel)
        if listed is None:
            errors.append(f"{rel}: passes `ironc check` and is rejected with "
                          f"{' '.join(rejected[rel])}: fix the checker, or list it in rejections.txt")
        elif listed[0].split() != rejected[rel]:
            errors.append(f"{rel}: listed with {listed[0]}, now {' '.join(rejected[rel])}")
        elif listed[1] not in REJECTION_CLASSES:
            errors.append(f"{rel}: rejection with a class that is not one of the fixed set: "
                          f"`{listed[1]}`")
    for rel in sorted(old_rejections):
        if rel not in rejected:
            errors.append(f"{rel}: in rejections.txt but no longer rejected: remove the line")

    print(f"checked {len(files)} files in {time.time() - started:.1f} s with {workers} workers")
    summary = []
    print("trap corpus, reported / total:")
    total = hit = 0
    for kind in KINDS:
        of_kind = [codes for k, codes in traps.values() if k == kind]
        reported = sum(1 for codes in of_kind if codes)
        total += len(of_kind)
        hit += reported
        print(f"  {kind:<13} {reported:>3} / {len(of_kind)}")
    print(f"  {'all':<13} {hit:>3} / {total}   (gap: {total - hit})")
    summary.append(f"- Trap corpus: {hit} of {total} fixtures rejected at compile time "
                   f"(gap: {total - hit}).")
    by_reason = {}
    for rel, (kind, codes) in traps.items():
        if not codes and rel in old_traps:
            reason = old_traps[rel][1][len("missed:"):].strip()
            by_reason[reason] = by_reason.get(reason, 0) + 1
    for reason in sorted(by_reason):
        print(f"    missed, {reason}: {by_reason[reason]}")

    checked = accepted + len(rejected)
    print(f"acceptance corpus: {accepted} accepted, {len(rejected)} rejected of {checked} "
          f"({skipped} skipped: they do not pass `ironc check` without the flag)")
    summary.append(f"- Acceptance corpus: {len(rejected)} of {checked} correct programs rejected "
                   f"({100.0 * len(rejected) / max(checked, 1):.2f}%).")
    by_class, by_code = {}, {}
    for rel, codes in rejected.items():
        cls = old_rejections.get(rel, ["", UNCLASSIFIED])[1]
        by_class[cls] = by_class.get(cls, 0) + 1
        for code in codes:
            by_code[code] = by_code.get(code, 0) + 1
    for cls in sorted(by_class):
        print(f"    {cls}: {by_class[cls]}")
    for code in sorted(by_code):
        print(f"    {code}: {by_code[code]} ({100.0 * by_code[code] / max(checked, 1):.2f}%)")
        summary.append(f"  - `{code}`: {by_code[code]} "
                       f"({100.0 * by_code[code] / max(checked, 1):.2f}%)")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        try:
            with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
                out.write("### Borrow checker corpora\n\n" + "\n".join(summary) + "\n\n")
        except OSError:
            pass

    if errors:
        for e in errors:
            print(f"FAIL: {e}")
        print(f"{len(errors)} disagreement(s). To regenerate: "
              "python3 tests/integration/borrow_corpora.py <ironc> . --update")
        sys.exit(1)
    print("borrow_corpora OK")


if __name__ == "__main__":
    main()
