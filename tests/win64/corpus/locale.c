#include "compat.h"
#include "exceptions.h"

typedef struct { unsigned short year, month, weekday, day, hour, minute, second, millis; } DateTime;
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
    printf("locale=en-US ACP=%lu\n",number);
    return 0;
}
