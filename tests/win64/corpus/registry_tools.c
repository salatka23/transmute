// reg.exe and regedit.exe, started by name as scripts and installers do.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define A(name) ((Function)GetProcAddress(advapi,#name))
#define USER ((Va)(int)0x80000001) // HKEY_CURRENT_USER
typedef struct { DWORD cb; Va text[3]; DWORD numbers[8]; short show, reserved; Va more, std[3]; } Startup;
typedef struct { HANDLE process, thread; DWORD pid, tid; } Child;
static HMODULE kernel, advapi;

static int run(const char* command) {
    static char line[512];
    static Startup startup = {sizeof startup};
    Child child;
    DWORD code = 999;
    ((Function)GetProcAddress(GetModuleHandleA("msvcrt.dll"),"strcpy"))(line,command);
    if (!(int)K(CreateProcessA)((Va)0,line,(Va)0,(Va)0,(Va)1,(Va)0,(Va)0,(Va)0,&startup,&child)) return -(int)GetLastError();
    WaitForSingleObject(child.process,20000);
    K(GetExitCodeProcess)(child.process,&code);
    CloseHandle(child.process);
    CloseHandle(child.thread);
    return (int)code;
}
static void show(const char* name) {
    char data[64];
    DWORD type = 0, size = sizeof data;
    Va key = 0;
    int error = (int)A(RegOpenKeyExA)(USER,"Software\\Tools",(Va)0,0x20019ull,&key);
    if (!error) error = (int)A(RegQueryValueExA)(key,name,(Va)0,&type,data,&size);
    if (key) A(RegCloseKey)(key);
    if (error) printf("%s: error %d\n",name,error);
    else if (type == 4) printf("%s: number %lu\n",name,*(DWORD*)data);
    else printf("%s: type %lu, %s\n",name,type,data);
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    advapi = LoadLibraryA("advapi32.dll");
    printf("add: %d\n",run("reg add HKCU\\Software\\Tools /v text /d \"two words\" /f"));
    printf("add: %d\n",run("reg.exe add HKCU\\Software\\Tools /v number /t REG_DWORD /d 0x20 /f"));
    show("text");
    show("number");
    printf("export: %d\n",run("reg export HKCU\\Software\\Tools C:\\tools.reg /y"));
    printf("delete: %d\n",run("reg delete HKCU\\Software\\Tools /f"));
    show("text");
    printf("missing: %d\n",run("reg delete HKCU\\Software\\Tools\\None /f"));
    printf("import: %d\n",run("regedit /s C:\\tools.reg"));
    show("text");
    show("number");
    printf("copy: %d\n",run("reg copy HKCU\\Software\\Tools HKCU\\Software\\Tools\\Copy /f"));
    printf("query: %d\n",run("reg query HKCU\\Software\\Tools\\Copy /v number"));
    printf("no program: %d\n",run("no-such-program /s"));
    return 0;
}
