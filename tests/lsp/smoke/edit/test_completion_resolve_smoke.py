"""completionItem/resolve smoke -- Phase 4 Plan 04-02 Task 03 (EDIT-03, D-04).

Validates the lazy-resolve round-trip: the initial CompletionItem
carries only `label`, `kind`, `sortText`, `insertText`, `data`. When the
client sends completionItem/resolve with that `data` handle back, the
server fills `documentation` (markdown) + upgraded `detail`.
"""
from __future__ import annotations

import asyncio
import pathlib

import pytest
from lsprotocol import types

from request_timeout import REQUEST_TIMEOUT_SECONDS, hung


async def initialize_workspace(client, init_params_factory, root):
    params = init_params_factory()
    params.root_uri = root.as_uri()
    params.capabilities.text_document.completion = types.CompletionClientCapabilities(
        completion_item=types.ClientCompletionItemOptions(
            documentation_format=[types.MarkupKind.Markdown],
        ),
    )
    await client.initialize_session(params)


@pytest.mark.asyncio
async def test_resolve_fills_documentation(raw_client, init_params_factory, tmp_path):
    src = "func greet(name: String) {}\nfunc main() {\n    gre\n}\n"
    fp = tmp_path / "resolve #1.iron"
    fp.write_text(src, encoding="utf-8")
    await initialize_workspace(raw_client, init_params_factory, tmp_path)
    uri = fp.as_uri()
    raw_client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=uri, language_id="iron", version=1, text=src,
            ),
        ),
    )
    completion = await asyncio.wait_for(
        raw_client.text_document_completion_async(
            types.CompletionParams(
                text_document=types.TextDocumentIdentifier(uri=uri),
                position=types.Position(line=2, character=7),
            ),
        ),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )
    items = completion.items if hasattr(completion, "items") else (completion or [])
    greet = next((item for item in items if item.label == "greet"), None)
    assert greet is not None
    resolved = await asyncio.wait_for(raw_client.completion_item_resolve_async(greet), timeout=REQUEST_TIMEOUT_SECONDS)
    assert resolved.documentation is not None
    assert "func greet(name: String)" in resolved.documentation.value


@pytest.mark.asyncio
async def test_resolve_tolerates_stale_data(raw_client, init_params_factory, tmp_path):
    """Send completionItem/resolve with a tampered content_hash in the
    `data` handle. The server must return the item without JSON-RPC
    errors (D-04: never errors, returns NULL documentation on stale)."""
    src = "func main() {}\n"
    fp: pathlib.Path = tmp_path / "resolve_stale.iron"
    fp.write_text(src, encoding="utf-8")
    await initialize_workspace(raw_client, init_params_factory, tmp_path)

    item = types.CompletionItem(
        label="main",
        kind=types.CompletionItemKind.Function,
        insert_text="main",
        sort_text="2-00-main",
        filter_text="main",
        data={
            "canonical_path": str(fp.resolve()),
            "name_path": "main",
            "bucket": 2,
            "content_hash": 0,
        },
    )

    send_resolve = getattr(raw_client, "completion_item_resolve_async", None)
    if send_resolve is None:
        pytest.skip("pytest-lsp client missing completion_item_resolve_async")
    # First verify that the handle reaches the indexed declaration.
    fresh = await asyncio.wait_for(send_resolve(item), timeout=REQUEST_TIMEOUT_SECONDS)
    assert fresh.documentation is not None

    item.data["content_hash"] = 0xDEADBEEFCAFEBABE
    try:
        resolved = await asyncio.wait_for(send_resolve(item), timeout=REQUEST_TIMEOUT_SECONDS)
    except asyncio.TimeoutError:
        pytest.fail(hung("completionItem/resolve response to a stale handle"))

    assert resolved is not None, "resolve returned None on stale handle"
    assert resolved.label == "main", "label must survive stale-data resolve"
    assert resolved.documentation is None
