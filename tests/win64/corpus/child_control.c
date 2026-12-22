// What a program sees and changes in a child that has not started yet:
// memory, the first thread's context, and the STARTUPINFO it is given.
#include "compat.h"

typedef struct { DWORD cb, pad; char *reserved, *desktop, *title; DWORD values[8]; WCHAR show, size; DWORD pad2;
                 BYTE* data; HANDLE in, out, err; } Startup;
typedef struct { HANDLE process, thread; DWORD pid, tid; } Process;
typedef struct { BYTE* base; BYTE* allocation; DWORD first, part; size_t size; DWORD state, protect, type, pad; } Info;
typedef struct { _Alignas(16) BYTE raw[1232]; } Context;
_Static_assert(sizeof(Startup) == 104 && sizeof(Process) == 24, "layouts");
#define FIELD(c,offset) (*(ULONG_PTR*)((c).raw+(offset)))
enum { FLAGS = 0x30, RCX = 0x80, RDX = 0x88, RSP = 0x98, RIP = 0xf8 };

typedef BOOL (*CreateProc)(const char*,char*,void*,void*,BOOL,DWORD,void*,const char*,Startup*,Process*);
typedef void* (*AllocEx)(HANDLE,void*,size_t,DWORD,DWORD);
typedef BOOL (*FreeEx)(HANDLE,void*,size_t,DWORD);
typedef BOOL (*ProtectEx)(HANDLE,void*,size_t,DWORD,DWORD*);
typedef size_t (*QueryEx)(HANDLE,void*,Info*,size_t);
typedef BOOL (*Read)(HANDLE,const void*,void*,size_t,size_t*);
typedef BOOL (*Write)(HANDLE,void*,const void*,size_t,size_t*);
typedef BOOL (*ThreadContext)(HANDLE,Context*);
typedef DWORD (*Resume)(HANDLE);
typedef BOOL (*ExitCode)(HANDLE,DWORD*);
typedef void (*Exit)(DWORD);
typedef void (*GetStartup)(Startup*);
typedef const char* (*CommandLine)(void);
#define IMPORT(type,var,name) type var = (type)GetProcAddress(kernel,name); if (!var) return 2
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)

static volatile DWORD marker = 7;

// Runs in the child in place of its entry point. Nothing has been
// initialized but the libraries.
static DWORD replacement(ULONG_PTR peb) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    Exit leave = (Exit)GetProcAddress(kernel,"ExitProcess");
    leave(marker == 1234 && peb ? 77 : 78);
    return 0;
}

static int child(HMODULE kernel) {
    IMPORT(GetStartup,startup,"GetStartupInfoA");
    Startup s;
    startup(&s);
    return s.cb == sizeof s && s.values[0] == 11 && s.values[3] == 44 && s.values[7] == 0x5 && s.show == 6 &&
           s.title && !strcmp(s.title,"a title") && s.desktop && *s.desktop && marker == 7 ? 55 : 56;
}

int main(void) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    IMPORT(CommandLine,command_line,"GetCommandLineA");
    if (!strcmp(command_line(),"self child")) return child(kernel);
    IMPORT(CreateProc,create,"CreateProcessA");
    IMPORT(AllocEx,allocate,"VirtualAllocEx");
    IMPORT(FreeEx,release,"VirtualFreeEx");
    IMPORT(ProtectEx,protect,"VirtualProtectEx");
    IMPORT(QueryEx,query,"VirtualQueryEx");
    IMPORT(Read,read,"ReadProcessMemory");
    IMPORT(Write,write,"WriteProcessMemory");
    IMPORT(ThreadContext,get_context,"GetThreadContext");
    IMPORT(ThreadContext,set_context,"SetThreadContext");
    IMPORT(Resume,resume,"ResumeThread");
    IMPORT(ExitCode,exit_code,"GetExitCodeProcess");

    char self[MAX_PATH], command[] = "self child";
    CHECK(GetModuleFileNameA(0,self,sizeof self));
    Startup s = {sizeof s};
    s.title = "a title";
    s.values[0] = 11, s.values[3] = 44, s.values[7] = 5; // STARTF_USESHOWWINDOW | STARTF_USEPOSITION
    s.show = 6;
    Process p;
    DWORD code = 0, old = 0;

    // Look, change nothing that matters, and let it run.
    CHECK(create(self,command,0,0,0,4,0,0,&s,&p)); // CREATE_SUSPENDED
    BYTE* block = allocate(p.process,0,0x3000,0x3000,4);
    CHECK(block);
    char text[] = "written from outside", back[sizeof text] = {0};
    size_t count = 0;
    CHECK(write(p.process,block+0xff8,text,sizeof text,&count) && count == sizeof text);
    CHECK(read(p.process,block+0xff8,back,sizeof back,&count) && count == sizeof back && !strcmp(text,back));
    CHECK(protect(p.process,block+0x1000,0x1000,2,&old) && old == 4);
    Info info;
    CHECK(query(p.process,block+0x1000,&info,sizeof info) == sizeof info && info.allocation == block &&
          info.size == 0x1000 && info.protect == 2 && info.state == 0x1000);
    CHECK(!read(p.process,block+0x2ff8,back,16,&count) && GetLastError() == 299);
    CHECK(release(p.process,block,0,0x8000));
    CHECK(!read(p.process,block,back,1,&count) && GetLastError() == 299);
    printf("memory of a suspended child\n");
    CHECK(resume(p.thread) == 1);
    CHECK(!WaitForSingleObject(p.process,20000) && exit_code(p.process,&code));
    printf("child ran, startup information %s\n",code == 55 ? "complete" : "wrong");
    CloseHandle(p.process), CloseHandle(p.thread);

    // Change a variable and the function that the first thread enters.
    CHECK(create(self,command,0,0,0,4,0,0,&s,&p));
    Context context;
    memset(&context,0,sizeof context);
    *(DWORD*)(context.raw+FLAGS) = 0x10000b; // CONTEXT_FULL
    CHECK(get_context(p.thread,&context));
    CHECK(FIELD(context,RIP) && FIELD(context,RCX) && FIELD(context,RDX) && FIELD(context,RSP));
    DWORD value = 0;
    CHECK(read(p.process,(void*)&marker,&value,4,0) && value == 7);
    value = 1234;
    CHECK(write(p.process,(void*)&marker,&value,4,0) && marker == 7);
    FIELD(context,RCX) = (ULONG_PTR)replacement;
    CHECK(set_context(p.thread,&context));
    memset(&context,0,sizeof context);
    *(DWORD*)(context.raw+FLAGS) = 0x100002; // CONTEXT_INTEGER
    CHECK(get_context(p.thread,&context) && FIELD(context,RCX) == (ULONG_PTR)replacement);
    CHECK(resume(p.thread) == 1);
    CHECK(!WaitForSingleObject(p.process,20000) && exit_code(p.process,&code));
    printf("replaced entry point returned %lu\n",code);
    CloseHandle(p.process), CloseHandle(p.thread);
    return 0;
}
