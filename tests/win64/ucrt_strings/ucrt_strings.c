#include "api.h"

IMPORT int* _errno(void);
IMPORT int strcpy_s(char*,u64,const char*);
IMPORT int wcscpy_s(u16*,u64,const u16*);
IMPORT int strncpy_s(char*,u64,const char*,u64);
IMPORT int wcsncpy_s(u16*,u64,const u16*,u64);
IMPORT int strcat_s(char*,u64,const char*);
IMPORT int wcscat_s(u16*,u64,const u16*);
IMPORT int strncat_s(char*,u64,const char*,u64);
IMPORT int wcsncat_s(u16*,u64,const u16*,u64);
IMPORT int memcpy_s(void*,u64,const void*,u64);
IMPORT int memmove_s(void*,u64,const void*,u64);
IMPORT int wmemcpy_s(u16*,u64,const u16*,u64);
IMPORT int wmemmove_s(u16*,u64,const u16*,u64);
IMPORT char* strtok_s(char*,const char*,char**);
IMPORT u16* wcstok_s(u16*,const u16*,u16**);
IMPORT int _strset_s(char*,u64,int);
IMPORT int _wcsset_s(u16*,u64,u16);
IMPORT int _strnset_s(char*,u64,int,u64);
IMPORT int _wcsnset_s(u16*,u64,u16,u64);

#define CHECK(expr) do { if (!(expr)) ExitProcess(__LINE__); } while (0)
#define TRUNCATE (~0ull)
static int* error;
static handle output;

static void emit(const void* ptr,u32 size) {
    u32 done;
    if (size) CHECK(WriteFile(output,ptr,size,&done,0) && done==size);
}

// The oracle sees the actual destination bytes and the observed Win64 errno.
// Token pointers are byte offsets, independent of the PE's load address.
static void record(u32 result,u32 next,const void* ptr,u32 size) {
    const u32 header[]={result,*error,next,size};
    emit(header,sizeof(header));
    emit(ptr,size);
}
#define RUN(expr,ptr,size) do { *error=71; record((expr),0,(ptr),(size)); } while (0)
static u32 offset(const void* base,const void* p) {
    CHECK(!p || (u64)p-(u64)base < 0xffffffffull);
    return p ? (u32)((u64)p-(u64)base) : ~0u;
}
#define TOKEN(expr,base,context,size) do { \
    *error=71; \
    const void* token=(expr); \
    record(offset((base),token),offset((base),(context)),(base),(size)); \
} while (0)

static void owners(void) {
    handle modern=LoadLibraryW(W("ucrtbase"));
    handle api=LoadLibraryW(W("api-ms-win-crt-string-l1-1-0.dll"));
    CHECK(modern && api==modern && GetProcAddress(api,"wcsncat_s"));
    CHECK(!GetProcAddress(modern,"Strcpy_s") && !GetProcAddress(modern,"strcpy_s_bad"));
    const u16* names[]={W("msvcrt"),W("msvcr120"),W("vcruntime140"),W("kernel32")};
    for (u32 i=0;i<4;++i) {
        handle other=LoadLibraryW(names[i]);
        // The system msvcrt.dll has carried the narrow and wide *_s string
        // copies since Vista, but never the wmem*_s family.
        CHECK(other && !GetProcAddress(other,"strcpy_s") == (i != 0) && !GetProcAddress(other,"wmemmove_s"));
        CHECK(FreeLibrary(other));
    }
    CHECK(FreeLibrary(api) && FreeLibrary(modern));
}

static void counted(int wide,int append) {
    static const u64 limits[]={0,1,2,3,4,0xffffffffull,TRUNCATE-1,TRUNCATE};
    static const u16 source[]={0x96ea,0xd83d,0xdc31,0};
    const u32 width=wide ? 2 : 1;
    for (u32 cap=1+append;cap<=6;++cap) {
        for (u32 i=0;i<sizeof(limits)/sizeof(limits[0]);++i) {
            // Both widths start at an odd address. Check the bytes on both
            // sides of the actual capacity, including on rejected requests.
            u16 storage[8];
            u8* p=(u8*)storage+1;
            for (u32 j=0;j<sizeof(storage);++j) ((u8*)storage)[j]=0x5a;
            if (append) {
                for (u32 j=0;j<2*width;++j) p[j]=0;
                p[0]='.';
            }
            const u64 n=limits[i];
            *error=71;
            int rc;
            if (wide)
                rc=append ? wcsncat_s((u16*)p,cap,source,n) : wcsncpy_s((u16*)p,cap,source,n);
            else
                rc=append ? strncat_s((char*)p,cap,"h\xefZ",n) : strncpy_s((char*)p,cap,"h\xefZ",n);
            CHECK(p[-1]==0x5a && p[cap*width]==0x5a);
            // On failure the contract only specifies the first element.
            record(rc,0,p,rc && rc!=80 ? width : cap*width);
        }
    }
}

static void strings(void) {
    char a[]=".......";
    u16 w[]={'#','#','#','#','#','#',0};
    RUN(strcpy_s(a,4,"abc"),a,5);
    RUN(strcat_s(a,6,"DE"),a,7);
    RUN(strcat_s(a,6,"!"),a,1);
    RUN(strcpy_s(a,2,"xy"),a,1);
    RUN(strcpy_s(a,1,""),a,1);
    RUN(strcpy_s(0,8,""),0,0);
    a[0]='?';
    RUN(strcpy_s(a,0,"z"),a,1);
    RUN(strcpy_s(a,TRUNCATE,"z"),a,1);
    RUN(strcpy_s(a,8,0),a,1);
    RUN(strncpy_s(0,0,0,0),0,0);
    RUN(strncat_s(0,0,0,0),0,0);
    a[0]='!'; a[1]=0;
    RUN(strncat_s(a,2,0,0),a,2);
    RUN(strncpy_s(a,2,0,0),a,2);
    RUN(strncpy_s(a,2,0,1),a,1);
    RUN(wcscpy_s(w,3,W("A雪")),w,8);
    RUN(wcscat_s(w,4,W("猫")),w,10);
    RUN(wcscat_s(w,4,W("B")),w,2);
    RUN(wcscpy_s(w,2,W("xy")),w,2);
    RUN(wcscpy_s(0,3,W("x")),0,0);
    w[0]='Z';
    RUN(wcsncpy_s(w,0,W("Z"),1),w,2);
    RUN(wcsncpy_s(w,2,0,0),w,2);
    w[0]='x'; w[1]='y';
    RUN(wcscat_s(w,2,W("")),w,2);
    w[0]='x'; w[1]=0;
    RUN(wcsncat_s(w,2,0,1),w,2);
    char set[]="abcde!";
    RUN(_strset_s(set,7,0x1e1),set,7);
    RUN(_strnset_s(set,7,0,3),set,7);
    RUN(_strset_s(0,1,'X'),0,0);
    RUN(_strset_s(set,0,'X'),set,1);
    char short_set[]="ab";
    RUN(_strnset_s(short_set,3,'Z',4),short_set,1);
    u16 fill[]={'A','B','C',0,'!'};
    RUN(_wcsnset_s(fill,4,0x03a9,2),fill,10);
    RUN(_wcsset_s(fill,4,0x732b),fill,10);
    RUN(_wcsnset_s(fill,4,'Q',0),fill,10);
    RUN(_wcsnset_s(fill,4,'z',4),fill,10);
    RUN(_wcsset_s(fill,3,'!'),fill,2);
}

static void memory(void) {
    u8 b[]={0xaa,1,2,3,4,5,6,0xbb};
    RUN(memcpy_s(b+1,3,"\0\xff?",3),b,8);
    RUN(memmove_s(b+1,2,"abc",3),b,8);
    RUN(memmove_s(b+1,6,0,2),b,8);
    RUN(memcpy_s(b+1,3,"abc",TRUNCATE),b,8);
    RUN(wmemcpy_s((u16*)(b+1),3,W("Y雪"),3),b,8);
    RUN(wmemmove_s((u16*)(b+1),3,W("X"),TRUNCATE),b,8);
    RUN(wmemcpy_s((u16*)(b+1),3,0,1),b,8);
    RUN(memcpy_s(0,0,0,0),0,0);
    RUN(memmove_s(0,0,0,0),0,0);
    RUN(wmemcpy_s(0,TRUNCATE,0,0),0,0);
    RUN(wmemmove_s(0,TRUNCATE,0,0),0,0);
    RUN(memmove_s(0,1,"x",1),0,0);
    RUN(memcpy_s(b,0,"x",1),b,1);
    RUN(wmemmove_s((u16*)b,TRUNCATE,W("x"),TRUNCATE),b,1);
    RUN(wmemcpy_s((u16*)b,TRUNCATE,0,1),b,1);
}

static void tokens(u8* base) {
    char a[]=",,ab,,cd|ef", b[]="\xf1X\xf1Y";
    char *left=0,*right=0;
    TOKEN(strtok_s(0,",",&left),a,left,sizeof(a));
    TOKEN(strtok_s(a,",",&left),a,left,sizeof(a));
    TOKEN(strtok_s(b,"\xf1",&right),b,right,sizeof(b));
    TOKEN(strtok_s(0,0,&left),a,left,sizeof(a));
    TOKEN(strtok_s(0,",|",&left),a,left,sizeof(a));
    TOKEN(strtok_s(0,"",&right),b,right,sizeof(b));
    TOKEN(strtok_s(0,"",&left),a,left,sizeof(a));
    TOKEN(strtok_s(0,",",&left),a,left,sizeof(a));
    TOKEN(strtok_s(a,",",0),a,left,sizeof(a));
    // The second UTF-16 unit straddles the 4 KiB boundary.
    u16* w=(u16*)(base+4093);
    u16* next=0;
    RUN(wcscpy_s(w,5,W("雪猫雪Z")),w,10);
    TOKEN(wcstok_s(w,W("雪"),&next),w,next,10);
    TOKEN(wcstok_s(0,W("Z"),&next),w,next,10);
    TOKEN(wcstok_s(0,W(""),&next),w,next,10);
    TOKEN(wcstok_s(w,0,&next),w,next,10);
}

static void pages(u8* base) {
    // The fourth 4 KiB page is reserved and never committed.
    char* end=(char*)base+12288;
    char* p=end-3;
    char a[]=".....";
    p[0]='A'; p[1]='B'; p[2]='C';
    RUN(strncpy_s(a,4,p,3),a,5);
    RUN(strcpy_s(a,3,p),a,1);
    RUN(strncpy_s(a,3,p,TRUNCATE),a,3);
    RUN(strncpy_s(a,4,p,4),0,0);
    // Only the final NUL would be outside the mapping. A failed operation
    // must not expose a partially written string in the preceding page.
    RUN(strcpy_s(p,4,"xyz"),p,3);
    RUN(strcpy_s(p,3,"a|"),p,3);
    char* state=0;
    TOKEN(strtok_s(p,"|",&state),p,state,3);
    TOKEN(strtok_s(0,"|",&state),p,state,3);
    RUN(memmove_s(end,TRUNCATE,end,0),0,0);
    RUN(memcpy_s(p,3,end,4),p,3);
    RUN(memmove_s(p,3,end,4),p,3);
    u16 *q=(u16*)(end-4), w[3];
    q[0]=0x1234; q[1]=0x5678;
    RUN(wcsncpy_s(w,3,q,2),w,6);
    RUN(wcsncat_s(w,3,q,1),w,2);
    RUN(wcscpy_s(q,3,W("ab")),q,4);
    RUN(wcscpy_s(q,2,W("猫")),q,4);
    RUN(wcscat_s(q,2,W("")),q,4);
    RUN(wmemcpy_s(q,2,W("雪"),2),q,4);
    RUN(wmemcpy_s(q,2,(u16*)end,TRUNCATE),q,4);
    RUN(wmemmove_s(q,2,(u16*)end,2),q,4);
    RUN(_strset_s(end-1,1,'X'),end-1,1);
    p[0]='A'; p[1]='B'; p[2]='C';
    RUN(strcat_s(p,3,""),p,1);
    // Exercise both overlap directions and a multi-block destination reset.
    for (u32 i=0;i<8224;++i) base[i]=(u8)(i*29+(i>>8));
    RUN(memmove_s(base+13,8201,base,8201),base,8224);
    RUN(wmemmove_s((u16*)(base+1),4101,(u16*)(base+13),4101),base,8224);
    RUN(wmemcpy_s((u16*)(base+1),4101,0,1),base,8224);
}

static u32 worker(void* parent) {
    int* local=_errno();
    if (!local || local==parent || *local) return 1;
    char dst[]="hi";
    if (strcpy_s(dst,2,"abc")!=34 || *local!=34 || dst[0]) return 2;
    if (strncpy_s(dst,2,"abc",TRUNCATE)!=80 || *local!=34) return 3;
    if (strtok_s(dst,",",0) || *local!=22) return 4;
    return 0;
}

int entry(void) {
    owners();
    output=GetStdHandle((u32)-11);
    error=_errno();
    CHECK(output && error);
    counted(0,0); counted(0,1); counted(1,0); counted(1,1);
    strings();
    memory();
    u8* base=VirtualAlloc(0,16384,MEM_RESERVE,PAGE_READWRITE);
    CHECK(base && VirtualAlloc(base,12288,MEM_COMMIT,PAGE_READWRITE)==base);
    tokens(base);
    pages(base);
    CHECK(VirtualFree(base,0,MEM_RELEASE));
    *error=61;
    handle thread=CreateThread(0,0,worker,error,0,0);
    u32 exit_code;
    CHECK(thread && !WaitForSingleObject(thread,5000));
    CHECK(GetExitCodeThread(thread,&exit_code) && CloseHandle(thread));
    record(exit_code,0,0,0);
    return 0;
}
