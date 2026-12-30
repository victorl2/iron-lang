"""Renaming a private function from another file warns and edits nothing."""
from __future__ import annotations

import pytest
from lsprotocol import types

from request_timeout import must_arrive
from smoke_client_setup import default_init_params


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
@pytest.mark.parametrize("public", [False, True])
@pytest.mark.parametrize("from_call", [True, False])
async def test_rename_cross_module_visibility(raw_client, tmp_path, public, from_call):
    # Both files belong to one package. An unresolved import would let
    # rename return an empty edit without exercising the visibility check.
    root = tmp_path.resolve()
    (root / "iron.toml").write_text('[package]\nname = "vis"\nversion = "0.1.0"\n')
    src = root / "src"
    src.mkdir()
    decl = src / "a.iron"
    use = src / "b.iron"
    definition = ("pub " if public else "") + "func target() -> Int { return 2 }\n"
    decl.write_text(definition)
    call = "func main() -> Int { return target() }\n"
    use.write_text(call)

    client = raw_client
    params = default_init_params()
    params.root_uri = root.as_uri()
    params.workspace_folders = [types.WorkspaceFolder(uri=root.as_uri(), name="vis")]
    await client.initialize_session(params)
    for path in (decl, use):
        client.text_document_did_open(types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=path.as_uri(), language_id="iron", version=1, text=path.read_text(),
            ),
        ))
    doc = types.TextDocumentIdentifier(uri=use.as_uri())
    report = await must_arrive(
        client.text_document_diagnostic_async(types.DocumentDiagnosticParams(text_document=doc)),
        "diagnostics for the call",
    )
    if public:
        assert not report.items, report
    else:
        assert any(d.code == "E0320" and "target" in d.message for d in report.items), report
    if not from_call:
        doc = types.TextDocumentIdentifier(uri=decl.as_uri())
    text = call if from_call else definition

    seen_before = len(client.messages)
    result = await must_arrive(
        client.text_document_rename_async(types.RenameParams(
            text_document=doc,
            position=types.Position(line=0, character=text.index("target")),
            new_name="renamed_target",
        )),
        "rename response",
    )

    # The server sends the showMessage while it handles the rename, before
    # the response, and its output is read in order: a showMessage for this
    # rename is in client.messages by now or it was never sent. No wait is
    # needed, and the outcome does not depend on how fast the machine is.
    shown = client.messages[seen_before:]
    if public:
        assert not shown
        assert _count_edits(result) == 2, result
        return
    assert shown, f"missing window/showMessage for private rename, got {result!r}"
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
