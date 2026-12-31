"""Check both compilers and engines against independent known answers."""
import os
from pathlib import Path
import subprocess
import sys
from reference import checksums

runner, directory = map(Path, sys.argv[1:])
# Forced ordered code compiles general blocks only, so no loop or call
# region may appear. The checksums stay the same.
special = not os.environ.get("TRANSMUTE_TSO", "").startswith("1")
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
        if mode == "jit" and name.endswith("_mem"):
            assert (int(fields["indexed_blocks"]) > 0) == special and not int(fields["indexed_misses"]), summary
        if mode == "jit" and name in ("add_reg", "fma_reg", "add_mem", "fma_mem"):
            assert (int(fields["fp_loops"]) > 0) == special and not int(fields["fp_misses"]), summary
        if mode == "jit" and name == "calls":
            assert (int(fields["call_regions"]) > 0) == special and not int(fields["call_misses"]), summary
    assert retired["jit"] == retired["interp"], (name, retired)
