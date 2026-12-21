"""Unmodified curl.exe and Python 3.12 using the network modes.

Host mode talks to a loopback HTTP server started here (127.0.0.1 only);
private mode must not reach it. Programs come from scripts/win64/fetch-survey.sh.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--programs", type=Path, default=root / "artifacts/win64/survey")
parser.add_argument("--node", type=Path, default=root / "artifacts/win64/node/node.exe")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
programs = args.programs.absolute()
missing = [name for name in ("curl", "python312") if not (programs / name / ".complete").exists()]
if missing:
    print(f"survey programs missing ({', '.join(missing)}). Run scripts/win64/fetch-survey.sh first.")
    raise SystemExit(77)

env = dict(os.environ)

SCRIPT = r'''
import socket, sys, urllib.request, urllib.error
port, mode = int(sys.argv[1]), sys.argv[2]
url = "http://127.0.0.1:%d" % port
if mode == "host":
    body = urllib.request.urlopen(url + "/chunked", timeout=20).read()
    print("chunked", len(body), body[:11].decode())
    request = urllib.request.Request(url + "/echo", data=b"x" * 70000, method="POST")
    print("post", len(urllib.request.urlopen(request, timeout=20).read()))
    print("resolve", sorted({a[4][0] for a in socket.getaddrinfo("localhost", port, type=socket.SOCK_STREAM)}))
else:
    try:
        urllib.request.urlopen(url + "/hello", timeout=20)
        print("reached host server")
    except urllib.error.URLError as error:
        print("isolated", error.reason.errno)
    try:
        socket.getaddrinfo("example.invalid", 80)
    except socket.gaierror as error:
        print("unresolved", error.errno)
# A guest-local server and client work in both modes.
server = socket.create_server(("127.0.0.1", 0))
client = socket.create_connection(server.getsockname(), timeout=20)
peer, _ = server.accept()
client.sendall(b"ping" * 1000)
data = b""
while len(data) < 4000:
    data += peer.recv(65536)
peer.sendall(data[::-1])
print("guest loopback", len(data), client.recv(4) == b"gnip")
print("hostname", socket.gethostname())
'''


NODE = r'''
const http = require("http");
const port = +process.argv[2];
http.get(`http://127.0.0.1:${port}/chunked`, response => {
  let size = 0;
  response.on("data", chunk => size += chunk.length);
  response.on("end", () => {
    console.log("client", response.statusCode, size);
    const server = http.createServer((q, s) => s.end("guest " + q.method + " " + q.url));
    server.listen(0, "127.0.0.1", () => {
      http.get(`http://127.0.0.1:${server.address().port}/x`, r => {
        let body = "";
        r.on("data", d => body += d);
        r.on("end", () => { console.log("server", body); server.close(); });
      });
    });
  });
}).on("error", e => console.log("error", e.code));
'''


def run(drive, mode, image, arguments, label):
    command = [runner, "--engine", "jit", "--stats", "--prefix", drive, "--cwd", "C:\\",
               "--network", mode, image, *arguments]
    proc = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=180, env=env)
    text = proc.stderr.decode(errors="replace")
    start = text.rfind('{"host"')
    try:
        stats = json.loads(text[start:])
    except ValueError:
        raise SystemExit(f"{label}: no statistics, exit {proc.returncode}, stderr {text[-800:]!r}") from None
    if stats["fallback"]:
        raise SystemExit(f"{label}: {stats['fallback']} fallback instructions")
    return proc.returncode, proc.stdout.replace(b"\r\n", b"\n")


def expect(condition, label, detail):
    if not condition:
        raise SystemExit(f"{label}: unexpected result {detail!r}")
    print(f"{label}: ok")


def main():
    server = subprocess.Popen([sys.executable, "-I", "-B", str(Path(__file__).with_name("http_server.py"))],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        port = int(server.stdout.readline().split()[1])
        with tempfile.TemporaryDirectory(prefix="network-", dir=runner.parent) as scratch:
            drive = Path(scratch) / "drive"
            home = Path(scratch) / "home"
            home.mkdir()
            env.update(HOME=str(home), CFFIXED_USER_HOME=str(home))
            # The runner creates a new prefix, as a user would.
            curl_source = sorted(programs.glob("curl/*/bin/curl.exe"))[0]
            subprocess.run([runner, "--prefix", drive, curl_source, "--version"], env=env,
                           capture_output=True, check=True, timeout=60)
            for name in ("curl", "python312"):
                shutil.copytree(programs / name, drive / "Apps" / name, symlinks=True)
            (drive / "net.py").write_text(SCRIPT)
            (drive / "upload.bin").write_bytes(bytes(range(256)) * 400)
            curl = sorted((drive / "Apps").glob("curl/*/bin/curl.exe"))[0]
            python = drive / "Apps/python312/python.exe"
            base = f"http://127.0.0.1:{port}"

            code, out = run(drive, "host", curl, ["-s", base + "/hello"], "curl host get")
            expect(code == 0 and out == b"hello from host\n", "curl host get", (code, out))
            code, out = run(drive, "host", curl, ["-s", "-o", "C:\\big.bin", f"http://localhost:{port}/big/3000000"],
                            "curl host download")
            big = (drive / "big.bin").read_bytes() if (drive / "big.bin").exists() else b""
            expect(code == 0 and big == bytes((i * 7 + 3) & 255 for i in range(3000000)), "curl host download",
                   (code, len(big)))
            code, out = run(drive, "host", curl, ["-s", "--data-binary", "@C:\\upload.bin", base + "/echo"],
                            "curl host post")
            expect(code == 0 and out == bytes(range(256)) * 400, "curl host post", (code, len(out)))
            code, out = run(drive, "host", curl, ["-s", "-L", "-o", "C:\\redirect.out", "-w", "%{http_code} %{num_redirects}",
                                                  base + "/redirect"], "curl host redirect")
            expect(code == 0 and out == b"200 1", "curl host redirect", (code, out))
            code, out = run(drive, "private", curl, ["-s", base + "/hello"], "curl private")
            expect(code == 7 and not out, "curl private", (code, out))
            code, out = run(drive, "private", curl, ["-s", "http://example.invalid/"], "curl private name")
            expect(code == 6, "curl private name", (code, out))

            code, out = run(drive, "host", python, ["C:\\net.py", str(port), "host"], "python host")
            expected = (b"chunked 5011 alpha-beta-\npost 70000\nresolve ['127.0.0.1', '::1']\n"
                        b"guest loopback 4000 True\nhostname TRANSMUTE\n")
            expect(code == 0 and out == expected, "python host", (code, out))
            code, out = run(drive, "private", python, ["C:\\net.py", str(port), "private"], "python private")
            expected = b"isolated 10061\nunresolved 11001\nguest loopback 4000 True\nhostname TRANSMUTE\n"
            expect(code == 0 and out == expected, "python private", (code, out))

            if args.node.is_file():
                (drive / "Apps/node").mkdir()
                shutil.copy2(args.node, drive / "Apps/node/node.exe")
                (drive / "net.js").write_text(NODE)
                code, out = run(drive, "host", drive / "Apps/node/node.exe", ["C:\\net.js", str(port)], "node host")
                expect(code == 0 and out == b"client 200 5011\nserver guest GET /x\n", "node host", (code, out))
            else:
                print("node host: skipped, node.exe not present")
    finally:
        server.stdin.close()
        server.wait(timeout=10)


if __name__ == "__main__":
    main()
