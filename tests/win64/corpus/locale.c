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

static WCHAR wide[160];
static char narrow[160];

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
    return 0;
}
