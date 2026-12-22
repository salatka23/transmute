"""Serve files to web.c and compare what it read. The server listens on the loopback interface only."""

import http.server
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import threading

from samples import SIZE, avi, film, tone

SONG_FRAMES = 16000


def noise():
    return bytes((i * 7 + (i >> 8) * 13 + (i >> 16)) & 255 for i in range(600000))


def song():
    """MPEG audio with a number in every frame. Nobody is to decode it."""
    return [b"\xff\xfb\x90\x00" + struct.pack("<I", n) + bytes([n % 200]) * 409 for n in range(SONG_FRAMES)]


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def head(self, code, size=None, **more):
        self.send_response(code)
        self.send_header("Content-Type", "application/x-noise; charset=none")
        self.send_header("Last-Modified", "Tue, 15 Nov 1994 08:12:31 GMT")
        for name, value in more.items():
            self.send_header(name.replace("_", "-"), value)
        if size is not None:
            self.send_header("Content-Length", str(size))
        self.end_headers()

    def body(self, data):
        for at in range(0, len(data), 0x4000):
            self.wfile.write(data[at:at + 0x4000])
            self.server.sent += len(data[at:at + 0x4000])

    def do_GET(self):
        try:
            self.answer()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    def answer(self):
        server, name = self.server, self.path
        server.requests.append((name, self.headers.get("Range")))
        if name == "/moved":
            self.head(302, 0, Location="/ranged")
        elif name in ("/endless", "/radio"):
            self.close_connection = True
            self.head(200, Connection="close")
            self.body(server.files[name])
        elif name == "/plain":
            self.head(200, len(server.files["/ranged"]))
            self.body(server.files["/ranged"])
        elif name == "/stall":
            self.head(200, 5000)
            self.body(bytes(1000))
            server.over.wait(20)
        elif (data := server.files.get(name.replace("broken", "ranged"))) is not None:
            wanted = self.headers.get("Range", "")
            start = int(wanted.removeprefix("bytes=").rstrip("-")) if wanted else 0
            self.head(206 if wanted else 200, len(data) - start, Content_Range=f"bytes {start}-{len(data) - 1}/{len(data)}")
            if name == "/broken" and len(data) - start > 300000:
                self.body(data[start:start + 300000])
                self.close_connection = True
            else:
                self.body(data[start:])
        else:
            self.head(404, 0)


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def reset(self):
        self.requests, self.sent, self.over = [], 0, threading.Event()


def seen(folder):
    data, at, out = (folder / "seen").read_bytes(), 0, []
    while at < len(data):
        stream, time, size = struct.unpack_from("<3q", data, at)
        out.append((stream, time, data[at + 24:at + 24 + size]))
        at += 24 + size
    return out


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, sound, frames = film(), tone(), song()
    server = Server(("127.0.0.1", 0), Handler)
    bytes_of = noise()
    server.files = {"/ranged": bytes_of, "/endless": bytes_of, "/film.avi": avi(pictures, sound), "/song.mp3": b"".join(frames), "/radio": b"".join(frames[:1600])}
    threading.Thread(target=server.serve_forever, daemon=True).start()
    names = ("a file in parts", "a file in one piece", "a server that hangs up", "a file that moved", "no length", "errors", "no such host",
             "a server that stalls", "a film", "a song from the middle", "a transmission")
    for engine in ("interp", "jit"):
        for mode, name in enumerate(names):
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                server.reset()
                command = [runner, "--engine", engine, "--prefix", folder, "--network", "private" if name == "no such host" else "host",
                           "--arg", str(mode), "--arg", str(server.server_port), fixture]
                result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=100)
                server.over.set()
                assert not result.returncode, f"{engine}, {name}: web.c line {result.returncode}: {server.requests} {result.stderr.decode()[-2000:]}"
                if name == "a film":
                    got = seen(Path(folder))
                    kinds = [b"".join(d for s, _, d in got if s == n) for n in (0, 1)]
                    assert sorted(kinds, key=len) == sorted((pictures, sound), key=len), [len(k) for k in kinds]
                elif name == "a song from the middle":
                    got = seen(Path(folder))
                    middle = 150 * 44100 // 1152
                    assert [d for _, _, d in got] == frames[:5] + frames[middle:middle + 5], [d[4:8] for _, _, d in got]
                    assert [t for _, t, _ in got] == [n * 1152 * 10 ** 7 // 44100 for n in (*range(5), *range(middle, middle + 5))]
                    assert server.sent < len(server.files["/song.mp3"]) // 2, server.sent # the rest was not asked for
                elif name == "a transmission":
                    assert [d for _, _, d in seen(Path(folder))] == frames[:1600]
        print(f"{engine}: {len(names)} cases")


main()
