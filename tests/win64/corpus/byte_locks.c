#include "compat.h"
API BOOL LockFile(HANDLE,DWORD,DWORD,DWORD,DWORD);
API BOOL UnlockFile(HANDLE,DWORD,DWORD,DWORD,DWORD);
API BOOL LockFileEx(HANDLE,DWORD,DWORD,DWORD,DWORD,OVERLAPPED*);
API BOOL UnlockFileEx(HANDLE,DWORD,DWORD,DWORD,OVERLAPPED*);

int main(void) {
    HANDLE a = CreateFileA("locks.bin",GENERIC_READ | GENERIC_WRITE,7,NULL,CREATE_ALWAYS,0,NULL);
    HANDLE b = CreateFileA("locks.bin",GENERIC_READ | GENERIC_WRITE,7,NULL,OPEN_EXISTING,0,NULL);
    HANDLE c = CreateFileA("locks.bin",GENERIC_READ,7,NULL,OPEN_EXISTING,0,NULL);
    DWORD done;
    if (a == INVALID_HANDLE_VALUE || b == INVALID_HANDLE_VALUE || c == INVALID_HANDLE_VALUE ||
        !WriteFile(a,"abcdefgh",8,&done,NULL) || done != 8) return 21;

    OVERLAPPED range = {0};
    range.Offset = 2;
    if (!LockFile(a,2,0,4,0) || LockFile(a,3,0,1,0) || GetLastError() != 33 ||
        LockFileEx(b,1,0,2,0,&range) || GetLastError() != 33) return 22;
    char data[8];
    if (ReadFile(b,data,8,&done,NULL) || GetLastError() != 33 || done ||
        WriteFile(b,"bad!",4,&done,NULL) || GetLastError() != 33 || done) return 23;
    if (!ReadFile(a,data,4,&done,&range) || done != 4 || memcmp(data,"cdef",4)) return 24;
    if (!LockFileEx(a,1,0,4,0,&range) || WriteFile(a,"bad!",4,&done,&range) ||
        GetLastError() != 33 || done) return 25;

    // A mapped view is deliberately outside byte-range locking.
    HANDLE section = CreateFileMappingA(b,NULL,4,0,0,NULL);
    BYTE* alias = MapViewOfFile(section,2,0,0,0);
    if (!section || !alias || alias[3] != 'd') return 26;
    alias[3] = 'D';
    if (!UnmapViewOfFile(alias) || !CloseHandle(section)) return 27;
    // The exclusive lock is released first. The remaining shared lock
    // permits reads from any descriptor but still denies all writes.
    if (!UnlockFileEx(a,0,4,0,&range) || !ReadFile(b,data,4,&done,&range) ||
        memcmp(data,"cDef",4) || WriteFile(a,"ABCD",4,&done,&range) || GetLastError() != 33) return 28;
    if (!LockFileEx(c,1,0,4,0,&range) || !UnlockFile(a,2,0,4,0) ||
        LockFile(b,2,0,4,0) || GetLastError() != 33 || !UnlockFileEx(c,0,4,0,&range)) return 29;
    if (!LockFile(c,0,0,2,0) || !LockFile(c,2,0,2,0) ||
        UnlockFile(c,0,0,4,0) || GetLastError() != 158 || !UnlockFile(c,0,0,2,0) ||
        !UnlockFile(c,2,0,2,0)) return 30;

    // Lock beyond EOF and above 4 GiB without growing the file.
    LARGE_INTEGER size;
    range.Offset = 0xfffffffe;
    range.OffsetHigh = 1;
    if (!LockFileEx(c,3,0,6,0,&range) || LockFile(a,0,2,1,0) || GetLastError() != 33 ||
        !GetFileSizeEx(a,&size) || size.QuadPart != 8 || !CloseHandle(b) ||
        LockFile(a,0,2,1,0) || GetLastError() != 33 || !CloseHandle(c) ||
        !LockFile(a,0,2,1,0) || !UnlockFile(a,0,2,1,0)) return 31;
    if (LockFileEx(a,4,0,1,0,&range) || GetLastError() != 87 ||
        LockFileEx(a,1,1,1,0,&range) || GetLastError() != 87 ||
        LockFileEx(a,1,0,1,0,NULL) || GetLastError() != 87 ||
        UnlockFileEx(a,1,1,0,&range) || GetLastError() != 87) return 32;
    if (!CloseHandle(a) || LockFile(a,0,0,1,0) || GetLastError() != 6 ||
        !DeleteFileA("locks.bin")) return 33;
    printf("locks shared=read exclusive=owner view=cDef exact=158 high=2\n");
    return 0;
}
