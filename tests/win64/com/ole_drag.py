"""Verify the file list actually obtained by the nested guest drop callback."""
from native_runner import verify

paths = "C:\\work\\β.txt\0C:\\work\\γ.bin\0"
verify("ole_drag", paths.encode("utf-16le"), callbacks=64)
