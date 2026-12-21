// Services that unmodified desktop programs reach at startup, checked
// against their Microsoft Learn contracts: rpcrt4 UUIDs, the KernelBase-only
// address waits, absent multimedia devices, trustees, session notification,
// RegOpenCurrentUser, shell32's undecorated ANSI names and the up-down
// control. Every entry point is resolved dynamically, as the programs do.
#include "api.h"

typedef unsigned char u8;
typedef struct { u32 a; u16 b, c; u8 d[8]; } uuid;
typedef struct { void* multiple; u32 operation, form, type; void* name; } trustee;
// Unprototyped pointers keep the dynamic calls short; every argument is
// an integer or pointer, which the x64 convention passes alike.
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"
typedef u64 (*fn)();

static handle module(const char* name) {
    u16 wide[64];
    unsigned i = 0;
    for (; name[i] && i < 63; ++i) wide[i] = (u16)name[i];
    wide[i] = 0;
    return LoadLibraryW(wide);
}

static fn get(const char* dll, const char* name) { return (fn)GetProcAddress(module(dll), name); }

static int equal(const char* a, const char* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int wequal(const u16* a, const char* b) {
    for (; *a && *a == (u16)*b; ++a, ++b) {}
    return *a == (u16)*b;
}

int entry(void) {
    // rpcrt4: a random (version 4, RFC variant) UUID and its string form.
    fn create = get("rpcrt4", "UuidCreate"), to_string = get("rpcrt4", "UuidToStringA");
    fn from_string = get("rpcrt4", "UuidFromStringA"), free_string = get("rpcrt4", "RpcStringFreeA");
    if (!create || !to_string || !from_string || !free_string) return 1;
    uuid first, second, parsed;
    if (create(&first) || create(&second) || (first.c >> 12) != 4 || (first.d[0] & 0xc0) != 0x80 ||
        (first.a == second.a && first.b == second.b)) return 2;
    char* text = 0;
    if (to_string(&first, &text) || !text || text[8] != '-' || text[36] != 0 ||
        from_string(text, &parsed) || parsed.a != first.a || parsed.c != first.c || parsed.d[7] != first.d[7] ||
        free_string(&text) || text) return 3;
    uuid known;
    if (from_string("6B29FC40-CA47-1067-B31D-00DD010662DA", &known) || known.a != 0x6b29fc40 ||
        known.b != 0xca47 || known.c != 0x1067 || known.d[0] != 0xb3 || known.d[7] != 0xda ||
        from_string("6B29FC40-CA47-1067-B31D-00DD010662D", &known) != 1705) return 4;

    // Only KernelBase exports the address waits; programs probe kernel32.
    handle kernel = GetModuleHandleW(W("kernel32.dll"));
    handle synch = GetModuleHandleW(W("api-ms-win-core-synch-l1-2-0.dll"));
    SetLastError(0);
    if (!kernel || GetProcAddress(kernel, "WaitOnAddress") || GetLastError() != 127 ||
        !GetProcAddress(kernel, "WaitForSingleObject")) return 5;
    if (!synch || !GetProcAddress(synch, "WaitOnAddress") || !GetProcAddress(synch, "WakeByAddressAll") ||
        !GetModuleHandleW(W("kernelbase")) || !GetModuleHandleW(W("ntdll"))) return 6;

    // winmm: no MIDI, mixer, joystick or wave input devices, no timer events.
    u8 caps[256];
    u32 preferred = 7, flags = 7;
    if (get("winmm", "midiOutGetNumDevs")() || get("winmm", "midiInGetNumDevs")() ||
        get("winmm", "mixerGetNumDevs")() || get("winmm", "midiInGetDevCapsA")(~0u, caps, 64) != 2 ||
        get("winmm", "waveInGetDevCapsW")(0, caps, 80) != 2 || get("winmm", "joyGetPosEx")(0, caps) != 167 ||
        get("winmm", "timeSetEvent")(10, 1, (void*)1, 0, 1) || get("winmm", "timeKillEvent")(5) != 97 ||
        get("winmm", "waveOutMessage")(~0ull, 0x2015, &preferred, &flags) || preferred || flags) return 7;

    // dbghelp cannot write a minidump of a guest process.
    if (get("dbghelp", "MiniDumpWriteDump")(GetCurrentProcess(), 1, 0, 0, 0, 0, 0)) return 8;

    // Trustees reference the SID; nothing is copied.
    trustee t = {(void*)1, 9, 9, 9, 0};
    u8 sid[16] = {1};
    get("advapi32", "BuildTrusteeWithSidW")(&t, sid);
    if (t.multiple || t.operation || t.form || t.type || t.name != sid ||
        get("advapi32", "GetTrusteeFormW")(&t) != 0 || get("advapi32", "GetTrusteeNameW")(&t) != (u64)sid)
        return 9;
    get("advapi32", "BuildTrusteeWithNameA")(&t, "Everyone");
    if (t.form != 1 || !equal(t.name, "Everyone")) return 10;

    handle user = 0;
    if (get("advapi32", "RegOpenCurrentUser")(0x20019, &user) || !user ||
        get("advapi32", "RegCloseKey")(user)) return 11;

    SetLastError(0);
    if (get("wtsapi32", "WTSRegisterSessionNotification")(0, 0) || GetLastError() != 1400) return 12;

    // SHELL32's pre-Unicode names are its ANSI functions.
    if (!get("shell32", "SHGetFileInfo") || get("shell32", "SHGetFileInfo") != get("shell32", "SHGetFileInfoA"))
        return 13;

    // CreateUpDownControl (COMCTL32 ordinal 16) with a UDS_SETBUDDYINT buddy.
    fn create_window = get("user32", "CreateWindowExW"), send = get("user32", "SendMessageW");
    fn text_of = get("user32", "GetWindowTextW"), destroy = get("user32", "DestroyWindow");
    fn updown = (fn)GetProcAddress(module("comctl32"), (const char*)16);
    if (!updown || updown != get("comctl32", "CreateUpDownControl")) return 14;
    handle parent = (handle)create_window(0, W("Static"), W(""), 0x80000000u, 0, 0, 200, 100, 0, 0, 0, 0);
    handle buddy = (handle)create_window(0, W("Edit"), W(""), 0x50000000u, 0, 0, 80, 20, parent, 0, 0, 0);
    if (!parent || !buddy) return 15;
    handle spin = (handle)updown(0x50000002u, 80, 0, 16, 20, parent, 7, 0, buddy, 2000, 0, 1500);
    u16 shown[16];
    if (!spin || (handle)send(spin, 0x46a, 0, 0) != buddy || send(spin, 0x466, 0, 0) != (2000u | (0u << 16)) ||
        send(spin, 0x468, 0, 0) != 1500 || !text_of(buddy, shown, 16) || !wequal(shown, "1,500")) return 16;
    if (send(spin, 0x467, 0, 2500) != 1500 || send(spin, 0x472, 0, 0) != 2000 ||
        !text_of(buddy, shown, 16) || !wequal(shown, "2,000")) return 17;
    int low = 1, high = 1;
    send(spin, 0x46f, (u64)-5, 5);
    send(spin, 0x470, (u64)&low, (u64)&high);
    if (low != -5 || high != 5 || send(spin, 0x472, 0, 0) != 5 || send(spin, 0x46d, 16, 0) != 10 ||
        !text_of(buddy, shown, 16) || !wequal(shown, "0x0005")) return 18;
    if (!destroy(parent)) return 19;
    return PRINT("application startup services OK\n") ? 0 : 20;
}
