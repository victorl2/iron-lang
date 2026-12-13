#!/usr/bin/env python3
"""The guard on the quick subset's limit does guard (#1730): a record over
five minutes, a test added without a new record and a record whose numbers
are not one run's are each refused; the build targets of the subset are
found in commands and environments; a run's report goes over the limit when
the run did.

Usage: test_quick_tools.py QUICK_TOOLS_PY
"""

import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS_PATH = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location("quick_tools", TOOLS_PATH)
quick_tools = importlib.util.module_from_spec(spec)
spec.loader.exec_module(quick_tools)


def record(tests, wall=None, total=None, jobs=8):
    total = sum(tests.values()) if total is None else total
    wall = max(max(tests.values()), total / 8) if wall is None else wall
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
        # 1210 test-seconds fit in 300 s on eight workers, not on four.
        tests = {f"t{i}": 121.0 for i in range(10)}
        problems = quick_tools.check_record(record(tests, wall=200.0), list(tests))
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

    def test_a_total_that_is_not_the_sum_is_refused(self):
        problems = quick_tools.check_record(
            record({"a": 400.0, "b": 400.0}, wall=250.0, total=100.0), ["a", "b"])
        self.assertTrue(any("not the sum" in p for p in problems), problems)

    def test_a_wall_time_no_run_could_have_is_refused(self):
        # Shorter than its longest test.
        problems = quick_tools.check_record(
            record({"a": 200.0, "b": 1.0}, wall=50.0), ["a", "b"])
        self.assertTrue(any("longest recorded test" in p for p in problems), problems)
        # Shorter than eight workers need.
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

    def run_tool(self, *args):
        return subprocess.run(
            [sys.executable, str(TOOLS_PATH), *map(str, args)],
            capture_output=True, text=True, check=False)

    def write_tests(self, names):
        path = self.dir / "tests.json"
        path.write_text(json.dumps({"tests": [{"name": n} for n in names]}))
        return path

    def write_junit(self, suffix, cases):
        body = "".join(
            f'<testcase name="{name}" time="{seconds}" status="{status}"/>'
            for name, seconds, status in cases)
        (self.dir / f"r{suffix}").write_text(f"<testsuite>{body}</testsuite>")

    def test_record_then_read_round_trips(self):
        tests = self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [("a", 1.5, "run"), ("b", 2.25, "run")])
        times = self.dir / "times.txt"
        done = self.run_tool("record", tests, self.dir / "r", 2500, 8, times)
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
            self.run_tool("record", tests, self.dir / "r", 1000, 8, times).returncode, 0)
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        self.assertNotEqual(
            self.run_tool("record", tests, self.dir / "r", 1000, 4, times).returncode, 0)
        self.assertFalse(times.exists())

    def test_a_run_that_needed_a_second_pass_is_not_recorded(self):
        tests = self.write_tests(["a"])
        times = self.dir / "times.txt"
        self.write_junit("-first.xml", [("a", 1.0, "fail")])
        self.write_junit("-retry.xml", [("a", 1.0, "run")])
        self.assertNotEqual(
            self.run_tool("record", tests, self.dir / "r", 2000, 8, times).returncode, 0)
        self.assertFalse(times.exists())

    def test_two_tests_of_one_name_fail_when_either_does(self):
        tests = self.write_tests(["a", "a"])
        self.write_junit("-first.xml", [("a", 1.0, "fail"), ("a", 2.0, "run")])
        times, failed = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(times, {"a": 3.0})
        self.assertEqual(failed, {"a"})
        self.write_junit("-retry.xml", [("a", 1.0, "run")])
        times, failed = quick_tools.junit_times(str(self.dir / "r"))
        self.assertEqual(failed, set())
        self.assertEqual(times, {"a": 4.0})

    def test_report_is_3_over_the_limit_and_0_within(self):
        tests = self.write_tests(["a"])
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        within = self.run_tool("report", tests, self.dir / "r", 300000, 300, 8)
        self.assertEqual(within.returncode, 0, within.stderr)
        over = self.run_tool("report", tests, self.dir / "r", 300001, 300, 8)
        self.assertEqual(over.returncode, 3, over.stderr)

    def test_report_refuses_a_run_that_left_a_test_out(self):
        tests = self.write_tests(["a", "b"])
        self.write_junit("-first.xml", [("a", 1.0, "run")])
        done = self.run_tool("report", tests, self.dir / "r", 1000, 300, 8)
        self.assertEqual(done.returncode, 2)
        self.assertIn("not run: b", done.stderr)

    def test_a_malformed_record_is_refused(self):
        times = self.dir / "times.txt"
        times.write_text("jobs 8\nwall_seconds 1\n")
        with self.assertRaises(SystemExit):
            quick_tools.read_record(times)
        times.write_text("jobs 8\nwall_seconds 1\ntest_seconds 1\ntest a 1\ntest a 1\n")
        with self.assertRaises(SystemExit):
            quick_tools.read_record(times)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + sys.argv[2:])
