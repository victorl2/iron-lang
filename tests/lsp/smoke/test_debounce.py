"""Smoke: rapid didChange notifications end in diagnostics for the newest
version (CORE-16).

The mailbox coalesces COMPILE messages and the worker debounces with a
150 ms idle window: an edit that arrives inside the window restarts it,
and only the newest version is compiled. After a burst of edits the
server must therefore publish diagnostics for the newest version, and
must never publish an older version after a newer one.

How many publishes the burst produces depends on the machine: a server
that is starved between two edits for longer than the window compiles
the version it has. So the count is asserted only when this run measured
that the server took the whole burst in well under the window.
"""
from __future__ import annotations

import asyncio
import re

import pytest
from lsprotocol import types

from request_timeout import must_arrive


# src/lsp/workers/ast_worker.c, ILSP_DEBOUNCE_MS.
_DEBOUNCE_S = 0.150
_FIRST, _LAST = 1, 6


def _source(version: int) -> str:
    # The diagnostic names the identifier, which tells which version of
    # the text a publish was computed from.
    return f"func main() {{\n    val x: Int = undefined_v{version}\n}}\n"


@pytest.mark.asyncio
async def test_debounce_coalesces_rapid_edits(client, tmp_path):
    uri = (tmp_path / "burst.iron").as_uri()

    # Track every publishDiagnostics notification to this URI: wrap the
    # diagnostics dict with a recording proxy. Unlike a wait for the next
    # notification, this misses no publish.
    published: list[int] = []
    last_published = asyncio.Event()

    class _Recorder(dict):
        def __setitem__(self, k, v):
            if k == uri:
                found = re.search(r"undefined_v(\d+)",
                                  " ".join(d.message for d in v))
                assert found, f"publish names no version: {v!r}"
                published.append(int(found.group(1)))
                if published[-1] == _LAST:
                    last_published.set()
            super().__setitem__(k, v)

    client.diagnostics = _Recorder(client.diagnostics)

    # Open, then fire 5 didChange with nothing awaited in between: the
    # six messages are written back to back.
    loop = asyncio.get_running_loop()
    burst_started = loop.time()
    client.text_document_did_open(
        types.DidOpenTextDocumentParams(
            text_document=types.TextDocumentItem(
                uri=uri, language_id="iron", version=_FIRST,
                text=_source(_FIRST),
            ),
        ),
    )
    for v in range(_FIRST + 1, _LAST + 1):
        client.text_document_did_change(
            types.DidChangeTextDocumentParams(
                text_document=types.VersionedTextDocumentIdentifier(
                    uri=uri, version=v),
                content_changes=[
                    types.TextDocumentContentChangeWholeDocument(
                        text=_source(v)),
                ],
            ),
        )

    # The server handles its input in order, so when this answer arrives
    # it has taken all six messages: the time until then bounds from above
    # the time between the first and the last edit reaching the worker.
    await must_arrive(
        client.text_document_folding_range_async(
            types.FoldingRangeParams(
                text_document=types.TextDocumentIdentifier(uri=uri)),
        ),
        "textDocument/foldingRange response",
    )
    burst_s = loop.time() - burst_started

    await must_arrive(last_published.wait(),
                      f"publishDiagnostics for version {_LAST}")

    # The worker answers a pull after the compile it is running, so a
    # publish from a compile that was still running is recorded by the
    # time the answer arrives.
    await must_arrive(
        client.text_document_diagnostic_async(
            types.DocumentDiagnosticParams(
                text_document=types.TextDocumentIdentifier(uri=uri)),
        ),
        "textDocument/diagnostic response",
    )

    # These hold for every schedule: the newest version is published, it
    # is the last one, and no version is published twice or after a newer
    # one.
    assert published[-1] == _LAST, published
    assert published == sorted(set(published)), (
        f"a stale version was published: {published}")

    # Coalescing: when the whole burst reached the worker in well under
    # the debounce window, the window never expired between two edits, so
    # exactly one compile ran. On a machine too slow for that the count
    # says nothing and is not checked.
    if burst_s < _DEBOUNCE_S / 3:
        assert published == [_LAST], (
            f"burst took {burst_s * 1000:.0f} ms, well inside the "
            f"{_DEBOUNCE_S * 1000:.0f} ms window, yet the server published "
            f"{published}")
