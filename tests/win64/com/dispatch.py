"""Verify real guest dispatch forwarding and conversions."""
from native_runner import verify

expected = str((1 << 64) - 1).encode("utf-16-le")
verify("dispatch", expected, callbacks=10)
