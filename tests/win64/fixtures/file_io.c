#include "api.h"

// The FX file_io pattern, verified both inside the PE and by the native test.
static u8 data[200000], back[200000];
static const u16* const path = W("資料\\café-π.bin");

unsigned entry(void) {
    if (!CreateDirectoryW(W("資料"),0)) return 1;
    for (unsigned i=0; i<sizeof(data); ++i) data[i] = (u8)((i*7) ^ (i>>8));
    handle file = CreateFileW(path,0xc0000000,0,0,2,0x80,0);
    if (file == (handle)-1) return 2;
    u32 n = 0;
    if (!WriteFile(file,data,sizeof(data),&n,0) || n != sizeof(data)) return 3;
    long long length;
    if (!GetFileSizeEx(file,&length) || length != sizeof(data)) return 4;
    if (!SetFilePointerEx(file,123456,0,0) || !ReadFile(file,back,16,&n,0) || n != 16) return 5;
    for (unsigned i=0; i<16; ++i) if (data[123456+i] != back[i]) return 6;
    if (!SetFilePointerEx(file,0,0,2) || !WriteFile(file,"tail",4,&n,0) || n != 4) return 7;
    if (!CloseHandle(file)) return 8;
    handle missing = CreateFileW(W("missing"),0x80000000,0,0,3,0,0);
    if (missing != (handle)-1 || GetLastError() != 2) return 9;
    return PRINT("file bytes=200004 offset=123456 Unicode OK\n") ? 0 : 10;
}
