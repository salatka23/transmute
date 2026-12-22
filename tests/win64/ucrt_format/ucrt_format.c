// Freestanding PE32+ caller, with no CRT startup or SDK headers. The guest
// writes raw int results, errno and guarded destination bytes to WriteFile.
// All output strings and truncation decisions are checked in verify.py.
#include "api.h"

typedef __builtin_va_list Args;
int _fltused;
_Static_assert(sizeof(Args) == 8 && sizeof(long) == 4 && sizeof(u16) == 2, "Win64 ABI");

IMPORT int __stdio_common_vsprintf(u64,char*,u64,const char*,void*,Args);
IMPORT int __stdio_common_vsprintf_s(u64,char*,u64,const char*,void*,Args);
IMPORT int __stdio_common_vsnprintf_s(u64,char*,u64,u64,const char*,void*,Args);
IMPORT int __stdio_common_vsprintf_p(u64,char*,u64,const char*,void*,Args);
IMPORT int __stdio_common_vswprintf(u64,u16*,u64,const u16*,void*,Args);
IMPORT int __stdio_common_vswprintf_s(u64,u16*,u64,const u16*,void*,Args);
IMPORT int __stdio_common_vsnwprintf_s(u64,u16*,u64,u64,const u16*,void*,Args);
IMPORT int __stdio_common_vswprintf_p(u64,u16*,u64,const u16*,void*,Args);
IMPORT int __stdio_common_vfprintf(u64,handle,const char*,void*,Args);
IMPORT int __stdio_common_vfprintf_s(u64,handle,const char*,void*,Args);
IMPORT int __stdio_common_vfprintf_p(u64,handle,const char*,void*,Args);
IMPORT int __stdio_common_vfwprintf(u64,handle,const u16*,void*,Args);
IMPORT int __stdio_common_vfwprintf_s(u64,handle,const u16*,void*,Args);
IMPORT int __stdio_common_vfwprintf_p(u64,handle,const u16*,void*,Args);
IMPORT handle __acrt_iob_func(unsigned);
IMPORT int *_errno(void);
IMPORT handle fopen(const char*,const char*);
IMPORT int fclose(handle);
IMPORT int ferror(handle);
IMPORT void clearerr(handle);
IMPORT int fflush(handle);
IMPORT int setvbuf(handle,char*,int,u64);
IMPORT long ftell(handle);

#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
#define SEND(p,n) CHECK(print_text((const char*)(p),(n)))
#define TRUNCATE (~0ULL)
enum { Normal, Secure, Limit, Positional, NoBuffer = 4, ExplicitLocale = 8 };
enum { Legacy = 1, Standard = 2, WindowsWide = 4, Exponent3 = 16, Nearest = 32 };
typedef struct { u32 api; u64 flags, size, maximum; } Request;

static int *err;
static struct {
    int result, error;
    union { char bytes[194]; u16 words[194]; } text;
} packet;
_Static_assert(__builtin_offsetof(__typeof__(packet),text) == 8, "wire header");

static void reset(void) {
    volatile u8 *p = (volatile u8*)&packet.text;
    for (u32 i=0; i<sizeof(packet.text); ++i) p[i] = 0xa5;
    *err = 63;
}

static void report(int result,u32 bytes) {
    packet.result = result;
    packet.error = *err;
    CHECK(bytes <= sizeof(packet.text));
    SEND(&packet,8+bytes);
}

// Two named arguments leave R8 and R9 for the first two variadic slots.
// The call to the UCRT then passes the va_list itself on the guest stack.
static NOINLINE void narrow(const Request *r,const char *fmt,...) {
    char *dst = (r->api & NoBuffer) ? 0 : packet.text.bytes+1;
    void *loc = (r->api & ExplicitLocale) ? (void*)1 : 0;
    Args a;
    __builtin_va_start(a,fmt);
    reset();
    int n;
    switch (r->api & 3) {
    case Secure:     n = __stdio_common_vsprintf_s(r->flags,dst,r->size,fmt,loc,a); break;
    case Limit:      n = __stdio_common_vsnprintf_s(r->flags,dst,r->size,r->maximum,fmt,loc,a); break;
    case Positional: n = __stdio_common_vsprintf_p(r->flags,dst,r->size,fmt,loc,a); break;
    default:         n = __stdio_common_vsprintf(r->flags,dst,r->size,fmt,loc,a); break;
    }
    __builtin_va_end(a);
    report(n,(r->size > 192 ? 192 : (u32)r->size)+2);
}

static NOINLINE void wide(const Request *r,const u16 *fmt,...) {
    u16 *dst = (r->api & NoBuffer) ? 0 : packet.text.words+1;
    Args a;
    __builtin_va_start(a,fmt);
    reset();
    int n;
    switch (r->api & 3) {
    case Secure:     n = __stdio_common_vswprintf_s(r->flags,dst,r->size,fmt,0,a); break;
    case Limit:      n = __stdio_common_vsnwprintf_s(r->flags,dst,r->size,r->maximum,fmt,0,a); break;
    case Positional: n = __stdio_common_vswprintf_p(r->flags,dst,r->size,fmt,0,a); break;
    default:         n = __stdio_common_vswprintf(r->flags,dst,r->size,fmt,0,a); break;
    }
    __builtin_va_end(a);
    report(n,2*((u32)r->size+2));
}

#define A(api,flags,size,max,...) narrow(&(Request){api,flags,size,max},__VA_ARGS__)
#define U(api,flags,size,max,...) wide(&(Request){api,flags,size,max},__VA_ARGS__)

static double floating(u64 bits) {
    union { u64 bits; double number; } value = {bits};
    return value.number;
}

static void conversions(void) {
    A(Normal,Standard,48,0,"fmt %#08x:%+06d:%-5.3s:%.*s %%",0x27,-12,"grape",3,"cherry");
    A(Normal,0,TRUNCATE,0,"%hhd/%hd/%ld/%I32u/%I64d/%llu/%jd/%zu/%td/%Iu",
      255,65533,(-2147483647L-1),~0u,(-9223372036854775807LL-1),~0ULL,-19LL,4294967297ULL,-5LL,17ULL);
    A(Normal,0,80,0,"%p/%p/%#x/%#o/%#.0o/%.0d/%#08X",(void*)0x1234abcdul,(void*)0,42,8,0,0,0xab);
    A(Normal,0,64,0,"%ls:%S:%lc:%C:%hs:%.3ls:%.*ls:%s:%c!",W("🌍"),W("π"),0x03a9,0x732b,
      "xy",W("ππ"),4,W("🌍!"),(const char*)0,0);
    A(Normal,0,64,0,"%*.*f/%.*s/%*d/%*.*f",-8,2,7.25,-3,"all",4,-9,7,-1,1.5);
    for (u32 mode=0; mode<=Nearest; mode+=Nearest) {
        A(Normal,mode,64,0,"%.0f|%+.0f|%.2f|%#.0f|%.1e|%.2g|%.1g|%.2g",
          2.5,-2.5,0.125,8.5,1.25,1.25,25.0,125.0);
    }
    A(Normal,Nearest|Exponent3,64,0,"%+.3e/%#.3G/%12.2E/%.2e",1.25,125000.0,0.0125,1e100);
    A(Normal,Nearest,80,0,"%a/%A/%.0a/%#.0A/%+012.2a",1.5,1.0,1.25,1.125,1.25);
    A(Normal,Nearest,64,0,"%.2f/%+f/%E/%g/%A/%f",-0.0,floating(0x7ff0000000000000ULL),
      floating(0xfff0000000000000ULL),floating(0x7ff8000000000034ULL),
      floating(0x7ff0000000000017ULL),floating(0xfff8000000000000ULL));
    A(Normal,0,64,0,"%.54f",0.1);
    U(Normal,WindowsWide,48,0,W("%s/%S/%c/%C/%ls/%hs/%%/%.3S/%wc"),
      W("猫🌍"),"é",0x03c0,'A',W("W"),"s","x🌍y",0x03a9);
    U(Normal,Standard|Nearest,48,0,W("%s/%S/%c/%C/%ls/%hs/%lc/%hc/%+.2f"),
      "narrow",W("猫"),'u',0x03a9,W("π"),"h",0x03c0,'c',2.625);
    U(Normal,WindowsWide|Standard,8,0,W("a%cb%S"),0,"é");
}

static void buffers(void) {
    for (u32 policy=0; policy<=Standard; ++policy) {
        for (u32 cap=0; cap<=8; ++cap) A(Normal,policy,cap,0,"%s","abcdef");
        A(NoBuffer,policy,0,0,"π:%*.*f:%u",-7,2,1.25,11);
    }
    A(NoBuffer,Standard,3,0,"x");
    A(Secure,0,4,0,"abc");
    A(Secure,0,4,0,"abcd");
    A(Secure,0,0,0,"x");
    A(Secure|NoBuffer,0,0,0,"x");
    A(Limit,0,8,3,"%s","abcdef");
    A(Limit,0,8,3,"%s","abc");
    A(Limit,0,4,7,"%s","abcdef");
    A(Limit,0,4,TRUNCATE,"%s","abcdef");
    A(Limit,0,1,TRUNCATE,"%d",5);
    A(Limit,0,8,0,"abc");
    A(Limit|NoBuffer,0,0,0,"abc");
    U(Normal,Legacy|WindowsWide,3,0,W("%s"),W("a🌍"));
    U(Normal,Standard|WindowsWide,4,0,W("%s"),W("a🌍b"));
    U(NoBuffer,WindowsWide,0,0,W("%s%S"),W("a🌍"),"é");
    U(Secure,WindowsWide,4,0,W("%s"),W("a🌍"));
    U(Secure,WindowsWide,3,0,W("%s"),W("a🌍"));
    U(Limit,WindowsWide,4,TRUNCATE,W("%s"),W("abcde"));
    U(Limit,WindowsWide,8,2,W("%s"),W("猫π!"));
    U(Limit,WindowsWide,2,2,W("%s"),W("xy"));
    A(Positional,Nearest,48,0,"%3$*1$.*2$f|%4$S|%1$06d|%3$.1f",7,2,0.75,W("Ω"));
    A(Positional|NoBuffer,0,0,0,"%2$s %1$d %2$s",21,"abc");
    A(Positional,0,24,0,"%s %d","plain",17);
    U(Positional,WindowsWide,32,0,W("%2$s %1$#08x %2$s"),42,W("世界"));
    U(Positional|NoBuffer,WindowsWide,0,0,W("%2$S/%1$s"),W("π"),"abc");
}

static void failures(void) {
    int sentinel = 0x7531;
    A(Secure,0,8,0,"bad%n",&sentinel);
    CHECK(sentinel == 0x7531);
    A(Secure,0,8,0,"%");
    A(Secure,0,8,0,(const char*)0);
    A(Positional,0,8,0,"%1$d %d",1,2);
    A(Positional,0,8,0,"%2$f",1,1.5);
    U(Positional,0,8,0,W("%1$d %1$f"),1);
    A(Normal,Legacy|Standard,8,0,"%d",1);
    A(Normal,8,8,0,"old");
    A(Normal,1ULL<<48,8,0,"bad");
    A(ExplicitLocale,0,8,0,"good");
    A(Normal,0,8,0,"%*d",(-2147483647-1),1);
    A(Normal,0,8,0,"%ls",W("\xd800"));
    U(Normal,0,8,0,W("%hs"),"\xc0\xbf");

    char *page = VirtualAlloc(0,4096,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(page);
    char *edge = page+4093;
    edge[0]='x'; edge[1]='y'; edge[2]='z';
    A(Normal,Standard,4,0,"%.3s",edge);
    reset();
    report(__stdio_common_vsprintf(Standard,edge,4,"abc",0,0),0);
    SEND(edge,3);
    reset();
    report(__stdio_common_vsprintf(0,packet.text.bytes+1,8,"%I64d",0,(Args)(edge-1)),10);
    reset();
    report(__stdio_common_vsprintf(0,packet.text.bytes+1,8,"%d",0,(Args)~0ULL),10);
    CHECK(VirtualFree(page,0,MEM_RELEASE));
}

static NOINLINE void out(handle f,u32 api,const char *fmt,...) {
    Args a;
    __builtin_va_start(a,fmt);
    *err = 63;
    int n = api == Secure ? __stdio_common_vfprintf_s(Nearest,f,fmt,0,a) :
            api == Positional ? __stdio_common_vfprintf_p(Nearest,f,fmt,0,a) :
            __stdio_common_vfprintf(Nearest,f,fmt,0,a);
    __builtin_va_end(a);
    report(n,0);
}

static NOINLINE void wout(handle f,u32 api,const u16 *fmt,...) {
    Args a;
    __builtin_va_start(a,fmt);
    *err = 63;
    int n = api == Secure ? __stdio_common_vfwprintf_s(WindowsWide,f,fmt,0,a) :
            api == Positional ? __stdio_common_vfwprintf_p(WindowsWide,f,fmt,0,a) :
            __stdio_common_vfwprintf(WindowsWide,f,fmt,0,a);
    __builtin_va_end(a);
    report(n,0);
}

static void streams(void) {
    static char staging[64];
    handle f = fopen("C:\\narrow.bin","wb");
    CHECK(f && !setvbuf(f,staging,0,sizeof(staging)));
    out(f,Normal,"line %d %c\n",7,0);
    CHECK(staging[0] == 'l' && staging[7] == 0 && staging[8] == '\n' && ftell(f) == 9);
    out(f,Secure,"%#06x:%.2f:%S\n",42,1.125,W("π"));
    CHECK(!fflush(f));
    out(f,Positional,"%2$s<%1$04d>",-3,"end");
    CHECK(!ferror(f) && !fclose(f));
    out(f,Normal,"closed");
    f = fopen("C:\\narrow.bin","rb");
    CHECK(f);
    out(f,Normal,"read-only");
    CHECK(ferror(f));
    clearerr(f);
    CHECK(!ferror(f) && !fclose(f));
    out(0,Normal,"null");
    f = fopen("C:\\wide.bin","wb");
    CHECK(f);
    wout(f,Normal,W("猫%cs%S\n"),0,"🌍");
    wout(f,Secure,W("%+05d/%s"),7,W("π"));
    wout(f,Positional,W("%2$s:%1$X"),0xab,W("終"));
    CHECK(!fclose(f));
    f = fopen("C:\\wide.txt","wt");
    CHECK(f);
    wout(f,Normal,W("%s:%S\n"),W("猫🌍"),"test");
    out(f,Normal,"N:%u\n",9);
    int target = 41;
    out(f,Secure,"unwritten%n",&target);
    CHECK(target == 41 && !fclose(f));
    handle standard = __acrt_iob_func(1);
    CHECK(standard);
    out(standard,Normal,"stdout %I64u %.1f\n",4294967297ULL,1.25);
    wout(standard,Positional,W("%2$S:%1$s\n"),W("π"),"wide");
}

static void modules(void) {
    handle api = LoadLibraryW(W("api-ms-win-crt-stdio-l1-1-0.dll"));
    handle old = LoadLibraryW(W("msvcrt.dll"));
    handle v12 = LoadLibraryW(W("msvcr120.dll"));
    CHECK(api && old && v12);
    static const char *const names[] = {
        "__stdio_common_vsprintf","__stdio_common_vsprintf_s","__stdio_common_vsnprintf_s",
        "__stdio_common_vswprintf_p","__stdio_common_vfprintf","__stdio_common_vfwprintf_p"
    };
    for (u32 i=0; i<sizeof(names)/sizeof(*names); ++i) {
        CHECK(GetProcAddress(api,names[i]));
        CHECK(!GetProcAddress(old,names[i]) && GetLastError() == 127);
        CHECK(!GetProcAddress(v12,names[i]) && GetLastError() == 127);
    }
    CHECK(!GetProcAddress(api,"__stdio_common_vsprintf_extra") && GetLastError() == 127);
    CHECK(FreeLibrary(v12) && FreeLibrary(old) && FreeLibrary(api));
}

int entry(void) {
    err = _errno();
    CHECK(err);
    modules();
    conversions();
    buffers();
    failures();
    streams();
    return 0;
}
