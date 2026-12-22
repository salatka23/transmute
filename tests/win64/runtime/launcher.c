#include "api.h"

// Only the documented Win64 fields needed for this fixture.
struct security { u32 length; void* descriptor; int inherit; };
struct startup { u32 cb, unused[14], flags; u64 reserved[2]; handle in, out, err; };
struct process { handle process, thread; u32 pid, tid; };
_Static_assert(sizeof(struct startup) == 104 && sizeof(struct process) == 24, "Win64 ABI");

IMPORT int CreatePipe(handle*,handle*,struct security*,u32);
IMPORT int PeekNamedPipe(handle,void*,u32,u32*,u32*,u32*);
IMPORT int SetHandleInformation(handle,u32,u32);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,struct startup*,struct process*);
IMPORT int GetExitCodeProcess(handle,u32*);

static int check_pipe(handle pipe, const char* expected) {
    char buf[32];
    u32 count = 0;
    if (!ReadFile(pipe, buf, sizeof(buf), &count, 0) || count != 10) return 0;
    for (u32 i = 0; i < count; ++i) if (buf[i] != expected[i]) return 0;
    if (ReadFile(pipe, buf, sizeof(buf), &count, 0) || count || GetLastError() != 109) return 0;
    return CloseHandle(pipe);
}

// Windows copies standard handles into a child without looking at them. A
// child that cannot use them still starts, and this one reports 13.
static int starts_without_streams(int inherit, u16* command, struct startup* si) {
    struct process pi;
    u32 code = 0;
    return CreateProcessW(0, command, 0, 0, inherit, 0, 0, W("C:\\рабочая"), si, &pi) &&
        !WaitForSingleObject(pi.process, 10000) && GetExitCodeProcess(pi.process, &code) && code == 13 &&
        CloseHandle(pi.process) && CloseHandle(pi.thread);
}

u32 entry(void) {
    static struct security attr = {sizeof(attr), 0, 1};
    static struct startup si;
    static struct process pi;
    static u16 command[] = L"\"C:\\工具 box\\потомок.exe\" \"тест Ω\" \"\"";
    handle input, output, error;
    if (!CreatePipe(&si.in, &input, &attr, 0) || !CreatePipe(&output, &si.out, &attr, 0) ||
        !CreatePipe(&error, &si.err, &attr, 0)) return 21;
    if (!SetHandleInformation(input, 1, 0) || !SetHandleInformation(output, 1, 0) ||
        !SetHandleInformation(error, 1, 0)) return 22;
    si.cb = sizeof(si);
    si.flags = 0x100;
    if (!starts_without_streams(0, command, &si)) return 32;
    if (!SetHandleInformation(si.out, 1, 0) || !starts_without_streams(1, command, &si)) return 33;
    handle guest_error = GetStdHandle((u32)-12);
    handle child_error = si.err;
    si.err = guest_error;
    if (!SetHandleInformation(guest_error, 1, 0) ||
        !starts_without_streams(1, command, &si) || !SetHandleInformation(si.out, 1, 1) ||
        !SetHandleInformation(guest_error, 3, 3) || CloseHandle(guest_error) || GetLastError() != 6 ||
        !SetHandleInformation(guest_error, 2, 0)) return 35;
    si.err = child_error;
    typedef int (*Duplicate)(handle,handle,handle,handle*,u32,int,u32);
    Duplicate duplicate = (Duplicate)GetProcAddress(GetModuleHandleW(W("kernel32.dll")),"DuplicateHandle");
    handle self = GetCurrentProcess(), prior = si.out;
    // Moving a handle within a process with the same access keeps its value.
    if (!duplicate || !duplicate(self,prior,self,&si.out,0,1,3) || si.out != prior) return 37;
    // Peeking must leave the entire stream in the kernel for the new reader.
    u32 code = 0, done = 0, word = 0, available = 0;
    if (!WriteFile(input, "ping", 4, &done, 0) || done != 4 ||
        !PeekNamedPipe(si.in, &word, 2, &done, &available, 0) ||
        done != 2 || available != 4 || word != 0x6970) return 34;
    if (!CreateProcessW(0, command, 0, 0, 1, 0x08000000, 0, W("C:\\рабочая"), &si, &pi)) return 23;
    if (!CloseHandle(si.in) || !CloseHandle(si.out) || !CloseHandle(si.err)) return 24;
    if (!pi.pid || !pi.tid || WaitForSingleObject(pi.process, 0) != 258 ||
        !GetExitCodeProcess(pi.process, &code) || code != 259) return 25;
    if (!WriteFile(input, "pong", 4, &done, 0) || done != 4 || !CloseHandle(input)) return 26;
    if (WaitForSingleObject(pi.process, 10000) || WaitForSingleObject(pi.thread, 0)) return 27;
    if (!GetExitCodeProcess(pi.process, &code) || code != 0xbadc0ffeu) return 28;
    if (!check_pipe(output, "child-out\n") || !check_pipe(error, "child-err\n")) return 29;
    if (!CloseHandle(pi.thread) || !CloseHandle(pi.process)) return 30;
    if (!CloseHandle(guest_error) || WriteFile(guest_error, "bad", 3, &done, 0) || GetLastError() != 6)
        return 36;
    return PRINT("pipes: ping / child-out / child-err, exit=badc0ffe\n") ? 0 : 31;
}
