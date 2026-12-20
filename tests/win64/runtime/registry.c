#include "api.h"

IMPORT long RegOpenKeyExW(handle,const u16*,u32,u32,handle*);
IMPORT long RegCreateKeyExW(handle,const u16*,u32,u16*,u32,u32,void*,handle*,u32*);
IMPORT long RegSetValueExW(handle,const u16*,u32,u32,const void*,u32);
IMPORT long RegQueryValueExW(handle,const u16*,u32*,u32*,void*,u32*);
IMPORT long RegDeleteValueW(handle,const u16*);
IMPORT long RegDeleteKeyW(handle,const u16*);
IMPORT long RegCloseKey(handle);

#define HKCU ((handle)0xffffffff80000001ULL)
#define HKLM ((handle)0xffffffff80000002ULL)
#define KEY_READ 0x20019u
#define KEY_ALL_ACCESS 0xf003fu
#define SUBKEY W("Software\\Transmute\\Ключ 試験")
#define OTHER_CASE W("SOFTWARE\\tRANSMUTE\\ключ 試験")

static const u16 value[] = L"東京 🧪";
static const u64 number = 0xbaadf00d11223344ULL;
_Static_assert(sizeof(value) == 12, "UTF-16 includes surrogate pair and trailing NUL");

u32 entry(u32 phase) {
    handle key, other;
    u32 disposition, type, size;
    SetLastError(0x1234);
    if (RegOpenKeyExW(HKLM, SUBKEY, 0, KEY_READ, &other) != 2 || GetLastError() != 0x1234) return 11;
    if (phase == 1 || phase == 3) {
        if (RegOpenKeyExW(HKCU, SUBKEY, 0, KEY_READ, &other) != 2) return 12;
        if (phase == 3) return PRINT("key absent\n") ? 0 : 13;
        if (RegCreateKeyExW(HKCU, SUBKEY, 0, 0, 0, KEY_ALL_ACCESS, 0, &key, &disposition) ||
            disposition != 1) return 14;
        if (RegSetValueExW(key, W("État"), 0, 1, value, sizeof(value)) ||
            RegSetValueExW(key, 0, 0, 11, &number, sizeof(number)) || RegCloseKey(key)) return 15;
        return PRINT("created UTF-16 and QWORD\n") ? 0 : 16;
    }
    if (phase != 2) return 17;
    if (RegOpenKeyExW(HKCU, OTHER_CASE, 0, KEY_READ, &key)) return 21;
    if (RegSetValueExW(key, W("état"), 0, 1, value, sizeof(value)) != 5) return 22;
    if (RegQueryValueExW(key, W("ÉTAT"), 0, &type, 0, &size) || type != 1 || size != 12) return 23;
    u16 result[6];
    size = 10;
    if (RegQueryValueExW(key, W("état"), 0, &type, result, &size) != 234 || size != 12) return 24;
    if (RegQueryValueExW(key, W("état"), 0, &type, result, &size) || size != 12) return 25;
    for (unsigned i = 0; i < 6; ++i) if (result[i] != value[i]) return 26;
    u64 data;
    size = sizeof(data);
    if (RegQueryValueExW(key, 0, 0, &type, &data, &size) || type != 11 ||
        size != 8 || data != number || RegCloseKey(key)) return 27;
    if (RegOpenKeyExW(HKCU, OTHER_CASE, 0, KEY_ALL_ACCESS, &key) ||
        RegDeleteValueW(key, W("état")) || RegQueryValueExW(key, W("État"), 0, 0, 0, &size) != 2 ||
        RegCloseKey(key) || RegDeleteKeyW(HKCU, OTHER_CASE)) return 28;
    return PRINT("reopened, verified and deleted\n") ? 0 : 29;
}
