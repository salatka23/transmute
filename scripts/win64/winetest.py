#!/usr/bin/env python3
"""Run Wine's conformance tests under Transmute and summarise the results.

The test programs come from scripts/win64/fetch-winetest.sh. They are Windows
x64 PE images that print one summary line per process and unit:

    0042:atom: 1012 tests executed (0 marked as todo, 0 as flaky, 3 failures), 1 skipped.

Each unit (`<dll>_test.exe <unit>`) runs in its own copy of a throwaway
prefix, with a timeout. A unit ends in one of these states:

    clean          summaries seen, checks executed, no failures, exit code 0
    skipped        summaries seen, but every check was skipped (often because
                   GetProcAddress found no such function)
    failed         summaries seen, some checks failed
    unimplemented  stopped at a native service Transmute does not provide
    crash          unhandled guest exception, runner error or no summary
    timeout        did not finish within --timeout seconds

Examples:
    scripts/win64/winetest.py build-wine/transmute-win64                    # everything
    scripts/win64/winetest.py build-wine/transmute-win64 kernel32 ntdll:rtl # DLLs or units
    scripts/win64/winetest.py RUNNER --quick --compare tests/win64/winetest/baseline.json
    scripts/win64/winetest.py --report results.json                         # re-print a run

Exit status: 0, 1 with --compare when a unit regressed, 77 when the test
programs are absent.
"""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

root = Path(__file__).resolve().parents[2]
SUMMARY = re.compile(
    r"^[0-9a-f]+:(?P<unit>[\w.-]+):(?:[\d.]+ )?\s*(?P<executed>\d+) tests executed "
    r"\((?P<todo>\d+) marked as todo,(?: (?P<flaky>\d+) as flaky,)? (?P<failures>\d+) failures?\), "
    r"(?P<skipped>\d+) skipped\.", re.M)
EXCEPTION = re.compile(r"^[0-9a-f]+:[\w.-]+:(?:[\d.]+ )?\s*unhandled exception (?P<code>[0-9a-fA-F]{8}) at "
                       r"(?P<address>[0-9a-fA-Fx]+)", re.M)
UNIMPLEMENTED = re.compile(r"unimplemented Win64 service (?P<service>[\w.-]+![\w@?$.-]+)")
RUNNER_ERROR = re.compile(r"transmute-win64: (?P<message>.*)")
STATES = ("clean", "skipped", "failed", "unimplemented", "crash", "timeout")


def unit_key(test, unit):
    return f"{test}:{unit}"


def dll_of(test):
    return test[:-len("_test")] if test.endswith("_test") else test


class Prefix:
    """A template prefix created once by the runner; each unit gets an APFS clone."""

    def __init__(self, runner, bindir, work):
        self.runner, self.work = runner, work
        self.template = work / "template"
        self.home = work / "home"
        self.home.mkdir(parents=True, exist_ok=True)
        probe = sorted(bindir.glob("*_test.exe"))[0]
        # The runner creates a missing prefix with the standard directory tree.
        subprocess.run([runner, "--prefix", self.template, probe, "--list"], env=self.env(),
                       capture_output=True, timeout=120)
        tests = self.template / "winetest"
        tests.mkdir(parents=True, exist_ok=True)
        for image in bindir.glob("*_test.exe"):
            dest = tests / image.name
            if not dest.exists():
                os.link(image, dest) if same_device(image, tests) else shutil.copy2(image, dest)
        self.counter = 0
        self.lock = threading.Lock()

    def env(self):
        # Results must not depend on where the machine is; a zone given by the caller holds.
        # A unit that starts itself without end must not fill the machine.
        return {"TRANSMUTE_TIME_ZONE": "UTC", "TRANSMUTE_MAX_PROCESSES": "64",
                "TRANSMUTE_COMMIT_LIMIT": "8192", **os.environ, "HOME": str(self.home), "CFFIXED_USER_HOME": str(self.home)}

    def clone(self):
        with self.lock:
            self.counter += 1
            dest = self.work / f"unit{self.counter}"
        # cp -c clones on APFS, so a fresh prefix per unit costs almost nothing.
        subprocess.run(["cp", "-cR", str(self.template), str(dest)], check=True)
        return dest


def same_device(a, b):
    try:
        return a.stat().st_dev == b.stat().st_dev
    except OSError:
        return False


def run_guest(args, prefix_dir, prefix, image, arguments, timeout):
    command = [args.runner, "--engine", args.engine, "--stats", "--prefix", prefix_dir,
               "--cwd", "C:\\winetest", "--env", "WINETEST_DEBUG=1", "--env", "WINETEST_COLOR=0",
               Path(prefix_dir) / "winetest" / image, *arguments]
    start = time.monotonic()
    # A session of its own, so that processes the unit leaves behind can be stopped with it.
    run = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=prefix.env(), start_new_session=True)
    timed_out = False
    try:
        out, err = run.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
    finally:
        stop_group(run.pid)
    if timed_out:
        out, err = run.communicate()
    return None if timed_out else run.returncode, out.decode(errors="replace"), err.decode(errors="replace"), \
        time.monotonic() - start, timed_out


def stop_group(leader):
    try:
        os.killpg(leader, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):  # nothing left, or only zombies
        pass


def list_units(args, prefix, image):
    prefix_dir = prefix.clone()
    try:
        code, out, err, _, timed_out = run_guest(args, prefix_dir, prefix, image, ["--list"], 120)
    finally:
        shutil.rmtree(prefix_dir, ignore_errors=True)
    if timed_out or "Valid test names:" not in out:
        reason = classify_error(err) or ("timeout" if timed_out else f"exit {code}")
        return None, reason
    names = out.split("Valid test names:", 1)[1].split()
    return names, None


def absent_dlls(args, image):
    """DLLs a program imports that Transmute does not provide (they stop it at load)."""
    run = subprocess.run([args.runner, "--inspect-imports", image], capture_output=True, timeout=60)
    if run.returncode:
        return []
    imports = json.loads(run.stdout)["imports"]
    return sorted({i["library"] for i in imports if i["binding"] == "external" and not i["delayed"]})


def classify_error(err):
    found = UNIMPLEMENTED.search(err)
    if found:
        return f"unimplemented {found.group('service')}"
    found = RUNNER_ERROR.search(err)
    if found:
        return found.group("message").strip()
    return None


def where(address):
    """Coarse location of a faulting guest address."""
    value = int(address, 16)
    if value < 0x10000:
        return "at a null address (often a call through a missing GetProcAddress result)"
    if 0x140000000 <= value < 0x150000000:
        return "in the test program"
    return "outside the test program"


def normalise(reason):
    """Group crash reasons: drop addresses and counts."""
    reason = re.sub(r"0x[0-9a-fA-F]+", "ADDR", reason)
    return re.sub(r"\b\d{3,}\b", "N", reason)[:160]


def parse(test, unit, code, out, err, elapsed, timed_out):
    result = {"test": test, "unit": unit, "seconds": round(elapsed, 1), "exit": code}
    summaries = [m.groupdict() for m in SUMMARY.finditer(out)]
    for field in ("executed", "todo", "failures", "skipped"):
        result[field] = sum(int(s[field] or 0) for s in summaries)
    result["processes"] = len(summaries)
    exceptions = list(EXCEPTION.finditer(out))
    missing = UNIMPLEMENTED.findall(err)
    stats = {}
    for line in err.splitlines():
        if line.startswith('{"host"'):
            try:
                stats = json.loads(line)
            except ValueError:
                pass
    result["fallback"] = stats.get("fallback", 0)
    error = classify_error(err)
    if timed_out:
        state = "timeout"
    elif missing:
        state = "unimplemented"
        result["service"] = missing[0]
    elif exceptions:
        state = "crash"
        error = f"unhandled exception {exceptions[0]['code'].lower()} {where(exceptions[0]['address'])}"
    elif code == 125 or (code is not None and code < 0) or not summaries:
        state = "crash"
        if code is not None and code < 0:
            error = error or f"host signal {-code}"
        error = error or ("no summary, exit %s" % code)
    elif result["failures"] or code != 0:
        state = "failed"
    elif not result["executed"] and result["skipped"]:
        state = "skipped"  # usually a GetProcAddress miss: the unit ran no checks
    else:
        state = "clean"
    if state == "failed" and not result["failures"]:
        result["failures"] = 1  # a non-zero exit without a counted failure still fails
    result["state"] = state
    if error and state in ("crash", "unimplemented", "timeout"):
        result["reason"] = normalise(error)
    return result


def run_unit(args, prefix, test, unit):
    prefix_dir = prefix.clone()
    try:
        code, out, err, elapsed, timed_out = run_guest(args, prefix_dir, prefix, f"{test}.exe", [unit],
                                                       args.timeout)
    finally:
        if not args.keep:
            shutil.rmtree(prefix_dir, ignore_errors=True)
    result = parse(test, unit, code, out, err, elapsed, timed_out)
    result["failing"] = [line[:240] for line in (out + "\n" + err).splitlines() if "Test failed" in line][:10]
    if args.logs:
        log = args.logs / f"{test}.{unit}.log"
        log.write_text(f"$ {test}.exe {unit}\nexit {code} after {elapsed:.1f}s\n--- stdout\n{out}\n--- stderr\n{err}")
    return result


def select(args, catalogue):
    """Turn the positional filters (dll, dll_test, dll:unit) into unit keys."""
    keys = []
    for test, units in catalogue.items():
        for unit in units or []:
            keys.append((test, unit))
    if args.quick:
        quick = set(json.loads(args.compare.read_text()).get("quick", [])) if args.compare else set()
        keys = [k for k in keys if unit_key(*k) in quick]
    if args.only:
        wanted = []
        for item in args.only:
            dll, _, unit = item.partition(":")
            test = dll if dll.endswith("_test") else f"{dll}_test"
            wanted += [k for k in keys if k[0] == test and (not unit or k[1] == unit)]
        keys = wanted
    return [k for k in keys if unit_key(*k) not in args.exclude_set]


def table(results):
    rows = {}
    for r in results["units"].values():
        dll = dll_of(r["test"])
        row = rows.setdefault(dll, {s: 0 for s in STATES} | {"units": 0, "executed": 0, "failures": 0})
        row["units"] += 1
        row[r["state"]] += 1
        row["executed"] += r.get("executed", 0)
        row["failures"] += r.get("failures", 0)
    for dll, reason in results.get("unlisted", {}).items():
        rows.setdefault(dll_of(dll), {s: 0 for s in STATES} | {"units": 0, "executed": 0, "failures": 0,
                                                                "unlisted": reason})
    return dict(sorted(rows.items()))


def report(results, out=sys.stdout, top=30):
    rows = table(results)
    total = {s: sum(r[s] for r in rows.values()) for s in (*STATES, "units", "executed", "failures")}
    print(f"Wine {results.get('wine', '?')} conformance tests under Transmute "
          f"({results.get('engine')}, {results.get('seconds', 0):.0f} s, {results.get('workers')} workers)", file=out)
    print(f"{total['units']} units: {total['clean']} clean, {total['skipped']} skipped every check, "
          f"{total['failed']} with failures, "
          f"{total['unimplemented']} stopped at a missing service, {total['crash']} crashed, "
          f"{total['timeout']} timed out. {total['executed']} checks executed, {total['failures']} failed.\n",
          file=out)
    print("| DLL | units | clean | all skipped | failed | missing svc | crash | timeout | checks | failures |", file=out)
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|", file=out)
    for dll, r in rows.items():
        if r.get("unlisted"):
            print(f"| {dll} | – | – | – | – | – | – | – | – | – (--list failed: {r['unlisted']}) |", file=out)
            continue
        print(f"| {dll} | {r['units']} | {r['clean']} | {r['skipped']} | {r['failed']} | {r['unimplemented']} | {r['crash']} | "
              f"{r['timeout']} | {r['executed']} | {r['failures']} |", file=out)
    print(f"| **total** | {total['units']} | {total['clean']} | {total['skipped']} | {total['failed']} | {total['unimplemented']} | "
          f"{total['crash']} | {total['timeout']} | {total['executed']} | {total['failures']} |\n", file=out)

    services = {}
    for key, r in results["units"].items():
        if r.get("service"):
            services.setdefault(r["service"], []).append(key)
    for dll, reason in results.get("unlisted", {}).items():
        m = re.match(r"unimplemented (\S+)", reason)
        if m:
            services.setdefault(m.group(1), []).append(f"{dll} (whole program)")
    ranked = sorted(services.items(), key=lambda kv: (-len(kv[1]), kv[0]))[:top]
    if ranked:
        print(f"Top {len(ranked)} missing services by units blocked:\n", file=out)
        print("| # | service | units | examples |", file=out)
        print("|---:|---|---:|---|", file=out)
        for i, (service, keys) in enumerate(ranked, 1):
            print(f"| {i} | `{service}` | {len(keys)} | {', '.join(keys[:3])} |", file=out)
        print(file=out)

    absent = {}
    for test, dlls in results.get("load_blockers", {}).items():
        for dll in dlls:
            absent.setdefault(dll, []).append(test)
    if absent:
        ranked = sorted(absent.items(), key=lambda kv: (-len(kv[1]), kv[0]))
        print(f"{len(results['load_blockers'])} test programs cannot load because they import "
              f"{len(absent)} DLLs Transmute does not provide:\n", file=out)
        print("| DLL | programs | examples |", file=out)
        print("|---|---:|---|", file=out)
        for dll, tests in ranked[:top]:
            print(f"| {dll} | {len(tests)} | {', '.join(tests[:3])} |", file=out)
        if len(ranked) > top:
            print(f"| … {len(ranked) - top} more, each blocking "
                  f"{max(len(t) for _, t in ranked[top:])} or fewer | | |", file=out)
        print(file=out)

    crashes = {}
    for key, r in results["units"].items():
        if r["state"] in ("crash", "timeout"):
            crashes.setdefault(r.get("reason", r["state"]), []).append(key)
    for dll, reason in results.get("unlisted", {}).items():
        if not re.match(r"unimplemented |.*unresolved import ", reason):
            crashes.setdefault(normalise(reason), []).append(f"{dll} (--list)")
    ranked = sorted(crashes.items(), key=lambda kv: (-len(kv[1]), kv[0]))[:15]
    if ranked:
        print("Most common crash and timeout causes:\n", file=out)
        print("| cause | units | examples |", file=out)
        print("|---|---:|---|", file=out)
        for cause, keys in ranked:
            print(f"| {cause} | {len(keys)} | {', '.join(keys[:3])} |", file=out)
        print(file=out)


# Units whose outcome depends on the host's GPU drivers rather than on the
# runtime: without MoltenVK, Wine's vulkan test skips after two checks (the
# GitHub macOS runner has no Vulkan driver). They are reported, not compared.
HOST_DEPENDENT_PROGRAMS = ("vulkan-1_test",)
TIMED_UNITS = ("kernel32_test:sync",)


def regressed_units(results, baseline):
    """Units that did worse than in the baseline, with a description of each."""
    flaky = set(baseline.get("flaky", []))
    flaky |= {k for k in list(results["units"]) + list(baseline["units"])
              if k.split(":")[0] in HOST_DEPENDENT_PROGRAMS}
    regressions = {}
    for key, now in results["units"].items():
        before = baseline["units"].get(key)
        if not before or key in flaky:
            continue
        if before["state"] == "clean" and now["state"] != "clean":
            regressions[key] = f"{key}: was clean, now {now['state']} {now.get('reason', '')}".rstrip()
        elif before["state"] in ("clean", "skipped", "failed") and now["state"] in ("crash", "timeout", "unimplemented"):
            regressions[key] = f"{key}: was {before['state']}, now {now['state']} {now.get('reason', '')}".rstrip()
        elif now["state"] in ("clean", "failed") and before["state"] in ("clean", "failed"):
            # A unit that gets further runs more checks and can report more
            # failures while passing more: compare passed checks, and count
            # added failures only when no checks were added to explain them.
            passed_before = before.get("executed", 0) - before.get("failures", 0)
            passed_now = now.get("executed", 0) - now.get("failures", 0)
            added = now.get("failures", 0) - before.get("failures", 0)
            # Some units loop until sound or data has arrived, so their number of
            # checks differs from run to run (quartz:mpegsplit 1024 to 1157).
            # Only a large drop in a unit without failures means lost checks.
            # kernel32:sync counts what threads do in a given time, and always fails a few.
            varies = key in TIMED_UNITS and added <= 0 or before["state"] == now["state"] == "clean"
            if varies and passed_now >= 0.75 * passed_before:
                continue
            if passed_now < passed_before or added > now.get("executed", 0) - before.get("executed", 0):
                regressions[key] = (f"{key}: passed {passed_before} -> {passed_now}, "
                                    f"failures {before['failures']} -> {now['failures']}")
    return regressions, flaky


def confirm(args, prefix, results, rounds=2):
    """Run units that regressed again, alone. A real regression fails every time.
    A unit that passes now depends on the load of the host: it is reported as
    unstable, and the checks that failed are shown in both cases."""
    baseline = json.loads(args.compare.read_text())
    found, _ = regressed_units(results, baseline)
    if len(found) > 25:
        return  # Something general is broken.
    jobs, args.jobs = args.jobs, 1
    results["unstable"] = {}
    show = lambda units, key: [print("   ", line) for line in units[key].get("failing", [])]
    for round_ in range(rounds):
        left, _ = regressed_units(results, baseline)
        if not left:
            break
        for key, line in left.items():
            print("worse than the baseline:", line)
            show(results["units"], key)
        again = run_keys(args, prefix, [tuple(k.split(":", 1)) for k in left], f"again {round_ + 1} ")
        still, _ = regressed_units({"units": again}, baseline)
        for key in left:
            if key not in still:
                results["units"][key] = again[key]
                results["unstable"][key] = left[key]
    args.jobs = jobs


def compare(results, baseline_path):
    baseline = json.loads(baseline_path.read_text())
    found, flaky = regressed_units(results, baseline)
    regressions = list(found.values())
    for test, reason in results.get("unlisted", {}).items():
        lost = [k for k, b in baseline["units"].items()
                if k.split(":")[0] == test and b["state"] in ("clean", "failed") and k not in flaky]
        if lost:
            regressions.append(f"{test}: --list now fails ({reason}); {len(lost)} units ran before")
    improved = [k for k, now in results["units"].items()
                if k in baseline["units"] and baseline["units"][k]["state"] != "clean" and now["state"] == "clean"]
    for line in results.get("unstable", {}).values():
        print("UNSTABLE, passed when run again alone:", line)
    for line in regressions:
        print("REGRESSION", line)
    if improved:
        print(f"{len(improved)} units now clean that were not in the baseline: {', '.join(improved[:20])}")
    print(f"compared {sum(1 for k in results['units'] if k in baseline['units'])} units with "
          f"{baseline_path.name}: {len(regressions)} regressions")
    return not regressions


def baseline_of(results, quick):
    """Our own measured numbers only: no Wine output is stored."""
    units = {}
    for key, r in sorted(results["units"].items()):
        entry = {"state": r["state"], "executed": r.get("executed", 0), "failures": r.get("failures", 0)}
        if r.get("service"):
            entry["service"] = r["service"]
        units[key] = entry
    return {"wine": results.get("wine"), "engine": results.get("engine"), "timeout": results.get("timeout"),
            "quick": quick, "flaky": results.get("flaky", []), "unlisted": results.get("unlisted", {}),
            "units": units}


def run_keys(args, prefix, keys, label=""):
    units, done = {}, 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        futures = {pool.submit(run_unit, args, prefix, t, u): (t, u) for t, u in keys}
        for future in concurrent.futures.as_completed(futures):
            t, u = futures[future]
            r = future.result()
            units[unit_key(t, u)] = r
            done += 1
            detail = r.get("reason") or r.get("service") or ""
            print(f"{label}[{done}/{len(keys)}] {t}:{u:24} {r['state']:13} {r['executed']:>7} checks "
                  f"{r['failures']:>5} failed {r['seconds']:>6.1f}s {detail}", flush=True)
    return dict(sorted(units.items()))


def write_baseline(args, prefix, results):
    """Choose a quick subset, drop units that change between runs, write the baseline."""
    # Clean units first (the main regression signal), then the rest by run time,
    # at most three per DLL, within the single-worker time budget.
    candidates = sorted((r for r in results["units"].values() if r["state"] in ("clean", "skipped", "failed")),
                        key=lambda r: (r["state"] != "clean", r["state"] != "failed", r["seconds"]))
    quick, spent, per_dll = [], 0.0, {}
    for r in candidates:
        dll = dll_of(r["test"])
        cost = r["seconds"] + 0.5  # launch and prefix clone
        if per_dll.get(dll, 0) >= 3 or spent + cost > args.quick_budget:
            continue
        quick.append((r["test"], r["unit"]))
        per_dll[dll] = per_dll.get(dll, 0) + 1
        spent += cost
    flaky = set()
    for round_ in range(args.stabilise):
        again = run_keys(args, prefix, [k for k in quick if unit_key(*k) not in flaky], f"stability {round_ + 1} ")
        for key, r in again.items():
            first = results["units"][key]
            if (r["state"], r["failures"], r["executed"] > 0) != \
                    (first["state"], first["failures"], first["executed"] > 0):
                flaky.add(key)
                print(f"unstable: {key} {first['state']}/{first['failures']} then {r['state']}/{r['failures']}")
    results["flaky"] = sorted(flaky)
    keys = sorted(unit_key(*k) for k in quick if unit_key(*k) not in flaky)
    args.write_baseline.parent.mkdir(parents=True, exist_ok=True)
    args.write_baseline.write_text(json.dumps(baseline_of(results, keys), indent=1) + "\n")
    print(f"{len(keys)} quick units (~{spent:.0f} s single-worker), {len(flaky)} unstable units dropped")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("runner", type=Path, nargs="?", help="build-*/transmute-win64")
    parser.add_argument("only", nargs="*", help="DLLs (kernel32), test programs (kernel32_test) or units (kernel32:file)")
    parser.add_argument("--bin", type=Path, default=root / "artifacts/win64/winetest/bin")
    parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
    parser.add_argument("--timeout", type=float, default=90, help="seconds per unit (default 90)")
    parser.add_argument("-j", "--jobs", type=int, default=1, help="parallel units (default 1)")
    parser.add_argument("--json", type=Path, help="write the full results here")
    parser.add_argument("--logs", type=Path, help="keep each unit's stdout and stderr in this directory")
    parser.add_argument("--keep", action="store_true", help="keep the per-unit prefixes")
    parser.add_argument("--compare", type=Path, help="baseline JSON; exit 1 on regressions")
    parser.add_argument("--quick", action="store_true", help="run only the baseline's quick subset")
    parser.add_argument("--write-baseline", type=Path, help="write a baseline from this run")
    parser.add_argument("--quick-budget", type=float, default=150,
                        help="seconds of single-worker run time for the baseline's quick subset")
    parser.add_argument("--stabilise", type=int, default=3, metavar="N",
                        help="with --write-baseline, re-run the quick subset N times and drop units that change")
    parser.add_argument("--exclude", type=Path, default=root / "tests/win64/winetest/exclude.txt")
    parser.add_argument("--report", type=Path, help="print the tables for an earlier --json and exit")
    parser.add_argument("--top", type=int, default=30)
    parser.add_argument("--quick-dlls", type=Path, metavar="BASELINE",
                        help="print the DLL names of a baseline's quick subset (for fetch-winetest.sh) and exit")
    args = parser.parse_args()

    if args.quick_dlls:
        quick = json.loads(args.quick_dlls.read_text()).get("quick", [])
        print(" ".join(sorted({dll_of(k.split(":")[0]) for k in quick})))
        return 0
    if args.report:
        report(json.loads(args.report.read_text()), top=args.top)
        return 0
    if not args.runner:
        parser.error("runner required")
    args.runner = args.runner.resolve(strict=True)
    bindir = args.bin.absolute()
    if not (bindir / ".complete").exists() or not any(bindir.glob("*_test.exe")):
        print(f"Wine test programs missing in {bindir}. Run scripts/win64/fetch-winetest.sh first.")
        return 77
    args.exclude_set = set()
    if args.exclude.is_file():
        for line in args.exclude.read_text().splitlines():
            line = line.split("#", 1)[0].strip()
            if line:
                args.exclude_set.add(line)
    if args.logs:
        args.logs.mkdir(parents=True, exist_ok=True)

    start = time.monotonic()
    work = Path(tempfile.mkdtemp(prefix="winetest-", dir=args.runner.parent))
    try:
        prefix = Prefix(args.runner, bindir, work)
        tests = sorted(p.stem for p in bindir.glob("*_test.exe"))
        if args.only:
            names = {(o.split(":")[0] if o.split(":")[0].endswith("_test") else o.split(":")[0] + "_test")
                     for o in args.only}
            missing = names - set(tests)
            if missing:
                print("no such test program:", ", ".join(sorted(missing)))
                return 2
            tests = [t for t in tests if t in names]
        if args.quick and args.compare:
            quick_tests = {k.split(":")[0] for k in json.loads(args.compare.read_text()).get("quick", [])}
            tests = [t for t in tests if t in quick_tests]
        catalogue, unlisted = {}, {}
        if args.quick and args.compare:
            # The baseline names the units; skip listing to keep the run short.
            for key in json.loads(args.compare.read_text()).get("quick", []):
                test, unit = key.split(":", 1)
                if test in tests:
                    catalogue.setdefault(test, []).append(unit)
            tests = []
        with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
            for test, (units, reason) in zip(tests, pool.map(lambda t: list_units(args, prefix, f"{t}.exe"), tests)):
                if units is None:
                    unlisted[test] = normalise(reason)
                    print(f"{test:28} --list failed: {reason}", flush=True)
                else:
                    catalogue[test] = [u for u in units if unit_key(test, u) not in args.exclude_set]
        keys = select(args, catalogue)
        if not keys and not unlisted:
            print("no units selected")
            return 77
        print(f"running {len(keys)} units from {len(catalogue)} programs with {args.jobs} workers", flush=True)
        load_blockers = {test: absent_dlls(args, bindir / f"{test}.exe") for test in unlisted
                         if "unresolved import" in unlisted[test]}
        results = {"load_blockers": load_blockers, "wine": (bindir / "VERSION").read_text().strip() if (bindir / "VERSION").exists() else None,
                   "engine": args.engine, "timeout": args.timeout, "workers": args.jobs,
                   "excluded": sorted(args.exclude_set), "unlisted": unlisted, "units": {}}
        results["units"] = run_keys(args, prefix, keys)
        if args.compare:
            confirm(args, prefix, results)
        results["units"] = dict(sorted(results["units"].items()))
        results["seconds"] = round(time.monotonic() - start, 1)
        if args.write_baseline:
            write_baseline(args, prefix, results)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
        else:
            print("prefixes kept in", work)

    if args.json:
        args.json.write_text(json.dumps(results, indent=1) + "\n")
    print()
    report(results, top=args.top)
    if args.write_baseline:
        print(f"baseline written to {args.write_baseline}")
    if args.compare:
        return 0 if compare(results, args.compare) else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
