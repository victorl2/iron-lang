"""Build the Win64 DLL and its Iron client and exercise the foreign-thread boundary.

On Windows it runs from an x64 Developer prompt with IRON_RT_DIR set. On
Linux it runs under Wine: the adapter includes <windows.h>, so it needs the
pinned Windows SDK (IRON_WINSDK or --sdk-root, see
scripts/toolchain/install_winsdk.sh), and with --runtime-cache the runtime
bundle is built from this checkout (tests/windows/winrt.py). Exit status 77
means the test could not run; with IRON_WINDOWS_TESTS_REQUIRED=1 that is a
failure.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))
import winrt  # noqa: E402

WINDOWS = os.name == "nt"
# How long a program that must finish may take beyond what it is asked to
# run for. It ends a hang; the first Wine run of a machine sets up its
# prefix and a busy machine is slower still, and neither is a failure
# (#1825).
HANG_SECONDS = 600


def checked_failure(command, expected, cwd):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=HANG_SECONDS)
    if result.returncode == 0 or expected not in result.stderr:
        raise RuntimeError(f"{command}: {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result.returncode


def exercise(args, work):
    ironc = str(args.ironc.resolve())
    tc = Path(subprocess.check_output([ironc, "toolchain", "path"], text=True).strip()) / "bin"
    clang = str(tc / ("clang.exe" if WINDOWS else "clang"))
    ar = str(tc / ("llvm-ar.exe" if WINDOWS else "llvm-ar"))
    cc = args.mingw
    machine = subprocess.check_output([cc, "-dumpmachine"], text=True).strip()
    if not machine.startswith("x86_64-w64-mingw32"):
        raise RuntimeError(f"expected x64 MinGW-w64, got {machine}")
    flags = ["--target=x86_64-pc-windows-msvc", "-std=gnu17", "-O2", "-D_DLL", "-D_MT",
             "-D_CRT_SECURE_NO_WARNINGS", "-I", str(ROOT / "src")]

    if args.sdk_root:
        sdk = args.sdk_root.resolve()
        resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
        for inc in [Path(resource) / "include", sdk / "crt/include",
                    *(sdk / "sdk/include" / h for h in ("ucrt", "shared", "um"))]:
            flags += ["-isystem", str(inc)]
    elif not os.environ.get("INCLUDE"):
        # pulse.h includes <windows.h>. The Win32 functions the adapter calls
        # come from the runtime bundle's kernel32 import library.
        raise RuntimeError("use an x64 Developer prompt or supply --sdk-root (xwin splat)")

    def run(command, **kwargs):
        subprocess.run(command, cwd=work, check=True, **kwargs)

    run([cc, "-std=c17", "-O2", "-shared", "-static-libgcc", str(HERE / "pulse.c"),
         "-o", "pulse.dll"])
    checked_failure([ironc, "check", str(HERE / "unsafe_capture.iron")], "E0840", work)
    # The headers of the extern funcs (#2448): layout.c and adapter.c
    # include them, so a function or a record that differs from the Iron
    # declarations does not compile.
    iron = Path(ironc).with_name("iron.exe" if WINDOWS else "iron")
    client = work / "client"
    shutil.copytree(HERE / "client", client)
    run([ironc, "check", f"--extern-header={work / 'layout_extern.h'}", str(HERE / "layout.iron")])
    subprocess.run([str(iron), "check", f"--extern-header={work / 'client_extern.h'}"],
                   cwd=client, check=True)
    flags += ["-I", str(work)]
    for source, archive in [("layout", "liblayout.a"), ("adapter", "adapter.lib")]:
        run([clang, *flags, "-c", str(HERE / f"{source}.c"), "-o", f"{source}.obj"])
        run([ar, "rcs", archive, f"{source}.obj"])
    run([ironc, "build", "--borrow-check", "--target=windows-x86_64", f"-L{work}", "-llayout",
         str(HERE / "layout.iron"), "-o", "layout.exe"])

    runner = [] if WINDOWS else ["wine"]
    package = work / "link pkg"
    shutil.copytree(ROOT / "tests/integration/package_adapter", package)
    run([clang, *flags, "-c", str(package / "answer.c"), "-o", "answer.obj"])
    run([ar, "rcs", "answer.lib", "answer.obj"])
    for options in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        subprocess.run([str(iron), "check", *options], cwd=client, check=True)
    subprocess.run([str(iron), "build", "--borrow-check=strict", "--target=windows-x86_64",
                    f"-L{work}", "-ladapter",
                    "-o", str(work / "consumer.exe")], cwd=client, check=True)
    subprocess.run([str(iron), "build", "--target=windows-x86_64", f"-L{work}", "-lanswer",
                    "-o", str(work / "pkg.exe")], cwd=package, check=True)
    run([*runner, str(work / "pkg.exe")], timeout=HANG_SECONDS)
    run([*runner, str(work / "layout.exe")], timeout=HANG_SECONDS)
    exe = [*runner, str(work / "consumer.exe")]
    for adoption in ("adopt", "unadopted"):
        run([*exe, "run", adoption, str(args.seconds), str(args.rate)], timeout=args.seconds + HANG_SECONDS)
    for mode, message in [("panic", "foreign callback panic"), ("bounds", "index out of bounds")]:
        # Windows CRTs may report abort differently. Compare the same check on
        # the main thread and both DLL threads; an access violation is a failure.
        code = checked_failure([*exe, mode, "main", "2", "100"], message, work)
        if code & 0xffffffff not in (3, 0x40000015, 0xc0000409):
            raise RuntimeError(f"unexpected Windows abort status {code}")
        for adoption in ("adopt", "unadopted"):
            actual = checked_failure([*exe, mode, adoption, "2", "100"], message, work)
            if actual != code:
                raise RuntimeError(f"{mode} {adoption} exited {actual}, expected {code}")
        print(f"{mode}: main, adopted and unadopted threads exited {code}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ironc", type=Path)
    parser.add_argument("--sdk-root", type=Path, default=winrt.sdk_root(),
                        help="the Windows SDK as scripts/toolchain/install_winsdk.sh lays it out "
                             "(default: IRON_WINSDK)")
    parser.add_argument("--runtime-cache", type=Path, metavar="CACHE",
                        help="without IRON_RT_DIR on Linux, where tests/windows/winrt.py keeps the runtime")
    parser.add_argument("--mingw", default="gcc" if WINDOWS else "x86_64-w64-mingw32-gcc")
    parser.add_argument("--seconds", default=2, type=int, choices=range(1, 3601), metavar="1..3600")
    parser.add_argument("--rate", default=100, type=int, choices=range(2, 1001), metavar="2..1000")
    args = parser.parse_args()
    status = winrt.tools(args.mingw)
    if status is None and not WINDOWS and not args.sdk_root:
        status = winrt.cannot_run("IRON_WINSDK does not name the Windows SDK the adapter is compiled against")
    if status is None and (args.runtime_cache or not WINDOWS):
        status = winrt.runtime(args.ironc, args.runtime_cache)
    if status is not None:
        sys.exit(status)
    with tempfile.TemporaryDirectory(prefix="iron callbacks ") as temp:
        work = Path(temp).resolve()
        if not WINDOWS:
            # A prefix of its own unless the caller names one: stopping
            # Wine's server at the end then stops nothing but this test.
            os.environ.setdefault("WINEDEBUG", "-all")
            os.environ.setdefault("WINEPREFIX", str(work / "wine prefix"))
            quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run(["wineserver", "-p"], **quiet)
            subprocess.run(["wine", "wineboot", "--init"], timeout=HANG_SECONDS, **quiet)
        try:
            exercise(args, work)
        finally:
            if not WINDOWS:
                subprocess.run(["wineserver", "-k"], capture_output=True)
                subprocess.run(["wineserver", "-w"], capture_output=True, timeout=HANG_SECONDS)
    print("callbacks: all cases passed")
