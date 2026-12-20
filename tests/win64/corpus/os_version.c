#include "compat.h"
typedef struct {
    DWORD size, major, minor, build, platform;
    WCHAR service_name[128];
    WCHAR sp_major, sp_minor, suite;
    BYTE product, reserved;
} VersionW;
typedef ULONGLONG (*SetMask)(ULONGLONG, DWORD, BYTE);
typedef BOOL (*Verify)(void*,DWORD,ULONGLONG);

int main(void) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    SetMask set = (SetMask)GetProcAddress(kernel,"VerSetConditionMask");
    Verify verify = (Verify)GetProcAddress(kernel,"VerifyVersionInfoW");
    Verify ansi = (Verify)GetProcAddress(kernel,"VerifyVersionInfoA");
    if (!set || !verify || !ansi) return 21;
    ULONGLONG mask = set(set(set(set(0,2,3),1,3),32,3),16,3);
    if (mask != 0x1b01b) return 22;
    VersionW v = {sizeof(v),6,3,0,2,{0},3,7,0,1,0};
    if (!verify(&v,51,mask)) return 23; // 10.0.0.0 >= 6.3.3.7
    v.major = 10;
    if (verify(&v,51,mask) || GetLastError() != 1150) return 24;
    v.minor = v.sp_major = v.sp_minor = 0;
    if (!verify(&v,51,mask)) return 25;
    if (verify(&v,2,set(0,2,2)) || GetLastError() != 1150) return 26;
    v.build = 19045;
    if (!verify(&v,4,set(0,4,1)) || !verify(&v,12,set(set(0,4,5),8,1))) return 27;
    if (!verify(&v,128,set(0,128,1)) || !verify(&v,64,set(0,64,6))) return 28;
    v.suite = 0x200;
    if (verify(&v,64,set(0,64,7)) || GetLastError() != 1150) return 29;
    if (verify(&v,0,0) || GetLastError() != 87 || verify(&v,1,0) || GetLastError() != 87) return 30;
    v.size = 156;
    if (verify(&v,51,mask) || GetLastError() != 87) return 31;
    v.major = 11;
    if (!ansi(&v,2,set(0,2,4)) || ansi(&v,2,set(0,2,1)) || GetLastError() != 1150) return 32;
    printf("guest=10.0.19045 product=1 hierarchical=ok\n");
    return 0;
}
