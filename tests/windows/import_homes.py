"""Every function the Windows runtime imports comes from the DLL it belongs to.

The kernel32.dll of a newer Windows also exports functions of other DLLs
(timeBeginPeriod of winmm). A bundle that imports them from there runs on
that Windows and stops at the first call under Wine (#1813).

Checks:
  - scripts/rt/assign_imports.sh, on export tables written here, takes such
    a function from the DLL it belongs to, whatever the order of the list,
    and names what no DLL exports;
  - in the runtime bundle (tests/windows/winrt.py finds it, or --bundle DIR
    names one), the raylib timer functions come from winmm, and each name
    in each .def file is exported by the same DLL of the installed Wine.
    ucrtbase.def lists all that the DLL exports, for programs that declare
    C functions of their own; of it, the names the bundle's own code imports
    are checked.
Skipped (77) when the first check passes and there is no bundle or no Wine
for the second.
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import winrt  # noqa: E402

ASSIGN = ROOT / "scripts/rt/assign_imports.sh"
EXE = ".exe" if winrt.WINDOWS else ""
# Ends a program that hangs, not a slow one.
HANG_SECONDS = 600


def fail(message):
    print(f"FAILED: {message}", file=sys.stderr)
    sys.exit(1)


def check_assignment(work):
    exports = {
        "ucrtbase": ["memcpy", "malloc"],
        "kernel32": ["CloseHandle", "RegOpenKeyExW", "Sleep", "timeBeginPeriod", "timeEndPeriod"],
        "advapi32": ["RegOpenKeyExW", "ReportEventW"],
        "winmm": ["PlaySoundW", "timeBeginPeriod", "timeEndPeriod"],
        "bcrypt": ["BCryptGenRandom"],
    }
    needed = ["timeEndPeriod", "memcpy", "RegOpenKeyExW", "CloseHandle", "timeBeginPeriod", "NoSuchFunction"]
    want = {"ucrtbase": ["memcpy"], "kernel32": ["CloseHandle"], "advapi32": ["RegOpenKeyExW"],
            "winmm": ["timeBeginPeriod", "timeEndPeriod"], "bcrypt": [], "unresolved": ["NoSuchFunction"]}
    for order in (list(exports), list(reversed(exports)), sorted(exports)):
        for name, symbols in exports.items():
            (work / f"{name}.exports").write_text("".join(f"{s}\n" for s in symbols))
        (work / "needed.txt").write_text("".join(f"{s}\n" for s in needed))
        ran = subprocess.run(["bash", str(ASSIGN), str(work), *order], capture_output=True, text=True)
        if ran.returncode != 0:
            fail(f"assign_imports.sh exited {ran.returncode}: {ran.stderr}")
        got = {name: (work / f"{name}.syms").read_text().split() for name in exports}
        got["unresolved"] = (work / "unresolved.txt").read_text().split()
        if got != want:
            fail(f"with the DLLs in the order {order}, the symbols are taken from\n  {got}\nand not from\n  {want}")
        if "timeBeginPeriod from winmm.dll" not in ran.stdout or "memcpy" in ran.stdout:
            fail(f"the choices reported are\n{ran.stdout}")
    print("a function that kernel32 exports too is taken from its own DLL")


def definitions(lib):
    """The names in each .def file of the bundle, by DLL."""
    found = {}
    for path in sorted(lib.glob("*.def")):
        lines = path.read_text().splitlines()
        found[path.stem] = [line.strip() for line in lines if line.startswith("    ")]
    return found


def own_imports(lib, dlls, nm):
    """What the bundle's own objects and libraries leave undefined."""
    code = [str(p) for p in sorted(lib.iterdir()) if p.suffix in (".lib", ".obj") and p.stem not in dlls]
    out = subprocess.run([nm, "--undefined-only", "-j", *code], capture_output=True, text=True).stdout
    return {line.strip().removeprefix("__imp_") for line in out.splitlines()}


def exported_names(path):
    """The names a 64-bit DLL exports, read from its export directory."""
    data = path.read_bytes()
    u16 = lambda at: struct.unpack_from("<H", data, at)[0]
    u32 = lambda at: struct.unpack_from("<I", data, at)[0]
    pe = u32(0x3C)
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0" or u16(pe + 24) != 0x20B:
        fail(f"{path} is not a 64-bit PE file")
    sections = [struct.unpack_from("<IIII", data, pe + 24 + u16(pe + 20) + 40 * i + 8) for i in range(u16(pe + 6))]

    def offset(rva):
        for size, start, raw_size, raw in sections:
            if start <= rva < start + max(size, raw_size):
                return rva - start + raw
        fail(f"{path}: address {rva:#x} is in no section")

    directory = offset(u32(pe + 24 + 112))
    count, names = u32(directory + 24), offset(u32(directory + 32))
    found = set()
    for i in range(count):
        at = offset(u32(names + 4 * i))
        found.add(data[at:data.index(b"\0", at)].decode())
    return found


def wine_exports(dlls, work):
    """What the DLLs of the installed Wine export, by DLL."""
    prefix = work / "wineprefix"
    env = dict(os.environ, WINEPREFIX=str(prefix), WINEDEBUG="-all", WINEDLLOVERRIDES="mscoree,mshtml=")
    env.pop("DISPLAY", None)
    try:
        subprocess.run(["wine", "wineboot", "--init"], env=env, timeout=HANG_SECONDS, check=True,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        subprocess.run(["wineserver", "-k"], env=env, stderr=subprocess.DEVNULL)
        subprocess.run(["wineserver", "-w"], env=env, stderr=subprocess.DEVNULL)
    found = {}
    for dll in dlls:
        path = prefix / "drive_c/windows/system32" / f"{dll}.dll"
        found[dll] = exported_names(path)
    return found


def check_bundle(lib, work, nm):
    defs = definitions(lib)
    for name in ("timeBeginPeriod", "timeEndPeriod"):
        homes = [dll for dll, names in defs.items() if name in names]
        if homes != ["winmm"]:
            fail(f"{lib}: {name} is imported from {homes or 'no DLL'} and not from winmm")
    print("raylib's timer functions are imported from winmm")
    if winrt.WINDOWS:
        return
    imported = own_imports(lib, defs, nm)
    exports = wine_exports(defs, work)
    missing, checked = [], 0
    for dll, names in defs.items():
        for name in names:
            if dll == "ucrtbase" and name not in imported:
                continue
            checked += 1
            if name not in exports[dll]:
                others = [other for other in defs if name in exports[other]]
                missing.append(f"  {name}: imported from {dll}, which Wine's {dll}.dll does not export"
                               + (f"; {', '.join(others)} does" if others else ""))
    if missing:
        fail(f"{lib}: {len(missing)} of {checked} imports are not there under Wine:\n" + "\n".join(missing))
    print(f"{checked} imports, each exported by the same DLL of the installed Wine")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ironc", type=Path)
    parser.add_argument("--cache", type=Path, help="where a bundle that is built or fetched is kept")
    parser.add_argument("--bundle", type=Path, help="the unpacked bundle to check (the directory with lib/ and rt.txt)")
    args = parser.parse_args()
    tc = Path(subprocess.check_output([str(args.ironc), "toolchain", "path"], text=True).strip()) / "bin"

    with tempfile.TemporaryDirectory(prefix="iron import homes ") as temp:
        work = Path(temp)
        # On Windows `bash` may be another system's; the bundle build runs
        # the script there.
        if not winrt.WINDOWS:
            check_assignment(work)
        if not args.bundle:
            missing = None if winrt.WINDOWS else winrt.missing_wine()
            if missing:
                sys.exit(winrt.cannot_run(f"{missing} is not on PATH"))
            status = winrt.runtime(args.ironc, args.cache)
            if status is not None:
                sys.exit(status)
            args.bundle = Path(os.environ["IRON_RT_DIR"]) / "windows-x86_64"
        check_bundle(args.bundle / "lib", work, str(tc / f"llvm-nm{EXE}"))
    print("import_homes OK")


if __name__ == "__main__":
    main()
