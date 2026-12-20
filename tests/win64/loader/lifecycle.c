// Independent guest ordering oracle for plugin graphs. Only the EXE owns a
// static reference to the recorder. Each nibble is a DllMain notification.
#include "api.h"

#if defined(RECORDER)
static u64 history;
EXPORT void mark(u32 n) { history=(history<<4)|n; }
EXPORT u64 take(void) { u64 result=history; history=0; return result; }
#else
IMPORT void mark(u32);
IMPORT u64 take(void);

#if defined(DRIVER)
typedef u32 (*operation)(void);
IMPORT int GetModuleHandleExW(u32,const u16*,handle*);
static operation cell;
static handle started,ready;
static u32 worker(void* unused) {
    if (!SetEvent(started) || WaitForSingleObject(ready,5000)) return 1;
    return cell()==23 && cell()==24 ? 0 : 2;
}

static int tls(void) {
    // The DLL is first loaded *after* a worker has started. Both live TEBs
    // must receive separate templates, without synthesizing thread attach.
    started=CreateEventW(0,0,0,0);
    ready=CreateEventW(0,0,0,0);
    handle thread=CreateThread(0,0,worker,0,0,0);
    if (!thread || WaitForSingleObject(started,5000)) return 1;
    handle dll=LoadLibraryW(W("cells.dll"));
    cell=(operation)GetProcAddress(dll,"cell");
    if (!dll || !cell || cell()!=23 || take()!=0xc || !SetEvent(ready)) return 2;
    u32 code=111;
    if (WaitForSingleObject(thread,5000) || !GetExitCodeThread(thread,&code) || code ||
        !CloseHandle(thread) || !CloseHandle(ready) || !CloseHandle(started)) return 3;
    if (cell()!=24 || !FreeLibrary(dll) || take()!=0xd) return 4;
    // Exhaust a non-recycling 512-slot table and detect stale template data.
    for (u32 i=0;i<515;++i) {
        dll=LoadLibraryW(W("cells.dll"));
        cell=(operation)GetProcAddress(dll,"cell");
        if (!dll || !cell || cell()!=23 || !FreeLibrary(dll) || take()!=0xcd) return 5;
    }
    return 0;
}

u32 entry(u32 test) {
    if (test==1) {
        if (LoadLibraryW(W("reject.dll")) || GetLastError()!=1114) return 1;
        if (GetModuleHandleW(W("reject")) || GetModuleHandleW(W("leaf")) || take()!=0x1562) return 2;
        if (LoadLibraryW(W("bad.dll")) || GetLastError()!=193) return 3;
    } else if (test==2) {
        if (LoadLibraryW(W("missing.dll")) || GetLastError()!=126 || GetModuleHandleW(W("missing"))) return 4;
        if (LoadLibraryW(W("wrong.dll")) || GetLastError()!=127 || GetModuleHandleW(W("wrong")) ||
            GetModuleHandleW(W("leaf")) || take()) return 5;
    } else if (test==3) {
        handle a=LoadLibraryW(W("plugin.dll"));
        handle b=LoadLibraryW(W("other.dll"));
        if (!a || !b || take()!=0x137 || !GetModuleHandleW(W("leaf"))) return 6;
        if (LoadLibraryW(W("PLUGIN"))!=a || !FreeLibrary(a) || take()) return 7;
        if (!FreeLibrary(a) || take()!=4 || !GetModuleHandleW(W("leaf"))) return 8;
        if (!FreeLibrary(b) || take()!=0x82 || GetModuleHandleW(W("leaf"))) return 9;
    } else if (test==4) {
        handle a=LoadLibraryW(W("leaf.dll")), b=LoadLibraryW(W("C:\\資料\\LEAF.dll"));
        if (!a || !b || a==b || GetModuleHandleW(W("Leaf"))!=a ||
            GetModuleHandleW(W("C:\\資料\\leaf.dll"))!=b) return 10;
        operation first=(operation)GetProcAddress(a,"value"), second=(operation)GetProcAddress(b,"value");
        if (!first || !second || first()!=73 || second()!=42 || take()!=0x11) return 11;
        if (LoadLibraryW(W("C:\\app\\LEAF"))!=a || !FreeLibrary(a) || !FreeLibrary(a) ||
            GetModuleHandleW(W("leaf.dll"))!=b || GetModuleHandleW(W("C:\\app\\Leaf.dll")) ||
            !FreeLibrary(b) || take()!=0x22) return 12;
    } else if (test==5) {
        handle a=LoadLibraryW(W("cycle_a.dll"));
        operation op=(operation)GetProcAddress(a,"cycle");
        handle b=GetModuleHandleW(W("cycle_b"));
        if (!a || !b || !op || op()!=51 || take()!=0x9a) return 13;
        if (LoadLibraryW(W("CYCLE_B"))!=b || !FreeLibrary(a) || take() ||
            GetModuleHandleW(W("cycle_a"))!=a || !FreeLibrary(b) || take()!=0xbe ||
            GetModuleHandleW(W("cycle_a")) || GetModuleHandleW(W("cycle_b"))) return 14;
    } else if (test==6) {
        int failure=tls();
        if (failure) return 20+failure;
    } else if (test==7) {
        // A missing function reached while executing DllMain is an unsupported
        // service diagnostic, never a recoverable missing module.
        LoadLibraryW(W("trap.dll"));
        return 30;
    } else if (test==8) {
        handle a=LoadLibraryW(W("plugin.dll"));
        handle leaf=0;
        if (!a || !GetModuleHandleExW(0,W("leaf"),&leaf) || !leaf || take()!=0x13 ||
            !FreeLibrary(a) || take()!=4 || !GetModuleHandleW(W("leaf")) ||
            !FreeLibrary(leaf) || take()!=2 || GetModuleHandleW(W("leaf"))) return 31;
        a=LoadLibraryW(W("plugin.dll"));
        if (!a || !GetModuleHandleExW(1,W("leaf"),&leaf) || !FreeLibrary(a) ||
            !FreeLibrary(leaf) || take()!=0x134 || !GetModuleHandleW(W("leaf"))) return 32;
    }
    // A previous rejected/failed load must not poison a subsequent good one.
    if (test==1 || test==2) {
        handle a=LoadLibraryW(W("plugin"));
        if (!a || take()!=0x13 || !FreeLibrary(a) || take()!=0x42) return 33;
    }
    return PRINT("plugin lifecycle verified\n") ? 0 : 34;
}
#else
// The absolute pointer forces a real DIR64 relocation in every executable DLL.
static u32 anchor;
EXPORT u32* origin=&anchor;
#if defined(LEAF)
EXPORT u32 value(void) { return LEAF; }
#elif defined(CYCLE_A)
IMPORT u32 other(void);
EXPORT u32 seed(void) { return 49; }
EXPORT u32 cycle(void) { return other()+1; }
#elif defined(CYCLE_B)
IMPORT u32 seed(void);
EXPORT u32 other(void) { return seed()+1; }
#elif defined(CELLS)
typedef void (*Callback)(handle,u32,handle);
u32 _tls_index;
__attribute__((section(".tls"))) u32 initial[]={23};
static void on_tls(handle m,u32 reason,handle reserved) {
    if (reason==1) mark(12);
    if (reason==0) mark(13);
}
static Callback callbacks[]={on_tls,0};
const struct {
    u32 *begin,*end,*index;
    Callback* callbacks;
    u32 zero,alignment;
} _tls_used={initial,initial+1,&_tls_index,callbacks,8,0x00500000};
EXPORT u32 cell(void) {
    u32** table;
    __asm__("movq %%gs:0x58, %0" : "=r"(table));
    return table[_tls_index] ? (*table[_tls_index])++ : 0;
}
#elif defined(TRAP)
IMPORT void MissingLifecycleService(void);
#elif defined(WRONG)
IMPORT u32 missing_symbol(void);
EXPORT u32 invoke(void) { return missing_symbol(); }
#else
IMPORT u32 value(void);
EXPORT u32 invoke(void) { return value()+1; }
#endif

int DllMain(handle m,u32 reason,handle reserved) {
#if defined(TRAP)
    MissingLifecycleService();
#elif !defined(CELLS)
    if (reason==1) mark(ATTACH);
    if (reason==0) mark(DETACH);
#endif
#ifdef REJECT
    return reason!=1;
#else
    return 1;
#endif
}
#endif
#endif
