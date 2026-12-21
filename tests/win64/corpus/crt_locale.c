// Public CRT locale contract, independent of the host locale or environment.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
typedef struct {
    char *decimal,*thousands,*groups,*currency_iso,*currency,*money_decimal,*money_thousands;
    char *money_groups,*positive,*negative;
    unsigned char fractions[8];
    W *wide_decimal,*wide_thousands,*wide_currency_iso,*wide_currency;
    W *wide_money_decimal,*wide_money_thousands,*wide_positive,*wide_negative;
} Lconv;
_Static_assert(sizeof(Lconv)==152,"Win64 lconv shape");
#define API __declspec(dllimport)
API char *setlocale(int,const char*);
API W *_wsetlocale(int,const W*);
API Lconv *localeconv(void);
API int _configthreadlocale(int);
API U mbstowcs(W*,const char*,U);
API U wcstombs(char*,const W*,U);
API int mbstowcs_s(U*,W*,U,const char*,U);
API int wcstombs_s(U*,char*,U,const W*,U);
API int mbtowc(W*,const char*,U);
API int mblen(const char*,U);
API int wctomb(char*,W);
API int wctomb_s(int*,char*,U,W);
API U mbrtowc(W*,const char*,U,U*);
API U mbrlen(const char*,U,U*);
API U wcrtomb(char*,W,U*);
API U mbsrtowcs(W*,const char**,U,U*);
API int strcoll(const char*,const char*);
API int wcscoll(const W*,const W*);
API U strxfrm(char*,const char*,U);
API U wcsxfrm(W*,const W*,U);
API int wctob(unsigned);
API unsigned btowc(int);
API int *_errno(void);
API int puts(const char*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API H VirtualAlloc(H,U,D,D);
API int VirtualProtect(H,U,D,D*);
API int VirtualFree(H,U,D);

enum { ALL, COLLATE, CTYPE, MONETARY, NUMERIC, TIME };
enum { PRIVATE=1, SHARED=2 };
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERR (*_errno())
static int eq(const char *p,const char *q) {
    if (!p || !q) return 0;
    while (*p && *p==*q) ++p,++q;
    return *p==*q;
}
static int weq(const W *p,const W *q) {
    if (!p || !q) return 0;
    while (*p && *p==*q) ++p,++q;
    return *p==*q;
}

static D worker(H context) {
    CHECK(_configthreadlocale(0)==SHARED && eq(setlocale(ALL,0),"C"));
    if (context) {
        CHECK(_configthreadlocale(PRIVATE)==SHARED);
        CHECK(setlocale(ALL,"en-US") && eq(localeconv()->currency,"$"));
        CHECK(_configthreadlocale(0)==PRIVATE);
        CHECK(mbstowcs(0,"\xc3\xa9",0)==1 && wcstombs(0,L"雪",0)==3);
    } else {
        CHECK(setlocale(NUMERIC,"") && eq(localeconv()->thousands,","));
        CHECK(_configthreadlocale(0)==SHARED);
    }
    return 0;
}
static D spawn(H arg) {
    D result;
    H th=CreateThread(0,0,worker,arg,0,0);
    CHECK(th && !WaitForSingleObject(th,3000) && GetExitCodeThread(th,&result) && CloseHandle(th));
    return result;
}
static int conversions(void) {
    W w[16];
    char b[20];
    U n;
    int bytes=123;
    CHECK(mbstowcs(w,"\xc3\xa9",3)==2 && w[0]==0xc3 && w[1]==0xa9 && !w[2]);
    CHECK(wcstombs(b,L"\xe9",2)==1 && (unsigned char)b[0]==0xe9 && !b[1]);
    CHECK(wcstombs(b,L"雪",3)==~0ull && ERR==42);
    CHECK(setlocale(CTYPE,".UTF-8"));
    static const char s[]="A\xc3\xa9\xe9\x9b\xaa\xf0\x9f\x90\xb1";
    static const W t[]={65,0xe9,0x96ea,0xd83d,0xdc31,0};
    CHECK(mbstowcs(0,s,0)==5 && wcstombs(0,t,0)==10);
    CHECK(mbstowcs(w,s,6)==5 && weq(w,t) && wcstombs(b,w,11)==10 && eq(b,s));
    w[3]=w[4]=w[5]='?';
    CHECK(mbstowcs(w,s,4)==3 && w[2]==0x96ea && w[3]=='?' && w[4]=='?');
    b[6]='?';
    CHECK(wcstombs(b,t,9)==6 && b[6]=='?');
    CHECK(wcstombs(b,t,10)==10);
    CHECK(mbstowcs(w,0,4)==~0ull && ERR==22);
    CHECK(wcstombs(b,t,0x80000000ull)==~0ull && ERR==22);
    CHECK(mbstowcs(w,"\xed\xa0\x80",4)==~0ull && ERR==42);
    CHECK(mbstowcs(w,"\xc0\x80",4)==~0ull && ERR==42);
    CHECK(mbstowcs(w,"\xf4\x90\x80\x80",4)==~0ull && ERR==42);
    CHECK(wcstombs(b,(const W[]){0xdc31,0},4)==~0ull && ERR==42);
    CHECK(!mbstowcs_s(&n,0,0,s,1) && n==6 && !wcstombs_s(&n,0,0,t,1) && n==11);
    CHECK(!mbstowcs_s(&n,w,6,s,5) && n==6 && weq(w,t));
    CHECK(!wcstombs_s(&n,b,11,t,10) && n==11 && eq(b,s));
    CHECK(mbstowcs_s(&n,w,5,s,5)==34 && !*w && !n && ERR==34);
    CHECK(wcstombs_s(&n,b,10,t,10)==34 && !*b && !n && ERR==34);
    ERR=71;
    CHECK(mbstowcs_s(&n,w,5,s,~0ull)==80 && n==4 && weq(w,L"Aé雪") && ERR==71);
    CHECK(wcstombs_s(&n,b,10,t,~0ull)==80 && n==7 && eq(b,"Aé雪") && ERR==71);
    CHECK(!wcstombs_s(&n,b,7,t,6) && n==7 && eq(b,"Aé雪"));
    CHECK(!mbstowcs_s(0,w,1,s,0) && !*w);
    CHECK(mbstowcs_s(&n,w,16,"\xe9\x9b",8)==42 && ERR==42 && !n && !*w);
    CHECK(wcstombs_s(&n,b,20,(const W[]){0xd83d,0},4)==42 && ERR==42 && !n && !*b);
    CHECK(mbstowcs_s(&n,0,1,s,5)==22 && ERR==22 && !n);
    CHECK(wcstombs_s(&n,b,0,t,10)==22 && ERR==22 && !n);
    CHECK(mblen(s+3,3)==3 && mbtowc(w,s+3,3)==3 && w[0]==0x96ea);
    CHECK(mbtowc(w,s+3,2)==-1 && ERR==42 && mbtowc(0,s+1,2)==2);
    CHECK(!mbtowc(w,0,0) && !mbtowc(w,"",1) && !*w && !mblen(0,0));
    CHECK(wctomb(b,0x96ea)==3 && b[0]==s[3] && b[1]==s[4] && b[2]==s[5]);
    CHECK(wctomb(b,0)==1 && !*b);
    CHECK(wctomb_s(&bytes,b,2,0x96ea)==22 && bytes==123 && ERR==22);
    CHECK(!wctomb_s(&bytes,b,3,0x96ea) && bytes==3 && b[2]==s[5]);
    CHECK(wctomb_s(&bytes,b,4,0xd800)==42 && bytes==-1 && ERR==42);
    D prior;
    char *pages=VirtualAlloc(0,8192,0x3000,4);
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&prior));
    pages[4095]='X';
    CHECK(mbstowcs(w,pages+4095,1)==1 && *w=='X');
    CHECK(mbstowcs(w,pages+4095,2)==~0ull && ERR==14);
    pages[4095]=(char)0xe9;
    CHECK(mbtowc(w,pages+4095,1)==-1 && ERR==42);
    pages[4095]='?';
    CHECK(wcstombs(pages+4095,t,11)==~0ull && ERR==14 && pages[4095]=='?');
    CHECK(VirtualFree(pages,0,0x8000));
    CHECK(setlocale(CTYPE,"C"));
    return 0;
}
// Restartable conversions (stateless encodings) and C/UTF-8 collation.
static int restartable(void) {
    W w[16];
    char b[8];
    U state=0;
    static const char s[]="A\xc3\xa9\xe9\x9b\xaa";
    CHECK(setlocale(CTYPE,".UTF-8"));
    CHECK(mbrtowc(w,s,6,&state)==1 && w[0]=='A');
    // A split character waits in the state for the rest of its bytes.
    CHECK(mbrtowc(w,s+3,2,&state)==~0ull-1 && mbrtowc(w,s+5,1,&state)==1 && w[0]==0x96ea);
    CHECK(mbrlen(s+1,1,&state)==~0ull-1);
    state=0;
    CHECK(mbrtowc(w,s+3,3,&state)==3 && w[0]==0x96ea && mbrlen(s+1,2,&state)==2);
    CHECK(!mbrtowc(w,"",1,&state) && !w[0] && !mbrtowc(w,0,0,&state));
    CHECK(mbrtowc(w,"\xc0\x80",2,&state)==~0ull && ERR==42);
    CHECK(wcrtomb(b,0x96ea,&state)==3 && b[0]==s[3] && b[2]==s[5] && wcrtomb(0,'A',&state)==1);
    // A high surrogate waits in the state for its low half; a lone low half fails.
    CHECK(wcrtomb(b,0xd83d,&state)==0 && wcrtomb(b,0xde00,&state)==4 && b[0]==(char)0xf0);
    CHECK(wcrtomb(b,0xde00,&state)==~0ull && ERR==42);
    state=0;
    const char *p=s;
    CHECK(mbsrtowcs(w,&p,16,&state)==3 && !p && weq(w,L"Aé雪"));
    p=s;
    CHECK(mbsrtowcs(w,&p,2,&state)==2 && p==s+3 && mbsrtowcs(0,&p,0,&state)==1 && p==s+3);
    CHECK(wctob('A')=='A' && wctob(0xe9)==-1 && btowc('A')=='A' && btowc(0xe9)==0xffff);
    CHECK(setlocale(CTYPE,"C"));
    CHECK(wctob(0xe9)==0xe9 && wctob(0x96ea)==-1 && btowc(0xe9)==0xe9 && btowc(-1)==0xffff);
    CHECK(strcoll("abc","abd")<0 && strcoll("b","a")>0 && !strcoll("x","x") && wcscoll(L"a",L"b")<0);
    CHECK(strxfrm(b,"key",4)==3 && eq(b,"key") && strxfrm(0,"long",0)==4);
    CHECK(wcsxfrm(w,L"ab",3)==2 && weq(w,L"ab"));
    return 0;
}
int main(void) {
    CHECK(eq(setlocale(ALL,0),"C") && weq(_wsetlocale(CTYPE,0),L"C"));
    CHECK(_configthreadlocale(0)==SHARED);
    Lconv *v=localeconv();
    CHECK(v && eq(v->decimal,".") && eq(v->thousands,"") && eq(v->groups,"") && eq(v->currency,""));
    CHECK(weq(v->wide_decimal,L".") && weq(v->wide_negative,L""));
    for (D i=0;i<8;i++) CHECK(v->fractions[i]==127);
    ERR=71;
    CHECK(!setlocale(ALL,"no-such-locale") && ERR==71 && eq(setlocale(ALL,0),"C"));
    CHECK(!_wsetlocale(6,L"C") && ERR==22);
    ERR=71;
    CHECK(_configthreadlocale(3)==-1 && ERR==22 && _configthreadlocale(0)==SHARED);
    CHECK(!spawn((H)1) && eq(setlocale(ALL,0),"C"));
    int failure=conversions();
    if (failure) return failure;
    if ((failure=restartable())) return failure;
    CHECK(_configthreadlocale(PRIVATE)==SHARED && !spawn(0) && eq(setlocale(ALL,0),"C"));
    CHECK(_configthreadlocale(SHARED)==PRIVATE && eq(setlocale(CTYPE,0),"C"));
    v=localeconv();
    CHECK(eq(v->decimal,".") && eq(v->thousands,",") && v->groups[0]==3 && !v->groups[1]);
    CHECK(eq(v->currency,"") && v->fractions[0]==127 && weq(v->wide_thousands,L","));
    char saved[256];
    const char *description=setlocale(ALL,0);
    CHECK(description && description[0]=='L' && description[1]=='C');
    for (D i=0;;i++) {
        CHECK(i<sizeof(saved));
        if (!(saved[i]=description[i])) break;
    }
    CHECK(weq(_wsetlocale(ALL,L"C"),L"C") && eq(localeconv()->thousands,""));
    CHECK(eq(setlocale(ALL,saved),saved) && eq(localeconv()->thousands,","));
    CHECK(!setlocale(ALL,"LC_NUMERIC=C;LC_MONETARY=bad") && eq(setlocale(ALL,0),saved));
    CHECK(_wsetlocale(MONETARY,L".UTF-8"));
    v=localeconv();
    CHECK(eq(v->currency_iso,"USD ") && eq(v->currency,"$") && v->money_groups[0]==3 &&
          eq(v->money_decimal,".") && eq(v->money_thousands,",") && eq(v->negative,"-"));
    CHECK(v->fractions[0]==2 && v->fractions[1]==2 && weq(v->wide_currency,L"$"));
    CHECK(eq(setlocale(ALL,"C"),"C") && eq(localeconv()->currency,""));
    return puts("CRT C, UTF-8, thread and category locales OK") < 0 ? 111 : 0;
}
