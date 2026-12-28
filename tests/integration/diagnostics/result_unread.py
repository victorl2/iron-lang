#!/usr/bin/env python3
"""W0620 for a failure that no code can see (#3274).

    result_unread.py IRONC [IRONLS]

- `ironc check` reports W0620 at each line of result_unread.iron that ends
  in `-- WARN` and at no other line, and the program has no error;
- each message names the type, and the task or the name that holds it;
- a function with a part that does not parse keeps quiet about its names
  (the lost part may be the one that reads them);
- with IRONLS, the language server publishes the same warnings, at the same
  places, as the compiler prints.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
FIXTURE = HERE / "result_unread.iron"

MESSAGES = [
    "'sent' is never read, so the 'Result[Int, Fault]' it holds is not used",
    "'file' is never read, so the 'Result[Void, IOError]' it holds is not used",
    "nothing can await this task, so the 'Result[Int, Fault]' it returns is not used",
    "nothing awaits this task, so the 'Result[Int, Fault]' it returns is not used",
    "the task 'h' is never awaited, so the 'Result[Int, Fault]' it returns is not used",
    "the answers of these tasks are not used, and each is a 'Result[Int, Fault]'",
    "'first' is never read, so the answers it holds are not used, and each is a "
    "'Result[Int, Fault]'",
]

UNFINISHED = """enum Fault { Lost }
func send() -> Result[Int, Fault] { return Result.Ok(1) }
func main() {
    val sent = send()
    if sent. {
    }
}
"""


def check(ironc, path):
    """[(line, column, message)] of every W0620, and the whole output."""
    run = subprocess.run([ironc, "check", str(path)], capture_output=True, text=True, timeout=600)
    out = run.stdout + run.stderr
    found = [(int(line), int(col), text) for text, line, col in
             re.findall(r"^warning\[W0620\]: (.*)\n\s*--> .*:(\d+):(\d+)$", out, re.M)]
    return run.returncode, sorted(found), out


def main(ironc, ironls):
    text = FIXTURE.read_text()
    want = [i for i, line in enumerate(text.split("\n"), 1) if line.endswith("-- WARN")]
    assert len(want) > 15, "the markers of the fixture are gone"

    status, found, out = check(ironc, FIXTURE)
    assert status == 0, out
    lines = [line for line, _, _ in found]
    assert lines == want, f"missing: {sorted(set(want) - set(lines))}, " \
                          f"not wanted: {sorted(set(lines) - set(want))}, all: {lines}"
    for message in MESSAGES:
        assert any(message == m for _, _, m in found), f"no warning says: {message}\n{out}"

    with tempfile.TemporaryDirectory() as tmp:
        broken = Path(tmp) / "unfinished.iron"
        broken.write_text(UNFINISHED)
        status, found_broken, out = check(ironc, broken)
        assert status != 0 and not found_broken, out

        if ironls:
            sys.path.insert(0, str(HERE.parents[1] / "lsp" / "smoke"))
            from package_files import Client
            root = Path(tmp).resolve()
            (root / "unread.iron").write_text(text)
            uri = (root / "unread.iron").as_uri()
            client = Client(ironls, root)
            try:
                client.request("initialize", {"rootUri": root.as_uri(), "capabilities": {}})
                client.notify("initialized", {})
                client.notify("textDocument/didOpen", {"textDocument": {
                    "uri": uri, "languageId": "iron", "version": 1, "text": text}})
                assert client.pump(lambda: uri in client.diags), "no diagnostics were published"
                shown = sorted((d["range"]["start"]["line"] + 1, d["range"]["start"]["character"] + 1,
                                d["message"]) for d in client.diags[uri]
                               if str(d.get("code")).endswith("0620"))
                assert [s[:2] for s in shown] == [f[:2] for f in found], \
                    f"ironc: {found}\nironls: {client.diags[uri]}"
                for (_, _, got), (_, _, wanted) in zip(shown, found):
                    assert wanted in got, (wanted, got)
                client.request("shutdown", None)
                client.notify("exit", None)
            finally:
                client.proc.kill()
                client.proc.wait()
    print("result_unread OK")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None)
