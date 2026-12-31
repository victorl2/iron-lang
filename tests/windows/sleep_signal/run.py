"""A console control event ends the sleep of the main thread, and a program
has time to drain when its console closes (#2224). Windows only.

The four programs of tests/integration/time_failure are built in debug and
with --release, and each is run in a console of its own (console_host.c, a
pseudoconsole) that is sent Ctrl+C, Ctrl+Break, or is closed:

  sleep_signal       the main thread is in a sleep of an hour: the event
                     ends it, the signal is recorded (2 for Ctrl+C, else
                     15) and the next sleep is a whole one
  sleep_signal_task  the same while a task polls in short steps
  signal_awake       the event arrives while the main thread is awake: it
                     is recorded and the sleep after it is whole
  signal_unread      the same, but the program has not read the signal
                     when it sleeps: that sleep of an hour ends, and the
                     one after it is whole (#2531)

The event is sent when the program has printed "ready" and (but for
signal_*) its main thread is in its sleep, as the system reports the
thread. Each program must end by itself with status 0 and the output of its
.expected file (with the signal of the event). For a closed console that
shows the handler does not return: Windows ends a process as soon as its
handler for the close returns (status 0xC000013A), before the program could
print a line. Nothing is decided by a length of time; HANG_SECONDS only ends
a program whose sleep the event did not end.

Usage: run.py IRONC      (from an x64 Developer prompt, as the other
Windows tests). Exit status 77 where it cannot run.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PROGRAMS = ROOT / "tests/integration/time_failure"
HANG_SECONDS = 300
SIGNAL = {"c": 2, "break": 15, "close": 15}


def main():
    if os.name != "nt":
        print("sleep_signal: skipped, a Windows console is needed")
        return 77
    ironc = str(Path(sys.argv[1]).resolve())
    tc = Path(subprocess.check_output([ironc, "toolchain", "path"], text=True).strip()) / "bin"
    failures = []
    runs = 0
    with tempfile.TemporaryDirectory(prefix="iron-sleep-signal-") as temp:
        work = Path(temp).resolve()
        host = work / "console_host.exe"
        subprocess.run([str(tc / "clang.exe"), "-O1", "-Wall", "-Werror", "-D_CRT_SECURE_NO_WARNINGS",
                        str(HERE / "console_host.c"), "-o", str(host), "-lntdll"], check=True, cwd=work)
        for name in ("sleep_signal", "sleep_signal_task", "signal_awake", "signal_unread"):
            expected = (PROGRAMS / f"{name}.expected").read_text(encoding="utf-8")
            for build in ("debug", "release"):
                exe = work / f"i2224_{name}_{build}.exe"
                flags = ["--release"] if build == "release" else []
                subprocess.run([ironc, "build", *flags, str(PROGRAMS / f"{name}.iron"),
                                "-o", str(exe)], check=True, cwd=work)
                for event, signal in SIGNAL.items():
                    case = f"{name} ({build}, {event})"
                    out, err, result = (work / f"{name}.{build}.{event}.{kind}"
                                        for kind in ("out", "err", "result"))
                    try:
                        state = "awake" if name.startswith("signal_") else "asleep"
                        subprocess.run([str(host), event, state, str(exe), str(out), str(err), str(result)],
                                       cwd=work, timeout=HANG_SECONDS, stdin=subprocess.DEVNULL)
                    except subprocess.TimeoutExpired:
                        subprocess.run(["taskkill", "/F", "/IM", exe.name], capture_output=True)
                        failures.append(f"{case}: the program did not end")
                        continue
                    runs += 1
                    said = result.read_text(encoding="utf-8").strip() if result.exists() else "no result"
                    if said != "exit 0":
                        failures.append(f"{case}: {said}")
                    text = out.read_text(encoding="utf-8").replace("\r\n", "\n")
                    want = expected.replace("signal: 15", f"signal: {signal}") \
                                   .replace("saw: 15", f"saw: {signal}") \
                                   .replace("awake: 15", f"awake: {signal}")
                    if text != want:
                        failures.append(f"{case}: output\n{text}expected\n{want}")
                    wrote = err.read_text(encoding="utf-8", errors="replace")
                    if wrote:
                        failures.append(f"{case}: wrote to standard error\n{wrote}")
    for failure in failures:
        print(f"FAIL: {failure}")
    if failures or runs != 24:
        print(f"sleep_signal: {len(failures)} failures in {runs} of 24 runs")
        return 1
    print("sleep_signal OK (24 runs: Ctrl+C, Ctrl+Break and a closed console end the sleep of the "
          "main thread, and the program drains)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
