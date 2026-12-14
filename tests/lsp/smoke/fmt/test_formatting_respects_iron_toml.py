"""FMT-05 smoke -- iron.toml [fmt] indent_width is honored by the LSP.

A workspace whose iron.toml sets indent_width=2 (the default is 4) should produce a
4-space indent in the formatted output, overriding the default (2).
Drives a fresh LanguageClient rooted at the tmp workspace so the
initialize handshake picks up the iron.toml via workspace_root.
"""
from __future__ import annotations

import asyncio
import os
import pathlib

import pytest
from lsprotocol import types
from pytest_lsp import ClientServerConfig

from request_timeout import REQUEST_TIMEOUT_SECONDS, hung


def _install_feature_stubs(lsp_client) -> None:
    # Newer pygls (>= 2.1) pre-registers some of these
    # (workspace/diagnostic/refresh); skip already-registered
    # features -- the built-in handler serves the same purpose.
    for _feat in ("client/registerCapability",
                  "client/unregisterCapability",
                  "workspace/diagnostic/refresh"):
        try:
            lsp_client.feature(_feat)(lambda _params: None)
        except Exception:
            pass


async def _force_stop(lsp_client) -> None:
    server = getattr(lsp_client, "_server", None)
    if server is not None and server.returncode is None:
        try:
            server.terminate()
        except ProcessLookupError:
            pass
        try:
            await asyncio.wait_for(server.wait(), timeout=2.0)
        except (asyncio.TimeoutError, Exception):
            try:
                server.kill()
                await server.wait()
            except Exception:  # noqa: BLE001
                pass
    try:
        await asyncio.wait_for(lsp_client.stop(), timeout=3.0)
    except Exception:  # noqa: BLE001
        pass


@pytest.mark.asyncio
async def test_formatting_respects_indent_width(
    lsp_binary,
    iron_toml_workspace,
    clean_iron_source,
    init_params_factory,
):
    ws_root: pathlib.Path = iron_toml_workspace("[fmt]\nindent_width = 2\n")
    iron_file = ws_root / "x.iron"
    iron_file.write_text(clean_iron_source, encoding="utf-8")

    config = ClientServerConfig(server_command=[lsp_binary])
    lsp_client = await config.start()
    _install_feature_stubs(lsp_client)

    try:
        init = init_params_factory()
        init.root_uri = ws_root.as_uri()
        init.workspace_folders = [
            types.WorkspaceFolder(uri=ws_root.as_uri(), name="ws"),
        ]
        init.process_id = os.getpid()
        await lsp_client.initialize_session(init)

        lsp_client.text_document_did_open(
            types.DidOpenTextDocumentParams(
                text_document=types.TextDocumentItem(
                    uri=iron_file.as_uri(),
                    language_id="iron",
                    version=1,
                    text=clean_iron_source,
                ),
            ),
        )
        try:
            await asyncio.wait_for(
                lsp_client.wait_for_notification(
                    types.TEXT_DOCUMENT_PUBLISH_DIAGNOSTICS,
                ),
                timeout=REQUEST_TIMEOUT_SECONDS,
            )
        except asyncio.TimeoutError:
            pytest.fail(hung("publishDiagnostics"))

        edits = await asyncio.wait_for(
            lsp_client.text_document_formatting_async(
                types.DocumentFormattingParams(
                    text_document=types.TextDocumentIdentifier(
                        uri=iron_file.as_uri(),
                    ),
                    options=types.FormattingOptions(
                        tab_size=4, insert_spaces=True,
                    ),
                ),
            ),
            timeout=REQUEST_TIMEOUT_SECONDS,
        )

        assert isinstance(edits, (list, tuple))
        assert len(edits) == 1, f"expected 1 TextEdit, got {edits!r}"
        body = edits[0].new_text
        # 2-space indent on the body line (the override), not the default 4.
        assert "\n  val" in body and "\n    val" not in body, (
            f"expected 2-space indent before val, got newText={body!r}"
        )
    finally:
        try:
            await asyncio.wait_for(lsp_client.shutdown_session(), timeout=2.0)
        except Exception:  # noqa: BLE001
            pass
        try:
            await asyncio.wait_for(lsp_client.stop(), timeout=3.0)
        except Exception:  # noqa: BLE001
            await _force_stop(lsp_client)
