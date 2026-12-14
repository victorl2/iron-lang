#!/usr/bin/env python3
"""The time limits of the registered tests are hang guards (#1825).

Reads the CTest metadata of a build directory and fails when

- a test has no TIMEOUT or one under the floor of cmake/TestTimeouts.cmake
  (IRON_TEST_TIMEOUT_FLOOR, times the scale): a limit near what a test
  usually takes fails it on a busy machine;
- the central multiplier (IRON_TEST_TIMEOUT_SCALE) did not reach a limit
  that a test names itself;
- a performance check (label `perf-manual`: it asserts on a time) is also
  in the quick subset, or is registered although IRON_PERF_TESTS is off.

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
    tests = {test["name"]: properties(test) for test in json.loads(listed.stdout)["tests"]}
    failures = []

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
