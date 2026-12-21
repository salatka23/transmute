"""Launch-inclusive measurement for matched ARM64 and AMD64 applications."""

import os
import signal
import statistics
import subprocess
import tempfile
import time

MODES = ("cold", "warm", "interp")


def timeout(*unused):
    raise TimeoutError("application exceeded its per-process time limit")


def launch(command, work, env):
    # wait4 gives this process's peak RSS. RUSAGE_CHILDREN would retain
    # the maximum from previous samples. Darwin reports ru_maxrss in bytes.
    with tempfile.TemporaryFile(dir=work) as out, tempfile.TemporaryFile(dir=work) as err:
        started = time.monotonic_ns()
        child = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                                 stdout=out, stderr=err)
        signal.alarm(120)
        try:
            _, status, usage = os.wait4(child.pid, 0)
            elapsed = time.monotonic_ns() - started
            child.returncode = os.waitstatus_to_exitcode(status)
        finally:
            signal.alarm(0)
            if child.returncode is None:
                child.kill()
                child.wait()
        out.seek(0)
        err.seek(0)
        stdout, stderr = out.read(), err.read()
    if child.returncode:
        raise RuntimeError((command[0], child.returncode, stdout[:128], stderr[-560:]))
    return {"ns": elapsed, "rss_bytes": usage.ru_maxrss,
            "user_ns": round(usage.ru_utime*1e9), "system_ns": round(usage.ru_stime*1e9),
            "involuntary_switches": usage.ru_nivcsw, "voluntary_switches": usage.ru_nvcsw}, stdout, stderr


def summary(samples, mode):
    rows = [item[mode] for item in samples]
    med = statistics.median
    rates = [row["percent"] for row in rows]
    low, _, high = statistics.quantiles(rates, n=4, method="inclusive")
    return dict(mode=mode, pairs=len(rows), native_ms=med(r["native"]["ns"] for r in rows)/1e6,
                windows_ms=med(r["windows"]["ns"] for r in rows)/1e6, percent=med(rates),
                q1=low, q3=high, min_percent=min(rates), max_percent=max(rates),
                native_peak_bytes=max(r["native"]["rss_bytes"] for r in rows),
                windows_peak_bytes=max(r["windows"]["rss_bytes"] for r in rows),
                restored_median=med(r["windows"]["persistent_hits"] for r in rows),
                jit_total=sum(r["windows"]["jit_instructions"] for r in rows),
                native_links_total=sum(r["windows"]["native_links"] for r in rows),
                interpreter_total=sum(r["windows"]["interpreted"] for r in rows),
                fallback_total=sum(r["windows"]["fallback"] for r in rows))
