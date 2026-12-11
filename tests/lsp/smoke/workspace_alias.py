"""A workspace and an open document can each have their own file URI spelling."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from package_files import Client


def main(binary):
    with tempfile.TemporaryDirectory() as tmp:
        real = Path(tmp).resolve() / "physical"
        real.mkdir()
        alias = real.parent / "workspace #%"
        if os.name == "nt":
            # Directory junctions work without the symlink privilege.
            subprocess.run(["cmd.exe", "/d", "/c", "mklink", "/J", str(alias), str(real)], check=True)
        else:
            alias.symlink_to(real, target_is_directory=True)
        source = "func twice() -> Int { return 2 }\nfunc main() { println(twice()) }\n"
        (real / "open.iron").write_text(source)
        (real / "closed #.iron").write_text("func broken() { println(missing_name) }\n")
        client = Client(binary, alias)
        try:
            client.request("initialize", {"rootUri": alias.as_uri(), "capabilities": {}})
            client.notify("initialized", {})
            # An editor may escape an unreserved byte. Look up the document via
            # its physical path and require the exact didOpen URI back.
            editor = alias.as_uri() + "/%6Fpen.iron"
            if os.name == "nt" and alias.drive.endswith(":"):
                editor = editor.replace("file:///" + alias.drive, "file:///" + alias.drive[0].lower() + "%3a", 1)
            client.notify("textDocument/didOpen", {"textDocument": {
                "uri": editor, "languageId": "iron", "version": 1, "text": source}})
            assert client.pump(lambda: editor in client.diags)
            pos = {"textDocument": {"uri": (real / "open.iron").as_uri()},
                   "position": {"line": 0, "character": 6}}
            assert client.request("textDocument/prepareRename", pos)
            edit = client.request("textDocument/rename", dict(pos, newName="double"))
            assert edit and set(edit["changes"]) == {editor}, edit
            assert len(edit["changes"][editor]) == 2, edit
            reports = client.request("workspace/diagnostic", {"previousResultIds": []})
            files = {r["uri"]: r for r in reports["items"]}
            assert set(files) == {editor, client.uri("closed #.iron")}, files.keys()
            assert files[client.uri("closed #.iron")]["items"]
            client.request("shutdown", None)
            client.notify("exit", None)
        finally:
            client.proc.kill()
            client.proc.wait()


if __name__ == "__main__":
    main(sys.argv[1])
