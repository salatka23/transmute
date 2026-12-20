#include "api.h"

typedef struct {void *begin,*position,*end;} OnExit;
typedef void (*Action)(void);
typedef int (*Initialize)(OnExit*);
typedef int (*Register)(OnExit*,Action);
typedef void* (*Alloc)(u64);
typedef void* (*Array)(u64,u64);
typedef void (*Release)(void*);
typedef void (*Lock)(int);
typedef int (*Configure)(int);
typedef int (*Start)(void);
typedef char** (*Environment)(void);
typedef int* (*ArgCount)(void);
typedef char*** (*ArgList)(void);
static OnExit first,second;
static int sequence;
static Register add;
static void count_call(void){++sequence;}
static void alpha(void){sequence=sequence*10+1;}
static void beta(void){sequence=sequence*10+2;}
static void gamma(void){sequence=sequence*10+3;if(add(&first,beta)) sequence=-99;}

int entry(void) {
    handle c=LoadLibraryW(W("msvcr120"));
    handle u=LoadLibraryW(W("api-ms-win-crt-runtime-l1-1-0"));
    if (!u || !c || u==c) return 1;
    Alloc alloc=(Alloc)GetProcAddress(c,"_malloc_crt");
    Array array=(Array)GetProcAddress(c,"_calloc_crt");
    Release release=(Release)GetProcAddress(c,"free");
    Lock lock=(Lock)GetProcAddress(c,"_lock");
    Lock unlock=(Lock)GetProcAddress(c,"_unlock");
    if (!alloc || !array || !release || !lock || !unlock) return 2;
    lock(8); lock(8);
    u64* a=alloc(256);
    u64* b=array(19,8);
    if (!a || !b || a==b || array(1ull<<63,2)) return 3;
    a[31]=57;
    for (unsigned i=0;i<19;++i) if(b[i])return 4;
    release(a); release(b);
    unlock(8); unlock(8);
    Initialize init=(Initialize)GetProcAddress(u,"_initialize_onexit_table");
    Initialize execute=(Initialize)GetProcAddress(u,"_execute_onexit_table");
    add=(Register)GetProcAddress(u,"_register_onexit_function");
    if (!init || !execute || !add || !init(0) || !execute(0) || !add(0,alpha)) return 5;
    if (init(&first) || init(&second) || add(&first,alpha) || add(&second,beta) || add(&first,gamma)) return 6;
    if (execute(&first) || sequence!=321 || execute(&second) || sequence!=3212) return 7;
    sequence=0;
    if (init(&first) || execute(&first) || sequence) return 8;
    if (init(&first)) return 12;
    for (unsigned i=0;i<137;++i) if(add(&first,count_call))return 13;
    if (execute(&first) || sequence!=137) return 14;
    OnExit broken={(void*)0x1234,(void*)0x123c,(void*)0x1244};
    if (!add(&broken,alpha) || !execute(&broken)) return 15;
    Configure configure=(Configure)GetProcAddress(u,"_configure_narrow_argv");
    Start start=(Start)GetProcAddress(u,"_initialize_narrow_environment");
    Environment environment=(Environment)GetProcAddress(u,"_get_initial_narrow_environment");
    ArgCount count=(ArgCount)GetProcAddress(u,"__p___argc");
    ArgList list=(ArgList)GetProcAddress(u,"__p___argv");
    if(!configure || !start || !environment || !count || !list || configure(1) ||
       start() || !environment() || !environment()[0] || start() || environment()!=environment()) return 9;
    if(*count()!=1 || !*list() || (*list())[1] || !(*list())[0] || configure(9)!=22) return 10;
    const char expected[]="C:\\crt_startup.exe";
    for(unsigned i=0;i<sizeof(expected);++i) if((*list())[0][i]!=expected[i])return 11;
    return PRINT("CRT heap, locks, argv, environment and exit tables OK\n") ? 0 : 16;
}
