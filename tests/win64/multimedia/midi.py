"""Run midi.c, which plays MIDI in three ways, and check how much is heard."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def track(data):
    return b"MTrk" + struct.pack(">I", len(data)) + data


def main():
    runner, fixture, scratch = sys.argv[1:]
    tempo = bytes((0, 0xFF, 0x51, 3, 7, 0xA1, 0x20, 96, 0xFF, 0x51, 3, 0x0F, 0x42, 0x40, 0, 0xFF, 0x2F, 0))
    notes = bytes((0, 0xC0, 79, 0, 0x90, 69, 100, 0x81, 0x40, 69, 0, 0, 0xFF, 0x2F, 0))
    song = b"MThd" + struct.pack(">IHHH", 6, 1, 2, 96) + track(tempo) + track(notes)
    played = set()
    for engine, audio in (("interp", "paced"), ("jit", "paced"), ("interp", "instant"), ("jit", "instant")):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            (Path(folder) / "song.mid").write_bytes(song)
            (Path(folder) / "broken.mid").write_bytes(song[:12])
            result = subprocess.run([runner, "--engine", engine, "--audio", audio, "--prefix", folder, "--stats", fixture, audio],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        assert not result.returncode, f"{engine}, {audio}: midi.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
        stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
        # The stream sounds for 0.9 seconds and the file for 1.5. Single
        # messages take no time in instant mode and a quarter second otherwise.
        exact = round(.9 * 44100) + round(1.5 * 44100)
        if audio == "instant":
            assert abs(stats["audio_frames"] - exact) < 10, stats
            played.add(stats["audio_checksum"])
        else:
            assert exact + 11000 <= stats["audio_frames"] < exact + 4 * 44100, stats
        print(f"{engine}, {audio}: {stats['audio_frames']} frames")
    assert len(played) == 1, "both engines play the same"


main()
