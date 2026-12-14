"""Smoke: JSON-line log lands under $XDG_STATE_HOME (CORE-21).

Spawn ironls directly with asyncio.create_subprocess_exec (no
pytest-lsp fixture -- we only need the binary to run long enough to
open its log file, and we don't want pytest-lsp's teardown paths to
interfere with the explicit subprocess lifecycle). Verify the log
file exists under $XDG_STATE_HOME/iron-lsp/server-<pid>.log and that
at least the "startup" event is present.
"""
from __future__ import annotations

import asyncio
import json
import os
import pathlib
import pytest

from request_timeout import REQUEST_TIMEOUT_SECONDS


@pytest.mark.asyncio
async def test_log_file_lands_under_xdg(lsp_binary, tmp_path):
    xdg = tmp_path / "state"
    env = {
        **os.environ,
        "XDG_STATE_HOME": str(xdg),
        "IRONLS_LOG": "INFO",
    }

    proc = await asyncio.create_subprocess_exec(
        lsp_binary, "--log-level=INFO",
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
        env=env,
    )
    server_pid = proc.pid
    assert server_pid is not None

    # Close stdin -> reader hits EOF -> main.c drains + closes log
    # sink. main.c opens the log and emits the startup line before it
    # starts reading stdin, so the line is in the file once the process
    # has exited, however early stdin closed.
    proc.stdin.close()
    try:
        await asyncio.wait_for(proc.wait(), timeout=REQUEST_TIMEOUT_SECONDS)
    except asyncio.TimeoutError:
        proc.kill()
        await proc.wait()
        pytest.fail("hung: ironls did not exit within "
                    f"{REQUEST_TIMEOUT_SECONDS:g} s of stdin close")

    # The file must exist under $XDG_STATE_HOME/iron-lsp/server-<pid>.log.
    log_path = xdg / "iron-lsp" / f"server-{server_pid}.log"
    assert log_path.exists(), f"expected log at {log_path}"
    assert log_path.stat().st_size > 0

    lines = log_path.read_text(encoding="utf-8").splitlines()
    assert len(lines) >= 1, "log file was empty"

    # Every line is a JSON object with {ts,pid,lvl,event,msg}.
    events = []
    for line in lines:
        obj = json.loads(line)
        for key in ("ts", "pid", "lvl", "event", "msg"):
            assert key in obj, f"missing key {key!r} in log line {line!r}"
        events.append(obj["event"])

    # The "startup" event must appear (emitted by main.c).
    assert "startup" in events, f"no 'startup' event; saw {events!r}"
