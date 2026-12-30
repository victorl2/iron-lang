"""scripts/rt/fetch_verified.sh: the first address that delivers the expected
bytes wins; an address that does not answer or delivers other bytes is passed
over; when none delivers them nothing is left behind.

The runtime bundle for Linux takes its libc through this script, so a file
with another SHA-256 must never reach the build.

Usage: test_fetch_verified.py REPO_ROOT"""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SCRIPT = Path(sys.argv[1]).resolve() / "scripts" / "rt" / "fetch_verified.sh"
ENV = dict(os.environ, FETCH_CONNECT_TIMEOUT="2")
failures = []


def run(*args):
    return subprocess.run(["bash", str(SCRIPT), *map(str, args)], env=ENV,
                          capture_output=True, text=True, timeout=100)


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}: {detail}")


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    good = root / "good.tar.gz"
    good.write_bytes(b"the release tarball\n")
    bad = root / "bad.tar.gz"
    bad.write_bytes(b"something else\n")
    sha = hashlib.sha256(good.read_bytes()).hexdigest()
    missing = (root / "missing.tar.gz").as_uri()
    # Nothing listens on port 9 of this machine: a connection is refused.
    dead = "http://127.0.0.1:9/musl.tar.gz"

    out = root / "out1" / "x.tar.gz"
    out.parent.mkdir()
    p = run(sha, out, good.as_uri())
    expect("first address", p.returncode == 0 and out.read_bytes() == good.read_bytes(), p.stderr)

    out = root / "out2" / "x.tar.gz"
    out.parent.mkdir()
    p = run(sha, out, dead, missing, good.as_uri())
    expect("dead and missing addresses are passed over",
           p.returncode == 0 and out.read_bytes() == good.read_bytes(), p.stderr)
    expect("each address passed over is named", dead in p.stderr and missing in p.stderr, p.stderr)

    out = root / "out3" / "x.tar.gz"
    out.parent.mkdir()
    p = run(sha, out, bad.as_uri(), good.as_uri())
    expect("other bytes are passed over",
           p.returncode == 0 and out.read_bytes() == good.read_bytes(), p.stderr)
    expect("the wrong SHA-256 is reported", "expected " + sha in p.stderr, p.stderr)

    out = root / "out4" / "x.tar.gz"
    out.parent.mkdir()
    p = run(sha, out, bad.as_uri(), dead)
    expect("no address delivers it", p.returncode == 1, f"exit {p.returncode}")
    expect("nothing is left behind", list(out.parent.iterdir()) == [], str(list(out.parent.iterdir())))

    out = root / "out5" / "x.tar.gz"
    out.parent.mkdir()
    out.write_bytes(b"an earlier, unverified file\n")
    p = run(sha, out, bad.as_uri())
    expect("an earlier file does not survive a failed download",
           p.returncode == 1 and not out.exists(), f"exit {p.returncode}")

    p = run("ABC", root / "y", good.as_uri())
    expect("a malformed SHA-256 is a usage error", p.returncode == 2, f"exit {p.returncode}")
    p = run(sha, root / "y")
    expect("no address is a usage error", p.returncode == 2, f"exit {p.returncode}")

# The Linux bundle's libc is not taken from one server only: both names of
# the musl site are the same machine, and when it does not answer no
# release is built (#1904).
import re
bundle = (Path(sys.argv[1]).resolve() / "scripts" / "rt" / "build_linux_bundle.sh").read_text()
hosts = set(re.findall(r'"https://([^/"]+)/[^"]*musl-\$musl\.tar\.gz"', bundle))
mirrors = {h for h in hosts if not re.search(r"(^|\.)musl(-libc)?\.(libc\.)?org$", h)}
expect("the musl tarball has addresses outside the musl site", len(mirrors) >= 2,
       f"addresses: {sorted(hosts)}")

# A fresh sparse checkout must configure standalone compiler-rt even
# without a system LLVM. Also repair a cached checkout from before #3900.
# Stop at CMake, with stand-ins for every build and network operation.
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    tools = root / "bin"
    tools.mkdir()
    (root / "toolchain.txt").write_text("llvm 23.1.2\n")
    work = root / "work-linux-x86_64"
    (work / "musl/lib").mkdir(parents=True)
    (work / "musl/lib/libc.a").touch()
    for name, body in {
        "clang": "echo resource",
        "cmake": "echo reached-cmake; exit 1",
        "git": """case "$1" in
    clone) for path do :; done; mkdir -p "$path/.git" ;;
    sparse-checkout) shift 2; mkdir -p "$@" ;;
    *) exit 2 ;;
esac""",
    }.items():
        tool = tools / name
        tool.write_text("#!/bin/sh\n" + body + "\n")
        tool.chmod(0o755)
    env = dict(os.environ, IRON_TOOLCHAIN=tmp, PATH=str(tools) + ":" + os.environ["PATH"])
    env.pop("LLVM_SRC", None)
    src = work / "llvm-project"
    modules = src / "llvm/cmake/modules"
    for case in ("fresh", "cached", "supplied"):
        if case == "supplied":
            env["LLVM_SRC"] = str(src)
        result = subprocess.run(["bash", SCRIPT.with_name("build_linux_bundle.sh"),
                                 "linux-x86_64", "test", tmp], env=env,
                                capture_output=True, text=True)
        expect(case + " reaches CMake", "reached-cmake" in result.stdout, result.stderr)
        expect(case + " checkout has the requested directories",
               all((src / d).is_dir() for d in ("compiler-rt", "cmake", "third-party"))
               and modules.is_dir() == (case != "supplied"), result.stdout)
        if modules.is_dir():
            modules.rmdir()

if failures:
    print("\n".join("FAIL: " + f for f in failures))
    sys.exit(1)
print("fetch_verified OK")
