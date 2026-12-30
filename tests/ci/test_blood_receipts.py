#!/usr/bin/env python3
"""The receipts of bench/blood/results are whole, and the validator sees one
that is not (#3371). Files only: nothing is measured here."""
import copy
import json
import os
import struct
import sys
import tempfile
import unittest

BENCH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "bench", "blood")
sys.path.insert(0, BENCH)
import capture  # noqa: E402
import gates  # noqa: E402
import stats  # noqa: E402
import suites  # noqa: E402
import threads  # noqa: E402
import validate_receipts  # noqa: E402

RESULTS = os.path.join(BENCH, "results")
with open(os.path.join(BENCH, "receipt.schema.json")) as f:
    SCHEMA = json.load(f)


def receipts():
    return sorted(os.path.join(d, n) for d, _, names in os.walk(RESULTS) for n in names)


def problems(receipt, place=None):
    with tempfile.TemporaryDirectory() as root:
        m = receipt["machine"]
        path = os.path.join(root, place or f"{receipt['iron_version']}/{receipt['suite']}.{m['system'].lower()}-{m['architecture']}.json")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            json.dump(receipt, f)
        return "\n".join(validate_receipts.check(path, root, SCHEMA))


class Receipts(unittest.TestCase):
    def test_the_repository_holds_whole_receipts(self):
        self.assertTrue(receipts())
        for path in receipts():
            self.assertEqual(list(validate_receipts.check(path, RESULTS, SCHEMA)), [], path)

    def change(self, expected, edit):
        with open(receipts()[0]) as f:
            receipt = json.load(f)
        self.assertEqual(problems(receipt), "")
        edit(receipt)
        self.assertRegex(problems(receipt), expected)

    def test_a_changed_number_is_seen(self):
        def ratio(r): r["workloads"][0]["comparisons"][0]["ratio"] += 0.01
        def median(r): next(iter(r["workloads"][0]["results"].values()))["wall_ns_median"] -= 1
        def sample(r): next(iter(r["workloads"][0]["results"].values()))["samples"]["wall_ns"][0] //= 2
        def dropped(r): next(iter(r["workloads"][0]["results"].values()))["samples"]["wall_ns"].pop()
        self.change("comparisons are not those", ratio)
        self.change("medians of .* are not those", median)
        self.change("are not those of", sample)
        self.change("not one sample a run", dropped)

    def test_a_tier_that_was_not_earned_is_seen(self):
        def promote(r): r.update(measurement_tier="publishable")
        def erase(r): r["gates"].pop()
        def few(r): r["session"].update(runs=9)
        self.change("its gates say exploratory", lambda r: (r["workloads"][0].update(load_before=9.0),
                    r.update(gates=gates.gates(r["machine"]["system"], r["session"], r["workloads"])), promote(r)))
        self.change("the gates are not those", erase)
        self.change("not one sample a run", few)

    def test_a_missing_side_is_seen(self):
        def without(role):
            def edit(r):
                for p in [p for p, d in r["programs"].items() if d["role"] == role]:
                    for w in r["workloads"]:
                        w["results"].pop(p, None)
            return edit
        self.change("no blood", without("blood"))
        self.change("no reference", without("reference"))

    def test_a_private_word_or_a_wrong_place_is_seen(self):
        self.change("a path, a host", lambda r: r.update(title="/Users/someone/bench"))
        self.change("a path, a host", lambda r: r["machine"].update(cpu="box.local"))
        with open(receipts()[0]) as f:
            self.assertIn("it belongs at", problems(json.load(f), "elsewhere.json"))

    def test_c_does_not_count_as_safe_iron(self):
        def iron(r):
            return next(w for p, w in r["workloads"][0]["results"].items() if r["programs"][p]["role"] == "iron")
        self.change("under idiomatic-safe and its hot path is runtime-c",
                    lambda r: iron(r).update(tier="idiomatic-safe", hot_path={"written_in": "runtime-c", "files": ["src/runtime/iron_string.c"]}))
        self.change("under idiomatic-safe and its hot path is iron-unchecked",
                    lambda r: iron(r).update(tier="idiomatic-safe", hot_path={"written_in": "iron-unchecked", "files": ["src/stdlib/json.iron"]}))
        self.change("hold C and the hot path says iron-safe",
                    lambda r: iron(r).update(tier="idiomatic-safe", hot_path={"written_in": "iron-safe", "files": ["src/stdlib/iron_json.c"]}))
        self.change("name its files", lambda r: iron(r).update(hot_path={"written_in": "runtime-c", "files": []}))

    def test_an_unknown_field_is_seen(self):
        self.change("does not know", lambda r: r.update(note="fast"))


class Gates(unittest.TestCase):
    WORK = {"load_before": 0.4, "other_cpu": 0.2, "parity": {"ok": True},
            "results": {"iron": {"samples": {"instructions": [9] * 10, "cycles": [3] * 10, "performance_core_share": [1.0] * 10}}}}
    SESSION = {"order": "ABBA", "runs": 10, "locked": True, "pinned_cpu": 2, "mains_power": True}

    def tier(self, system="Linux", work=None, **session):
        return gates.tier(gates.gates(system, {**self.SESSION, **session}, [{**self.WORK, **(work or {})}]))

    def test_each_gate_holds_alone(self):
        self.assertEqual(self.tier(), "publishable")
        self.assertEqual(self.tier("macOS", pinned_cpu=None), "publishable")
        samples = self.WORK["results"]["iron"]["samples"]
        slow = {"iron": {"samples": {**samples, "performance_core_share": [1.0] * 9 + [0.5]}}}
        uncounted = {"iron": {"samples": {**samples, "cycles": None}}}
        for tier in (self.tier(runs=9), self.tier(locked=False), self.tier(pinned_cpu=None), self.tier(work={"load_before": 0.51}),
                     self.tier(work={"other_cpu": 0.51}), self.tier(work={"parity": {"ok": False}}), self.tier(work={"results": uncounted}),
                     self.tier("macOS", mains_power=False), self.tier("macOS", work={"results": slow})):
            self.assertEqual(tier, "exploratory")


class Method(unittest.TestCase):
    def test_the_order_is_a_b_b_a(self):
        self.assertEqual([o for _, o in capture.rounds(["a", "b", "c"], 1, 3)],
                         [["a", "b", "c"], ["c", "b", "a"], ["a", "b", "c"], ["c", "b", "a"]])
        self.assertEqual([r for r, _ in capture.rounds(["a"], 2, 2)], [-2, -1, 0, 1])

    def test_the_ratio_is_above_one_when_iron_is_faster(self):
        def result(ns): return {"samples": {"wall_ns": [ns + i for i in range(10)], "instructions": None}, "tier": "unchecked"}
        got = stats.comparisons({"iron": "iron", "lib": "reference", "b": "blood"}, {"lib": result(2000), "b": result(500), "iron": result(1000)})
        self.assertEqual([(c["of"], c["against"], c["verdict"]) for c in got],
                         [("iron", "lib", "faster"), ("iron", "b", "slower"), ("b", "lib", "faster")])
        self.assertAlmostEqual(got[0]["ratio"], 1.99, 1)

    def test_the_named_files_are_in_the_repository(self):
        ids = [w["id"] for s in suites.SUITES.values() for w in s["workloads"]]
        self.assertEqual(sorted(ids), sorted(suites.HOT_PATHS))
        for _, files in suites.HOT_PATHS.values():
            for name in files:
                self.assertTrue(os.path.exists(os.path.join(BENCH, "..", "..", name)), name)

    def test_the_result_line_of_a_program_with_threads(self):
        line = "note\nRESULT workload=s2 runtime=iron ops=75024 elapsed_ns=12 p99_ns=0 checksum=7\n"
        other = line.replace("iron", "go").replace("elapsed_ns=12", "elapsed_ns=99")
        self.assertEqual(threads.same_work(threads.result(line)), threads.same_work(threads.result(other)))
        self.assertNotEqual(threads.same_work(threads.result(line)), threads.same_work(threads.result(line.replace("75024", "75023"))))
        for text in ("", "elapsed_ns=12\n"):
            with self.assertRaises(ValueError):
                threads.result(text)

    def test_the_counts_of_two_kinds_of_cores_are_added_as_they_are(self):
        def counters(*reads):
            pipes = [os.pipe() for _ in reads]
            for (_, write), values in zip(pipes, reads):
                os.write(write, struct.pack("QQQ", *values))
                os.close(write)
            return [read for read, _ in pipes]
        # A thread that ran a quarter of its time on the other kind of core.
        self.assertEqual(threads._read_counters(counters((750, 100, 75), (250, 100, 25))), 1000)
        # One kind: the counter shared its place with another.
        self.assertEqual(threads._read_counters(counters((500, 100, 50))), 1000)
        self.assertEqual(threads._read_counters(counters((0, 100, 0))), 0)

    def test_the_processors_of_a_list(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
            f.write("0-2,8,10-11\n")
            f.flush()
            self.assertEqual(threads._cpu_list(f.name), [0, 1, 2, 8, 10, 11])

    def test_every_workload_has_the_three_sides(self):
        for name, suite in suites.SUITES.items():
            for work in suite["workloads"]:
                roles = [suite["programs"][p]["role"] for p in work["commands"]]
                self.assertEqual([roles.count(r) for r in ("reference", "blood", "iron")], [1, 1, 1], f"{name} {work['id']}")
                for p, argv in work["commands"].items():
                    self.assertEqual(argv[0], suite["programs"][p]["binary"])


if __name__ == "__main__":
    unittest.main()
