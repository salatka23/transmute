// Fixed UTC answers include the Gregorian 2000 leap century, 2100 non-leap
// century, first/last CRT dates and an ISO week that belongs to the prior year.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef long long I;
typedef void *H;
typedef struct { int sec,min,hour,day,month,year,wday,yday,dst; } Tm;
typedef struct { I time; W ms; short zone,dst; } Time64;
typedef struct { int time; W ms; short zone,dst; } Time32;
_Static_assert(sizeof(Tm)==36 && sizeof(Time64)==16 && sizeof(Time32)==12,"Win64 CRT layouts");
#define API __declspec(dllimport)
API I _time64(I*);
API int _time32(int*);
API int _ftime64_s(Time64*);
API int _ftime32_s(Time32*);
API Tm *_localtime64(const I*);
API Tm *_localtime32(const int*);
API int _localtime64_s(Tm*,const I*);
API int _localtime32_s(Tm*,const int*);
API Tm *_gmtime64(const I*);
API Tm *_gmtime32(const int*);
API int _gmtime64_s(Tm*,const I*);
API int _gmtime32_s(Tm*,const int*);
API I _mktime64(Tm*);
API int _mktime32(Tm*);
API I _mkgmtime64(Tm*);
API int _mkgmtime32(Tm*);
API double _difftime64(I,I);
API double _difftime32(int,int);
API char *asctime(const Tm*);
API int asctime_s(char*,U,const Tm*);
API char *_ctime64(const I*);
API int _wctime64_s(W*,U,const I*);
API U strftime(char*,U,const char*,const Tm*);
API U wcsftime(W*,U,const W*,const Tm*);
API void _tzset(void);
API int _get_timezone(long*);
API int _get_daylight(int*);
API int _get_dstbias(long*);
API int _get_tzname(U*,char*,U,int);
API extern long _timezone,_dstbias;
API extern int _daylight;
API extern char *_tzname[];
API int *_errno(void);
API char *setlocale(int,const char*);
API int printf(const char*,...);
API H CreateThread(H,U,D(*)(H),H,D,D*);
API D WaitForSingleObject(H,D);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API char *VirtualAlloc(H,U,D,D);
API int VirtualFree(H,U,D);
int _fltused;
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERR (*_errno())
static char b[256];
static W w[96];
static const I leap=951829507, epoch=0, latest=32535215999LL, over=32535216000LL;
static int eq(const char *p,const char *q) {
    if (!p || !q) return 0;
    while (*p && *p==*q) ++p,++q;
    return *p==*q;
}
static int wide(const W *p,const W *q) {
    if (!p || !q) return 0;
    while (*p && *p==*q) ++p,++q;
    return *p==*q;
}
static int matches(const Tm *t,int y,int m,int d,int h,int min,int s,int wd,int yd) {
    return t && t->year==y-1900 && t->month==m-1 && t->day==d && t->hour==h &&
           t->min==min && t->sec==s && t->wday==wd && t->yday==yd && t->dst==0;
}
static int invalid(const Tm *t) {
    return t->sec==-1 && t->min==-1 && t->hour==-1 && t->day==-1 && t->month==-1 &&
           t->year==-1 && t->wday==-1 && t->yday==-1 && t->dst==-1;
}
static D worker(H other) {
    Tm *t=_localtime64(&epoch);
    CHECK(t!=other && matches(t,1970,1,1,0,0,0,4,0));
    CHECK(_gmtime64(&latest)==t && matches(t,3000,12,31,23,59,59,3,364));
    CHECK(eq(asctime(t),"Wed Dec 31 23:59:59 3000\n"));
    return 0;
}
int main(void) {
    Tm *original=_gmtime64(&leap);
    CHECK(matches(original,2000,2,29,13,5,7,2,59));
    CHECK(eq(asctime(original),"Tue Feb 29 13:05:07 2000\n"));
    D code;
    H th=CreateThread(0,0,worker,original,0,0);
    CHECK(th && !WaitForSingleObject(th,5000) && GetExitCodeThread(th,&code) && CloseHandle(th));
    if (code) return (int)code;
    CHECK(matches(original,2000,2,29,13,5,7,2,59));
    CHECK(eq(_ctime64(&epoch),"Thu Jan  1 00:00:00 1970\n"));
    CHECK(!_wctime64_s(w,26,&leap) && wide(w,L"Tue Feb 29 13:05:07 2000\n"));
    CHECK(_localtime64(&epoch)==original && matches(original,1970,1,1,0,0,0,4,0));
    Tm t;
    I stamp=1709210096;
    CHECK(!_gmtime64_s(&t,&stamp) && matches(&t,2024,2,29,12,34,56,4,59));
    CHECK(_mkgmtime64(&t)==stamp && _mktime64(&t)==stamp);
    CHECK(strftime(b,sizeof(b),"%F %T %I:%M %p %j %w %u %U %W %z %Z %%",&t)==
          sizeof("2024-02-29 12:34:56 12:34 PM 060 4 4 08 09 +0000 Coordinated Universal Time %")-1);
    CHECK(eq(b,"2024-02-29 12:34:56 12:34 PM 060 4 4 08 09 +0000 Coordinated Universal Time %"));
    CHECK(wcsftime(w,96,L"Ω %A %B %#d %Y %r",&t)>0 && wide(w,L"Ω Thursday February 29 2024 12:34:56 PM"));
    CHECK(!asctime_s(b,26,&t) && eq(b,"Thu Feb 29 12:34:56 2024\n"));
    CHECK(asctime_s(b,25,&t)==22 && !b[0] && ERR==22);
    CHECK(!strftime(b,4,"%Y",&t) && strftime(b,5,"%Y",&t)==4 && eq(b,"2024"));
    CHECK(!strftime(b,256,"%Q",&t) && ERR==22);
    CHECK(!strftime(0,0,"%Y",&t) && ERR==22);
    t.month=12;
    CHECK(!strftime(b,256,"%F",&t) && ERR==22);
    t=(Tm){-1,0,0,1,12,120,0,0,-1};
    CHECK(_mktime64(&t)==1609459199 && matches(&t,2020,12,31,23,59,59,4,365));
    t=(Tm){0,0,0,0,2,200,0,0,-1};
    CHECK(_mkgmtime64(&t)==4107456000LL && matches(&t,2100,2,28,0,0,0,0,58));
    stamp=1609459200;
    CHECK(!_localtime64_s(&t,&stamp) && strftime(b,256,"%G-W%V-%u (%g) %I %p %#m/%#d/%y",&t)>0);
    CHECK(eq(b,"2020-W53-5 (20) 12 AM 1/1/21"));
    CHECK(setlocale(5,"en-US") && strftime(b,256,"%x %X",&t)>0 && eq(b,"1/1/2021 12:00:00 AM"));
    CHECK(setlocale(5,"C") && strftime(b,256,"%X",&t)==8 && eq(b,"00:00:00"));
    CHECK(!_gmtime64_s(&t,&latest) && _mktime64(&t)==latest);
    CHECK(_gmtime64_s(&t,&over)==22 && invalid(&t));
    CHECK(_localtime64_s(&t,0)==22 && invalid(&t));
    CHECK(_gmtime64_s(0,&epoch)==22 && ERR==22);
    CHECK(!_localtime64(&over) && ERR==22);
    stamp=-1;
    CHECK(!_gmtime64(&stamp) && ERR==22);
    int end32=2147471999,neg=-1;
    CHECK(!_gmtime32_s(&t,&end32) && matches(&t,2038,1,18,23,59,59,1,17));
    CHECK(_mkgmtime32(&t)==end32 && _mktime32(&t)==end32);
    CHECK(_localtime32(&end32) && _gmtime32(&end32));
    CHECK(_localtime32_s(&t,&neg)==22 && invalid(&t) && !_gmtime32(&neg));
    t=(Tm){0,0,0,1,0,200,0,0,0};
    CHECK(_mktime32(&t)==-1 && ERR==22);
    t=(Tm){-1,0,0,1,0,70,0,0,0};
    CHECK(_mkgmtime64(&t)==-1 && ERR==22);
    CHECK(_difftime32(11,14)==-3.0 && _difftime64(latest,leap)==31583386492.0);
    ERR=0;
    CHECK(_difftime64(-2,3)==0.0 && ERR==22);
    _timezone=1234; _daylight=1; _dstbias=-3600;
    _tzset();
    long zone,bias;
    int dst;
    U needed;
    CHECK(!_timezone && !_daylight && !_dstbias && eq(_tzname[0],"Coordinated Universal Time"));
    CHECK(!_get_timezone(&zone) && !zone && !_get_daylight(&dst) && !dst && !_get_dstbias(&bias) && !bias);
    CHECK(!_get_tzname(&needed,0,0,0) && needed==27);
    CHECK(!_get_tzname(&needed,b,27,0) && eq(b,"Coordinated Universal Time"));
    CHECK(_get_tzname(&needed,b,26,0)==34 && !*b && ERR==34);
    CHECK(_get_tzname(&needed,b,27,2)==22 && ERR==22);
    char *page=VirtualAlloc(0,4096,0x3000,4);
    CHECK(page);
    Tm *cross=(Tm*)(page+4096-32);
    cross->sec=77;
    CHECK(_gmtime64_s(cross,&epoch)==14 && ERR==14 && cross->sec==77);
    CHECK(!_gmtime64((I*)(page+4092)) && ERR==14);
    CHECK(VirtualFree(page,0,0x8000));
    I now;
    int now32;
    Time64 f64;
    Time32 f32;
    CHECK(_time64(&now)==now && _time32(&now32)==now32);
    CHECK(!_ftime64_s(&f64) && !_ftime32_s(&f32) && f64.ms<1000 && f32.ms<1000);
    CHECK(!f64.zone && !f32.zone && !f64.dst && !f32.dst && _ftime64_s(0)==22);
    return printf("UTC %I64d %d %I64d %d\n",now,now32,f64.time,f32.time)<0 ? 111 : 0;
}
