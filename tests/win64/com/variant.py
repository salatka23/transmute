"""Verify Automation ownership and guest IDispatch nested arguments."""
from native_runner import verify

expected = "R\0πイ".encode("utf-16-le")
verify("variant", expected, callbacks=15)
