"""Verify a guest IStream, clone lifetime, reentrant writes and exact storage."""
from native_runner import verify

verify("stream", bytes.fromhex("aa55ffeecc770000000081db"), callbacks=4)
