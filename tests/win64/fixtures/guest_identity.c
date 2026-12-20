#include "api.h"

IMPORT int GetComputerNameA(char*,u32*);
IMPORT int GetComputerNameW(u16*,u32*);
IMPORT int GetComputerNameExA(int,char*,u32*);
IMPORT int GetComputerNameExW(int,u16*,u32*);
IMPORT u32 GetEnvironmentVariableW(const u16*,u16*,u32);
IMPORT int SetEnvironmentVariableW(const u16*,const u16*);
IMPORT u32 GetFinalPathNameByHandleW(handle,u16*,u32,u32);
IMPORT u32 QueryDosDeviceA(const char*,char*,u32);
IMPORT u32 QueryDosDeviceW(const u16*,u16*,u32);
static int match(const u16* value,const u16* expected) {
    for (;*value && *value==*expected;++value,++expected) {}
    return *value==*expected;
}
static int narrow(const char* value,const u16* expected) {
    for (;*value && *value==*expected;++value,++expected) {}
    return *value==*expected;
}

unsigned entry(void) {
    u16 name[32],wide[128],env[32];
    char bytes[128];
    u32 count=1;
    wide[0]=0x1234;
    if (GetComputerNameW(wide,&count) || GetLastError()!=111 || count!=10 || wide[0]!=0x1234) return 1;
    if (!GetComputerNameW(name,&count) || count!=9 || !match(name,W("TRANSMUTE"))) return 2;
    if (GetEnvironmentVariableW(W("COMPUTERNAME"),env,32)!=9 || !match(name,env)) return 3;
    count=32;
    if (!GetComputerNameA(bytes,&count) || count!=9 || !narrow(bytes,name)) return 4;
    if (!SetEnvironmentVariableW(W("COMPUTERNAME"),W("environment override"))) return 5;
    for (int kind=0;kind<8;++kind) {
        const u16* expected=(kind%4==2) ? W("") : name;
        u32 length=(kind%4==2) ? 0 : 9;
        count=0;
        if (GetComputerNameExW(kind,0,&count) || GetLastError()!=234 || count!=length+1) return 6;
        if (!GetComputerNameExW(kind,wide,&count) || count!=length || !match(wide,expected)) return 7;
        if (GetComputerNameExA(kind,bytes,&count) || GetLastError()!=234 || count!=length+1) return 8;
        if (!GetComputerNameExA(kind,bytes,&count) || count!=length || !narrow(bytes,expected)) return 9;
    }
    count=32;
    if (GetComputerNameExW(8,wide,&count) || GetLastError()!=87) return 10;
    if (QueryDosDeviceW(W("C:"),wide,2) || GetLastError()!=122) return 11;
    const u32 n=QueryDosDeviceW(W("c:"),wide,128);
    if (n<2 || n>=128 || wide[n-1] || wide[n-2] || !match(wide,W("\\Device\\HarddiskVolume1"))) return 12;
    if (QueryDosDeviceA("C:",bytes,n)!=n || !narrow(bytes,wide)) return 13;
    if (QueryDosDeviceA("D:",bytes,128) || GetLastError()!=2) return 14;
    if (QueryDosDeviceW(W("C:\\"),wide,128)) return 15;
    handle file=CreateFileW(W("C:\\owned.txt"),0xc0000000,3,0,2,0,0);
    if (file==(handle)-1) return 16;
    u16 path[128];
    if (!GetFinalPathNameByHandleW(file,path,128,2) || !CloseHandle(file)) return 17;
    for (unsigned i=0;i<n-2;++i) if (wide[i]!=path[i]) return 18;
    if (!match(path+n-2,W("\\owned.txt"))) return 19;
    const u32 all=QueryDosDeviceW(0,wide,128);
    if (all<4 || all>=128 || wide[all-1] || wide[all-2]) return 20;
    unsigned drive=0, null_device=0;
    for (unsigned i=0;i<all && wide[i];++i) {
        drive+=match(wide+i,W("C:"));
        null_device+=match(wide+i,W("NUL"));
        while (i<all && wide[i]) ++i;
    }
    if (drive!=1 || null_device!=1) return 21;
    return PRINT("Guest machine and DOS devices OK\n") ? 0 : 22;
}
