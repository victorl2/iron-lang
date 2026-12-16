#!/usr/bin/env python3
"""Every test source that reads a clock is on a list (#1825).

No test passes or fails by a wall-clock time (docs/dev/ci-gates.md, "No
test asserts on wall-clock time"). The CTest limits are held by
test_timeout_policy; this holds the other half, inside the tests: a source
under tests/ that reads a clock is listed in tests/ci/clock_readers.txt
with the number of lines that do. A new reader, or one more read in a
listed file, fails here until the list is changed in the same commit, which
is where the author and the reader of the change check it against the
rule: the time may bound a hang, may be a lower bound on a wait and may be
printed; it may not decide the result.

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


def readers(tests: Path) -> dict:
    found = {}
    for path in sorted(tests.rglob("*")):
        if path.suffix not in SUFFIXES or not path.is_file():
            continue
        relative = path.relative_to(tests.parent)
        if SKIPPED_DIRS.intersection(relative.parts) or relative.as_posix() == "tests/ci/test_clock_readers.py":
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        count = sum(1 for line in text.splitlines() if CLOCK.search(line))
        if count:
            found[relative.as_posix()] = count
    return found


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print(__doc__, file=sys.stderr)
        return 2
    source = Path(sys.argv[1])
    listing = source / "tests" / "ci" / "clock_readers.txt"
    found = readers(source / "tests")
    if sys.argv[2:] == ["--write"]:
        header = [line for line in listing.read_text().splitlines() if line.startswith("#")] if listing.exists() else []
        listing.write_text("\n".join(header + [f"{path} {count}" for path, count in found.items()]) + "\n")
        return 0
    listed = {}
    for line in listing.read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            path, count = line.split()
            listed[path] = int(count)
    failures = []
    for path, count in found.items():
        if path not in listed:
            failures.append(f"{path} reads a clock ({count} lines) and is not listed")
        elif count != listed[path]:
            failures.append(f"{path} reads a clock on {count} lines, the list says {listed[path]}")
    for path in listed:
        if path not in found:
            failures.append(f"{path} is listed and reads no clock (or is gone): remove the line")
    if failures:
        print("\n".join(failures))
        print(
            "\nA test may not pass or fail by a wall-clock time (docs/dev/ci-gates.md, "
            '"No test asserts on wall-clock time"). Check each file above against that rule, '
            "then bring tests/ci/clock_readers.txt up to date: "
            "python3 tests/ci/test_clock_readers.py . --write"
        )
        return 1
    print(f"clock_readers OK ({len(found)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
