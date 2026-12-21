"""Verify the guest's successful cross-apartment method call independently."""
from native_runner import verify

verify("global_table", (13 * 31 + 19).to_bytes(4, "little"), callbacks=30, workers=3)
