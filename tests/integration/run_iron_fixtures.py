"""Run each Iron program, checking its exit status and optional .expected file."""
import os
from pathlib import Path
import re
import signal
import subprocess
import sys


SANITIZER = re.compile(rb"(?:Address|Leak|Memory|Thread|UndefinedBehavior)Sanitizer|runtime error:")


def run(compiler, source):
    with subprocess.Popen([compiler, "run", source], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, start_new_session=True) as proc:
        try:
            # The limit covers compiling too: a program importing raylib
            # compiles the bindings, which takes over 20 seconds on a busy host.
            stdout, stderr = proc.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            # ironc waits for the executable. Terminate both on a deadlock.
            os.killpg(proc.pid, signal.SIGKILL)
            stdout, stderr = proc.communicate()
            reason = "timed out after 120 seconds"
        else:
            reason = None
            if proc.returncode:
                reason = f"exited with status {proc.returncode}"
            elif SANITIZER.search(stderr) or SANITIZER.search(stdout):
                reason = "sanitizer report"
            else:
                expected = source.with_suffix(".expected")
                if expected.exists() and stdout != expected.read_bytes():
                    reason = f"output differs from {expected}"
        if reason:
            sys.stderr.buffer.write(stdout + stderr)
            raise SystemExit(f"{source}: {reason}")


if __name__ == "__main__":
    sources = sorted(Path(sys.argv[2]).glob("*.iron"))
    if not sources:
        raise SystemExit(f"No Iron programs in {sys.argv[2]}")
    for source in sources:
        run(sys.argv[1], source)
    print(f"{len(sources)} programs ran successfully")
