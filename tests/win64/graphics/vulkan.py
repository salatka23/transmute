"""Known-answer Vulkan rasterization through vulkan-1.dll and MoltenVK, on both engines."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", root, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=45,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"Vulkan triangle verified 528 covered pixels across 3072 pixels\n", run
        stats = json.loads(run.stderr)
        vk = stats["vulkan"]
        assert not stats["exit_code"] and vk["instances"] == 1 and vk["devices"] == 1, stats
        assert vk["calls"] > 50 and vk["callbacks"] >= 1 and not vk["dropped_callbacks"], stats
        # Two host-visible buffers are mapped into guest memory.
        assert vk["mapped_bytes"] >= 64 * 48 * 4 + 60, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} vulkan_calls={vk['calls']} callbacks={vk['callbacks']} "
              f"mapped_bytes={vk['mapped_bytes']}")
