"""Verify standard IDispatch, aggregation and reentrant typed calls."""
from native_runner import verify

expected = "item-π".encode("utf-16-le")
verify("std_dispatch", expected, callbacks=20)
