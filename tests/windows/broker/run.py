"""Build the stand-in broker DLL, its adapter and the Iron client for Win64, and run them.

On Linux the program runs under Wine; on Windows it runs natively. Nothing
here needs the Windows SDK; the runtime bundle the program links does, and
tests/windows/winrt.py says where that comes from. Exit status 77 means the
test could not run (no Wine, no MinGW-w64 compiler, or no Windows runtime
bundle); with IRON_WINDOWS_TESTS_REQUIRED=1 that is a failure.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))
import winrt  # noqa: E402

WINDOWS = os.name == "nt"
# Ends a program that hangs; no run of a case comes near it (#1825).
HANG_SECONDS = 600
# The callback rate is checked only when asked for (perf_windows_broker_rate,
# scripts/perf_manual.sh): how fast the machine is must not fail a test.
PERF_ASSERT = os.environ.get("IRON_PERF_ASSERT") == "1"
# The compilers of --dll-compiler other than MinGW-w64, by the name each
# has on PATH in an x64 Developer prompt.
DLL_COMPILERS = {"msvc": "cl", "clang-cl": "clang-cl"}


class Failure(Exception):
    pass


def fields(line):
    """'summary sent=3 received=3' -> {'sent': 3, 'received': 3}"""
    return {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}


class Fixture:
    def __init__(self, args, work):
        self.args = args
        self.work = work
        self.runner = [] if WINDOWS else ["wine"]
        self.env = dict(os.environ)
        if not WINDOWS:
            self.env.setdefault("WINEDEBUG", "-all")
            # A prefix of its own unless the caller names one: stopping
            # Wine's server at the end then stops nothing but this test.
            self.env.setdefault("WINEPREFIX", str(work / "wine prefix"))

    def boot(self):
        """Start Wine's server and services before the first program, with
        no pipe of ours: started by a program they would inherit its output
        pipes and hold them open after it exits."""
        if WINDOWS:
            return
        quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["wineserver", "-p"], env=self.env, **quiet)
        subprocess.run(["wine", "wineboot", "--init"], env=self.env, timeout=HANG_SECONDS, **quiet)

    def build(self):
        args, work = self.args, self.work
        ironc = str(args.ironc.resolve())
        tc = Path(subprocess.check_output([ironc, "toolchain", "path"], text=True).strip()) / "bin"
        suffix = ".exe" if WINDOWS else ""
        clang, ar, dlltool = (str(tc / (tool + suffix)) for tool in ("clang", "llvm-ar", "llvm-dlltool"))

        def run(command, **kwargs):
            subprocess.run(command, cwd=work, check=True, **kwargs)

        # 1. The library. A second build leaves one export out, a third
        #    two. By default the Windows cross compiler builds it; on a
        #    Windows host it can be MSVC or clang-cl, against the MSVC
        #    runtime library as a DLL (/MD), which is how a vendor's
        #    library is usually built; or the three DLLs come from
        #    --dll-dir, built elsewhere (an MSVC build run under Wine).
        variants = [("standin.dll", []), ("standin_nocancel.dll", ["SB_OMIT_CANCEL"]),
                    ("standin_notwo.dll", ["SB_OMIT_CANCEL", "SB_OMIT_STATS"])]
        if args.dll_dir:
            for name, _ in variants:
                shutil.copy(args.dll_dir / name, work / name)
        elif args.dll_compiler == "mingw":
            machine = subprocess.check_output([args.mingw, "-dumpmachine"], text=True).strip()
            if not machine.startswith("x86_64-w64-mingw32"):
                raise Failure(f"expected x64 MinGW-w64, got {machine}")
            dll = [args.mingw, "-std=c17", "-O2", "-Wall", "-Wextra", "-Werror", "-shared",
                   "-static-libgcc", str(HERE / "standin.c")]
            for name, omit in variants:
                run([*dll, *(f"-D{macro}" for macro in omit), "-o", name])
        else:
            dll = [DLL_COMPILERS[args.dll_compiler], "/nologo", "/std:c17", "/O2", "/W4", "/WX", "/MD", "/LD",
                   str(HERE / "standin.c")]
            for name, omit in variants:
                run([*dll, *(f"/D{macro}" for macro in omit), f"/Fe:{name}"],
                    stdout=subprocess.DEVNULL)
        # 2. The header of the binding's extern funcs, written from the
        #    Iron package (#2448). The adapter includes it, so a function
        #    or a record that differs from the binding does not compile.
        iron = str(Path(ironc).with_name("iron" + suffix))
        client = work / "client"
        shutil.copytree(HERE / "client", client)
        subprocess.run([iron, "check", f"--extern-header={work / 'broker_extern.h'}"],
                       cwd=client, check=True)
        #    The adapter, with Iron's own clang and no system headers: the
        #    runtime header, the library's header and that one are all it
        #    includes.
        resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
        adapter = [clang, "--target=x86_64-pc-windows-msvc", "-std=gnu17", "-O2", "-Wall", "-Wextra",
                   "-Werror", "-nostdinc", "-isystem", str(Path(resource) / "include"),
                   "-I", str(ROOT / "src"), "-I", str(work), "-c", str(HERE / "adapter.c")]
        run([*adapter, "-o", "adapter.obj"])
        run([ar, "rcs", "adapter.lib", "adapter.obj"])
        #    A binding that drifts from the library is refused by the C
        #    compiler: a field of another width, a parameter of another type.
        binding = (HERE / "client/src/binding.iron").read_text(encoding="utf-8")
        for name, edits, message in [
                ("field", [("    pub val filled: Int32\n", "    pub val filled: Int\n")],
                 "the field filled of the C type SbOrderState does not have the size of the Iron field"),
                ("parameter", [("extern func sbCancelOrder(id: Int) -> Int",
                                "extern func sbCancelOrder(id: Int32) -> Int"),
                               ("return sbCancelOrder(id)", "return sbCancelOrder(Int32(id))")],
                 "conflicting types for 'sbCancelOrder'")]:
            text = binding
            for old, new in edits:
                if text.count(old) != 1:
                    raise Failure(f"binding.iron no longer holds `{old.strip()}` once")
                text = text.replace(old, new)
            drifted = work / f"drifted {name}"
            shutil.copytree(HERE / "client", drifted / "client")
            (drifted / "client/src/binding.iron").write_text(text, encoding="utf-8")
            (drifted / "client/src/main.iron").write_text("func main() {}\n", encoding="utf-8")
            subprocess.run([iron, "check", f"--extern-header={drifted / 'broker_extern.h'}"],
                           cwd=drifted / "client", check=True)
            command = [str(drifted) if a == str(work) else a for a in adapter]
            refused = subprocess.run([*command, "-o", "refused.obj"], cwd=work, capture_output=True,
                                     text=True, encoding="utf-8", errors="replace")
            if refused.returncode == 0 or message not in refused.stderr:
                raise Failure(f"a drifted {name}: the adapter compiled, or failed without "
                              f"`{message}`:\n{refused.stderr}")
        # 3. The runtime bundle's kernel32 import library carries the Win32
        #    functions the adapter calls; ntdll, for the handle count, is not
        #    a bundle DLL and needs an import library of its own.
        run([dlltool, "-m", "i386:x86-64", "-d", str(HERE / "ntapi.def"), "-l", "sbntapi.lib"])
        # 4. The Iron package: checked in every borrow mode, built strict.
        for options in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
            subprocess.run([iron, "check", *options], cwd=client, check=True)
        #    With the runtime bundle the pinned clang and lld-link build
        #    the program, and it needs neither the Windows SDK nor MSVC.
        #    --no-bundle is the other build a Windows host has: from a
        #    Developer prompt the runtime is compiled from source against
        #    the SDK and MSVC's linker links the program against MSVC's
        #    runtime library.
        build_env = dict(os.environ)
        route = ["--target=windows-x86_64"]
        if args.no_bundle:
            # --verbose says which runtime is linked (and much else, which
            # is shown only when the build fails).
            build_env = {k: v for k, v in build_env.items() if k.upper() != "IRON_RT_DIR"}
            route = ["--verbose"]
        built = subprocess.run([iron, "build", "--release", "--borrow-check=strict", *route,
                                f"-L{work}", "-ladapter", "-lsbntapi",
                                "-o", str(work / "broker.exe")], cwd=client, env=build_env,
                               stdout=subprocess.PIPE if args.no_bundle else None,
                               stderr=subprocess.STDOUT if args.no_bundle else None,
                               text=True, encoding="utf-8", errors="replace")
        if built.returncode != 0:
            raise Failure(f"the program does not build (exit {built.returncode})\n{(built.stdout or '')[-4000:]}")
        if args.no_bundle and "linking against the precompiled runtime" in built.stdout:
            raise Failure("--no-bundle: ironc found a runtime bundle and linked the program against it")
        self.exe = [*self.runner, str(work / "broker.exe")]

    def start(self, *program_args):
        return subprocess.Popen([*self.exe, *map(str, program_args)], cwd=self.work, env=self.env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                encoding="utf-8", errors="replace")

    def run(self, *program_args, timeout, expect=0):
        """Run to the end; return the output lines keyed by their first word."""
        proc = self.start(*program_args)
        try:
            out, err = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
            raise Failure(f"{program_args}: no exit within {timeout} s\n{out}\n{err}")
        if proc.returncode != expect:
            raise Failure(f"{program_args}: exit {proc.returncode}, expected {expect}\n{out}\n{err}")
        lines = {}
        for line in out.splitlines():
            lines.setdefault(line.split(" ", 1)[0], []).append(line)
        if expect == 0 and "ok" not in lines:
            raise Failure(f"{program_args}: no final line\n{out}\n{err}")
        return lines, out, err


def check_run(lines, what, min_rate=0):
    summary = fields(lines["summary"][0])
    if summary["sent"] != summary["received"] or summary["sent"] == 0:
        raise Failure(f"{what}: {lines['summary'][0]}")
    if summary["during_finalize"] == 0:
        raise Failure(f"{what}: no callback raced the finalise call")
    if PERF_ASSERT and summary["per_second"] < min_rate:
        raise Failure(f"{what}: {summary['per_second']} callbacks per second, expected {min_rate}")
    print(f"{what}: {lines['summary'][0]}")
    print(f"{what}: {lines['library_threads'][0]}")
    print(f"{what}: {lines['delivery_us'][0]}")
    return summary


def cases(fx, args):
    # Paced: 4 threads at 25,000 quotes a second each.
    lines, _, _ = fx.run("run", "standin.dll", 4, 25000, args.millis, timeout=HANG_SECONDS + args.millis / 1000)
    check_run(lines, "paced", min_rate=50000)
    orders = fields(lines["orders"][0])
    if orders["sent"] == 0 or orders["sent"] != orders["terminal"]:
        raise Failure(f"orders: {lines['orders'][0]}")

    # Unthrottled: the library's threads call back as fast as the consumer
    # lets them, so every callback waits on the bounded channel.
    lines, _, _ = fx.run("run", "standin.dll", 8, 0, args.millis, timeout=HANG_SECONDS + args.millis / 1000)
    check_run(lines, "unthrottled", min_rate=50000)

    # The consumer stops reading for a second: the library's threads must
    # block inside their callbacks (back-pressure), and nothing may be lost.
    lines, _, _ = fx.run("run", "standin.dll", 4, 25000, 2500, 1000, timeout=HANG_SECONDS)
    check_run(lines, "blocked consumer")
    library = fields(lines["library_threads"][0])
    if library["callback_ns_max"] < 500_000_000:
        raise Failure(f"blocked consumer: the library's threads were not held: {lines['library_threads'][0]}")

    # Teardown: 40 sessions in one process, each closed while callbacks run.
    lines, _, _ = fx.run("sessions", "standin.dll", 4, 0, 100, 0, 0, 40, timeout=HANG_SECONDS)
    sessions = fields(lines["sessions"][0])
    print(lines["sessions"][0])
    if sessions["during_finalize"] < 40:
        raise Failure("teardown: fewer callbacks raced finalise than there were sessions")
    # A handle leaked per session would add 35. Windows itself opens a
    # few lazily, so a handful is allowed.
    if sessions["handles_end"] > sessions["handles_after_5"] + 8:
        raise Failure("teardown: handles grew from session 5 to session 40")

    # The DLL is missing; an export is missing. Both are reported by the
    # program, which exits 3 without entering the library.
    _, out, _ = fx.run("run", "absent.dll", 4, 1000, 100, timeout=HANG_SECONDS, expect=3)
    if "cannot load absent.dll (Windows error 126)" not in out:
        raise Failure(f"missing DLL: {out}")
    print("missing DLL:", out.strip())
    _, out, _ = fx.run("run", "standin_nocancel.dll", 4, 1000, 100, timeout=HANG_SECONDS, expect=3)
    if "the library has no export SbCancelOrder (Windows error 127)" not in out:
        raise Failure(f"missing export: {out}")
    print("missing export:", out.strip())
    _, out, _ = fx.run("run", "standin_notwo.dll", 4, 1000, 100, timeout=HANG_SECONDS, expect=3)
    if "the library has no exports SbCancelOrder, SbGetStats (Windows error 127)" not in out:
        raise Failure(f"two missing exports: {out}")
    print("two missing exports:", out.strip())

    # Close against calls in flight: in each of 40 sessions a second task
    # calls the library through the guard without pause while the main
    # thread closes it. Every answer is the label or the refusal, and no
    # call reaches the DLL after it is unloaded (the process would crash).
    lines, _, _ = fx.run("race", "standin.dll", 4, 0, 100, 0, 0, 40, timeout=HANG_SECONDS)
    race = fields(lines["sessions"][0])
    print(lines["sessions"][0])
    if race["racer_calls"] == 0:
        raise Failure("close race: the racing task made no guarded call")

    # The process is killed in the middle of a run. Nothing of it may be
    # left behind, and the next run must start clean.
    proc = fx.start("run", "standin.dll", 4, 25000, 60000)
    first = proc.stdout.readline()
    if not first.startswith("sample start"):
        proc.kill()
        raise Failure(f"kill: the run did not start: {first}")
    time.sleep(1)
    if proc.poll() is not None:
        proc.communicate()
        raise Failure(f"kill: the run ended by itself (exit {proc.returncode}) before it was killed; "
                      "its first line reached the pipe only at exit")
    proc.kill()
    proc.communicate(timeout=HANG_SECONDS)
    expected = 1 if WINDOWS else -signal.SIGKILL
    if proc.returncode != expected:
        raise Failure(f"kill: exit {proc.returncode}, expected {expected}")
    lines, _, _ = fx.run("run", "standin.dll", 4, 25000, 500, timeout=HANG_SECONDS)
    check_run(lines, "after kill")


def resident_kb(pid):
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return None


def soak(fx, args):
    """One long unthrottled run. Prints the program's samples as they come,
    with the resident size the host sees next to Windows' working set."""
    seconds = args.soak
    proc = fx.start("run", "standin.dll", args.soak_threads, args.soak_rate, seconds * 1000, 0,
                    max(1, min(60, seconds // 10)))
    samples, tail = [], []
    errors = []
    reader = threading.Thread(target=lambda: errors.append(proc.stderr.read()), daemon=True)
    reader.start()
    for line in proc.stdout:
        line = line.rstrip()
        if line.startswith("sample"):
            sample = fields(line)
            sample["host_rss_kb"] = resident_kb(proc.pid) if not WINDOWS else None
            samples.append(sample)
            print(f"{line} host_rss_kb={sample['host_rss_kb']}", flush=True)
        else:
            tail.append(line)
    proc.wait(timeout=120)
    reader.join(timeout=30)
    print("\n".join(tail))
    if proc.returncode != 0 or not any(line.startswith("ok ") for line in tail):
        raise Failure(f"soak: exit {proc.returncode}\n{''.join(e or '' for e in errors)}")
    summary = fields(next(line for line in tail if line.startswith("summary")))
    if summary["sent"] != summary["received"]:
        raise Failure("soak: callbacks sent and received differ")
    # Memory and handles: the first tenth of the run is warm-up. After it
    # the samples are split into an early and a late half. A leak shows as
    # a late half above the early one: the late median working set may not
    # exceed the early median by more than a twentieth plus 1 MiB, and the
    # lowest handle count may not rise (a sample can catch the heartbeat
    # thread's handle, so the lowest is compared, not the last).
    steady = samples[max(1, len(samples) // 10):]
    early, late = steady[:len(steady) // 2] or steady, steady[len(steady) // 2:]

    def median(values):
        return sorted(values)[len(values) // 2]

    ws_early, ws_late = (median([x["working_set"] for x in part]) for part in (early, late))
    handles_early, handles_late = (min(x["handles"] for x in part) for part in (early, late))
    rss = [x["host_rss_kb"] for x in steady]
    print(f"soak: {summary['run_ms'] / 1000:.0f} s ({seconds} s of sleeps), {summary['sent']} callbacks, "
          f"{summary['per_second']} per second; "
          f"working set median {ws_early} -> {ws_late} (lowest {min(x['working_set'] for x in steady)}, "
          f"highest {max(x['working_set'] for x in steady)}), handles {handles_early} -> {handles_late}, "
          f"host resident {rss[0]} -> {rss[-1]} kB, from second {steady[0]['sec']} to second {steady[-1]['sec']}")
    if ws_late > ws_early * 1.05 + (1 << 20):
        raise Failure("soak: the working set grew")
    if handles_late > handles_early:
        raise Failure("soak: the handle count grew")



def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ironc", type=Path)
    parser.add_argument("--mingw", default="x86_64-w64-mingw32-gcc")
    parser.add_argument("--millis", default=2000, type=int, help="length of the paced and unthrottled runs")
    parser.add_argument("--soak", default=0, type=int, metavar="SECONDS",
                        help="after the cases, one run of this length (3600 for the hour)")
    parser.add_argument("--soak-threads", default=4, type=int)
    parser.add_argument("--soak-rate", default=0, type=int,
                        help="quotes per second and thread in the soak; 0 is unthrottled")
    parser.add_argument("--dll-compiler", default="mingw", choices=["mingw", *DLL_COMPILERS],
                        help="what builds the stand-in DLL; msvc and clang-cl need a Windows host and an "
                             "x64 Developer prompt (default: mingw)")
    parser.add_argument("--dll-dir", type=Path, metavar="DIR",
                        help="take standin.dll, standin_nocancel.dll and standin_notwo.dll from DIR instead "
                             "of building them")
    parser.add_argument("--no-bundle", action="store_true",
                        help="on a Windows host, build the program without the runtime bundle: the runtime "
                             "is compiled from source and MSVC's linker links the program (an x64 "
                             "Developer prompt)")
    parser.add_argument("--keep", type=Path, help="build in this directory and leave it")
    parser.add_argument("--runtime-cache", type=Path, metavar="CACHE",
                        help="without IRON_RT_DIR on Linux, keep in CACHE the Windows runtime built from "
                             "this checkout (IRON_WINSDK set) or the development release's, when this "
                             "checkout's runtime sources match it")
    args = parser.parse_args()
    if WINDOWS and not shutil.which(args.mingw) and shutil.which("gcc"):
        args.mingw = "gcc"
    if args.dll_dir:
        args.dll_dir = args.dll_dir.resolve()
    native = [option for option, chosen in (("--dll-compiler " + args.dll_compiler, args.dll_compiler != "mingw"),
                                            ("--no-bundle", args.no_bundle)) if chosen]
    if native and not WINDOWS:
        parser.error(f"{native[0]} needs a Windows host")
    if native and not os.environ.get("INCLUDE"):
        # MSVC's headers and libraries are not where a plain shell looks.
        status = winrt.cannot_run(f"{native[0]} needs an x64 Developer prompt (INCLUDE is not set)")
    elif args.dll_dir or args.dll_compiler != "mingw":
        compiler = None if args.dll_dir else DLL_COMPILERS[args.dll_compiler]
        missing = None if WINDOWS else winrt.missing_wine()
        if missing:
            status = winrt.cannot_run(f"{missing} is not on PATH")
        elif compiler and not shutil.which(compiler):
            status = winrt.cannot_run(f"{compiler} is not on PATH")
        else:
            status = None
    else:
        status = winrt.tools(args.mingw)
    if status is None and not args.no_bundle:
        status = winrt.runtime(args.ironc, args.runtime_cache)
    if status is not None:
        return status
    with tempfile.TemporaryDirectory(prefix="iron broker ") as temp:
        work = args.keep.resolve() if args.keep else Path(temp).resolve()
        work.mkdir(parents=True, exist_ok=True)
        fx = Fixture(args, work)
        try:
            fx.build()
            fx.boot()
            cases(fx, args)
            if args.soak:
                soak(fx, args)
        except Failure as failure:
            print(f"FAILED: {failure}", file=sys.stderr)
            return 1
        finally:
            if not WINDOWS:
                # Wine's server and services outlive the program by a few
                # seconds; stop them so nothing is left running.
                subprocess.run(["wineserver", "-k"], env=fx.env, capture_output=True)
                subprocess.run(["wineserver", "-w"], env=fx.env, capture_output=True, timeout=HANG_SECONDS)
    print("broker stand-in: all cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
