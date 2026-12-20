#include "compat.h"
#include "exceptions.h"

API int wsprintfA(char*,const char*,...);
API int wsprintfW(WCHAR*,const WCHAR*,...);
API int wvsprintfA(char*,const char*,va_list);
API int wvsprintfW(WCHAR*,const WCHAR*,va_list);

static int wide_va(WCHAR* dst, const WCHAR* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int chars = wvsprintfW(dst, fmt, ap);
    va_end(ap);
    return chars;
}
static int narrow_va(char* dst, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int chars = wvsprintfA(dst, fmt, ap);
    va_end(ap);
    return chars;
}

static WCHAR wide[520];
static char narrow[1030];

int main(void) {
    const WCHAR* answer = L"Тест |π🚀  | Ω A abc -00042 4000000000 0X00AB %";
    int count = wsprintfW(wide,L"Тест |%-5s| %c %C %S %06d %lu %#06X %%",L"π🚀",L'Ω','A',"abc",-42,4000000000ul,171);
    if (count != (int)wcslen(answer) || wcscmp(wide, answer)) return 21;
    answer = L"中文/é/水/0000000000ABCDEF/123456789abcdef0/65535/-7";
    count = wide_va(wide,L"%ls/%hs/%ws/%p/%Ix/%hu/%hd", L"中文","é",L"水",
                    (void*)0xabcdef,0x123456789abcdef0ull,0x1ffff,65529);
    if (count != (int)wcslen(answer) || wcscmp(wide, answer)) return 22;
    const char* ansi = "λ:π:abc:123456789012345:00005";
    count = narrow_va(narrow,"%S:%lc:%hs:%I64u:%.5d",L"λ",L'π',"abc",123456789012345ull,5);
    if (count != (int)strlen(ansi) || strcmp(narrow,ansi)) return 23;
    if (wsprintfA(narrow,"%s-%#x-%c","a",7,'X') != 7 || strcmp(narrow,"a-0x7-X")) return 24;
    if (wsprintfW(wide,L"%q=%d",4) != 3 || wcscmp(wide,L"q=4")) return 25;

    WCHAR* page = VirtualAlloc(NULL,8192,MEM_COMMIT | MEM_RESERVE,PAGE_READWRITE);
    DWORD old;
    if (!page || !VirtualProtect(page+2048,4096,PAGE_NOACCESS,&old)) return 26;
    page[2046] = L'中'; page[2047] = L'文';
    if (wsprintfW(wide,L"%.2s",page+2046) != 2 || wcscmp(wide,L"中文")) return 27;
    if (wsprintfW(wide,L"%s",page+2046) || GetLastError() != 998 || wcscmp(wide,L"中文")) return 28;
    if (wsprintfW(page+2046,L"abc") || GetLastError() != 998 ||
        page[2046] != L'中' || page[2047] != L'文') return 29;
    if (wvsprintfW(wide,L"%d",(va_list)(page+2046)) || GetLastError() != 998) return 30;
    if (!VirtualFree(page,0,MEM_RELEASE)) return 31;
    wide[512] = 123;
    if (wsprintfW(wide,L"%0511d",1) != 511 || wide[510] != L'1' || wide[511] || wide[512] != 123) return 32;
    if (wsprintfW(wide,L"%0512d",2) || GetLastError() != 122 || wide[510] != L'1' || wide[512] != 123) return 33;
    if (wsprintfA(narrow,"%1023u",9) != 1023 || narrow[1022] != '9' || narrow[1023]) return 34;
    if (wsprintfA(narrow,"%1024u",0) || GetLastError() != 122 || narrow[1022] != '9') return 35;
    if (wsprintfW(wide,L"%s %08X %p",L"π🚀",255,(void*)0x1234) != 29) return 36;
    printf("wsprintfW=%ls\n",wide);
    return 0;
}
