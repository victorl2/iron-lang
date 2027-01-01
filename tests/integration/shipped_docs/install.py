#!/usr/bin/env python3
"""The documentation of an installed Iron (#3247).

Installs the build the way release.yml makes an archive (cmake --install
--component iron), and on Linux and macOS packs it and runs
scripts/install.sh on the archive, with a `curl` that reads the disk: no
network is used. Then checks from another directory that `iron guide`,
`iron guide ownership`, `iron guide std json` and `iron explain E0377` print
the files of that install, that they are of its version, and everything
scripts/check_shipped_docs.py checks.

Usage: install.py CMAKE BUILD_DIR IRON IRONC
"""

import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
EXE = ".exe" if os.name == "nt" else ""

# `curl ... URL -o FILE`: the archive for its URL, and nothing else exists.
CURL = """#!/bin/sh
url= out=
while [ $# -gt 0 ]; do
    case "$1" in
        -o) shift; out="$1" ;;
        http*) url="$1" ;;
    esac
    shift
done
case "$url" in
    *.sha256) exit 22 ;;
    */iron-{version}-*.tar.gz) cp "{archive}" "$out" ;;
    *) echo "unexpected download: $url" >&2; exit 22 ;;
esac
"""


def fail(message):
    print(f"FAIL {message}")
    sys.exit(1)


def run(args, **options):
    done = subprocess.run([str(a) for a in args], capture_output=True, text=True, encoding="utf-8",
                          errors="replace", **options)
    if done.returncode != 0:
        fail(f"{' '.join(str(a) for a in args)} (exit {done.returncode})\n{done.stdout}{done.stderr}")
    return done.stdout


def check(prefix, elsewhere, env):
    """The commands of the issue, from a directory that is not a project."""
    iron = prefix / "bin" / f"iron{EXE}"
    docs = Path(run([iron, "guide", "--path"], cwd=elsewhere, env=env).strip())
    if not docs.samefile(prefix / "lib" / "docs"):
        fail(f"iron guide --path is {docs}, not {prefix}/lib/docs")
    version = run([iron, "--version"], cwd=elsewhere, env=env).split()[1]
    if (docs / "VERSION").read_text(encoding="utf-8").strip() != version:
        fail(f"the documentation is not of version {version}")
    for words, start in ((["guide"], f"Iron {version}"), (["guide", "ownership"], "# Values, copies and owners"),
                         (["guide", "std", "json"], "# json"), (["explain", "E0377"], "# E0377: ")):
        text = run([iron, *words], cwd=elsewhere, env=env)
        if not text.startswith(start) or "\x1b" in text:
            fail(f"iron {' '.join(words)} printed:\n{text[:300]}")
    run([sys.executable, ROOT / "scripts" / "check_shipped_docs.py", iron], env=env)


def main():
    cmake, build, built_iron, built_ironc = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4])
    env = {k: v for k, v in os.environ.items() if k != "IRON_LIB_DIR"}
    with tempfile.TemporaryDirectory(prefix="iron-docs-install-") as work:
        work = Path(work)
        elsewhere = work / "elsewhere"
        elsewhere.mkdir()
        # Only the two commands and what they print: `cmake --install` of the
        # whole component wants every program built, which the quick subset
        # does not do.
        prefix = work / "prefix"
        rules = (build / "cmake_install.cmake").read_text(encoding="utf-8")
        if "/lib/docs" not in rules:
            fail("no install rule puts the documentation in lib/docs")
        (prefix / "bin").mkdir(parents=True)
        shutil.copy2(built_iron, prefix / "bin")
        shutil.copy2(built_ironc, prefix / "bin")
        if (build / f"ironls{EXE}").exists():
            run([cmake, "--install", build, "--prefix", prefix, "--component", "iron"])
        else:
            shutil.copytree(built_iron.parent / "docs", prefix / "lib" / "docs")
            shutil.copytree(ROOT / "src" / "stdlib", prefix / "lib" / "stdlib")
        check(prefix, elsewhere, env)

        if os.name != "nt":
            version = run([prefix / "bin" / "iron", "--version"]).split()[1]
            archive = work / "iron.tar.gz"
            with tarfile.open(archive, "w:gz", compresslevel=1) as tar:
                tar.add(prefix, arcname=".")
            tools, home = work / "tools", work / "home"
            tools.mkdir()
            curl = tools / "curl"
            curl.write_text(CURL.replace("{version}", version).replace("{archive}", str(archive)))
            curl.chmod(0o755)
            # A page of an older version must not survive the install.
            stale = home / ".iron" / "lib" / "docs" / "topics" / "old.md"
            stale.parent.mkdir(parents=True)
            stale.write_text("old\n")
            user = {**env, "HOME": str(home), "PATH": f"{tools}{os.pathsep}{env['PATH']}"}
            said = run(["sh", ROOT / "scripts" / "install.sh", "--version", version], env=user)
            if stale.exists():
                fail("install.sh left a page of the old documentation")
            if "iron guide" not in said:
                fail(f"install.sh does not name iron guide:\n{said}")
            check(home / ".iron", elsewhere, user)
    print("shipped_docs_install OK")


if __name__ == "__main__":
    main()
