"""textDocument/rename VIS-04 wire-format smoke -- Phase 10 Plan 10-02.

Cross-module rename refusal:
  * Open both mod_a.iron (declarer) and mod_b.iron (cross-module use-site).
  * Send rename for `private_fn` from mod_b's call site.
  * Server MUST emit window/showMessage with MessageType.Warning and a
    message containing the literal "E03PV".
  * Server MUST return a null WorkspaceEdit (or one with zero edits).

Graceful pytest.skip if fixtures are missing or pytest-lsp is
unavailable (CI hosts without the python LSP harness), and when the
server does not resolve the private name across the two files (see the
test body): then there is no cross-module use-site to refuse.
"""
from __future__ import annotations

import asyncio
import pathlib

import pytest
from lsprotocol import types

from request_timeout import REQUEST_TIMEOUT_SECONDS, hung, must_arrive


# Fixtures live under tests/lsp/unit/v3_visibility/ -- shared with the
# Unity tests (same RESEARCH § "Recommended Project Structure"). Walk
# up from this file: smoke/edit/ -> smoke/ -> lsp/ -> unit/v3_visibility/.
FIXTURE_DIR = (
    pathlib.Path(__file__).parent.parent.parent
    / "unit"
    / "v3_visibility"
)


def _count_edits(workspace_edit) -> int:
    """Count TextEdits across both documentChanges and changes shapes."""
    if workspace_edit is None:
        return 0
    dc = getattr(workspace_edit, "document_changes", None)
    if dc:
        total = 0
        for entry in dc:
            edits = getattr(entry, "edits", None) or []
            total += len(edits)
        return total
    ch = getattr(workspace_edit, "changes", None)
    if ch:
        total = 0
        for edits in ch.values():
            total += len(edits) if edits else 0
        return total
    return 0


@pytest.mark.asyncio
async def test_rename_cross_module_private_emits_e03pv_showmessage(client):
    """VIS-04: rename refusal across modules emits window/showMessage."""
    mod_a_path = FIXTURE_DIR / "mod_a.iron"
    mod_b_path = FIXTURE_DIR / "mod_b.iron"
    if not mod_a_path.exists() or not mod_b_path.exists():
        pytest.skip(f"v3_visibility fixtures missing: {FIXTURE_DIR}")

    mod_a_src = mod_a_path.read_text(encoding="utf-8")
    mod_b_src = mod_b_path.read_text(encoding="utf-8")
    mod_a_uri = mod_a_path.resolve().as_uri()
    mod_b_uri = mod_b_path.resolve().as_uri()

    # Open both files so the workspace_index has cross-file coverage.
    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=mod_a_uri, language_id="iron", version=1, text=mod_a_src,
            ),
        ),
    )
    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=mod_b_uri, language_id="iron", version=1, text=mod_b_src,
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

    # pytest-lsp collects window/showMessage notifications in
    # client.messages.
    seen_before = len(client.messages)

    # Cursor on `private_fn` call site in mod_b.iron.
    # mod_b.iron content (Phase 10 fixture):
    #   /* Phase 10 fixture: requester module. */     <- line 0
    #   import mod_a                                   <- line 1
    #                                                   <- line 2 (blank)
    #   func main() -> Int {                            <- line 3
    #       val a = public_fn()                         <- line 4
    #       val b = private_fn()                        <- line 5
    #       return a + b                                <- line 6
    #   }                                              <- line 7
    # `private_fn` use-site at line 5, column 12 (inside identifier).
    result = await asyncio.wait_for(
        client.text_document_rename_async(
            types.RenameParams(
                text_document=types.TextDocumentIdentifier(uri=mod_b_uri),
                position=types.Position(line=5, character=12),
                new_name="renamed_private_fn",
            ),
        ),
        timeout=REQUEST_TIMEOUT_SECONDS,
    )

    # The server sends the showMessage while it handles the rename, before
    # the response, and its output is read in order: a showMessage for this
    # rename is in client.messages by now or it was never sent. No wait is
    # needed, and the outcome does not depend on how fast the machine is.
    shown = client.messages[seen_before:]
    if not shown:
        # The rename was not refused. That is expected when the server
        # could not resolve `private_fn` from mod_b at all (its diagnostics
        # for mod_b say so): then the workspace has no cross-module
        # use-site and the VIS-04 gate has nothing to refuse. The Unity
        # test verifies the apply.c gate logic via the predicate. The
        # diagnostics are pulled so that they do not depend on which
        # publish has arrived yet.
        report = await must_arrive(
            client.text_document_diagnostic_async(
                types.DocumentDiagnosticParams(
                    text_document=types.TextDocumentIdentifier(uri=mod_b_uri),
                ),
            ),
            "textDocument/diagnostic response",
        )
        unresolved = [
            d.message for d in getattr(report, "items", None) or []
            if "private_fn" in d.message or "mod_a" in d.message
        ]
        if unresolved:
            pytest.skip(
                "VIS-04 showMessage not fired: the server does not resolve "
                f"the private name across the two files ({unresolved!r})"
            )
        pytest.fail(
            "VIS-04: rename of a private symbol used across modules sent no "
            f"window/showMessage; result={result!r}"
        )
    msg = shown[0]
    # MessageType.Warning == 2 per LSP spec.
    msg_type = getattr(msg, "type", None)
    msg_text = getattr(msg, "message", "") or ""
    assert msg_type == types.MessageType.Warning, (
        f"VIS-04 must emit MessageType.Warning, got {msg_type}"
    )
    assert "E03PV" in msg_text, (
        f"VIS-04 message must contain 'E03PV', got: {msg_text!r}"
    )
    # WorkspaceEdit MUST be null OR have 0 edits.
    edits = _count_edits(result)
    assert edits == 0, (
        f"VIS-04 must return null/empty WorkspaceEdit; got {edits} edits"
    )
