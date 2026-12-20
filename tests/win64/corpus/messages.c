#include "compat.h"
API HANDLE LocalFree(void*);
API DWORD FormatMessageA(DWORD,const char*,DWORD,DWORD,void*,DWORD,void*);
API DWORD FormatMessageW(DWORD,const WCHAR*,DWORD,DWORD,void*,DWORD,void*);

static WCHAR wide[128];
static char narrow[128];
static DWORD from_va(const WCHAR* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    DWORD result = FormatMessageW(0x400,fmt,0,0,wide,128,&ap);
    va_end(ap);
    return result;
}
int main(void) {
    char* allocated = NULL;
    DWORD size = FormatMessageA(0x1300,NULL,127,0x400,&allocated,0,NULL);
    if (!size || !allocated || size != strlen(allocated) || size < 4 ||
        memcmp(allocated+size-2,"\r\n",2) || LocalFree(allocated)) return 21;
    uintptr_t args[] = {(uintptr_t)"alpha", 42, (uintptr_t)"omega"};
    size = FormatMessageA(0x2400,"%3 %1 %2!08X! %% %n%0end",0,0,narrow,128,args);
    if (size != strlen("omega alpha 0000002A % \r\n") || strcmp(narrow,"omega alpha 0000002A % \r\n")) return 22;
    size = from_va(L"%2!ld! '%1' %3!04x!",L"π🚀",-4L,42);
    if (size != wcslen(L"-4 'π🚀' 002a") || wcscmp(wide,L"-4 'π🚀' 002a")) return 23;
    printf("message=%ls\n",wide);
    if (FormatMessageW(0x600,L"value %1",0,0,wide,3,NULL) || GetLastError() != 122 ||
        wcscmp(wide,L"-4 'π🚀' 002a")) return 24;
    if (FormatMessageW(0x600,L"value %1",0,0,wide,128,NULL) != 8 || wcscmp(wide,L"value %1")) return 25;
    if (FormatMessageA(0x1000,NULL,0xdeadbeef,0,narrow,128,NULL) || GetLastError() != 317) return 26;
    if (FormatMessageA(0x1400,"bad",0,0,narrow,128,NULL) || GetLastError() != 87) return 27;
    if (FormatMessageA(0x400,"%1",0,0,narrow,128,NULL) || GetLastError() != 87) return 28;
    return 0;
}
