"""Keep the bundle's adapter kernel32 list and its probe in step, and run the probe.

scripts/rt/build_windows_bundle.sh ships a fixed list of kernel32 functions
for C adapters (adapter_kernel32) and links tests/windows/adapter_imports.c
against the bundle it builds. That script runs on Windows only. This test
needs no bundle: it checks that the probe imports exactly the listed names
and docs/foreign-libraries.md names exactly them,
links the probe against an import library made from the list alone, and runs
it natively on Windows or under Wine on Linux, which catches a name the
Windows build host exports and Wine does not.

Exits 77 (skipped) when the static checks passed but there is neither
Windows nor Wine to run the probe; with IRON_WINDOWS_TESTS_REQUIRED=1 that
is a failure.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCRIPT = ROOT / "scripts/rt/build_windows_bundle.sh"
PROBE = HERE / "adapter_imports.c"
GUIDE = ROOT / "docs/foreign-libraries.md"
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
sys.path.insert(0, str(HERE))
import winrt  # noqa: E402


def fail(message):
    print(f"FAIL: {message}")
    sys.exit(1)


def adapter_list():
    match = re.search(r"^adapter_kernel32=\((.*?)\)", SCRIPT.read_text(), re.M | re.S)
    if not match:
        fail(f"no adapter_kernel32=(...) array in {SCRIPT}")
    names = match.group(1).split()
    if len(names) != len(set(names)):
        fail(f"adapter_kernel32 repeats a name: {sorted(n for n in names if names.count(n) > 1)}")
    return names


def guide_list():
    """The names the foreign-library guide promises, from its paragraph on
    the runtime's kernel32 import library."""
    text = GUIDE.read_text()
    start = text.find("The Windows runtime's `kernel32` import library carries")
    if start < 0:
        fail(f"{GUIDE} no longer has the paragraph listing the adapter kernel32 functions")
    paragraph = text[start:text.find("\n\n", start)]
    return {n for n in re.findall(r"`(\w+)`", paragraph) if n != "kernel32"}


# Ends a program that hangs. The first Wine run sets up its prefix and a
# busy machine is slower still; neither is a failure (#1825).
HANG_SECONDS = 600


def run_probe(exe, work):
    if WINDOWS:
        return subprocess.run([str(exe)], timeout=HANG_SECONDS).returncode
    prefix = work / "wineprefix"
    env = dict(os.environ, WINEPREFIX=str(prefix), WINEDEBUG="-all", WINEDLLOVERRIDES="mscoree,mshtml=")
    env.pop("DISPLAY", None)
    try:
        subprocess.run(["wine", "wineboot", "--init"], env=env, timeout=HANG_SECONDS, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return subprocess.run(["wine", str(exe)], env=env, timeout=HANG_SECONDS).returncode
    finally:
        subprocess.run(["wineserver", "-k"], env=env, stderr=subprocess.DEVNULL)
        subprocess.run(["wineserver", "-w"], env=env, stderr=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ironc", type=Path)
    args = parser.parse_args()
    tc = Path(subprocess.check_output([str(args.ironc), "toolchain", "path"], text=True).strip()) / "bin"
    tool = lambda name: str(tc / f"{name}{EXE}")

    names = adapter_list()
    if guide_list() != set(names):
        fail("docs/foreign-libraries.md and adapter_kernel32 differ:\n"
             f"  listed, not in the guide: {sorted(set(names) - guide_list())}\n"
             f"  in the guide, not listed: {sorted(guide_list() - set(names))}")
    with tempfile.TemporaryDirectory(prefix="iron adapter imports ") as temp:
        work = Path(temp)
        obj = work / "probe.obj"
        resource = subprocess.check_output([tool("clang"), "-print-resource-dir"], text=True).strip()
        subprocess.run([tool("clang"), "--target=x86_64-pc-windows-msvc", "-O2", "-std=gnu17",
                        "-ffreestanding", "-nostdinc", "-isystem", str(Path(resource) / "include"),
                        "-Werror", "-DADAPTER_IMPORTS_ENTRY", "-c", str(PROBE), "-o", str(obj)], check=True)
        undefined = subprocess.check_output([tool("llvm-nm"), "--undefined-only", "-j", str(obj)], text=True)
        imported = {s.strip()[len("__imp_"):] for s in undefined.split() if s.strip().startswith("__imp_")}
        others = {s.strip() for s in undefined.split() if s.strip() and not s.strip().startswith("__imp_")}
        if others:
            fail(f"the probe needs symbols outside kernel32: {sorted(others)}")
        # The probe's own entry point ends the process with ExitProcess.
        if "ExitProcess" not in names:
            imported.discard("ExitProcess")
        if imported != set(names):
            fail("adapter_imports.c and adapter_kernel32 differ:\n"
                 f"  listed, not called: {sorted(set(names) - imported)}\n"
                 f"  called, not listed: {sorted(imported - set(names))}")

        deffile = work / "kernel32.def"
        deffile.write_text("LIBRARY kernel32.dll\nEXPORTS\n" + "".join(f"    {n}\n" for n in sorted({*names, "ExitProcess"})))
        lib = work / "kernel32.lib"
        subprocess.run([tool("llvm-dlltool"), "-m", "i386:x86-64", "-d", str(deffile), "-l", str(lib)],
                       check=True)
        exe = work / "probe.exe"
        subprocess.run([tool("lld-link"), "-nologo", "-nodefaultlib", "-subsystem:console",
                        "-entry:adapter_imports_entry", f"-out:{exe}", str(obj), str(lib)], check=True)
        print(f"{len(names)} adapter kernel32 names; the probe imports exactly these and links")

        missing = None if WINDOWS else winrt.missing_wine()
        if sys.platform == "darwin" or missing:
            if os.environ.get("IRON_WINDOWS_TESTS_REQUIRED") == "1":
                fail(f"IRON_WINDOWS_TESTS_REQUIRED=1 and there is no Wine to run the probe under ({missing} is not on PATH)")
            print("skipped: the probe was not run (no Windows and no Wine on this host); "
                  "the list comparison and the link passed")
            sys.exit(winrt.SKIP)
        else:
            code = run_probe(exe, work)
            if code != 0:
                fail(f"the probe exited {code} (see adapter_imports.c for the check)")
            print("probe ran and every check passed" + ("" if WINDOWS else " under Wine"))
    print("adapter_imports OK")


if __name__ == "__main__":
    main()
