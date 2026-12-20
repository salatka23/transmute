// An independent Win64 program using the CRT's public termination APIs
// and the ABI used by exception object constructors and destructors.
extern "C" {
#include "api.h"
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
using Handler=void (*)();
using Signal=void (*)(int);
IMPORT Handler set_terminate(Handler);
IMPORT Handler _get_terminate();
IMPORT Handler _get_purecall_handler();
IMPORT Handler _set_purecall_handler(Handler);
IMPORT void terminate();
IMPORT void __std_terminate();
IMPORT int _purecall();
IMPORT Signal signal(int,Signal);
IMPORT void* malloc(u64);
IMPORT void free(void*);
IMPORT u64 _msize(void*);
struct Message { const char* text; bool owned; };
IMPORT void __std_exception_copy(const Message*,Message*);
IMPORT void __std_exception_destroy(Message*);
}

static void pure() { PRINT("pure virtual\n"); }
static void handler() { PRINT("terminate\n"); }
static void quit() { PRINT("user handler\n"); ExitProcess(0x76543211); }
static void stopped(int sig) { if (sig==22) PRINT("SIGABRT\n"); }
static void rerun() {
    PRINT("recursive\n");
    terminate();
}
static NOINLINE void fail() { throw 43; }
static NOINLINE void boundary() noexcept { fail(); }
static u32 other(void* token) {
    if (_get_terminate() || _get_purecall_handler()!=pure || set_terminate(quit)) return 12;
    if (token) _purecall();
    return _get_terminate()==quit ? 15 : 13;
}
static NOINLINE int exceptions() {
    Message literal{"literal",false},copy{};
    __std_exception_copy(&literal,&copy);
    if (copy.text!=literal.text || copy.owned) return 31;
    __std_exception_destroy(&copy);
    if (copy.text || copy.owned) return 32;
    Message empty{};
    __std_exception_copy(&empty,&copy);
    if (copy.text || copy.owned) return 33;
    char *data=(char*)malloc(8);
    if (!data) return 34;
    data[0]='o'; data[1]='k'; data[2]=0;
    Message source{data,true};
    __std_exception_copy(&source,&copy);
    if (!copy.owned || !copy.text || copy.text==data || _msize((void*)copy.text)<3) return 35;
    data[0]='X';
    __std_exception_destroy(&source);
    if (source.text || source.owned || copy.text[0]!='o' || copy.text[1]!='k' || copy.text[2]) return 36;
    __std_exception_destroy(&copy);
    __std_exception_destroy(&copy);
    if (copy.text || copy.owned) return 37;
    return 0;
}

extern "C" unsigned entry(u64 mode) {
    if (!mode) {
        const auto result=exceptions();
        if (result) return result;
    }
    if (_get_terminate() || _get_purecall_handler()) return 41;
    if (set_terminate(handler) || _set_purecall_handler(pure)) return 42;
    if (signal(22,stopped)) return 43;
    if (!mode || mode==5) {
        auto thread=CreateThread(0,0,other,(void*)mode,0,0);
        if (!thread || WaitForSingleObject(thread,5000)) return 44;
        u32 code;
        if (!GetExitCodeThread(thread,&code) || code!=15 || !CloseHandle(thread)) return 45;
        if (_get_terminate()!=handler || _get_purecall_handler()!=pure) return 46;
        if (set_terminate(nullptr)!=handler || _set_purecall_handler(nullptr)!=pure) return 47;
        return PRINT("C++ CRT copy and handlers OK\n") ? 0 : 48;
    }
    if (mode==1) terminate();
    if (mode==2) __std_terminate();
    if (mode==3) fail();
    if (mode==4) throw;
    if (mode==6) {
        set_terminate(quit);
        terminate();
    }
    if (mode==7) {
        try { boundary(); }
        catch (...) { return 49; }
    }
    if (mode==8) {
        set_terminate(rerun);
        terminate();
    }
    return 50;
}
