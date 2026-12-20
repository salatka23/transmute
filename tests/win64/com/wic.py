"""Verify WIC row order, padding and straight and premultiplied pixels."""
from native_runner import verify

rgba = [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255),
        (18, 52, 86, 255), (51, 102, 153, 128), (77, 66, 55, 0)]
raw = b"".join(bytes(pixel) for pixel in rgba)
bgra = b"".join(bytes([b, g, r, a]) for r, g, b, a in rgba)
premultiplied = b"".join(bytes([(v * a + 127) // 255 for v in (b, g, r)] + [a])
                         for r, g, b, a in rgba)
padded = bgra[:12] + b"Z" * 4 + bgra[12:] + b"Z" * 4
verify("wic", padded + raw + premultiplied, callbacks=10)
