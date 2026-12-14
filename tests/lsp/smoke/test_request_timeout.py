"""Regression coverage for the LSP smoke request timeout."""

from request_timeout import REQUEST_TIMEOUT_SECONDS


def test_request_timeout_only_catches_a_hang():
    # A machine ten times slower than usual, or a sanitizer build under
    # contention, must not reach the limit: it is a hang guard, not a
    # performance limit.
    assert REQUEST_TIMEOUT_SECONDS >= 120.0
