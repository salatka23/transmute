"""Verify SAFEARRAY bounds and column-major Automation payload."""
import struct
from native_runner import verify

expected = struct.pack("<6i", 100, 101, 110, 111, 120, 121)
verify("safearray", expected)
