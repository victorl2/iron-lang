#!/usr/bin/env python3
"""How long `--why` takes on a package with warm results (#1154, #1175).

`iron check --why` on apps/inventory (about 3,000 lines), with the borrow
results stored by an earlier `iron check`, and the language server's
`iron.borrowWhy` once it has analyzed the unchanged document. A shared
machine or a CI runner can be several times slower than an idle one, so
the limits are not in milliseconds but relative to work timed in the same
rounds, each limit against the fastest of several rounds (and of a second
batch when the first is over):

- a fixed piece of Python work (`calibrate`): `--why` may take 5 times
  it, `iron.borrowWhy` half of it. On an idle x86-64 machine the work takes
  about 23 ms, `--why` about 2.8 times that and `iron.borrowWhy` about 0.2;
  a `--why` twice as slow, from the command line or the server, fails.
  A sanitizer build scales these two limits (IRON_TEST_TIME_SCALE).
- a warm plain `iron check` of the same package: `--why` may take 1.5
  times it; it takes about as long, since it answers from the same stored
  results.

The language server keeps the analysis only while the text is the same:
the test also edits the document and checks that the answer follows the
edit.

The limits are a performance check, and no test of the suite passes or
fails by a time (#1825, docs/dev/ci-gates.md): they apply only with
IRON_PERF_ASSERT=1, which the tests of the CTest label `perf-manual` set
(`scripts/perf_manual.sh`). Without it the script checks what does not
depend on the machine (`--why` names the function, the language server
agrees with the command line, the answer follows an edit) and prints the
times it saw.

Usage: borrow_why_time.py <iron> <ironls> <repo root>
"""
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

CLI_PER_WORK = 5.0      # `--why` against the Python work
LSP_PER_WORK = 0.5      # `iron.borrowWhy` against the Python work
CLI_PER_CHECK = 1.5     # `--why` against a warm plain `iron check`
# A sanitizer build on macOS has its own measured limit for `--why` against
# the Python work (#1591): starting a sanitized process costs more there
# than the general sanitizer scale allows for, and the Python work does
# not slow down with it. On the hosted arm64 runners the ratio measured
# 22.13, 25.06, 25.18 and 25.27 in four runs of the sanitizer job, against
# a scaled limit of 20. A `--why` twice as slow still fails.
MACOS_SANITIZER_CLI_PER_WORK = 30
RUNS = 9
PERF_ASSERT = os.environ.get("IRON_PERF_ASSERT") == "1"


def timed(fn):
    start = time.monotonic()
    out = fn()
    return (time.monotonic() - start) * 1000, out


def calibrate():
    """A fixed piece of single-threaded work, about 23 ms on an idle
    x86-64 machine: what the machine gives one process just now."""
    table = {}
    for i in range(300000):
        table[i & 4095] = table.get(i & 4095, 0) + i
    return sorted(str(x) for x in range(60000))


def measure(what, fn, base_name, base, factor):
    """`fn` against `factor` times `base`, each the fastest of RUNS rounds
    that run both one after the other, so a burst of load slows both; a
    second batch when the first is over, since a burst can cover a whole
    batch."""
    if not PERF_ASSERT:
        ms, _ = timed(fn)
        print(f"{what}: {ms:.1f} ms (one run, no limit: IRON_PERF_ASSERT is not set)")
        return True
    ts, bs = [], []

    def batch():
        for _ in range(RUNS):
            bs.append(timed(base)[0])
            ts.append(timed(fn)[0])

    batch()
    if min(ts) > factor * min(bs):
        batch()
    best, median, ref = min(ts), statistics.median(ts), min(bs)
    limit = factor * ref
    print(f"{what}: fastest {best:.1f} ms, median {median:.1f} ms of {len(ts)}; "
          f"{base_name} {ref:.1f} ms; {best / ref:.2f} times it (limit {factor:g}: "
          f"{limit:.1f} ms)")
    return best <= limit


class Server:
    """A plain JSON-RPC client of ironls over its standard streams."""

    def __init__(self, ironls, root):
        self.p = subprocess.Popen([ironls], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, cwd=root)
        self.next_id = 0

    def send(self, method, params, notify=False):
        msg = {"jsonrpc": "2.0", "method": method, "params": params}
        if not notify:
            self.next_id += 1
            msg["id"] = self.next_id
        body = json.dumps(msg).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()
        return None if notify else self.wait(self.next_id)

    def read(self):
        length = 0
        while True:
            line = self.p.stdout.readline()
            if not line:
                sys.exit("FAIL: ironls closed its output")
            line = line.strip()
            if not line:
                break
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":")[1])
        return json.loads(self.p.stdout.read(length))

    def wait(self, ident):
        while True:
            msg = self.read()
            if msg.get("id") == ident and "method" not in msg:
                if "error" in msg:
                    sys.exit(f"FAIL: ironls answered with an error: {msg['error']}")
                return msg.get("result")
            if "method" in msg and "id" in msg:      # a request of the server
                body = json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": None}).encode()
                self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
                self.p.stdin.flush()

    def close(self):
        try:
            self.send("shutdown", None)
            self.send("exit", None, notify=True)
            self.p.wait(timeout=10)
        except Exception:
            self.p.kill()


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    iron, ironls, repo = (os.path.abspath(a) for a in sys.argv[1:4])
    scale = float(os.environ.get("IRON_TEST_TIME_SCALE", "1"))
    work = tempfile.mkdtemp(prefix="borrow_why_time_")
    ok = True
    try:
        pkg = os.path.join(work, "inventory")
        shutil.copytree(os.path.join(repo, "apps", "inventory"), pkg,
                        ignore=shutil.ignore_patterns("target"))
        env = dict(os.environ, IRON_CACHE_DIR=os.path.join(work, "cache"))
        # The line after the first function's header: any line of a
        # function of the package will do; the answer must name it.
        rel = "src/api.iron"
        with open(os.path.join(pkg, rel)) as f:
            text = f.read()
        lines = text.split("\n")
        line = next(i for i, l in enumerate(lines, 1) if l.startswith("func ")) + 1

        def cli():
            p = subprocess.run([iron, "check", f"--why={rel}:{line}", "--format=json"], cwd=pkg,
                               env=env, capture_output=True, text=True, timeout=120)
            return json.loads(p.stdout)

        subprocess.run([iron, "check"], cwd=pkg, env=env, capture_output=True, timeout=300)
        first = cli()
        if not first.get("function"):
            sys.exit(f"FAIL: --why={rel}:{line} found no function: {first}")
        def check():
            subprocess.run([iron, "check"], cwd=pkg, env=env, capture_output=True, timeout=120)

        cli_per_work = CLI_PER_WORK * scale
        if scale > 1 and sys.platform == "darwin":
            cli_per_work = MACOS_SANITIZER_CLI_PER_WORK
        ok &= measure("iron check --why, warm", cli, "the Python work", calibrate,
                      cli_per_work)
        ok &= measure("iron check --why, warm", cli, "a warm iron check", check, CLI_PER_CHECK)

        server = Server(ironls, pkg)
        try:
            root_uri = "file://" + pkg
            server.send("initialize", {"processId": os.getpid(), "rootUri": root_uri,
                                       "capabilities": {}})
            server.send("initialized", {}, notify=True)
            uri = "file://" + os.path.join(pkg, rel)
            server.send("textDocument/didOpen", {"textDocument": {
                "uri": uri, "languageId": "iron", "version": 1, "text": text}}, notify=True)

            def ask(at):
                return server.send("workspace/executeCommand",
                                   {"command": "iron.borrowWhy", "arguments": [uri, at - 1]})

            cold_ms, cold = timed(lambda: ask(line))
            if not cold or cold.get("function") != first["function"]:
                sys.exit(f"FAIL: iron.borrowWhy at line {line}: {cold}, the CLI says {first}")
            print(f"iron.borrowWhy, first request: {cold_ms:.1f} ms")
            ok &= measure("iron.borrowWhy, unchanged document", lambda: ask(line),
                          "the Python work", calibrate, LSP_PER_WORK * scale)

            # An edit is a new text: the line asked about moves with it.
            server.send("textDocument/didChange", {
                "textDocument": {"uri": uri, "version": 2},
                "contentChanges": [{"text": "\n" + text}]}, notify=True)
            moved = ask(line + 1)
            if not moved or moved.get("function") != first["function"]:
                sys.exit(f"FAIL: after the edit, line {line + 1} is in "
                         f"{moved and moved.get('function')}, not {first['function']}")
        finally:
            server.close()
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if not ok:
        sys.exit("FAIL: --why is slower than its limit")
    print("borrow_why_time OK")


if __name__ == "__main__":
    main()
