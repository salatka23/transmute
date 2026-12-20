"""Verify the freestanding guest's real URL_COMPONENTS, output buffers and HTTP dates."""
from datetime import datetime, timezone
from email.utils import format_datetime
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlsplit


ANSI, WIDE, HTTP, CANON_A, CANON_W, TIME_A, TIME_W, TIME_HTTP = range(8)
COPY, JOIN_EXTRA, RECREATE = 1, 2, 4
ESCAPE, NO_ENCODE, DECODE = 0x80000000, 0x20000000, 0x10000000
NO_META, SPACES_ONLY, BROWSER, ENCODE_PERCENT = 0x08000000, 0x04000000, 0x02000000, 0x1000
REJECT_USERPWD = 0x4000
RECORD = struct.Struct("<4I512s")
API_NAMES = ("InternetA", "InternetW", "WinHttp", "CanonicalizeA", "CanonicalizeW",
             "InternetTimeA", "InternetTimeW", "WinHttpTime")


def encode(api, value):
    return value.encode("utf-8" if api in (ANSI, CANON_A, TIME_A) else "utf-16le")


def size(api, value):
    return len(encode(api, value)) // len(encode(api, "\0"))


def built(api, url):
    n = size(api, url)
    required = (n + 1) * (2 if api == WIDE else 1)
    return struct.pack("<II", required, n) + encode(api, url + "\0")


def ordinary(url):
    # urlsplit is independent of the runtime. Recover the exact spelling of
    # the scheme and authority, which Python normalizes in .scheme/.hostname.
    parsed = urlsplit(url)
    scheme = url[:len(parsed.scheme)]
    host = parsed.netloc.rsplit("@", 1)[-1]
    if parsed.port is not None:
        host = host.rsplit(":", 1)[0]
    extra = ("?" + parsed.query if parsed.query else "") + ("#" + parsed.fragment if parsed.fragment else "")
    return scheme, host, parsed.username or "", parsed.password or "", parsed.path, extra


def cracked(api, source, port, parts, mode):
    scheme = parts[0].lower()
    schemes = ({"http": 1, "https": 2} if api == HTTP else
               {"ftp": 1, "gopher": 2, "http": 3, "https": 4, "file": 5, "news": 6, "mailto": 7})
    answer = bytearray(struct.pack("<II", schemes.get(scheme, 0xffffffff), port))
    if mode & JOIN_EXTRA:
        parts = (*parts[:4], parts[4] + parts[5])
    if mode & COPY:
        for part in parts:
            answer.extend(struct.pack("<I", size(api, part)))
            answer.extend(encode(api, part + "\0"))
    else:
        # Locate the expected substrings in wire order and report byte
        # offsets into the original ANSI or UTF-16 input, never a host VA.
        offsets = [0xffffffff] * len(parts)
        cursor = 0
        for index in (0, 2, 3, 1, 4, 5):
            if index >= len(parts) or not parts[index]:
                continue
            start = source.index(parts[index], cursor)
            offsets[index] = len(encode(api, source[:start]))
            cursor = start + len(parts[index])
        for offset, part in zip(offsets, parts):
            answer.extend(struct.pack("<II", offset, size(api, part)))
    return bytes(answer)


def vectors():
    inputs = bytearray()
    outputs = [
        ("ANSI counted FTP and escaped UTF-8", built(ANSI, "ftp://one:two@mirror.test/a%20b/%E2%98%83?q=c%20d")),
        ("Unicode escaped UTF-8", built(WIDE, "https://例子.test/caf%C3%A9/%F0%9F%A7%AA/ok?k=1%202")),
        ("WinHTTP numeric scheme and bare IPv6", built(HTTP, "https://[2001:db8::a]:8443/docs%20and?a=b%20c")),
        ("WinINet default scheme", built(ANSI, "http://default.test/index")),
    ]

    def add(api, source, expected, flags=0, options=0, counted=False):
        count = size(api, source) if counted else 0
        # Only the explicit count excludes the visible suffix.
        raw = encode(api, source + ("DO-NOT-INCLUDE" if counted else "") + "\0")
        assert len(raw) <= 512
        inputs.extend(RECORD.pack(api, flags, count, options, raw))
        label = f"{API_NAMES[api]} {source!r} flags={flags:#x} options={options} length={count}"
        outputs.append((label, expected))

    urls = (
        ("https://MiXeD.test/dir/page.html?q=1#top", 443),
        ("HtTp://alice:s3cret@Example.test:8080/a/b?arg=1&arg=2#end", 8080),
        ("http://[2001:db8::1]:65535/api?q=[2]#f", 65535),
        ("https://[::1]/", 443),
        ("http://name@host.test:81/empty#here?not-query", 81),
        ("https://例子.test/路径-🧪/café?名=☃#端", 443),
        ("https://ñ:雪@host.test/💡#α", 443),
        ("https://u%40dept:p%3Ass@site.test/a%2Fb%3Fx%23y?k=%26%3D#last", 443),
        ("https://no-path.test", 443),
        ("http://port.test:80/omit-default", 80),
        ("https://port.test:443/default", 443),
        ("http://site.test?x=1#part", 80),
        ("ftp://user:pass@files.test/a/b", 21),
        ("ftp://large.test:2121/表格", 2121),
        ("file:///C:/Users/Example/data.txt", 0),
        ("file://server.test/share/a%20b", 0),
        ("mailto:person@example.test?subject=Hello", 0),
        ("acme+flow://origin.test:9/track", 9),
    )
    for source, port in urls:
        parts = ordinary(source)
        wire = source.replace("port.test:80/", "port.test/").replace("port.test:443/", "port.test/")
        variants = (ANSI, WIDE, HTTP) if parts[0].lower() in ("http", "https") else (ANSI, WIDE)
        for api in variants:
            for mode in (0, COPY, JOIN_EXTRA, COPY | JOIN_EXTRA):
                if mode & JOIN_EXTRA and (not parts[4] or not parts[5]):
                    continue
                expected = cracked(api, source, port, parts, mode) + built(api, wire)
                add(api, source, expected, options=mode | RECREATE, counted=not (mode & COPY))

    source = "https://u%40dept:p%3Ass@site.test/a%2Fb%3Fx%23y?k=%26%3D#last"
    decoded = ("https", "site.test", "u@dept", "p:ss", "/a/b?x#y", "?k=&=#last")
    for api in (ANSI, WIDE, HTTP):
        add(api, source, cracked(api, source, 443, decoded, COPY), DECODE, COPY, True)
    source = "http://host.test/a b/<x>?q=yes no"
    escaped = ("http", "host.test", "", "", "/a%20b/%3Cx%3E", "?q=yes%20no")
    add(HTTP, source, cracked(HTTP, source, 80, escaped, COPY), ESCAPE, COPY)
    source = "https://host.test/%C3%A9/%2f+%3F?raw=%23"
    octets = ("https", "host.test", "", "", "/\u00c3\u00a9//+?", "?raw=#")
    add(HTTP, source, cracked(HTTP, source, 443, octets, COPY), DECODE, COPY)
    source = "https://example.test/a@b?mail=a@b"
    add(HTTP, source, cracked(HTTP, source, 443, ordinary(source), 0), REJECT_USERPWD, counted=True)

    canonical = (
        ("HTTP://Example.TEST/a/./b/../c d?q=two words#end", 0, "http://example.test/a/c%20d?q=two words#end"),
        ("https://User:Pass@EXAMPLE.test:9443/A/../B", 0, "https://User:Pass@example.test:9443/B"),
        ("https://HOST", 0, "https://host/"),
        ("http://[::1]:8000/../x/./y/..", 0, "http://[::1]:8000/x/"),
        ("https://x/a%2Fb/%2E%2E/d%20e?raw=%2F ", DECODE | NO_ENCODE, "https://x/a/d e?raw=%2F "),
        ("https://x/a/../b c", NO_META, "https://x/a/../b%20c"),
        ("https://x/a b<q>é", SPACES_ONLY, "https://x/a%20b<q>é"),
        ("https://x/a%20b?x=%20", ENCODE_PERCENT, "https://x/a%2520b?x=%20"),
        ("https://x/雪/🧪#raw value", BROWSER, "https://x/%E9%9B%AA/%F0%9F%A7%AA#raw value"),
        ("http://x/a%20b/%41", DECODE, "http://x/a%20b/A"),
        ("http://x/a b   ", NO_ENCODE, "http://x/a b"),
        ("http://x/a//b/./c/", 0, "http://x/a//b/c/"),
    )
    for source, flags, expected in canonical:
        for api in (CANON_A, CANON_W):
            add(api, source, built(api, expected), flags)

    for year, month, day, hour, minute, second in (
        (1994, 11, 6, 8, 49, 37), (2000, 2, 29, 0, 0, 0), (2024, 2, 29, 23, 59, 59),
        (2038, 1, 19, 3, 14, 8), (1601, 1, 1, 0, 0, 0), (9999, 12, 31, 23, 59, 59),
    ):
        t = datetime(year, month, day, hour, minute, second, tzinfo=timezone.utc)
        normal = format_datetime(t, usegmt=True)
        wire = struct.pack("<8H", year, month, t.isoweekday() % 7, day, hour, minute, second, 0)
        forms = [normal]
        if year == 1994:
            assert normal == "Sun, 06 Nov 1994 08:49:37 GMT"
            forms += ["Sunday, 06-Nov-94 08:49:37 GMT", "Sun Nov  6 08:49:37 1994"]
        for source in forms:
            for api in (TIME_A, TIME_W, TIME_HTTP):
                add(api, source, wire + encode(api, normal + "\0"))
    return inputs, outputs


def verify(actual, outputs):
    offset = 0
    for label, expected in outputs:
        observed = actual[offset:offset+len(expected)]
        if observed != expected:
            difference = next((i for i, (a, b) in enumerate(zip(expected, observed)) if a != b), len(observed))
            raise AssertionError(f"{label} at byte {offset + difference}, "
                                 f"expected {expected[difference:difference+32]!r}, got {observed[difference:difference+32]!r}")
        offset += len(expected)
    if len(actual) != offset:
        raise AssertionError(f"unexpected {len(actual) - offset} extra bytes")


def main():
    start = time.perf_counter()
    inputs, outputs = vectors()
    expected = b"".join(row for _, row in outputs)
    verify(expected, outputs)
    assert RECORD.size == 528 and len(inputs) == RECORD.size * (len(outputs) - 4)
    print(f"URL reference {len(outputs)} records, {len(expected)} output bytes, "
          f"{1000 * (time.perf_counter() - start):.2f} ms", flush=True)
    if sys.argv[1:] == ["--reference"]:
        return
    runner, fixture, scratch = map(Path, sys.argv[1:])
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch, prefix="urls-") as root:
            (Path(root) / "urls.bin").write_bytes(inputs)
            start = time.perf_counter()
            run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                                 capture_output=True, stdin=subprocess.DEVNULL, timeout=20)
            elapsed = time.perf_counter() - start
            if run.returncode:
                try:
                    line = json.loads(run.stderr)["exit_code"]
                except (ValueError, KeyError):
                    line = run.returncode
                raise SystemExit(f"URL {engine} failed at guest line {line}, {len(run.stdout)} output bytes, "
                                 f"{run.stderr[-600:]!r}")
            verify(run.stdout, outputs)
            stats = json.loads(run.stderr)
            assert not stats["exit_code"] and not stats["exceptions"] and not stats["fallback"], stats
            assert not stats["windows"] and stats["services"] >= len(outputs), stats
            assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
            assert (stats["interpreted"] > 0) == (engine == "interp"), stats
            if engine == "jit":
                assert stats["host"] == "arm64", stats
            print(f"{engine} urls wall_ms={1000 * elapsed:.2f} services={stats['services']} "
                  f"jit={stats['jit_instructions']} interp={stats['interpreted']} fallback=0", flush=True)


if __name__ == "__main__":
    main()
