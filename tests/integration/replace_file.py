#!/usr/bin/env python3
"""IO.replace_file (#3269): the order of what it does, and what is left when
a step fails or the process ends there.

  replace_file.py IRONC_BIN REPO_ROOT CC

On Linux a preloaded library (replace_file/fault.c) records the calls and
makes one of them fail, or kills the process, before and after each step.
After every run the path must hold the old contents or the new, whole; the
outcome the program prints must say which; and no temporary file may be left
unless the process was killed. The cases that need no injected fault run on
every POSIX system.

What this shows is the order of the calls and the state each failure leaves.
It does not cut the power of a device.
"""
import errno
import os
import resource
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

IRONC, ROOT, CC = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3]
SRC = ROOT / "tests/integration/replace_file"
OLD = b"the old checkpoint\n" * 3
NEW = bytes(range(256)) * 40 + b"the new checkpoint\0\n"
failed = []
cases = 0


def note(text):
    failed.append(text)
    print("FAIL:", text)


class Run:
    """One call of the program in a directory of its own."""

    def __init__(self, program, work, name, old=OLD, new=NEW, path="state.bin", fault=None,
                 shim=None, prepare=None, limit=None):
        global cases
        cases += 1
        self.name = name
        self.dir = work / "run"
        shutil.rmtree(self.dir, ignore_errors=True)
        self.dir.mkdir()
        (work / "new.bin").write_bytes(new)
        if old is not None:
            (self.dir / "state.bin").write_bytes(old)
        if prepare:
            prepare(self.dir)
        env = dict(os.environ)
        trace = work / "trace.txt"
        trace.unlink(missing_ok=True)
        if shim:
            env.update(LD_PRELOAD=str(shim), REPLACE_TRACE=str(trace))
            if fault:
                env["REPLACE_FAULT"] = fault

        def limits():
            if limit is not None:
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))

        p = subprocess.run([program, path, work / "new.bin"], cwd=self.dir, env=env,
                           capture_output=True, text=True, preexec_fn=limits,
                           restore_signals=limit is None)
        self.killed = p.returncode == -signal.SIGKILL
        self.said = p.stdout.strip()
        if p.returncode != 0 and not self.killed:
            self.note(f"exit {p.returncode}: {p.stderr[:300]}")
        self.trace = trace.read_text().split("\n")[:-1] if trace.exists() else []

    def note(self, text):
        note(f"{self.name}: {text}")

    def holds(self, wanted, path="state.bin"):
        file = self.dir / path
        got = file.read_bytes() if file.exists() else None
        if got != wanted:
            size = "nothing" if got is None else f"{len(got)} bytes"
            self.note(f"the path holds {size}, not the {'old' if wanted != NEW else 'new'} contents")

    def says(self, wanted):
        if self.said != wanted:
            self.note(f"said '{self.said}', wanted '{wanted}'")

    def leftovers(self):
        return [f for f in os.listdir(self.dir) if f.startswith(".iron-replace-")]

    def clean(self):
        if self.leftovers():
            self.note(f"left {self.leftovers()}")


def plain(program, work):
    """No injected fault."""
    def run(name, **how):
        return Run(program, work, name, **how)

    synced = "complete"
    for old in (OLD, None):
        for new in (NEW, b"", b"x" * 5_000_000):
            r = run(f"{len(new)} bytes over {'a file' if old else 'nothing'}", old=old, new=new)
            r.says(synced)
            if (r.dir / "state.bin").read_bytes() != new:
                r.note("the path does not hold the new contents")
            r.clean()

    r = run("a path with a directory", path="./state.bin")
    r.says(synced), r.holds(NEW), r.clean()

    # The permissions of the file that is replaced are kept; a new file has
    # those of any file the program creates.
    r = run("permissions kept", prepare=lambda d: (d / "state.bin").chmod(0o640))
    mode = stat.S_IMODE((r.dir / "state.bin").stat().st_mode)
    if mode != 0o640:
        r.note(f"mode {mode:o}")
    umask = os.umask(0o027)
    r = run("permissions of a new file", old=None)
    os.umask(umask)
    mode = stat.S_IMODE((r.dir / "state.bin").stat().st_mode)
    if mode != 0o640:
        r.note(f"mode {mode:o}")

    # A symbolic link at the path is replaced; what it leads to is not.
    def link(d):
        (d / "state.bin").rename(d / "target.bin")
        (d / "state.bin").symlink_to("target.bin")
    r = run("a symbolic link", prepare=link)
    r.says(synced), r.holds(NEW), r.holds(OLD, "target.bin")
    if (r.dir / "state.bin").is_symlink():
        r.note("the path is still a link")

    # What fails before anything is created.
    for name, path, wanted in (
            ("a missing directory", "none/state.bin", "NotFound none/state.bin"),
            ("a directory that is a file", "state.bin/x", "NotDirectory state.bin/x"),
            ("a directory", ".", "IsDirectory ."),
            ("a name that ends in a slash", "x/", "InvalidPath x/"),
            ("no name", "", "InvalidPath"),
            ("a name that is too long", "n" * 300, "InvalidPath " + "n" * 300)):
        r = run(name, path=path)
        r.says(f"not replaced: {wanted}"), r.holds(OLD), r.clean()
    r = run("a pipe", old=None, prepare=lambda d: os.mkfifo(d / "state.bin"))
    r.says("not replaced: InvalidPath state.bin"), r.clean()

    if os.geteuid() != 0:
        r = run("a directory that cannot be written", prepare=lambda d: d.chmod(0o555))
        r.says("not replaced: PermissionDenied state.bin"), r.holds(OLD), r.clean()
        r.dir.chmod(0o755)

    # The system's own refusal in the middle of the contents.
    r = run("a limit on the size of a file", limit=4096)
    r.says(f"not replaced: Other state.bin {errno.EFBIG}"), r.holds(OLD), r.clean()


def injected(program, work, shim):
    def run(name, fault=None, **how):
        return Run(program, work, name, fault=fault, shim=shim, **how)

    order = ["open", "chmod", f"write {len(NEW)}", "sync file", "close", "rename", "sync directory"]
    r = run("the order")
    r.says("complete"), r.holds(NEW), r.clean()
    if r.trace != order:
        r.note(f"the calls were {r.trace}")
    r = run("the order, no file yet", old=None)
    r.says("complete"), r.holds(NEW)
    if r.trace != [c for c in order if c != "chmod"]:
        r.note(f"the calls were {r.trace}")

    r = run("short writes", "write:short:700")
    r.says("complete"), r.holds(NEW), r.clean()
    if r.trace.count("write 700") != len(NEW) // 700:
        r.note(f"the calls were {r.trace}")
    r = run("a write that is interrupted", f"write:before:{errno.EINTR}")
    r.says("complete"), r.holds(NEW), r.clean()
    r = run("a sync that is interrupted", f"sync:before:{errno.EINTR}")
    r.says("complete"), r.holds(NEW), r.clean()

    for old in (OLD, None):
        had = "over a file" if old else "over nothing"
        before = [(f"write:full:{room}", f"DiskFull state.bin {room}") for room in (0, 1, 4096, len(NEW) - 1)]
        before += [(f"open:before:{errno.ENOSPC}", "DiskFull state.bin 0"),
                   (f"open:before:{errno.EACCES}", "PermissionDenied state.bin"),
                   (f"write:before:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   (f"write:after:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   (f"sync:before:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   (f"sync:after:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   (f"sync:before:{errno.ENOSPC}", f"DiskFull state.bin {len(NEW)}"),
                   (f"close:after:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   (f"rename:before:{errno.EIO}", f"Other state.bin {errno.EIO}"),
                   # Another device: refused, never copied.
                   (f"rename:before:{errno.EXDEV}", f"Other state.bin {errno.EXDEV}"),
                   (f"rename:before:{errno.ENOSPC}", "DiskFull state.bin 0")]
        if old:
            before.append((f"chmod:before:{errno.EIO}", f"Other state.bin {errno.EIO}"))
        for fault, wanted in before:
            r = run(f"{fault} {had}", fault, old=old)
            r.says(f"not replaced: {wanted}"), r.holds(old), r.clean()
            if "rename" in r.trace:
                r.note(f"the calls were {r.trace}")
        for fault in (f"rename:after:{errno.EIO}", f"syncdir:before:{errno.EIO}", f"syncdir:after:{errno.EIO}"):
            r = run(f"{fault} {had}", fault, old=old)
            r.says(f"uncertain: Other state.bin {errno.EIO}"), r.holds(NEW), r.clean()
        for number in (errno.EINVAL, errno.ENOTSUP):
            r = run(f"syncdir:before:{number} {had}", f"syncdir:before:{number}", old=old)
            r.says("contents only"), r.holds(NEW), r.clean()

        # The process ends at each step.
        for fault, wanted in (("open:before", old), ("open:after", old), ("write:before", old),
                              ("write:after", old), ("sync:before", old), ("sync:after", old),
                              ("close:after", old), ("rename:before", old), ("rename:after", NEW),
                              ("syncdir:before", NEW), ("syncdir:after", NEW)):
            r = run(f"{fault}:kill {had}", f"{fault}:kill", old=old)
            if not r.killed:
                r.note("the process was not killed")
            r.holds(wanted)
            left = 0 if fault == "open:before" or wanted == NEW else 1
            if len(r.leftovers()) != left:
                r.note(f"left {r.leftovers()}")
            # What is left behind does not stop the next replacement.
            again = subprocess.run([program, "state.bin", work / "new.bin"], cwd=r.dir,
                                   capture_output=True, text=True)
            if again.stdout.strip() != "complete":
                r.note(f"afterwards: {again.stdout}{again.stderr[:200]}")
            r.holds(NEW)


def many_writers(program, work):
    """Processes that replace one file at the same time: a reader finds the
    contents of one of them, whole."""
    global cases
    cases += 1
    folder = work / "many"
    folder.mkdir(exist_ok=True)
    wholes = [bytes([65 + i]) * (100_000 + i) for i in range(4)]
    for i, data in enumerate(wholes):
        (work / f"many{i}.bin").write_bytes(data)
    (folder / "state.bin").write_bytes(wholes[0])
    for _ in range(5):
        writers = [subprocess.Popen([program, "state.bin", work / f"many{i}.bin"], cwd=folder,
                                    stdout=subprocess.PIPE) for i in range(4)]
        while any(w.poll() is None for w in writers):
            if (folder / "state.bin").read_bytes() not in wholes:
                note("many writers: a reader found a file that is not whole")
                break
        for w in writers:
            if w.communicate()[0].strip() != b"complete":
                note("many writers: a replacement failed")
    if os.listdir(folder) != ["state.bin"]:
        note(f"many writers: left {os.listdir(folder)}")


def main():
    work = Path(tempfile.mkdtemp(prefix="iron-replace-file-"))
    try:
        linux = sys.platform == "linux"
        shim = work / "fault.so"
        if linux:
            subprocess.run([CC, "-shared", "-fPIC", "-O1", "-Wall", "-Werror", "-o", shim, SRC / "fault.c", "-ldl"],
                           check=True)
        for mode in ("on", "strict"):
            p = subprocess.run([IRONC, "check", f"--borrow-check={mode}", SRC / "replace.iron"],
                               capture_output=True, text=True)
            if p.returncode != 0 or p.stdout or p.stderr:
                note(f"--borrow-check={mode}: {(p.stdout + p.stderr)[:600]}")
        builds = 0
        for flags in (["--borrow-check=off"], ["--borrow-check=on"], ["--release", "--borrow-check=off"],
                      ["--release", "--borrow-check=on"]):
            program = work / "replace"
            p = subprocess.run([IRONC, "build", *flags, SRC / "replace.iron", "-o", program],
                               capture_output=True, text=True)
            if p.returncode != 0:
                note(f"build {flags}: {(p.stdout + p.stderr)[:600]}")
                continue
            builds += 1
            plain(program, work)
            if linux:
                injected(program, work, shim)
            many_writers(program, work)
        if failed or builds != 4:
            raise SystemExit(f"{len(failed)} failures in {cases} cases of {builds} builds")
        print(f"replace_file OK ({cases} cases, {builds} builds{'' if linux else ', no injected faults'})")
    finally:
        shutil.rmtree(work, ignore_errors=True)


main()
