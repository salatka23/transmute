"""Verify a real method on the interface obtained by a remote guest thread."""
from native_runner import verify

verify("marshal", (17 * 47 + 37).to_bytes(4, "little"), callbacks=35, workers=1)
