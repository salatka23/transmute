"""Verify compound files and property sets survive a write and reopen."""
from native_runner import verify

expected = ("SubDataSmall" * 2).encode("utf-16-le")
verify("storage", expected)
