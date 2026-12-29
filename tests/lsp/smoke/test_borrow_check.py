"""The borrow checker in the editor: its diagnostics carry the second
location as related information, hover on a function shows its stamp and
summary, and the `//iron:` hints complete."""
from __future__ import annotations

import asyncio
import pytest
from lsprotocol import types

from request_timeout import REQUEST_TIMEOUT_SECONDS

_USE_AFTER_FREE = (
    "object Buffer {\n"
    "    val id: Int\n"
    "}\n"
    "\n"
    "//iron:borrow\n"
    "func main() {\n"
    "    val buf = heap Buffer(99)\n"
    "    free buf\n"
    "    println(\"{buf.id}\")\n"
    "}\n"
)

_STAMPS = (
    "extern func getenv(name: String) -> String\n"
    "\n"
    "func plain() -> Int {\n"
    "    return 1\n"
    "}\n"
    "\n"
    "//iron:noborrow\n"
    "func vouched() -> String {\n"
    "    return getenv(\"HOME\")\n"
    "}\n"
    "\n"
    "func raw() -> String {\n"
    "    return getenv(\"HOME\")\n"
    "}\n"
    "\n"
    "func first(p: *Int) -> *Int {\n"
    "    return p\n"
    "}\n"
    "\n"
    "func main() {\n"
    "    println(\"{plain()} {vouched().len()} {raw().len()}\")\n"
    "}\n"
)


def _borrow_errors(client, uri):
    """The last three digits of the borrow errors (E0374 to E0381)."""
    codes = [str(d.code)[-3:] for d in client.diagnostics.get(uri, [])]
    return sorted(c for c in codes if "374" <= c <= "381")


async def _open(client, uri, text):
    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=uri, language_id="iron", version=1, text=text,
            ),
        ),
    )
    await asyncio.wait_for(
        client.wait_for_notification(types.TEXT_DOCUMENT_PUBLISH_DIAGNOSTICS),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )


async def _hover(client, uri, line, character):
    res = await asyncio.wait_for(
        client.text_document_hover_async(
            types.HoverParams(
                text_document=types.TextDocumentIdentifier(uri=uri),
                position=types.Position(line=line, character=character),
            ),
        ),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )
    assert res is not None, f"no hover at {line}:{character}"
    contents = res.contents
    return contents.value if hasattr(contents, "value") else str(contents)


async def _complete(client, uri, line, character):
    res = await asyncio.wait_for(
        client.text_document_completion_async(
            types.CompletionParams(
                text_document=types.TextDocumentIdentifier(uri=uri),
                position=types.Position(line=line, character=character),
            ),
        ),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )
    items = res.items if hasattr(res, "items") else (res or [])
    return [i.label for i in items]


@pytest.mark.asyncio
async def test_freed_here_is_related_information(client, tmp_path):
    uri = (tmp_path / "use_after_free.iron").as_uri()
    await _open(client, uri, _USE_AFTER_FREE)
    diags = [d for d in client.diagnostics.get(uri, []) if str(d.code).endswith("375")]
    assert len(diags) == 1, f"expected one E0375, got {client.diagnostics.get(uri, [])!r}"
    d = diags[0]
    assert "`buf` is used after it was freed" in d.message, d.message
    # the use, on line 9
    assert d.range.start.line == 8, d.range
    rel = [r for r in (d.related_information or []) if "freed here" in r.message]
    assert rel, d.related_information
    # `free buf`, on line 8, in the same document
    assert rel[0].location.uri == uri, rel[0].location
    assert rel[0].location.range.start.line == 7, rel[0].location.range


@pytest.mark.asyncio
async def test_hover_shows_stamp_and_summary(client, tmp_path):
    uri = (tmp_path / "stamps.iron").as_uri()
    await _open(client, uri, _STAMPS)
    # `raw` calls C and is not vouched for: the one error of the default mode
    assert _borrow_errors(client, uri) == ["374"], client.diagnostics.get(uri, [])

    foreign = await _hover(client, uri, 0, 14)      # getenv
    assert "borrow check: foreign" in foreign, foreign
    # a user extern declares no summary (#1132): the default is not shown
    assert "summary:" not in foreign, foreign

    plain = await _hover(client, uri, 2, 6)         # plain
    assert "borrow check: verified" in plain, plain
    assert "summary:" not in plain, plain

    vouched = await _hover(client, uri, 7, 6)       # vouched
    assert "borrow check: vouched" in vouched, vouched

    raw = await _hover(client, uri, 11, 6)          # raw: calls C directly
    assert "borrow check: unverified" in raw, raw

    # an inferred summary is shown
    first = await _hover(client, uri, 15, 6)        # first
    assert "summary: p>result" in first, first

    # a call shows the callee's stamp too
    call = await _hover(client, uri, 20, 16)        # plain() in main
    assert "borrow check: verified" in call, call


@pytest.mark.asyncio
async def test_hints_complete(client, tmp_path):
    text = "//iron:\nfunc main() {}\n"
    uri = (tmp_path / "hints.iron").as_uri()
    await _open(client, uri, text)
    labels = await _complete(client, uri, 0, 7)
    for name in ("borrow", "noborrow", "inline"):
        assert name in labels, labels
    # only the standard library declares a summary (#1132)
    assert "summary " not in labels, labels

    text2 = "//iron:nob\nfunc main() {}\n"
    uri2 = (tmp_path / "hints_prefix.iron").as_uri()
    await _open(client, uri2, text2)
    assert await _complete(client, uri2, 0, 10) == ["noborrow"]


_LIVE = (
    "object P {\n"
    "    val hp: Int\n"
    "}\n"
    "\n"
    "func pick(a: *P, b: *P) -> *P {\n"
    "    if a.hp > b.hp {\n"
    "        return a\n"
    "    }\n"
    "    return b\n"
    "}\n"
    "\n"
    "//iron:borrow\n"
    "func main() {\n"
    "    val base = P(1)\n"
    "    val other = P(9)\n"
    "    val best = pick(base, other)\n"
    "    println(\"{best.hp}\")\n"
    "}\n"
)


async def _command(client, command, arguments):
    return await asyncio.wait_for(
        client.workspace_execute_command_async(
            types.ExecuteCommandParams(command=command, arguments=arguments),
        ),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )


@pytest.mark.asyncio
async def test_hover_on_error_shows_loan_path(client, tmp_path):
    uri = (tmp_path / "use_after_free_hover.iron").as_uri()
    await _open(client, uri, _USE_AFTER_FREE)
    text = await _hover(client, uri, 8, 15)          # `buf` in `{buf.id}`
    assert "E0375" in text, text
    assert "Loan path:" in text, text
    assert "end, line 8" in text, text


@pytest.mark.asyncio
async def test_borrow_why_command(client, tmp_path):
    uri = (tmp_path / "live.iron").as_uri()
    await _open(client, uri, _LIVE)
    # after `val best = pick(base, other)`, line 16 (0-based 15)
    res = await _command(client, "iron.borrowWhy", [uri, 15, 4])
    assert res is not None
    res = res if isinstance(res, dict) else vars(res)
    assert res["function"] == "main", res
    loans = {l["name"]: l for l in res["loans"]}
    assert "best" in loans, res
    best = loans["best"]
    assert best["live"] == "use" and best["live_at"]["line"] == 17, best
    assert {o["name"] for o in best["origins"]} == {"base", "other"}, best
    assert best["through"]["callee"] == "pick", best

    summary = await _command(client, "iron.borrowWhySummary", [uri, "pick"])
    summary = summary if isinstance(summary, dict) else vars(summary)
    assert summary["summary"] == "a>result, b>result", summary
    lines = sorted(i["at"]["line"] for i in summary["items"])
    assert lines == [7, 9], summary


_PLACES = (
    "object P {\n"
    "    val hp: Int\n"
    "}\n"
    "\n"
    "object Holder {\n"
    "    var p: ?*P\n"
    "    init() {\n"
    "        self.p = null\n"
    "    }\n"
    "}\n"
    "\n"
    "func keep(h: *Holder, a: *P) -> Int {\n"
    "    h.p = a\n"
    "    return 1\n"
    "}\n"
    "\n"
    "func peek(a: *P) -> Int {\n"
    "    return a.hp\n"
    "}\n"
    "\n"
    "//iron:borrow\n"
    "func main() {\n"
    "    val a = P(1)\n"
    "    var h = Holder()\n"
    "    val n = peek(a) + keep(h, a)\n"
    "    println(\"{n} {h.p != null}\")\n"
    "}\n"
)


@pytest.mark.asyncio
async def test_borrow_why_command_column_and_field(client, tmp_path):
    uri = (tmp_path / "places.iron").as_uri()
    await _open(client, uri, _PLACES)

    def names(res):
        res = res if isinstance(res, dict) else vars(res)
        return {l["name"]: l for l in res["loans"]}

    # 0-based line 24: `    val n = peek(a) + keep(h, a)`; `peek` is at
    # character 12, `keep` at 22. After `peek(a)` nothing holds `a` yet;
    # after `keep(h, a)` the field `h.p` does.
    before = names(await _command(client, "iron.borrowWhy", [uri, 24, 12]))
    assert "h.p" not in before, before
    after = names(await _command(client, "iron.borrowWhy", [uri, 24, 22]))
    assert "h.p" in after, after
    hp = after["h.p"]
    assert hp["carrier"] == "field" and hp["whole"] is False, hp
    assert hp["through"]["callee"] == "keep", hp
    assert [o["name"] for o in hp["origins"]] == ["a"], hp


@pytest.mark.asyncio
@pytest.mark.parametrize("manifest, vendored, wanted", [
    (None, None, ["375"]),                  # no package: the default, on
    ("", None, ["375"]),
    ('borrow_check = "on"', None, ["375"]),
    ('borrow_check = "strict"', None, ["375"]),
    ('borrow_check = "off"', None, []),
    # vendored code takes the mode of its own manifest only
    ("", "", []),
    ('borrow_check = "strict"', "", []),
    ('borrow_check = "off"', 'borrow_check = "on"', ["375"]),
])
async def test_the_mode_is_the_one_of_the_build(client, tmp_path, manifest, vendored, wanted):
    """What `iron check` with no flag reports is what the editor shows (#3252)."""
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    head = '[package]\nname = "pkg"\nversion = "0.1.0"\n'
    if manifest is not None:
        (root / "iron.toml").write_text(head + manifest + "\n")
    text = _USE_AFTER_FREE.replace("//iron:borrow\n", "")
    path = root / "src" / "main.iron"
    if vendored is not None:
        path.write_text("func main() {}\n")
        path = root / "vendor" / "own" / "src" / "lib.iron"
        path.parent.mkdir(parents=True)
        (root / "vendor" / "own" / "iron.toml").write_text(
            head.replace("pkg", "own") + 'type = "lib"\n' + vendored + "\n")
        text = text.replace("func main()", "pub func own_main()")
    path.write_text(text)
    await _open(client, path.as_uri(), text)
    assert _borrow_errors(client, path.as_uri()) == wanted, client.diagnostics.get(path.as_uri(), [])
