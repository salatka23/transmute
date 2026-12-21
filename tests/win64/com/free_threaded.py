"""Verify the guest-implemented controlling object's cross-thread result."""
from native_runner import verify

verify("free_threaded", (11 * 601 + 41).to_bytes(4, "little"), callbacks=30, workers=1)
