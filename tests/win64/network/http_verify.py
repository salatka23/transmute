"""WinINet and WinHTTP behaviour against loopback HTTP and HTTPS servers.

The servers bind 127.0.0.1 on ephemeral ports. HTTPS uses a throwaway
self-signed certificate made with the host's openssl, so the guest must
reject it unless told to ignore the unknown authority.
"""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

TAG = 0x48545450
SERVER = Path(__file__).with_name("http_server.py")


def start(*extra):
    proc = subprocess.Popen([sys.executable, "-I", "-B", str(SERVER), *extra], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, text=True)
    line = proc.stdout.readline().split()
    if len(line) != 2 or line[0] != "port":
        proc.kill()
        raise SystemExit(f"test server did not start: {line}")
    return proc, int(line[1])


def certificate(directory):
    openssl = shutil.which("openssl")
    if not openssl:
        return None
    cert, key = directory / "cert.pem", directory / "key.pem"
    proc = subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                           "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
                           "-keyout", str(key), "-out", str(cert)], capture_output=True, timeout=60)
    return (cert, key) if proc.returncode == 0 else None


def run(runner, fixture, scratch, mode, phase, port, expected, label):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        command = [runner, "--engine", "jit", "--prefix", root, "--stats", "--network", mode,
                   "--arg", str(TAG), "--arg", str(phase), "--arg", str(port), fixture]
        proc = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    try:
        stats = json.loads(proc.stderr)
    except (ValueError, UnicodeError):
        raise SystemExit(f"{label} exit={proc.returncode} stderr={proc.stderr[-600:]!r}") from None
    if proc.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
        raise SystemExit(f"{label} failed at guest line {stats['exit_code']}, output {proc.stdout!r}, "
                         f"exceptions={stats['exceptions']}, fallback={stats['fallback']}")
    if proc.stdout != expected:
        raise SystemExit(f"{label} printed {proc.stdout!r}, expected {expected!r}")
    print(f"{label}: {stats['services']} services, no fallback")


def main():
    if len(sys.argv) != 4:
        raise SystemExit("http_verify.py RUNNER EXE SCRATCH")
    runner, fixture, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    info = json.loads(subprocess.run([runner, "--inspect-imports", fixture], capture_output=True,
                                     check=True, timeout=5).stdout)
    missing = [imp for imp in info["imports"] if imp["binding"] != "service"]
    if missing:
        raise SystemExit(f"Missing guest services {missing}")
    start_time = time.monotonic()
    with tempfile.TemporaryDirectory(dir=scratch) as keys:
        servers = []
        try:
            plain, port = start()
            servers.append(plain)
            run(runner, fixture, scratch, "host", 0, port,
                b"wininet get 200 16\nwininet chunked close redirect missing\nwininet post 3000\nwininet openurl\n",
                "http host wininet")
            run(runner, fixture, scratch, "host", 1, port,
                b"winhttp put 15004\nwinhttp big see-other no-redirect refused\nwinhttp status callback\n", "http host winhttp")
            run(runner, fixture, scratch, "host", 4, port, b"wininet cookies\nwinhttp cookies\n", "http host cookies")
            run(runner, fixture, scratch, "host", 5, port, b"winhttp asynchronous\nwininet asynchronous\n",
                "http host asynchronous")
            run(runner, fixture, scratch, "private", 3, port, b"private 12029 12007\n", "http private")
            pair = certificate(Path(keys))
            if pair:
                secure, tls_port = start("--tls", str(pair[0]), str(pair[1]))
                servers.append(secure)
                run(runner, fixture, scratch, "host", 2, tls_port,
                    b"wininet https 12045 5011\nwinhttp https 12175 16\n", "http host https")
            else:
                print("http host https: skipped, no openssl to make a test certificate")
        finally:
            for server in servers:
                server.stdin.close()
                server.wait(timeout=10)
    print(f"http: {(time.monotonic() - start_time) * 1000:.0f} ms")


if __name__ == "__main__":
    main()
