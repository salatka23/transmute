"""Check actual mixed Win64 calls, signed zero and unchanged NaN payload."""
import struct
from native_runner import verify

expected = struct.pack("<dfQ", 2.25 * 3 + 4.5 - 1.75 + 11 + 1.25, -0.0, 0x7FF8123456789ABC)
verify("dispatch_fp", expected, callbacks=8)
