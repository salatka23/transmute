"""Verify fixed-buffer aliases, nested regions and a decoded pixel."""
from native_runner import verify

verify("wic_stream", b"001!3QRS89ABCDXY" + bytes([55, 66, 77, 0, 0x6A]), callbacks=9)
