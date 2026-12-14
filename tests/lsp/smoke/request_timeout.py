"""Shared timeout policy for LSP smoke requests.

A timeout in these tests exists only to catch a hang. Every wait for
something ironls must do (answer a request, publish diagnostics after an
open or a change, exit after shutdown) uses REQUEST_TIMEOUT_SECONDS, which
is far beyond what a machine many times slower than usual needs, so that
no test passes or fails by how fast the machine is. When such a wait does
expire, the failure says "hung" so that it reads differently from a wrong
result.
"""
from __future__ import annotations

import asyncio

import pytest

REQUEST_TIMEOUT_SECONDS = 120.0


def hung(what: str) -> str:
    """The failure message for a wait that expired."""
    return f"hung: ironls sent no {what} within {REQUEST_TIMEOUT_SECONDS:g} s"


async def must_arrive(awaitable, what: str):
    """Await something ironls must do; fail with a "hung" message when it
    does not happen within REQUEST_TIMEOUT_SECONDS.

    The awaitable starts running in the caller's event-loop tick, so
    `must_arrive(client.wait_for_notification(...), ...)` registers the
    wait before any other message is read, as asyncio.wait_for does.
    """
    try:
        return await asyncio.wait_for(awaitable, timeout=REQUEST_TIMEOUT_SECONDS)
    except asyncio.TimeoutError:
        pytest.fail(hung(what))
