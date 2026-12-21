// Job objects and process control, checked against the Microsoft Learn
// contracts for CreateJobObject, AssignProcessToJobObject,
// Set/QueryInformationJobObject, JOBOBJECT_ASSOCIATE_COMPLETION_PORT and
// TerminateJobObject, and the debugging API (WaitForDebugEvent,
// ContinueDebugEvent, DebugActiveProcess). The program starts copies of
// itself as children ("child exit N" exits with N, "child wait" blocks
// until killed).
// Every entry point is resolved dynamically, as programs do.
#include "api.h"

#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"
typedef u64 (*fn)();

static handle kernel;
static fn get(const char* name) { return (fn)GetProcAddress(kernel, name); }

typedef struct {
    u32 cb; u32 pad0; u16 *reserved, *desktop, *title;
    u32 x, y, w, h, cx, cy, fill, flags; u16 show, reserved2; u32 pad1;
    void* reserved3; handle input, output, error;
} startup_info;
typedef struct { handle process, thread; u32 pid, tid; } process_info;

static u16 self[300];
static u32 fail_line;
#define CHECK(x) do { if (!(x)) { fail_line = __LINE__; return 0; } } while (0)

static int spawn(const char* args, u32 flags, process_info* pi) {
    u16 command[400];
    u32 n = 0;
    command[n++] = '"';
    for (u32 i = 0; self[i]; ++i) command[n++] = self[i];
    command[n++] = '"';
    command[n++] = ' ';
    for (u32 i = 0; args[i]; ++i) command[n++] = (u16)args[i];
    command[n] = 0;
    startup_info si = {0};
    si.cb = sizeof(si);
    return (int)get("CreateProcessW")(0, command, 0, 0, 0, flags, 0, 0, &si, pi);
}

static u32 exit_code(handle process) {
    u32 code = 0xdeadbeef;
    if (WaitForSingleObject(process, 10000) != 0) return 0xdeadbeef;
    get("GetExitCodeProcess")(process, &code);
    return code;
}

// GetQueuedCompletionStatus: (message, key, process ID).
static int packet(handle port, u32 message, u64 key, u64 value) {
    u32 bytes = 0;
    u64 got_key = 0;
    u64 overlapped = 0;
    if (!get("GetQueuedCompletionStatus")(port, &bytes, &got_key, &overlapped, 5000)) return 0;
    return bytes == message && got_key == key && overlapped == value;
}

enum { basic_accounting = 1, basic_limits = 2, process_ids = 3, port_info = 7, extended_limits = 9 };

static int jobs(void) {
    fn create = get("CreateJobObjectW"), assign = get("AssignProcessToJobObject");
    fn set = get("SetInformationJobObject"), query = get("QueryInformationJobObject");
    fn in_job = get("IsProcessInJob"), terminate = get("TerminateJobObject");
    CHECK(create && assign && set && query && in_job && terminate);

    // Limits start empty; lengths are checked exactly.
    handle job = (handle)create(0, 0);
    CHECK(job);
    u64 limits[18];
    for (int i = 0; i < 18; ++i) limits[i] = 0x1111111111111111ull;
    u32 length = 0;
    SetLastError(0);
    CHECK(!query(job, extended_limits, limits, 143, &length) && GetLastError() == 24);
    CHECK(query(job, extended_limits, limits, 144, &length) && length == 144 && (u32)limits[2] == 0);
    CHECK(query(job, basic_limits, limits, 64, &length) && length == 64);
    // KILL_ON_JOB_CLOSE needs the extended structure.
    limits[2] = 0x2000;
    SetLastError(0);
    CHECK(!set(job, basic_limits, limits, 64) && GetLastError() == 87);

    // A completion port receives NEW_PROCESS, EXIT_PROCESS and
    // ACTIVE_PROCESS_ZERO for a child that exits by itself.
    handle port = (handle)get("CreateIoCompletionPort")((handle)-1, 0, 0, 1);
    CHECK(port);
    u64 association[2] = {0x55, 0};
    CHECK(set(job, port_info, association, 16));            // a null port changes nothing
    association[1] = (u64)port;
    CHECK(set(job, port_info, association, 16));
    SetLastError(0);
    CHECK(!set(job, port_info, association, 16) && GetLastError() == 87);
    process_info pi;
    CHECK(spawn("child exit 7", 4 /* CREATE_SUSPENDED */, &pi));
    u32 member = 7;
    CHECK(in_job(pi.process, job, &member) && member == 0);
    CHECK(assign(job, pi.process));
    CHECK(in_job(pi.process, job, &member) && member == 1);
    CHECK(in_job(pi.process, 0, &member) && member == 1);
    u64 list[4] = {0};
    CHECK(query(job, process_ids, list, sizeof(list), &length) && length == 16);
    CHECK((u32)list[0] == 1 && (u32)(list[0] >> 32) == 1 && list[1] == pi.pid);
    SetLastError(0);
    CHECK(!query(job, process_ids, list, 8, &length) && GetLastError() == 234);
    u32 accounting[12];
    CHECK(query(job, basic_accounting, accounting, 48, &length) && length == 48);
    CHECK(accounting[9] == 1 && accounting[10] == 1 && accounting[11] == 0);
    CHECK(get("ResumeThread")(pi.thread) == 1);
    CHECK(packet(port, 6, 0x55, pi.pid));
    CHECK(packet(port, 7, 0x55, pi.pid));
    CHECK(packet(port, 4, 0x55, 0));
    CHECK(exit_code(pi.process) == 7);
    // The exited process still belongs to the job, but is no longer listed.
    CHECK(in_job(pi.process, job, &member) && member == 1);
    CHECK(query(job, process_ids, list, sizeof(list), &length) && (u32)list[0] == 0);
    CHECK(query(job, basic_accounting, accounting, 48, &length));
    CHECK(accounting[9] == 1 && accounting[10] == 0);
    // An exception status is an abnormal exit.
    CHECK(spawn("child exit 3221225477", 4, &pi));       // 0xC0000005
    CHECK(assign(job, pi.process) && get("ResumeThread")(pi.thread) == 1);
    CHECK(packet(port, 6, 0x55, pi.pid));
    CHECK(packet(port, 8, 0x55, pi.pid));
    CHECK(packet(port, 4, 0x55, 0));
    CHECK(exit_code(pi.process) == 0xc0000005u);
    // A process that has already exited cannot be assigned.
    SetLastError(0);
    CHECK(!assign(job, pi.process) && GetLastError() == 5);
    CloseHandle(job);
    CloseHandle(port);

    // TerminateJobObject ends the members with its code and signals the job.
    job = (handle)create(0, 0);
    CHECK(WaitForSingleObject(job, 0) == 258);
    CHECK(spawn("child wait", 0, &pi) && assign(job, pi.process));
    CHECK(terminate(job, 33));
    CHECK(exit_code(pi.process) == 33);
    CHECK(WaitForSingleObject(job, 1000) == 0);
    CloseHandle(job);

    // Closing the last handle of a KILL_ON_JOB_CLOSE job ends its members.
    job = (handle)create(0, 0);
    for (int i = 0; i < 18; ++i) limits[i] = 0;
    limits[2] = 0x2000;
    CHECK(set(job, extended_limits, limits, 144));
    CHECK(query(job, basic_limits, limits, 64, &length) && (u32)limits[2] == 0x2000);
    CHECK(spawn("child wait", 0, &pi) && assign(job, pi.process));
    CHECK(WaitForSingleObject(pi.process, 200) == 258);
    CloseHandle(job);
    CHECK(WaitForSingleObject(pi.process, 10000) == 0);

    // Named jobs: a second create opens the first.
    job = (handle)create(0, W("transmute-job"));
    CHECK(job && GetLastError() == 0);
    handle again = (handle)create(0, W("transmute-job"));
    CHECK(again && GetLastError() == 183);
    handle opened = (handle)get("OpenJobObjectW")(0x1f001f, 0, W("transmute-job"));
    CHECK(opened);
    SetLastError(0);
    CHECK(!get("OpenJobObjectW")(0x1f001f, 0, W("no-such-job")) && GetLastError() == 2);
    CloseHandle(opened);
    CloseHandle(again);

    // The caller can join a job, and its children then join it too unless
    // they break away from a job that permits it.
    CHECK(assign(job, GetCurrentProcess()));
    CHECK(in_job(GetCurrentProcess(), 0, &member) && member == 1);
    CHECK(spawn("child exit 0", 0, &pi));
    CHECK(in_job(pi.process, job, &member) && member == 1);
    CHECK(exit_code(pi.process) == 0);
    SetLastError(0);
    CHECK(!spawn("child exit 0", 0x01000000, &pi) && GetLastError() == 5);
    for (int i = 0; i < 18; ++i) limits[i] = 0;
    limits[2] = 0x800;                                    // BREAKAWAY_OK
    CHECK(set(job, extended_limits, limits, 144));
    CHECK(spawn("child exit 0", 0x01000000, &pi));
    CHECK(in_job(pi.process, job, &member) && member == 0);
    CHECK(exit_code(pi.process) == 0);
    CloseHandle(job);
    return 1;
}

// DEBUG_EVENT on x64: code, process ID, thread ID, then the union at 16.
typedef struct { u32 code, pid, tid, pad; u64 info[20]; } debug_event;

static int debugging(void) {
    fn wait = get("WaitForDebugEvent"), resume = get("ContinueDebugEvent");
    fn attach = get("DebugActiveProcess"), detach = get("DebugActiveProcessStop");
    fn remote = get("CheckRemoteDebuggerPresent");
    CHECK(wait && resume && attach && detach && remote && get("DebugSetProcessKillOnExit"));
    debug_event ev;
    SetLastError(0);
    CHECK(!wait(&ev, 0) && GetLastError() == 6);           // no debuggee yet

    // DEBUG_PROCESS: creation, the initial breakpoint, then the exit.
    process_info pi;
    CHECK(spawn("child exit 5", 1, &pi));
    int present = 0;
    CHECK(remote(pi.process, &present) && present == 1);
    CHECK(remote(GetCurrentProcess(), &present) && present == 0);
    CHECK(wait(&ev, 10000) && ev.code == 3 && ev.pid == pi.pid && ev.tid == pi.tid);
    CHECK(ev.info[1] && ev.info[2] && ev.info[3]);          // hProcess, hThread, image base
    SetLastError(0);
    CHECK(!resume(ev.pid, ev.tid, 0x1234) && GetLastError() == 87);
    CHECK(resume(ev.pid, ev.tid, 0x00010002));
    CHECK(wait(&ev, 10000) && ev.code == 1 && (u32)ev.info[0] == 0x80000003u && (u32)ev.info[19] == 1);
    // The child is held until the breakpoint is continued.
    CHECK(WaitForSingleObject(pi.process, 200) == 258);
    CHECK(resume(ev.pid, ev.tid, 0x00010002));
    CHECK(wait(&ev, 10000) && ev.code == 5 && ev.pid == pi.pid && (u32)ev.info[0] == 5);
    CHECK(resume(ev.pid, ev.tid, 0x00010002));
    CHECK(exit_code(pi.process) == 5);
    SetLastError(0);
    CHECK(!resume(ev.pid, ev.tid, 0x00010002) && GetLastError() == 87);

    // Attaching to a running child and detaching again.
    SetLastError(0);
    CHECK(!attach(get("GetCurrentProcessId")()) && GetLastError() == 5);
    CHECK(spawn("child wait", 0, &pi));
    CHECK(attach(pi.pid));
    CHECK(wait(&ev, 10000) && ev.code == 3 && ev.pid == pi.pid);
    CHECK(resume(ev.pid, ev.tid, 0x00010002));
    CHECK(wait(&ev, 10000) && ev.code == 1);
    CHECK(resume(ev.pid, ev.tid, 0x00010002));
    CHECK(detach(pi.pid));
    CHECK(remote(pi.process, &present) && present == 0);
    SetLastError(0);
    CHECK(!detach(pi.pid) && GetLastError() == 87);
    CHECK(get("TerminateProcess")(pi.process, 9) && exit_code(pi.process) == 9);
    return 1;
}

static int child(const u16* command) {
    // The arguments follow "child ".
    const u16* p = command;
    for (; *p; ++p)
        if (p[0] == 'c' && p[1] == 'h' && p[2] == 'i' && p[3] == 'l' && p[4] == 'd' && p[5] == ' ') break;
    if (!*p) return -1;
    p += 6;
    if (p[0] == 'w') {
        get("Sleep")(0xffffffffu);
        return 0;
    }
    if (p[0] == 'e') {
        u32 code = 0;
        for (p += 5; *p >= '0' && *p <= '9'; ++p) code = code * 10 + (u32)(*p - '0');
        ExitProcess(code);
    }
    return -1;
}

int entry(void) {
    kernel = GetModuleHandleW(W("kernel32.dll"));
    const u16* command = (const u16*)get("GetCommandLineW")();
    if (child(command) >= 0) ExitProcess(0);
    get("GetModuleFileNameW")(0, self, 300);
    if (!jobs() || !debugging()) {
        char text[] = "job check failed at line 0000\n";
        for (int i = 0, n = (int)fail_line; i < 4; ++i, n /= 10) text[28 - i] = (char)('0' + n % 10);
        PRINT(text);
        ExitProcess(1);
    }
    PRINT("jobs, completion messages, debug events and process control OK\n");
    ExitProcess(0);
}
