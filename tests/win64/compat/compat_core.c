// Core Win32 services from the Microsoft Learn reference: Windows Runtime
// strings and activation, activation-context sections, process exit codes,
// NT counted strings and the C runtime subset that NTDLL exports.
#include "api.h"

typedef void* hstring;
IMPORT long RoInitialize(u32);
IMPORT void RoUninitialize(void);
IMPORT long RoGetActivationFactory(hstring,const void*,void**);
IMPORT long RoGetErrorReportingFlags(u32*);
IMPORT long WindowsCreateString(const u16*,u32,hstring*);
IMPORT long WindowsCreateStringReference(const u16*,u32,void*,hstring*);
IMPORT long WindowsDeleteString(hstring);
IMPORT long WindowsDuplicateString(hstring,hstring*);
IMPORT u32 WindowsGetStringLen(hstring);
IMPORT const u16* WindowsGetStringRawBuffer(hstring,u32*);
IMPORT int WindowsIsStringEmpty(hstring);
IMPORT long WindowsCompareStringOrdinal(hstring,hstring,int*);
IMPORT long WindowsConcatString(hstring,hstring,hstring*);
IMPORT long WindowsSubstring(hstring,u32,hstring*);
IMPORT long WindowsTrimStringStart(hstring,hstring,hstring*);
IMPORT long WindowsReplaceString(hstring,hstring,hstring,hstring*);
IMPORT long WindowsPreallocateStringBuffer(u32,u16**,void**);
IMPORT long WindowsPromoteStringBuffer(void*,hstring*);
IMPORT u32 HSTRING_UserSize(u32*,u32,hstring*);
IMPORT u8* HSTRING_UserMarshal(u32*,u8*,hstring*);
IMPORT u8* HSTRING_UserUnmarshal(u32*,u8*,hstring*);
IMPORT void HSTRING_UserFree(u32*,hstring*);
IMPORT int GetExitCodeProcess(handle,u32*);
IMPORT int FindActCtxSectionStringW(u32,const void*,u32,const u16*,void*);
IMPORT int FindActCtxSectionStringA(u32,const void*,u32,const char*,void*);
IMPORT int QueryActCtxW(u32,handle,void*,u32,void*,u64,u64*);

typedef struct { u16 length, maximum; u32 pad; void* buffer; } counted;
IMPORT void RtlInitUnicodeString(counted*,const u16*);
IMPORT void RtlInitAnsiString(counted*,const char*);
IMPORT u8 RtlCreateUnicodeString(counted*,const u16*);
IMPORT void RtlFreeUnicodeString(counted*);
IMPORT void RtlFreeAnsiString(counted*);
IMPORT u8 RtlEqualUnicodeString(const counted*,const counted*,u8);
IMPORT int RtlCompareUnicodeString(const counted*,const counted*,u8);
IMPORT u32 RtlAppendUnicodeToString(counted*,const u16*);
IMPORT u32 RtlUnicodeStringToAnsiString(counted*,const counted*,u8);
IMPORT u32 RtlAnsiStringToUnicodeString(counted*,const counted*,u8);
IMPORT u32 RtlUnicodeStringToInteger(const counted*,u32,u32*);
IMPORT u32 RtlIntegerToUnicodeString(u32,u32,counted*);
IMPORT u32 RtlStringFromGUID(const void*,counted*);
IMPORT u32 RtlGUIDFromString(const counted*,void*);
IMPORT u32 RtlHashUnicodeString(const counted*,u8,u32,u32*);
IMPORT u32 RtlDuplicateUnicodeString(u32,const counted*,counted*);
IMPORT u16 towlower(u16);
IMPORT int toupper(int);
IMPORT char* _itoa(int,char*,int);
IMPORT u16* _ui64tow(u64,u16*,int);
IMPORT u32 wcstoul(const u16*,u16**,int);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}
static int same8(const char* a, const char* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int winrt(void) {
    hstring a = 0, b = 0, c = 0;
    if (WindowsCreateString(W("Transmute"), 9, &a) || WindowsGetStringLen(a) != 9) return 1;
    u32 length = 0;
    const u16* raw = WindowsGetStringRawBuffer(a, &length);
    if (length != 9 || !same(raw, W("Transmute"))) return 2;
    // Observable header: flags 0, length, payload pointer, references.
    const u32* words = (const u32*)a;
    if (words[0] != 0 || words[1] != 9 || *(const u16* const*)((const u8*)a + 16) != raw ||
        *(const u32*)((const u8*)a + 24) != 1) return 3;
    if (WindowsDuplicateString(a, &b) || b != a || *(const u32*)((const u8*)a + 24) != 2) return 4;
    WindowsDeleteString(b);
    if (WindowsCreateString(0, 0, &b) || b || !WindowsIsStringEmpty(b)) return 5;
    if (WindowsCreateString(0, 3, &b) != (long)0x80004003) return 6;
    u8 header[24];
    const u16 text[] = {'T','r','a','n','s',0};
    if (WindowsCreateStringReference(text, 5, header, &b) || b != header || *(u32*)header != 1 ||
        WindowsGetStringRawBuffer(b, 0) != text) return 7;
    if (WindowsCreateStringReference(text, 4, header, &c) != (long)0x80070057) return 8;
    int order = 0;
    if (WindowsCompareStringOrdinal(a, b, &order) || order != 1) return 9;
    if (WindowsConcatString(b, a, &c) || WindowsGetStringLen(c) != 14 ||
        !same(WindowsGetStringRawBuffer(c, 0), W("TransTransmute"))) return 10;
    WindowsDeleteString(c);
    if (WindowsConcatString(a, 0, &c) || c != a) return 11;
    WindowsDeleteString(c);
    if (WindowsSubstring(a, 5, &c) || !same(WindowsGetStringRawBuffer(c, 0), W("mute"))) return 12;
    WindowsDeleteString(c);
    if (WindowsSubstring(a, 10, &c) != (long)0x8000000b) return 13;
    hstring set = 0;
    WindowsCreateString(W("rT"), 2, &set);
    if (WindowsTrimStringStart(a, set, &c) || !same(WindowsGetStringRawBuffer(c, 0), W("ansmute"))) return 14;
    WindowsDeleteString(c);
    hstring from = 0, to = 0;
    WindowsCreateString(W("mute"), 4, &from);
    WindowsCreateString(W("form"), 4, &to);
    if (WindowsReplaceString(a, from, to, &c) || !same(WindowsGetStringRawBuffer(c, 0), W("Transform"))) return 15;
    WindowsDeleteString(c);
    u16* chars = 0;
    void* buffer = 0;
    if (WindowsPreallocateStringBuffer(3, &chars, &buffer) || !chars || !buffer) return 16;
    chars[0] = 'x'; chars[1] = 'y'; chars[2] = 'z';
    if (WindowsPromoteStringBuffer(buffer, &c) || !same(WindowsGetStringRawBuffer(c, 0), W("xyz"))) return 17;
    WindowsDeleteString(c);
    // User marshaling: in-process wire values carry the handle.
    u32 flags = 3;
    u64 wire[4] = {0};
    if (HSTRING_UserSize(&flags, 0, &a) != 16) return 18;
    if (HSTRING_UserMarshal(&flags, (u8*)wire, &a) != (u8*)wire + 16 || (u32)wire[0] != 0x50746457 ||
        wire[1] != (u64)a) return 19;
    if (HSTRING_UserUnmarshal(&flags, (u8*)wire, &c) != (u8*)wire + 16 || c != a) return 20;
    HSTRING_UserFree(&flags, &c);
    flags = 2;
    if (HSTRING_UserSize(&flags, 4, &a) != 8 + 8 + 18) return 21;
    if (HSTRING_UserMarshal(&flags, (u8*)wire, &a) != (u8*)wire + 26 || ((u32*)wire)[1] != 18) return 22;
    if (HSTRING_UserUnmarshal(&flags, (u8*)wire, &c) != (u8*)wire + 26 || c == a ||
        !same(WindowsGetStringRawBuffer(c, 0), W("Transmute"))) return 23;
    WindowsDeleteString(c);
    // Activation: nothing is registered, and the apartment comes first.
    void* factory = (void*)1;
    if (RoGetActivationFactory(a, (const void*)wire, &factory) != (long)0x800401f0 || factory) return 24;
    if (RoInitialize(1)) return 25;
    if (RoGetActivationFactory(a, (const void*)wire, &factory) != (long)0x80040154 || factory) return 26;
    RoUninitialize();
    u32 reporting = 0;
    if (RoGetErrorReportingFlags(&reporting) || reporting != 4) return 27;
    WindowsDeleteString(a);
    WindowsDeleteString(set);
    WindowsDeleteString(from);
    WindowsDeleteString(to);
    return 0;
}

static int kernel(void) {
    u32 code = 0x1234;
    SetLastError(0);
    if (GetExitCodeProcess(0, &code) || GetLastError() != 6 || code != 0x1234) return 30;
    if (!GetExitCodeProcess((handle)-1, &code) || code != 259) return 31;
    u8 data[112] = {0};
    *(u32*)data = sizeof(data);
    SetLastError(0);
    if (FindActCtxSectionStringW(0, 0, 2, W("comctl32.dll"), data) || GetLastError() != 14007) return 32;
    if (FindActCtxSectionStringA(0, 0, 2, "comctl32.dll", 0) || GetLastError() != 87) return 33;
    u64 basic[2] = {1, 1}, written = 0;
    if (!QueryActCtxW(4, 0, 0, 1, basic, sizeof(basic), &written) || written != 16 || basic[0] || basic[1])
        return 34;
    if (QueryActCtxW(4, 0, 0, 1, basic, 8, &written) || GetLastError() != 122) return 35;
    return 0;
}

static int nt(void) {
    counted a, b, c;
    RtlInitUnicodeString(&a, W("Hello"));
    if (a.length != 10 || a.maximum != 12) return 40;
    RtlInitUnicodeString(&b, 0);
    if (b.length || b.maximum || b.buffer) return 41;
    if (!RtlCreateUnicodeString(&b, W("hello")) || b.length != 10 || b.maximum != 12) return 42;
    if (RtlEqualUnicodeString(&a, &b, 0) || !RtlEqualUnicodeString(&a, &b, 1)) return 43;
    if (RtlCompareUnicodeString(&a, &b, 0) >= 0 || RtlCompareUnicodeString(&a, &b, 1)) return 44;
    u16 storage[8];
    c.length = 0; c.maximum = sizeof(storage); c.buffer = storage;
    if (RtlAppendUnicodeToString(&c, W("abc")) || RtlAppendUnicodeToString(&c, W("defghi")) != 0xc0000023 || c.length != 6)
        return 45;
    counted ansi;
    if (RtlUnicodeStringToAnsiString(&ansi, &a, 1) || ansi.length != 5 || !same8(ansi.buffer, "Hello")) return 46;
    counted back;
    if (RtlAnsiStringToUnicodeString(&back, &ansi, 1) || !RtlEqualUnicodeString(&back, &a, 0)) return 47;
    RtlFreeAnsiString(&ansi);
    RtlFreeUnicodeString(&back);
    if (ansi.buffer || back.buffer) return 48;
    u32 value = 0;
    RtlInitUnicodeString(&c, W(" -0x1F"));
    if (RtlUnicodeStringToInteger(&c, 0, &value) || value != (u32)-31) return 49;
    c.length = 0; c.maximum = sizeof(storage); c.buffer = storage;
    if (RtlIntegerToUnicodeString(255, 16, &c) || !same(storage, W("FF"))) return 50;
    const u8 guid[16] = {0x78,0x56,0x34,0x12,0x34,0x12,0x78,0x56,0x9a,0xbc,0xde,0xf0,0x12,0x34,0x56,0x78};
    counted text;
    if (RtlStringFromGUID(guid, &text) || !same(text.buffer, W("{12345678-1234-5678-9ABC-DEF012345678}")))
        return 51;
    u8 parsed[16] = {0};
    if (RtlGUIDFromString(&text, parsed)) return 52;
    for (int i = 0; i < 16; ++i) if (parsed[i] != guid[i]) return 53;
    RtlFreeUnicodeString(&text);
    u32 hash = 0, folded = 0;
    if (RtlHashUnicodeString(&a, 1, 0, &hash) || RtlHashUnicodeString(&b, 1, 0, &folded) || hash != folded ||
        hash != ((((u32)'H' * 65599 + 'E') * 65599 + 'L') * 65599 + 'L') * 65599 + 'O') return 54;
    counted copy;
    if (RtlDuplicateUnicodeString(2, &a, &copy) != 0xc000000d) return 55;
    if (RtlDuplicateUnicodeString(1, &a, &copy) || copy.maximum != 12 || !same(copy.buffer, W("Hello"))) return 56;
    RtlFreeUnicodeString(&copy);
    RtlFreeUnicodeString(&b);
    if (towlower(0xc0) != 0xe0 || towlower(0x100) != 0x100 || toupper(0x161) != 'A') return 57;
    char digits[40];
    if (!same8(_itoa(-42, digits, 10), "-42") || !same8(_itoa(-1, digits, 16), "ffffffff")) return 58;
    u16 wide[24];
    if (!same(_ui64tow(0x123456789abull, wide, 16), W("123456789ab"))) return 59;
    if (wcstoul(W("  77z"), 0, 8) != 63) return 60;
    return 0;
}

int entry(void) {
    int code = winrt();
    if (!code) code = kernel();
    if (!code) code = nt();
    if (code) ExitProcess(code);
    PRINT("WinRT strings, activation contexts and NT strings OK\n");
    return 0;
}
