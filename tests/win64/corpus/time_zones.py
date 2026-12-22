"""Compare local time in a guest with Python's own zone data, for several zones."""
from datetime import datetime, timedelta, timezone
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from zoneinfo import ZoneInfo

runner, fixture, scratch = map(Path, sys.argv[1:])
KEYS = {"UTC": "UTC", "Europe/Sofia": "FLE Standard Time", "America/New_York": "Eastern Standard Time",
        "Australia/Sydney": "AUS Eastern Standard Time", "Asia/Kolkata": "India Standard Time",
        "America/St_Johns": "Newfoundland Standard Time", "Europe/Dublin": "GMT Standard Time"}


def run(root, zone, engine="jit", *options):
    program = Path(root) / fixture.name
    shutil.copyfile(fixture, program)
    result = subprocess.run([runner, "--engine", engine, "--prefix", root, "--time-zone", zone, *options, program],
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    out = result.stdout.decode().replace("\r\n", "\n")
    assert result.returncode == 0, (zone, out[-300:], result.stderr[-300:])
    return out.splitlines()


def minutes(zone, at):
    return int(datetime.fromtimestamp(at, zone).utcoffset() / timedelta(minutes=1))


def changes(zone, year):
    """The two clock changes of a year as wall times before them, by half hour."""
    start = datetime(year, 1, 1, tzinfo=timezone.utc) - timedelta(days=1)
    found = {}
    for half in range(367 * 48):
        at = start + timedelta(minutes=30 * half)
        before, after = at.astimezone(zone).utcoffset(), (at + timedelta(minutes=30)).astimezone(zone).utcoffset()
        if before != after:
            wall = (at + timedelta(minutes=30)).replace(tzinfo=None) + before
            if wall.year == year:
                found["to daylight" if after > before else "to standard"] = wall
    return found


def expect(condition, *what):
    if not condition:
        raise SystemExit(f"time zones: {what}")


def verify(zone_name, lines):
    zone, key, now = ZoneInfo(zone_name), KEYS[zone_name], datetime.now(timezone.utc)
    field = {name: rest for name, _, rest in (line.partition(" ") for line in lines)}
    expect(field["key"] == key and field["current"] == key, zone_name, field["key"], field["current"])
    long_name = "Coordinated Universal Time" if key == "UTC" else key
    expect(field["standard"] == long_name and field["daylight"] == long_name.replace("Standard", "Daylight"), field)
    offsets = sorted({minutes(zone, datetime(now.year, month, 15, tzinfo=timezone.utc).timestamp())
                      for month in range(1, 13)})
    moves = changes(zone, now.year)
    current = minutes(zone, now.timestamp())
    state, bias, zero, daylight = (int(field["state"].split()[i]) for i in (0, 2, 3, 4))
    expect(bias == -offsets[0] and not zero, field["state"])
    expect(state == (0 if not moves else 2 if current != offsets[0] else 1), field["state"])
    if moves:
        expect(daylight == offsets[0] - offsets[1], field["state"])
    for line in lines:
        for name in ("to standard", "to daylight"):
            if not line.startswith(name):
                continue
            if name not in moves:
                expect(line == f"{name} 0-0-0 00:00:00", line)
                continue
            rule, clock = line[len(name) + 1:].split()
            month, weekday, week = map(int, rule.split("-"))
            wall = moves[name]
            nth = (wall.day - 1) // 7 + 1
            last = (wall + timedelta(days=7)).month != wall.month
            expect(month == wall.month and weekday == wall.isoweekday() % 7 and clock == f"{wall:%H:%M:%S}" and
                   (week == nth or (week == 5 and last)), line, wall)
    expect(int(field["now"]) == current and int(field["files"]) == current, field["now"], field["files"], current)
    expect(int(field["timezone"]) == -offsets[0] * 60, field["timezone"])
    expect(lines[-1] == f"child {bias} {key}", lines[-1])
    seen = 0
    for line in lines:
        if line.startswith("w "):
            at, offset = map(int, line.split()[1:])
            expect(minutes(zone, at) == offset, zone_name, line, minutes(zone, at))
            seen += 1
        elif line.startswith("c "):
            _, at, dst, rest = line.split(" ", 3)
            when = datetime.fromtimestamp(int(at), zone)
            summer = minutes(zone, int(at)) != offsets[0]
            name = long_name.replace("Standard", "Daylight") if summer else long_name
            expect(int(dst) == summer and rest == f"{when:%Y-%m-%d %H:%M %z} {name}", line, when)
            seen += 1
    expect(seen > 2900, seen)
    expect("2006 4-0-1 02:00:00" in lines and "2007 3-0-2 02:00:00" in lines and "unknown 0 2" in lines, lines[-6:])
    return field["display"]


with tempfile.TemporaryDirectory(dir=scratch) as root:
    # One prefix for all: every run enters its own zone.
    for name in KEYS:
        print(name, verify(name, run(root, name, "interp" if name == "Europe/Sofia" else "jit")))
    # TZ overrides the system's zone for the C runtime only, with American dates.
    lines = run(root, "Europe/Sofia", "jit", "--env", "TZ=XST8XDT")
    pacific = ZoneInfo("America/Los_Angeles")
    checked = 0
    for line in lines:
        if line.startswith("c "):
            _, at, dst, rest = line.split(" ", 3)
            when = datetime.fromtimestamp(int(at), pacific)
            summer = minutes(pacific, int(at)) == -420
            expect(int(dst) == summer and rest == f"{when:%Y-%m-%d %H:%M %z} {'XDT' if summer else 'XST'}", line, when)
            checked += 1
    expect(checked == 1460 and "timezone 28800" in lines and "key FLE Standard Time" in lines, checked)
    failed = subprocess.run([runner, "--time-zone", "Nowhere/Land", fixture], capture_output=True)
    expect(failed.returncode and b"unknown time zone" in failed.stderr, failed)
