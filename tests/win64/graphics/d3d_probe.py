"""Measures the opt-in Direct3D routes against the built-in one on both engines.

The built-in route always runs and must clear and present through its own
Direct3D 9 and reach feature level 11_0 in Direct3D 11. With MoltenVK and DXVK 1.10.3 fetched
(scripts/win64/fetch-moltenvk.sh, scripts/win64/fetch-dxvk.sh 1.10.3), DXVK's
Direct3D 9 must clear and present to the hidden window once the two core
features it enables but never uses on this path are pretended, and its
Direct3D 11 stops at feature level 9_3. With vkd3d-proton fetched too, the
recorded D3D12 blocker (no VK_EXT_transform_feedback) must still hold; if it
starts passing, update docs/HANDOFF_MACOS_WIN64.md and this test.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch, moltenvk, dxvk, vkd3d = map(Path, sys.argv[1:])
BUILTIN = (b"d3d9: adapters=0x00000001 create=0x00000000 clear=0x00000000 scene=0x00000000 "
           b"present=0x00000000 pixel=0x0000ff00\n"
           b"d3d11: create=0x00000000 level=0x0000b000\n"
           b"d3d12: unavailable\n")
PRETEND = "geometryShader,shaderCullDistance"


def run(engine, route, prefix, pretend=None):
    env = dict(os.environ)
    env.pop("TRANSMUTE_VULKAN_PRETEND", None)
    if pretend:
        env["TRANSMUTE_VULKAN_PRETEND"] = pretend
    result = subprocess.run([runner, "--engine", engine, "--prefix", str(prefix), *route, fixture],
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=60, env=env)
    assert result.returncode == 0, (engine, route, result)
    return result.stdout.decode().splitlines()


measured = []
with tempfile.TemporaryDirectory(dir=scratch) as root:
    prefix = Path(root) / "prefix"
    for engine in ("interp", "jit"):
        lines = run(engine, ["--d3d", "builtin"], prefix)
        assert "\n".join(lines).encode() + b"\n" == BUILTIN, (engine, lines)
        if not (moltenvk.exists() and (dxvk / "d3d9.dll").exists()):
            continue
        d3d9, d3d11, _ = run(engine, ["--d3d", f"dxvk={dxvk}"], prefix)
        # Unmodified, DXVK 1.10.3 asks vkCreateDevice for features MoltenVK lacks.
        assert d3d9 == "d3d9: adapters=0x00000001 create=0x8876086a", (engine, d3d9)
        assert d3d11 == "d3d11: create=0x80070057 level=0x00000000", (engine, d3d11)
        d3d9, d3d11, _ = run(engine, ["--d3d", f"dxvk={dxvk}"], prefix, PRETEND)
        assert d3d9.endswith("create=0x00000000 clear=0x00000000 scene=0x00000000 "
                             "present=0x00000000 pixel=0x0000ff00"), (engine, d3d9)
        assert d3d11 == "d3d11: create=0x00000000 level=0x00009300", (engine, d3d11)
        measured.append(f"{engine}: DXVK 1.10.3 d3d9 presented, d3d11 9_3")
        if (vkd3d / "d3d12.dll").exists():
            *_, d3d12 = run(engine, ["--d3d", f"dxvk={dxvk}", "--d3d", f"vkd3d={vkd3d}"], prefix, PRETEND)
            assert d3d12 == "d3d12: create=0x80070057", (engine, d3d12)
            measured.append(f"{engine}: vkd3d-proton still blocked")
print("d3d probe: built-in d3d9 presented and d3d11 11_0 on both engines;", "; ".join(measured) or "DXVK not fetched")
