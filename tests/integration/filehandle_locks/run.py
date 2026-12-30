#!/usr/bin/env python3
"""FileHandle.read_into_at and the locks on a range of bytes (#3713).

    run.py IRONC

Reads at an offset, locks between handles of one program, and locks between
an Iron program and another one that takes the older kind of fcntl lock, as
SQLite does. Each in every mode of the borrow checker."""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))

READS = """middle 3 .345..
end 2 8945..
at the end 0
past the end 0
nothing 0
position 10
write only true
closed true
"""

LOCKS = """a shares true
b shares true
c alone false
c beside true
a sees c true c sees itself free false
a alone false
b gives back ok
a alone true
b shares false
a shares ok true
b shares true
still held false
a remains false
free true
closed closed error closed
no bytes closed true false
large true
"""


def check(name, got, want):
    if got != want:
        sys.exit(f"{name}:\n--- got\n{got}\n--- want\n{want}")


def main():
    ironc = os.path.abspath(sys.argv[1])
    valgrind = shutil.which("valgrind") if sys.platform == "linux" else None
    with tempfile.TemporaryDirectory(prefix="iron-locks-") as work:
        for mode in ("off", "on", "strict"):
            exe = os.path.join(work, f"locks_{mode}")
            subprocess.run([ironc, "build", f"--borrow-check={mode}",
                            os.path.join(HERE, "locks.iron"), "-o", exe], check=True, cwd=work)
            run = [exe]
            if valgrind and mode == "off":
                run = [valgrind, "-q", "--error-exitcode=97", "--leak-check=full", exe]

            def call(what, path):
                r = subprocess.run(run + [what, path], capture_output=True, text=True)
                if r.returncode != 0:
                    sys.exit(f"{what}: exit {r.returncode}\n{r.stdout}{r.stderr}")
                return r.stdout

            path = os.path.join(work, f"file_{mode}")
            check("reads", call("reads", path), READS)
            check("locks", call("locks", path), LOCKS)

            r = subprocess.run([exe, "negative", path], capture_output=True, text=True)
            if r.returncode == 0 or "FileHandle.try_lock with a negative offset" not in r.stderr:
                sys.exit(f"negative: exit {r.returncode}\n{r.stderr}")

            if os.name == "nt":
                continue
            import fcntl
            with open(path, "r+b") as f:
                fcntl.lockf(f, fcntl.LOCK_SH | fcntl.LOCK_NB, 5, 100)
                check("other, shared", call("other", path),
                      "other held true shared true alone false\n")
                fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB, 5, 100)
                check("other, alone", call("other", path),
                      "other held true shared false alone false\n")
                fcntl.lockf(f, fcntl.LOCK_UN, 5, 100)
                check("other, none", call("other", path),
                      "other held false shared true alone true\n")

                # The lock of the Iron program keeps this one out, and ends
                # with the program, however it ends.
                holder = subprocess.Popen([exe, "hold", path], stdout=subprocess.DEVNULL)
                try:
                    end = time.monotonic() + 120
                    while not os.path.exists(path + ".held"):
                        if holder.poll() is not None or time.monotonic() > end:
                            sys.exit("hold: the program did not take the lock")
                        time.sleep(0.02)
                    try:
                        fcntl.lockf(f, fcntl.LOCK_SH | fcntl.LOCK_NB, 1, 104)
                        sys.exit("hold: the lock keeps nobody out")
                    except OSError:
                        pass
                finally:
                    holder.send_signal(signal.SIGKILL)
                    holder.wait()
                fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB, 10, 100)
    print("filehandle locks OK")


main()
