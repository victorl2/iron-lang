#!/usr/bin/env python3
"""The programs of docs/diagnostics/, docs/guide/ and AGENTS.md compile and
run, or are refused with the code they claim (#3247): scripts/test_doc_examples.sh
over each file, four at once.

Usage: programs.py IRON
"""

import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))

import build_docs  # noqa: E402


def main():
    iron = str(Path(sys.argv[1]).resolve())
    short = (build_docs.CARDS, build_docs.DIAGNOSTICS)
    files = [path for path in build_docs.sources()
             if (path.parent in short or path == build_docs.AGENTS) and "```iron\n" in path.read_text(encoding="utf-8")]

    def check(path):
        # As scripts/check_doc_examples.sh reads it.
        build_only = "<!-- doctest-build-only: " in path.read_text(encoding="utf-8")
        return subprocess.run(["bash", "scripts/test_doc_examples.sh", iron], cwd=ROOT,
                              env={**os.environ, "MD_FILE": str(path), "DOCTEST_BUILD_ONLY": "1" if build_only else "0"},
                              capture_output=True, text=True)

    failed = 0
    with ThreadPoolExecutor(4) as pool:
        for path, done in zip(files, pool.map(check, files)):
            if done.returncode != 0:
                failed += 1
                print(f"FAIL {path.relative_to(ROOT)}")
                print("\n".join(line for line in done.stdout.splitlines() if not line.startswith("PASS")), done.stderr)
    if failed or len(files) < 200:
        print(f"{failed} of {len(files)} files failed")
        sys.exit(1)
    print(f"shipped_docs_programs OK: {len(files)} files")


if __name__ == "__main__":
    main()
