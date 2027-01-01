"""Compare uncached, cold and warm borrow reports over one shared table (#959)."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def fixtures(root):
    def files(directory):
        paths = sorted((root / directory).glob("*.iron"))
        if not paths:
            sys.exit(f"FAIL: no fixtures in {directory}")
        return paths

    rejects = files("compile_fail/borrow")
    for path in rejects:
        yield path, []
    for path in files("integration/borrow_accept") + files("integration/borrow_stdlib"):
        for mode in ("on", "strict"):
            yield path, [f"--borrow-check={mode}"]
    # E0381 is worked out after the cached results (#966).
    for path in files("integration/borrow_strict"):
        yield path, ["--borrow-check=strict", "--borrow-check-path=dep/=off"]
    # Repeat the rejecting fixtures after every table entry is in place.
    for path in rejects:
        yield path, []


def run(ironc, path, flags, cache):
    env = dict(os.environ, IRON_BORROW_CACHE_MIN_FUNCS="0")
    if path.parent.name == "borrow_strict":
        env["IRON_MULTI_FILE_TEST"] = "1"
    cmd = [ironc, "check", path, "--report-borrow=json", cache, *flags]
    p = subprocess.run(cmd, capture_output=True, env=env)
    try:
        report = json.loads(p.stdout)
    except ValueError:
        sys.exit(f"FAIL: no report for {path} {cache} {flags}\n{p.stderr.decode(errors='replace')}")
    cached = "cache" in report
    report.pop("cache", None)
    # Sort object keys but distinguish 1, 1.0 and true. Include the exit
    # status even on rejecting fixtures. Ignore only the cache statistics.
    return cached, (json.dumps(report, sort_keys=True), p.stderr, p.returncode)


def main(ironc, tests):
    with tempfile.TemporaryDirectory(prefix="iron-borrow-cache-corpus-") as table:
        count = 0
        for path, flags in fixtures(Path(tests)):
            if count % 100 == 0:
                print(f"{count} checked, next {path} {' '.join(flags)}", flush=True)
            cached, plain = run(ironc, path, flags, "--no-borrow-cache")
            if cached:
                sys.exit(f"FAIL: --no-borrow-cache used a cache: {path}")
            for phase in ("cold", "warm"):
                cached, result = run(ironc, path, flags, f"--borrow-cache-dir={table}")
                if phase == "warm" and not cached:
                    sys.exit(f"FAIL: no cache in use: {path}")
                if result != plain:
                    for name, a, b in zip(("report", "diagnostics", "status"), plain, result):
                        if a != b:
                            print(f"{name}: {a!r} != {b!r}", file=sys.stderr)
                    sys.exit(f"FAIL: {phase} differs: {path} {' '.join(flags)}")
            count += 1
        if count <= 20:
            sys.exit(f"FAIL: only {count} fixtures")
        print(f"borrow_cache_corpus OK ({count} checks)")


if __name__ == "__main__":
    main(*sys.argv[1:])
