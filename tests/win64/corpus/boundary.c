// Independent checks for Windows varargs/LLP64 and CRT error paths. A child
// loaded through an inherited descriptor then imports an adjacent x64 DLL.
#include "compat.h"
#include "exceptions.h"

struct Process { HANDLE process, thread; DWORD pid, tid; };
API BOOL CreateProcessW(const WCHAR*,WCHAR*,void*,void*,BOOL,DWORD,void*,const WCHAR*,void*,struct Process*);
API BOOL GetExitCodeProcess(HANDLE,DWORD*);
static DWORD startup[26] = {104};

int main(void) {
    char text[96];
    if (snprintf(text,sizeof text,"%ld %lld %#06x %+.2f",-9L,-9223372036854775807LL-1,31,2.5) != 36 ||
        strcmp(text,"-9 -9223372036854775808 0x001f +2.50")) return 21;
    if (snprintf(text,5,"%*.*s",-7,5,"abcdef") != 7 || strcmp(text,"abcd")) return 22;
    if (snprintf(NULL,0,"%hhd %hu",255,65538) != 5) return 23; // msvcrt.dll reads hh as h
    char* page = VirtualAlloc(NULL,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    DWORD old;
    if (!page || !VirtualProtect(page+4096,4096,PAGE_NOACCESS,&old)) return 24;
    memcpy(page+4092,"tail",4);
    if (snprintf(text,sizeof text,"%.4s",page+4092) != 4 || strcmp(text,"tail")) return 25;
    if (!VirtualFree(page,0,MEM_RELEASE)) return 26;
    if (fopen("..\\none\\escape","wb") || errno != 2) return 27;
    if (fopen("invalid","bad") || errno != 22) return 28;
    if (_close(-1) != -1 || errno != 9) return 29;
    FILE* file = fopen("append.txt","w");
    if (!file || fputs("a\n",file) < 0 || fclose(file)) return 30;
    file = fopen("append.txt","a+");
    if (!file || fseek(file,0,SEEK_SET) || fputs("b\n",file) < 0 || fclose(file)) return 31;
    file = fopen("append.txt","rb");
    if (!file || fread(text,2,4,file) != 3 || memcmp(text,"a\r\nb\r\n",6) || !feof(file)) return 32;
    if (fseek(file,0,SEEK_SET) || feof(file) || fclose(file) || remove("append.txt")) return 33;
    struct Process child;
    if (!CreateProcessW(L"C:\\Kid\\guest.exe",NULL,NULL,NULL,FALSE,0,NULL,NULL,startup,&child)) return 34;
    if (WaitForSingleObject(child.process,10000) != 0) return 35;
    DWORD code;
    if (!GetExitCodeProcess(child.process,&code)) return 36;
    CloseHandle(child.process);
    CloseHandle(child.thread);
    return code ? 37 : 0;
}
