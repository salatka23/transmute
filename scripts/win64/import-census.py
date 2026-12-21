"""census.py OUT.json ROOT... : rank missing imports by number of distinct apps."""
import json, subprocess, sys, os, collections, concurrent.futures as cf
from pathlib import Path
runner = str(Path.home()/"Developer/transmute-flat/build-flat/transmute-win64")
out = sys.argv[1]; roots = [Path(r) for r in sys.argv[2:]]
files = []
for r in roots:
    for p in r.rglob("*"):
        if p.suffix.lower() in (".exe", ".dll") and p.is_file() and "/dl/" not in str(p):
            rel = p.relative_to(r)
            files.append((f"{r.name}/{rel.parts[0]}", p))
def inspect(item):
    app, p = item
    r = subprocess.run([runner, "--inspect-imports", str(p)], capture_output=True, text=True)
    try: return app, p, json.loads(r.stdout)
    except Exception: return app, p, None
missing = collections.defaultdict(set); total = collections.defaultdict(set); bad = 0; per_app = collections.defaultdict(set)
with cf.ThreadPoolExecutor(6) as ex:
    for app, p, d in ex.map(inspect, files):
        if not d: bad += 1; continue
        for i in d["imports"]:
            key = f'{i["library"]}!{i["symbol"]}'
            total[key].add(app)
            if i["binding"] == "missing":
                missing[key].add(app); per_app[app].add(key)
rank = sorted(missing.items(), key=lambda kv: (-len(kv[1]), kv[0]))
json.dump({"apps": sorted({a for a, _ in files}), "missing": [[k, sorted(v)] for k, v in rank],
           "per_app": {a: len(v) for a, v in per_app.items()}}, open(out, "w"), indent=1)
print("files", len(files), "uninspectable", bad, "apps", len({a for a,_ in files}), "distinct missing", len(missing), "distinct imports", len(total))
by_dll = collections.Counter(k.split("!")[0] for k in missing)
print(by_dll.most_common(25))
for k, v in rank[:60]: print(len(v), k)
