"""The `try` keyword (#2037) in the editor, end to end against ironls.

Usage: try_keyword.py <ironls>

The "Rewrite with 'try'" action on a hand-written propagation (offered,
resolved, applied; its kind under a context.only filter; not offered in
main or off a match; no edit for a stale version), then on the rewritten
document: hover on the keyword and on its operand, `try` among the
keywords completion offers, and semantic tokens that leave the keyword to
the grammar. Runs on a plain Python 3 (no pytest-lsp).
"""
import json
import subprocess
import sys

proc = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                        stderr=subprocess.DEVNULL)


def send(obj):
    body = json.dumps(obj).encode()
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    proc.stdin.flush()


def recv():
    header = b""
    while not header.endswith(b"\r\n\r\n"):
        c = proc.stdout.read(1)
        if not c:
            sys.exit("ironls exited")
        header += c
    n = int([h for h in header.split(b"\r\n")
             if h.lower().startswith(b"content-length")][0].split(b":")[1])
    return json.loads(proc.stdout.read(n))


next_id = [10]


def request(method, params):
    next_id[0] += 1
    send({"jsonrpc": "2.0", "id": next_id[0], "method": method, "params": params})
    while True:
        msg = recv()
        if msg.get("id") == next_id[0]:
            if "error" in msg:
                sys.exit(f"{method} failed: {msg['error']}")
            return msg["result"]


failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAIL:", what)


SOURCE = """object Config {
    var n: Int
    init(n: Int) { self.n = n }
}
func load(n: Int) -> Result[Config, String] {
    if n < 0 { return Result.Err("negative") }
    return Result.Ok(Config(n))
}
func step(n: Int) -> Result[Void, String] {
    if n > 9 { return Result.Err("too far") }
    return Result.Ok()
}
func use(n: Int) -> Result[Int, String] {
    var cfg: Config
    match load(n) {
        Result.Ok(v) -> { cfg = v }
        Result.Err(e) -> { return Result.Err(e) }
    }
    match step(n) {
        Result.Ok(_) -> {}
        Result.Err(e) -> { return Result.Err(e) }
    }
    val k = 1
    return Result.Ok(cfg.n + k)
}
func main() {
    var cfg = Config(0)
    match load(1) {
        Result.Ok(v) -> { cfg = v }
        Result.Err(e) -> { return }
    }
    println("{cfg.n}")
}
"""
EXPECTED = SOURCE.replace("""    match load(n) {
        Result.Ok(v) -> { cfg = v }
        Result.Err(e) -> { return Result.Err(e) }
    }
""", "    cfg = try load(n)\n").replace("""    match step(n) {
        Result.Ok(_) -> {}
        Result.Err(e) -> { return Result.Err(e) }
    }
""", "    try step(n)\n")
TITLE = "Rewrite with 'try'"

send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
      "params": {"processId": None, "rootUri": None, "capabilities": {}}})
while True:
    msg = recv()
    if msg.get("id") == 1:
        kinds = msg["result"]["capabilities"]["codeActionProvider"]["codeActionKinds"]
        check("refactor.rewrite" in kinds and "quickfix" in kinds, f"codeActionKinds {kinds}")
        break
send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

uri = "file:///try/keyword.iron"
text = SOURCE
version = 1
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {
    "uri": uri, "languageId": "iron", "version": version, "text": text}}})


def line_of(needle, nth=0):
    lines = text.split("\n")
    hits = [i for i, l in enumerate(lines) if needle in l]
    return hits[nth]


def actions(line, only=None, end_line=None):
    context = {"diagnostics": []}
    if only is not None:
        context["only"] = only
    found = request("textDocument/codeAction", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": line, "character": 4},
                  "end": {"line": line if end_line is None else end_line, "character": 4}},
        "context": context})
    return [a for a in found if a["title"] == TITLE]


def apply(edit):
    """Applies a resolved single-file WorkspaceEdit to `text`."""
    global text, version
    edits = edit["changes"][uri] if "changes" in edit else edit["documentChanges"][0]["edits"]
    lines = text.split("\n")
    starts = [0]
    for l in lines:
        starts.append(starts[-1] + len(l) + 1)
    for e in sorted(edits, key=lambda e: (e["range"]["start"]["line"],
                                          e["range"]["start"]["character"]), reverse=True):
        a = starts[e["range"]["start"]["line"]] + e["range"]["start"]["character"]
        b = starts[e["range"]["end"]["line"]] + e["range"]["end"]["character"]
        text = text[:a] + e["newText"] + text[b:]
    version += 1
    send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
        "textDocument": {"uri": uri, "version": version},
        "contentChanges": [{"text": text}]}})


# Offered on every line of the match, as a refactoring, without its edit.
first = line_of("match load(n)")
for line in range(first, first + 4):
    found = actions(line)
    check(len(found) == 1 and found[0]["kind"] == "refactor.rewrite" and "edit" not in found[0],
          f"line {line + 1}: {found}")
check(len(actions(first, end_line=first + 7)) == 2, "a selection over both matches gives two actions")

# The kind under a filter: refactorings, quick fixes only, something else.
check([a["kind"] for a in actions(first, ["refactor"])] == ["refactor.rewrite"], "only refactor")
check([a["kind"] for a in actions(first, ["refactor.rewrite"])] == ["refactor.rewrite"],
      "only refactor.rewrite")
check([a["kind"] for a in actions(first, ["quickfix"])] == ["quickfix"], "only quickfix")
check(actions(first, ["source.organizeImports"]) == [], "only source.organizeImports")

# Not offered: off a match, and in main.
check(actions(line_of("val k = 1")) == [], "no action off a match")
check(actions(line_of("match load(1)")) == [], "no action in main")

# A resolve for an older version of the document gives no edit.
stale = actions(first)[0]
resolved = request("codeAction/resolve", stale)
check(resolved.get("edit") and resolved["kind"] == "refactor.rewrite", f"resolve: {resolved}")
apply(resolved["edit"])
late = request("codeAction/resolve", stale)
check(not late.get("edit"), f"stale resolve still has an edit: {late}")

# The second match, as a quick fix; then the document is the expected one.
second = actions(line_of("match step(n)"), ["quickfix"])
check(len(second) == 1, f"second match: {second}")
if second:
    apply(request("codeAction/resolve", second[0])["edit"])
check(text == EXPECTED, "rewritten document:\n" + text)
check(actions(line_of("cfg = try load(n)")) == [], "no action on the rewritten line")

# Hover: the keyword explains itself, the operand is the function.
row = line_of("cfg = try load(n)")
col = text.split("\n")[row].index("try")
hover = request("textDocument/hover", {"textDocument": {"uri": uri},
                                       "position": {"line": row, "character": col + 1}})
value = hover["contents"]["value"] if hover else ""
check("try: Config" in value and "`use`" in value and "Result[Int, String]" in value,
      f"hover on try: {hover}")
check(hover and hover["range"]["start"]["character"] == col and
      hover["range"]["end"]["character"] == col + 3, f"hover range: {hover}")
hover = request("textDocument/hover", {"textDocument": {"uri": uri},
                                       "position": {"line": row, "character": col + 5}})
check(hover and "func load(n: Int) -> Result[Config, String]" in hover["contents"]["value"],
      f"hover on the operand: {hover}")
row2 = line_of("try step(n)")
hover = request("textDocument/hover", {"textDocument": {"uri": uri},
                                       "position": {"line": row2, "character": 5}})
check(hover and "try: Void" in hover["contents"]["value"], f"hover on a try statement: {hover}")

# Completion: `try` is a keyword where an expression starts.
krow = line_of("val k = 1")
kcol = text.split("\n")[krow].index("1")
done = request("textDocument/completion", {"textDocument": {"uri": uri},
                                           "position": {"line": krow, "character": kcol}})
items = done["items"] if isinstance(done, dict) else done
tries = [i for i in items if i["label"] == "try"]
awaits = [i for i in items if i["label"] == "await"]
check(len(tries) == 1 and len(awaits) == 1 and tries[0].get("kind") == awaits[0].get("kind") == 14,
      f"completion: try={tries} await={awaits}")

# Semantic tokens: none on the keyword (the grammar colors keywords), one
# on the name after it.
data = request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri}})["data"]
positions = set()
line = ch = 0
for i in range(0, len(data), 5):
    if data[i]:
        line += data[i]
        ch = data[i + 1]
    else:
        ch += data[i + 1]
    positions.add((line, ch, data[i + 2]))
check((row, col, 3) not in positions and not any(p[0] == row and p[1] == col for p in positions),
      "a semantic token on the try keyword")
check((row, col + 4, 4) in positions, "no semantic token on the operand of try")
check((row2, 8, 4) in positions, "no semantic token on the operand of a try statement")

send({"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
while recv().get("id") != 2:
    pass
send({"jsonrpc": "2.0", "method": "exit", "params": None})
proc.stdin.close()
proc.wait(timeout=30)
print("failures=%d" % len(failures))
sys.exit(1 if failures else 0)
