#include "api.h"

IMPORT u32 GetModuleFileNameW(handle,u16*,u32);
IMPORT u32 GetFileVersionInfoSizeW(const u16*,u32*);
IMPORT u32 GetFileVersionInfoSizeA(const char*,u32*);
IMPORT u32 GetFileVersionInfoSizeExW(u32,const u16*,u32*);
IMPORT int GetFileVersionInfoW(const u16*,u32,u32,void*);
IMPORT int GetFileVersionInfoA(const char*,u32,u32,void*);
IMPORT int GetFileVersionInfoExW(u32,const u16*,u32,u32,void*);
IMPORT int VerQueryValueW(const void*,const u16*,void**,u32*);
IMPORT int VerQueryValueA(const void*,const char*,void**,u32*);

static u32 buffer[1024];
static const u16 expected[] = L"工具 🧪";
static const char narrow[] = "工具 🧪";
#define COPY W("C:\\工具\\COPY.EXE")
#define DESCRIPTION "\\StringFileInfo\\040904b0\\FileDescription"

static int known_version(u32 bytes, u32 expected_major) {
    u32 count;
    void* ptr;
    if (!VerQueryValueW(buffer, W("\\"), &ptr, &count) || count != 52) return 0;
    u32* fixed = ptr;
    if ((u64)ptr < (u64)buffer || (u64)ptr + count > (u64)buffer + bytes) return 0;
    if (fixed[0] != 0xfeef04bd || fixed[1] != 0x10000 || fixed[2] != ((expected_major << 16) | 42) ||
        fixed[3] != 0x110004 || fixed[4] != 0x7002a || fixed[5] != 0x220005) return 0;
    if (!VerQueryValueW(buffer, W("\\VarFileInfo\\Translation"), &ptr, &count) ||
        count != 4 || *(u32*)ptr != 0x04b00409) return 0;
    if (!VerQueryValueW(buffer, W("\\StringFileInfo\\040904b0\\FileDescription"), &ptr, &count) ||
        count != sizeof(expected) / 2) return 0;
    for (u32 i = 0; i < count; ++i) if (((u16*)ptr)[i] != expected[i]) return 0;
    if (!VerQueryValueA(buffer, DESCRIPTION, &ptr, &count) || count != sizeof(narrow)) return 0;
    if ((u64)ptr < (u64)buffer || (u64)ptr + count > (u64)buffer + bytes) return 0;
    for (u32 i = 0; i < count; ++i) if (((char*)ptr)[i] != narrow[i]) return 0;
    return !VerQueryValueW(buffer, W("\\StringFileInfo\\040904b0\\Missing"), &ptr, &count);
}

u32 entry(void) {
    static u16 self[512];
    u32 reserved = 123;
    if (!GetModuleFileNameW(0, self, 512)) return 11;
    u32 bytes = GetFileVersionInfoSizeW(self, &reserved);
    if (!bytes || bytes > sizeof(buffer) || reserved) return 12;
    if (!GetFileVersionInfoW(self, 0, bytes, buffer) || !known_version(bytes, 7)) return 13;
    if (GetFileVersionInfoSizeExW(2, COPY, 0) != bytes || !GetFileVersionInfoExW(2, COPY, 0, bytes, buffer) ||
        !known_version(bytes, 9)) return 14;
    if (GetFileVersionInfoSizeA("C:\\工具\\copy.exe", 0) != bytes ||
        !GetFileVersionInfoA("C:\\工具\\copy.exe", 0, bytes, buffer) || !known_version(bytes, 9)) return 15;
    u32 truncated = 0xffffffff;
    if (!GetFileVersionInfoW(self, 0, 2, &truncated) || truncated != (0xffff0000u | (buffer[0] & 0xffff))) return 16;
    void* out;
    u32 count;
    buffer[0] = 0;
    if (VerQueryValueW(buffer, W("\\"), &out, &count)) return 17;
    if (GetFileVersionInfoSizeW(W("size.exe"), 0) || GetFileVersionInfoSizeW(W("bad.exe"), 0) ||
        GetFileVersionInfoSizeW(W("loop.exe"), 0) || GetFileVersionInfoSizeW(W("bounds.exe"), 0) ||
        GetFileVersionInfoSizeW(W("none.exe"), 0) || GetFileVersionInfoSizeW(W("truncated.exe"), 0)) return 18;
    if (GetFileVersionInfoSizeW(W("link.exe"), 0) || GetLastError() != 5 ||
        GetFileVersionInfoSizeW(W("..\\outside.exe"), 0) || GetLastError() != 2 ||
        GetFileVersionInfoSizeW(W("missing.exe"), 0) || GetLastError() != 2) return 19;
    return PRINT("version 7.42.17.4 and 9.42.17.4, UTF-16 and UTF-8\n") ? 0 : 20;
}
