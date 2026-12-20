#include "api.h"

IMPORT void* VirtualAlloc(void*,u64,u32,u32);
IMPORT int VirtualFree(void*,u64,u32);
typedef int (*Compare)(const void*,const void*,u64);
typedef void* (*Find)(const void*,int,u64);
typedef void* (*Search)(const void*,int);
typedef void* (*Substring)(const void*,const void*);
typedef void* (*CopyN)(void*,const void*,u64);
typedef u64 (*Length)(const void*,u64);
typedef char* (*Duplicate)(const char*);
typedef void (*Release)(void*);
int entry(void) {
    handle c=LoadLibraryW(W("msvcr120.dll"));
    handle v=LoadLibraryW(W("VCRUNTIME140.dll"));
    Compare compare=(Compare)GetProcAddress(c,"strncmp"), wide=(Compare)GetProcAddress(c,"wcsncmp");
    Compare nocase=(Compare)GetProcAddress(c,"_strnicmp");
    Find mem=(Find)GetProcAddress(v,"memchr");
    Search left=(Search)GetProcAddress(c,"strchr"), right=(Search)GetProcAddress(c,"strrchr");
    Search wright=(Search)GetProcAddress(c,"wcsrchr");
    Substring within=(Substring)GetProcAddress(v,"strstr");
    CopyN copy=(CopyN)GetProcAddress(c,"strncpy");
    Length len=(Length)GetProcAddress(c,"wcsnlen");
    Duplicate duplicate=(Duplicate)GetProcAddress(c,"_strdup");
    Release release=(Release)GetProcAddress(c,"free");
    if (!compare || !wide || !nocase || !mem || !left || !right || !wright || !within ||
        !copy || !len || !duplicate || !release) return 1;
    // The following 4 KiB page is reserved and never committed.
    char* base=VirtualAlloc(0,8192,0x2000,4);
    if (!base || VirtualAlloc(base,4096,0x1000,4)!=base) return 2;
    char* p=base+4092;
    p[0]='A';p[1]='B';p[2]='C';p[3]=(char)0xf1;
    if (compare(p,"ABC\xf1!",4) || compare(p,"ABC\x7f",4)<=0 || compare(0,0,0) ||
        nocase(p,"abc\xf1!",4) || nocase(p,"AbD!",3)>=0) return 3;
    if (mem(p,0xf1,4)!=p+3 || mem(p,'X',4) || mem(p+4,'X',0)) return 4;
    if (left(p,'B')!=p+1 || compare(p,"Q",1024)>=0) return 5;
    const char* text="test case";
    const u16* w=W("白赤白");
    if (right(text,'t')!=text+3 || right(text,0)!=text+9 || wright(w,0x767d)!=w+2 ||
        within(text,"st c")!=text+2 || within(text,"")!=text || within(text,"absent")) return 6;
    u16* q=(u16*)p;
    q[0]=0x767d;q[1]=0x8d64;
    if (wide(q,w,2) || len(q,2)!=2 || len(q+2,0)) return 7;
    char dst[5]={'X','X','X','X','X'};
    if (copy(dst,"a",4)!=dst || dst[0]!='a' || dst[1] || dst[2] || dst[3] || dst[4]!='X') return 8;
    char* d=duplicate(text);
    if (!d || d==text || compare(d,text,10)) return 9;
    release(d);
    if (!VirtualFree(base,0,0x8000)) return 10;
    return PRINT("bounded CRT strings at 4 KiB page ends OK\n") ? 0 : 11;
}
