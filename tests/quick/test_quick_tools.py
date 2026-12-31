#!/usr/bin/env python3
"""The guard on the quick subset's limit does guard (#1730): a record over
five minutes, a test added without a new record and a record whose numbers
are not one run's are each refused; the build targets of the subset are
found in commands and environments; a run's report fails only when the tests
that ran took more than twice their record, and a run over five minutes is
warned about and passes (#2104).

Usage: test_quick_tools.py QUICK_TOOLS_PY
"""

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS_PATH = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location("quick_tools", TOOLS_PATH)
quick_tools = importlib.util.module_from_spec(spec)
spec.loader.exec_module(quick_tools)


def record(tests, wall=None, total=None, jobs=4):
    total = sum(tests.values()) if total is None else total
    wall = max(max(tests.values()), total / 4) if wall is None else wall
    return {"tests": dict(tests), "jobs": jobs, "wall_seconds": wall, "test_seconds": total}


class CheckRecord(unittest.TestCase):
    def test_a_record_of_the_subset_within_the_limit_stands(self):
        tests = {"a": 10.0, "b": 20.0}
        self.assertEqual(quick_tools.check_record(record(tests), ["a", "b"]), [])

    def test_exactly_the_limit_stands(self):
        tests = {f"t{i}": 150.0 for i in range(8)}
        self.assertEqual(
            quick_tools.check_record(record(tests, wall=300.0), list(tests)), [])

    def test_a_run_over_five_minutes_is_refused(self):
        tests = {f"t{i}": 100.0 for i in range(8)}
        problems = quick_tools.check_record(record(tests, wall=300.6), list(tests))
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("limit is 300 s", problems[0])

    def test_more_test_seconds_than_four_workers_have_is_refused(self):
        # 1201 test-seconds are more than four workers get through in 300 s,
        # though the wall time is within the half second it may be off.
        tests = {f"t{i}": 120.1 for i in range(10)}
        problems = quick_tools.check_record(record(tests, wall=300.0), list(tests))
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("add up to", problems[0])

    def test_a_test_added_to_the_subset_needs_a_new_record(self):
        problems = quick_tools.check_record(record({"a": 1.0}), ["a", "new_test"])
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("new_test", problems[0])
        self.assertIn("no recorded time", problems[0])

    def test_a_test_taken_out_needs_a_new_record(self):
        problems = quick_tools.check_record(record({"a": 1.0, "gone": 1.0}), ["a"])
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("gone", problems[0])

    def test_a_recorded_test_this_configuration_passes_over_has_not_left(self):
        # A sanitizer build does not register the cost tests (#1789).
        rec = record({"a": 1.0, "cost": 1.0})
        self.assertEqual(quick_tools.check_record(rec, ["a"], ["cost"]), [])
        # Only the names passed over are excused.
        problems = quick_tools.check_record(record({"a": 1.0, "gone": 1.0, "cost": 1.0}),
                                            ["a"], ["cost"])
        self.assertEqual(len(problems), 1)
        self.assertIn("gone", problems[0])
        self.assertNotIn("cost", problems[0])

    def test_a_total_that_is_not_the_sum_is_refused(self):
        problems = quick_tools.check_record(
            record({"a": 400.0, "b": 400.0}, wall=250.0, total=100.0), ["a", "b"])
        self.assertTrue(any("not the sum" in p for p in problems), problems)

    def test_a_wall_time_no_run_could_have_is_refused(self):
        # Shorter than its longest test.
        problems = quick_tools.check_record(
            record({"a": 200.0, "b": 1.0}, wall=50.0), ["a", "b"])
        self.assertTrue(any("longest recorded test" in p for p in problems), problems)
        # Shorter than four workers need.
        tests = {f"t{i}": 30.0 for i in range(32)}
        problems = quick_tools.check_record(record(tests, wall=60.0), list(tests))
        self.assertTrue(any("workers can take" in p for p in problems), problems)

    def test_a_record_with_other_workers_is_refused(self):
        problems = quick_tools.check_record(record({"a": 1.0}, jobs=24), ["a"])
        self.assertTrue(any("24 workers" in p for p in problems), problems)


class Files(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def run_tool(self, *args, env=None):
        # The tests run inside the quick check on GitHub Actions, where
        # GITHUB_ACTIONS and QUICK_RECORDING may be set: each test says
        # what it wants.
        environment = {key: value for key, value in os.environ.items()
                       if key not in ("GITHUB_ACTIONS", "QUICK_RECORDING")}
        environment.update(env or {})
        return subprocess.run(
            [sys.executable, str(TOOLS_PATH), *map(str, args)],
            capture_output=True, text=True, check=False, env=environment)

    def write_times(self, tests):
        """A record of the given {name: seconds}, as quick.sh --record writes."""
        path = self.dir / "times.txt"
        total = sum(tests.values())
        wall = max([total / 4, *tests.values()]) if tests else 0.0
        path.write_text(f"jobs 4\nwall_seconds {wall:.2f}\ntest_seconds {total:.2f}\n" +
                        "".join(f"test {n} {t:.2f}\n" for n, t in sorted(tests.items())))
        return path

    def write_retried(self, names):
        (self.dir / "r-retried.txt").write_text("".join(f"{n}\n" for n in names))

    def report(self, tests, wall_ms, recorded, limit=300, env=None):
        """Run `report` against a record of `recorded` ({name: seconds})."""
        times = self.write_times(recorded)
        return self.run_tool("report", tests, self.dir / "r", wall_ms, limit, 4, times,
                             env=env)

    def write_tests(self, names):
        path = self.dir / "tests.json"
        path.write_text(json.dumps({"tests": [{"name": n} for n in names]}))
        return path

    def write_junit(self, suffix, cases):
        """Each case is (name, seconds, status), or with a fourth and fifth
        entry the message of CTest's <skipped> element and the output."""
        body = ""
        for name, seconds, status, *rest in cases:
            inner = ""
            if rest:
                inner = f'<skipped message="{rest[0]}"/>'
                if len(rest) > 1:
                    inner += f"<system-out>{rest[1]}</system-out>"
            body += (f'<testcase name="{name}" time="{seconds}" '
                     f'status="{status}">{inner}</testcase>')
        (self.dir / f"r{suffix}").write_text(f"<testsuite>{body}</testsuite>")

    def test_record_then_read_round_trips(self):
        tests = self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [("a", 1.5, "run"), ("b", 2.25, "run")])
        times = self.dir / "times.txt"
        done = self.run_tool("record", tests, self.dir / "r", 2500, 4, times)
        self.assertEqual(done.returncode, 0, done.stderr)
        read = quick_tools.read_record(times)
        self.assertEqual(read["tests"], {"a": 1.5, "b": 2.25})
        self.assertEqual(read["wall_seconds"], 2.5)
        self.assertEqual(quick_tools.check_record(read, ["a", "b"]), [])

    def test_a_failed_run_and_a_run_with_other_workers_are_not_recorded(self):
        tests = self.write_tests(["a"])
        times = self.dir / "times.txt"
        self.write_junit("-first.xml", [("a", 1.0, "fail")])
        self.assertNotEqual(
            self.run_tool("record", tests, self.dir / "r", 1000, 4, times).returncode, 0)
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        self.assertNotEqual(
            self.run_tool("record", tests, self.dir / "r", 1000, 8, times).returncode, 0)
        self.assertFalse(times.exists())

    def test_a_run_that_needed_a_second_pass_is_not_recorded(self):
        tests = self.write_tests(["a"])
        times = self.dir / "times.txt"
        self.write_junit("-first.xml", [("a", 1.0, "fail")])
        self.write_junit("-retry.xml", [("a", 1.0, "run")])
        self.assertNotEqual(
            self.run_tool("record", tests, self.dir / "r", 2000, 4, times).returncode, 0)
        self.assertFalse(times.exists())

    def test_two_tests_of_one_name_fail_when_either_does(self):
        tests = self.write_tests(["a", "a"])
        self.write_junit("-first.xml", [("a", 1.0, "fail"), ("a", 2.0, "run")])
        times, failed, _ = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(times, {"a": 3.0})
        self.assertEqual(failed, {"a"})
        self.write_junit("-retry.xml", [("a", 1.0, "run")])
        times, failed, _ = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, set())
        self.assertEqual(times, {"a": 4.0})

    def test_a_skipped_test_is_not_a_failed_one_and_the_report_says_why(self):
        # What CTest wrote on the hosted runner without valgrind (#1792).
        tests = self.write_tests(["a", "b", "c", "d"])
        self.write_junit("-first.xml", [
            ("a", 1.0, "run"),
            ("b", 0.0, "notrun", "SKIP_RETURN_CODE=77", "b SKIP: no valgrind\n"),
            ("c", 0.0, "notrun", "SKIP_RETURN_CODE=77"),
            ("d", 0.0, "notrun", "Disabled"),
        ])
        times, failed, skipped = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, set())
        self.assertEqual(skipped, {
            "b": "b SKIP: no valgrind", "c": "SKIP_RETURN_CODE=77", "d": "disabled"})
        done = self.report(tests, 1000, {"a": 1.0, "b": 50.0, "c": 50.0, "d": 50.0})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotIn("failed", done.stdout + done.stderr)
        self.assertIn("skipped 3 of 4", done.stdout)
        self.assertIn("b: b SKIP: no valgrind", done.stdout)
        self.assertIn("c: SKIP_RETURN_CODE=77", done.stdout)

    def test_a_test_that_could_not_be_run_is_a_failed_one(self):
        # A program that is not built is "notrun" too, and no skip.
        self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [
            ("a", 0.0, "notrun", "Unable to find executable"),
            ("b", 0.0, "notrun"),
        ])
        _, failed, skipped = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, {"a", "b"})
        self.assertEqual(skipped, {})

    def test_a_failed_test_of_a_skipped_name_fails_and_a_second_pass_decides(self):
        self.write_tests(["a", "a"])
        self.write_junit("-first.xml", [
            ("a", 1.0, "fail"), ("a", 0.0, "notrun", "SKIP_RETURN_CODE=77")])
        _, failed, skipped = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, {"a"})
        self.assertEqual(skipped, {})
        self.write_junit("-retry.xml", [("a", 0.0, "notrun", "SKIP_RETURN_CODE=77")])
        _, failed, skipped = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, set())
        self.assertEqual(skipped, {"a": "SKIP_RETURN_CODE=77"})

    def test_a_run_that_skipped_a_test_is_not_recorded(self):
        tests = self.write_tests(["a", "b"])
        times = self.dir / "times.txt"
        self.write_junit("-first.xml", [
            ("a", 1.0, "run"), ("b", 0.0, "notrun", "SKIP_RETURN_CODE=77")])
        done = self.run_tool("record", tests, self.dir / "r", 1000, 4, times)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("skipped", done.stderr)
        self.assertFalse(times.exists())

    def test_the_report_counts_the_fixtures_the_record_of_passes_left_out(self):
        tests = self.write_tests(["s1", "s2", "u"])
        (self.dir / "r-first.xml").write_text(
            "<testsuite>"
            '<testcase name="s1" time="1" status="run"><system-out>[RUN ] a ... [SAME]\n\n'
            "=== Summary ===\nPASS=3 FAIL=0 XFAIL=1 TOTAL=10\n"
            "UNCHANGED=6 (passed before with the same generated C and inputs; not run.)\n"
            "</system-out></testcase>"
            '<testcase name="s2" time="1" status="run"><system-out>'
            "=== Summary ===\nPASS=5 FAIL=0 XFAIL=0 TOTAL=5\n</system-out></testcase>"
            '<testcase name="u" time="1" status="run"><system-out>ok</system-out></testcase>'
            "</testsuite>")
        self.assertEqual(quick_tools.fixture_counts(str(self.dir / "r")), (15, 6))
        recorded = {"s1": 1.0, "s2": 1.0, "u": 1.0}
        done = self.report(tests, 1000, recorded)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("6 of 15 fixtures were unchanged", done.stdout)
        # No runner in the run: nothing is said.
        self.write_junit("-first.xml", [("s1", 1, "run"), ("s2", 1, "run"), ("u", 1, "run")])
        done = self.report(tests, 1000, recorded)
        self.assertNotIn("unchanged", done.stdout)

    def test_a_run_over_five_minutes_passes_with_a_warning(self):
        # The regression of #2104: every test passed and the run went over
        # 300 s on a slow runner. That warns; it does not fail.
        tests = self.write_tests(["a"])
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        within = self.report(tests, 300000, {"a": 1.0})
        self.assertEqual(within.returncode, 0, within.stderr)
        self.assertNotIn("over the time limit", within.stdout)
        over = self.report(tests, 300001, {"a": 1.0})
        self.assertEqual(over.returncode, 0, over.stderr)
        self.assertIn("over the time limit: the test run took 300.0 s (limit 300 s)",
                      over.stdout)
        self.assertIn("does not fail the run", over.stdout)

    def test_the_reported_instance_passes(self):
        # The numbers of the issue: 362.8 s, 1127.6 test-seconds against a
        # record of 794.7.
        tests = self.write_tests(["a"])
        self.write_junit("-first.xml", [("a", 1127.6, "run")])
        done = self.report(tests, 362800, {"a": 794.7})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("over the time limit", done.stdout)
        self.assertIn("the 1 tests that ran took 1127.6 s; the record has 794.7 s "
                      "for them (1.42 times", done.stdout)

    def test_a_uniform_slowdown_passes_but_a_growing_subset_fails(self):
        tests = self.write_tests(list("abcde"))
        recorded = dict.fromkeys("abcde", 1.0)
        for scale in (0.5, 3.0):
            for last, want in [(1, 0), (6, 0), (6.01, 3)]:
                with self.subTest(scale=scale, last=last):
                    runs = [(n, scale, "run") for n in "abcd"]
                    self.write_junit("-first.xml", runs + [("e", scale * last, "run")])
                    done = self.report(tests, 1000, recorded)
                    self.assertEqual(done.returncode, want, done.stdout + done.stderr)
                    self.assertIn(f"median factor {scale:.2f}", done.stdout)
                    if want == 3:
                        self.assertIn("times their adjusted record", done.stderr)

    def test_a_zero_time_counts_only_in_the_total(self):
        tests = self.write_tests(list("abcd"))
        self.write_junit("-first.xml", [("a", 0, "run"), ("b", 30, "run"),
                                        ("c", 2, "run"), ("d", 4, "run")])
        done = self.report(tests, 1000, {"a": 1, "b": 0, "c": 1, "d": 1})
        self.assertIn("median factor 3.00", done.stdout)
        self.assertEqual(done.returncode, 3)
        self.assertEqual(quick_tools.time_scale(["a"], {"a": 0}, {"a": 1}), 1.0)
        self.assertEqual(quick_tools.time_scale([], {}, {}), 1.0)

    def test_a_run_faster_than_the_record_passes(self):
        # The record of passes left fixtures out: the run is far below.
        tests = self.write_tests(["shard"])
        self.write_junit("-first.xml", [("shard", 3.0, "run")])
        done = self.report(tests, 1000, {"shard": 120.0})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("(0.03 times", done.stdout)

    def test_a_skipped_test_is_left_out_of_the_record_side(self):
        # b's 100 seconds would hide the growth of a if included.
        tests = self.write_tests(list("abcd"))
        base = [("b", 0.0, "notrun", "SKIP_RETURN_CODE=77"),
                ("c", 1, "run"), ("d", 1, "run")]
        recorded = {"a": 10.0, "b": 100.0, "c": 1.0, "d": 1.0}
        self.write_junit("-first.xml", [("a", 50.0, "run")] + base)
        over = self.report(tests, 1000, recorded)
        self.assertEqual(over.returncode, 3, over.stdout + over.stderr)
        self.assertIn("1 skipped", over.stdout)
        self.write_junit("-first.xml", [("a", 20.0, "run")] + base)
        self.assertEqual(self.report(tests, 1000, recorded).returncode, 0)

    def test_a_test_with_a_second_pass_is_left_out_and_named(self):
        # A timeout of 900 s and its passing rerun add up in the JUnit
        # times; one flake must not fail the ratio.
        tests = self.write_tests(["a", "flaky"])
        self.write_junit("-first.xml", [("a", 10.0, "run"), ("flaky", 900.0, "fail")])
        self.write_junit("-retry.xml", [("flaky", 5.0, "run")])
        self.write_retried(["flaky"])
        done = self.report(tests, 1000, {"a": 10.0, "flaky": 5.0})
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn("needed a second pass and passed it: flaky", done.stdout)
        self.assertIn("1 with a second pass", done.stdout)
        self.assertIn("(1.00 times", done.stdout)

    def test_a_test_with_no_recorded_time_is_left_out_and_named(self):
        tests = self.write_tests(["a", "new"])
        self.write_junit("-first.xml", [("a", 10.0, "run"), ("new", 500.0, "run")])
        done = self.report(tests, 1000, {"a": 10.0})
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn("1 with no recorded time (new)", done.stdout)

    def test_a_failed_run_is_not_judged_by_the_ratio(self):
        tests = self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [("a", 100.0, "run"), ("b", 1.0, "fail")])
        done = self.report(tests, 400000, {"a": 1.0, "b": 1.0},
                           env={"GITHUB_ACTIONS": "true"})
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn("failed: b", done.stderr)
        self.assertNotIn("::error", done.stdout)
        self.assertNotIn("does not fail the run", done.stdout)

    def test_a_recording_run_is_not_compared_with_the_record_it_replaces(self):
        tests = self.write_tests(["a", "b", "c"])
        self.write_junit("-first.xml", [("a", 100.0, "run"), ("b", 1, "run"), ("c", 1, "run")])
        done = self.report(tests, 1000, dict.fromkeys("abc", 1.0), env={"QUICK_RECORDING": "1"})
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn("recording; this run is not compared", done.stdout)
        # Without the variable the same run fails.
        self.assertEqual(self.report(tests, 1000, dict.fromkeys("abc", 1.0)).returncode, 3)

    def test_a_missing_or_malformed_record_is_status_2_and_named(self):
        tests = self.write_tests(["a"])
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        missing = self.dir / "no-such-times.txt"
        done = self.run_tool("report", tests, self.dir / "r", 1000, 300, 4, missing)
        self.assertEqual(done.returncode, 2, done.stdout + done.stderr)
        self.assertIn("cannot read the record", done.stderr)
        self.assertIn(str(missing), done.stderr)
        bad = self.dir / "bad-times.txt"
        bad.write_text("jobs 4\nwall_seconds 1\n")
        done = self.run_tool("report", tests, self.dir / "r", 1000, 300, 4, bad)
        self.assertEqual(done.returncode, 2, done.stdout + done.stderr)
        self.assertIn(str(bad), done.stderr)

    def test_report_keeps_the_first_failure_on_retry(self):
        tests = self.write_tests(["ok", "shard", "twice"])
        (self.dir / "r-first.xml").write_text(
            '<testsuite><testcase name="ok" time="1" status="run">'
            '<system-out>passing output</system-out></testcase>'
            '<testcase name="shard" time="1" status="fail"><failure/>'
            '<system-out>case.iron [FAIL]\n-want &lt;1&gt;\n+got 2\n::warning::text</system-out>'
            '</testcase><testcase name="twice" time="1" status="fail">'
            '<failure>failed before running</failure></testcase></testsuite>')
        self.write_junit("-retry.xml", [("shard", 1, "run"), ("twice", 1, "fail")])
        self.write_retried(["shard", "twice"])
        done = self.report(tests, 1000, {"ok": 1, "shard": 1, "twice": 1},
                           env={"GITHUB_ACTIONS": "true"})
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertIn("first failure of shard", done.stdout)
        self.assertIn("case.iron [FAIL]\n    | -want <1>\n    | +got 2", done.stdout)
        self.assertNotIn("passing output", done.stdout)
        self.assertNotIn("\n::warning::text", done.stdout)
        self.assertIn("failed before running", done.stdout)
        self.assertIn("needed a second pass and passed it: shard.", done.stdout)
        self.assertIn("failed: twice", done.stderr)

    def test_annotations_only_on_github_actions(self):
        tests = self.write_tests(["a", "b", "c", "flaky"])
        self.write_junit("-first.xml", [("a", 50.0, "run"), ("b", 1, "run"),
                                        ("c", 1, "run"), ("flaky", 1.0, "fail")])
        self.write_junit("-retry.xml", [("flaky", 1.0, "run")])
        self.write_retried(["flaky"])
        recorded = {"a": 10.0, "flaky": 1.0, "b": 1, "c": 1}
        done = self.report(tests, 400000, recorded, env={"GITHUB_ACTIONS": "true"})
        self.assertEqual(done.returncode, 3, done.stdout + done.stderr)
        lines = done.stdout.splitlines()
        self.assertTrue(any(line.startswith("::warning title=quick over the time limit::")
                            for line in lines), done.stdout)
        self.assertTrue(any(line.startswith("::warning title=quick second pass::")
                            for line in lines), done.stdout)
        self.assertTrue(any(line.startswith("::error title=quick over twice the record::")
                            for line in lines), done.stdout)
        plain = self.report(tests, 400000, recorded)
        self.assertEqual(plain.returncode, 3)
        self.assertNotIn("::", plain.stdout + plain.stderr)

    def test_report_refuses_a_run_that_left_a_test_out(self):
        tests = self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        done = self.report(tests, 1000, {"a": 1.0, "b": 1.0})
        self.assertEqual(done.returncode, 2)
        self.assertIn("not run: b", done.stderr)

    def test_a_malformed_record_is_refused(self):
        times = self.dir / "times.txt"
        times.write_text("jobs 4\nwall_seconds 1\n")
        with self.assertRaises(SystemExit):
            quick_tools.read_record(times)
        times.write_text("jobs 4\nwall_seconds 1\ntest_seconds 1\ntest a 1\ntest a 1\n")
        with self.assertRaises(SystemExit):
            quick_tools.read_record(times)



class Comparison(unittest.TestCase):
    def test_an_annotation_stays_one_line(self):
        self.assertEqual(quick_tools.annotation("warning", "t", "50% done\r\nnext"),
                         "::warning title=t::50%25 done%0D%0Anext")
        with self.assertRaises(AssertionError):
            quick_tools.annotation("warning", "a: b", "m")
        with self.assertRaises(AssertionError):
            quick_tools.annotation("notice", "t", "m")

    def test_only_tests_that_ran_passed_once_and_were_recorded_count(self):
        names = ["ran", "skip", "retry", "new", "absent"]
        times = {"ran": 4.0, "skip": 0.0, "retry": 905.0, "new": 7.0}
        recorded = {"ran": 2.0, "skip": 50.0, "retry": 5.0, "absent": 30.0}
        measured, total, compared, left_out = quick_tools.compared_with_record(
            names, times, {"skip": "SKIP"}, {"retry"}, recorded)
        self.assertEqual((measured, total, compared), (4.0, 2.0, ["ran"]))
        self.assertEqual(left_out, {"skipped": ["skip"], "retried": ["retry"],
                                    "unrecorded": ["new"]})

    def test_two_tests_of_one_name_are_one_entry_on_both_sides(self):
        # junit_times sums them, and so did the record.
        measured, total, compared, _ = quick_tools.compared_with_record(
            ["a", "a"], {"a": 6.0}, {}, set(), {"a": 3.0})
        self.assertEqual((measured, total, compared), (6.0, 3.0, ["a"]))

    def test_names_this_configuration_does_not_register_are_not_counted(self):
        # A sanitizer build registers no cost tests (quick-passed-over.txt):
        # their record is not on the recorded side.
        measured, total, _, _ = quick_tools.compared_with_record(
            ["a"], {"a": 1.0}, {}, set(), {"a": 1.0, "cost": 99.0})
        self.assertEqual((measured, total), (1.0, 1.0))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + sys.argv[2:])
