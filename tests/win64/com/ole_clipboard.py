"""Verify exact bytes transferred in both directions across private Win32/OLE."""
from native_runner import verify

verify("ole_clipboard", "Clipboard Ω 🚋\r\n\0".encode("utf-16le") + b"T\0hi\x80\xff!", callbacks=37, workers=2)
