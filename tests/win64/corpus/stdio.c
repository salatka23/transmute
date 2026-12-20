#include "compat.h"
typedef BOOL (*Dup)(HANDLE,HANDLE,HANDLE,HANDLE*,DWORD,BOOL,DWORD);
typedef BOOL (*Info)(HANDLE,DWORD*);
typedef BOOL (*Pipe)(HANDLE*,HANDLE*,void*,DWORD);
typedef DWORD (*Type)(HANDLE);
typedef HANDLE (*Standard)(DWORD);
typedef BOOL (*Status)(HANDLE,DWORD*);
typedef BOOL (*SetPipe)(HANDLE,DWORD*,DWORD*,DWORD*);
typedef BOOL (*GetPipe)(HANDLE,DWORD*,DWORD*,DWORD*,DWORD*,void*,DWORD);
typedef DWORD (*Query)(HANDLE,uintptr_t*,void*,DWORD,DWORD);

int main(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    Dup duplicate = (Dup)GetProcAddress(k,"DuplicateHandle");
    Info info = (Info)GetProcAddress(k,"GetHandleInformation");
    Pipe pipe = (Pipe)GetProcAddress(k,"CreatePipe");
    Type type = (Type)GetProcAddress(k,"GetFileType");
    Standard standard = (Standard)GetProcAddress(k,"GetStdHandle");
    Status status = (Status)GetProcAddress(k,"GetExitCodeProcess");
    SetPipe set_pipe = (SetPipe)GetProcAddress(k,"SetNamedPipeHandleState");
    GetPipe get_pipe = (GetPipe)GetProcAddress(k,"GetNamedPipeHandleStateW");
    GetPipe get_pipe_a = (GetPipe)GetProcAddress(k,"GetNamedPipeHandleStateA");
    if (!set_pipe || !get_pipe || !get_pipe_a) return 35;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    Query query = (Query)GetProcAddress(nt,"NtQueryInformationFile");
    Query volume = (Query)GetProcAddress(nt,"NtQueryVolumeInformationFile");
    if (!duplicate || !info || !pipe || !type || !standard || !status || !query || !volume) return 21;
    HANDLE p = GetCurrentProcess(), real, read, write, reader, writer;
    DWORD result;
    if (!duplicate(p,p,p,&real,0,FALSE,2) || !status(real,&result) || result != 259 ||
        WaitForSingleObject(real,0) != 258 || !CloseHandle(real)) return 22;
    if (!pipe(&read,&write,NULL,0) || !duplicate(p,read,p,&reader,0,FALSE,3) ||
        !duplicate(p,write,p,&writer,0,TRUE,2) || reader == read || writer == write) return 23;
    if (CloseHandle(read) || GetLastError() != 6 || !CloseHandle(write) ||
        !info(writer,&result) || result != 1 || type(reader) != 3 || type(writer) != 3) return 24;
    uintptr_t io[2];
    DWORD mode[2];
    if (query(writer,io,mode,4,16) || io[0] || io[1] != 4 || mode[0] != 0x20 ||
        query(reader,io,mode,4,8) || (mode[0] & 3) != 1 ||
        query(writer,io,mode,4,8) || (mode[0] & 3) != 2) return 32;
    if (query(writer,io,mode,8,23) || mode[0] || mode[1] || volume(reader,io,mode,8,4) ||
        mode[0] != 0x11 || mode[1]) return 33;
    if (query(reader,io,mode,3,16) != 0xc0000004 || io[0] != 0xc0000004 || io[1]) return 34;
    HANDLE shadow;
    DWORD flags = 1, instances = 0;
    if (!duplicate(p,reader,p,&shadow,0,FALSE,2) || !set_pipe(shadow,&flags,NULL,NULL) ||
        !get_pipe(reader,&result,&instances,NULL,NULL,NULL,0) || result != 1 || instances != 1 ||
        query(reader,io,mode,8,23) || mode[0] || mode[1] != 1) return 36;
    char empty;
    if (ReadFile(reader,&empty,1,&result,NULL) || GetLastError() != 232 || result) return 37;
    flags = 2;
    if (set_pipe(reader,&flags,NULL,NULL) || GetLastError() != 87 ||
        set_pipe(reader,NULL,&flags,NULL) || GetLastError() != 87 ||
        !get_pipe_a(shadow,&result,NULL,NULL,NULL,NULL,0) || result != 1) return 38;
    flags = 0;
    if (!set_pipe(reader,&flags,NULL,NULL) || !CloseHandle(shadow) ||
        !get_pipe(reader,&result,NULL,NULL,NULL,NULL,0) || result ||
        !set_pipe(writer,&flags,NULL,NULL)) return 39;
    if (!WriteFile(writer,"test",4,&result,NULL) || result != 4 || !CloseHandle(writer)) return 25;
    char data[4];
    if (!ReadFile(reader,data,4,&result,NULL) || result != 4 || memcmp(data,"test",4) ||
        ReadFile(reader,data,1,&result,NULL) || GetLastError() != 109 || !CloseHandle(reader)) return 26;
    HANDLE out = standard((DWORD)-11), alias, copy, denied;
    if (!duplicate(p,out,p,&alias,0,FALSE,2) || !duplicate(p,alias,p,&copy,0,TRUE,3) ||
        type(out) != type(copy) || !info(copy,&result) || result != 1) return 27;
    if (WriteFile(alias,"bad",3,&result,NULL) || GetLastError() != 6) return 28;
    if (!duplicate(p,out,p,&denied,0,FALSE,0) || WriteFile(denied,"bad",3,&result,NULL) ||
        GetLastError() != 5 || set_pipe(denied,&flags,NULL,NULL) || GetLastError() != 5 ||
        !CloseHandle(denied)) return 29;
    if (type(copy) == 3 && !set_pipe(copy,&flags,NULL,NULL)) return 40;
    if (!WriteFile(out,"original ",9,&result,NULL) || result != 9 || !CloseHandle(out) ||
        WriteFile(out,"bad",3,&result,NULL) || GetLastError() != 6) return 30;
    if (!WriteFile(copy,"duplicate pipe=test\n",20,&result,NULL) || result != 20 ||
        !CloseHandle(copy)) return 31;
    return 0;
}
