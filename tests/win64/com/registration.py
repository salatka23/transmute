"""Both engines must release the registration and every acquired interface."""
from native_runner import verify

verify("registration", b"local factory refs 1 1 1\n", callbacks=20, workers=2)
