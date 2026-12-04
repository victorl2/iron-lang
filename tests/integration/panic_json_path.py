"""A checked list access should report its source path as a JSON string."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
fixture = Path(__file__).parent / "debug" / "panic_index.iron"
with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary).resolve()
    # Windows supplies backslashes in the absolute path. POSIX also permits
    # a literal backslash and a quote inside the directory component.
    case = root / ('source path' if os.name == 'nt' else 'source "quoted"\\path')
    case.mkdir()
    source = case / "panic_index.iron"
    shutil.copyfile(fixture, source)
    exe = root / ("fixture.exe" if os.name == "nt" else "fixture")
    subprocess.run([compiler, "build", "--debug", source, "-o", exe], cwd=root, check=True)
    result = subprocess.run([exe], cwd=root, env={**os.environ, "IRON_PANIC_FORMAT": "json"},
                            capture_output=True, text=True, encoding="utf-8")
    assert result.returncode != 0, result.stdout
    lines = [line for line in result.stderr.splitlines() if line.startswith("{")]
    assert len(lines) == 1, result.stderr
    report = json.loads(lines[0])
    assert report["panic"] == "index_oob", report
    assert (report["index"], report["bound"]) == (5, 3), report
    # The two output formats must report exactly the same source location.
    plain = subprocess.run([exe], cwd=root, env={**os.environ, "IRON_PANIC_FORMAT": "text"},
                           capture_output=True, text=True, encoding="utf-8")
    assert plain.returncode == result.returncode
    location = next(line.removeprefix("  site: ") for line in plain.stderr.splitlines()
                    if line.startswith("  site: "))
    assert location == f'{report["site"]["file"]}:{report["site"]["line"]}', report
    assert Path(report["site"]["file"]) == source, report
