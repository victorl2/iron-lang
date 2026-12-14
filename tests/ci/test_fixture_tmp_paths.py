"""No run fixture that Windows runs writes under "/tmp".

"/tmp" is not a directory on Windows. Two fixtures wrote there and the
failed write went unseen until the file operations returned a Result
(#1901, #1904): the Windows corpus failed on main, after the merge. A
fixture uses the working directory (a relative name, removed at the end),
or OS.env_or("TEMP", "/tmp") as tests/integration/v4/regressions/
stdlib_calls.iron does, or says `@posix-only` in its first ten lines
(tests/windows/run_v4.ps1 then skips it).

Usage: test_fixture_tmp_paths.py REPO_ROOT"""
from pathlib import Path
import re
import sys

corpus = Path(sys.argv[1]).resolve() / "tests" / "integration" / "v4"
literal = re.compile(r'"/tmp/')
found = []
count = 0
for path in sorted(corpus.rglob("*.iron")):
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    count += 1
    if any("@posix-only" in line for line in lines[:10]):
        continue
    for number, line in enumerate(lines, 1):
        if literal.search(line):
            found.append(f"{path.relative_to(corpus.parents[2])}:{number}: {line.strip()}")

if count < 1000:
    print(f"FAIL: only {count} fixtures under {corpus}; the check would pass without checking")
    sys.exit(1)
if found:
    print("\n".join(found))
    print(f'FAIL: {len(found)} lines name a path under "/tmp" in a fixture that Windows runs '
          "(see tests/ci/test_fixture_tmp_paths.py)")
    sys.exit(1)
print(f"fixture_tmp_paths OK: {count} fixtures")
