#!/usr/bin/env python3
"""Every test source that reads a clock or sleeps is on a list (#1825).

No test passes or fails by a wall-clock time (docs/dev/ci-gates.md, "No
test asserts on wall-clock time"). The CTest limits are held by
test_timeout_policy; this holds the other half, inside the tests: a source
under tests/ that reads a clock is listed in tests/ci/clock_readers.txt
with the number of lines that do. A new reader, or one more read in a
listed file, fails here until the list is changed in the same commit, which
is where the author and the reader of the change check it against the
rule: the time may bound a hang, may be a lower bound on a wait and may be
printed; it may not decide the result.

A sleep is held the same way, in tests/ci/sleepers.txt: it may pace a loop
that polls for a condition and may be a lower bound on a wait; it may not
put two threads in order (the other thread is waited for: a gate, a
channel, a join, the end of a stream), and it may not stand for "long
enough" on a path whose result changes when it was not.

Usage: test_clock_readers.py SOURCE_DIR [--write]
"""

import re
import sys
from pathlib import Path

SUFFIXES = {".c", ".h", ".iron", ".py", ".sh", ".ts", ".lua"}
# Benchmark programs time themselves and are not tests of the suite.
SKIPPED_DIRS = {"benchmarks", "node_modules", "__pycache__"}
CLOCK = re.compile(
    r"Iron_monotonic_now|clock_gettime|gettimeofday|mach_absolute_time|\btime\(NULL\)"
    r"|GetTickCount|QueryPerformanceCounter"
    r"|\bTime\.(now|now_ms|now_ns|since|unix_ms)\b"
    r"|\btime\.(time|monotonic|perf_counter)(_ns)?\(|\btimeit\b"
    r"|date \+%s|\$\{?SECONDS\b|EPOCHREALTIME"
    r"|Date\.now\(|performance\.now\(|\bhrtime\b|os\.clock\(|os\.time\("
)


SLEEP = re.compile(
    r"\bTime\.sleep\(|\btime\.sleep\(|\bu?sleep\(|\bnanosleep\(|\bthrd_sleep\(|\bSleep\("
    r"|(^|[\s;&|(])sleep [0-9.$]|setTimeout\(|\bvim\.wait\(|\buv\.sleep\("
    r"|\basyncio\.sleep\(|\bIron_sleep_ms\("
)

# What is held: the pattern, the list, and the words of a failure.
KINDS = (
    (CLOCK, "clock_readers.txt", "reads a clock"),
    (SLEEP, "sleepers.txt", "sleeps"),
)


def readers(tests: Path, pattern=CLOCK) -> dict:
    found = {}
    for path in sorted(tests.rglob("*")):
        if path.suffix not in SUFFIXES or not path.is_file():
            continue
        relative = path.relative_to(tests.parent)
        if SKIPPED_DIRS.intersection(relative.parts) or relative.as_posix() == "tests/ci/test_clock_readers.py":
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        count = sum(1 for line in text.splitlines() if pattern.search(line))
        if count:
            found[relative.as_posix()] = count
    return found


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print(__doc__, file=sys.stderr)
        return 2
    source = Path(sys.argv[1])
    write = sys.argv[2:] == ["--write"]
    failures = []
    counts = []
    for pattern, name, does in KINDS:
        listing = source / "tests" / "ci" / name
        found = readers(source / "tests", pattern)
        counts.append(len(found))
        if write:
            header = [line for line in listing.read_text().splitlines() if line.startswith("#")] if listing.exists() else []
            listing.write_text("\n".join(header + [f"{path} {count}" for path, count in found.items()]) + "\n")
            continue
        listed = {}
        for line in listing.read_text().splitlines():
            if line.strip() and not line.startswith("#"):
                path, count = line.split()
                listed[path] = int(count)
        for path, count in found.items():
            if path not in listed:
                failures.append(f"{path} {does} ({count} lines) and is not listed in tests/ci/{name}")
            elif count != listed[path]:
                failures.append(f"{path} {does} on {count} lines, tests/ci/{name} says {listed[path]}")
        for path in listed:
            if path not in found:
                failures.append(f"{path} is listed in tests/ci/{name} and no longer {does} (or is gone): remove the line")
    if write:
        return 0
    if failures:
        print("\n".join(failures))
        print(
            "\nA test may not pass or fail by a wall-clock time, and a sleep may not put two "
            "threads in order (docs/dev/ci-gates.md, "
            '"No test asserts on wall-clock time"). Check each file above against that rule, '
            "then bring the lists up to date: "
            "python3 tests/ci/test_clock_readers.py . --write"
        )
        return 1
    print(f"clock_readers OK ({counts[0]} files read a clock, {counts[1]} sleep)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
