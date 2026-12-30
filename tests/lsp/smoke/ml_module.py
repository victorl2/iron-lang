#!/usr/bin/env python3
"""The ml module in the editor without LibTorch (issue #1100).

    ml_module.py <ironls>

Drives ironls over stdio (plain Python, the Client of package_files.py):

  - completing `import m` offers the stdlib module `ml`
  - a program that imports ml has no error diagnostics
  - completing a member of `Ml.` offers from_floats, and hover on
    from_floats shows its signature
  - the completion also offers a generated operator the program does not
    name (cudnn_convolution): the server analyzes only the operators the
    program names, as `ironc check` does (#1250, #1284), and completion
    offers the others from the list of what was pruned
"""
import os
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from package_files import Client  # noqa: E402

FILES = {
    "prefix_s.iron": "import s\n\nfunc main() {\n}\n",
    "partial.iron": "import m\n\nfunc main() {\n}\n",
    "prog.iron": (
        "import ml\n"
        "\n"
        "func main() {\n"
        "    match Ml.from_floats([1.0, 2.0, 3.0], [3], MlDevice.cpu()) {\n"
        "        Result.Ok(x) -> println(\"{x.numel()}\")\n"
        "        Result.Err(e) -> println(e.to_string())\n"
        "    }\n"
        "    val n = Ml.cuda_device_count()\n"
        "    println(\"{n}\")\n"
        "}\n"
    ),
}


def labels(result):
    items = result.get("items", []) if isinstance(result, dict) else (result or [])
    return [i["label"] for i in items]


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    failures = []

    def check(ok, what):
        print(("ok   " if ok else "FAIL ") + what)
        if not ok:
            failures.append(what)

    with tempfile.TemporaryDirectory(prefix="iron-lsp-ml-") as tmp:
        root = os.path.realpath(tmp)
        for rel, text in FILES.items():
            with open(os.path.join(root, rel), "w") as f:
                f.write(text)
        c = Client(ironls, root)
        try:
            root_uri = Path(root).as_uri()
            c.request("initialize", {
                "processId": os.getpid(), "rootUri": root_uri, "capabilities": {},
                "workspaceFolders": [{"uri": root_uri, "name": "ml"}]})
            c.notify("initialized", {})

            c.open("partial.iron")
            got = labels(c.request("textDocument/completion", c.at("partial.iron", "import m", len("import m"))))
            check("ml" in got, "`import m` completes to ml (%s)" % [g for g in got if g.startswith("m")])

            c.open("prefix_s.iron")
            got = labels(c.request("textDocument/completion", c.at("prefix_s.iron", "import s", len("import s"))))
            check("string" in got and "simd" not in got, "`import s` offers string without simd (#1729)")

            c.open("prog.iron")
            errors = [d for d in c.diagnostics("prog.iron") if d.get("severity") == 1]
            check(not errors, "import ml program has no errors (%s)" % [(d.get("code"), d["message"]) for d in errors])

            # Ml has more members than one completion list holds (the
            # generated operators), so complete after a prefix.
            got = labels(c.request("textDocument/completion", c.at("prog.iron", "Ml.from_floats", 5)))
            got_cu = labels(c.request("textDocument/completion", c.at("prog.iron", "Ml.cuda_device_count", 5)))
            check("from_floats" in got and "cuda_is_available" in got_cu,
                  "`Ml.` completes its functions (%s, %s)" % (sorted(got)[:12], sorted(got_cu)[:12]))
            check("cudnn_convolution" in got_cu,
                  "`Ml.cu` completes generated operators the program does not name (%s)"
                  % sorted(g for g in got_cu if g.startswith("cudnn"))[:6])

            h = c.request("textDocument/hover", c.at("prog.iron", "from_floats", 2))
            text = h["contents"]["value"] if h else ""
            check("from_floats" in text and "Result[Tensor, MlError]" in text, "hover on from_floats: %r" % text)
        finally:
            try:
                c.request("shutdown", None, wait=10)
                c.notify("exit", None)
            except Exception:
                pass
            c.proc.kill()

    if failures:
        print("ml_module FAIL: %d" % len(failures))
        return 1
    print("ml_module OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
