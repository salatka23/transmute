// Kernel objects between processes: inherited handles and handle lists, named
// objects in both directions, DuplicateHandle into and out of another process,
// a mutex whose owner's process ends, threads of a running child, processes
// that somebody else launched, a listening pipe that a child takes over,
// descriptors of the C runtime, and jobs: their names, descendants, messages
// and the end of their holder.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define CHECK(c) do { if (!(c)) { printf("%s line %d: error %lu\n",role,__LINE__,GetLastError()); return 1; } } while (0)
static HMODULE kernel, crt;
static const char* role = "parent";
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define C(name) ((Function)GetProcAddress(crt,#name))
#define NONE ((void*)0)
#define FAILS(call,code) (K(SetLastError)(0), !(int)(call) && GetLastError() == (code))
#define SELF ((HANDLE)~0ull)
#define WAIT(h) WaitForSingleObject(h,20000)

typedef struct { DWORD length; void* descriptor; int inherit; } Security;
typedef struct { DWORD cb; Va text[3]; DWORD numbers[8]; short show, reserved; Va more, std[3]; Va attributes; } Startup;
typedef struct { HANDLE process, thread; DWORD pid, tid; } Child;
static Security inheritable = {sizeof(Security),NONE,1};

static char path[260];
static HANDLE output; // the standard output of the next child
// Runs this program again. `list` limits what it inherits.
static int start(Child* child, const char* arguments, int inherit, HANDLE* list, int count, DWORD flags) {
    static char line[1024], attributes[256];
    Startup startup;
    // A child may only start the role that starts nothing.
    if (C(strcmp)(role,"parent") && C(strcmp)(arguments,"sleep")) return 0;
    C(memset)(&startup,0,sizeof startup);
    startup.cb = sizeof startup;
    if (list) {
        Va size = sizeof attributes;
        if (!K(InitializeProcThreadAttributeList)(attributes,1,0,&size) ||
            !K(UpdateProcThreadAttribute)(attributes,0,0x20002ull,list,(Va)count*8,NONE,NONE)) return 0;
        startup.attributes = (Va)attributes;
        flags |= 0x80000;
    }
    if (output) {
        startup.numbers[7] = 0x100; // STARTF_USESTDHANDLES
        startup.std[1] = startup.std[2] = (Va)output;
    }
    C(sprintf)(line,"\"%s\" %s",path,arguments);
    return (int)K(CreateProcessA)(path,line,NONE,NONE,(Va)inherit,(Va)flags,NONE,NONE,&startup,child);
}
static DWORD finish(Child* child) {
    DWORD code = 999;
    if (WAIT(child->process)) return 998;
    K(GetExitCodeProcess)(child->process,&code);
    CloseHandle(child->process);
    CloseHandle(child->thread);
    return code;
}
static Va number(const char* text) {
    Va value = 0;
    for (; *text >= '0' && *text <= '9'; ++text) value = value*10+(Va)(*text-'0');
    return value;
}

// ---- Children ----

// event, mutex, semaphore, file, pipe, section, unlisted event
static int inherits(char** v) {
    HANDLE h[7];
    char text[16];
    DWORD done = 0, flags = 0;
    for (int i = 0; i < 7; ++i) h[i] = (HANDLE)number(v[i]);
    CHECK(WAIT(h[0]) == 0);
    CHECK(WaitForSingleObject(h[1],50) == 258); // the parent owns it
    CHECK(K(ReleaseSemaphore)(h[2],2,NONE));
    CHECK(K(ReadFile)(h[3],text,4,&done,NONE) && done == 4 && !C(memcmp)(text,"5678",4));
    CHECK(K(WriteFile)(h[4],"through",7,&done,NONE) && done == 7);
    volatile LONG* shared = (volatile LONG*)K(MapViewOfFile)(h[5],2,0ull,0ull,0ull);
    CHECK(shared && shared[0] == 41);
    shared[0] = 42;
    CHECK(K(GetHandleInformation)(h[0],&flags) && flags == 1);
    CHECK(FAILS(K(GetHandleInformation)(h[6],&flags),6));
    CHECK(K(SetEvent)(h[0]));
    CHECK(WAIT(h[1]) == 0); // and ends with it
    return 7;
}

static int names(void) {
    HANDLE go = (HANDLE)K(OpenEventA)(2,0,"SharedGo"), mine = (HANDLE)K(CreateEventA)(NONE,0,0,"Local\\SharedBack");
    CHECK(go && mine && GetLastError() == 0);
    HANDLE again = (HANDLE)K(CreateMutexA)(NONE,0,"SharedGo");
    CHECK(!again && GetLastError() == 6);
    HANDLE count = (HANDLE)K(CreateSemaphoreA)(NONE,0,1,"SharedCount");
    CHECK(count && GetLastError() == 183 && WaitForSingleObject(count,0) == 0 && WaitForSingleObject(count,0) == 0 &&
          WaitForSingleObject(count,0) == 258);
    HANDLE timer = (HANDLE)K(OpenWaitableTimerA)(0x1f0003,0,"SharedTimer");
    CHECK(timer && WAIT(timer) == 0);
    CHECK(K(SetEvent)(go) && WAIT(mine) == 0);
    return 3;
}

// Takes the parent's event and leaves it one of its own.
static int copies(char** v) {
    const DWORD pid = (DWORD)number(v[0]);
    HANDLE parent = (HANDLE)K(OpenProcess)(0x1fffff,0,(Va)pid), theirs = NONE, there = NONE, file = NONE;
    char text[8];
    DWORD done = 0, code = 0;
    CHECK(parent && (DWORD)K(GetProcessId)(parent) == pid && WaitForSingleObject(parent,0) == 258);
    CHECK(K(GetExitCodeProcess)(parent,&code) && code == 259);
    CHECK(K(DuplicateHandle)(parent,number(v[1]),SELF,&theirs,0,0,2) && K(SetEvent)(theirs));
    CHECK(FAILS(K(DuplicateHandle)(parent,0x3fffcull,SELF,&there,0,0,2),6));
    CHECK(K(DuplicateHandle)(parent,number(v[3]),SELF,&file,0x80000000ull,0,0));
    CHECK(K(ReadFile)(file,text,2,&done,NONE) && done == 2 && text[0] == '1' && text[1] == '2');
    CHECK(FAILS(K(WriteFile)(file,text,1,&done,NONE),5));
    HANDLE own = (HANDLE)K(CreateEventA)(NONE,0,0,NONE);
    CHECK(own && K(DuplicateHandle)(SELF,own,parent,&there,0,0,2) && there);
    HANDLE view = (HANDLE)number(v[2]);
    volatile Va* shared = (volatile Va*)K(MapViewOfFile)(view,2,0ull,0ull,0ull);
    CHECK(shared);
    shared[1] = (Va)there;
    CHECK(K(SetEvent)(theirs) && WAIT(own) == 0);
    return 5;
}

static volatile LONG* counter;
static DWORD WINAPI worker(void* unused) {
    (void)unused;
    for (;;) { InterlockedIncrement(&counter[2]); if (!(counter[2] & 1023)) K(Sleep)(1); }
}
static int counts(char** v) {
    counter = (volatile LONG*)K(MapViewOfFile)((HANDLE)number(v[0]),2,0ull,0ull,0ull);
    CHECK(counter);
    DWORD tid = 0;
    CreateThread(0,0,worker,0,0,&tid);
    counter[4] = (LONG)tid;
    for (;;) { InterlockedIncrement(&counter[3]); if (!(counter[3] & 1023)) K(Sleep)(1); }
}

// Launches a process, tells its ID and leaves.
static int launches(char** v) {
    Child child;
    counter = (volatile LONG*)K(MapViewOfFile)((HANDLE)number(v[0]),2,0ull,0ull,0ull);
    CHECK(counter && start(&child,"sleep",0,0,0,0));
    counter[6] = (LONG)child.pid;
    return 0;
}

// Serves one client on the instance that the parent created.
static int serves(char** v) {
    HANDLE pipe = (HANDLE)number(v[0]);
    char text[16];
    DWORD done = 0, client = 0;
    CHECK(K(ConnectNamedPipe)(pipe,NONE) || GetLastError() == 535);
    CHECK(K(ReadFile)(pipe,text,sizeof text,&done,NONE) && done == 5);
    CHECK(K(GetNamedPipeClientProcessId)(pipe,&client) && client == (DWORD)number(v[1]));
    CHECK(K(WriteFile)(pipe,text,done,&done,NONE) && done == 5);
    CHECK(K(FlushFileBuffers)(pipe));
    return 9;
}

// Answers one message like a crash handler: it finds the pipe's name from its
// handle, and disconnects right after its answer.
static int replies(char** v) {
    HANDLE pipe = (HANDLE)number(v[0]);
    union { DWORD bytes; WCHAR text[64]; } name;
    char text[16];
    DWORD done = 0;
    CHECK(K(GetFileInformationByHandleEx)(pipe,2ull,&name,(Va)sizeof name) && name.bytes == 26 && name.text[2] == '\\' && name.text[14] == 'y');
    CHECK(K(ConnectNamedPipe)(pipe,NONE) || GetLastError() == 535);
    CHECK(K(ReadFile)(pipe,text,sizeof text,&done,NONE) && done == 5);
    CHECK(K(WriteFile)(pipe,"answer",6,&done,NONE) && done == 6);
    CHECK(K(DisconnectNamedPipe)(pipe));
    return 11;
}

// Runs in the parent's job, which allows three processes and no breakaway.
static int member(char** v) {
    Child child;
    int in = 0;
    counter = (volatile LONG*)K(MapViewOfFile)((HANDLE)number(v[0]),2,0ull,0ull,0ull);
    HANDLE job = (HANDLE)K(OpenJobObjectA)(0x1f001full,0,"SharedJob");
    CHECK(counter && job && K(IsProcessInJob)(SELF,job,&in) && in == 1);
    CHECK(FAILS(start(&child,"sleep",0,0,0,0x01000000),5));
    CHECK(start(&child,"sleep",0,0,0,0) && K(IsProcessInJob)(child.process,NONE,&in) && in == 1);
    counter[7] = (LONG)child.pid;
    CHECK(start(&child,"sleep",0,0,0,0) && K(TerminateProcess)(child.process,0xc0000005ull) && WAIT(child.process) == 0);
    counter[8] = (LONG)child.pid;
    return 4;
}

// Holds a job that ends its members with it.
static int holds(char** v) {
    static DWORD limits[36];
    Child child;
    counter = (volatile LONG*)K(MapViewOfFile)((HANDLE)number(v[0]),2,0ull,0ull,0ull);
    HANDLE job = (HANDLE)K(CreateJobObjectA)(NONE,NONE);
    limits[4] = 0x2000;
    CHECK(counter && job && K(SetInformationJobObject)(job,9,limits,144));
    CHECK(start(&child,"sleep",0,0,0,4) && K(AssignProcessToJobObject)(job,child.process) && (DWORD)K(ResumeThread)(child.thread) == 1);
    counter[9] = (LONG)child.pid;
    K(Sleep)(60000);
    return 0;
}

// Descriptors of the C runtime: a file, the write end of a pipe, and a
// private one that must be missing here.
static int descriptors(char** v) {
    char text[4];
    const Va file = number(v[0]), out = number(v[1]), private = number(v[2]);
    CHECK((int)C(_read)(file,text,3) == 3 && !C(memcmp)(text,"345",3));
    CHECK((int)C(_write)(out,"from the child\n",15) == 15);
    CHECK((int)C(_get_osfhandle)(private) == -1);
    return 11;
}

// Its standard output and error are the pipe that it also inherits.
static int closes(char** v) {
    HANDLE out = (HANDLE)K(GetStdHandle)(0xfffffff5ull), done = (HANDLE)number(v[1]);
    const Va given = number(v[0]);
    if (out != (HANDLE)given || out != (HANDLE)K(GetStdHandle)(0xfffffff4ull)) return 1;
    printf("printed\n");
    C(fflush)(NONE);
    if (!CloseHandle(out)) return 2;
    return WAIT(done) == 0 ? 6 : 3; // the parent has seen the end of the pipe
}

// ---- The parent ----

static int inheritance(void) {
    char line[256], text[16];
    DWORD done = 0;
    Child child;
    HANDLE h[7], reader;
    h[0] = (HANDLE)K(CreateEventA)(&inheritable,0,0,NONE);
    h[1] = (HANDLE)K(CreateMutexA)(&inheritable,1,NONE);
    h[2] = (HANDLE)K(CreateSemaphoreA)(&inheritable,0,9,NONE);
    h[3] = (HANDLE)K(CreateFileA)("C:\\shared_handles.txt",0xc0000000ull,3,&inheritable,2,0x80,0);
    CHECK(h[3] != INVALID_HANDLE_VALUE && K(WriteFile)(h[3],"1234567890",10,&done,NONE) && K(SetFilePointer)(h[3],4,NONE,0) == 4);
    CHECK(K(CreatePipe)(&reader,&h[4],&inheritable,0ull) && K(SetHandleInformation)(reader,1,0));
    h[5] = (HANDLE)K(CreateFileMappingA)(INVALID_HANDLE_VALUE,&inheritable,4,0,4096,NONE);
    h[6] = (HANDLE)K(CreateEventA)(&inheritable,0,0,NONE);
    volatile LONG* shared = (volatile LONG*)K(MapViewOfFile)(h[5],2,0ull,0ull,0ull);
    CHECK(shared);
    shared[0] = 41;
    C(sprintf)(line,"inherits %llu %llu %llu %llu %llu %llu %llu",h[0],h[1],h[2],h[3],h[4],h[5],h[6]);
    CHECK(start(&child,line,1,h,6,0));
    CloseHandle(h[4]); // so that the child has the only writer
    CHECK(K(SetEvent)(h[0]));
    CHECK(WAIT(h[2]) == 0 && WAIT(h[2]) == 0 && WaitForSingleObject(h[2],0) == 258);
    CHECK(K(ReadFile)(reader,text,sizeof text,&done,NONE) && done == 7 && !C(memcmp)(text,"through",7));
    CHECK(K(ReleaseMutex)(h[1]));
    CHECK(finish(&child) == 7 && shared[0] == 42 && WaitForSingleObject(h[0],0) == 0);
    CHECK(WAIT(h[1]) == 0x80 && K(ReleaseMutex)(h[1])); // WAIT_ABANDONED
    CHECK(FAILS(K(ReadFile)(reader,text,1,&done,NONE),109));
    CHECK((DWORD)K(SetFilePointer)(h[3],0,NONE,1) == 8); // one position for both
    HANDLE closed[1] = {reader};
    CHECK(FAILS(start(&child,"never",1,closed,1,0),87));
    for (int i = 0; i < 7; ++i) if (i != 4) CloseHandle(h[i]);
    CloseHandle(reader);
    return 0;
}

static int named(void) {
    Child child;
    long long due = -500000;
    HANDLE go = (HANDLE)K(CreateEventA)(NONE,0,0,"SharedGo"), back;
    HANDLE count = (HANDLE)K(CreateSemaphoreA)(NONE,2,5,"SharedCount");
    HANDLE timer = (HANDLE)K(CreateWaitableTimerA)(NONE,1,"SharedTimer");
    CHECK(go && count && timer && K(SetWaitableTimer)(timer,&due,0,NONE,NONE,0));
    CHECK(start(&child,"names",0,0,0,0) && WAIT(go) == 0);
    back = (HANDLE)K(CreateEventA)(NONE,1,1,"SharedBack");
    CHECK(back && GetLastError() == 183 && WaitForSingleObject(back,0) == 258 && K(SetEvent)(back));
    CHECK(finish(&child) == 3);
    CHECK(CloseHandle(back) && !(HANDLE)K(OpenEventA)(2,0,"SharedBack") && GetLastError() == 2);
    return CloseHandle(go)+CloseHandle(count)+CloseHandle(timer) == 3 ? 0 : 1;
}

static int duplicates(void) {
    char line[128];
    DWORD done = 0;
    Child child;
    HANDLE event = (HANDLE)K(CreateEventA)(NONE,0,0,NONE);
    HANDLE view = (HANDLE)K(CreateFileMappingA)(INVALID_HANDLE_VALUE,&inheritable,4,0,4096,NONE);
    HANDLE file = (HANDLE)K(CreateFileA)("C:\\shared_handles.txt",0xc0000000ull,3,NONE,3,0x80,0);
    volatile Va* shared = (volatile Va*)K(MapViewOfFile)(view,2,0ull,0ull,0ull);
    CHECK(event && shared && file != INVALID_HANDLE_VALUE);
    C(sprintf)(line,"copies %lu %llu %llu %llu",GetCurrentProcessId(),event,view,file);
    CHECK(start(&child,line,1,0,0,0) && WAIT(event) == 0 && WAIT(event) == 0);
    // A handle that the child made for this process, and one made here for it.
    HANDLE mine = NONE, there = NONE, thread = NONE;
    CHECK(K(DuplicateHandle)(SELF,event,child.process,&there,0,0,2) && there);
    CHECK(K(DuplicateHandle)(child.process,there,SELF,&mine,0,0,3) && K(SetEvent)(mine) && WaitForSingleObject(event,0) == 0);
    CHECK(FAILS(K(DuplicateHandle)(child.process,there,SELF,&mine,0,0,2),6)); // DUPLICATE_CLOSE_SOURCE
    CHECK(K(DuplicateHandle)(child.process,SELF,SELF,&thread,0,0,2) && (DWORD)K(GetProcessId)(thread) == child.pid);
    CHECK(K(SetEvent)((HANDLE)shared[1]) && finish(&child) == 5 && WaitForSingleObject(thread,0) == 0);
    CHECK((DWORD)K(SetFilePointer)(file,0,NONE,1) == 2);
    (void)done;
    return CloseHandle(thread)+CloseHandle(event)+CloseHandle(view)+CloseHandle(file) == 4 ? 0 : 1;
}

static int still(volatile LONG* value) {
    const LONG before = *value;
    K(Sleep)(30);
    return *value == before;
}
static int threads(void) {
    static struct { _Alignas(16) Va words[154]; } context;
    char line[64];
    DWORD code = 0;
    Child child;
    HANDLE view = (HANDLE)K(CreateFileMappingA)(INVALID_HANDLE_VALUE,&inheritable,4,0,4096,NONE);
    volatile LONG* shared = (volatile LONG*)K(MapViewOfFile)(view,2,0ull,0ull,0ull);
    C(sprintf)(line,"counts %llu",view);
    CHECK(shared && start(&child,line,1,0,0,4));
    CHECK((DWORD)K(SuspendThread)(child.thread) == 1 && (DWORD)K(ResumeThread)(child.thread) == 2 &&
          (DWORD)K(ResumeThread)(child.thread) == 1);
    for (int i = 0; i < 1000 && !(shared[2] && shared[3] && shared[4]); ++i) K(Sleep)(10);
    CHECK(shared[2] && shared[3]);
    HANDLE second = (HANDLE)K(OpenThread)(0x1fffff,0,(Va)(DWORD)shared[4]);
    CHECK(second && (DWORD)K(GetThreadId)(second) == (DWORD)shared[4] && (DWORD)K(GetProcessIdOfThread)(second) == child.pid);
    CHECK((DWORD)K(SuspendThread)(child.thread) == 0 && (DWORD)K(SuspendThread)(child.thread) == 1);
    K(Sleep)(50);
    CHECK(still(&shared[3]) && !still(&shared[2]));
    ((DWORD*)&context)[12] = 0x10000b; // CONTEXT_FULL
    CHECK(K(GetThreadContext)(child.thread,&context) && context.words[19] && context.words[31]);
    CHECK((DWORD)K(SuspendThread)(second) == 0);
    K(Sleep)(50);
    CHECK(still(&shared[2]) && (DWORD)K(ResumeThread)(second) == 1 && !still(&shared[2]));
    CHECK((DWORD)K(ResumeThread)(child.thread) == 2 && still(&shared[3]) && (DWORD)K(ResumeThread)(child.thread) == 1 && !still(&shared[3]));
    CHECK(K(TerminateThread)(second,12) && K(GetExitCodeThread)(child.thread,&code) && code == 259);
    K(Sleep)(50);
    CHECK(still(&shared[2]) && !still(&shared[3]));
    CHECK(K(TerminateProcess)(child.process,66) && finish(&child) == 66);
    return CloseHandle(second)+CloseHandle(view) == 2 ? 0 : 1;
}

static int strangers(void) {
    char line[64];
    DWORD code = 0;
    Child child;
    HANDLE view = (HANDLE)K(CreateFileMappingA)(INVALID_HANDLE_VALUE,&inheritable,4,0,4096,NONE);
    volatile LONG* shared = (volatile LONG*)K(MapViewOfFile)(view,2,0ull,0ull,0ull);
    C(sprintf)(line,"launches %llu",view);
    CHECK(shared && start(&child,line,1,0,0,0) && finish(&child) == 0 && shared[6]);
    HANDLE other = (HANDLE)K(OpenProcess)(0x1fffff,0,(Va)(DWORD)shared[6]);
    CHECK(other && WaitForSingleObject(other,0) == 258 && K(GetExitCodeProcess)(other,&code) && code == 259);
    CHECK(K(TerminateProcess)(other,77) && WAIT(other) == 0 && K(GetExitCodeProcess)(other,&code) && code == 77);
    CHECK(FAILS(K(OpenProcess)(0x1fffff,0,4ull),87));
    return CloseHandle(other)+CloseHandle(view) == 2 ? 0 : 1;
}

static int pipes(void) {
    char line[96], text[8];
    DWORD done = 0, server = 0;
    Child child;
    HANDLE pipe = (HANDLE)K(CreateNamedPipeA)("\\\\.\\pipe\\shared-handles",3ull,0ull,1ull,512ull,512ull,0ull,&inheritable);
    CHECK(pipe != INVALID_HANDLE_VALUE);
    C(sprintf)(line,"serves %llu %lu",pipe,GetCurrentProcessId());
    CHECK(start(&child,line,1,0,0,0) && CloseHandle(pipe));
    HANDLE client = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 1000 && client == INVALID_HANDLE_VALUE; ++i) {
        client = (HANDLE)K(CreateFileA)("\\\\.\\pipe\\shared-handles",0xc0000000ull,0ull,NONE,3ull,0ull,NONE);
        if (client == INVALID_HANDLE_VALUE) K(Sleep)(10);
    }
    CHECK(client != INVALID_HANDLE_VALUE && K(GetNamedPipeServerProcessId)(client,&server));
    CHECK(K(WriteFile)(client,"hello",5,&done,NONE) && K(ReadFile)(client,text,8,&done,NONE) && done == 5);
    CHECK(finish(&child) == 9 && CloseHandle(client));
    // The pipe exists all the time while it passes to a child, and a reply
    // reaches a client that already waits for it although the server leaves.
    for (int i = 0; i < 3; ++i) {
        pipe = (HANDLE)K(CreateNamedPipeA)("\\\\.\\pipe\\shared-reply",0x80003ull,6ull,1ull,512ull,512ull,0ull,&inheritable);
        CHECK(pipe != INVALID_HANDLE_VALUE);
        C(sprintf)(line,"replies %llu",pipe);
        CHECK(start(&child,line,1,&pipe,1,0) && CloseHandle(pipe));
        client = (HANDLE)K(CreateFileA)("\\\\.\\pipe\\shared-reply",0xc0000000ull,0ull,NONE,3ull,0ull,NONE);
        CHECK(client != INVALID_HANDLE_VALUE);
        DWORD mode = 2;
        CHECK(K(SetNamedPipeHandleState)(client,&mode,NONE,NONE));
        CHECK(K(TransactNamedPipe)(client,"hello",5ull,text,8ull,&done,NONE) && done == 6 && !C(memcmp)(text,"answer",6));
        CHECK(finish(&child) == 11 && FAILS(K(ReadFile)(client,text,8,&done,NONE),233) && CloseHandle(client));
    }
    return 0;
}

static int standard_output(void) {
    char line[64], text[16];
    DWORD done = 0;
    Child child;
    HANDLE reader, writer, event = (HANDLE)K(CreateEventA)(&inheritable,0,0,NONE);
    CHECK(K(CreatePipe)(&reader,&writer,&inheritable,0ull) && K(SetHandleInformation)(reader,1,0));
    C(sprintf)(line,"closes %llu %llu",writer,event);
    output = writer;
    const int started = start(&child,line,1,0,0,0);
    output = NONE;
    CHECK(started && CloseHandle(writer));
    CHECK(K(ReadFile)(reader,text,16,&done,NONE) && done >= 8 && !C(memcmp)(text,"printed",7));
    CHECK(FAILS(K(ReadFile)(reader,text,16,&done,NONE),109) && WaitForSingleObject(child.process,0) == 258);
    CHECK(K(SetEvent)(event) && finish(&child) == 6);
    return CloseHandle(reader)+CloseHandle(event) == 2 ? 0 : 1;
}

static int crt_descriptors(void) {
    char line[3][8], text[16];
    int ends[2], lost[2];
    const int file = (int)C(_open)("C:\\shared_handles.txt",0x8000ull,0);
    CHECK(file > 2 && (int)C(_read)((Va)file,text,2) == 2);
    CHECK(!(int)C(_pipe)(ends,256ull,0x8000ull) && !(int)C(_pipe)(lost,256ull,0x8080ull));
    C(sprintf)(line[0],"%d",file);
    C(sprintf)(line[1],"%d",ends[1]);
    C(sprintf)(line[2],"%d",lost[1]);
    CHECK((int)C(_spawnl)(0ull,path,"child","descriptors",line[0],line[1],line[2],NONE) == 11);
    CHECK(!(int)C(_close)((Va)ends[1]) && (int)C(_read)((Va)ends[0],text,16ull) == 15 && !C(memcmp)(text,"from the child\n",15));
    CHECK((int)C(_read)((Va)ends[0],text,16ull) == 0);
    CHECK((int)C(_read)((Va)file,text,1ull) == 1 && text[0] == '6'); // one position for both
    return (int)C(_close)((Va)file)+(int)C(_close)((Va)ends[0])+(int)C(_close)((Va)lost[0])+(int)C(_close)((Va)lost[1]);
}

static DWORD message(HANDLE port, DWORD* process) {
    DWORD code = 0;
    Va key = 0, value = 0;
    *process = 0;
    if (!K(GetQueuedCompletionStatus)(port,&code,&key,&value,20000) || key != 0x77) return 0;
    *process = (DWORD)value;
    return code;
}
static int jobs(void) {
    static DWORD limits[36];
    static struct { DWORD assigned, listed; Va ids[8]; } list;
    char line[64];
    DWORD process = 0, code = 0;
    int in = 1;
    Child child;
    HANDLE view = (HANDLE)K(CreateFileMappingA)(INVALID_HANDLE_VALUE,&inheritable,4,0,4096,NONE);
    volatile LONG* shared = (volatile LONG*)K(MapViewOfFile)(view,2,0ull,0ull,0ull);
    HANDLE job = (HANDLE)K(CreateJobObjectA)(NONE,"SharedJob");
    struct { Va key; HANDLE port; } target = {0x77,(HANDLE)K(CreateIoCompletionPort)(INVALID_HANDLE_VALUE,NONE,0,0)};
    CHECK(shared && job && target.port && K(IsProcessInJob)(SELF,job,&in) && !in);
    limits[4] = 8;
    limits[10] = 3;
    CHECK(K(SetInformationJobObject)(job,9,limits,144) && K(SetInformationJobObject)(job,7,&target,16));
    C(sprintf)(line,"member %llu",view);
    CHECK(start(&child,line,1,0,0,4) && K(AssignProcessToJobObject)(job,child.process) && (DWORD)K(ResumeThread)(child.thread) == 1);
    CHECK(message(target.port,&process) == 6 && process == child.pid);
    CHECK(finish(&child) == 4);
    CHECK(message(target.port,&process) == 6 && process == (DWORD)shared[7]);
    CHECK(message(target.port,&process) == 6 && process == (DWORD)shared[8]);
    CHECK(message(target.port,&process) == 8 && process == (DWORD)shared[8]);
    CHECK(message(target.port,&process) == 7 && process == child.pid);
    CHECK(K(QueryInformationJobObject)(job,3,&list,sizeof list,NONE) && list.listed == 1 && list.ids[0] == (DWORD)shared[7]);
    // The descendant is still there; the job ends it.
    HANDLE other = (HANDLE)K(OpenProcess)(0x1fffff,0,(Va)(DWORD)shared[7]);
    CHECK(other && WaitForSingleObject(other,0) == 258 && K(TerminateJobObject)(job,55) && WAIT(other) == 0);
    CHECK(K(GetExitCodeProcess)(other,&code) && code == 55);
    CHECK(message(target.port,&process) == 7 && process == (DWORD)shared[7] && message(target.port,&process) == 4);
    CHECK(CloseHandle(other) && CloseHandle(job) && CloseHandle(target.port));
    CHECK(!K(OpenJobObjectA)(4ull,0,"SharedJob") && GetLastError() == 2);

    C(sprintf)(line,"holds %llu",view);
    CHECK(start(&child,line,1,0,0,0));
    for (int i = 0; i < 1000 && !shared[9]; ++i) K(Sleep)(10);
    other = (HANDLE)K(OpenProcess)(0x1fffff,0,(Va)(DWORD)shared[9]);
    CHECK(other && WaitForSingleObject(other,0) == 258 && K(TerminateProcess)(child.process,1) && finish(&child) == 1);
    CHECK(WAIT(other) == 0 && CloseHandle(other) && CloseHandle(view));
    return 0;
}

int main(void) {
    static char line[1024];
    static char* v[16];
    int count = 0, quoted = 0;
    kernel = GetModuleHandleA("kernel32.dll");
    crt = GetModuleHandleA("msvcrt.dll");
    GetModuleFileNameA(0,path,sizeof path);
    // The entry point takes no arguments; they follow the quoted program.
    C(strncpy)(line,(const char*)K(GetCommandLineA)(),(Va)sizeof line-1);
    for (char* p = line; *p && count < 15;) {
        while (*p == ' ') ++p;
        if (!*p) break;
        v[count++] = p;
        for (; *p && (quoted || *p != ' '); ++p) if (*p == '"') quoted = !quoted;
        if (*p) *p++ = 0;
    }
    // A child is marked, so that one without its role can never act as the parent.
    if (K(GetEnvironmentVariableA)("SHARED_HANDLES_CHILD",NONE,0)) {
        role = count > 1 ? v[1] : "nothing";
        if (!C(strcmp)(role,"inherits")) return inherits(v+2);
        if (!C(strcmp)(role,"names")) return names();
        if (!C(strcmp)(role,"copies")) return copies(v+2);
        if (!C(strcmp)(role,"counts")) return counts(v+2);
        if (!C(strcmp)(role,"launches")) return launches(v+2);
        if (!C(strcmp)(role,"serves")) return serves(v+2);
        if (!C(strcmp)(role,"replies")) return replies(v+2);
        if (!C(strcmp)(role,"descriptors")) return descriptors(v+2);
        if (!C(strcmp)(role,"closes")) return closes(v+2);
        if (!C(strcmp)(role,"member")) return member(v+2);
        if (!C(strcmp)(role,"holds")) return holds(v+2);
        if (!C(strcmp)(role,"sleep")) { K(Sleep)(60000); return 0; }
        printf("unknown role %s\n",role);
        return 99;
    }
    if (count > 1 || !K(SetEnvironmentVariableA)("SHARED_HANDLES_CHILD","1")) return 98;
    printf("inheritance: %d\n",inheritance());
    printf("named objects: %d\n",named());
    printf("duplicates: %d\n",duplicates());
    printf("threads: %d\n",threads());
    printf("strangers: %d\n",strangers());
    printf("pipes: %d\n",pipes());
    printf("standard output: %d\n",standard_output());
    printf("descriptors: %d\n",crt_descriptors());
    printf("jobs: %d\n",jobs());
    K(DeleteFileA)("C:\\shared_handles.txt");
    return 0;
}
