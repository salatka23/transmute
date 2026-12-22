// Multimedia timers: periodic and single callbacks on their own thread, event
// timers, the limit of sixteen and the ways to end one.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef int (*Function)();
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)

static Function start, stop;
static HMODULE kernel;
static Function find(const char* name) { return (Function)GetProcAddress(kernel,name); }
#define GetCurrentThreadId() ((DWORD)find("GetCurrentThreadId")())
#define GetTickCount() ((DWORD)find("GetTickCount")())
#define SetEvent(event) find("SetEvent")(event)
#define Sleep(time) find("Sleep")(time)
#define CreateEventA(a,b,c,d) ((HANDLE)((void* (*)(void*,BOOL,BOOL,const char*))find("CreateEventA"))(a,b,c,d))
static volatile LONG ticks, killed = -1;
static DWORD where;
static HANDLE done;

static void tick(unsigned id, unsigned message, unsigned long long user, unsigned long long a, unsigned long long b) {
    (void)id; (void)message; (void)a; (void)b;
    where = GetCurrentThreadId();
    if (InterlockedIncrement(&ticks) == (LONG)user) SetEvent(done);
}
static void once(unsigned id, unsigned message, unsigned long long user, unsigned long long a, unsigned long long b) {
    (void)message; (void)user; (void)a; (void)b;
    killed = stop(id); // a running timer can end itself
    SetEvent(done);
}

int main(void) {
    HMODULE media = LoadLibraryA("winmm.dll");
    kernel = GetModuleHandleA("kernel32.dll");
    start = (Function)GetProcAddress(media,"timeSetEvent");
    stop = (Function)GetProcAddress(media,"timeKillEvent");
    CHECK(start && stop);
    done = CreateEventA(0,0,0,0);

    const DWORD began = GetTickCount();
    const int beat = start(2,0,tick,(size_t)50,1 | 0x100);
    CHECK(beat && WaitForSingleObject(done,10000) == 0);
    const DWORD took = GetTickCount()-began;
    CHECK(stop(beat) == 0 && stop(beat) == 97);
    const LONG last = ticks;
    Sleep(30);
    printf("periodic: %s, other thread %d, quiet after the end %d\n",took >= 80 ? "in time" : "early",
           where != GetCurrentThreadId(),ticks == last);

    CHECK(start(5,0,once,(size_t)0,0) && WaitForSingleObject(done,10000) == 0);
    printf("single: %ld\n",killed);

    const int signal = start(5,0,done,(size_t)0,0x10);
    CHECK(signal && WaitForSingleObject(done,10000) == 0);
    printf("event: %d\n",stop(signal)); // over, so there is none to end

    int timers[17], count = 0;
    for (int i = 0; i < 17; ++i) count += (timers[i] = start(60000,0,done,(size_t)0,0x10)) != 0;
    printf("at most %d\n",count);
    for (int i = 0; i < count; ++i) CHECK(stop(timers[i]) == 0);
    CHECK(!start(1000001,0,done,(size_t)0,0x10) && !start(5,0,(void*)0,(size_t)0,0));
    return 0;
}
