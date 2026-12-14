#!/usr/bin/env python3
"""How close the tests of a run came to their time limits (#1825).

A CTest TIMEOUT ends a hang. It is at least ten times what the test
usually takes, so that a machine three times slower passes comfortably
(cmake/TestTimeouts.cmake has the floor under every limit). This script
reads the JUnit file of a run and the limits of the build directory and
names every test that took more than a share of its limit.

    scripts/ci/timeout_margin.py BUILD_DIR JUNIT.xml [--max-share 0.1]
        [--list N]

After a run on a quiet machine, with the default --max-share of one tenth:
a test it names needs a larger TIMEOUT where it is registered. After a run
under load (scripts/ci/load_check.sh) pass --max-share 0.5: a test that
used half of its limit when everything was three times slower is too close.

Exit status: 0 no test over the share; 1 at least one; 2 usage.
"""

import argparse
import json
import subprocess
import sys
import xml.etree.ElementTree as ET


def limits(build_dir):
    listed = subprocess.run(["ctest", "--test-dir", build_dir, "--show-only=json-v1"],
                            check=True, capture_output=True, text=True)
    out = {}
    for test in json.loads(listed.stdout)["tests"]:
        for prop in test.get("properties", []):
            if prop["name"] == "TIMEOUT":
                out[test["name"]] = float(prop["value"])
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("build_dir")
    ap.add_argument("junit")
    ap.add_argument("--max-share", type=float, default=0.1)
    ap.add_argument("--list", type=int, default=10, metavar="N",
                    help="also print the N tests closest to their limit")
    args = ap.parse_args()

    limit = limits(args.build_dir)
    rows = []
    for case in ET.parse(args.junit).iter("testcase"):
        name = case.attrib["name"]
        if name not in limit or case.attrib.get("status") in ("notrun", "disabled"):
            continue
        seconds = float(case.attrib.get("time", 0))
        rows.append((seconds / limit[name], name, seconds, limit[name]))
    if not rows:
        print("timeout_margin: no test of the run has a limit in this build directory",
              file=sys.stderr)
        return 2
    rows.sort(reverse=True)
    over = [r for r in rows if r[0] > args.max_share]
    for share, name, seconds, lim in rows[:max(args.list, len(over))]:
        mark = "OVER" if share > args.max_share else "    "
        print(f"{mark} {name}: {seconds:.1f} s of {lim:g} s ({share * 100:.0f}%)")
    if over:
        print(f"timeout_margin: {len(over)} of {len(rows)} tests took more than "
              f"{args.max_share * 100:g}% of their limit")
        return 1
    print(f"timeout_margin OK: {len(rows)} tests, none over {args.max_share * 100:g}% of its limit")
    return 0


if __name__ == "__main__":
    sys.exit(main())
