// The CRT, complex, DbgHelp and platform services that large applications
// import directly. Expected values follow the published contracts.
#include "compat.h"

typedef struct { double re, im; } Z;
typedef struct { float re, im; } C;
typedef struct { int* entry; size_t size; int used; } HeapInfo;
typedef struct { long long seconds; long nanoseconds; } Timespec;
typedef struct { DWORD size, type; ULONGLONG module_reserved[2]; DWORD index, length; ULONGLONG base;
                 DWORD flags; ULONGLONG value, address; DWORD reg, scope, tag, name_length, capacity;
                 char name[256]; } Symbol;
_Static_assert(__builtin_offsetof(Symbol,name) == 84, "SYMBOL_INFO");
typedef struct { _Alignas(16) BYTE bytes[1232]; } Context;
typedef struct { ULONGLONG words[33]; } StackFrame;

static HMODULE crt, kernel, ntdll, debug;
static int failures;
#define CHECK(condition) do { if (!(condition)) { printf("line %d: %s\n",__LINE__,#condition); ++failures; } } while (0)
#define FN(module,name,result,...) \
    result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))GetProcAddress(module,#name); \
    if (!name) { printf("missing %s\n",#name); ++failures; return; }

static int same(const char* a, const char* b) { while (*a && *a == *b) ++a, ++b; return *a == *b; }
static int same_wide(const WCHAR* a, const char* b) {
    while (*a && *a == (BYTE)*b) ++a, ++b;
    return *a == (BYTE)*b;
}
static int near(double a, double b) { const double d = a-b; return d < 1e-12 && d > -1e-12; }

static void integers(void) {
    FN(crt,_itoa,char*,int,char*,int) FN(crt,_ultoa,char*,DWORD,char*,int)
    FN(crt,_i64toa,char*,long long,char*,int) FN(crt,_ui64tow,WCHAR*,ULONGLONG,WCHAR*,int)
    FN(crt,_itoa_s,int,int,char*,size_t,int)
    FN(crt,_lrotl,DWORD,DWORD,int) FN(crt,_lrotr,DWORD,DWORD,int)
    char text[80];
    WCHAR wide[80];
    CHECK(same(_itoa(-255,text,10),"-255"));
    CHECK(same(_itoa(-1,text,16),"ffffffff"));
    CHECK(same(_ultoa(4294967295u,text,36),"1z141z3"));
    CHECK(same(_i64toa(-9223372036854775807ll-1,text,10),"-9223372036854775808"));
    CHECK(same_wide(_ui64tow(~0ull,wide,2),"1111111111111111111111111111111111111111111111111111111111111111"));
    CHECK(_itoa_s(1234,text,5,10) == 0 && same(text,"1234"));
    CHECK(_lrotl(0x80000001u,4) == 0x18 && _lrotr(0x80000001u,4) == 0x18000000u);
}

static void floating(void) {
    FN(crt,_dtest,short,double*) FN(crt,_fdtest,short,float*)
    FN(crt,nexttoward,double,double,double) FN(crt,nexttowardf,float,float,double)
    FN(crt,nan,double,const char*)
    FN(crt,feclearexcept,int,int) FN(crt,fetestexcept,int,int)
    FN(crt,fegetround,int,void) FN(crt,fesetround,int,int)
    FN(crt,_ecvt_s,int,char*,size_t,double,int,int*,int*)
    double zero = 0, one = 1, tiny = 5e-324, inf = 1e308*10, number = nan("");
    float half = 0.5f;
    CHECK(_dtest(&zero) == 0 && _dtest(&one) == -1 && _dtest(&tiny) == -2 && _dtest(&inf) == 1 && _dtest(&number) == 2);
    CHECK(_fdtest(&half) == -1);
    CHECK(nexttoward(1,2) == 1.0000000000000002 && nexttoward(1,1) == 1);
    CHECK(nexttowardf(1,1.0000000001) == 1.00000012f && nexttowardf(1,0) < 1);

    CHECK(feclearexcept(0x1f) == 0 && fetestexcept(0x1f) == 0);
    volatile double a = 1, b = 0, c = 3;
    volatile double result = a/b;
    CHECK(fetestexcept(0x1f) == 8);
    result = a/c;
    CHECK(fetestexcept(0x1f) == 9);
    CHECK(feclearexcept(8) == 0 && fetestexcept(0x1f) == 1);
    const double down = (fesetround(0x100),a/c), up = (fesetround(0x200),a/c);
    CHECK(fegetround() == 0x200);
    CHECK(fesetround(0) == 0 && down < up && fesetround(0x400) != 0);
    (void)result;

    char digits[32];
    int point = 9, sign = 9;
    CHECK(_ecvt_s(digits,sizeof digits,-1234.5678,6,&point,&sign) == 0);
    CHECK(same(digits,"123457") && point == 4 && sign == 1);
}

static void complex_numbers(void) {
    FN(crt,csqrt,Z,Z) FN(crt,cexp,Z,Z) FN(crt,cabs,double,Z) FN(crt,cpow,Z,Z,Z)
    FN(crt,csqrtf,C,C) FN(crt,cabsf,float,C) FN(crt,_Cmulcc,Z,Z,Z) FN(crt,_Cbuild,Z,double,double)
    FN(crt,_FCbuild,C,float,float) FN(crt,norm,double,Z)
    Z r = csqrt((Z){-4,0});
    CHECK(near(r.re,0) && near(r.im,2));
    r = cexp((Z){0,3.141592653589793});
    CHECK(near(r.re,-1) && near(r.im,0));
    CHECK(near(cabs((Z){3,4}),5) && near(norm((Z){3,4}),25));
    r = cpow((Z){0,1},(Z){2,0});
    CHECK(near(r.re,-1) && near(r.im,0));
    r = _Cmulcc((Z){1,2},(Z){3,4});
    CHECK(r.re == -5 && r.im == 10);
    r = _Cbuild(1.5,-2);
    CHECK(r.re == 1.5 && r.im == -2);
    C f = csqrtf((C){0,2});
    CHECK(near(f.re,1) && near(f.im,1) && cabsf((C){3,4}) == 5);
    f = _FCbuild(1.5f,-2);
    CHECK(f.re == 1.5f && f.im == -2);
}

static void process_state(void) {
    FN(crt,_timespec64_get,int,Timespec*,int) FN(crt,_set_error_mode,int,int)
    FN(crt,_heapwalk,int,HeapInfo*) FN(crt,malloc,void*,size_t) FN(crt,free,void,void*)
    FN(crt,_time64,long long,void*)
    Timespec now = {0};
    CHECK(_timespec64_get(&now,1) == 1 && _timespec64_get(&now,2) == 0);
    const long long delta = _time64(NULL)-now.seconds;
    CHECK(delta >= 0 && delta < 5 && now.nanoseconds >= 0 && now.nanoseconds < 1000000000);
    CHECK(_set_error_mode(3) == 0 && _set_error_mode(1) == 0 && _set_error_mode(0) == 1);
    void* block = malloc(12345);
    HeapInfo info = {0};
    int state, found = 0;
    while ((state = _heapwalk(&info)) == -2) if ((void*)info.entry == block) found = info.used == 1 && info.size >= 12345;
    CHECK(state == -5 && found);
    free(block);
}

static BOOL CALLBACK count_module(const char* name, ULONGLONG base, DWORD size, void* total) {
    if (base == (ULONGLONG)GetModuleHandleA(NULL) && size && name[0]) *(int*)total += 1;
    return TRUE;
}
typedef BOOL (*Walk)(DWORD,HANDLE,HANDLE,StackFrame*,void*,void*,void*,void*,void*);
// Walks its own live stack: returns the frames and records their addresses.
__declspec(dllexport) __declspec(noinline) int walked_frame(void (*capture)(Context*), Walk walk, ULONGLONG* pcs) {
    static Context context;
    static StackFrame frame;
    int count = 0;
    capture(&context);
    while (count < 64 && walk(0x8664,(HANDLE)-1,(HANDLE)-2,&frame,&context,NULL,NULL,NULL,NULL))
        pcs[count++] = frame.words[0];
    return count;
}
static void symbols(void) {
    FN(debug,SymInitialize,BOOL,HANDLE,const char*,BOOL) FN(debug,SymCleanup,BOOL,HANDLE)
    FN(debug,SymSetOptions,DWORD,DWORD) FN(debug,SymGetOptions,DWORD,void)
    FN(debug,SymFromAddr,BOOL,HANDLE,ULONGLONG,ULONGLONG*,Symbol*)
    FN(debug,SymFromName,BOOL,HANDLE,const char*,Symbol*)
    FN(debug,SymGetModuleBase64,ULONGLONG,HANDLE,ULONGLONG)
    FN(debug,EnumerateLoadedModules64,BOOL,HANDLE,BOOL (*)(const char*,ULONGLONG,DWORD,void*),void*)
    FN(debug,StackWalk64,BOOL,DWORD,HANDLE,HANDLE,StackFrame*,void*,void*,void*,void*,void*)
    FN(debug,UnDecorateSymbolName,DWORD,const char*,char*,DWORD,DWORD)
    FN(debug,ImageNtHeader,void*,void*)
    FN(ntdll,RtlCaptureContext,void,Context*)
    const HANDLE self = (HANDLE)-1;
    const ULONGLONG address = (ULONGLONG)walked_frame, base = (ULONGLONG)GetModuleHandleA(NULL);
    static Symbol symbol;
    symbol.size = 88;
    symbol.capacity = sizeof symbol.name;
    CHECK(!SymFromAddr(self,address,NULL,&symbol));
    CHECK(SymInitialize(self,NULL,TRUE));
    CHECK(SymSetOptions(SymGetOptions() | 2) & 2);
    ULONGLONG displacement = 99;
    CHECK(SymFromAddr(self,address+1,&displacement,&symbol));
    CHECK(displacement == 1 && symbol.address == address && symbol.base == base && same(symbol.name,"walked_frame"));
    symbol.address = 0;
    CHECK(SymFromName(self,"walked_frame",&symbol) && symbol.address == address);
    CHECK(SymGetModuleBase64(self,address) == base && SymGetModuleBase64(self,16) == 0);
    int modules = 0;
    CHECK(EnumerateLoadedModules64(self,count_module,&modules) && modules == 1);

    static ULONGLONG pcs[64];
    const int frames = walked_frame(RtlCaptureContext,StackWalk64,pcs);
    int inside = 0;
    for (int i = 0; i < frames; ++i) inside += SymGetModuleBase64(self,pcs[i]) == base;
    CHECK(pcs[0] > address && pcs[0] < address+256);
    CHECK(frames < 64 && inside >= 2); // at least walked_frame and main

    char text[64];
    CHECK(UnDecorateSymbolName("?draw@Mesh@scene@@QEAAXXZ",text,sizeof text,0x1000) == 17);
    CHECK(same(text,"scene::Mesh::draw"));
    CHECK((BYTE*)ImageNtHeader(GetModuleHandleA(NULL)) > (BYTE*)base);
    CHECK(SymCleanup(self) && !SymCleanup(self));
}

static volatile LONG control_event = -1;
static BOOL on_control(DWORD event) { control_event = (LONG)event; return TRUE; }
static void platform(void) {
    FN(kernel,PssCaptureSnapshot,DWORD,HANDLE,DWORD,DWORD,HANDLE*)
    FN(kernel,PssQuerySnapshot,DWORD,HANDLE,DWORD,void*,DWORD) FN(kernel,PssFreeSnapshot,DWORD,HANDLE,HANDLE)
    FN(kernel,GetCurrentProcessId,DWORD,void) FN(kernel,SetConsoleCtrlHandler,BOOL,BOOL (*)(DWORD),BOOL)
    FN(kernel,GenerateConsoleCtrlEvent,BOOL,DWORD,DWORD) FN(kernel,Sleep,void,DWORD)
    HANDLE snapshot = NULL;
    static DWORD info[176];
    CHECK(PssCaptureSnapshot((HANDLE)-1,0,0,&snapshot) == 0 && snapshot);
    CHECK(PssQuerySnapshot(snapshot,0,info,sizeof info-4) == 24);
    CHECK(PssQuerySnapshot(snapshot,0,info,sizeof info) == 0 && info[7] == GetCurrentProcessId());
    CHECK(PssFreeSnapshot((HANDLE)-1,snapshot) == 0 && PssFreeSnapshot((HANDLE)-1,snapshot) == 6);

    CHECK(SetConsoleCtrlHandler(on_control,TRUE) && GenerateConsoleCtrlEvent(1,0));
    for (int i = 0; i < 500 && control_event < 0; ++i) Sleep(10);
    CHECK(control_event == 1 && SetConsoleCtrlHandler(on_control,FALSE));

    HMODULE keys = LoadLibraryA("ncrypt.dll");
    FN(keys,NCryptOpenStorageProvider,DWORD,void*,const WCHAR*,DWORD)
    void* provider = NULL;
    CHECK(NCryptOpenStorageProvider(&provider,NULL,0) != 0 && !provider);
}

int main(void) {
    crt = LoadLibraryA("ucrtbase.dll");
    kernel = GetModuleHandleA("kernel32.dll");
    ntdll = GetModuleHandleA("ntdll.dll");
    debug = LoadLibraryA("dbghelp.dll");
    integers();
    floating();
    complex_numbers();
    process_state();
    symbols();
    platform();
    if (failures) return 1;
    printf("application services OK\n");
    return 0;
}
