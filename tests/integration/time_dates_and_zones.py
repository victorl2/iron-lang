#!/usr/bin/env python3
"""Calendar dates, times of day, instants and time zones of `import time`
(#1818, manual 9.6.3), on every platform ctest runs on.

  calendar     every day of the years 1 to 9999 against calendar rules
               written out in the test, ISO 8601 text in and out with the
               position of each error, the ends of an Instant's range,
               arithmetic, fixed offsets, unknown zone names, and a
               trading session on both sides of a change of the clocks
  zone_table   every change of the clocks of the embedded zones from 1800
               to 2100 and the local times around each (once, twice,
               never), against what Python's zoneinfo computes from the
               same release of the IANA database (scripts/gen_tzdata.py
               writes zone_table.expected with the table)
  panics.iron  arithmetic with no answer, and a Duration too long for its
               nanoseconds, stop the program with a message that names
               the function (one run per `-- @case` line)

The two accepted programs are checked with the borrow checker on and
strict (no diagnostic allowed), built in debug and with --release, run,
and compared with their .expected files byte for byte; the debug build of
calendar also runs under valgrind when it is installed. On Windows a
program's text output ends its lines with CR LF: there, and only there,
CR LF is read as LF before comparing. The table itself is checked against
the generator's header: the release it names is the one
Zone.tzdata_version() gives.

Usage: time_dates_and_zones.py IRONC_BIN REPO_ROOT
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
LIMIT = 600  # seconds for one compiler or program run

NONE_OUTPUT = (
    b"before\n"
    b"9999-12-31 1969-12-31T23:59:59.999224192Z 9223372036854 -9223372036854"
    b" 1970-01-01T00:00:00.000775807Z -1 -9223286400000000000\n"
    b"after\n"
)

failed = False


def note(text, detail=b""):
    global failed
    failed = True
    print(f"FAIL: {text}")
    if detail:
        if isinstance(detail, bytes):
            detail = detail.decode("utf-8", "replace")
        print("\n".join(detail.splitlines()[:40]))


def no_core_dumps():
    try:
        import resource
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    except (ImportError, ValueError, OSError):
        pass


def run(argv, work, merge=True):
    """Exit status, stdout and stderr of one run; stderr joins stdout when
    merge is set. A run that does not end is a failure with status None."""
    try:
        done = subprocess.run(
            [str(a) for a in argv], cwd=work, stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT if merge else subprocess.PIPE,
            timeout=LIMIT)
    except subprocess.TimeoutExpired as slow:
        return None, slow.stdout or b"", slow.stderr or b""
    return done.returncode, done.stdout, done.stderr or b""


def text_of(output):
    """What the program wrote, with the line ends of the platform."""
    return output.replace(b"\r\n", b"\n") if WINDOWS else output


def first_difference(want, got):
    want_lines, got_lines = want.split(b"\n"), got.split(b"\n")
    for i in range(max(len(want_lines), len(got_lines))):
        w = want_lines[i] if i < len(want_lines) else b"<missing>"
        g = got_lines[i] if i < len(got_lines) else b"<missing>"
        if w != g:
            return f"line {i + 1}: want {w!r} got {g!r}"
    return "no line differs"


def build(ironc, work, source, name, kind):
    exe = work / f"{name}_{kind}{EXE}"
    flags = ["--release"] if kind == "release" else []
    status, log, _ = run([ironc, "build", *flags, source, "-o", exe], work)
    if status != 0 or not exe.is_file():
        note(f"{name}: {kind} build (exit {status})", log)
        return None
    if re.search(rb"(?m)^(warning|error)", log):
        note(f"{name}: {kind} build has a diagnostic", log)
    return exe


def accepted_programs(ironc, src, work):
    for name in ("calendar", "zone_table"):
        source = src / f"{name}.iron"
        expected = (src / f"{name}.expected").read_bytes()
        for mode in ("on", "strict"):
            status, log, _ = run([ironc, "check", f"--borrow-check={mode}", source], work)
            if status != 0 or log:
                note(f"{name}: --borrow-check={mode} reports", log)
        for kind in ("debug", "release"):
            exe = build(ironc, work, source, name, kind)
            if exe is None:
                continue
            status, out, _ = run([exe], work)
            if status != 0:
                note(f"{name}: {kind} exits {status}")
            if text_of(out) != expected:
                note(f"{name}: {kind} output differs, {first_difference(expected, text_of(out))}")
    valgrind = shutil.which("valgrind")
    calendar = work / f"calendar_debug{EXE}"
    if valgrind and calendar.is_file():
        status, log, _ = run([valgrind, "--quiet", "--error-exitcode=97",
                              "--leak-check=full", calendar], work)
        if status != 0:
            note("calendar: valgrind", b"\n".join(log.splitlines()[-30:]))


def table_release(root, src):
    """The release the table says it was generated from is the one a
    program is told, and the one the expected output was computed from."""
    table = (root / "src/stdlib/time_zones.iron").read_text(encoding="utf-8")
    found = re.search(r"(?m)^-- GENERATED by scripts/gen_tzdata\.py from release "
                      r"([0-9a-z]*) of the IANA time$", table)
    if not found or not found.group(1):
        note("time_zones.iron: no release in its header")
        return
    with open(src / "zone_table.expected", "rb") as expected:
        first = expected.readline().rstrip(b"\r\n")
    if first != f"tzdata {found.group(1)}".encode():
        note(f"zone_table.expected is not of release {found.group(1)}")


def panic_cases(source):
    cases = []
    for line in source.read_text(encoding="utf-8").splitlines():
        if line.startswith("--") or "-- @case " not in line:
            continue
        name, _, message = line.split("-- @case ", 1)[1].partition("|")
        cases.append((name.strip(), message.strip()))
    return cases


def panics(ironc, src, work):
    source = work / "panics.iron"
    shutil.copy(src / "panics.iron", source)
    cases = panic_cases(source)
    ran = 0
    for kind in ("debug", "release"):
        exe = build(ironc, work, source, "panics", kind)
        if exe is None:
            continue
        for name, message in cases:
            ran += 1
            status, out, err = run([exe, name], work, merge=False)
            if status == 0:
                note(f"{name} ({kind}): the program did not stop")
                continue
            if status is None:
                note(f"{name} ({kind}): the program did not end")
                continue
            if text_of(out) != b"before\n":
                note(f"{name} ({kind}): stdout is not just 'before'", out)
            if message.encode() not in err:
                note(f"{name} ({kind}): wanted '{message}'", err)
        status, out, _ = run([exe, "none"], work)
        if status != 0:
            note(f"none ({kind}): exits {status}")
        if text_of(out) != NONE_OUTPUT:
            note(f"none ({kind}): output", out)
    if ran < 62:
        note(f"only {ran} panic cases ran (31 expected per build)")
    return ran


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[-1])
        return 2
    ironc = Path(sys.argv[1]).resolve()
    root = Path(sys.argv[2]).resolve()
    src = root / "tests/integration/time_zones"
    no_core_dumps()
    with tempfile.TemporaryDirectory(prefix="iron-time-zones-") as temp:
        work = Path(temp).resolve()
        # The millisecond factory has one spelling (#2466).
        removed = work / "removed.iron"
        removed.write_text("import time\nfunc main() { println(Duration.from_ms(1).ns) }\n",
                           encoding="utf-8")
        status, output, _ = run([ironc, "check", removed], work)
        if status != 1 or b"error[" not in output or b"from_ms" not in output:
            note("Duration.from_ms should be rejected", output)
        accepted_programs(ironc, src, work)
        table_release(root, src)
        ran = panics(ironc, src, work)
    if failed:
        return 1
    print(f"time_dates_and_zones OK ({ran} panic runs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
