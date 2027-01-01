#!/usr/bin/env python3
"""Each check of the shipped documentation fails on a deliberate break (#3247).

A check that passes proves something only if it can fail. Every case breaks a
copy, never the tree, and names what the check has to say.

Usage: breaks.py IRON IRONC
"""

import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))

import build_docs  # noqa: E402
import check_diagnostic_docs  # noqa: E402

problems = []


def expect(case, passed, output, wanted):
    if passed or wanted not in output:
        problems.append(f"{case}: {'passed' if passed else 'failed without saying'} {wanted!r}\n{output[-600:]}")
    else:
        print(f"PASS {case}")


def append(relative, text):
    return lambda docs: (docs / relative).open("a", encoding="utf-8").write(text)


def remove(relative):
    return lambda docs: (docs / relative).unlink()


def rename(before, after):
    return lambda docs: (docs / before).rename(docs / after)


SHIPPED = {
    "a module without a signature file": (remove("std/json.md"), "src/stdlib/json.iron has no signature file"),
    "a signature file without a module": (rename("std/json.md", "std/gone.md"), "gone.md is not a module"),
    "a code without an entry": (remove("diagnostics/E0377.md"), "E0377 has no entry"),
    "an entry without a code": (rename("diagnostics/E0377.md", "diagnostics/E9999.md"), "E9999 is not a code"),
    "a command that does not exist": (append("AGENTS.md", "\nRun `iron frobnicate`.\n"), "no command 'frobnicate'"),
    "a command in a sh block": (append("AGENTS.md", "\n```sh\niron frobnicate\n```\n"), "no command 'frobnicate'"),
    "a flag that does not exist": (append("topics/json.md", "\n`iron build --faster`\n"), "no flag '--faster'"),
    "a topic that does not exist": (append("topics/json.md", "\n`iron guide xml`\n"), "no topic 'xml'"),
    "a module that does not exist": (append("topics/json.md", "\n`iron guide std xml`\n"), "no module 'xml'"),
    "a section that does not exist": (append("topics/json.md", "\n`iron guide manual 99.9`\n"), "no section '99.9'"),
    "a link without a file": (append("topics/json.md", "\n[x](xml.md)\n"), "the link xml.md has no file"),
    "a code that does not exist": (append("topics/json.md", "\n`iron explain E9999`\n"), "no diagnostic 'E9999'"),
    "documentation of another version": (lambda docs: (docs / "VERSION").write_text("0.0.1\n"), "the documentation 0.0.1"),
    "a wrong form that compiles": (
        lambda docs: (docs / "AGENTS.md").write_text(
            (docs / "AGENTS.md").read_text(encoding="utf-8").replace("// not: total++", "// not: total += 2"),
            encoding="utf-8"),
        "and it compiles"),
}


def main():
    iron, ironc = sys.argv[1], sys.argv[2]
    docs = Path(subprocess.run([iron, "guide", "--path"], capture_output=True, text=True, check=True).stdout.strip())
    with tempfile.TemporaryDirectory(prefix="iron-docs-breaks-") as work:
        work = Path(work)

        def shipped(number, change):
            copy = work / str(number)
            shutil.copytree(docs, copy)
            if change:
                change(copy)
            done = subprocess.run([sys.executable, ROOT / "scripts" / "check_shipped_docs.py", iron, ironc, "--docs", copy],
                                  capture_output=True, text=True, encoding="utf-8", errors="replace")
            return done.returncode == 0, done.stdout + done.stderr

        passed, output = shipped("clean", None)
        if not passed:
            problems.append(f"the unbroken copy fails\n{output}")
        with ThreadPoolExecutor(4) as pool:
            results = pool.map(shipped, range(len(SHIPPED)), (change for change, _ in SHIPPED.values()))
            for (case, (_, wanted)), result in zip(SHIPPED.items(), results):
                expect(case, *result, wanted)

        # The source of the entries.
        directory = check_diagnostic_docs.ENTRIES
        entry = (directory / "E0203.md").read_text(encoding="utf-8")
        for number, (case, name, text, wanted) in enumerate((
            ("docs/diagnostics/ without a code", "E0203.md", None, "E0203 has no entry"),
            ("docs/diagnostics/ with an unknown code", "E9999.md", entry.replace("E0203", "E9999"), "a code the registry does not have"),
            ("an entry without a program", "E0203.md", entry.replace("<!-- doctest-expect-error: E0203 -->\n", ""), "needs one program"),
            ("an entry without a fix", "E0203.md", entry.replace("**Fix.** ", ""), "no paragraph starts with"),
        )):
            check_diagnostic_docs.ENTRIES = work / f"entries-{number}"
            shutil.copytree(directory, check_diagnostic_docs.ENTRIES)
            if text is None:
                (check_diagnostic_docs.ENTRIES / name).unlink()
            else:
                (check_diagnostic_docs.ENTRIES / name).write_text(text, encoding="utf-8")
            said = io.StringIO()
            with contextlib.redirect_stdout(said):
                status = check_diagnostic_docs.main()
            expect(case, status == 0, said.getvalue(), wanted)
        check_diagnostic_docs.ENTRIES = directory

        # A program that does not compile, in a file that ships. (Bash and the
        # timing of processes: not on Windows, as the doc tests.)
        if sys.platform != "win32":
            for case, block, wanted in (
                ("a program that does not compile", "```iron\nfunc main() { total++ }\n```\n", "iron build failed"),
                ("a program with another output", '```iron\nfunc main() { println("a") }\n```\n\n```output\nb\n```\n', "stdout differs"),
                ("a warning that does not come", "<!-- doctest-expect-warning: W0601 -->\n```iron\nfunc main() {}\n```\n", "expected warning W0601"),
            ):
                broken = work / "broken.md"
                broken.write_text(f"# x\n\n{block}", encoding="utf-8")
                done = subprocess.run(["bash", ROOT / "scripts" / "test_doc_examples.sh", iron],
                                      capture_output=True, text=True, cwd=ROOT,
                                      env={**os.environ, "MD_FILE": str(broken)})
                expect(case, done.returncode == 0, done.stdout + done.stderr, wanted)

    # Every file that ships is one the Doc Test workflow compiles.
    script = (ROOT / "scripts" / "check_doc_examples.sh").read_text(encoding="utf-8")
    patterns = re.search(r"^files=\((.*)\)$", script, re.MULTILINE).group(1).split()
    compiled = {path for pattern in patterns for path in ROOT.glob(pattern)}
    for path in build_docs.sources():
        if path not in compiled:
            problems.append(f"scripts/check_doc_examples.sh does not compile {path.relative_to(ROOT)}, which ships")

    for problem in problems:
        print(f"FAIL {problem}")
    if problems:
        sys.exit(1)
    print("shipped_docs_breaks OK")


if __name__ == "__main__":
    main()
