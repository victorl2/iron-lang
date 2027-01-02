#!/usr/bin/env python3
"""Helpers of the quick subset (#1730), used by scripts/ci/quick.sh and by
the test_quick_budget test.

  names   TESTS_JSON
      Print the tests labelled `quick`, one per line.
  targets TESTS_JSON BUILD_DIR
      Print the build targets the quick tests need: every file under the
      build directory that a test names in its command or environment and
      that the build knows how to make.
  report  TESTS_JSON RESULT_PREFIX WALL_MS LIMIT_SECONDS JOBS TIMES_FILE
      Summarise a run from its JUnit files: the time, the slowest tests,
      how many fixtures the record of passes left out, the tests that
      were skipped and why, the tests that failed, the tests that needed
      a second pass, and the time of the tests that ran against what
      TIMES_FILE records for them. A run over LIMIT_SECONDS is warned
      about and does not fail (#2104). Exit 3 when every test passed but
      the tests took more than RATIO_LIMIT times their adjusted record.
  record  TESTS_JSON RESULT_PREFIX WALL_MS JOBS TIMES_FILE
      Write the measured times of a passing run to TIMES_FILE.
  check   TIMES_FILE CTEST BUILD_DIR
      The guard on the limit: fail when the recorded run is over the limit,
      or when the record is not a record of the subset as it is now.

TESTS_JSON is the output of `ctest -L '^quick$' --show-only=json-v1`.
"""

import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from statistics import median

# The limit of the issue: five minutes for the run of the subset.
LIMIT_SECONDS = 300
# A GitHub-hosted Linux runner has four processors. The time of the tests
# added up is what those four have to get through, so it is bounded as well:
# four workers for five minutes.
HOSTED_WORKERS = 4
# The record is taken where the check runs, with as many workers (#3775).
RECORD_JOBS = HOSTED_WORKERS
TEST_SECONDS_LIMIT = LIMIT_SECONDS * HOSTED_WORKERS
# The one comparison of a live run with a time (operator's decision on
# #2104, #2509): a run fails when the tests that ran took more than this
# many times their record adjusted for machine speed. The live wall time only
# warns: the speed of a hosted runner is not a property of the change.
# The number is the operator's; do not raise it to make a run pass.
RATIO_LIMIT = 2


def fail(message):
    print(f"quick: {message}", file=sys.stderr)
    sys.exit(2)


def load_tests(path):
    try:
        tests = json.loads(Path(path).read_text(encoding="utf-8"))["tests"]
    except (OSError, ValueError, KeyError) as error:
        fail(f"cannot read the test list {path}: {error}")
    return tests


def test_names(tests):
    """The names of the tests, each once: CTest lets two directories
    register tests of one name, and selects, runs and reports both."""
    return sorted({test["name"] for test in tests})


def properties(test):
    return {prop["name"]: prop["value"] for prop in test.get("properties", [])}


def cmd_names(argv):
    (tests_json,) = argv
    for name in test_names(load_tests(tests_json)):
        print(name)


def build_outputs(build_dir):
    """Every file the build can make, relative to the build directory."""
    result = subprocess.run(
        ["ninja", "-C", str(build_dir), "-t", "targets", "all"],
        capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        fail(f"ninja -t targets failed: {result.stderr.strip()}")
    outputs = set()
    for line in result.stdout.splitlines():
        name, sep, _rule = line.rpartition(": ")
        if sep:
            outputs.add(name)
    return outputs


def cmd_targets(argv):
    tests_json, build_dir = argv
    build_dir = Path(build_dir).resolve()
    prefix = str(build_dir) + os.sep
    outputs = build_outputs(build_dir)
    wanted = set()

    def consider(text):
        # A path of the build directory may stand alone or follow other
        # text in the same word (VAR=/path, --flag=/path, a:b lists).
        start = text.find(prefix)
        while start != -1:
            end = start + len(prefix)
            while end < len(text) and text[end] not in ":;, \t\n'\"[]()":
                end += 1
            relative = text[start + len(prefix):end]
            # The longest leading part the build knows: a test may name a
            # file inside something the build makes.
            parts = relative.split(os.sep)
            for count in range(len(parts), 0, -1):
                candidate = os.sep.join(parts[:count])
                if candidate in outputs:
                    wanted.add(candidate)
                    break
            start = text.find(prefix, end)

    # CTest's own listing leaves out the command of a test whose program
    # is not built yet, so the commands are read where CMake wrote them:
    # one add_test(...) and one set_tests_properties(...) line per test in
    # the CTestTestfile.cmake of its directory.
    names = set(test_names(load_tests(tests_json)))
    statement = re.compile(
        r'^(?:add_test|set_tests_properties)\((?:\[=*\[(.*?)\]=*\]|"([^"]*)"|([^\s)]+))')
    for testfile in sorted(build_dir.rglob("CTestTestfile.cmake")):
        for line in testfile.read_text(encoding="utf-8", errors="replace").splitlines():
            match = statement.match(line)
            if match and (match.group(1) or match.group(2) or match.group(3)) in names:
                consider(line)
    # The compiler, the driver and the language server are what the scripts
    # of the subset reach for beside the program they are handed.
    for name in ("ironc", "iron", "ironls"):
        if name in outputs:
            wanted.add(name)
    if not wanted:
        fail("the quick tests name nothing the build makes")
    for name in sorted(wanted):
        print(name)


# What CTest writes in <skipped message="..."> for a test that chose not to
# run: its exit status was its SKIP_RETURN_CODE, its output matched its
# SKIP_REGULAR_EXPRESSION, or it carries the DISABLED property. Any other
# test that was not run (a program that is not built, a fixture that is
# missing) did not pass.
SKIP_MESSAGES = ("SKIP_RETURN_CODE=", "SKIP_REGULAR_EXPRESSION_MATCHED", "Disabled")


def skip_reason(case):
    """Why CTest did not run this test of its own accord, or None when the
    test ran or was left out for a reason that is a failure."""
    if case.attrib.get("status") != "notrun":
        return None
    skipped = case.find("skipped")
    if skipped is None:
        return None
    message = skipped.attrib.get("message", "")
    if not message.startswith(SKIP_MESSAGES):
        return None
    # The test's own word for it, when it printed one: the last line of its
    # output that says SKIP.
    output = case.findtext("system-out") or ""
    said = [line.strip() for line in output.splitlines() if "SKIP" in line.upper()]
    if said:
        return said[-1][:200]
    return "disabled" if message == "Disabled" else message


def junit_times(result_prefix):
    """Seconds per test, the first pass and the second pass added up; the
    tests that did not pass in the end; and the tests that were skipped,
    each with its reason. A skipped test is not a failed one."""
    times = {}
    failed = set()
    skipped = {}
    for suffix in ("-first.xml", "-retry.xml"):
        path = Path(result_prefix + suffix)
        if not path.is_file():
            if suffix == "-first.xml":
                fail(f"no JUnit file {path}")
            continue
        # Two tests of different directories may share a name: the name
        # passed in this file only when every test of that name did.
        passed_here = set()
        failed_here = set()
        skipped_here = {}
        for case in ET.parse(path).iter("testcase"):
            name = case.attrib["name"]
            times[name] = times.get(name, 0.0) + float(case.attrib.get("time", 0.0))
            reason = skip_reason(case)
            if reason is not None:
                skipped_here[name] = reason
            elif case.attrib.get("status") == "run":
                passed_here.add(name)
            else:
                failed_here.add(name)
        failed -= (passed_here | set(skipped_here)) - failed_here
        failed |= failed_here
        for name in passed_here | failed_here:
            skipped.pop(name, None)
        for name, reason in skipped_here.items():
            if name not in failed_here:
                skipped[name] = reason
    return times, failed, skipped


RUNNER_TOTAL = re.compile(r"^PASS=\d+ FAIL=\d+ XFAIL=\d+ TOTAL=(\d+)\s*$", re.M)
RUNNER_UNCHANGED = re.compile(r"^UNCHANGED=(\d+) ", re.M)


def fixture_counts(result_prefix):
    """What the record of passes saved (docs/dev/test-result-cache.md): the
    fixtures of the run and how many of them were unchanged since they last
    passed and so were not run, added up from the counts the fixture
    runners end their output with. A test of the second pass replaces its
    counts of the first."""
    counts = {}
    for suffix in ("-first.xml", "-retry.xml"):
        path = Path(result_prefix + suffix)
        if not path.is_file():
            continue
        here = {}
        for case in ET.parse(path).iter("testcase"):
            output = case.findtext("system-out") or ""
            totals = RUNNER_TOTAL.findall(output)
            if not totals:
                continue
            unchanged = RUNNER_UNCHANGED.findall(output)
            total, same = here.get(case.attrib["name"], (0, 0))
            here[case.attrib["name"]] = (
                total + int(totals[-1]), same + (int(unchanged[-1]) if unchanged else 0))
        counts.update(here)
    return (sum(total for total, _ in counts.values()),
            sum(same for _, same in counts.values()))


def annotation(kind, title, message):
    """A GitHub Actions workflow command (`::warning` or `::error`), on a
    line of its own. The title must hold no `:` or `,`; the message is
    escaped so that it stays one line."""
    assert kind in ("warning", "error") and not set(title) & set(":,\r\n"), title
    message = message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    return f"::{kind} title={title}::{message}"


def annotate(kind, title, message):
    """Print the annotation when the run is a GitHub Actions job."""
    if os.environ.get("GITHUB_ACTIONS") == "true":
        print(annotation(kind, title, message), flush=True)


def compared_with_record(names, times, skipped, retried, recorded):
    """(measured, recorded_total, compared, left_out): the seconds of the
    tests that ran and passed in the first pass, what the record has for
    those same tests, the names compared, and the names left out of both
    sides as a dict of {"skipped", "retried", "unrecorded"} to sorted
    lists. A test is compared only when it is in `names` and in `times`,
    was not skipped, did not need a second pass (its time then holds two
    runs and often a timeout), and has a recorded time."""
    left_out = {"skipped": [], "retried": [], "unrecorded": []}
    compared = []
    for name in sorted(set(names)):
        if name not in times:
            continue
        if name in skipped:
            left_out["skipped"].append(name)
        elif name in retried:
            left_out["retried"].append(name)
        elif name not in recorded:
            left_out["unrecorded"].append(name)
        else:
            compared.append(name)
    measured = sum(times[name] for name in compared)
    recorded_total = sum(recorded[name] for name in compared)
    return measured, recorded_total, compared, left_out


def time_scale(compared, times, recorded):
    """Estimate a common change in speed without weighting long tests more.

    A time rounded to zero gives no estimate. Its seconds on both sides
    still enter the totals, so growth from a zero record counts too.
    """
    samples = [times[name] / recorded[name] for name in compared
               if recorded[name] > 0 and times[name] > 0]
    return median(samples) if samples else 1.0


def read_retried(result_prefix):
    """The tests ctest_with_retry.sh ran a second time; none when the file
    is missing."""
    path = Path(result_prefix + "-retried.txt")
    if not path.is_file():
        return set()
    return {line.strip() for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip()}


def print_first_failures(result_prefix, retried):
    """Keep the evidence in the job log even when the retry passes."""
    if not retried:
        return
    for case in ET.parse(result_prefix + "-first.xml").iter("testcase"):
        name = case.attrib["name"]
        if name not in retried or case.get("status") == "run" or skip_reason(case) is not None:
            continue
        print(f"quick: first failure of {name}")
        output = case.findtext("system-out") or case.findtext("failure")
        # Keep a fixture's output separate from workflow annotations.
        for line in (output or "(no output recorded)").splitlines():
            print("    | " + line)


def cmd_report(argv):
    tests_json, result_prefix, wall_ms, limit, jobs, times_file = argv
    names = test_names(load_tests(tests_json))
    times, failed, skipped = junit_times(result_prefix)
    retried = read_retried(result_prefix)
    wall = int(wall_ms) / 1000.0
    limit = int(limit)
    total = sum(times.get(name, 0.0) for name in names)
    not_run = [name for name in names if name not in times]
    print(f"quick: {len(names)} tests, {wall:.1f} s with {jobs} workers "
          f"(limit {limit} s), {total:.1f} test-seconds")
    slowest = sorted(names, key=lambda name: -times.get(name, 0.0))[:8]
    print("quick: slowest: " + ", ".join(
        f"{name} {times.get(name, 0.0):.1f}" for name in slowest))
    fixtures, unchanged = fixture_counts(result_prefix)
    if fixtures:
        print(f"quick: {unchanged} of {fixtures} fixtures were unchanged since they "
              "last passed and were not run")
    if skipped:
        print(f"quick: skipped {len(skipped)} of {len(names)}, which checked nothing here:")
        for name in sorted(skipped):
            print(f"quick:   {name}: {skipped[name]}")
    if failed:
        print("quick: failed: " + ", ".join(sorted(failed)), file=sys.stderr)
    print_first_failures(result_prefix, retried)
    second = sorted(retried - failed)
    if second:
        message = ("needed a second pass and passed it: " + ", ".join(second) +
                   ". A test that passes only the second time depends on the "
                   "load: file it (docs/dev/ci-gates.md).")
        print("quick: " + message)
        annotate("warning", "quick second pass", message)
    if wall > limit:
        message = f"over the time limit: the test run took {wall:.1f} s (limit {limit} s)."
        if not failed:
            message += " Every test passed; this does not fail the run (#2104)."
        print("quick: " + message)
        annotate("warning", "quick over the time limit", message)
    if not_run:
        print("quick: not run: " + ", ".join(not_run), file=sys.stderr)
        sys.exit(2)
    if os.environ.get("QUICK_RECORDING") == "1":
        print("quick: recording; this run is not compared with the record it replaces")
        return
    try:
        recorded = read_record(times_file)["tests"]
    except (OSError, SystemExit) as error:
        fail(f"cannot read the record {times_file}: {error}")
    measured, recorded_total, compared, left_out = compared_with_record(
        names, times, skipped, retried, recorded)
    ratio = measured / recorded_total if recorded_total > 0 else 0.0
    scale = time_scale(compared, times, recorded)
    adjusted = recorded_total * scale
    print(f"quick: the {len(compared)} tests that ran took {measured:.1f} s; the "
          f"record has {recorded_total:.1f} s for them ({ratio:.2f} times; "
          f"median factor {scale:.2f}, adjusted ratio {ratio / scale:.2f}, "
          f"limit {RATIO_LIMIT})")
    if any(left_out.values()):
        print("quick: not compared with the record: "
              f"{len(left_out['skipped'])} skipped, "
              f"{len(left_out['retried'])} with a second pass, "
              f"{len(left_out['unrecorded'])} with no recorded time" +
              ("" if not left_out["unrecorded"] else
               " (" + ", ".join(left_out["unrecorded"]) + ")"))
    if failed:
        return
    if adjusted > 0 and measured > RATIO_LIMIT * adjusted:
        message = (f"every test passed, but the {len(compared)} tests that ran "
                   f"took {measured:.1f} s, {ratio / scale:.2f} times their adjusted "
                   f"record of {adjusted:.1f} s (limit {RATIO_LIMIT} times).")
        print("quick: " + message, file=sys.stderr)
        annotate("error", "quick over twice the record", message)
        sys.exit(3)


def cmd_record(argv):
    tests_json, result_prefix, wall_ms, jobs, times_file = argv
    if int(jobs) != RECORD_JOBS:
        fail(f"the record is taken with --jobs {RECORD_JOBS}, not {jobs}")
    names = test_names(load_tests(tests_json))
    times, failed, skipped = junit_times(result_prefix)
    if failed or any(name not in times for name in names):
        fail("only a run in which every test passed is recorded")
    if skipped:
        fail("a run that skipped tests is not recorded, their times are not "
             "measured: " + ", ".join(sorted(skipped)))
    if Path(result_prefix + "-retry.xml").is_file():
        fail("a run that needed a second pass is not recorded; run it again")
    wall = int(wall_ms) / 1000.0
    total = sum(times[name] for name in names)
    lines = [
        "# The recorded run of the quick subset (#1730): what test_quick_budget",
        "# checks against the five-minute limit. Written by",
        f"#   IRON_TEST_NO_RESULT_CACHE=1 scripts/ci/quick.sh --jobs {RECORD_JOBS} --record",
        "# on a hosted runner (gh workflow run quick.yml -f record=true). Record",
        "# again whenever tests/quick/tests.txt changes; do not edit by hand.",
        "# docs/dev/quick-tests.md has the rule.",
        f"jobs {RECORD_JOBS}",
        f"wall_seconds {wall:.1f}",
        f"test_seconds {total:.1f}",
    ]
    lines += [f"test {name} {times[name]:.2f}" for name in sorted(names)]
    Path(times_file).write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"quick: recorded {len(names)} tests, {wall:.1f} s, in {times_file}")


def read_record(times_file):
    record = {"tests": {}}
    for number, line in enumerate(
            Path(times_file).read_text(encoding="utf-8").splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        words = line.split()
        try:
            if words[0] == "test" and len(words) == 3:
                if words[1] in record["tests"]:
                    raise ValueError("listed twice")
                record["tests"][words[1]] = float(words[2])
            elif words[0] == "jobs" and len(words) == 2:
                record["jobs"] = int(words[1])
            elif words[0] in ("wall_seconds", "test_seconds") and len(words) == 2:
                record[words[0]] = float(words[1])
            else:
                raise ValueError("not a line of the record")
        except ValueError as error:
            raise SystemExit(f"{times_file}:{number}: {error}: {line}")
    for key in ("jobs", "wall_seconds", "test_seconds"):
        if key not in record:
            raise SystemExit(f"{times_file}: no {key} line")
    return record


def check_record(record, quick_names, passed_over=()):
    """The problems of a record against the subset as it is; empty when the
    record stands. `passed_over` are the names of the list that this
    configuration does not register (a sanitizer build has no cost tests):
    they are in the record and have not left the subset (#1789)."""
    problems = []
    recorded = set(record["tests"]) - set(passed_over)
    current = set(quick_names)
    rerecord = ("record the subset again: IRON_TEST_NO_RESULT_CACHE=1 "
                f"scripts/ci/quick.sh --jobs {RECORD_JOBS} --record")
    added = sorted(current - recorded)
    removed = sorted(recorded - current)
    if added:
        problems.append(
            "in the subset with no recorded time: " + ", ".join(added) + "; " + rerecord)
    if removed:
        problems.append(
            "recorded but no longer in the subset: " + ", ".join(removed) + "; " + rerecord)
    if record["jobs"] != RECORD_JOBS:
        problems.append(f"the record was taken with {record['jobs']} workers, "
                        f"not {RECORD_JOBS}")
    wall = record["wall_seconds"]
    total = record["test_seconds"]
    times = record["tests"].values()
    # The three numbers must be one run's: a hand-edited total or wall time
    # does not pass for a measurement.
    if abs(sum(times) - total) > 0.5 + 0.005 * len(record["tests"]):
        problems.append(
            f"test_seconds {total} is not the sum of the recorded tests "
            f"({sum(times):.1f})")
    if times and wall + 0.5 < max(times):
        problems.append(
            f"wall_seconds {wall} is less than the longest recorded test "
            f"({max(times):.1f})")
    if wall + 0.5 < total / RECORD_JOBS:
        problems.append(
            f"wall_seconds {wall} is less than {total} test-seconds on "
            f"{RECORD_JOBS} workers can take")
    if wall > LIMIT_SECONDS:
        problems.append(
            f"the recorded run took {wall} s with {RECORD_JOBS} workers; the "
            f"limit is {LIMIT_SECONDS} s. Take tests out of "
            "tests/quick/tests.txt")
    if total > TEST_SECONDS_LIMIT:
        problems.append(
            f"the recorded tests add up to {total} s; {HOSTED_WORKERS} workers "
            f"of a hosted runner get through {TEST_SECONDS_LIMIT} s in "
            f"{LIMIT_SECONDS} s. Take tests out of tests/quick/tests.txt")
    return problems


def cmd_check(argv):
    times_file, ctest, build_dir = argv
    listing = subprocess.run(
        [ctest, "--test-dir", build_dir, "-L", "^quick$", "--show-only=json-v1"],
        capture_output=True, text=True, check=False,
    )
    if listing.returncode != 0:
        raise SystemExit(f"ctest could not list the quick tests: {listing.stderr}")
    names = test_names(json.loads(listing.stdout)["tests"])
    if not names:
        raise SystemExit("no test carries the label quick")
    if os.environ.get("QUICK_RECORDING") == "1":
        # The run that takes the record: the record it replaces says
        # nothing about it. quick.sh checks the new one once it is written.
        print("quick budget: recording; the new record is checked after the run")
        return
    record = read_record(times_file)
    # Written by cmake/QuickTests.cmake at configure time.
    passed_over_file = Path(build_dir) / "quick-passed-over.txt"
    passed_over = (passed_over_file.read_text(encoding="utf-8").split()
                   if passed_over_file.exists() else [])
    problems = check_record(record, names, passed_over)
    for problem in problems:
        print(f"FAIL: {problem}", file=sys.stderr)
    if problems:
        sys.exit(1)
    print(f"quick budget: {len(names)} tests, recorded {record['wall_seconds']} s "
          f"with {RECORD_JOBS} workers (limit {LIMIT_SECONDS} s), "
          f"{record['test_seconds']} test-seconds (limit {TEST_SECONDS_LIMIT} s)")


COMMANDS = {
    "names": (cmd_names, 1),
    "targets": (cmd_targets, 2),
    "report": (cmd_report, 6),
    "record": (cmd_record, 5),
    "check": (cmd_check, 3),
}


def main(argv):
    if len(argv) < 2 or argv[1] not in COMMANDS:
        print(__doc__, file=sys.stderr)
        return 2
    function, count = COMMANDS[argv[1]]
    # The report writes to both streams; line by line, they reach a shared
    # log in the order they were written.
    sys.stdout.reconfigure(line_buffering=True)
    if len(argv) - 2 != count:
        print(__doc__, file=sys.stderr)
        return 2
    function(argv[2:])
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
