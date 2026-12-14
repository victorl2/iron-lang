"""Run each Iron program, checking its exit status and optional .expected file."""
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile


SANITIZER = re.compile(rb"(?:Address|Leak|Memory|Thread|UndefinedBehavior)Sanitizer|runtime error:")


def run_command(command, source, phase, timeout):
    with subprocess.Popen(command, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, start_new_session=True) as proc:
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            stdout, stderr = proc.communicate()
            reason = f"timed out after {timeout} seconds"
        else:
            reason = None
            if b"borrow audit:" in stderr:
                # docs/dev/BORROW-CHECK.md, "Run-time checks as an oracle"
                reason = "stopped at a run-time check in verified code (a borrow checker bug)"
            elif proc.returncode:
                reason = f"exited with status {proc.returncode}"
            elif SANITIZER.search(stderr) or SANITIZER.search(stdout):
                reason = "sanitizer report"
        if reason:
            sys.stderr.buffer.write(stdout + stderr)
            raise SystemExit(f"{source}: {phase} {reason}")
        return stdout, stderr


def run(compiler, source):
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "fixture"
        # Hang guards: ten minutes for a build that takes seconds, five
        # for a run that takes milliseconds (#1825).
        run_command([compiler, "build", source, "-o", exe], source, "build", 600)
        stdout, stderr = run_command([exe], source, "execution", 300)
        expected = source.with_suffix(".expected")
        if expected.exists() and stdout != expected.read_bytes():
            sys.stderr.buffer.write(stdout + stderr)
            raise SystemExit(f"{source}: output differs from {expected}")


if __name__ == "__main__":
    # Every build carries the borrow audit's stamp table.
    os.environ.setdefault("IRON_BORROW_AUDIT", "1")
    sources = sorted(Path(sys.argv[2]).glob("*.iron"))
    if not sources:
        raise SystemExit(f"No Iron programs in {sys.argv[2]}")
    for source in sources:
        run(sys.argv[1], source)
    print(f"{len(sources)} programs ran successfully")
