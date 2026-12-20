"""Verify a guest IPersistStream binary CLSID + payload round trip."""
import struct
import uuid
from native_runner import verify

expected = uuid.UUID("630b3211-f986-4432-a165-aac01e6502e8").bytes_le + struct.pack("<II", 0x31445354, 0xFEDA0246)
verify("persist", expected, callbacks=20)
