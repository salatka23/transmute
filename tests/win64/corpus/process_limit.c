// TRANSMUTE_MAX_PROCESSES bounds the live processes of a test, so that a
// program that starts itself without end cannot fill the machine. The test
// runs with a limit of 4: this process and three children.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
typedef struct { DWORD cb; Va text[3]; DWORD numbers[8]; short show, reserved; Va more, std[3]; } Startup;
typedef struct { HANDLE process, thread; DWORD pid, tid; } Child;
static HMODULE kernel;
static char path[260];

static int start(Child* child) {
    static char line[] = "waits";
    static Startup startup = {sizeof startup};
    return (int)K(CreateProcessA)(path,line,(Va)0,(Va)0,(Va)0,(Va)0,(Va)0,(Va)0,&startup,child);
}
static int stop(Child* child) {
    int ended = (int)K(TerminateProcess)(child->process,(Va)3) && WaitForSingleObject(child->process,20000) == 0;
    return CloseHandle(child->thread) && CloseHandle(child->process) && ended;
}

int main(void) {
    Child children[8];
    int count = 0, stopped = 0;
    kernel = GetModuleHandleA("kernel32.dll");
    // Children are marked and only wait.
    if (K(GetEnvironmentVariableA)("PROCESS_LIMIT_CHILD",(Va)0,(Va)0)) { K(Sleep)((Va)30000); return 0; }
    if (!K(SetEnvironmentVariableA)("PROCESS_LIMIT_CHILD","1")) return 1;
    GetModuleFileNameA(0,path,sizeof path);
    while (count < 8 && start(&children[count])) ++count;
    printf("started %d, then error %lu\n",count,GetLastError());
    if (count) stopped += stop(&children[--count]);
    printf("after one ends: %d\n",start(&children[count]));
    ++count;
    printf("and again: %d\n",start(&children[count]));
    while (count) stopped += stop(&children[--count]);
    printf("stopped %d\n",stopped);
    return 0;
}
