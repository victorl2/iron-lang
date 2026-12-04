"""LSP initialization shared by the smoke fixtures and custom clients."""
from __future__ import annotations

import os

from lsprotocol import types
from pytest_lsp import LanguageClient


def default_init_params() -> types.InitializeParams:
    """The canonical initialize params used by every smoke test.

    Advertising positionEncodings=[utf-8, utf-16] exercises the
    Plan 03 negotiation path; the server picks utf-8 and every other
    test assumes that. Tests that need a different negotiation use
    raw_client and call initialize_session themselves.
    """
    return types.InitializeParams(
        process_id=os.getpid(),
        capabilities=types.ClientCapabilities(
            general=types.GeneralClientCapabilities(
                position_encodings=[
                    types.PositionEncodingKind.Utf8,
                    types.PositionEncodingKind.Utf16,
                ],
            ),
            text_document=types.TextDocumentClientCapabilities(
                # Push only: no `diagnostic` capability, so the server
                # publishes diagnostics (it pushes nothing to a client
                # that pulls, #360; test_pull_push_exclusive.py covers
                # pull clients).
                publish_diagnostics=types.PublishDiagnosticsClientCapabilities(),
                synchronization=types.TextDocumentSyncClientCapabilities(
                    dynamic_registration=False,
                    will_save=False,
                    will_save_wait_until=False,
                    did_save=True,
                ),
            ),
            workspace=types.WorkspaceClientCapabilities(
                did_change_watched_files=types.DidChangeWatchedFilesClientCapabilities(
                    dynamic_registration=True,
                ),
            ),
        ),
        client_info=types.ClientInfo(name="pytest-lsp-smoke", version="1.0"),
        root_uri=None,
        workspace_folders=None,
    )


def _install_feature(client: LanguageClient, name: str, handler) -> None:
    """Register a client feature, tolerating pygls versions that already
    pre-register it. pygls >= 2.1 ships built-in handlers for some
    server->client requests (e.g. workspace/diagnostic/refresh) and raises
    ValidationError('Feature is already registered') on re-registration —
    which previously crashed every smoke fixture at session start. An
    already-present handler serves the same purpose as our no-op responder,
    so skipping is correct."""
    try:
        client.feature(name)(handler)
    except Exception:
        pass  # already registered by this pygls version — keep the built-in


def install_register_capability_handler(client: LanguageClient) -> None:
    """The server emits `client/registerCapability` immediately after
    `initialized` to subscribe to workspace/didChangeWatchedFiles. The
    pytest-lsp default `make_test_lsp_client()` doesn't register a
    handler for it, so pygls raises MethodNotFound and corrupts the
    initialize future. Register a no-op responder per LSP 3.17 spec
    ({"result": null})."""
    def _on_register_capability(_c: LanguageClient, _params):
        return None

    def _on_unregister_capability(_c: LanguageClient, _params):
        return None

    # Phase 3 Plan 06 (NAV-13, D-12): the server may emit
    # `workspace/diagnostic/refresh` (a server->client request) on
    # watched-file invalidation of non-open files. Respond with null so
    # pygls doesn't raise MethodNotFound and corrupt the test future.
    def _on_workspace_diagnostic_refresh(_c: LanguageClient, _params):
        return None

    _install_feature(client, "client/registerCapability", _on_register_capability)
    _install_feature(client, "client/unregisterCapability", _on_unregister_capability)
    _install_feature(client, "workspace/diagnostic/refresh",
                     _on_workspace_diagnostic_refresh)
