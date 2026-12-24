"""The coverage run (scripts/coverage.sh, coverage.yml) gives the verdict of
the tree, not of valgrind or of one killed test (#1726):

- the three valgrind instruction budgets that run valgrind on ironc are not
  registered in a coverage build, where valgrind cannot load the
  instrumented binary;
- one unreadable profile (a test killed at its timeout leaves one) does not
  fail the merge of all the others. With llvm-profdata on PATH the merge
  the script runs is tried on a directory with one good and one corrupt
  file.

Usage: test_coverage_run.py REPO_ROOT"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(sys.argv[1]).resolve()
failures = []


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}: {detail}")


cmake = (ROOT / "CMakeLists.txt").read_text()
for test in ("test_ml_check_budget", "test_diagnostic_budget", "test_check_field_scaling"):
    # The two budgets are performance checks run by hand (#2619, #2138).
    at = cmake.find(f"add_test(NAME {test}\n")
    if at < 0:
        at = cmake.find(f"iron_perf_manual_test({test}\n")
    expect(f"{test} registered", at >= 0)
    if at < 0:
        continue
    guard = cmake.rfind("if(", 0, at)
    cond = cmake[guard:cmake.index("\n", guard)]
    expect(f"{test} is left out of a coverage build", "NOT IRON_ENABLE_COVERAGE" in cond, cond)

script = (ROOT / "scripts" / "coverage.sh").read_text()
merge = [l for l in script.splitlines() if re.match(r"\s*(?:if\s+!\s+)?llvm-profdata merge\b", l)]
expect("one merge in coverage.sh", len(merge) == 1, merge)
expect("the merge leaves unreadable files out", all("--failure-mode=all" in l for l in merge), merge)

profdata = shutil.which("llvm-profdata")
if profdata and merge:
    with tempfile.TemporaryDirectory() as d:
        inputs = Path(d) / "profraw"
        inputs.mkdir()
        (inputs / "good.proftext").write_text(
            "main\n# Func Hash:\n0\n# Num Counters:\n1\n# Counter Values:\n1\n\n")
        # What a process killed while writing its profile leaves.
        (inputs / "15988323185953360004_3.profraw").write_bytes(bytes(range(256)) * 8)
        flags = ["-sparse", "--failure-mode=all"]
        r = subprocess.run([profdata, "merge", *flags, str(inputs), "-o", f"{d}/a.profdata"],
                           capture_output=True, text=True, timeout=60)
        expect("merge with a corrupt file succeeds", r.returncode == 0 and Path(f"{d}/a.profdata").is_file(),
               r.stderr)
        expect("the corrupt file is named in a warning",
               re.search(r"^warning: .*\.profraw", r.stderr, re.M) is not None, r.stderr)
        r = subprocess.run([profdata, "merge", "-sparse", str(inputs), "-o", f"{d}/b.profdata"],
                           capture_output=True, text=True, timeout=60)
        expect("without --failure-mode=all the merge fails (what #1726 saw)", r.returncode != 0, r.stderr)
        (inputs / "good.proftext").unlink()
        r = subprocess.run([profdata, "merge", *flags, str(inputs), "-o", f"{d}/c.profdata"],
                           capture_output=True, text=True, timeout=60)
        expect("no readable file at all still fails", r.returncode != 0, r.stderr)
else:
    print("note: no llvm-profdata on PATH; the merge itself was not tried")

if failures:
    print("\n".join(failures))
    sys.exit(1)
print("coverage_run OK")
