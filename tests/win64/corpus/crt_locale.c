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
API int *_errno(void);
API int puts(const char*);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);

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
