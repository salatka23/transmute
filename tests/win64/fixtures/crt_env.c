#include "api.h"

typedef void* (*Standard)(void);
typedef void* (*Index)(u32);
typedef char* (*Get)(const char*);
typedef u16* (*GetW)(const u16*);
typedef int (*Fileno)(void*);
typedef int (*Write)(const char*,void*);
static int same(const char* x,const char* y) {
    if(!x || !y)return 0;
    while (*x && *x==*y) {++x;++y;}
    return *x==*y;
}
int entry(void) {
    handle c=LoadLibraryW(W("msvcrt.dll"));
    handle u=LoadLibraryW(W("ucrtbase"));
    Standard iob=(Standard)GetProcAddress(c,"__iob_func");
    Index stream=(Index)GetProcAddress(u,"__acrt_iob_func");
    Fileno fileno=(Fileno)GetProcAddress(c,"_fileno");
    Write out=(Write)GetProcAddress(c,"fputs");
    Get get=(Get)GetProcAddress(c,"getenv");
    GetW wide=(GetW)GetProcAddress(c,"_wgetenv");
    if (!iob || !stream || !out || !fileno || !get || !wide) return 1;
    if (iob()!=GetProcAddress(c,"_iob") || stream(3)) return 2;
    for(unsigned i=0;i<3;++i) {
        char* f=(char*)iob()+48*i;
        if (*(int*)(f+28)!=(int)i || fileno(f)!=(int)i || fileno(stream(i))!=(int)i)return 3;
    }
    char* path=get("USERPROFILE");
    if (!same(path,"C:\\Users\\Transmute") || get("Absent_Guest_14892") ||
        !same(get("tEmp"),"C:\\Temp") || !same(path,"C:\\Users\\Transmute"))return 4;
    const u16* expected=W("C:\\Windows");
    const u16* actual=wide(W("SystemRoot"));
    if (!actual || wide(W("No_SUCH_VAR_Ω")))return 5;
    for(unsigned i=0;i<11;++i)if(actual[i]!=expected[i])return 6;
    if (out("guest FILE and environment OK\n",stream(1))<0) return 7;
    // Win64 opens redirected streams in text mode. After a flush, changing
    // stdout to binary disables the CR inserted before each line feed.
    typedef int (*Flush)(void*);
    typedef int (*Mode)(int,int);
    Flush flush=(Flush)GetProcAddress(c,"fflush");
    Mode mode=(Mode)GetProcAddress(c,"_setmode");
    if (!flush || !mode || flush(stream(1)) || mode(1,0x8000)!=0x4000) return 8;
    if (out("binary LF\n",stream(1))<0 || flush(stream(1))) return 9;
    if (mode(1,0x4000)!=0x8000) return 10;
    return 0;
}
