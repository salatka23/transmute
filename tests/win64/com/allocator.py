"""Verify a real guest IMalloc vtable and cross-thread ownership."""
from native_runner import verify

verify("allocator", bytes([0x5a, 0x81]), workers=1)
