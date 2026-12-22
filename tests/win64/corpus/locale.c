#include "compat.h"
#include "exceptions.h"

typedef struct { unsigned short year, month, weekday, day, hour, minute, second, millis; } DateTime;
API int LCMapStringW(DWORD,DWORD,const WCHAR*,int,WCHAR*,int);
API int LCMapStringA(DWORD,DWORD,const char*,int,char*,int);
API int LCMapStringEx(const WCHAR*,DWORD,const WCHAR*,int,WCHAR*,int,void*,void*,uintptr_t);
API int CompareStringW(DWORD,DWORD,const WCHAR*,int,const WCHAR*,int);
API int CompareStringA(DWORD,DWORD,const char*,int,const char*,int);
API int CompareStringEx(const WCHAR*,DWORD,const WCHAR*,int,const WCHAR*,int,void*,void*,uintptr_t);
API int GetDateFormatW(DWORD,DWORD,const DateTime*,const WCHAR*,WCHAR*,int);
API int GetDateFormatA(DWORD,DWORD,const DateTime*,const char*,char*,int);
API int GetDateFormatEx(const WCHAR*,DWORD,const DateTime*,const WCHAR*,WCHAR*,int,const WCHAR*);
API int GetTimeFormatW(DWORD,DWORD,const DateTime*,const WCHAR*,WCHAR*,int);
API int GetTimeFormatA(DWORD,DWORD,const DateTime*,const char*,char*,int);
API int GetTimeFormatEx(const WCHAR*,DWORD,const DateTime*,const WCHAR*,WCHAR*,int);
API int GetLocaleInfoW(DWORD,DWORD,WCHAR*,int);
API int GetLocaleInfoA(DWORD,DWORD,char*,int);
API int GetLocaleInfoEx(const WCHAR*,DWORD,WCHAR*,int);
API int GetUserDefaultLocaleName(WCHAR*,int);
API DWORD GetUserDefaultLCID(void);
API DWORD LocaleNameToLCID(const WCHAR*,DWORD);
API int LCIDToLocaleName(DWORD,WCHAR*,int,DWORD);
API BOOL IsValidLocaleName(const WCHAR*);

API int lstrcmpW(const WCHAR*,const WCHAR*);
API int lstrcmpiW(const WCHAR*,const WCHAR*);
API int lstrcmpA(const char*,const char*);
API int ResolveLocaleName(const WCHAR*,WCHAR*,int);
API int FoldStringW(DWORD,const WCHAR*,int,WCHAR*,int);
API int GetNumberFormatEx(const WCHAR*,DWORD,const WCHAR*,const void*,WCHAR*,int);

static WCHAR wide[160];
static char narrow[160];

static int key_order(const WCHAR* locale, DWORD flags, const WCHAR* a, const WCHAR* b) {
    unsigned char x[160], y[160];
    const int m = LCMapStringEx(locale,0x400|flags,a,-1,(WCHAR*)x,160,0,0,0);
    const int n = LCMapStringEx(locale,0x400|flags,b,-1,(WCHAR*)y,160,0,0,0);
    if (m <= 0 || n <= 0) return 9;
    for (int i = 0; i < m && i < n; ++i) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return (m > n) - (m < n);
}

// Sorting: case, accents, hyphens and apostrophes only decide between equals.
// lstrcmp, CompareString and sort keys agree.
static int sorting(void) {
    static const WCHAR* const order[] = {
        L"", L"'", L"-", L" ", L"!", L"#", L".", L"_", L"+", L"0", L"1", L"10", L"2", L"a", L"A", L"\u00e1", L"ab",
        L"\u00e6", L"b", L"B", L"co-op", L"cooperate", L"r\u00e9sum\u00e9", L"resumes", L"stra\u00dfe",
        L"\u03b1", L"\u0436", L"\u05d0", L"\u30ab", L"\u4e2d",
    };
    enum { count = sizeof order / sizeof *order };
    for (int i = 0; i < count; ++i)
        for (int j = 0; j < count; ++j) {
            const int wanted = (i > j) - (i < j);
            if (lstrcmpW(order[i],order[j]) != wanted) return 100 + i;
            if (CompareStringW(0x409,0,order[i],-1,order[j],-1) != wanted + 2) return 140 + i;
            if (key_order(L"en-US",0,order[i],order[j]) != wanted) return 180 + i;
        }
    if (lstrcmpA("a","B") != -1 || lstrcmpiW(L"FILE.TXT",L"file.txt") || lstrcmpiW(L"a",L"B") != -1) return 60;
    if (CompareStringW(0x409,0,L"\u00c6",-1,L"AE",-1) != 2 || CompareStringW(0x409,0,L"A\u0301",-1,L"\u00c1",-1) != 2 ||
        CompareStringW(0x409,2,L"\u00c1b",-1,L"Ab",-1) != 2) return 61;
    // As a word "-m" sorts by its letter, as a string by its hyphen.
    if (CompareStringW(0x409,0,L"-m",-1,L"/a",-1) != 3 || CompareStringW(0x409,0x1000,L"-m",-1,L"/a",-1) != 1) return 62;
    // A letter of one language is an accent in another.
    if (CompareStringEx(L"sv-SE",0,L"\u00f6",-1,L"z",-1,0,0,0) != 3 ||
        CompareStringEx(L"de-DE",0,L"\u00f6",-1,L"z",-1,0,0,0) != 1 ||
        key_order(L"sv-SE",0,L"\u00f6",L"z") != 1) return 63;
    if (key_order(L"en-US",1,L"ABC",L"abc") || key_order(L"en-US",4,L"a.b",L"ab") ||
        key_order(L"en-US",0x10000,L"\u304b",L"\u30ab") || key_order(L"en-US",8,L"file10",L"file9") != 1) return 64;
    // A buffer that is too short gets the levels that fit.
    unsigned char part[8] = {9,9,9,9,9,9,9,9};
    const int length = LCMapStringW(0x409,0x400,L"abc",-1,NULL,0);
    if (length < 8 || LCMapStringW(0x409,0x400,L"abc",-1,(WCHAR*)part,6) || GetLastError() != 122 || part[3] != 1) return 65;
    if (LCMapStringW(0x409,0x600,L"abc",-1,wide,160) || GetLastError() != 1004) return 66;
    return 0;
}

// Other languages than the user's.
static int languages(void) {
    static const DateTime day = {2024,5,0,4,13,4,7,0};
    const struct { const WCHAR* name; DWORD id, type; const WCHAR* text; } fields[] = {
        {L"de-DE",0x407,0x1001,L"German"}, {L"de-DE",0x407,0x4,L"Deutsch"}, {L"de-DE",0x407,0x1002,L"Germany"},
        {L"de-DE",0x407,0xe,L","}, {L"de-DE",0x407,0xf,L"."}, {L"de-DE",0x407,0xc,L";"}, {L"de-DE",0x407,0x1f,L"dd.MM.yyyy"},
        {L"de-DE",0x407,0x3,L"DEU"}, {L"de-DE",0x407,0x59,L"de"}, {L"de-DE",0x407,0x5a,L"DE"}, {L"de-DE",0x407,0x2a,L"Montag"},
        {L"fr-FR",0x40c,0x38,L"janvier"}, {L"fr-FR",0x40c,0x15,L"EUR"}, {L"ja-JP",0x411,0x1004,L"932"},
        {L"zh-CN",0x804,0x3,L"CHS"}, {L"pt-BR",0x416,0x1001,L"Portuguese"}, {L"en-GB",0x809,0x1002,L"United Kingdom"},
    };
    for (unsigned i = 0; i < sizeof fields / sizeof *fields; ++i) {
        if (LocaleNameToLCID(fields[i].name,0) != fields[i].id) return 100 + i;
        if (!LCIDToLocaleName(fields[i].id,wide,160,0) || wcscmp(wide,fields[i].name)) return 120 + i;
        if (!GetLocaleInfoEx(fields[i].name,fields[i].type,wide,160) || wcscmp(wide,fields[i].text)) return 140 + i;
        if (!GetLocaleInfoW(fields[i].id,fields[i].type,wide,160) || wcscmp(wide,fields[i].text)) return 160 + i;
    }
    if (LocaleNameToLCID(L"de",0) != 0x407 || LocaleNameToLCID(L"de",0x08000000) != 7 ||
        LocaleNameToLCID(L"de-DE_phoneb",0) != 0x10407 || LocaleNameToLCID(L"xx-XX",0) || GetLastError() != 87) return 70;
    if (!ResolveLocaleName(L"de-XX",wide,160) || wcscmp(wide,L"de-DE") ||
        ResolveLocaleName(L"xx",wide,160) != 1 || wide[0]) return 71;
    // Beside the number of a day a Russian month takes its genitive.
    if (!GetDateFormatEx(L"ru-RU",0,&day,L"d MMMM",wide,160,NULL) || wcscmp(wide,L"4 \u043c\u0430\u044f") ||
        !GetDateFormatEx(L"ru-RU",0,&day,L"MMMM",wide,160,NULL) || wcscmp(wide,L"\u043c\u0430\u0439")) return 72;
    if (!GetNumberFormatEx(L"de-DE",0,L"-1234567.891",NULL,wide,160) || wcscmp(wide,L"-1.234.567,89")) return 73;
    // One character becomes one character, whatever its language says.
    if (LCMapStringEx(L"de-DE",0x200,L"stra\u00dfe",-1,wide,160,0,0,0) != 7 || wcscmp(wide,L"STRA\u00dfE")) return 74;
    if (LCMapStringEx(L"tr-TR",0x200,L"i",-1,wide,160,0,0,0) != 2 || wide[0] != 'I' ||
        LCMapStringEx(L"tr-TR",0x1000200,L"i",-1,wide,160,0,0,0) != 2 || wide[0] != 0x130) return 75;
    if (LCMapStringEx(L"ja-JP",0x100000,L"\u30ab\u30fc",-1,wide,160,0,0,0) != 3 || wcscmp(wide,L"\u304b\u30fc")) return 76;
    if (FoldStringW(0x80,L"\u0967\xd835\xdfcf",-1,wide,160) != 3 || wcscmp(wide,L"11") ||
        FoldStringW(0x2000,L"\ufb01\u00c6",-1,wide,160) != 5 || wcscmp(wide,L"fiAE")) return 77;
    return 0;
}

int main(void) {
    DateTime leap = {2024,2,6,29,13,4,7,987}; // Incorrect weekday must be recomputed.
    if (GetDateFormatW(0x400,0,&leap,NULL,NULL,0) != 10) return 21;
    if (GetDateFormatW(0x400,0,&leap,NULL,wide,10) != 10 || wcscmp(wide,L"2/29/2024")) return 22;
    if (GetDateFormatW(0x400,0,&leap,NULL,wide,9) || GetLastError() != 122 ||
        wcscmp(wide,L"2/29/2024")) return 23;
    const char* long_date = "Thursday, February 29, 2024";
    if (GetDateFormatA(0x409,2,&leap,NULL,narrow,160) != (int)strlen(long_date)+1 ||
        strcmp(narrow,long_date)) return 24;
    const WCHAR* date = L"Thu 2024-02-29 π '24";
    if (GetDateFormatEx(L"en-US",0,&leap,L"ddd yyyy-MM-dd 'π' ''''yy",wide,160,NULL) !=
        (int)wcslen(date)+1 || wcscmp(wide,date)) return 25;
    printf("date=%ls\n",wide);
    if (!GetDateFormatW(0x800,8,&leap,NULL,wide,160) || wcscmp(wide,L"February 2024")) return 26;
    if (!GetDateFormatW(0x409,128,&leap,NULL,wide,160) || wcscmp(wide,L"February 29")) return 27;
    if (GetDateFormatW(0x409,3,&leap,NULL,wide,160) || GetLastError() != 1004) return 28;
    if (GetDateFormatEx(NULL,0,&leap,NULL,wide,160,L"reserved") || GetLastError() != 87) return 29;
    leap.year = 1900;
    if (GetDateFormatW(0x409,0,&leap,NULL,wide,160) || GetLastError() != 87) return 30;
    leap.year = 2000;
    leap.hour = 24;
    if (!GetDateFormatW(0x409,0,&leap,L"dddd",wide,160) || wcscmp(wide,L"Tuesday")) return 31;
    if (GetTimeFormatW(0x409,0,&leap,NULL,wide,160) || GetLastError() != 87) return 32;
    leap.hour = 13;
    leap.year = leap.month = leap.day = 0; // Time APIs must ignore all date fields.
    if (GetTimeFormatA(0x400,0,&leap,NULL,narrow,160) != 11 || strcmp(narrow,"1:04:07 PM")) return 33;
    if (GetTimeFormatW(0x800,2|4|8,&leap,NULL,wide,160) != 6 || wcscmp(wide,L"13:04")) return 34;
    if (GetTimeFormatW(0x409,1,&leap,NULL,wide,160) != 5 || wcscmp(wide,L"1 PM")) return 35;
    const WCHAR* time = L"01:04:07 o'clock PM (13)";
    if (GetTimeFormatEx(NULL,0,&leap,L"hh:mm:ss 'o''clock' tt (HH)",wide,160) !=
        (int)wcslen(time)+1 || wcscmp(wide,time)) return 36;
    printf("time=%ls\n",wide);
    leap.hour = 0;
    if (!GetTimeFormatW(0x409,0,&leap,L"h tt",wide,160) || wcscmp(wide,L"12 AM")) return 37;
    leap.hour = 12;
    if (!GetTimeFormatA(0x409,0,&leap,"h t",narrow,160) || strcmp(narrow,"12 P")) return 38;
    if (!GetTimeFormatW(0x400,0,NULL,NULL,NULL,0) || !GetDateFormatW(0x400,0,NULL,NULL,NULL,0)) return 39;
    if (GetLocaleInfoA(0x409,0x1f,narrow,160) != 9 || strcmp(narrow,"M/d/yyyy")) return 40;
    if (!GetLocaleInfoEx(L"EN-us",0x1003,wide,160) || wcscmp(wide,L"h:mm:ss tt")) return 41;
    DWORD number = 0;
    if (GetLocaleInfoW(0x400,0x20001004,(WCHAR*)&number,2) != 2 || number != 65001) return 42;
    if (GetLocaleInfoW(0x400,0x20001004,(WCHAR*)&number,1) || GetLastError() != 122) return 43;
    if (GetUserDefaultLCID() != 0x409 || GetUserDefaultLocaleName(wide,160) != 6 ||
        wcscmp(wide,L"en-US") || LocaleNameToLCID(wide,0) != 0x409 || !IsValidLocaleName(wide)) return 44;
    if (LCIDToLocaleName(0x409,wide,160,0) != 6 || wcscmp(wide,L"en-US")) return 45;
    if (GetDateFormatEx(L"invalid!",0,NULL,NULL,wide,160,NULL) || GetLastError() != 87) return 46;
    if (GetTimeFormatW(0x409,0,&leap,NULL,wide,-1) || GetLastError() != 87) return 47;
    if (LCMapStringW(0x409,0x100,L"AbCΠ",-1,NULL,0)!=5 ||
        LCMapStringW(0x409,0x100,L"AbCΠ",-1,wide,160)!=5 || wcscmp(wide,L"abcπ")) return 48;
    if (LCMapStringEx(L"en-US",0x200,wide,-1,wide,160,0,0,0)!=5 || wcscmp(wide,L"ABCΠ")) return 49;
    if (LCMapStringW(0x400,0x200,L"c\0D",3,wide,2) || GetLastError()!=122 || wcscmp(wide,L"ABCΠ")) return 50;
    if (LCMapStringEx(NULL,0x100,L"C\0D",3,wide,3,0,0,0)!=3 ||
        wide[0]!='c' || wide[1]!=0 || wide[2]!='d' || wide[3]!=L'Π') return 51;
    if (LCMapStringA(0x400,0x200,"abc",-1,narrow,4)!=4 || strcmp(narrow,"ABC")) return 52;
    if (LCMapStringW(0x409,0x800,L"\x4241",1,wide,160)!=1 || wide[0]!=0x4142) return 53;
    if (LCMapStringW(0x409,0x200000,L"かな",-1,wide,160)!=3 || wcscmp(wide,L"カナ")) return 54;
    if (CompareStringA(0x409,1,"Alpha",-1,"aLPHa",5)!=2 ||
        CompareStringW(0x409,0,L"alpha",-1,L"beta",-1)!=1 ||
        CompareStringEx(L"en-US",3,L"résumé",-1,L"RESUME",-1,0,0,0)!=2) return 55;
    if (CompareStringEx(NULL,8,L"file10",-1,L"file2",-1,0,0,0)!=3 ||
        CompareStringW(0x409,4,L"A-+B",-1,L"AB",-1)!=2) return 56;
    if (LCMapStringW(0x409,0x300000,L"abc",-1,wide,160) || GetLastError()!=1004 ||
        LCMapStringW(0x409,0x200,L"abc",0,wide,160) || GetLastError()!=87 ||
        CompareStringEx(NULL,0,L"",0,L"",0,0,(void*)1,0) || GetLastError()!=87) return 57;
    printf("locale=en-US ACP=%lu\n",number);
    int code = sorting();
    if (code) return code;
    if ((code = languages())) return code;
    printf("sorting and languages agree\n");
    return 0;
}
