#!/usr/bin/env python3
"""Writes log50m.txt, events.ndjson and array15m.json into a directory.

The same bytes as cli-suite-corpus-v3 of the Blood project
(apps/bdev/bench/cli/corpus.blood); SHA256SUMS holds the sums it publishes.
"""
import os
import sys


def lcg(s1, s2):
    while True:
        s1 = (s1 * 251 + 11) % 32749
        s2 = (s2 * 241 + 7) % 32719
        yield s1 * 32719 + s2


def log_lines():
    words = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta",
             "theta", "iota", "kappa", "lambda", "mu"]
    r_of = lcg(7, 11)
    for i in range(500000):
        r = next(r_of)
        level = {0: "ERROR", 1: "WARN", 2: "DEBUG"}.get(r % 20, "INFO")
        needle = " NEEDLE_A" if i % 997 == 0 else ""
        yield (f"2026-12-10T12:{i // 60 % 60:02d}:{i % 60:02d}Z level={level} "
               f"svc=svc-{r % 32:02d} host=node-{r % 128:03d} req={i:07d} "
               f"ms={r % 900 + 1:03d} trace={r:08x} msg={words[r % 12]}{needle}\n")


def events():
    levels = ["info", "warn", "error", "debug"]
    r_of = lcg(23, 17)
    for i in range(1, 100001):
        r = next(r_of)
        status = 500 if r % 10 == 0 else 404 if r % 5 == 0 else 200
        ok = "true" if status == 200 else "false"
        yield (f'{{"id":{i},"level":"{levels[r % 4]}","status":{status},'
               f'"ms":{r % 900 + 1},"user":"u{r % 99999:05d}",'
               f'"path":"/api/v1/items/{r % 5000}","shard":{r % 64},'
               f'"ok":{ok},"message":"request {i} completed"}}')


def main():
    out = sys.argv[1]
    with open(os.path.join(out, "log50m.txt"), "w", newline="") as f:
        f.writelines(log_lines())
    rows = list(events())
    with open(os.path.join(out, "events.ndjson"), "w", newline="") as f:
        f.write("\n".join(rows) + "\n")
    with open(os.path.join(out, "array15m.json"), "w", newline="") as f:
        f.write("[" + ",".join(rows) + "]\n")


main()
