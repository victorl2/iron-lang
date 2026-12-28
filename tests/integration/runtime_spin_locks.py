#!/usr/bin/env python3
"""No spin lock written by hand in the runtime or the library (#2713).

A loop around an atomic test-and-set keeps its processor while the thread
that holds the lock waits for one: on a busy machine a parallel `for` then
stalls. src/runtime/iron_spin.h is the lock to use, and its iron_spin_wait
the way to wait for another thread.

A loop around a compare-and-exchange that tries again with the value it read
is not a wait: it goes round only when another thread got its own change in,
so no thread that is not running can hold it up. One that puts back the value
of a free lock before it tries again is.

Usage: runtime_spin_locks.py SOURCE_DIR
"""
import pathlib
import re
import sys

COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
FLAG = re.compile(r"\batomic_flag\w*|\bATOMIC_FLAG_INIT\b")
WHILE = re.compile(r"\bwhile\s*\(")
SWAP = re.compile(r"\b(?:atomic_exchange|__atomic_exchange|__atomic_test_and_set|"
                  r"__sync_lock_test_and_set)")
ATOMIC = re.compile(r"\b(?:atomic_|__atomic_|__sync_)\w*\s*\(")
CAS = re.compile(r"\b(?:__)?atomic_compare_exchange\w*\s*\(")
RESET = re.compile(r"\s*\{?\s*\w+\s*=\s*(?:0|false)\s*;")
EMPTY = re.compile(r"\s*(?:;|\{\s*\})")


# A lock of an open pull request that was written before iron_spin.h was on
# main (#3230). It is to use iron_spin_t too; take the name out here then.
PENDING = re.compile(r"\bs_ending_lock\b")


def closing(text, i):
    """The offset after the parenthesis that closes the one before `i`."""
    depth = 1
    while depth and i < len(text):
        depth += {"(": 1, ")": -1}.get(text[i], 0)
        i += 1
    return i


def found(text):
    """The lines with a flag, a loop that takes a lock by exchange, or an
    empty loop that reads an atomic."""
    text = "\n".join("" if PENDING.search(line) else line for line in text.split("\n"))
    text = COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m.group()), text)
    at = {m.start() for m in FLAG.finditer(text)}
    for m in WHILE.finditer(text):
        # (The end of a `do { ... } while (...);` looks like an empty loop.)
        if text[:m.start()].rstrip().endswith("}") and text[closing(text, m.end()):].lstrip().startswith(";"):
            continue
        end = closing(text, m.end())
        cond = text[m.end():end]
        if CAS.search(cond):
            if RESET.match(text, end):
                at.add(m.start())
        elif SWAP.search(cond) or (ATOMIC.search(cond) and EMPTY.match(text, end)):
            at.add(m.start())
    return sorted({text.count("\n", 0, i) + 1 for i in at})


def main():
    bad = ["while (atomic_flag_test_and_set_explicit(&l, memory_order_acquire)) { }",
           "while (atomic_exchange(&l, 1)) { sched_yield(); }",
           "while (atomic_load(&n) != 0) ;",
           "while (atomic_load_explicit(&n, memory_order_acquire) != 2) {\n}",
           "while (!atomic_compare_exchange_weak(&l, &free, 1)) { free = 0; }"]
    good = ["while (atomic_load(&n) != 0) iron_spin_wait(&round);",
            "do { work(); } while (!atomic_compare_exchange_weak(&n, &a, b));",
            "while (!atomic_compare_exchange_weak_explicit(&l->news, &n->next, n,\n    a, b)) {}",
            "/* atomic_flag */ iron_spin_lock(&l);"]
    for t in bad:
        assert found(t), f"not found: {t}"
    for t in good:
        assert not found(t), f"found: {t}"

    src = pathlib.Path(sys.argv[1]) / "src"
    files = sorted(p for d in ("runtime", "stdlib") for e in ("*.c", "*.h")
                   for p in (src / d).rglob(e) if "vendor" not in p.parts)
    assert len(files) > 20, "the runtime's sources were not found"
    hits = [f"{p}:{n}" for p in files for n in found(p.read_text(encoding="utf-8"))]
    for h in hits:
        print(f"FAIL: {h}: a spin lock or a busy wait; use src/runtime/iron_spin.h")
    if hits:
        return 1
    print(f"runtime_spin_locks OK ({len(files)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
