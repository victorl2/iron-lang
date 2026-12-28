#!/usr/bin/env python3
"""Prints the cases of measure.py. usage: cases.py BIN DATA ARCHIVES"""
import json
import os
import sys

BIN, DATA, ARCH = (os.path.abspath(p) for p in sys.argv[1:4])
SILESIA = [f"{DATA}/silesia/{n}" for n in sorted(os.listdir(f"{DATA}/silesia"))]
LOG, ARRAY = f"{DATA}/log50m.txt", f"{DATA}/array15m.json"
SLOW = "svc-(0[0-9]|1[0-5]).*ms=[89][0-9]{2}"
# JsonReader.parse with lent text, JsonReader.stream, both together, and the
# scanner that is written in Iron (JsonDoc.vector).
MODES = ("lent", "stream", "stream-lent", "doc")
FAILED = ".[] | select(.status >= 500) | .id"


def case(name, *commands, check=True):
    # A program that was not built (a reference tool, say) is left out.
    found = [{"label": label, "argv": [f"{BIN}/{argv[0]}", *map(str, argv[1:])]}
             for label, argv in commands if os.path.exists(f"{BIN}/{argv[0]}")]
    return {"name": name, "check": check, "commands": found}


cases = [
    case("log regex",
         ("Blood bgrep", ["bgrep", "--no-config", "-j1", SLOW, LOG]),
         ("Iron", ["iron_log_search", "slow", LOG]),
         ("Blood same program", ["blood_controls", "slow", LOG]),
         ("ripgrep", ["rg", "--no-config", "-j1", SLOW, LOG])),
    case("log count",
         ("Blood bgrep", ["bgrep", "--no-config", "-j1", "-c", "ERROR", LOG]),
         ("Iron", ["iron_log_search", "count", "ERROR", LOG]),
         ("Blood same program", ["blood_controls", "count", "ERROR", LOG]),
         ("ripgrep", ["rg", "--no-config", "-j1", "-c", "ERROR", LOG])),
    case("json filter",
         ("Blood bjq", ["bjq", "-r", FAILED, ARRAY]),
         ("Iron", ["iron_json_filter", ARRAY]),
         *((f"Iron {m}", ["iron_json_filter_modes", m, ARRAY]) for m in MODES),
         ("Blood same program", ["blood_controls", "filter", ARRAY]),
         ("jq", ["jq", "-r", FAILED, ARRAY])),
]
for name, iters in (("gsoc-2018", 20), ("twitter", 80), ("citm_catalog", 30), ("canada", 20)):
    path = f"{DATA}/{name}.json"
    cases.append(case(f"json stream {name}",
                      ("Blood pull thin", ["blood-json-thin", "pull", path, iters]),
                      ("Blood pull release", ["blood-json-rel", "pull", path, iters]),
                      ("Iron", ["iron_json_stream", path, iters]),
                      *((f"Iron {m}", ["iron_json_stream_modes", m, path, iters]) for m in MODES)))
cases += [
    case("floats canada",
         ("Blood thin", ["float_blood_thin", "--iters", "20", f"{DATA}/canada.txt"]),
         ("Blood release", ["float_blood_rel", "--iters", "20", f"{DATA}/canada.txt"]),
         ("Iron", ["iron_floats", f"{DATA}/canada.txt", 20]),
         ("fast_float", ["float_fast_float", "--iters", "20", f"{DATA}/canada.txt"])),
    case("inflate silesia x3",
         ("Blood zlib", ["zlib-blood", "zd", 3, 6, ARCH, *SILESIA]),
         ("Blood gzip", ["blood_controls", "gunzip", 3, ARCH, *SILESIA]),
         ("Iron gzip", ["iron_gzip_files", "d", 3, 6, ARCH, *SILESIA]),
         ("libdeflate zlib", ["zlib-libdeflate", "zd", 3, 6, ARCH, *SILESIA])),
    case("deflate silesia level 6",
         ("Blood zlib", ["zlib-blood", "zc", 1, 6, "-", *SILESIA]),
         ("Iron gzip", ["iron_gzip_files", "c", 1, 6, "-", *SILESIA]),
         ("libdeflate zlib", ["zlib-libdeflate", "zc", 1, 6, "-", *SILESIA])),
]
print(json.dumps(cases, indent=1))
