#include "compat.h"
API BOOL MoveFileExA(const char*,const char*,DWORD);
API BOOL MoveFileExW(const WCHAR*,const WCHAR*,DWORD);
API LONG RegGetValueW(HANDLE,const WCHAR*,const WCHAR*,DWORD,DWORD*,void*,DWORD*);

static int registered(int present) {
    WCHAR list[512];
    DWORD size = sizeof list, type = 0;
    LONG status = RegGetValueW((HANDLE)0x80000002,L"SYSTEM\\CurrentControlSet\\Control\\Session Manager",
        L"PendingFileRenameOperations",0x20,&type,list,&size);
    if (!present) return status == 2 ? 0 : 31;
    if (status || type != 7 || size < 12 || size > sizeof list || (size & 1)) return 32;
    // Count complete, ordered source/destination pairs, including the empty
    // destinations for file and directory deletions.
    unsigned n = size / sizeof(WCHAR), at = 0, pairs = 0, deletes = 0;
    while (at < n && list[at]) {
        ++pairs;
        while (at < n && list[at]) ++at;
        if (++at >= n) return 33;
        if (!list[at]) ++deletes;
        while (at < n && list[at]) ++at;
        if (++at > n) return 34;
    }
    return pairs == 5 && deletes == 3 && at + 1 == n ? 0 : 35;
}

int main(DWORD phase) {
    if (!phase) {
        if (!MoveFileExW(L"pending.bin",L"重命名 Ω.bin",4)) return 21;
        if (!MoveFileExA("replace.dat","present.dat",5)) return 22;
        if (!MoveFileExW(L"helper\\Uninst.exe",NULL,4) || !MoveFileExA("helper",NULL,12)) return 23;
        if (!MoveFileExA("missing.bin",NULL,4)) return 24;
        if (MoveFileExA("pending.bin","bad.bin",6) || GetLastError() != 87 ||
            MoveFileExW(L"C:\\..\\outside",NULL,4) || GetLastError() != 5 ||
            MoveFileExA("C:\\.TRANSMUTE\\registry-v1",NULL,4) || GetLastError() != 5 ||
            MoveFileExA("pending.bin","",4) || GetLastError() != 123) return 25;
    }
    if (phase <= 1) {
        if (GetFileAttributesA("pending.bin") == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA("helper\\Uninst.exe") == INVALID_FILE_ATTRIBUTES) return 26;
        return registered(1);
    }
    if (phase == 2) {
        if (GetFileAttributesA("pending.bin") != INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA("helper") != INVALID_FILE_ATTRIBUTES) return 27;
        return registered(0);
    }
    if (phase == 3) {
        if (!MoveFileExW(L"nonempty",NULL,4) || !MoveFileExA("source","collision",4)) return 28;
        return 0;
    }
    return 29;
}
