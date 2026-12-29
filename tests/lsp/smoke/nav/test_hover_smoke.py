"""textDocument/hover smoke -- Phase 3 Plan 04 Task 02 (NAV-09, D-04).

Real pytest-lsp e2e.  Drives the in-process ironls binary
end-to-end via pytest-lsp.  Key invariant: the server accepts hover
requests and responds with either None or a Hover object within the
asyncio deadline (earlier phases would have responded MethodNotFound).
"""
from __future__ import annotations

import asyncio

import pytest
from lsprotocol import types

from request_timeout import REQUEST_TIMEOUT_SECONDS, hung


@pytest.mark.asyncio
async def test_hover_on_function(client, tmp_path):
    src = "/// Greet someone.\nfunc greet(name: String) -> String { return name }\n"
    fp = tmp_path / "hover_func.iron"
    fp.write_text(src, encoding="utf-8")
    uri = fp.as_uri()

    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=uri, language_id="iron", version=1, text=src,
            ),
        ),
    )
    try:
        await asyncio.wait_for(
            client.wait_for_notification(types.TEXT_DOCUMENT_PUBLISH_DIAGNOSTICS),
            timeout=REQUEST_TIMEOUT_SECONDS,
        )
    except asyncio.TimeoutError:
        pytest.fail(hung("publishDiagnostics"))

    try:
        result = await asyncio.wait_for(
            client.text_document_hover_async(
                types.HoverParams(
                    text_document=types.TextDocumentIdentifier(uri=uri),
                    position=types.Position(line=1, character=5),
                ),
            ),
            timeout=REQUEST_TIMEOUT_SECONDS,
        )
    except asyncio.TimeoutError:
        pytest.fail(hung("textDocument/hover response"))

    # Accept None (no-hover) or a Hover object.  The server MUST not
    # return MethodNotFound — it's registered.
    assert result is None or hasattr(result, "contents"), (
        f"unexpected hover response shape: {result!r}"
    )


@pytest.mark.asyncio
async def test_hover_on_whitespace_returns_null(client, tmp_path):
    src = "func main() {}\n"
    fp = tmp_path / "hover_ws.iron"
    fp.write_text(src, encoding="utf-8")
    uri = fp.as_uri()

    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=uri, language_id="iron", version=1, text=src,
            ),
        ),
    )
    try:
        await asyncio.wait_for(
            client.wait_for_notification(types.TEXT_DOCUMENT_PUBLISH_DIAGNOSTICS),
            timeout=REQUEST_TIMEOUT_SECONDS,
        )
    except asyncio.TimeoutError:
        pytest.fail(hung("publishDiagnostics"))

    try:
        result = await asyncio.wait_for(
            client.text_document_hover_async(
                types.HoverParams(
                    text_document=types.TextDocumentIdentifier(uri=uri),
                    position=types.Position(line=0, character=50),
                ),
            ),
            timeout=REQUEST_TIMEOUT_SECONDS,
        )
    except asyncio.TimeoutError:
        pytest.fail(hung("textDocument/hover response"))

    # Whitespace cursor must return None.
    assert result is None, f"expected None on whitespace cursor, got {result!r}"


@pytest.mark.asyncio
async def test_hover_on_reflected_field_metadata(client, tmp_path):
    src = ("object Point { val x: Int }\n"
           "func names() {\n"
           "    comptime for f in fields(Point) {\n"
           "        println(f.name)\n"
           "    }\n"
           "}\n")
    fp = tmp_path / "hover_reflection.iron"
    fp.write_text(src, encoding="utf-8")
    uri = fp.as_uri()
    client.text_document_did_open(types.DidOpenTextDocumentParams(
        text_document=types.TextDocumentItem(
            uri=uri, language_id="iron", version=1, text=src)))
    result = await asyncio.wait_for(client.text_document_hover_async(
        types.HoverParams(
            text_document=types.TextDocumentIdentifier(uri=uri),
            position=types.Position(line=3, character=20))), timeout=REQUEST_TIMEOUT_SECONDS)
    assert result is not None
    markdown = (result.contents.value if hasattr(result.contents, "value")
                else str(result.contents))
    assert "field.name: String" in markdown
    assert "compile-time string constant" in markdown


@pytest.mark.asyncio
async def test_hover_on_vector_binding_shows_written_type(client, tmp_path):
    """A vector's type is shown as it is written, `Simd[UInt8, 64]`: there
    is no short name for it (#1729)."""
    src = ("func main() {\n"
           "    val block = Simd[UInt8, 64].splat(3)\n"
           "    val hits = block == 3\n"
           "    println(\"{block[0]} {hits.count()}\")\n"
           "}\n")
    fp = tmp_path / "hover_vector.iron"
    fp.write_text(src, encoding="utf-8")
    uri = fp.as_uri()
    client.text_document_did_open(types.DidOpenTextDocumentParams(
        text_document=types.TextDocumentItem(
            uri=uri, language_id="iron", version=1, text=src)))
    for line, character, want in ((1, 9, "Simd[UInt8, 64]"), (2, 9, "Mask[UInt8, 64]")):
        result = await asyncio.wait_for(client.text_document_hover_async(
            types.HoverParams(
                text_document=types.TextDocumentIdentifier(uri=uri),
                position=types.Position(line=line, character=character))), timeout=REQUEST_TIMEOUT_SECONDS)
        assert result is not None
        markdown = (result.contents.value if hasattr(result.contents, "value")
                    else str(result.contents))
        assert want in markdown
        assert "U8x64" not in markdown and "M8x64" not in markdown


@pytest.mark.asyncio
async def test_hover_on_interpolated_optional(client, tmp_path):
    """`"{xs[0]}"` with an optional element: the checker writes a to_string()
    call on the value inside (#3686), and hover still shows the `T?`."""
    src = ("object T {\n"
           "    val n: Int\n"
           "    readonly func to_string() -> String { return \"T{self.n}\" }\n"
           "}\n"
           "func main() {\n"
           "    val xs: [T?] = [T(2)]\n"
           "    val ys: [T] = [T(2)]\n"
           "    println(\"{xs[0]} {ys[0]}\")\n"
           "}\n")
    fp = tmp_path / "hover_optional.iron"
    fp.write_text(src, encoding="utf-8")
    uri = fp.as_uri()
    client.text_document_did_open(types.DidOpenTextDocumentParams(
        text_document=types.TextDocumentItem(
            uri=uri, language_id="iron", version=1, text=src)))
    for character, want in ((16, "```iron\nT?\n```"), (24, "```iron\nT\n```")):
        result = await asyncio.wait_for(client.text_document_hover_async(
            types.HoverParams(
                text_document=types.TextDocumentIdentifier(uri=uri),
                position=types.Position(line=7, character=character))), timeout=REQUEST_TIMEOUT_SECONDS)
        assert result is not None
        markdown = (result.contents.value if hasattr(result.contents, "value")
                    else str(result.contents))
        assert want in markdown
