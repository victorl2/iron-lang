"""Follow the same unopened document across create, change and delete."""
from pathlib import Path
import sys
import tempfile

from package_files import Client


def main(binary):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        client = Client(binary, root)
        file = root / "watched.iron"
        uri = file.as_uri()
        previous = []

        def change(kind, content=None):
            if content is None:
                file.unlink()
            else:
                file.write_text(content)
            client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri, "type": kind}]})

        def pull():
            reports = client.request("workspace/diagnostic", {"previousResultIds": previous})
            report, = reports["items"]
            assert report["uri"] == uri, report
            if "resultId" in report:
                previous[:] = [{"uri": uri, "value": report["resultId"]}]
            return report

        def symbols():
            return {s["name"] for s in client.request("workspace/symbol", {"query": ""})}

        try:
            client.request("initialize", {"rootUri": root.as_uri(), "capabilities": {}})
            client.notify("initialized", {})
            change(1, "pub func first() { println(missing) }\n")
            assert pull()["items"] and "first" in symbols()
            assert pull()["kind"] == "unchanged"
            change(2, "pub func second() {}\n")
            assert pull()["items"] == [] and "second" in symbols() and "first" not in symbols()
            client.open(file.name)
            client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 2},
                          "contentChanges": [{"text": "pub func unsaved() {}\n"}]})
            change(2, "pub func disk() { println(missing) }\n")
            assert "unsaved" in symbols() and "disk" not in symbols()
            client.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
            assert pull()["items"] and "disk" in symbols()
            change(2, "interface Kind {}\npub object NewType impl Kind { val value: Int }\n")
            client.open(file.name)
            item, = client.request("textDocument/prepareTypeHierarchy",
                                   client.at(file.name, "NewType"))
            parents = client.request("typeHierarchy/supertypes", {"item": item})
            assert {p["name"] for p in parents} == {"Kind"}, parents
            client.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
            change(3)
            assert pull()["items"] == [] and "disk" not in symbols()
            # A saved sibling can change diagnostics without changing the
            # text of the file the client is pulling.
            (root / "iron.toml").write_text('[package]\nname = "shop"\nversion = "0.1.0"\n')
            (root / "src").mkdir()
            consumer = root / "src/main.iron"
            provider = root / "src/helper.iron"
            consumer.write_text("func main() { helper() }\n")
            client.notify("workspace/didChangeWatchedFiles",
                          {"changes": [{"uri": consumer.as_uri(), "type": 1}]})
            uri = consumer.as_uri()
            previous.clear()
            assert pull()["items"]
            provider.write_text("pub func helper() {}\n")
            client.notify("workspace/didChangeWatchedFiles",
                          {"changes": [{"uri": provider.as_uri(), "type": 1}]})
            reports = client.request("workspace/diagnostic", {"previousResultIds": previous})
            fixed, = [r for r in reports["items"] if r["uri"] == uri]
            assert fixed["kind"] == "full" and fixed["items"] == [], fixed
            assert fixed["resultId"] != previous[0]["value"]
            client.request("shutdown", None)
            client.notify("exit", None)
        finally:
            client.proc.kill()
            client.proc.wait()


if __name__ == "__main__":
    main(sys.argv[1])
