#!/usr/bin/env python3
"""NetPoller (#3609) with everything that can change what it does: the three
modes of the borrow checker, the backend of the system (epoll or kqueue) and
the poll one of the systems with neither, valgrind, the thread sanitizer,
5,000 connections, and a program at its limit on open files.

The regression programs net_poller_*.iron run on every system; this adds
what a single run of them does not show.

Usage: net_poller.py IRONC TESTS_DIR WORK_DIR
"""
import os
import resource
import shutil
import subprocess
import sys

CONNECTIONS = 5000
EMFILE = 24             # Linux, macOS and the BSDs
LIMIT = 900             # seconds; ends a hang, far from the usual run time
POLL = "-DIRON_NET_POLLER_USE_POLL=1"
TSAN = "-fsanitize=thread -g -O1"

failures = 0


def main():
    ironc, tests, work = (os.path.abspath(a) for a in sys.argv[1:4])
    os.makedirs(work, exist_ok=True)

    def build(source, exe, cflags="", mode="on"):
        env = dict(os.environ)
        if cflags:
            env["IRON_CFLAGS"] = cflags
        out = os.path.join(work, exe)
        r = subprocess.run([ironc, "build", f"--borrow-check={mode}", source, "-o", out],
                           env=env, cwd=work, text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        return out if r.returncode == 0 else None, r.stdout

    def run(command, limit=None):
        def lower():
            hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]
            resource.setrlimit(resource.RLIMIT_NOFILE, (limit, hard))
        r = subprocess.run(command, preexec_fn=lower if limit else None, text=True,
                           timeout=LIMIT, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return r.returncode, r.stdout, r.stderr

    def check(name, got, want):
        global failures
        if got == want:
            print(f"ok   {name}")
        else:
            failures += 1
            print(f"FAIL {name}\n--- got\n{got}\n--- want\n{want}")

    programs = []
    for name in ("events", "tasks", "echo"):
        base = os.path.join(tests, "integration", "v4", "regressions", "net_poller_" + name)
        with open(base + ".expected") as f:
            programs.append((name, base + ".iron", f.read()))

    # The sanitizer has to work here at all (as in borrow_tsan.sh).
    probe = os.path.join(work, "probe.iron")
    with open(probe, "w") as f:
        f.write('func main() {\n    println("up")\n}\n')
    exe, _ = build(probe, "probe", TSAN)
    has_tsan = exe is not None and run([exe])[:2] == (0, "up\n")
    if not has_tsan:
        print("SKIP the thread sanitizer: it does not work here")
    has_valgrind = shutil.which("valgrind") is not None
    if not has_valgrind:
        print("SKIP valgrind: not installed")

    for backend, cflags in (("system", ""), ("poll", POLL)):
        for name, source, expected in programs:
            for mode in ("off", "on", "strict"):
                exe, log = build(source, f"{name}_{backend}_{mode}", cflags, mode)
                if exe is None:
                    check(f"{backend} {name} {mode}", log, "a build")
                    continue
                code, out, err = run([exe])
                check(f"{backend} {name} {mode}", (code, out), (0, expected))
            if exe is not None and has_valgrind:
                code, out, err = run(["valgrind", "-q", "--error-exitcode=9", "--leak-check=full",
                                      "--errors-for-leak-kinds=definite", exe])
                check(f"{backend} {name} valgrind", (code, out, err), (0, expected, err if code == 0 else ""))
            if has_tsan:
                exe, log = build(source, f"{name}_{backend}_tsan", (TSAN + " " + cflags).strip())
                code, out, err = run([exe]) if exe else (1, log, "")
                check(f"{backend} {name} thread sanitizer", (code, out, err), (0, expected, ""))

        exe, log = build(os.path.join(tests, "integration", "net_poller", "many.iron"),
                         f"many_{backend}", cflags)
        if exe is None:
            check(f"{backend} many", log, "a build")
            continue
        code, out, err = run([exe, "100"], limit=64)
        # Whichever of the two calls meets the limit first.
        first = out.split(":", 1)[0]
        text = os.strerror(EMFILE)
        check(f"{backend} the limit on open files", (first in ("dial", "accept"), code, out),
              (True, 0, f"{first}: Other(true, {EMFILE}, {text})\n"
                        f"poller: Other(false, {EMFILE}, {text})\nready: 0\n"))
        hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]
        n = CONNECTIONS
        if hard != resource.RLIM_INFINITY and hard < 2 * n + 64:
            n = (hard - 64) // 2
        code, out, err = run([exe, str(n)], limit=2 * n + 64)
        check(f"{backend} {n} connections", (code, out),
              (0, f"watched: {n}\nread: {n}, every token once: true, at most 1024 at a time: true\n"
                  "watched after the closes: 0\n"))
    print("net_poller FAILED" if failures else "net_poller OK")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
