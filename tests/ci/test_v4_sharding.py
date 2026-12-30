#!/usr/bin/env python3
"""Prove that the eight acceptance shards partition the full v4 corpus."""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_v4_sharding.py REPO", file=sys.stderr)
        return 2

    repo = Path(sys.argv[1])
    expected = {
        str(path.resolve())
        for path in (repo / "tests/integration/v4").rglob("*.iron")
    }
    observed: set[str] = set()
    # The runner only lists fixtures here, but it wants a compiler binary
    # that exists. `true` is /bin/true on Linux and /usr/bin/true on macOS.
    stand_in = shutil.which("true") or "/usr/bin/true"
    for shard in range(1, 9):
        env = os.environ.copy()
        env.update(
            IRON_TEST_LIST_ONLY="1",
            IRON_TEST_SHARD=f"{shard}/8",
            IRON_TEST_JOBS="1",
        )
        result = subprocess.run(
            [str(repo / "tests/run_tests.sh"), "v4", stand_in],
            cwd=repo,
            env=env,
            check=True,
            capture_output=True,
            text=True,
        )
        fixtures = {
            line.removeprefix("FIXTURE ")
            for line in result.stdout.splitlines()
            if line.startswith("FIXTURE ")
        }
        overlap = observed & fixtures
        assert not overlap, f"fixtures occur in multiple shards: {sorted(overlap)[:3]}"
        observed.update(fixtures)

    assert observed == expected, (
        f"shards lost {len(expected - observed)} fixtures and added "
        f"{len(observed - expected)}"
    )
    # A retry can pass even though the first run differed beyond the
    # lines the fixture runner used to print (#2512).
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "late.iron"
        source.write_text("func main() {}\n")
        prefix = "one\ntwo\nthree\nfour\nfive\n"
        source.with_suffix(".expected").write_text(prefix + "expected six\n")
        compiler = root / "build"
        compiler.write_text(
            "#!/bin/sh\ncat >late <<'END'\n#!/bin/sh\n"
            f"printf '%s\\n' '{prefix}actual six'\nEND\nchmod +x late\n")
        compiler.chmod(0o755)
        result = subprocess.run(
            [str(repo / "tests/run_tests.sh"), "v4", str(compiler)],
            cwd=repo, check=True, capture_output=True, text=True,
            env=dict(os.environ, IRON_TEST_ONE=str(source), IRON_TEST_RESULTS=tmp,
                     IRON_TEST_NO_RESULT_CACHE="1"),
        )
        assert "[FAIL]" in result.stdout, result.stdout
        assert "-expected six\n+actual six" in result.stdout, result.stdout
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
