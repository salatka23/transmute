// Services that unmodified desktop programs reach at startup, checked
// against their Microsoft Learn contracts: rpcrt4 UUIDs, the KernelBase-only
// address waits, absent multimedia devices, trustees, session notification,
// RegOpenCurrentUser, shell32's undecorated ANSI names, the up-down
// control, shlwapi string/path helpers, CRT command-line and path data,
// the NUL device, NtQueryObject, netapi32, IsTextUnicode, a 1 TiB
// reservation and BITMAPV4HEADER sections. Every entry point is resolved
// dynamically, as the programs do.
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

    // winmm: the MIDI synthesizer, no mixer, joystick or input devices, and a timer that sets an event.
    u8 caps[256];
    u32 preferred = 7, flags = 7;
    handle fired = CreateEventW(0, 0, 0, 0);
    if (get("winmm", "midiOutGetNumDevs")() != 1 || get("winmm", "midiInGetNumDevs")() ||
        get("winmm", "mixerGetNumDevs")() || get("winmm", "midiInGetDevCapsA")(~0u, caps, 64) != 2 ||
        get("winmm", "waveInGetDevCapsW")(0, caps, 80) != 2 || get("winmm", "joyGetPosEx")(0, caps) != 167 ||
        get("winmm", "timeKillEvent")(5) != 97 || !get("winmm", "timeSetEvent")(10, 1, fired, 0, 0x10) ||
        WaitForSingleObject(fired, 10000) || !CloseHandle(fired) ||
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

    // shlwapi string helpers (Notepad4, Ditto).
    const u16* hello = W("Hello World");
    u16 buffer[300];
    if (get("shlwapi", "StrChrW")(hello, 'o') != (u64)(hello + 4) ||
        get("shlwapi", "StrRChrW")(hello, 0, 'o') != (u64)(hello + 7) ||
        get("shlwapi", "StrRChrW")(hello, hello + 5, 'o') != (u64)(hello + 4) ||
        get("shlwapi", "StrStrIW")(hello, W("WORLD")) != (u64)(hello + 6) ||
        get("shlwapi", "StrStrW")(hello, W("WORLD")) || get("shlwapi", "StrChrIA")("abc", 'B') == 0) return 21;
    static u16 padded[] = {' ', ' ', 'x', 'y', ' ', 0};
    if (!get("shlwapi", "StrTrimW")(padded, W(" ")) || !wequal(padded, "xy") ||
        get("shlwapi", "StrTrimW")(padded, W(" "))) return 22;
    static u16 small[4] = {'a', 'b', 0};
    if (get("shlwapi", "StrCatBuffW")(small, W("cde"), 4) != (u64)small || !wequal(small, "abc")) return 23;
    fn byte_size = get("shlwapi", "StrFormatByteSizeW"), kb_size = get("shlwapi", "StrFormatKBSizeW");
    if (!byte_size(1340ull, buffer, 32) || !wequal(buffer, "1.30 KB") || !byte_size(532ull, buffer, 32) ||
        !wequal(buffer, "532 bytes") || !byte_size(2400016ull, buffer, 32) || !wequal(buffer, "2.28 MB") ||
        !kb_size(2147483647ull, buffer, 32) || !wequal(buffer, "2,097,152 KB")) return 24;

    // shlwapi path helpers.
    static u16 path[300] = {'a', ' ', 'b', 0};
    if (!get("shlwapi", "PathQuoteSpacesW")(path) || !wequal(path, "\"a b\"") ||
        !get("shlwapi", "PathUnquoteSpacesW")(path) || !wequal(path, "a b")) return 25;
    if (get("shlwapi", "PathCommonPrefixW")(W("C:\\win\\desktop\\temp.txt"), W("c:\\win\\tray\\sample.txt"),
                                            buffer) != 6 || !wequal(buffer, "C:\\win") ||
        get("shlwapi", "PathCommonPrefixW")(W("C:\\a"), W("C:\\b"), 0) != 3 ||
        !get("shlwapi", "PathIsPrefixW")(W("C:\\win"), W("C:\\win\\x")) ||
        get("shlwapi", "PathIsPrefixW")(W("C:\\wi"), W("C:\\win"))) return 26;
    fn relative = get("shlwapi", "PathRelativePathToW");
    if (!relative(buffer, W("C:\\a\\b"), 0x10, W("C:\\a\\c\\d.txt"), (u64)0) || !wequal(buffer, "..\\c\\d.txt") ||
        !relative(buffer, W("C:\\a\\b\\f.txt"), 0, W("C:\\a\\b\\c\\d.txt"), (u64)0) ||
        !wequal(buffer, ".\\c\\d.txt") || relative(buffer, W("C:\\a"), 0x10, W("D:\\a"), (u64)0x10)) return 27;
    static u16 file[300] = {'C', ':', '\\', 'x', 0};
    if (!get("shlwapi", "PathAddExtensionW")(file, 0) || !wequal(file, "C:\\x.exe") ||
        get("shlwapi", "PathAddExtensionW")(file, W(".txt")) ||
        !get("shlwapi", "PathRenameExtensionW")(file, W(".md")) || !wequal(file, "C:\\x.md")) return 28;
    static u16 line[] = {'"', 'a', ' ', 'b', '"', ' ', '-', 'x', 0};
    get("shlwapi", "PathRemoveArgsW")(line);
    u32 count = 300;
    if (!wequal(line, "\"a b\"") || get("shlwapi", "UrlUnescapeW")(W("a%20b%41"), buffer, &count, 0) ||
        count != 4 || !wequal(buffer, "a bA")) return 29;

    // CRT: the command line pointer, image path data and split/make path.
    fn msvcrt_get = (fn)GetProcAddress(module("msvcrt"), "_wpgmptr");
    const char** acmdln = (const char**)get("ucrtbase", "__p__acmdln")();
    const u16* image = msvcrt_get ? *(const u16**)msvcrt_get : 0;
    if (!acmdln || !*acmdln || (*acmdln)[0] == 0 || !image || image[1] != ':') return 30;
    u16 drive[4], dir[64], name[32], ext[16];
    if (get("ucrtbase", "_wsplitpath_s")(W("C:\\dir\\sub\\name.tar.gz"), drive, 4, dir, (u64)64, name, (u64)32, ext, (u64)16) ||
        !wequal(drive, "C:") || !wequal(dir, "\\dir\\sub\\") || !wequal(name, "name.tar") || !wequal(ext, ".gz") ||
        get("ucrtbase", "_wsplitpath_s")(W("C:\\x.txt"), drive, 4, dir, (u64)64, name, (u64)1, ext, (u64)16) != 34) return 31;
    if (get("ucrtbase", "_wmakepath_s")(buffer, 64, W("D"), W("\\dir"), W("file"), W("txt")) ||
        !wequal(buffer, "D:\\dir\\file.txt") || get("ucrtbase", "_wmakepath_s")(buffer, 3, W("D"), (u64)0, W("f"), (u64)0) != 34)
        return 32;
    static u16 tokens[] = {'a', ',', ',', 'b', 0};
    u16* context = 0;
    fn wcstok = get("ucrtbase", "wcstok");
    u16* first_token = (u16*)wcstok(tokens, W(","), &context);
    u16* second_token = (u16*)wcstok(0, W(","), &context);
    if (first_token != tokens || second_token != tokens + 3 || wcstok(0, W(","), &context) ||
        get("ucrtbase", "labs")((u64)(u32)-7) != 7) return 33;
    if (get("msvcrt", "_snwprintf")(buffer, 32, W("%Ts|%Tc|%s"), W("ab"), 'z', W("w")) != 6 ||
        !wequal(buffer, "ab|z|w") || get("msvcrt", "swprintf")(buffer, W("%d-%s"), 5, W("x")) != 3 ||
        !wequal(buffer, "5-x")) return 34;

    // The NUL device reads as empty and discards writes.
    for (unsigned i = 0; i < 2; ++i) {
        handle null = CreateFileW(i ? W("C:\\Temp\\nul.txt") : W("nul"), 0xc0000000u, 3, 0, 3, 0, 0);
        u32 done = 9;
        if (null == (handle)-1 || !WriteFile(null, "hello", 5, &done, 0) || done != 5 ||
            !ReadFile(null, buffer, 8, &done, 0) || done || !CloseHandle(null)) return 35;
    }

    // ntdll's object queries, netapi32's workstation, IsTextUnicode.
    // A standard stream is an unnamed "File"; its type needs a larger buffer.
    u8 info[128];
    u32 returned = 0;
    fn query = get("ntdll", "NtQueryObject");
    if (query(GetStdHandle((u32)-11), 1, info, sizeof info, &returned) || *(u16*)info || returned != 16 ||
        query(GetStdHandle((u32)-11), 1, info, 8, &returned) != 0xc0000004u ||
        query(GetStdHandle((u32)-11), 2, info, 64, &returned) != 0xc0000004u || returned != 114 ||
        query(GetStdHandle((u32)-11), 2, info, sizeof info, (u64)0) || *(u16*)info != 8 ||
        query(GetStdHandle((u32)-11), 9, info, sizeof info, (u64)0) != 0xc0000003u) return 36;
    u16* group = 0;
    u32 status = 0;
    if (get("netapi32", "NetGetJoinInformation")(0, &group, &status) || status != 2 || !group ||
        !wequal(group, "WORKGROUP") || get("netapi32", "NetApiBufferFree")(group) ||
        get("netapi32", "NetUserGetInfo")(0, W("x"), 10, &group) != 2221) return 37;
    int tests = 0xffff;
    fn text_unicode = get("advapi32", "IsTextUnicode");
    if (!text_unicode(W("hello\r\n"), 14, 0) || text_unicode("hello world!", 12, &tests) ||
        !text_unicode(W("\xfeffhi"), 6, 0)) return 38;

    // A 1 TiB + 1 MiB reservation (GHC's heap) fits Windows' address space.
    void* huge = VirtualAlloc(0, (1ull << 40) + (1u << 20), 0x102000, 4);
    if (!huge || !VirtualFree(huge, 0, 0x8000)) return 39;

    // SDL's cursor DIB: a BITMAPV4HEADER with the BI_RGB bit fields.
    static u32 header[27] = {108, 32, (u32)-32, 1 | (32u << 16), 3};
    header[10] = 0xff0000; header[11] = 0xff00; header[12] = 0xff; header[13] = 0xff000000u;
    void* bits = 0;
    fn section = get("gdi32", "CreateDIBSection"), remove = get("gdi32", "DeleteObject");
    handle dib = (handle)section(0, header, 0, &bits, (u64)0, (u64)0);
    if (!dib || !bits || !remove(dib)) return 40;
    // Masks may overlap, as on Windows, but not be absent.
    header[10] = 0xff;
    dib = (handle)section(0, header, 0, &bits, (u64)0, (u64)0);
    if (!dib || !remove(dib)) return 41;
    header[10] = header[11] = header[12] = 0;
    if (section(0, header, 0, &bits, (u64)0, (u64)0)) return 41;

    // Failures as documented: nothing to cancel, no symlink privilege,
    // no signed content, no app bars; window animations just succeed.
    SetLastError(0);
    if (get("kernel32", "CancelSynchronousIo")(GetCurrentThread()) || GetLastError() != 1168) return 42;
    if (get("kernel32", "CreateSymbolicLinkW")(W("a"), W("b"), 0) || GetLastError() != 1314) return 43;
    // CERT_QUERY_OBJECT_BLOB holding one byte that is no certificate,
    // message, CRL, CTL or signed file.
    static struct { u32 size; const char* data; } unsigned_blob = {1, "x"};
    if (get("crypt32", "CryptQueryObject")(2, &unsigned_blob, 0x3ffe, 14, (u64)0, (u64)0, (u64)0, (u64)0, (u64)0, (u64)0, (u64)0) ||
        GetLastError() != 0x80092009u || get("shell32", "SHAppBarMessage")(5, buffer)) return 44;
    if (!get("user32", "DrawAnimatedRects")(0, 3, info, info)) return 45;

    // Lazarus fetches the system image list with an empty path.
    static u8 file_info[696];
    if (!get("shell32", "SHGetFileInfoW")(W(""), 0, file_info, 696, 0x4000 | 0x1)) return 46;

    // Discord's game SDK registers its URL handler in a KTM transaction.
    handle tx = (handle)get("ktmw32", "CreateTransaction")(0, 0, 0, 0, (u64)0, (u64)0, (u64)0);
    handle key = 0;
    u32 disposition = 0;
    if (!tx || tx == (handle)-1 ||
        get("advapi32", "RegCreateKeyTransactedW")((u64)0x80000001u, W("Software\\TransmuteKtm"), 0, 0,
                                                   (u64)0, (u64)0xf003f, (u64)0, &key, &disposition, tx, (u64)0) ||
        !key || disposition != 1 || get("advapi32", "RegCloseKey")(key)) return 47;
    if (!get("ktmw32", "CommitTransaction")(tx) || get("kernel32", "WaitForSingleObject")(tx, 0) != 0 ||
        get("advapi32", "RegDeleteKeyTransactedW")((u64)0x80000001u, W("Software\\TransmuteKtm"), 0, 0, tx, (u64)0) ||
        get("ktmw32", "RollbackTransaction")(tx) || GetLastError() != 50 || !CloseHandle(tx)) return 48;
    return PRINT("application startup services OK\n") ? 0 : 60;
}
