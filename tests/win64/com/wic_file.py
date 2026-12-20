"""Verify WIC output using an independent parser and exact reopened BGRA."""
from native_runner import verify
from wic_encode import check, parse

current = None
damaged = b"\x89PNG\r\n\x1a\nbad image"


def setup(folder):
    global current
    current = folder
    prefix = folder / "prefix"
    images = prefix / "Images"
    images.mkdir(parents=True)
    (images / "Δοκιμή 🐝.png").write_bytes(b"\xff" * 8192)
    (images / "broken.png").write_bytes(damaged)
    (folder / "outside").mkdir()
    (prefix / "link").symlink_to(folder / "outside", target_is_directory=True)
    return prefix


def result(data):
    images = current / "prefix" / "Images"
    picture = [[bytes(pixel) for pixel in row] for row in [
        [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255)],
        [(18, 52, 86, 255), (51, 102, 153, 128), (77, 66, 55, 0)]]]
    check(data == bytes.fromhex("0000ffff 00ff00ff ff0000ff 563412ff 99663380 37424d00"),
          "unexpected BGRA bytes read back by WIC")
    parse((images / "Δοκιμή 🐝.png").read_bytes(), picture)
    check((images / "broken.png").read_bytes() == damaged, "decode overwrote the input")
    check(not (images / "missing.png").exists(), "the second initialize recreated a file")
    check(not list(current.rglob("escape.png")), "image stream escaped the prefix")


verify("wic_file", result, setup=setup, callbacks=7)
