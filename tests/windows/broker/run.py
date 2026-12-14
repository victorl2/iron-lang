"""Build the stand-in broker DLL, its adapter and the Iron client for Win64, and run them.

On Linux the program runs under Wine; on Windows it runs natively. Nothing
here needs the Windows SDK. Exit status 77 means the test could not run
(no Wine, no MinGW-w64 compiler, or no Windows runtime bundle).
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
WINDOWS = os.name == "nt"
SKIP = 77
# Ends a program that hangs; no run of a case comes near it (#1825).
HANG_SECONDS = 600
# The callback rate is checked only when asked for (perf_windows_broker_rate,
# scripts/perf_manual.sh): how fast the machine is must not fail a test.
PERF_ASSERT = os.environ.get("IRON_PERF_ASSERT") == "1"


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
        subprocess.run(["wine", "wineboot", "--init"], env=self.env, timeout=300, **quiet)

    def build(self):
        args, work = self.args, self.work
        ironc = str(args.ironc.resolve())
        tc = Path(subprocess.check_output([ironc, "toolchain", "path"], text=True).strip()) / "bin"
        suffix = ".exe" if WINDOWS else ""
        clang, ar, dlltool = (str(tc / (tool + suffix)) for tool in ("clang", "llvm-ar", "llvm-dlltool"))
        machine = subprocess.check_output([args.mingw, "-dumpmachine"], text=True).strip()
        if not machine.startswith("x86_64-w64-mingw32"):
            raise Failure(f"expected x64 MinGW-w64, got {machine}")

        def run(command, **kwargs):
            subprocess.run(command, cwd=work, check=True, **kwargs)

        # 1. The library, with the Windows cross compiler. A second build
        #    leaves one export out.
        dll = [args.mingw, "-std=c17", "-O2", "-Wall", "-Wextra", "-Werror", "-shared",
               "-static-libgcc", str(HERE / "standin.c")]
        run([*dll, "-o", "standin.dll"])
        run([*dll, "-DSB_OMIT_CANCEL", "-o", "standin_nocancel.dll"])
        # 2. The adapter, with Iron's own clang and no system headers: the
        #    runtime header and the library's header are all it includes.
        resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
        run([clang, "--target=x86_64-pc-windows-msvc", "-std=gnu17", "-O2", "-Wall", "-Wextra",
             "-Werror", "-nostdinc", "-isystem", str(Path(resource) / "include"),
             "-I", str(ROOT / "src"), "-c", str(HERE / "adapter.c"), "-o", "adapter.obj"])
        run([ar, "rcs", "adapter.lib", "adapter.obj"])
        # 3. The runtime bundle's kernel32 import library carries the Win32
        #    functions the adapter calls; ntdll, for the handle count, is not
        #    a bundle DLL and needs an import library of its own.
        run([dlltool, "-m", "i386:x86-64", "-d", str(HERE / "ntapi.def"), "-l", "sbntapi.lib"])
        # 4. The Iron package: checked in every borrow mode, built strict.
        iron = str(Path(ironc).with_name("iron" + suffix))
        client = work / "client"
        shutil.copytree(HERE / "client", client)
        for options in ([], ["--borrow-check=on"], ["--borrow-check=strict"]):
            subprocess.run([iron, "check", *options], cwd=client, check=True)
        subprocess.run([iron, "build", "--release", "--borrow-check=strict", "--target=windows-x86_64",
                        f"-L{work}", "-ladapter", "-lsbntapi",
                        "-o", str(work / "broker.exe")], cwd=client, check=True)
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

    # The process is killed in the middle of a run. Nothing of it may be
    # left behind, and the next run must start clean.
    proc = fx.start("run", "standin.dll", 4, 25000, 60000)
    first = proc.stdout.readline()
    if not first.startswith("sample start"):
        proc.kill()
        raise Failure(f"kill: the run did not start: {first}")
    time.sleep(1)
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
    print(f"soak: {seconds} s, {summary['sent']} callbacks, {summary['per_second']} per second; "
          f"working set median {ws_early} -> {ws_late} (lowest {min(x['working_set'] for x in steady)}, "
          f"highest {max(x['working_set'] for x in steady)}), handles {handles_early} -> {handles_late}, "
          f"host resident {rss[0]} -> {rss[-1]} kB, from second {steady[0]['sec']} to second {steady[-1]['sec']}")
    if ws_late > ws_early * 1.05 + (1 << 20):
        raise Failure("soak: the working set grew")
    if handles_late > handles_early:
        raise Failure("soak: the handle count grew")



RELEASE = "https://github.com/victorl2/iron-lang/releases/download/dev/"
RUNTIME_SOURCES = ["src/runtime", "src/stdlib", "src/util", "src/vendor", "scripts/rt/build_windows_bundle.sh"]


def fetch_runtime(cache):
    """The Windows runtime of the development release, for a Linux checkout
    whose runtime sources are the ones that release was built from. Returns
    the directory to use as IRON_RT_DIR, or None with the reason printed."""
    import hashlib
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
        print(f"skipped: cannot read the development release: {error}")
        return None
    # The runtime and the generated C must agree. The bundle is used only
    # when nothing it was compiled from differs in this checkout.
    same = subprocess.run(["git", "-C", str(ROOT), "diff", "--quiet", commit, "--", *RUNTIME_SOURCES],
                          capture_output=True)
    if same.returncode != 0:
        print(f"skipped: this checkout's runtime sources differ from {commit[:8]}, the commit of the "
              "published Windows runtime (or that commit is not in this clone); "
              "set IRON_RT_DIR to a runtime built from this checkout on Windows")
        return None
    root = cache / asset["sha256"][:16]
    if not (root / "windows-x86_64" / "rt.txt").is_file():
        try:
            with urllib.request.urlopen(RELEASE + asset["name"], timeout=300) as response:
                data = response.read()
        except Exception as error:
            print(f"skipped: cannot download {asset['name']}: {error}")
            return None
        if hashlib.sha256(data).hexdigest() != asset["sha256"]:
            raise Failure(f"{asset['name']}: the checksum differs from the release manifest")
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
    parser.add_argument("--keep", type=Path, help="build in this directory and leave it")
    parser.add_argument("--fetch-runtime", type=Path, metavar="CACHE",
                        help="without IRON_RT_DIR, use the development release's Windows runtime "
                             "(kept in CACHE) when this checkout's runtime sources match it")
    args = parser.parse_args()
    if not WINDOWS and not shutil.which("wine"):
        print("skipped: wine is not installed")
        return SKIP
    if not shutil.which(args.mingw):
        if WINDOWS and shutil.which("gcc"):
            args.mingw = "gcc"
        else:
            print(f"skipped: {args.mingw} is not installed")
            return SKIP
    rt = os.environ.get("IRON_RT_DIR")
    if not rt and args.fetch_runtime:
        args.fetch_runtime.mkdir(parents=True, exist_ok=True)
        try:
            fetched = fetch_runtime(args.fetch_runtime.resolve())
        except Failure as failure:
            print(f"FAILED: {failure}", file=sys.stderr)
            return 1
        if fetched is None:
            return SKIP
        rt = os.environ["IRON_RT_DIR"] = str(fetched)
    if not rt or not (Path(rt) / "windows-x86_64" / "rt.txt").is_file():
        # The Windows runtime is compiled on Windows (scripts/rt/build_windows_bundle.sh).
        print("skipped: IRON_RT_DIR does not name a directory holding a windows-x86_64 runtime bundle")
        return SKIP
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
                subprocess.run(["wineserver", "-w"], env=fx.env, capture_output=True, timeout=60)
    print("broker stand-in: all cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
