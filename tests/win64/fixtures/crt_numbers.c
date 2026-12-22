#include "api.h"

typedef int (*Int)(const char*);
typedef int (*WideInt)(const u16*);
typedef long long (*LongLong)(const char*);
typedef long (*LongBase)(const char*,char**,int);
typedef unsigned long (*ULongBase)(const char*,char**,int);
typedef long long (*I64Base)(const char*,char**,int);
typedef u64 (*U64Base)(const u16*,u16**,int);
typedef int* (*Errno)(void);
typedef int (*ReadError)(int*);
typedef int (*WriteError)(int);
#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
static Int parse;
static WideInt limit;
static Errno local_errno;
static u32 run(void* arg) {
    CHECK(local_errno()!=arg && *local_errno()==0);
    // msvcrt.dll keeps the low 32 bits and reports nothing.
    CHECK(parse("-98765432109")==18815699 && *local_errno()==0);
    CHECK(limit(W("-98765432109"))==(-2147483647-1) && *local_errno()==34);
    return 17;
}

int entry(void) {
    handle legacy=LoadLibraryW(W("msvcrt")), modern=LoadLibraryW(W("ucrtbase"));
    handle numeric=LoadLibraryW(W("api-ms-win-crt-convert-l1-1-0.dll"));
    CHECK(legacy && modern && numeric==modern);
    parse=(Int)GetProcAddress(legacy,"atoi");
    WideInt wparse=limit=(WideInt)GetProcAddress(numeric,"_wtoi");
    LongLong ll=(LongLong)GetProcAddress(legacy,"_atoi64");
    LongBase l=(LongBase)GetProcAddress(numeric,"strtol");
    ULongBase ul=(ULongBase)GetProcAddress(legacy,"strtoul");
    I64Base i64=(I64Base)GetProcAddress(modern,"_strtoi64");
    U64Base u64base=(U64Base)GetProcAddress(numeric,"_wcstoui64");
    local_errno=(Errno)GetProcAddress(modern,"_errno");
    ReadError get=(ReadError)GetProcAddress(modern,"_get_errno");
    WriteError set=(WriteError)GetProcAddress(modern,"_set_errno");
    CHECK(parse && wparse && ll && l && ul && i64 && u64base && local_errno && get && set);
    int* error=local_errno(), saved=0;
    CHECK(!set(71) && *error==71 && !get(&saved) && saved==71);
    CHECK(wparse(W("\t +521.0"))==521 && parse(" -2147483648")==(-2147483647-1));
    CHECK(parse("+0x123")==0 && ll("9223372036854775807")==9223372036854775807LL && *error==71);
    CHECK(parse("2147483648")==(-2147483647-1) && *error==71);
    CHECK(wparse(W("2147483648"))==2147483647 && *error==34);
    const char* text="   -0XaBcDz";
    char* end=0;
    *error=88;
    CHECK(l(text,&end,0)==-0xabcd && end==text+10 && *error==88);
    text="08";
    CHECK(l(text,&end,0)==0 && end==text+1);
    text=" + ";
    CHECK(l(text,&end,10)==0 && end==text && *error==88);
    text="0xg";
    CHECK(l(text,&end,16)==0 && end==text+1);
    CHECK(ul(text,&end,16)==0 && end==text); // the older parser takes the bare prefix, then finds no digits
    text="Zz!";
    CHECK(l(text,&end,36)==1295 && end==text+2);
    CHECK(!l(text,&end,37) && end==text && *error==22);
    CHECK(!l(text,&end,-3) && end==text && *error==22);
    CHECK(!l(0,&end,10) && !end && *error==22);
    *error=19;
    CHECK(ul("-4294967295",0,10)==1 && *error==19);
    text="-429496729600001?";
    CHECK(ul(text,&end,10)==1 && *end=='?' && *error==34); // the limit is negated, too
    CHECK(!set(0) && i64("-0x8000000000000000",0,0)==(-9223372036854775807LL-1) && !*error);
    CHECK(i64("9223372036854775809!",&end,10)==9223372036854775807LL && *end=='!' && *error==34);
    u16* wend=0;
    const u16* wide=W("  18446744073709551615Ω");
    *error=0;
    CHECK(u64base(wide,&wend,10)==~0ull && wend==wide+22 && !*error);
    CHECK(u64base(W("18446744073709551616"),0,10)==~0ull && *error==34);
    // One byte beyond the terminator would cross into an inaccessible page.
    char* page=VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    u32 old;
    CHECK(page && VirtualProtect(page+4096,4096,1,&old));
    page[4094]='0'; page[4095]=0;
    CHECK(l(page+4094,&end,0)==0 && end==page+4095);
    page[4095]='!';
    CHECK(l(page+4094,&end,0)==0 && end==page+4095);
    CHECK(VirtualFree(page,0,MEM_RELEASE));
    *error=9;
    CHECK(get(0)==22 && *error==9); // the variable to read stays as it is
    handle worker=CreateThread(0,0,run,error,0,0);
    CHECK(worker && !WaitForSingleObject(worker,5000));
    CHECK(GetExitCodeThread(worker,&old) && old==17 && CloseHandle(worker) && *error==9);
    return PRINT("CRT integer ranges, bases and errno OK\n") ? 0 : 99;
}
