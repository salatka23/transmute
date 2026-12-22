"""Run owned PE programs with isolated prefixes and compare observable state."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


EXPECTED = {
    "once": b"InitOnce retry, async winner and waiting worker OK\n",
    "compat_kernel": b"profiles, atoms, services and process state OK\n",
    "compat_fiber": b"fibers switch, preserve state and exit OK\n",
    "compat_security": b"security identifiers, ACLs and descriptors OK\n",
    "compat_crypto": b"certificates, DPAPI, NTLM sealing and socket notifications OK\n",
    "compat_extra": b"search paths, volumes, contexts and process memory OK\n",
    "compat_core": b"WinRT strings, activation contexts, NT strings and legacy files OK\n",
    "compat_apps": b"application startup services OK\n",
    "extended": b"",
    "unwind": b"",
    "consolidate": b"",
    "target_context": b"",
    "foreign_unwind": b"foreign unwind records and exit from a termination handler OK\n",
    "compat_display": b"no display driver: D3DKMT, display config and SetupAPI report absence\n",
    "cxx_client": b"C++ exceptions across a DLL and native callback OK\n",
    "cxx_eh": b"MS x64 typed catches, base adjustment and unwind order OK\n",
    "filters": b"exception filters, thread modes and diagnostics OK\n",
    "step": b"Single-step retirement and retry OK\n",
    "context": b"x87 context and YMM preservation OK\n",
    "computation": b"",
    "search": b"",
    "com": b"COM apartments, GUIDs and reentrant drop target OK\n",
    "clipboard": b"Guest clipboard, ownership and notifications OK\n",
    "text": b"GUI text alignment and clipping OK\n",
    "related": b"GUI related windows and theme state OK\n",
    "events": b"GUI timers and scroll state OK\n",
    "classes": b"GUI registered class lifetimes OK\n",
    "window_owner": b"GUI window ownership OK\n",
    "dialog_acp": b"GUI ANSI dialogs OK\n",
    "progress": b"GUI progress bars OK\n",
    "tree": b"GUI tree views OK\n",
    "listbox": b"GUI list boxes OK\n",
    "message_acp": b"GUI ANSI and Unicode messaging OK\n",
    "listview": b"GUI list views and headers OK\n",
    "listedit": b"GUI list mouse and editing OK\n",
    "combo": b"GUI combo boxes OK\n",
    "accelerators": b"GUI accelerator tables OK\n",
    "rebar": b"GUI rebars and toolbars OK\n",
    "buttons": b"GUI dialog buttons and integers OK\n",
    "faces": b"GUI faces OK\n",
    "controls": b"GUI common controls OK\n",
    "subclass": b"GUI subclass chains OK\n",
    "icons": b"GUI icons and guest cursors OK\n",
    "bitmaps": b"GUI bitmaps and image lists OK\n",
    "geometry": b"Direct2D geometry and DrawText OK\n",
    "d2d": b"Direct2D DC draw and text OK\n",
    "canvas": b"Direct2D canvas OK\n",
    "owndc": b"window device contexts OK\n",
    "uniscribe": b"Uniscribe OK\n",
    "dwrite": b"DirectWrite layout and hit tests OK\n",
    "ime": b"GUI input composition and cancellation OK\n",
    "regions": b"GUI clipping and redraw OK\n",
    "hooks": b"GUI thread hooks OK\n",
    "tips": b"GUI tab tooltips OK\n",
    "taskdlg": b"GUI task dialog callbacks OK\n",
    "family": b"GUI CoreText family callbacks OK\n",
    "drag": b"GUI private drag and mouse tracking OK\n",
    "fonts": b"GUI font metrics and selection OK\n",
    "dialogs": b"GUI resource dialogs OK\n",
    "menus": b"GUI menus, commands and resources OK\n",
    "associations": b"private shell associations OK\n",
    "shell": b"shell paths, argv and module addresses OK\n",
    "desktop": b"GUI virtual desktop, position and controls OK\n",
    "window": b"GUI callbacks, paint and pixels OK\n",
    "edit": b"GUI Unicode edit, save and reopen OK\n",
    "attach_lock": b"thread attach waits, the owner continues\n",
    "threads_tls": b"worker=566 TLS=100 slots FLS=2 TEB isolated\n",
    "jit_smc": (Path(__file__).parents[1] / "fx/corpus/expected/jit_smc.txt").read_text(encoding="utf-8").replace("\n", "\r\n").encode(),
    "seh_callback": b"SEH across two native callbacks OK\n",
    "stack_guard": b"Recoverable guest stack overflows OK\n",
    "nt_io": b"NT I/O, offsets, APCs, ports and pipes OK\n",
    "guest_identity": b"Guest machine and DOS devices OK\n",
    "wait_timer": b"Waitable timers, reset, cancellation and APC delivery OK\n",
    "rmw": b"RMW access records and guard retry OK\n",
    "targets": b"Branch targets and access records OK\n",
    "umip": b"UMIP and descriptor privilege checks OK\n",
    "seh": b"SEH filter/finally/handler=123 VEH=1 AV=write guard=once\n",
    "file_io": b"file bytes=200004 offset=123456 Unicode OK\n",
    "release_thread": b"worker released DLL, status and detach sequence OK\n",
    "delay": b"guest delay load and missing optional DLL OK\n",
    "exit_table": b"DLL-owned exit table OK\n",
    "stl_sync": b"C++ locks, conditions and thread lifecycle OK\n",
    "nt_close": b"NT handles and Win32 status isolation OK\n",
    "duplicate_disk": b"Duplicated disk handles and sections OK\n",
    "crt_collections": b"CRT spans, nested search, sort and per-thread sequences OK\n",
    "type_names": b"scoped CRT type name cache cleanup OK\n",
    "descriptor": b"guest security descriptor fields OK\n",
    "psapi": b"PSAPI names, handles, module extents and truncation OK\n",
    "snapshots": b"Toolhelp frozen processes, threads, heaps and modules OK\n",
    "bool_width": b"Win64 BOOL stack argument width OK\n",
    "thread_context": b"Win64 thread contexts OK\n",
    "thread_handles": b"Thread handles, names and virtual processor preferences OK\n",
    "thread_times": b"thread CPU times and guest priorities OK\n",
    "tso_order": b"TSO message passing between guest threads OK\n",
    "desktop_services": b"GLU projection, serial team and offline devices OK\n",
    "crt_env": b"guest FILE and environment OK\r\nbinary LF\n",
    "crt_float": b"CRT decimal parsing, rounding and scalar math OK\n",
    "processor": b"Eight virtual processors agree across x64, Win32 and thread creation\n",
    "crt_numbers": b"CRT integer ranges, bases and errno OK\n",
    "crt_strings": b"bounded CRT strings at 4 KiB page ends OK\n",
    "crt_startup": b"CRT heap, locks, argv, environment and exit tables OK\n",
    "crt_versions": b"versioned CRT and scalar XMM math OK\n",
    "crt_cmdline": b"CRT command line data exports OK\n",
    "system_exports": b"system module exports and ordinals OK\n",
    "modules": b"DLL 108/73; callbacks 2; Win64 OK\n",
}


def run(runner, image, scratch, signing_wrapper=None):
    states = []
    expected = EXPECTED[image.stem]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(prefix="prefix-", dir=scratch) as root:
            cmd = [runner, "--engine", engine, "--stats", "--prefix", root,
                   "--process-id", "4", image] # both engines must see the same process
            if signing_wrapper:
                cmd = ["sh", signing_wrapper, runner, scratch, *cmd[1:]]
            env = os.environ.copy()
            if image.stem in ("window", "edit", "desktop", "fonts", "family", "drag", "taskdlg", "tips", "hooks", "geometry", "d2d", "canvas", "owndc", "uniscribe", "dwrite", "ime", "regions", "menus", "dialogs", "bitmaps", "icons", "buttons", "classes", "message_acp", "listbox", "tree", "progress", "dialog_acp", "window_owner", "listview", "listedit", "combo", "accelerators", "rebar", "controls", "subclass", "events", "related", "text", "clipboard", "com", "faces"):
                home = Path(root) / ".home"
                home.mkdir()
                env.update(HOME=str(home), CFFIXED_USER_HOME=str(home))
            result = subprocess.run(cmd, env=env, capture_output=True, timeout=25)
            assert result.returncode == 0, (cmd, result)
            assert result.stdout == expected, (cmd, result)
            # The ad-hoc signing utility can also write diagnostics to stderr.
            reports = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b"{")]
            assert len(reports) == 1, result.stderr
            s = reports[0]
            assert s["exit_code"] == 0, s
            if image.stem in ("computation", "extended", "search"):
                assert s["services"] == 0 and s["cpu"]["gpr"][0] == 0, s
                assert len(s["cpu"]["ymm_hi"]) == 512, s
            else:
                assert s["services"] > 0, s
            if image.stem in ("window", "edit"):
                assert s["windows"] == (1 if image.stem == "window" else 3), s
                assert s["callbacks"] >= 14 and s["messages"] >= 14, s
                assert s["appkit_events"] >= 3 and s["paints"] >= 2, s
                if image.stem == "edit":
                    assert (Path(root) / "editor-π.txt").read_bytes() == "Hi Ω🚀\r\nFX".encode("utf-16le")
            if image.stem in ("fonts", "bitmaps", "icons", "text"):
                assert s["windows"] == s["callbacks"] == 0, s
            if image.stem in ("d2d", "geometry"):
                assert s["windows"] == 0 and s["live_d2d_objects"] == s["live_dwrite_objects"] == 0, s
            if image.stem == "canvas":
                assert s["windows"] == 1 and s["live_d2d_objects"] == 0, s
            if image.stem == "dwrite":
                assert s["windows"] == 0 and s["live_dwrite_objects"] == 0 and s["services"] >= 40, s
            if image.stem == "ime":
                assert s["windows"] == 1 and s["callbacks"] >= 10, s
            if image.stem == "regions":
                assert s["windows"] == 1 and s["paints"] >= 1 and s["callbacks"] >= 10, s
            if image.stem == "hooks":
                assert s["windows"] == 1 and s["callbacks"] >= 23 and s["messages"] >= 13, s
            if image.stem == "tips":
                assert s["windows"] == 3 and s["callbacks"] == 0 and s["paints"] >= 1, s
            if image.stem == "taskdlg":
                assert s["windows"] == 8 and s["callbacks"] >= 7 and s["messages"] >= 68, s
            if image.stem == "family":
                assert s["windows"] == 0 and s["callbacks"] >= 2, s
            if image.stem == "drag":
                assert s["windows"] == 1 and s["messages"] >= 8 and s["appkit_events"] >= 1, s
            if image.stem == "dialogs":
                assert s["windows"] == 10 and s["callbacks"] >= 29 and s["paints"] >= 4, s
            if image.stem == "menus":
                assert s["windows"] == 1 and s["callbacks"] >= 8, s
            if image.stem == "com":
                assert s["windows"] == s["workers"] == 1 and s["callbacks"] >= 7, s
            if image.stem == "clipboard":
                assert s["windows"] == s["workers"] == 1, s
            if image.stem == "related":
                assert s["windows"] == 4 and s["callbacks"] >= 55, s
            if image.stem == "events":
                assert s["windows"] == 1 and s["callbacks"] >= 9 and s["appkit_events"] >= 2, s
            if image.stem == "accelerators":
                assert s["windows"] == 1 and s["callbacks"] >= 28 and s["messages"] >= 28, s
            if image.stem == "combo":
                assert s["windows"] == 8 and s["callbacks"] >= 20, s
                assert s["messages"] >= 140 and s["paints"] >= 2, s
            if image.stem == "rebar":
                assert s["windows"] == 10 and s["callbacks"] >= 25, s
                assert s["messages"] >= 165 and s["paints"] >= 1, s
            if image.stem == "listview":
                assert s["windows"] == 5 and s["callbacks"] >= 25, s
                assert s["messages"] >= 120 and s["paints"] >= 1, s
            if image.stem == "classes":
                assert s["workers"] == 3 and not s["exceptions"], s
            if image.stem == "controls":
                assert s["windows"] == 3 and s["paints"] >= 2 and s["callbacks"] >= 8, s
            if image.stem == "subclass":
                assert s["windows"] == 1 and s["callbacks"] >= 22 and s["messages"] >= 11, s
            if image.stem == "desktop":
                assert s["windows"] == 3 and s["callbacks"] > 0 and s["messages"] > 0, s
            if image.stem == "shell":
                assert (Path(root) / "Users/Transmute/AppData/Roaming").is_dir()
            if image.stem == "once":
                assert s["workers"] == 1 and s["callbacks"] == 2, s
            if image.stem == "processor":
                assert s["workers"] == 9 and s["cpu"]["tsc_aux"] == 0 and not s["exceptions"], s
            if image.stem == "stl_sync":
                assert s["workers"] == 3 and not s["exceptions"], s
            if image.stem == "window_owner":
                assert s["workers"] == 1, s
            if image.stem == "threads_tls":
                assert s["workers"] == 1 and s["tls_callbacks"] == 4, s
            if image.stem == "file_io":
                data = bytes(((i * 7) ^ (i >> 8)) & 255 for i in range(200000))
                assert (Path(root) / "資料/café-π.bin").read_bytes() == data + b"tail"
            if image.stem == "step":
                assert s["exceptions"] == s["callbacks"] == 9, s
            if image.stem == "context":
                assert s["exceptions"] == 1 and s["callbacks"] == 1, s
            if image.stem == "filters":
                assert s["workers"] == s["exceptions"] == 1 and s["callbacks"] == 4, s
            if image.stem == "cxx_client":
                assert s["exceptions"] == 3 and s["callbacks"] >= 21, s
                assert s["dll_attaches"] == s["dll_detaches"] == 1 and s["relocations"] >= 1, s
            if image.stem == "cxx_eh":
                assert s["exceptions"] == 3 and s["callbacks"] >= 21, s
            if image.stem == "unwind":
                assert s["exceptions"] == 1 and s["callbacks"] == 6, s
            if image.stem == "thread_context":
                assert s["workers"] == 3 and not s["exceptions"], s
            if image.stem == "wait_timer":
                assert s["workers"] == s["callbacks"] == 1 and not s["exceptions"], s
            if image.stem == "nt_io":
                assert not s["exceptions"] and s["callbacks"] == 3, s
                assert (Path(root) / "nt-Ω.bin").read_bytes() == b"abcXYZ++"
            if image.stem == "stack_guard":
                assert s["workers"] == 1 and s["exceptions"] == 3, s
            if image.stem == "seh_callback":
                assert s["exceptions"] == 1 and s["callbacks"] == 7, s
            if image.stem == "umip":
                assert s["exceptions"] == s["callbacks"] == 12, s
            if image.stem == "targets":
                assert s["exceptions"] == s["callbacks"] == 27, s
            if image.stem == "rmw":
                assert s["exceptions"] == s["callbacks"] == 8, s
            if image.stem == "seh":
                assert s["exceptions"] == 4, s
            if image.stem == "jit_smc" and engine == "jit":
                assert s["invalidations"] >= 2000, s
                # Six two-op calls, 2,000 rewrites, 102 generated loops
                # (4 fixed ops plus 5 per iteration), one tail call and
                # three two-op calls after release or recommit.
                generated = 2 * (6 + 2000 + 1 + 3) + 4 * 102 + 5 * 3000
                assert s["guest_jit_instructions"] == generated, s
                assert 2000 <= s["guest_jit_blocks"] <= s["translations"], s
            if image.stem == "snapshots":
                assert s["workers"] == s["dll_attaches"] == s["dll_detaches"] == 1, s
                assert not s["exceptions"], s
            if image.stem == "release_thread":
                assert s["workers"] == 2 and s["dll_attaches"] == s["dll_detaches"] == 1, s
                if engine == "jit":
                    assert s["guest_jit_instructions"] == 4 and s["guest_jit_blocks"] == 2, s
            if image.stem == "modules" or engine == "interp":
                assert s["guest_jit_instructions"] == s["guest_jit_blocks"] == 0, s
            if image.stem == "delay":
                assert s["dll_attaches"] == s["dll_detaches"] == 1, s
            if image.stem == "exit_table":
                assert s["dll_attaches"] == s["dll_detaches"] == 2, s
            if image.stem == "modules":
                assert s["callbacks"] >= 2 and s["dll_attaches"] == s["dll_detaches"] == 2 and s["relocations"] >= 1, s
            if engine == "jit":
                assert s["jit_blocks"] > 0 and s["jit_instructions"] > 0, s
                assert s["fallback"] == s["interpreted"] == 0, s
            else:
                assert s["jit_blocks"] == s["jit_instructions"] == 0 and s["interpreted"] > 0, s
            print(f"{image.name} {engine} exit=0 services={s['services']} callbacks={s['callbacks']} "
                  f"jit={s['jit_instructions']} fallback={s['fallback']}")
            states.append(s["cpu"])
    assert states[0] == states[1], states


if __name__ == "__main__":
    run(*map(Path,sys.argv[1:]))
