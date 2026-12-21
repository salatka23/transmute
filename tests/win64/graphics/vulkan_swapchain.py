"""Vulkan presentation to a hidden window through VK_KHR_win32_surface, on both engines."""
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
        assert run.returncode == 0 and run.stdout == b"Vulkan swapchain presented 4 frames to a hidden window\n", run
        stats = json.loads(run.stderr)
        vk = stats["vulkan"]
        assert not stats["exit_code"] and vk["instances"] == 1 and vk["devices"] == 1, stats
        # Every present reached the window, the worker's through the GUI thread.
        assert vk["presents"] == 4 and vk["window_frames"] == 4 and not vk["dropped_callbacks"], stats
        assert stats["windows"] >= 1, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} vulkan_calls={vk['calls']} "
              f"presents={vk['presents']} window_frames={vk['window_frames']}")
