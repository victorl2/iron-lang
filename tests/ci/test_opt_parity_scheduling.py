#!/usr/bin/env python3
"""Exercise the parity oracle's compiler budget, exit codes and deadlines."""

import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path


def executable(path: Path, body: str) -> None:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_opt_parity_scheduling.py SOURCE_DIR", file=sys.stderr)
        return 2

    source_dir = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="iron-parity-scheduling-") as temporary:
        root = Path(temporary)
        state = root / "state"
        fixtures = root / "fixtures"
        state.mkdir()
        fixtures.mkdir()
        (fixtures / "fixed_resource.iron").write_text("func main() {}\n", encoding="utf-8")

        compiler = root / "fake-ironc"
        executable(
            compiler,
            """#!/usr/bin/env bash
set -eu
state=$IRON_PARITY_TEST_STATE
if [ "${PARITY_JOBS:-1}" -ge 2 ]; then
    # Two slots: the two compilers of a fixture must run side by side. Each
    # says that it started and waits for the other; a compiler that waited
    # in vain (a minute: a hang guard, not a measure of the machine) ran
    # alone. No sleep decides whether they overlap.
    : > "$state/build-started.$$"
    waited=0
    while [ "$(ls "$state" | grep -c '^build-started[.]')" -lt 2 ]; do
        if [ "$waited" -ge 600 ]; then
            touch "$state/build-alone"
            break
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    [ -e "$state/build-alone" ] || touch "$state/build-overlap"
# One slot. The lock is an exclusive create made by the shell itself.
# `mkdir` is not one everywhere: uutils mkdir reports success for a
# directory that another process created between its existence check and
# its own create. The sleep widens the window in which a second compiler
# would be caught; a slow machine only widens it further.
elif ( set -C; : > "$state/build-lock" ) 2>/dev/null; then
    sleep 0.2
    rm "$state/build-lock"
else
    touch "$state/build-overlap"
    sleep 0.2
fi
source=${@: -1}
name=$(basename "$source" .iron)
cat > "$name" <<'PROGRAM'
#!/usr/bin/env bash
set -eu
state=$IRON_PARITY_TEST_STATE
case "${IRON_PARITY_TEST_MODE:-locks}:$(basename "$(dirname "$0")")" in
    hang:o|hang:n|hang-opt:o|hang-no-opt:n) sleep 3600; exit 0 ;;
    status-124:*) exit 124 ;;
    different:n) exit 23 ;;
    different:o) exit 17 ;;
    locks:*) ;;
    *) exit 0 ;;
esac
if ( set -C; : > "$state/run-lock" ) 2>/dev/null; then
    sleep 0.2
    echo ok
    rm "$state/run-lock"
else
    touch "$state/run-overlap"
    echo collision
fi
PROGRAM
chmod +x "$name"
""",
        )

        # The deadline of a program that must hang is short, since each hang
        # costs it once; it is still far above what the partner that must
        # finish takes (a shell script that exits at once). Everything else
        # gets a limit that only a hang reaches.
        def check(mode: str, workers: int, status: int, message: str) -> None:
            for started in state.glob("build-started.*"):
                started.unlink()
            environment = dict(
                os.environ,
                IRON_PARITY_TEST_STATE=str(state),
                IRON_PARITY_TEST_MODE=mode,
                PARITY_JOBS=str(workers),
                PARITY_TIMEOUT="5" if mode.startswith("hang") else "300",
                IRON_TEST_TIMEOUT_SCALE="1",
            )
            result = subprocess.run(
                [str(source_dir / "tests/oracles/opt_parity.sh"), str(compiler), str(fixtures)],
                capture_output=True, text=True, timeout=900, env=environment,
            )
            output = result.stdout + result.stderr
            assert result.returncode == status, output
            assert message in result.stdout, output

        check("locks", 1, 0, "1 agree, 0 disagree")
        assert not (state / "build-overlap").exists(), "two compilers used a single slot"
        check("locks", 2, 0, "1 agree, 0 disagree")
        assert (state / "build-overlap").exists(), "two reserved compiler slots went unused"
        assert not (state / "build-alone").exists(), "a compiler waited a minute for its partner"
        assert not (state / "run-overlap").exists(), "runtime partners overlapped"
        check("status-124", 2, 0, "1 agree, 0 disagree")
        check("different", 2, 1, "exit 17 vs 23")
        check("hang-opt", 2, 1, "optimized=timeout, --no-optimize=0")
        check("hang-no-opt", 2, 1, "optimized=0, --no-optimize=timeout")
        check("hang", 2, 1, "optimized=timeout, --no-optimize=timeout")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
