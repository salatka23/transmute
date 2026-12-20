// Freestanding PE32+ caller. Link once per guest CRT. Only the UCRT build
// imports the common entry points. No SDK, target headers or startup code.
typedef unsigned short W;
typedef unsigned long long U;
typedef long long I;
typedef void *H;
typedef struct Stream F;
typedef __builtin_va_list Args;
#define API __declspec(dllimport)
API int *_errno(void);
API int sscanf(const char*,const char*,...);
API int sscanf_s(const char*,const char*,...);
API int vsscanf(const char*,const char*,Args);
API int vsscanf_s(const char*,const char*,Args);
API int swscanf(const W*,const W*,...);
API int swscanf_s(const W*,const W*,...);
API int vswscanf(const W*,const W*,Args);
API int vswscanf_s(const W*,const W*,Args);
API int _snscanf(const char*,U,const char*,...);
API int _snwscanf_s(const W*,U,const W*,...);
API int _sscanf_l(const char*,const char*,void*,...);
API int _swscanf_s_l(const W*,const W*,void*,...);
API int fscanf(F*,const char*,...);
API int fscanf_s(F*,const char*,...);
API int vfscanf(F*,const char*,Args);
API int vfscanf_s(F*,const char*,Args);
API int fwscanf(F*,const W*,...);
API int fwscanf_s(F*,const W*,...);
API int vfwscanf(F*,const W*,Args);
API int vfwscanf_s(F*,const W*,Args);
API int scanf(const char*,...);
API int scanf_s(const char*,...);
#ifdef SCAN_UCRT
API int __stdio_common_vsscanf(U,const char*,U,const char*,void*,Args);
API int __stdio_common_vswscanf(U,const W*,U,const W*,void*,Args);
API int __stdio_common_vfscanf(U,F*,const char*,void*,Args);
API int __stdio_common_vfwscanf(U,F*,const W*,void*,Args);
#endif
API F *fopen(const char*,const char*);
API int fclose(F*);
API int setvbuf(F*,char*,int,U);
API int fgetc(F*);
API int ungetc(int,F*);
API int feof(F*);
API int ferror(F*);
API long ftell(F*);
API int _open_osfhandle(I,int);
API int _dup2(int,int);
API int _close(int);
API H VirtualAlloc(H,U,unsigned,unsigned);
API int VirtualFree(H,U,unsigned);
API H GetStdHandle(unsigned);
API int WriteFile(H,const void*,unsigned,unsigned*,H);
API int CreatePipe(H*,H*,H,unsigned);
API int CloseHandle(H);
API H LoadLibraryW(const W*);
API int FreeLibrary(H);
API H GetProcAddress(H,const char*);
API void ExitProcess(unsigned);
#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)

typedef union {
    char bytes[8];
    W words[4];
    int i;
    unsigned u;
    short h;
    signed char hh;
    long l;
    I ll;
    U bits;
    float f;
    double d;
    void *p;
} Value;
typedef struct { int result, error, position, flags; Value slot[8]; } Record;
_Static_assert(sizeof(Args)==8 && sizeof(W)==2 && sizeof(long)==4 && sizeof(Record)==80, "Win64 ABI");
static Record records[128], *row;
static unsigned count;
static int *err;

static void start(void) {
    CHECK(count < sizeof(records)/sizeof(*records));
    row=&records[count++];
    row->position=-1;
    volatile Value *v=row->slot;
    for (unsigned i=0;i<8;i++) v[i].bits=0xa5a5a5a5a5a5a5a5ULL;
    *err=63;
}

#define V(i) row->slot[i]
#define N(i) V(i).bytes
#define WIDE(i) V(i).words
#define CASE(call) do { start(); row->result=(call); row->error=*err; } while (0)
#define DISK(call) do { CASE(call); row->position=ftell(f); row->flags=!!feof(f)+2*!!ferror(f); } while (0)

// Force a real Win64 va_list across the caller's register/stack boundary.
#define INDIRECT(name,source,unit,normal,secure) \
    static int name(int checked,source in,const unit *fmt,...) { \
        Args args; \
        __builtin_va_start(args,fmt); \
        int n=checked ? secure(in,fmt,args) : normal(in,fmt,args); \
        __builtin_va_end(args); \
        return n; \
    }
INDIRECT(narrow,const char*,char,vsscanf,vsscanf_s)
INDIRECT(wide,const W*,W,vswscanf,vswscanf_s)
INDIRECT(file,F*,char,vfscanf,vfscanf_s)
INDIRECT(wfile,F*,W,vfwscanf,vfwscanf_s)

static void numbers(void) {
    CASE(sscanf(" \t-128 +32767 -2147483648 -9223372036854775808 18446744073709551615",
                "%hhd %hd %ld %lld %I64u%n",&V(0).hh,&V(1).h,&V(2).l,&V(3).ll,&V(4).bits,&V(5).i));
    CASE(narrow(0,"-0Xf 077 +31 17 010 ff -1 0XABCD","%i%i%i%o%u%X%u%p",
                &V(0).i,&V(1).i,&V(2).i,&V(3).u,&V(4).u,&V(5).u,&V(6).u,&V(7).p));
    CASE(sscanf("00000001FFFFFFFFx 4294967295 -77 88 -99 65535",
                "%p%c%I32u%td%zu%jd%Iu",&V(0).p,N(1),&V(2).u,&V(3).ll,&V(4).bits,&V(5).ll,&V(6).bits));
    CASE(sscanf("v=-1234/078#%","v=%3d%hhn%2u/%i%hn%c#%%%I64n",
                &V(0).i,&V(1).hh,&V(2).u,&V(3).i,&V(4).h,N(5),&V(6).ll));
    CASE(sscanf("1.25 -2.5e+02 .5 0x1.8p+2 -0.0!","%f%lE%G%La%lg%n%c",
                &V(0).f,&V(1).d,&V(2).f,&V(3).d,&V(4).d,&V(5).i,N(6)));
    CASE(sscanf("1.00000005960464477539062500001 INF -infinity","%f %lf %F",&V(0).f,&V(1).d,&V(2).f));
    CASE(sscanf("+1.25e-2x","%5lf%3c%n",&V(0).d,N(1),&V(2).i));
    CASE(sscanf("9 zz","%d%x",&V(0).i,&V(1).u));
    CASE(sscanf("9","%d%d",&V(0).i,&V(1).i));
    CASE(sscanf("oops","%d",&V(0).i));
    CASE(sscanf("", "%d",&V(0).i));
    CASE(sscanf(" \t\r\n\v\f", "%d",&V(0).i));
    CASE(sscanf("", "%n",&V(0).i));
    CASE(sscanf("7", "%*d%n",&V(0).i));
    CASE(sscanf("6x", "%*u!%d",&V(0).i));
    CASE(_sscanf_l("-23@", "%d%c",0,&V(0).i,N(1)));
}

static void strings(void) {
    CASE(sscanf(" \tq xyz12,hi-there","%2c%*c %3s%2[0-9],%2[^-]-%s%n",
                N(0),N(1),N(2),N(3),N(4),&V(5).i));
    CASE(sscanf("]--ABc3/ hi!", "%[]-]%[A-Zz-a]%*1d/%[^!]%c",N(0),N(1),N(2),N(3)));
    CASE(sscanf("abcX", "%[0-9]",N(0)));
    CASE(sscanf("a", "%2c",N(0)));
    CASE(sscanf("9 a", "%d %2c",&V(0).i,N(1)));
    CASE(sscanf_s("skip=ABCde_89","%*[^=]=%3[A-Z]%2c_%d%n",N(0),4u,N(1),2u,&V(2).i,&V(3).i));
    CASE(narrow(1,"a bc d 89","%c%s %1[a-z]%d",N(0),1u,N(1),3u,N(2),2u,&V(3).i));
    CASE(sscanf_s("abc", "%s",N(0),3u));
    CASE(sscanf_s("1 ABC", "%d %3c",&V(0).i,N(1),2u));
    CASE(sscanf_s("1234", "%[0-9]",N(0),4u));
    CASE(sscanf_s("x", "%c",N(0),0u));
    CASE(sscanf("猫 ç é?", "%ls %C %lc%c%n",WIDE(0),WIDE(1),WIDE(2),N(3),&V(4).i));
    CASE(swscanf(L"雪Ω=0x2a! hi",L"%2[Ω雪]=%i%C%S%n",WIDE(0),&V(1).i,N(2),N(3),&V(4).i));
    CASE(swscanf_s(L"🌍 42 β!",L"%s%u %lc%hc%n",WIDE(0),3u,&V(1).u,WIDE(2),1u,N(3),1u,&V(4).i));
    CASE(wide(0,L"猫 abc:99",L"%hs %3s:%hd",N(0),WIDE(1),&V(2).h));
    CASE(wide(1,L"星+ é",L"%c%C %hS",WIDE(0),1u,N(1),1u,N(2),3u));
    CASE(swscanf_s(L"猫犬",L"%s",WIDE(0),2u));
    CASE(_swscanf_s_l(L"abc",L"%2s%c",0,WIDE(0),3u,WIDE(1),1u));
    CASE(sscanf("\xff", "%ls",WIDE(0)));
}

static void boundaries(void) {
    // Limit both counted reads and ordinary conversions at an inaccessible
    // page. A failed store must leave the entire destination unchanged.
    char *page=VirtualAlloc(0,8192,0x2000,4);
    CHECK(page && VirtualAlloc(page,4096,0x1000,4)==page);
    char *edge=page+4096;
    edge[-3]='1'; edge[-2]='2'; edge[-1]='3';
    CASE(_snscanf(edge-3,3,"%d%n",&V(0).i,&V(1).i));
    CASE(sscanf(edge-3,"%3d",&V(0).i));
    CASE(sscanf(edge-3,"%d",&V(0).i));
    CASE(sscanf("888","%d",edge-3));
    CASE(sscanf("abcd","%3s",edge-3));
    CASE(sscanf("7 -9","%d%d",&V(0).i,edge));
    CASE(vsscanf("3","%i",(Args)(edge-3)));
    CASE(vsscanf("4","%d",(Args)~0ULL));
    CASE(sscanf("7",edge,&V(0).i));
    CASE(sscanf(edge,"%c",N(0)));
    CHECK(edge[-3]=='1' && edge[-2]=='2' && edge[-1]=='3');
#ifdef SCAN_UCRT
    U args[]={(U)&records[count].slot[0],(U)&records[count].slot[1]};
    CASE(__stdio_common_vsscanf(0,edge-3,3,"%i%n",0,(Args)args));
#endif
    W *w=(W*)(edge-4);
    w[0]='9'; w[1]='6';
    CASE(_snwscanf_s(w,2,L"%2c%n",WIDE(0),2u,&V(1).i));
    CASE(swscanf(L"ab",L"%2s",w));
    CHECK(w[0]=='9' && w[1]=='6' && VirtualFree(page,0,0x8000));
    CASE(_snscanf("123",0,"%d",&V(0).i));
    CASE(sscanf(0,"%d",&V(0).i));
    CASE(sscanf("7",0,&V(0).i));
    CASE(sscanf("7","%d",(int*)0));
    CASE(sscanf("x","%"));
    CASE(sscanf("x","%[a-z",N(0)));
    CASE(sscanf("x","%9999999999999999c",N(0)));
    CASE(_sscanf_l("1","%d",(void*)1,&V(0).i));
}

static void streams(void) {
    F *f=fopen("narrow.txt","rt");
    CHECK(f && !setvbuf(f,0,0,2));
    DISK(fscanf(f,"%i,%x%%%n",&V(0).i,&V(1).u,&V(2).i));
    DISK(fscanf(f,"%d",&V(0).i));
    DISK(fgetc(f));
    DISK(ungetc('#',f));
    DISK(fscanf_s(f,"%c %3[a-z]-%2u%n",N(0),1u,N(1),4u,&V(2).u,&V(3).i));
    DISK(file(1,f,"%lf%n",&V(0).d,&V(1).i));
    DISK(fgetc(f));
    DISK(file(0,f,"%2c%n",N(0),&V(1).i));
    DISK(fscanf(f,"%c%n%c%n",N(0),&V(1).i,N(2),&V(3).i));
    DISK(fscanf(f,"%s",N(0)));
    CHECK(!fclose(f));
    CASE(fscanf(f,"%c",N(0)));
    CASE(fscanf(0,"%d",&V(0).i));

    f=fopen("utf8.txt","rt");
    CHECK(f && !setvbuf(f,0,0,2));
    DISK(fwscanf(f,L"%s %u%n",WIDE(0),&V(1).u,&V(2).i));
    DISK(wfile(0,f,L" %c;%d%n",WIDE(0),&V(1).i,&V(2).i));
    DISK(fgetc(f));
    CHECK(!fclose(f));

    f=fopen("wide.bin","rb");
    CHECK(f && !setvbuf(f,0,0,4));
    DISK(fwscanf_s(f,L"%2[α-ω],%i%n",WIDE(0),3u,&V(1).i,&V(2).i));
    DISK(wfile(1,f,L"=%%%c%c%n",WIDE(0),1u,WIDE(1),1u,&V(2).i));
    DISK(fwscanf(f,L"%d",&V(0).i));
    CHECK(!fclose(f));

    // Redirect only the guest CRT's stdin, using a local nonseekable pipe.
    H in,out;
    unsigned written=0;
    static const char payload[]=" -21,abc\r\n42!";
    CHECK(CreatePipe(&in,&out,0,0) && WriteFile(out,payload,sizeof(payload)-1,&written,0));
    CHECK(written==sizeof(payload)-1 && CloseHandle(out));
    int fd=_open_osfhandle((I)in,0x4000);
    CHECK(fd>=3 && !_dup2(fd,0) && !_close(fd));
    CASE(scanf("%d%n",&V(0).i,&V(1).i));
    CASE(scanf_s(",%[a-z] %i%c%n",N(0),4u,&V(1).i,N(2),1u,&V(3).i));
    CASE(scanf("%c",N(0)));
    CHECK(!_close(0));
}

#ifdef SCAN_UCRT
static int common(U options,const char *src,U limit,const char *fmt,...) {
    Args args;
    __builtin_va_start(args,fmt);
    int n=__stdio_common_vsscanf(options,src,limit,fmt,0,args);
    __builtin_va_end(args);
    return n;
}
static int wcommon(U options,const W *src,U limit,const W *fmt,...) {
    Args args;
    __builtin_va_start(args,fmt);
    int n=__stdio_common_vswscanf(options,src,limit,fmt,0,args);
    __builtin_va_end(args);
    return n;
}
static int stream_common(F *f,int wide,const void *fmt,...) {
    Args args;
    __builtin_va_start(args,fmt);
    int n=wide ? __stdio_common_vfwscanf(3,f,fmt,0,args) : __stdio_common_vfscanf(1,f,fmt,0,args);
    __builtin_va_end(args);
    return n;
}
static void ucrt(void) {
    CASE(common(0,"42:1234",5,"%u:%u%n",&V(0).u,&V(1).u,&V(2).i));
    CASE(common(1,"7 Word!",~0ULL,"%d %4s%c%n",&V(0).i,N(1),5u,N(2),1u,&V(3).i));
    CASE(common(1,"abcde",~0ULL,"%s",N(0),3u));
    CASE(common(0,"1\0x",3,"%i%c",&V(0).i,N(1)));
    CASE(wcommon(0,L"π 🐱",~0ULL,L"%s %ls%n",N(0),WIDE(1),&V(2).i));
    CASE(wcommon(3,L"雪 xyz",4,L"%s %S%n",WIDE(0),2u,N(1),3u,&V(2).i));
    CASE(common(0x8000000000000000ULL,"1",1,"%d",&V(0).i));
    CASE(__stdio_common_vsscanf(0,"1",1,"%d",(H)1,0));
    CASE(__stdio_common_vsscanf(0,"x",1,"%*c",0,0));
    CASE(__stdio_common_vfwscanf(0,0,L"%c",0,0));
    F *f=fopen("narrow.txt","rt");
    CHECK(f);
    DISK(stream_common(f,0,"%i,%x%%%c %3[a-z]%n",&V(0).i,&V(1).u,N(2),1u,N(3),4u,&V(4).i));
    DISK(fgetc(f));
    CHECK(!fclose(f));
    f=fopen("wide.bin","rb");
    CHECK(f);
    DISK(stream_common(f,1,L"%2s,%i%n",WIDE(0),3u,&V(1).i,&V(2).i));
    DISK(fgetc(f));
    CHECK(!fclose(f));
}
#endif

int entry(void) {
    H api=LoadLibraryW(L"api-ms-win-crt-stdio-l1-1-0.dll");
    H old=LoadLibraryW(L"msvcrt.dll");
    H kernel=LoadLibraryW(L"kernel32.dll");
    CHECK(api && old && kernel && GetProcAddress(api,"__stdio_common_vsscanf"));
    CHECK(!GetProcAddress(old,"__stdio_common_vfscanf") && !GetProcAddress(kernel,"sscanf"));
    CHECK(!GetProcAddress(api,"__stdio_common_vsscanf_extra"));
    CHECK(FreeLibrary(kernel) && FreeLibrary(old) && FreeLibrary(api));
    err=_errno();
    CHECK(err);
    numbers();
    strings();
    boundaries();
    streams();
#ifdef SCAN_UCRT
    ucrt();
#endif
    unsigned n;
    CHECK(WriteFile(GetStdHandle((unsigned)-11),records,count*sizeof(*records),&n,0));
    CHECK(n==count*sizeof(*records));
    return 0;
}
