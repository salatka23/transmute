"""Verify a Win64 shell client against a controlled, Unicode prefix tree."""
from native_runner import verify


def prepare(root):
    prefix = root / "prefix"
    library = prefix / "Library"
    library.mkdir(parents=True)
    (library / "Résumé Ω.txt").write_bytes(b"shell item\n")
    (prefix / "other.txt").write_bytes(b"outside selected parent")
    (root / "outside").write_bytes(b"outside the guest prefix")
    (library / "link").symlink_to(root, target_is_directory=True)
    return prefix


verify("shell_item", "C:\\Library\\Résumé Ω.txt\0".encode("utf-16le"), setup=prepare)
