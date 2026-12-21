// Standard handles redirected to host files behave as disk files.
#include "compat.h"

static HMODULE kernel;
#define FN(name,result,...) result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))GetProcAddress(kernel,#name)

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    FN(GetStdHandle,HANDLE,DWORD);
    FN(GetFileType,DWORD,HANDLE);
    FN(GetFileInformationByHandle,BOOL,HANDLE,void*);
    FN(GetFileInformationByHandleEx,BOOL,HANDLE,int,void*,DWORD);
    FN(GetFileSizeEx,BOOL,HANDLE,long long*);
    FN(SetFilePointerEx,BOOL,HANDLE,long long,long long*,DWORD);
    FN(SetEndOfFile,BOOL,HANDLE);
    FN(WriteFile,BOOL,HANDLE,const void*,DWORD,DWORD*,void*);
    FN(DuplicateHandle,BOOL,HANDLE,HANDLE,HANDLE,HANDLE*,DWORD,BOOL,DWORD);
    const HANDLE in = GetStdHandle(-10), out = GetStdHandle(-11), self = (HANDLE)-1;
    DWORD info[13] = {0}, id[6] = {0}, count = 0;
    long long size = -1, position = -1;
    if (GetFileType(in) != 1 || GetFileType(out) != 1) return 1;
    // BY_HANDLE_FILE_INFORMATION: size at 32, links at 40, index at 44.
    if (!GetFileInformationByHandle(in,info) || info[8] || info[9] != 5 || info[10] != 1) return 2;
    if (!GetFileInformationByHandleEx(in,18,id,sizeof id) || !(id[2] | id[3])) return 3;
    if (!GetFileSizeEx(in,&size) || size != 5) return 4;
    if (SetFilePointerEx(in,0,NULL,0) || GetLastError() != 6) return 5; // read ahead by the runner

    if (!WriteFile(out,"hello world",11,&count,NULL) || count != 11) return 6;
    if (!GetFileSizeEx(out,&size) || size != 11) return 7;
    HANDLE copy = NULL;
    if (!DuplicateHandle(self,out,self,&copy,0,FALSE,2)) return 8;
    if (!SetFilePointerEx(copy,0,&position,1) || position != 11) return 9;
    if (!SetFilePointerEx(copy,5,&position,0) || position != 5 || !SetEndOfFile(copy)) return 10;
    if (!WriteFile(out,"!\n",2,&count,NULL) || !GetFileInformationByHandle(copy,info) || info[9] != 7) return 11;
    CloseHandle(copy);
    return 0;
}
