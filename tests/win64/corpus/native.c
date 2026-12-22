#include "compat.h"
typedef struct { DWORD status; uintptr_t info; } Io;
typedef DWORD (*StatusToError)(DWORD);
typedef DWORD (*Process)(HANDLE,DWORD,void*,DWORD,DWORD*);
typedef DWORD (*System)(DWORD,void*,DWORD,DWORD*);
typedef DWORD (*FileCall)(HANDLE,Io*,void*,DWORD,DWORD);
typedef DWORD (*DirCall)(HANDLE,HANDLE,void*,void*,Io*,void*,DWORD,DWORD,BOOLEAN,void*,BOOLEAN);
typedef DWORD (*Control)(HANDLE,HANDLE,void*,void*,Io*,DWORD,void*,DWORD,void*,DWORD);

int main(void) {
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    StatusToError to_error = (StatusToError)GetProcAddress(nt,"RtlNtStatusToDosError");
    Process process = (Process)GetProcAddress(nt,"NtQueryInformationProcess");
    System system = (System)GetProcAddress(nt,"NtQuerySystemInformation");
    FileCall query = (FileCall)GetProcAddress(nt,"NtQueryInformationFile");
    FileCall update = (FileCall)GetProcAddress(nt,"NtSetInformationFile");
    FileCall volume = (FileCall)GetProcAddress(nt,"NtQueryVolumeInformationFile");
    DirCall list = (DirCall)GetProcAddress(nt,"NtQueryDirectoryFile");
    Control control = (Control)GetProcAddress(nt,"NtDeviceIoControlFile");
    if (!to_error || !process || !system || !query || !update || !volume || !list || !control) return 21;
    if (to_error(0xc0000008) != 6 || to_error(0xc0000034) != 2 || to_error(0xc0000022) != 5 ||
        to_error(0xc0070042) != 66 || to_error(0xdea00000) != 317) return 22;
    uintptr_t buf[32];
    DWORD size = 0;
    if (process(GetCurrentProcess(),0,buf,4,&size) != 0xc0000004 || size != 48) return 23;
    if (process(GetCurrentProcess(),0,buf,size,&size) || !buf[1] || !buf[2] ||
        buf[4] != GetCurrentProcessId()) return 24;
    if (system(0,buf,64,&size) || size != 64 || ((DWORD*)buf)[2] != 4096 ||
        ((BYTE*)buf)[56] != 8 || buf[6] != 0xff) return 25;
    if (!CreateDirectoryA("nt",NULL)) return 26;
    HANDLE file = CreateFileA("nt\\alpha",GENERIC_READ | GENERIC_WRITE,3,NULL,CREATE_ALWAYS,0,NULL);
    DWORD done;
    if (file == INVALID_HANDLE_VALUE || !WriteFile(file,"hello",5,&done,NULL) || done != 5) return 27;
    Io io;
    if (query(file,&io,buf,24,5) || io.status || io.info != 24 || buf[1] != 5 || ((DWORD*)buf)[4] != 1) return 28;
    if (query(file,&io,buf,8,14) || buf[0] != 5) return 29;
    buf[0] = 2;
    if (update(file,&io,buf,8,14) || query(file,&io,buf,8,14) || buf[0] != 2) return 30;
    if (query(file,&io,buf,7,14) != 0xc0000004 || query(file,&io,buf,8,14) || buf[0] != 2) return 31;
    if (query(file,&io,buf,4,8) || io.info != 4 || ((DWORD*)buf)[0] != 0x12019f) return 39;
    if (query(file,&io,buf,4,16) || io.info != 4 || ((DWORD*)buf)[0] != 0x20) return 40;
    buf[13] = 0x1122334455667788;
    if (query(file,&io,buf,103,18) != 0xc0000004 || io.info) return 41;
    if (query(file,&io,buf,104,18) != 0x80000005 || io.info != 104 || io.status != 0x80000005 ||
        buf[6] != 5 || ((DWORD*)buf)[14] != 1 || ((BYTE*)buf)[61] || !buf[8] ||
        ((DWORD*)buf)[19] != 0x12019f || buf[10] != 2 || ((DWORD*)buf)[22] != 0x20 ||
        ((DWORD*)buf)[24] != 18 || memcmp((BYTE*)buf+100,L"\\n",4) ||
        buf[13] != 0x1122334455667788) return 42;
    if (query(file,&io,buf,sizeof buf,18) || io.status || io.info != 118 ||
        memcmp((BYTE*)buf+100,L"\\nt\\alpha",18)) return 43;
    buf[3] = 123;
    if (volume(file,&io,buf,23,1) != 0xc0000004 || io.info ||
        volume(file,&io,buf,24,1) != 0x80000005 || io.info != 24 || buf[3] != 123 ||
        ((DWORD*)buf)[2] != 0x54524e53 || ((DWORD*)buf)[3] != 18 ||
        memcmp((BYTE*)buf+18,L"Tra",6)) return 44;
    if (volume(file,&io,buf,sizeof buf,1) || io.info != 36 ||
        memcmp((BYTE*)buf+18,L"Transmute",18)) return 45;
    if (volume(file,&io,buf,24,3) || io.info != 24 || !buf[0] || buf[0] < buf[1] ||
        !((DWORD*)buf)[4] || !((DWORD*)buf)[5]) return 32;
    if (control(file,NULL,NULL,NULL,&io,0xff,NULL,0,NULL,0) != 0xc0000010) return 33;
    if (!CloseHandle(file) || query(file,&io,buf,8,14) != 0xc0000008) return 34;
    HANDLE dir = CreateFileA("nt",GENERIC_READ,3,NULL,OPEN_EXISTING,0x02000000,NULL);
    if (dir == INVALID_HANDLE_VALUE || list(dir,NULL,NULL,NULL,&io,buf,sizeof buf,12,TRUE,NULL,TRUE)) return 35;
    // A directory lists itself and its parent first.
    if (io.info < 14 || ((DWORD*)buf)[2] != 2 || memcmp((BYTE*)buf+12,L".",2)) return 36;
    if (list(dir,NULL,NULL,NULL,&io,buf,sizeof buf,12,TRUE,NULL,FALSE) ||
        ((DWORD*)buf)[2] != 4 || memcmp((BYTE*)buf+12,L"..",4)) return 47;
    if (list(dir,NULL,NULL,NULL,&io,buf,sizeof buf,12,TRUE,NULL,FALSE)) return 48;
    if (io.info < 22 || ((DWORD*)buf)[2] != 10 || memcmp((BYTE*)buf+12,L"alpha",10)) return 49;
    if (list(dir,NULL,NULL,NULL,&io,buf,sizeof buf,12,TRUE,NULL,FALSE) != 0x80000006) return 37;
    if (!CloseHandle(dir) || !DeleteFileA("nt\\alpha") || !RemoveDirectoryA("nt")) return 38;
    printf("NT process=1 cpu=8 page=4096 file=5 seek=2 entry=alpha\n");
    return 0;
}
