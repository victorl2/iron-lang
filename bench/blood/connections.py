#!/usr/bin/env python3
"""connections.py - Blood's benches/http-c10k: 10,000 and 100,000 connections
open at the same moment, HTTP/1.1 and WebSocket.

Every sample is a server and a client. One of the two is the program that is
measured; the other is always the C program, so all of them talk to the same
peer. Instructions and cycles are of user mode, of the whole measured process
with all its threads; the time in the kernel, which is most of it here, is in
its processor time. The time is that of the client, from the first connection
to the last answer.

A sample counts only when all connections were open at the same moment on both
sides, none failed, and the checksum of the exchanges is that of the others. A
program with a sample that does not count is left out of the row, and the
script ends with status 1.

usage: connections.py --bin DIR [--rows LIST|all] [--programs LIST]
                      [--rounds N] [--warmup N] [--json FILE]
"""
import argparse
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time

import threads

# name: protocol, the side measured, mode, connections, rounds, shards, timeout
ROWS = {
    "srv-http-barrier-10k": ("http", "server", "barrier", 10000, 1, 2, 30000),
    "srv-http-active-10kx3": ("http", "server", "active", 10000, 3, 2, 30000),
    "srv-ws-10kx2": ("ws", "server", None, 10000, 2, 2, 30000),
    "cli-http-barrier-10k": ("http", "client", "barrier", 10000, 1, 2, 30000),
    "srv-http-barrier-100k": ("http", "server", "barrier", 100000, 1, 8, 60000),
    "srv-ws-100kx1": ("ws", "server", None, 100000, 1, 8, 60000),
    "cli-http-barrier-100k": ("http", "client", "barrier", 100000, 1, 8, 60000),
    "cli-ws-100kx1": ("ws", "client", None, 100000, 1, 8, 60000),
}
BINARIES = {"iron": "conn-iron", "blood": "conn-blood", "mio": "conn-mio", "c": "conn-c", "tokio": "conn-tokio", "go": "conn-go"}
FIELDS = ("wall_ms", "p99_us", "instructions", "cycles", "user_ms", "sys_ms", "peak_rss_kib")


class Measured:
    """A process that waits before its exec until its counters are open."""

    def __init__(self, argv, out):
        go_read, go_write = os.pipe()
        self.pid = os.fork()
        if self.pid == 0:
            try:
                os.close(go_write)
                os.read(go_read, 1)
                os.dup2(out.fileno(), 1)
                os.execv(argv[0], argv)
            finally:
                os._exit(127)
        os.close(go_read)
        units = [int(open(p).read()) for p in threads._UNITS if os.path.exists(p)] or [0]
        self.counters = {name: [threads._open_counter(event, unit, self.pid) for unit in units]
                         for name, event in (("instructions", threads._INSTRUCTIONS), ("cycles", threads._CYCLES))}
        os.write(go_write, b"x")
        os.close(go_write)

    def wait(self):
        _, status, used = os.wait4(self.pid, 0)
        sample = {name: int(sum(map(threads._read_counter, fds))) for name, fds in self.counters.items()}
        sample.update(user_ms=round(used.ru_utime * 1e3), sys_ms=round(used.ru_stime * 1e3))
        return status, sample


class Plain:
    def __init__(self, argv, out):
        self.process = subprocess.Popen(argv, stdout=out)

    def wait(self):
        return self.process.wait(), {}


def last_line(path):
    lines = [line for line in open(path) if line.startswith("{")]
    return json.loads(lines[-1]) if lines else {}


def run(binaries, row, name):
    protocol, side, mode, target, rounds, shards, timeout = ROWS[row]
    programs = {"server": "c", "client": "c", side: name}
    common = ["--shards", str(shards), "--target", str(target), "--timeout-ms", str(timeout)]
    if mode:
        common += ["--mode", mode]

    def command(role):
        extra = ["--driver", "poll"] if (programs[role], role, protocol) == ("blood", "client", "http") else []
        return [binaries[programs[role]], f"{protocol}-{role}", *common, *extra]

    def start(role, argv, out):
        return (Measured if role == side else Plain)(argv, out)

    with tempfile.TemporaryDirectory() as work:
        ready, server_log, client_log = (os.path.join(work, n) for n in ("ready", "server", "client"))
        with open(server_log, "w") as out:
            server = start("server", [*command("server"), "--port", "0", "--ready-file", ready], out)
        for _ in range(400):
            if os.path.exists(ready):
                break
            time.sleep(0.025)
        port = re.match(r"READY port=(\d+)", open(ready).read()).group(1)
        with open(client_log, "w") as out:
            client = start("client", [*command("client"), "--port", port, "--rounds", str(rounds)], out)
        client_status, client_sample = client.wait()
        time.sleep(0.1)
        subprocess.run([binaries["c"], "stop", "--port", port], stdout=subprocess.DEVNULL, check=False)
        server_status, server_sample = server.wait()
        said = {"server": last_line(server_log), "client": last_line(client_log)}
    if client_status or server_status or said["server"].get("barrier_met") is not True or any(
            s.get("failed") != 0 or s.get("peak_open") != target for s in said.values()):
        raise RuntimeError(f"{row}, {name}: client {client_status}, server {server_status}: {said}")
    sample = {**server_sample, **client_sample, "wall_ms": said["client"]["wall_ms"], "p99_us": said["client"]["p99_us"],
              "peak_rss_kib": said[side]["rss_kib"]}
    return said["client"]["checksum"], sample


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", required=True)
    p.add_argument("--rows", default="all")
    p.add_argument("--programs", default=",".join(BINARIES))
    p.add_argument("--rounds", type=int, default=10)
    p.add_argument("--warmup", type=int, default=1)
    p.add_argument("--json")
    o = p.parse_args()
    binaries = {n: os.path.join(o.bin, b) for n, b in BINARIES.items()}
    names = [n for n in o.programs.split(",") if os.path.exists(binaries[n])]
    rows = list(ROWS) if o.rows == "all" else o.rows.split(",")
    table, bad = {}, False
    for row in rows:
        samples, checksum, failed = {n: [] for n in names}, None, set()
        for turn in range(o.warmup + o.rounds):
            for name in names if turn % 2 == 0 else names[::-1]:
                if name in failed:
                    continue
                try:
                    got, sample = run(binaries, row, name)
                except RuntimeError as e:
                    print(e, file=sys.stderr)
                    failed.add(name)
                    continue
                checksum = checksum if checksum is not None else got
                if got != checksum:
                    raise RuntimeError(f"{row}: the checksum of {name} is {got}, not {checksum}")
                if turn >= o.warmup:
                    samples[name].append(sample)
        table[row] = {n: {f: statistics.median(s[f] for s in samples[n]) for f in FIELDS} for n in names if n not in failed}
        print(f"\n{row} (checksum {checksum}, {o.rounds} rounds)")
        print(f"{'':8}" + "".join(f"{f:>15}" for f in FIELDS))
        for n in names:
            if n in failed:
                print(f"{n:8} failed")
                continue
            print(f"{n:8}" + "".join(f"{table[row][n][f]:>15,.0f}" for f in FIELDS))
        sys.stdout.flush()
        if o.json:
            with open(o.json, "w") as f:
                json.dump(table, f, indent=1)
        bad = bad or bool(failed)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
