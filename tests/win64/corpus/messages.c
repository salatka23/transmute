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
        wcscmp(wide,L"va")) return 24; // the wide function cuts the text off
    if (FormatMessageW(0x600,L"value %1",0,0,wide,128,NULL) != 8 || wcscmp(wide,L"value %1")) return 25;
    if (FormatMessageA(0x1000,NULL,0xdeadbeef,0,narrow,128,NULL) || GetLastError() != 317) return 26;
    if (FormatMessageA(0x1400,"good",0,0,narrow,128,NULL) != 4 || strcmp(narrow,"good")) return 27; // a string comes first
    if (FormatMessageA(0x400,"%1",0,0,narrow,128,NULL) || GetLastError() != 87) return 28;
    // Errors of windows, sockets and COM, and an HRESULT made of a Win32 error
    static const DWORD codes[] = {1400,1407,1722,10061,12029,0x80004002,0x80040154,0x800706ba};
    for (int i = 0; i < 8; ++i)
        if (FormatMessageA(0x1200,NULL,codes[i],0,narrow,128,NULL) < 10) return 29;
    if (FormatMessageA(0x1200,NULL,1722,0,narrow,128,NULL) != FormatMessageW(0x1200,NULL,0x800706ba,0,wide,128,NULL)) return 30;
    if (FormatMessageA(0x1000,NULL,193,0,narrow,128,NULL) || GetLastError() != 87) return 31; // names a file
    // Wrapped lines, line ends and an empty result
    if (FormatMessageA(0x400|12,"one two\nthree%nfour   fivesixseven",0,0,narrow,128,NULL) != 36 ||
        strcmp(narrow,"one two\r\nthree\r\nfour\r\nfivesixseven\r\n")) return 32;
    if (FormatMessageA(0x600,"%0none",0,0,narrow,128,NULL) || GetLastError() != 235) return 33;
    // A width from the arguments, and the argument list left where it ended
    uintptr_t numbers[] = {5,3,1}, *list = numbers;
    if (FormatMessageA(0x400,"%1!*.*u!",0,0,narrow,128,&list) != 5 || strcmp(narrow,"  001") || list != numbers+3) return 34;
    return 0;
}
