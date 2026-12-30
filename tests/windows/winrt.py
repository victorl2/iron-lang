"""The Windows runtime bundle for the tests that build and run a Windows program.

A program built for windows-x86_64 links a runtime bundle that must come
from the same sources as the compiler under test. runtime() finds one and
puts it in IRON_RT_DIR:

1. IRON_RT_DIR, when the caller set it.
2. On Linux with IRON_WINSDK naming the pinned Windows SDK
   (scripts/toolchain/install_winsdk.sh): the bundle is built from this
   checkout with scripts/rt/build_windows_bundle.sh and kept in the cache
   directory under a key of everything it was built from, so a change to
   the runtime sources is tested against the changed runtime (#1797).
3. Otherwise the development release's bundle, when this checkout's runtime
   sources are the ones that release was built from.

When none applies the test cannot run and exits 77, which ctest reports as
skipped. With IRON_WINDOWS_TESTS_REQUIRED=1 in the environment, as on the
pre-merge image with Wine and the SDK, that is a failure instead: there the
test must never be skipped.

On Linux Wine is found by the names in WINE_PROGRAMS on PATH, and by
nothing else; scripts/ci/self-hosted/check-image.sh checks the same names
in the pre-merge image.
"""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
WINDOWS = os.name == "nt"
SKIP = 77
RELEASE = "https://github.com/victorl2/iron-lang/releases/download/dev/"
# What the published bundle is compiled from.
# The programs of Wine the tests run, by name from PATH (#1797).
WINE_PROGRAMS = ("wine", "wineserver")
RUNTIME_SOURCES = ["src/runtime", "src/stdlib", "src/util", "src/vendor", "scripts/rt/build_windows_bundle.sh",
                   "scripts/rt/assign_imports.sh"]
# What a bundle built here is made from besides those.
BUILD_INPUTS = ["scripts/rt/winsdk.py", "src/cli/toolchain_pins.h", "tests/windows/adapter_imports.c"]


def required():
    return os.environ.get("IRON_WINDOWS_TESTS_REQUIRED") == "1"


def cannot_run(reason):
    """Report why the test cannot run; return its exit status."""
    if required():
        print(f"FAILED: {reason}; IRON_WINDOWS_TESTS_REQUIRED=1 says this test must run here", file=sys.stderr)
        return 1
    print(f"skipped: {reason}")
    return SKIP


def missing_wine():
    """The first of WINE_PROGRAMS that is not on PATH, or None."""
    return next((name for name in WINE_PROGRAMS if not shutil.which(name)), None)


def tools(mingw):
    """None when Wine (on Linux) and the MinGW-w64 compiler are present,
    else the exit status."""
    missing = None if WINDOWS else missing_wine()
    if missing:
        return cannot_run(f"{missing} is not on PATH (on Ubuntu the package wine provides it; wine64 alone does not)")
    if not shutil.which(mingw):
        return cannot_run(f"{mingw} is not installed")
    return None


def sdk_root():
    """The pinned Windows SDK on this Linux machine, or None."""
    sdk = os.environ.get("IRON_WINSDK")
    if WINDOWS or not sdk:
        return None
    return Path(sdk).resolve()


def _source_key(ironc_version, extra):
    digest = hashlib.sha256(ironc_version.encode())
    for name in RUNTIME_SOURCES + BUILD_INPUTS:
        path = ROOT / name
        files = [path] if path.is_file() else sorted(p for p in path.rglob("*") if p.is_file())
        for file in files:
            digest.update(str(file.relative_to(ROOT)).encode() + b"\0")
            digest.update(hashlib.sha256(file.read_bytes()).digest())
    for text in extra:
        digest.update(text.encode() + b"\0")
    return digest.hexdigest()[:16]


def _build(ironc, sdk, cache):
    """Build the bundle from this checkout. The directory to use as
    IRON_RT_DIR, or an exit status."""
    version_line = subprocess.check_output([str(ironc), "--version"], text=True).splitlines()[0]
    match = re.match(r"ironc (\S+) \((\S+)", version_line)
    if not match:
        print(f"FAILED: cannot read the version from '{version_line}'", file=sys.stderr)
        return 1
    version, commit = match.groups()
    toolchain = subprocess.check_output([str(ironc), "toolchain", "path"], text=True).strip()
    stamp = sdk / "iron-winsdk.txt"
    if not stamp.is_file():
        print(f"FAILED: IRON_WINSDK={sdk} was not installed by scripts/toolchain/install_winsdk.sh",
              file=sys.stderr)
        return 1
    builtins = os.environ.get("IRON_WINDOWS_BUILTINS")
    if not builtins:
        # The one file needed from the pinned Windows toolchain; fetched once.
        builtins = str(cache / "windows-builtins")
        fetched = subprocess.run(["bash", str(ROOT / "scripts/toolchain/install_windows_builtins.sh"), builtins],
                                 capture_output=True, text=True)
        if fetched.returncode != 0:
            return cannot_run("IRON_WINDOWS_BUILTINS is not set and the Windows compiler builtins could not be "
                              f"downloaded: {fetched.stderr.strip().splitlines()[-1:] or fetched.returncode}")
    key = _source_key(version_line, [stamp.read_text(), (Path(builtins) / "toolchain.txt").read_text(), toolchain])
    root = cache / f"built-{key}"
    if (root / "windows-x86_64" / "rt.txt").is_file():
        return root
    staging = Path(tempfile.mkdtemp(prefix="building-", dir=cache))
    try:
        env = dict(os.environ, IRON_TOOLCHAIN=toolchain, IRON_WINSDK=str(sdk), IRON_WINDOWS_BUILTINS=builtins,
                   IRON_COMMIT=commit)
        for name in ("WINEPREFIX", "DISPLAY"):
            env.pop(name, None)
        built = subprocess.run(["bash", str(ROOT / "scripts/rt/build_windows_bundle.sh"), "windows-x86_64",
                                version, str(staging)], env=env, stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        if built.returncode != 0:
            print(f"FAILED: the Windows runtime of this checkout does not build:\n{built.stdout[-6000:]}",
                  file=sys.stderr)
            return 1
        # Earlier bundles of this build directory are of other sources.
        for old in cache.glob("built-*"):
            shutil.rmtree(old, ignore_errors=True)
        root.mkdir()
        (staging / f"iron-rt-{version}-windows-x86_64").rename(root / "windows-x86_64")
    finally:
        shutil.rmtree(staging, ignore_errors=True)
    print(f"built the Windows runtime of this checkout ({version}) against the SDK at {sdk}")
    return root


def _fetch(cache):
    """The development release's bundle, when this checkout's runtime
    sources are the ones it was built from. The directory to use as
    IRON_RT_DIR, or an exit status."""
    import json
    import tarfile
    import urllib.request

    try:
        with urllib.request.urlopen(RELEASE + "manifest.json", timeout=60) as response:
            manifest = json.load(response)
        asset = next(a for a in manifest["assets"]
                     if re.fullmatch(r"iron-rt-.*-windows-x86_64\.tar\.gz", a["name"]))
        commit = manifest["commit"]
    except Exception as error:  # no network, no release, no such asset
        return cannot_run(f"cannot read the development release: {error}")
    # The runtime and the generated C must agree. The bundle is used only
    # when nothing it was compiled from differs in this checkout.
    same = subprocess.run(["git", "-C", str(ROOT), "diff", "--quiet", commit, "--", *RUNTIME_SOURCES],
                          capture_output=True)
    if same.returncode != 0:
        return cannot_run(f"this checkout's runtime sources differ from {commit[:8]}, the commit of the "
                          "published Windows runtime (or that commit is not in this clone); set IRON_WINSDK "
                          "to the pinned Windows SDK (scripts/toolchain/install_winsdk.sh) to build the "
                          "runtime here, or IRON_RT_DIR to one built from this checkout")
    root = cache / asset["sha256"][:16]
    if not (root / "windows-x86_64" / "rt.txt").is_file():
        try:
            with urllib.request.urlopen(RELEASE + asset["name"], timeout=300) as response:
                data = response.read()
        except Exception as error:
            return cannot_run(f"cannot download {asset['name']}: {error}")
        if hashlib.sha256(data).hexdigest() != asset["sha256"]:
            print(f"FAILED: {asset['name']}: the checksum differs from the release manifest", file=sys.stderr)
            return 1
        staging = Path(tempfile.mkdtemp(prefix="rt-", dir=cache))
        archive = staging / "bundle.tar.gz"
        archive.write_bytes(data)
        with tarfile.open(archive) as tar:
            tar.extractall(staging, filter="data")
        archive.unlink()
        (unpacked,) = [d for d in staging.iterdir() if d.is_dir()]
        root.mkdir(exist_ok=True)
        unpacked.rename(root / "windows-x86_64")
        staging.rmdir()
    return root


def runtime(ironc, cache):
    """Put a Windows runtime bundle that matches the checkout in
    IRON_RT_DIR. None when there is one, else the exit status."""
    rt = os.environ.get("IRON_RT_DIR")
    if not rt and not WINDOWS and cache:
        cache.mkdir(parents=True, exist_ok=True)
        cache = cache.resolve()
        sdk = sdk_root()
        found = _build(Path(ironc).resolve(), sdk, cache) if sdk else _fetch(cache)
        if isinstance(found, int):
            return found
        rt = os.environ["IRON_RT_DIR"] = str(found)
    if not rt or not (Path(rt) / "windows-x86_64" / "rt.txt").is_file():
        return cannot_run("IRON_RT_DIR does not name a directory holding a windows-x86_64 runtime bundle")
    return None
