#!/usr/bin/env python3
"""Profile a diverse corpus of unmodified Windows x64 programs under transmute-win64.

Runs each available program with `--engine jit --profile <json>` in an isolated
disposable prefix and writes a combined Markdown + JSON summary of wall time,
phase breakdown, JIT code density, helper calls, and native chain exit reasons.
"""
from __future__ import annotations

import argparse
import html
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def find_exe(root: Path, *candidates: str) -> Path | None:
    for rel in candidates:
        p = root / rel
        if p.is_file():
            return p
    for name in candidates:
        base = Path(name).name.lower()
        if root.is_dir():
            for match in root.rglob("*"):
                if match.is_file() and match.name.lower() == base:
                    return match
    return None


def make_fixtures(work: Path) -> dict[str, Path]:
    """Create deterministic synthetic inputs for all profiled workloads."""
    work.mkdir(parents=True, exist_ok=True)

    # 1. Text corpus for ripgrep / bat / busybox / zstd / 7za
    text_file = work / "corpus.txt"
    lines = [
        f"line {i:06d} alpha={i * 17 % 997} beta=transmute_match_{i % 64} payload={'xyz12345' * 8}\n"
        for i in range(16384)
    ]
    text_file.write_text("".join(lines), encoding="utf-8")

    # 2. JSON array for jq / yq
    json_file = work / "data.json"
    items = [{"id": i, "group": i % 16, "val": (i * 31) % 1000, "tag": f"k{i % 32}"} for i in range(4000)]
    json_file.write_text(json.dumps(items), encoding="utf-8")

    # 3. C source for TinyCC / Clang
    c_file = work / "compute.c"
    c_file.write_text(
        "#include <stdio.h>\n"
        "#include <stdint.h>\n"
        "static uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; return x; }\n"
        "int main(void) {\n"
        "    uint64_t acc = 0;\n"
        "    for (uint64_t i = 0; i < 2000000; ++i) acc += mix(i ^ acc);\n"
        "    printf(\"%llu\\n\", (unsigned long long)acc);\n"
        "    return 0;\n"
        "}\n",
        encoding="utf-8",
    )

    # 4. C++ source for Clang -O2
    cpp_file = work / "bench_opt.cpp"
    cpp_file.write_text(
        "#include <cstdint>\n"
        "#include <vector>\n"
        "#include <algorithm>\n"
        "#include <cmath>\n"
        "template <typename T, int N>\n"
        "struct Vec { T v[N]; };\n"
        "extern \"C\" double ray_kernel(int n) {\n"
        "    std::vector<double> a(n), b(n);\n"
        "    for (int i = 0; i < n; ++i) { a[i] = std::sin(i * 0.01); b[i] = std::cos(i * 0.02); }\n"
        "    std::sort(a.begin(), a.end());\n"
        "    double sum = 0.0;\n"
        "    for (int i = 0; i < n; ++i) sum += a[i] * b[i] + std::sqrt(a[i] * a[i] + 1.0);\n"
        "    return sum;\n"
        "}\n",
        encoding="utf-8",
    )

    # 5. Python script (pure compute + regex + json + zlib + sqlite3)
    py_file = work / "bench.py"
    py_file.write_text(
        "import json, re, sqlite3, zlib, hashlib\n"
        "s = sum((i * i) % 9973 for i in range(120000))\n"
        "data = json.dumps([{'i': i, 's': f'item_{i % 50}'} for i in range(2000)]).encode()\n"
        "comp = zlib.compress(data, 6)\n"
        "assert zlib.decompress(comp) == data\n"
        "matches = len(re.findall(rb'item_[12][0-9]', data))\n"
        "con = sqlite3.connect(':memory:')\n"
        "con.execute('create table t(k int, v int)')\n"
        "con.executemany('insert into t values(?,?)', [(i, i * 7 % 997) for i in range(3000)])\n"
        "row = con.execute('select count(*), sum(v) from t where v > 200').fetchone()\n"
        "h = hashlib.sha256(comp).hexdigest()[:12]\n"
        "print(s, matches, row, h)\n",
        encoding="utf-8",
    )

    # 6. CMake script workload (pure CMake scripting: loops, lists, regex, math, file ops)
    cmake_script = work / "bench.cmake"
    cmake_script.write_text(
        "set(acc 0)\n"
        "set(items)\n"
        "foreach(i RANGE 1 2500)\n"
        "  math(EXPR v \"(${i} * 17 + 31) % 997\")\n"
        "  math(EXPR acc \"${acc} + ${v}\")\n"
        "  list(APPEND items \"item_${i}_${v}\")\n"
        "endforeach()\n"
        "list(FILTER items INCLUDE REGEX \"item_[0-9]+_[12][0-9][0-9]$\")\n"
        "list(SORT items)\n"
        "list(LENGTH items n)\n"
        "message(STATUS \"cmake-bench acc=${acc} matched=${n}\")\n",
        encoding="utf-8",
    )

    # 7. Markdown document for pandoc
    md_file = work / "doc.md"
    md_sections = [
        f"## Section {i}\n\nThis is *paragraph* `{i}` with **bold** text and [a link](https://example.com/{i}).\n\n"
        f"| A | B | C |\n|---|---|---|\n| {i} | {i*2} | {i*3} |\n\n"
        for i in range(120)
    ]
    md_file.write_text("# Benchmark Document\n\n" + "".join(md_sections), encoding="utf-8")

    # 8. Go source module for Go compiler
    go_dir = work / "gomod"
    go_dir.mkdir(exist_ok=True)
    (go_dir / "go.mod").write_text("module benchmod\n\ngo 1.21\n", encoding="utf-8")
    (go_dir / "main.go").write_text(
        "package main\n"
        "import (\n"
        "    \"crypto/sha256\"\n"
        "    \"encoding/json\"\n"
        "    \"fmt\"\n"
        "    \"sort\"\n"
        ")\n"
        "type Rec struct { ID int; Tag string; Val int }\n"
        "func main() {\n"
        "    recs := make([]Rec, 256)\n"
        "    for i := range recs { recs[i] = Rec{i, fmt.Sprintf(\"t%d\", i%17), (i*73)%997} }\n"
        "    sort.Slice(recs, func(i, j int) bool { return recs[i].Val < recs[j].Val })\n"
        "    b, _ := json.Marshal(recs)\n"
        "    h := sha256.Sum256(b)\n"
        "    fmt.Printf(\"%x\\n\", h[:8])\n"
        "}\n",
        encoding="utf-8",
    )

    # 9. Unified diff for delta
    diff_file = work / "sample.diff"
    diff_lines = ["diff --git a/src/foo.c b/src/foo.c\n--- a/src/foo.c\n+++ b/src/foo.c\n@@ -1,400 +1,400 @@\n"]
    for i in range(400):
        diff_lines.append(f"-int old_func_{i}(int x) {{ return x * {i} + 1; }}\n")
        diff_lines.append(f"+int new_func_{i}(int x) {{ return x * {i} + 2; }}\n")
    diff_file.write_text("".join(diff_lines), encoding="utf-8")

    # 10. Small directory tree for fd
    tree_dir = work / "tree"
    for d in range(12):
        sub = tree_dir / f"dir_{d:02d}"
        sub.mkdir(parents=True, exist_ok=True)
        for f in range(10):
            (sub / f"file_{f:02d}.txt").write_text(f"payload {d} {f}\n", encoding="utf-8")

    return {
        "text": text_file,
        "json": json_file,
        "c": c_file,
        "cpp": cpp_file,
        "py": py_file,
        "cmake": cmake_script,
        "md": md_file,
        "go_dir": go_dir,
        "diff": diff_file,
        "tree": tree_dir,
    }


def copy_into_prefix(prefix: Path, src: Path, guest_rel: str) -> str:
    dst = prefix / guest_rel
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.is_dir():
        if dst.exists():
            shutil.rmtree(dst)
        shutil.copytree(src, dst)
    else:
        shutil.copy2(src, dst)
    return "C:\\" + guest_rel.replace("/", "\\")


def stderr_lines(data: bytes | None) -> list[str]:
    return (data or b"").decode("utf-8", errors="replace").splitlines()[-5:]


def verify_go_build(runner: Path, prefix: Path, env: dict[str, str]) -> tuple[str, list[str]]:
    """Run the built PE outside the timed build and check the pinned fixture's digest."""
    output = prefix / "Work" / "out.exe"
    if not output.is_file():
        return "missing output", ["go build did not produce out.exe"]
    try:
        proc = subprocess.run(
            [str(runner), "--engine", "jit", "--prefix", str(prefix), "--cwd", "C:\\Work", str(output)],
            stdin=subprocess.DEVNULL, capture_output=True, env=env, timeout=60,
        )
    except subprocess.TimeoutExpired as exc:
        return "run timeout", stderr_lines(exc.stderr)
    if proc.returncode:
        return f"run exit({proc.returncode})", stderr_lines(proc.stderr)
    if proc.stdout.strip() != b"6f94b8ad8d6f2743":
        return "wrong output", [f"unexpected Go fixture output {proc.stdout[:80]!r}"]
    return "ok", []


def run_case(
    runner: Path,
    name: str,
    exe: Path,
    guest_args: list[str],
    out_dir: Path,
    prefix: Path,
    timeout_s: int,
    stdin_file: Path | None = None,
    guest_env: dict[str, str] | None = None,
    host_env: dict[str, str] | None = None,
    cwd: str | None = None,
) -> dict:
    prof_path = out_dir / f"{name}.json"
    prof_path.unlink(missing_ok=True)
    cmd = [
        str(runner),
        "--engine",
        "jit",
        "--prefix",
        str(prefix),
        "--stats",
        f"--profile={prof_path}",
    ]
    if cwd:
        cmd += ["--cwd", cwd]
    if guest_env:
        for k, v in guest_env.items():
            cmd += ["--env", f"{k}={v}"]
    cmd += [str(exe), *guest_args]

    env = os.environ.copy()
    env.setdefault("TRANSMUTE_COMMIT_LIMIT", "8192")
    if host_env:
        env.update(host_env)

    stats = {}
    t0 = time.perf_counter()
    stdin_handle = open(stdin_file, "rb") if stdin_file else subprocess.DEVNULL
    try:
        proc = subprocess.run(
            cmd,
            stdin=stdin_handle,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            timeout=timeout_s,
        )
        wall_ms = (time.perf_counter() - t0) * 1000.0
        status = "ok" if proc.returncode == 0 else f"exit({proc.returncode})"
        stderr_tail = stderr_lines(proc.stderr)
        # --stats also reports callbacks. Returning from a guest comparator
        # ends a native chain and contributes to exit_service.
        for i in reversed(range(len(stderr_tail))):
            if not stderr_tail[i].startswith('{"host":"arm64",'):
                continue
            try:
                report = json.loads(stderr_tail[i])
            except json.JSONDecodeError:
                continue
            if "callbacks" in report and "services" in report:
                stats = {key: report[key] for key in ("callbacks", "services")}
                stderr_tail.pop(i)
                break
    except subprocess.TimeoutExpired as exc:
        wall_ms = (time.perf_counter() - t0) * 1000.0
        status = f"timeout({timeout_s}s)"
        stderr_tail = stderr_lines(exc.stderr)
    finally:
        if stdin_handle is not subprocess.DEVNULL:
            stdin_handle.close()

    if name == "go-build" and status == "ok":
        status, stderr_tail = verify_go_build(runner, prefix, env)

    profile = None
    if prof_path.is_file():
        try:
            profile = json.loads(prof_path.read_text(encoding="utf-8"))
        except Exception:
            profile = None

    return {
        "name": name,
        "exe": exe.name,
        "status": status,
        "wall_ms": round(wall_ms, 2),
        "stderr_tail": stderr_tail,
        "stats": stats,
        "profile": profile,
    }


def render_markdown(rows: list[dict]) -> str:
    lines = [
        "## Win64 Diverse Corpus Profiles (`transmute-win64 --profile`)",
        "",
        "| Program | Status | Wall ms | Guest Insns | ns/Insn | Translations | Decode+Lower ms | Code B/x64 B | Load+Init ms | Run ms |",
        "|---|---|--:|--:|--:|--:|--:|--:|--:|--:|",
    ]
    for r in rows:
        p = r.get("profile") or {}
        phases = p.get("phases") or {}
        trans = p.get("translation") or {}
        totals = p.get("totals") or {}
        wall_ms = p.get("wall_ns", r["wall_ms"] * 1e6) / 1e6
        load_init_ms = (phases.get("runtime_ctor_ns", 0) + phases.get("load_ns", 0) + phases.get("dll_init_ns", 0)) / 1e6
        run_ms = phases.get("run_ns", 0) / 1e6
        dec_ms = (trans.get("decode_lower_ns", 0) + trans.get("publish_ns", 0)) / 1e6
        insns = totals.get("jit_instructions", 0)
        n_trans = totals.get("translations", 0)
        g_bytes = trans.get("guest_code_bytes", 0)
        h_bytes = trans.get("host_code_bytes", 0)
        ratio = f"{h_bytes / g_bytes:.2f}" if g_bytes else "-"
        ns_per_insn = f"{(phases.get('run_ns', 0) / insns):.2f}" if insns else "-"
        lines.append(
            f"| {r['name']} | {r['status']} | {wall_ms:.1f} | {insns:,} | {ns_per_insn} | "
            f"{n_trans:,} | {dec_ms:.1f} | {ratio} | {load_init_ms:.1f} | {run_ms:.1f} |"
        )

    for r in rows:
        if r["status"] != "ok" and r.get("stderr_tail"):
            tail = " ".join(" ".join(r["stderr_tail"]).split())[-320:]
            lines.append(f"\n- {r['name']} err <code>{html.escape(tail)}</code>")

    lines += [
        "",
        "### Corpus Helper Calls & Native Chain Exits",
        "",
        "| Program | `vector_io` | `commit_fp` | `flag_helper` | `slow_mem` | Native Links | Workers | Services | Callbacks | Top Chain Exits |",
        "|---|--:|--:|--:|--:|--:|--:|--:|--:|---|",
    ]
    for r in rows:
        p = r.get("profile") or {}
        helpers = p.get("helpers") or {}
        exits = p.get("hub_exits") or {}
        stats = r.get("stats") or {}
        totals = p.get("totals") or {}
        top_exits = ", ".join(
            f"{k.removeprefix('exit_')}={v}"
            for k, v in sorted(exits.items(), key=lambda kv: -kv[1])[:3]
            if v
        ) or "-"
        lines.append(
            f"| {r['name']} | {helpers.get('vector_io_calls', 0):,} | "
            f"{helpers.get('commit_fp_calls', 0):,} | {helpers.get('flag_helper_calls', 0):,} | "
            f"{helpers.get('slow_mem_calls', 0):,} | {totals.get('native_links', 0):,} | "
            f"{totals.get('workers', 0)} | {stats.get('services', '-')} | {stats.get('callbacks', '-')} | {top_exits} |"
        )
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("runner", type=Path)
    ap.add_argument("--artifacts", type=Path, default=Path("artifacts/win64"))
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    survey = args.artifacts / "survey"
    results: list[dict] = []

    with tempfile.TemporaryDirectory(prefix="win64-prof-") as td:
        # Resolve symlinks (/var -> /private/var on macOS) so O_NOFOLLOW_ANY
        # inside transmute-win64 can open application directories in the prefix.
        tmp = Path(td).resolve()
        fx = make_fixtures(tmp / "fixtures")

        def run_with_fresh_prefix(
            name: str,
            exe: Path | None,
            build_args,
            copy_dir: Path | None = None,
            stdin_key: str | None = None,
            timeout_s: int | None = None,
            guest_env: dict[str, str] | None = None,
            cwd_override: str | None = None,
        ):
            if not exe or not exe.is_file():
                return
            prefix = tmp / f"pfx-{name}"
            # Initialize standard Windows folders (Temp, Users\Transmute, System32).
            subprocess.run(
                [str(args.runner), "--prefix", str(prefix), "--prefix-init"],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            (prefix / "Work").mkdir(parents=True, exist_ok=True)
            guest_exe = exe.resolve()
            cwd = cwd_override
            if copy_dir and copy_dir.is_dir():
                app_dst = prefix / "Apps" / name
                shutil.copytree(copy_dir, app_dst, symlinks=True)
                guest_exe = app_dst / exe.relative_to(copy_dir)
                cwd = cwd or "C:\\Work"
            guest_args = build_args(prefix)
            stdin_file = fx[stdin_key] if stdin_key else None
            print(f"profiling {name} ({guest_exe.name})...", flush=True)
            res = run_case(
                args.runner,
                name,
                guest_exe,
                guest_args,
                args.out,
                prefix,
                timeout_s or args.timeout,
                stdin_file=stdin_file,
                guest_env=guest_env,
                cwd=cwd,
            )
            print(f"  -> {res['status']} in {res['wall_ms']:.1f} ms", flush=True)
            if res["status"] != "ok" and res["stderr_tail"]:
                for line in res["stderr_tail"]:
                    print(f"     stderr: {line}", flush=True)
            results.append(res)

        # 1. ripgrep
        run_with_fresh_prefix(
            "ripgrep",
            find_exe(args.artifacts / "ripgrep", "rg.exe"),
            lambda p: ["--count", "transmute_match_1[0-9]", copy_into_prefix(p, fx["text"], "Work/corpus.txt")],
        )

        # 2. SQLite
        run_with_fresh_prefix(
            "sqlite",
            find_exe(args.artifacts / "sqlite", "sqlite3.exe"),
            lambda p: [
                ":memory:",
                "WITH RECURSIVE cnt(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM cnt WHERE x<8000) "
                "SELECT x%16, count(*), sum(x*x) FROM cnt GROUP BY x%16;",
            ],
        )

        # 3. Node.js (V8 compute)
        run_with_fresh_prefix(
            "node-v8",
            find_exe(args.artifacts / "node", "node.exe"),
            lambda p: [
                "-e",
                "const a=Array.from({length:8192},(_,i)=>({i,v:(i*2654435761)>>>0}));"
                "a.sort((x,y)=>x.v-y.v);console.log(a[0].i,a[8191].i);",
            ],
        )

        # 4. 7-Zip (LZMA compression)
        run_with_fresh_prefix(
            "7zip-lzma",
            find_exe(args.artifacts / "7zip", "x64/7za.exe", "7za.exe"),
            lambda p: [
                "a",
                "-t7z",
                "-mx=5",
                "C:\\Work\\out.7z",
                copy_into_prefix(p, fx["text"], "Work/corpus.txt"),
            ],
        )

        # 5. Even in script mode CMake locates share/cmake-*/Modules relative
        # to bin/cmake.exe. Keep both directories visible in the guest.
        cmake_root = survey / "cmake"
        run_with_fresh_prefix(
            "cmake-script",
            find_exe(cmake_root, "bin/cmake.exe", "cmake.exe"),
            lambda p: ["-P", copy_into_prefix(p, fx["cmake"], "Work/bench.cmake")],
            copy_dir=cmake_root,
        )

        # 6. CPython 3.12 (compute + regex + json + sqlite3 + zlib)
        run_with_fresh_prefix(
            "cpython312",
            find_exe(survey / "python312", "python.exe"),
            lambda p: [copy_into_prefix(p, fx["py"], "Work/bench.py")],
            copy_dir=survey / "python312" if (survey / "python312").is_dir() else None,
        )

        # 7. TinyCC (compile & run C)
        tcc_root = survey / "tcc"
        run_with_fresh_prefix(
            "tinycc",
            find_exe(tcc_root, "tcc/tcc.exe", "tcc.exe"),
            lambda p: ["-run", copy_into_prefix(p, fx["c"], "Work/compute.c")],
            copy_dir=tcc_root if tcc_root.is_dir() else None,
        )

        # 8. zstd (compression level 12)
        run_with_fresh_prefix(
            "zstd-l12",
            find_exe(survey / "zstd", "zstd.exe"),
            lambda p: [
                "-12",
                "-f",
                copy_into_prefix(p, fx["text"], "Work/corpus.txt"),
                "-o",
                "C:\\Work\\corpus.zst",
            ],
        )

        # 9. jq (JSON filter + group)
        run_with_fresh_prefix(
            "jq",
            find_exe(survey / "jq", "jq.exe"),
            lambda p: [
                "group_by(.group) | map({g: .[0].group, n: length, s: (map(.val) | add)}) | length",
                copy_into_prefix(p, fx["json"], "Work/data.json"),
            ],
        )

        # 10. yq (Go YAML/JSON processor)
        run_with_fresh_prefix(
            "yq-go",
            find_exe(survey / "yq", "yq.exe", "yq_windows_amd64.exe"),
            lambda p: [
                "length",
                copy_into_prefix(p, fx["json"], "Work/data.json"),
            ],
        )

        # 11. pandoc (Haskell/GHC Markdown -> HTML)
        run_with_fresh_prefix(
            "pandoc-ghc",
            find_exe(survey / "pandoc", "pandoc.exe"),
            lambda p: [
                copy_into_prefix(p, fx["md"], "Work/doc.md"),
                "-o",
                "C:\\Work\\doc.html",
            ],
        )

        # 12. delta (Rust syntax-highlighted diff)
        run_with_fresh_prefix(
            "delta-rust",
            find_exe(survey / "delta", "delta.exe"),
            lambda p: ["--paging=never", "--color-only"],
            stdin_key="diff",
        )

        # 13. fd (Rust directory walk)
        run_with_fresh_prefix(
            "fd-rust",
            find_exe(survey / "fd", "fd.exe"),
            lambda p: [".", copy_into_prefix(p, fx["tree"], "Work/tree")],
        )

        # 14. BusyBox (md5sum + sort)
        run_with_fresh_prefix(
            "busybox-sort",
            find_exe(survey / "busybox", "busybox64.exe"),
            lambda p: ["sort", "-r", copy_into_prefix(p, fx["text"], "Work/corpus.txt")],
        )

        # 15. Optional Windows x64 Go compiler (fetched by perf workflow)
        go_root = args.artifacts / "compilers" / "go"
        go_exe = find_exe(go_root, "bin/go.exe", "go/bin/go.exe", "go.exe")
        # The pinned zip contains go/bin/go.exe. Stage the directory above
        # bin as GOROOT, including src and pkg/tool/windows_amd64.
        go_tree = go_exe.parent.parent if go_exe and go_exe.parent.name.lower() == "bin" else go_root
        run_with_fresh_prefix(
            "go-build",
            go_exe,
            lambda p: [
                "build",
                "-buildvcs=false",
                "-o",
                "C:\\Work\\out.exe",
                copy_into_prefix(p, fx["go_dir"], "Work/gomod") + "\\main.go",
            ],
            copy_dir=go_tree,
            guest_env={
                "GOROOT": "C:\\Apps\\go-build",
                "GOCACHE": "C:\\Work\\gocache",
                "GOPATH": "C:\\Work\\gopath",
                "CGO_ENABLED": "0",
                "GOMAXPROCS": "1",
                "GOTOOLCHAIN": "local",
                "GOPROXY": "off",
            },
            cwd_override="C:\\Work\\gomod",
            # A fresh GOCACHE forces a serial build of the standard library too.
            timeout_s=600,
        )

        # 16. Optional Windows x64 Clang (llvm-mingw x86_64, fetched by perf workflow)
        clang_root = args.artifacts / "compilers" / "clang"
        clang_exe = find_exe(clang_root, "bin/clang++.exe", "clang++.exe")
        clang_tree = clang_exe.parent.parent if clang_exe else None
        run_with_fresh_prefix(
            "clang-O2",
            clang_exe,
            lambda p: [
                "-O2",
                "-c",
                copy_into_prefix(p, fx["cpp"], "Work/bench_opt.cpp"),
                "-o",
                "C:\\Work\\bench_opt.o",
            ],
            copy_dir=clang_tree if clang_tree and clang_tree.is_dir() else None,
            timeout_s=180,
        )

    md = render_markdown(results)
    (args.out / "corpus-summary.md").write_text(md, encoding="utf-8")
    (args.out / "corpus-summary.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print("\n" + md)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
