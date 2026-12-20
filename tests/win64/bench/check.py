"""Check both compilers and engines against independent known answers."""
from pathlib import Path
import subprocess
import sys
from reference import checksums

runner, directory = map(Path, sys.argv[1:])
for name, expected in checksums():
    image = directory / ("kernel.exe" if name == "register" else
                         "fp.exe" if name.endswith(("_reg", "_mem")) else "suite.exe")
    retired = {}
    for mode in ("jit", "interp"):
        command = [runner, image, mode, name]
        result = subprocess.run(command, capture_output=True, timeout=45, text=True)
        assert result.returncode == 0, (command, result)
        summary = result.stdout.splitlines()[-1]
        print(summary)
        fields = dict(p.split("=", 1) for p in summary.split())
        assert fields["kernel"] == name and fields["engine"] == mode, summary
        assert int(fields["checksum"], 16) == expected and int(fields["samples"]) >= 7, summary
        assert int(fields["warm_translations"]) == int(fields["fallback"]) == 0, summary
        assert (int(fields["jit_instructions"]) > 0) == (mode == "jit"), summary
        assert (int(fields["interpreted"]) > 0) == (mode == "interp"), summary
        retired[mode] = int(fields["jit_instructions"]) + int(fields["interpreted"])
        if mode == "jit" and name == "calls":
            assert int(fields["call_regions"]) and not int(fields["call_misses"]), summary
    assert retired["jit"] == retired["interp"], (name, retired)
