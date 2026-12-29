#!/usr/bin/env python3
"""Checks the receipts of bench/blood/results. It measures nothing.

A receipt has the shape of receipt.schema.json, lies where its content says,
holds Iron, Blood and the reference in every workload, names no machine, user
or path, and every median, interval, ratio, verdict and gate in it is what its
own samples give.

usage: validate_receipts.py [DIR]      (default: results/ beside this file)
"""
import json
import os
import re
import sys

import gates
import stats

HERE = os.path.dirname(os.path.abspath(__file__))
TYPES = {"object": dict, "array": list, "string": str, "integer": int, "number": (int, float), "boolean": bool, "null": type(None)}
IRON = ("iron-safe", "iron-unchecked", "runtime-c")
PRIVATE = re.compile(r"/(Users|home|root|private|tmp|var|workspace)/|\.local\b|\.lan\b|\w@\w")


def is_a(value, name):
    return isinstance(value, TYPES[name]) and (name == "boolean" or not isinstance(value, bool))


def shape(value, schema, at="receipt"):
    """The parts of JSON Schema that receipt.schema.json uses."""
    if "const" in schema and value != schema["const"]:
        yield f"{at} is {value!r}, not {schema['const']!r}"
    if "enum" in schema and value not in schema["enum"]:
        yield f"{at} is {value!r}, not one of {schema['enum']}"
    if "type" in schema:
        names = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not any(is_a(value, n) for n in names):
            yield f"{at} is not of type {' or '.join(names)}"
            return
    if "pattern" in schema and not re.search(schema["pattern"], value):
        yield f"{at} is {value!r}, which does not match {schema['pattern']}"
    if isinstance(value, dict):
        known, others = schema.get("properties", {}), schema.get("additionalProperties", {})
        for key in schema.get("required", []):
            if key not in value:
                yield f"{at} has no {key!r}"
        for key, item in value.items():
            if key in known or others is not False:
                yield from shape(item, known.get(key, others), f"{at}.{key}")
            else:
                yield f"{at} has {key!r}, which the schema does not know"
    if isinstance(value, list):
        for i, item in enumerate(value):
            yield from shape(item, schema.get("items", {}), f"{at}[{i}]")


def content(receipt):
    session, programs = receipt["session"], receipt["programs"]
    roles = {p: d["role"] for p, d in programs.items()}
    if not receipt["workloads"]:
        yield "it has no workload"
    for work in receipt["workloads"]:
        at, results = work["id"], work["results"]
        if unknown := set(results) - set(programs):
            yield f"{at}: {sorted(unknown)} is not under programs"
            continue
        if missing := {"iron", "blood", "reference"} - {roles[p] for p in results}:
            yield f"{at}: no {' and no '.join(sorted(missing))} in the session"
        uneven = [f"{p}.{f}" for p, r in results.items() for f, v in r["samples"].items() if v is not None and len(v) != session["runs"]]
        if uneven:
            yield f"{at}: not one sample a run: {uneven}"
            continue
        if receipt["machine"]["system"] == "macOS" and any("performance_core_share" not in r["samples"] for r in results.values()):
            yield f"{at}: no share of the performance cores"
            continue
        for p, r in results.items():
            written_in, files = r["hot_path"]["written_in"], r["hot_path"]["files"]
            if roles[p] == "iron":
                if written_in not in IRON or not files:
                    yield f"{at}: Iron's hot path has to be one of {', '.join(IRON)} and name its files"
                if any(f.endswith((".c", ".h")) for f in files) and written_in != "runtime-c":
                    yield f"{at}: {files} hold C and the hot path says {written_in}"
                if r["tier"] != "unchecked" and written_in != "iron-safe":
                    yield f"{at}: Iron is under {r['tier']} and its hot path is {written_in}"
            elif written_in != programs[p]["language"]:
                yield f"{at}: {p} is a {programs[p]['language']} program and its hot path says {written_in}"
            given = {k: v for k, v in r.items() if k not in ("command", "hot_path", "tier", "coded_bytes", "samples")}
            if given != stats.summary(r["samples"]):
                yield f"{at}: the medians of {p} are not those of its samples"
        if work["comparisons"] != stats.comparisons({p: roles[p] for p in results}, results):
            yield f"{at}: the comparisons are not those of the samples"
    found = gates.gates(receipt["machine"]["system"], session, receipt["workloads"])
    if receipt["gates"] != found:
        yield "the gates are not those of the session"
    if receipt["measurement_tier"] != gates.tier(found):
        yield f"it says {receipt['measurement_tier']} and its gates say {gates.tier(found)}"


def check(path, root, schema):
    """Every problem of one receipt."""
    with open(path) as f:
        text = f.read()
    if found := PRIVATE.search(text):
        yield f"it holds {found[0]!r}: a path, a host or an address"
    try:
        receipt = json.loads(text, parse_constant=lambda word: (_ for _ in ()).throw(ValueError(f"{word} is not a number")))
    except ValueError as error:
        yield f"it is not JSON: {error}"
        return
    problems = list(shape(receipt, schema))
    yield from problems
    if problems:
        return
    m = receipt["machine"]
    place = f"{receipt['iron_version']}/{receipt['suite']}.{m['system'].lower()}-{m['architecture']}.json"
    if os.path.relpath(path, root).replace(os.sep, "/") != place:
        yield f"it belongs at {place}"
    yield from content(receipt)


def main():
    root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "results"))
    with open(os.path.join(HERE, "receipt.schema.json")) as f:
        schema = json.load(f)
    paths = sorted(os.path.join(d, n) for d, _, names in os.walk(root) for n in names)
    failed = 0
    for path in paths:
        for problem in check(path, root, schema):
            failed += 1
            print(f"{os.path.relpath(path, root)}: {problem}", file=sys.stderr)
    if not paths:
        sys.exit(f"no receipt in {root}")
    print(f"{len(paths)} receipts, {failed} problems")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
