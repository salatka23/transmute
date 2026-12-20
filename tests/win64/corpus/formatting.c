// Win64 varargs are ABI slots. This PE uses real direct and va_list calls.
typedef unsigned long long U;
typedef unsigned short W;
typedef __builtin_va_list Args;
int _fltused;
#define API __declspec(dllimport)
API int *_errno(void);
API int puts(const char*);
API int sprintf(char*,const char*,...);
API int snprintf(char*,U,const char*,...);
API int _snprintf(char*,U,const char*,...);
API int vsnprintf(char*,U,const char*,Args);
API int _vsnprintf(char*,U,const char*,Args);
API int _scprintf(const char*,...);
API int _vscprintf(const char*,Args);
API int _sprintf_p(char*,U,const char*,...);
API int _vsprintf_p(char*,U,const char*,Args);
API int _snwprintf(W*,U,const W*,...);
API int _vsnwprintf(W*,U,const W*,Args);
API int sprintf_s(char*,U,const char*,...);
API int _snprintf_s(char*,U,U,const char*,...);
API void *VirtualAlloc(void*,U,unsigned,unsigned);
API int VirtualFree(void*,U,unsigned);
#define REQUIRE(x) do { if (!(x)) return __LINE__; } while (0)
#define ERR (*_errno())

static char b[192];
static W w[64];
static int same(const char *s) {
    for (U i=0; ; ++i) {
        if (b[i] != s[i]) return 0;
        if (!s[i]) return 1;
    }
}
static int indirect(unsigned kind,U size,const char *format,...) {
    Args args;
    __builtin_va_start(args,format);
    int n = kind==0 ? _vsnprintf(b,size,format,args) :
            kind==1 ? vsnprintf(b,size,format,args) :
            kind==2 ? _vscprintf(format,args) : _vsprintf_p(b,size,format,args);
    __builtin_va_end(args);
    return n;
}
static int wide(const W *format,...) {
    Args args;
    __builtin_va_start(args,format);
    int n=_vsnwprintf(w,64,format,args);
    __builtin_va_end(args);
    return n;
}
int main(void) {
    b[4]='#';
    REQUIRE(indirect(0,4,"%s","abcdef")==-1 && b[0]=='a' && b[3]=='d' && b[4]=='#');
    REQUIRE(_snprintf(b,4,"%s","1234")==4 && b[3]=='4' && b[4]=='#');
    REQUIRE(indirect(1,4,"%s","abcdef")==6 && same("abc") && b[4]=='#');
    REQUIRE(snprintf(b,1,"x%d",5)==2 && !b[0]);
    REQUIRE(snprintf(0,0,"%*.*f",-8,2,7.25)==8 && _snprintf(0,0,"%04X",31)==4);
    REQUIRE(indirect(2,0,"%.*s / %.3f",3,"abcdef",-0.25)==12);
    REQUIRE(_scprintf("π%04x",1)==6);
    REQUIRE(indirect(0,192,"%02x:%*.*f:%I64d:%lu",0x91,8,2,-1.25,(-9223372036854775807LL-1),4294967295ul)==43);
    REQUIRE(same("91:   -1.25:-9223372036854775808:4294967295"));
    REQUIRE(sprintf(b,"%hhd %hd %ld %I64u %#x",255,65533,(-2147483647L-1),~0ULL,42)==43);
    REQUIRE(same("-1 -3 -2147483648 18446744073709551615 0x2a"));
    REQUIRE(_sprintf_p(b,192,"%2$+.*3$f/%1$06d/%2$.1f",-12,5.26,2)==16);
    REQUIRE(same("+5.26/-00012/5.3"));
    REQUIRE(indirect(3,192,"%3$*1$.*2$f|%4$S",7,2,0.75,L"Ω")==10 && same("   0.75|Ω"));
    REQUIRE(_sprintf_p(b,192,"%1$d %d",1,2)==-1 && ERR==22);
    REQUIRE(_sprintf_p(b,192,"%2$f",1,1.5)==-1 && ERR==22);
    REQUIRE(_sprintf_p(b,192,"%1$d %1$f",1)==-1 && ERR==22);
    REQUIRE(wide(L"%s:%S:%04u",L"猫","a",7)==8 && w[0]==0x732b && w[2]=='a' && w[7]=='7' && !w[8]);
    w[2]=0x1234;
    REQUIRE(_snwprintf(w,2,L"%s",L"abc")==-1 && w[0]=='a' && w[1]=='b' && w[2]==0x1234);
    REQUIRE(sprintf_s(b,4,"abc")==3 && same("abc"));
    REQUIRE(sprintf_s(b,4,"abcd")==-1 && ERR==34 && !*b);
    REQUIRE(_snprintf_s(b,4,~0ULL,"abcdef")==-1 && same("abc"));
    REQUIRE(_snprintf_s(b,8,3,"abcdef")==-1 && same("abc"));
    REQUIRE(_snprintf_s(b,4,7,"abcdef")==-1 && !*b && ERR==34);
    int sentinel=0x75;
    REQUIRE(snprintf(b,10,"%n",&sentinel)==-1 && sentinel==0x75 && ERR==22);
    REQUIRE(snprintf(b,10,"%")==-1 && ERR==22);
    REQUIRE(_snprintf(b,8,"%*d",(-2147483647-1),1)==-1 && ERR==34);
    char *page = (char*)VirtualAlloc(0,4096,0x3000,4);
    REQUIRE(page);
    char *end = page+4093;
    end[0]='x';end[1]='y';end[2]='z';
    REQUIRE(snprintf(b,192,"%.3s",end)==3 && same("xyz"));
    REQUIRE(snprintf(end,4,"abc")==-1 && ERR==14 && end[0]=='x' && end[1]=='y' && end[2]=='z');
    REQUIRE(_vsnprintf(b,192,"%I64d",(Args)(end-1))==-1 && ERR==14);
    REQUIRE(VirtualFree(page,0,0x8000));
    return puts("Win64 varargs, bounds and truncation OK")<0 ? 111 : 0;
}
