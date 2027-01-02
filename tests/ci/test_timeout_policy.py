#!/usr/bin/env python3
"""The time limits of the registered tests are hang guards (#1825).

Reads the CTest metadata of a build directory and fails when

- a test has no TIMEOUT or one under the floor of cmake/TestTimeouts.cmake
  (IRON_TEST_TIMEOUT_FLOOR, times the scale): a limit near what a test
  usually takes fails it on a busy machine;
- the central multiplier (IRON_TEST_TIMEOUT_SCALE) did not reach a limit
  that a test names itself;
- a performance check (label `perf-manual`: it asserts on a time) is also
  in the quick subset, or is registered although IRON_PERF_TESTS is off;
- the stub or leak programs have outgrown their parts or lost coverage.

Usage: test_timeout_policy.py BUILD_DIR SCALE FLOOR PERF_TESTS(ON|OFF)
"""

import json
import subprocess
import sys
from pathlib import Path

# A test that names its own limit, above the floor, in every configuration.
NAMED = ("test_borrow_cost", 1800)


def properties(test: dict) -> dict:
    return {entry["name"]: entry["value"] for entry in test.get("properties", [])}


def check_parts(cases, failures):
    """Check the actual CTest commands, including the ends of seed ranges (#2513)."""
    if not any(t["name"] == "test_leak_programs_quick" for t in cases):
        return  # No library builds or leak programs on Windows.
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "leaks"))
    import leak_run

    seeds = {}
    programs = []
    self_tests = 0
    for test in cases:
        name = test["name"]
        cmd = test.get("command", [])
        if name.startswith(("stub_thread_fuzz", "stub_changes_fuzz")):
            driver = Path(cmd[1]).stem
            first, last = map(int, cmd[4:6])
            if not 1 <= last - first + 1 <= 25:
                failures.append(f"{name}: expected 1 to 25 seeds")
            seeds.setdefault((driver, *cmd[6:]), []).extend(range(first, last + 1))
        if "--suite-part" in cmd:
            part = leak_run.suite_part(cmd[cmd.index("--suite-part") + 1])
            if len(part) > 6:
                failures.append(f"{name}: over six programs, increase _leak_parts")
            programs.extend(part)
            self_tests += "--self-test" in cmd
    for driver, flags in [("stub_thread_fuzz", ["", "--same-name"]),
                          ("stub_changes_fuzz", ["", "--far", "--globals", "--loops"])]:
        for flag in flags:
            group = sorted(seeds.get((driver, *flag.split()), []))
            minimum = 300 if flag == "--loops" else 400
            if len(group) < minimum or group != list(range(1, len(group) + 1)):
                failures.append(f"{driver} {flag}: expected consecutive seeds from 1 through at least {minimum}")
    if sorted(programs) != sorted(leak_run.suite_names()) or self_tests != 1:
        failures.append("expected every leak program and the self-test exactly once")


def main() -> int:
    if len(sys.argv) != 5:
        print(__doc__, file=sys.stderr)
        return 2

    build_dir = Path(sys.argv[1])
    scale = int(sys.argv[2])
    floor = int(sys.argv[3]) * scale
    perf_on = sys.argv[4].upper() in ("ON", "1", "TRUE", "YES")
    listed = subprocess.run(
        ["ctest", "--test-dir", str(build_dir), "--show-only=json-v1"],
        check=True,
        capture_output=True,
        text=True,
    )
    cases = json.loads(listed.stdout)["tests"]
    tests = {test["name"]: properties(test) for test in cases}
    failures = []
    check_parts(cases, failures)

    for name, props in sorted(tests.items()):
        timeout = props.get("TIMEOUT")
        if timeout is None:
            failures.append(f"{name} has no TIMEOUT")
        elif timeout < floor:
            failures.append(f"{name}: TIMEOUT {timeout:g} s is under the floor of {floor} s")
        labels = props.get("LABELS", [])
        if "perf-manual" in labels:
            if "quick" in labels:
                failures.append(f"{name} asserts on a time (perf-manual) and is in the quick subset")
            if not perf_on:
                failures.append(f"{name} (perf-manual) is registered without -DIRON_PERF_TESTS=ON")

    name, seconds = NAMED
    if name in tests:
        timeout = tests[name].get("TIMEOUT")
        if timeout != seconds * scale:
            failures.append(f"{name}: TIMEOUT is {timeout}, expected {seconds} * {scale}")
    else:
        failures.append(f"{name} is not registered: name another test with its own TIMEOUT here")

    for failure in failures:
        print(f"FAIL: {failure}")
    if failures:
        return 1
    print(f"timeout_policy OK ({len(tests)} tests, floor {floor} s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
