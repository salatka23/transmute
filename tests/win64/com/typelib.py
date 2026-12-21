"""Verify a type library built with CreateTypeLib2 survives a save and load."""
from native_runner import verify

expected = "Addabresult".encode("utf-16-le")
verify("typelib", expected, callbacks=3)
