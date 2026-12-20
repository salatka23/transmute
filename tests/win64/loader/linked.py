"""Link real AMD64 images exercising TLS, exports and both IAT formats."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    clang, linker, test, build = map(Path, sys.argv[1:])
    src = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix="loader-", dir=build) as temp:
        def run(*args):
            subprocess.run(args, cwd=temp, check=True)

        # Preserve the lld-link symlink name so LLD selects its COFF driver.
        flags = ["/timestamp:0", "/machine:x64", "/nodefaultlib"]
        for stem in ("fixture", "user"):
            run(clang.absolute(), "--target=x86_64-pc-windows-msvc", "-O2",
                "-ffreestanding", "-funwind-tables", "-c", src / f"{stem}.c",
                "-o", f"{stem}.obj")
        run(linker.absolute(), *flags, "/dll", "/noentry", "/out:fixture.dll",
            f"/def:{src / 'fixture.def'}", "/include:_tls_used", "fixture.obj")
        for stem, options in (("regular", []), ("delay", ["/delayload:fixture.dll"])):
            run(linker.absolute(), *flags, "/subsystem:console", "/entry:entry",
                f"/out:{stem}.exe", *options, "user.obj", "fixture.lib")
        run(test.resolve(), "fixture.dll", "regular.exe", "delay.exe")


if __name__ == "__main__":
    main()
