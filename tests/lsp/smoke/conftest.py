"""pytest-lsp fixtures for Iron LSP end-to-end smoke tests.

Every `test_*.py` in this directory consumes the `client` fixture,
which spawns a fresh `ironls` subprocess, performs the LSP initialize
handshake, yields the LanguageClient, then drives shutdown + exit on
teardown. The binary path is supplied via the `--lsp-binary` pytest
option (set by `tests/lsp/smoke/CMakeLists.txt`).

Fixtures:

    lsp_binary  -- absolute path to ironls. Session-scoped.
    client      -- pytest_lsp.LanguageClient connected to ironls via
                   stdio and through the initialize + initialized
                   handshake. Function-scoped so every test starts
                   with a fresh process.
    raw_client  -- pytest_lsp.LanguageClient connected to ironls but
                   NOT initialized. Tests that assert pre-init
                   behavior (-32002) use this.

The fixtures intentionally live in one conftest rather than
per-test so the init parameters stay consistent with the
smoke/parity contract.
"""
from __future__ import annotations

import asyncio
import os
import pathlib

import pytest
import pytest_asyncio
from pytest_lsp import ClientServerConfig

from request_timeout import REQUEST_TIMEOUT_SECONDS
from smoke_client_setup import default_init_params, install_register_capability_handler


FIXTURE_DIR = pathlib.Path(__file__).parent.parent / "fixtures"


def pytest_addoption(parser):
    parser.addoption(
        "--lsp-binary",
        action="store",
        default=None,
        help="Absolute path to the ironls binary under test.",
    )


@pytest.hookimpl(hookwrapper=True)
def pytest_pyfunc_call(pyfuncitem):
    """A wait that expired is a hang, not a wrong result: report it so.

    The waits of these tests are hang guards (see request_timeout.py). A
    test that lets one expire without its own message fails here with
    "hung" instead of a bare TimeoutError.
    """
    outcome = yield
    excinfo = outcome.excinfo
    if excinfo is not None and isinstance(excinfo[1], asyncio.TimeoutError):
        try:
            pytest.fail(
                "hung: a wait on ironls timed out (the limit for a wait "
                f"that must complete is {REQUEST_TIMEOUT_SECONDS:g} s)")
        except pytest.fail.Exception as failure:
            failure.__cause__ = excinfo[1]
            outcome.force_exception(failure)


@pytest.fixture(scope="session")
def lsp_binary(request) -> str:
    path = request.config.getoption("--lsp-binary")
    if not path:
        pytest.skip("--lsp-binary not provided")
    if not os.path.isfile(path) or not os.access(path, os.X_OK):
        pytest.fail(f"ironls binary not executable: {path}")
    return os.path.abspath(path)


@pytest_asyncio.fixture
async def client(lsp_binary):
    """Client that has completed initialize + initialized handshake."""
    config = ClientServerConfig(server_command=[lsp_binary])
    lsp_client = await config.start()
    install_register_capability_handler(lsp_client)
    try:
        await lsp_client.initialize_session(default_init_params())
        yield lsp_client
    finally:
        try:
            await asyncio.wait_for(
                lsp_client.shutdown_session(), timeout=2.0)
        except Exception:
            pass
        try:
            await asyncio.wait_for(lsp_client.stop(), timeout=3.0)
        except Exception:
            await _force_stop(lsp_client)


async def _force_stop(lsp_client) -> None:
    """Force-terminate the LSP subprocess if it's still alive, then
    drive the pygls stop sequence. We use this in teardown instead of
    `await lsp_client.stop()` alone because pygls's stop waits for the
    subprocess to exit -- which on tests that don't drive the LSP
    `exit` notification leaves us hung forever.
    """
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
            except Exception:
                pass
    try:
        await asyncio.wait_for(lsp_client.stop(), timeout=3.0)
    except Exception:
        pass


@pytest_asyncio.fixture
async def raw_client(lsp_binary):
    """Client connected but NOT initialized. Used by lifecycle tests."""
    config = ClientServerConfig(server_command=[lsp_binary])
    lsp_client = await config.start()
    install_register_capability_handler(lsp_client)
    try:
        yield lsp_client
    finally:
        # Tests that left the server in a clean state can shutdown
        # through the LSP protocol; otherwise we SIGTERM the proc.
        did_clean = False
        if lsp_client.capabilities is not None and lsp_client.error is None:
            try:
                await asyncio.wait_for(
                    lsp_client.shutdown_session(), timeout=2.0)
                did_clean = True
            except Exception:
                did_clean = False
        if not did_clean:
            await _force_stop(lsp_client)
        else:
            try:
                await asyncio.wait_for(lsp_client.stop(), timeout=3.0)
            except Exception:
                await _force_stop(lsp_client)


@pytest.fixture
def canonical_hello() -> str:
    return (FIXTURE_DIR / "hello.iron").read_text(encoding="utf-8")


@pytest.fixture
def init_params_factory():
    """Factory for test-customized InitializeParams."""
    return default_init_params


@pytest.fixture(scope="session")
def fixture_dir() -> pathlib.Path:
    return FIXTURE_DIR
