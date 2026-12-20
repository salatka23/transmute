#!/usr/bin/env python3
"""Measure static import coverage across explicit AMD64 PE inputs without loading any guest."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import subprocess


def summarize(runner, paths):
    # Count distinct PEs per missing service, not the number of IAT slots.
    # An external DLL may be private to the application. Do not claim its
    # symbols are unavailable merely because it isn't a native library.
    files = []
    missing = defaultdict(set)
    external = defaultdict(set)
    seen = set()
    for path in paths:
        path = path.resolve(strict=True)
        if path in seen:
            continue
        seen.add(path)
        result = subprocess.run([runner, "--inspect-imports", path], capture_output=True, timeout=60)
        if result.returncode:
            raise ValueError(f"{path} {result.stderr.decode(errors='replace').strip()}")
        imports = json.loads(result.stdout)["imports"]
        counts = Counter(i["binding"] for i in imports)
        ident = len(files)
        files.append(dict(path=str(path), imports=len(imports), delayed=sum(i["delayed"] for i in imports),
                          **{k: counts[k] for k in ("service", "data", "missing", "external")}))
        for i in imports:
            if i["binding"] == "missing":
                missing[i["library"] + "!" + i["target"]].add(ident)
            elif i["binding"] == "external":
                external[i["library"]].add(ident)

    def ranking(items):
        return [{"name": k, "files": sorted(v)}
                for k, v in sorted(items.items(), key=lambda p: (-len(p[1]), p[0]))]
    return dict(files=files, missing=ranking(missing), external=ranking(external))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("images", type=Path, nargs="+")
    parser.add_argument("--json", action="store_true", help="print all names and their file indices")
    parser.add_argument("--top", type=int, default=20, help="number of missing exports to print")
    args = parser.parse_args()
    try:
        report = summarize(args.runner.resolve(strict=True), args.images)
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        parser.error(str(error))
    if args.json:
        print(json.dumps(report, indent=2))
        return
    print("  total service data missing external delayed  image")
    for row in report["files"]:
        print("{imports:7} {service:7} {data:4} {missing:7} {external:8} {delayed:7}  {path}".format(**row))
    print("Missing native exports by number of importing images")
    for item in report["missing"][:max(args.top, 0)]:
        print(f'{len(item["files"]):7}  {item["name"]}')
    print(f'{len(report["external"])} distinct external DLLs. Delayed imports overlap the other counts.')
    print("Only static bindings are checked. Dynamic lookups, DLL discovery and behavior require execution.")


if __name__ == "__main__":
    main()
