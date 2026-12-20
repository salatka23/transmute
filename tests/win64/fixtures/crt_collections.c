#include "api.h"

#define CHECK(t) do { if (!(t)) return __LINE__; } while (0)
typedef int (*Compare)(const void*,const void*);
typedef int (*ContextCompare)(void*,const void*,const void*);
typedef void* (*Search)(const void*,const void*,u64,u64,Compare);
typedef void* (*ContextSearch)(const void*,const void*,u64,u64,ContextCompare,void*);
typedef void (*ContextSort)(void*,u64,u64,ContextCompare,void*);
typedef u64 (*Span)(const void*,const void*);
typedef void* (*First)(const void*,const void*);
typedef u32 (*Random)(void);
typedef void (*Seed)(u32);

static const int numbers[]={-101,-1,0,4,19,23,55};
static Search search;
static Random random_fn;
static Seed seed;
static const int *last;
static u32 calls, nested;

static int ordinary(const void* a,const void* b) {
    const int x=*(const int*)a, y=*(const int*)b;
    ++calls;
    return x<y ? -17 : x>y ? 63 : 0;
}
static int descending(void* context,const void* a,const void* b) {
    int key=19;
    if (context==&nested && search(&key,numbers,7,4,ordinary)==numbers+4) ++nested;
    last=b;
    return ordinary(b,a);
}
static u32 sequence(void* unused) {
    (void)unused;
    CHECK(random_fn()==41 && random_fn()==18467 && random_fn()==6334);
    seed(0);
    CHECK(random_fn()==38 && random_fn()==7719);
    seed(1);
    CHECK(random_fn()==41);
    return 0;
}
u32 entry(void) {
    handle legacy=LoadLibraryW(W("msvcrt")), modern=LoadLibraryW(W("ucrtbase"));
    CHECK(legacy && modern);
    search=(Search)GetProcAddress(legacy,"bsearch");
    ContextSearch find=(ContextSearch)GetProcAddress(modern,"bsearch_s");
    ContextSort sort=(ContextSort)GetProcAddress(modern,"qsort_s");
    CHECK(search && find && sort);
    int shuffled[]={55,0,23,-101,4,19,-1};
    sort(shuffled,7,4,descending,&nested);
    CHECK(nested>0 && calls>nested);
    for (unsigned i=0;i<7;++i) {
        CHECK(numbers[i]==shuffled[6-i]);
        CHECK(search(&numbers[i],numbers,7,4,ordinary)==numbers+i);
        CHECK(find(&numbers[i],shuffled,7,4,descending,&nested)==shuffled+6-i);
        CHECK(last==shuffled+6-i);
    }
    int key=5;
    CHECK(!search(&key,numbers,7,4,ordinary));
    CHECK(!find(&key,shuffled,7,4,descending,&nested));
    calls=0;
    CHECK(!search(&key,0,0,4,ordinary) && !calls);

    Span span=(Span)GetProcAddress(legacy,"strspn"), except=(Span)GetProcAddress(modern,"strcspn");
    Span wspan=(Span)GetProcAddress(modern,"wcsspn"), wexcept=(Span)GetProcAddress(legacy,"wcscspn");
    First first=(First)GetProcAddress(legacy,"strpbrk"), wide=(First)GetProcAddress(modern,"wcspbrk");
    CHECK(span && except && wspan && wexcept && first && wide);
    static const char s[]="\xff\x80\xff" "ax";
    static const u16 w[]=L"\u03a9\u96ea\u03a9" L"ax";
    CHECK(span(s,"\xff\x80")==3 && except(s,"a")==3 && span(s,"")==0 && except(s,"")==5);
    CHECK(first(s,"#x")==s+4 && !first(s,"") && !first("","x"));
    CHECK(wspan(w,L"\u96ea\u03a9")==3 && wexcept(w,L"a")==3 && wide(w,L"x")==w+4);
    CHECK(!wide(w,L"q") && !wspan(L"",w) && wexcept(w,L"")==5);
    u8* page=VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    u32 old;
    CHECK(page && VirtualProtect(page+4096,4096,1,&old));
    page[4095]='!';
    CHECK(!span(page+4095,"abc") && !except(page+4095,"!") && first(page+4095,"!")==page+4095);
    CHECK(VirtualFree(page,0,MEM_RELEASE));

    random_fn=(Random)GetProcAddress(legacy,"rand");
    seed=(Seed)GetProcAddress(legacy,"srand");
    Random other=(Random)GetProcAddress(modern,"rand");
    CHECK(random_fn && seed && other && random_fn()==41);
    CHECK(other()==41);
    for (int i=0;i<2;++i) {
        handle thread=CreateThread(0,0,sequence,0,0,0);
        u32 code;
        CHECK(thread && !WaitForSingleObject(thread,5000));
        CHECK(GetExitCodeThread(thread,&code) && !code && CloseHandle(thread));
    }
    CHECK(random_fn()==18467 && other()==18467);
    CHECK(FreeLibrary(legacy) && FreeLibrary(modern));
    CHECK(PRINT("CRT spans, nested search, sort and per-thread sequences OK\n"));
    return 0;
}
