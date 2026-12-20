"""Verify the independently encoded description retrieved via EXCEPINFO."""
from native_runner import verify

verify("error_info", "Διαδρομή 🚋\0".encode("utf-16le"), callbacks=47, workers=1)
