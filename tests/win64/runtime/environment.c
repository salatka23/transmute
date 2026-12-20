#include "api.h"

struct startup { u32 cb, reserved[25]; };
struct process { handle process, thread; u32 pid, tid; };
_Static_assert(sizeof(struct startup) == 104 && sizeof(struct process) == 24, "Win64 ABI");

IMPORT u32 GetEnvironmentVariableW(const u16*,u16*,u32);
IMPORT u32 GetEnvironmentVariableA(const char*,char*,u32);
IMPORT int SetEnvironmentVariableW(const u16*,const u16*);
IMPORT int SetEnvironmentVariableA(const char*,const char*);
IMPORT u16* GetEnvironmentStringsW(void);
IMPORT char* GetEnvironmentStrings(void);
IMPORT int FreeEnvironmentStringsW(u16*);
IMPORT int FreeEnvironmentStringsA(char*);
IMPORT u32 ExpandEnvironmentStringsW(const u16*,u16*,u32);
IMPORT u32 ExpandEnvironmentStringsA(const char*,char*,u32);
IMPORT const u16* GetCommandLineW(void);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,const void*,const u16*,struct startup*,struct process*);
IMPORT int GetExitCodeProcess(handle,u32*);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int has(const u16* key, const u16* value) {
    u16 result[64];
    return GetEnvironmentVariableW(key, result, 64) && same(result, value);
}

static int missing(const u16* key) {
    return !GetEnvironmentVariableW(key, 0, 0) && GetLastError() == 203;
}

static int includes(const u16* block, const u16* entry) {
    for (; *block; ++block) {
        if (same(block, entry)) return 1;
        while (*block) ++block;
    }
    return 0;
}

// Two variables exceed the capacity of a small native pipe. Child startup
// must drain the private transport while the parent is free to continue.
#define TIMES16(x) x x x x x x x x x x x x x x x x
#define CHUNK TIMES16(TIMES16(TIMES16("z")))
static const char padding[] = CHUNK CHUNK CHUNK CHUNK CHUNK;
_Static_assert(sizeof(padding) == 20481, "environment payload");

static struct startup si = {104};
static struct process pi;
static int child(u16* line, u32 flags, const void* env) {
    if (!CreateProcessW(0, line, 0, 0, 0, flags | 0x08000000, env, 0, &si, &pi)) return 0;
    if (!env && !SetEnvironmentVariableW(W("ТЕСТ"), W("later"))) return 0;
    u32 code = 99;
    if (WaitForSingleObject(pi.process, 10000) || !GetExitCodeProcess(pi.process, &code) || code) return 0;
    return CloseHandle(pi.process) && CloseHandle(pi.thread);
}

u32 entry(void) {
    if (!missing(W("HOME")) || !missing(W("ONLY_HOST_CANARY")) ||
        !missing(W("TRANSMUTE_WIN64_CHILD"))) return 11;
    const u16* cmd = GetCommandLineW();
    if (same(cmd, W("child.exe inherited"))) {
        if (!has(W("тест"), W("東京 🧪")) || !has(W("guest_override"), W("親 Ω")) ||
            GetEnvironmentVariableA("PAD", 0, 0) != sizeof(padding) ||
            GetEnvironmentVariableA("PAD2", 0, 0) != sizeof(padding)) return 12;
        return SetEnvironmentVariableA("ONLY_CHILD", "private") ? 0 : 13;
    }
    if (same(cmd, W("child.exe unicode"))) {
        return has(W("ключ"), W("🍎=果")) && missing(W("GUEST_OVERRIDE")) &&
               missing(W("PATH")) && missing(W("PAD")) ? 0 : 14;
    }
    if (same(cmd, W("child.exe ansi"))) {
        return has(W("ANSI"), W("друг")) && missing(W("PATH")) && missing(W("GUEST_OVERRIDE")) ? 0 : 15;
    }
    if (same(cmd, W("child.exe empty"))) {
        u16* block = GetEnvironmentStringsW();
        return block && !block[0] && !block[1] && FreeEnvironmentStringsW(block) ? 0 : 16;
    }
    if (!has(W("guest_override"), W("親 Ω")) || !has(W("Path"), W("C:\\Windows\\System32;C:\\Windows"))) return 21;
    if (!SetEnvironmentVariableW(W("ТЕСТ"), W("東京 🧪")) || GetEnvironmentVariableA("тест", 0, 0) != 12) return 22;
    u16 wide[64];
    char narrow[64];
    if (ExpandEnvironmentStringsW(W("%Тест%/%missing%"), wide, 64) != 16 ||
        !same(wide, W("東京 🧪/%missing%")) ||
        ExpandEnvironmentStringsA("%systemdrive%", narrow, 64) != 3 ||
        narrow[0] != 'C' || narrow[1] != ':' || narrow[2]) return 23;
    u64 peb;
    __asm__("movq %%gs:0x60,%0" : "=r"(peb));
    u64 parameters = *(u64*)(peb + 0x20);
    const u16* block = *(const u16**)(parameters + 0x80);
    if (!includes(block, W("ТЕСТ=東京 🧪"))) return 24;
    u16* w = GetEnvironmentStringsW();
    char* a = GetEnvironmentStrings();
    if (!w || !a || !SetEnvironmentVariableA("NEW", "added") || includes(w, W("NEW=added")) ||
        !FreeEnvironmentStringsW(w) || !FreeEnvironmentStringsA(a)) return 25;
    if (!SetEnvironmentVariableA("PAD", padding) || !SetEnvironmentVariableA("PAD2", padding)) return 26;
    static u16 inherited[] = L"child.exe inherited", unicode[] = L"child.exe unicode";
    static u16 ansi[] = L"child.exe ansi", empty[] = L"child.exe empty";
    if (CreateProcessW(0, empty, 0, 0, 0, 0, "bad\0", 0, &si, &pi) || GetLastError() != 87) return 27;
    if (!child(inherited, 0, 0) || !has(W("тест"), W("later")) || !missing(W("ONLY_CHILD"))) return 28;
    if (!child(unicode, 0x400, L"=C:=C:\\work\0КЛЮЧ=🍎=果\0")) return 29;
    if (!child(ansi, 0, "ANSI=друг\0")) return 30;
    if (!child(empty, 0x400, L"\0")) return 31;
    return PRINT("environment inherited, Unicode, ANSI, empty\n") ? 0 : 32;
}
