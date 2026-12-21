// Core Win32 services from the Microsoft Learn reference: Windows Runtime
// strings and activation, activation-context sections, process exit codes,
// NT counted strings and the C runtime subset that NTDLL exports, 16-bit
// file functions, NT virtual memory and accessibility event hooks.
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
IMPORT int _lcreat(const char*,int);
IMPORT int _lopen(const char*,int);
IMPORT u32 _lwrite(int,const char*,u32);
IMPORT u32 _lread(int,void*,u32);
IMPORT long _llseek(int,long,int);
IMPORT int _lclose(int);
IMPORT int OpenFile(const char*,void*,u32);
IMPORT int GetSystemPowerStatus(void*);
IMPORT int QueryIdleProcessorCycleTime(u32*,u64*);
IMPORT int Wow64DisableWow64FsRedirection(void**);
IMPORT u32 NtAllocateVirtualMemory(handle,void**,u64,u64*,u32,u32);
IMPORT u32 NtFreeVirtualMemory(handle,void**,u64*,u32);
IMPORT u32 NtQueryVirtualMemory(handle,const void*,u32,void*,u64,u64*);
IMPORT u32 NtQuerySystemTime(long long*);
typedef void (*event_proc)(handle,u32,handle,long,long,u32,u32);
IMPORT handle SetWinEventHook(u32,u32,handle,event_proc,u32,u32,u32);
IMPORT int UnhookWinEvent(handle);
IMPORT void NotifyWinEvent(u32,handle,long,long);
IMPORT int IsWinEventHookInstalled(u32);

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
IMPORT int isalpha(int);
IMPORT int isprint(int);
IMPORT int iswalpha(u16);
IMPORT int iswctype(u16,u16);
IMPORT u16 towupper(u16);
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

static int legacy(void) {
    int file = _lcreat("C:\\legacy.txt", 0);
    if (file == -1 || _lwrite(file, "abcdef", 6) != 6 || _llseek(file, 2, 0) != 2) return 70;
    char text[8] = {0};
    if (_lread(file, text, 8) != 4 || !same8(text, "cdef") || _lclose(file)) return 71;
    if ((file = _lopen("C:\\legacy.txt", 0)) == -1 || _llseek(file, 0, 2) != 6 || _lclose(file)) return 72;
    u8 info[136];
    if (OpenFile("C:\\legacy.txt", info, 0x4000) != 1 || info[0] != 136) return 73;
    if (OpenFile("C:\\missing.txt", info, 0x4000) != -1 || *(u16*)(info + 2) != 2) return 74;
    u8 power[12];
    if (!GetSystemPowerStatus(power) || power[0] != 1 || power[1] != 128) return 75;
    u32 length = 0;
    if (!QueryIdleProcessorCycleTime(&length, 0) || length != 64) return 76;
    u64 cycles[8];
    if (!QueryIdleProcessorCycleTime(&length, cycles)) return 77;
    void* old = (void*)1;
    if (Wow64DisableWow64FsRedirection(&old) || old || GetLastError() != 1) return 78;
    return 0;
}

static int events_seen;
static void on_event(handle hook, u32 event, handle window, long object, long child, u32 thread, u32 time) {
    (void)hook; (void)window; (void)thread; (void)time;
    if (event == 0x8005 && object == -4 && child == 7) ++events_seen;
}

static int nt_memory(void) {
    void* base = 0;
    u64 size = 5000;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), &base, 0, &size, 0x3000, 4) || !base || size != 8192) return 80;
    *(volatile u32*)base = 0x12345678;
    u64 info[6], written = 0;
    if (NtQueryVirtualMemory(GetCurrentProcess(), base, 0, info, sizeof(info), &written) || written != 48 ||
        info[0] != (u64)base || info[3] != 8192) return 81;
    if (NtQueryVirtualMemory(GetCurrentProcess(), base, 0, info, 8, &written) != 0xc0000004) return 82;
    size = 0;
    if (NtFreeVirtualMemory(GetCurrentProcess(), &base, &size, 0x8000) || size != 8192) return 83;
    long long now = 0;
    if (NtQuerySystemTime(&now) || now < 130000000000000000ll) return 84;
    handle hook = SetWinEventHook(0x8000, 0x80ff, 0, on_event, 0, 0, 0);
    if (!hook || !IsWinEventHookInstalled(0x8005) || IsWinEventHookInstalled(0x10)) return 85;
    NotifyWinEvent(0x8005, 0, -4, 7);
    NotifyWinEvent(0x0010, 0, -4, 7);
    if (events_seen != 1 || !UnhookWinEvent(hook) || UnhookWinEvent(hook)) return 86;
    NotifyWinEvent(0x8005, 0, -4, 7);
    if (events_seen != 1 || SetWinEventHook(2, 1, 0, on_event, 0, 0, 0)) return 87;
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
    // NTDLL classifies ASCII and Latin-1 only, without the C1_ALPHA bit in the narrow form.
    if (towupper(0xff) != 0x178 || isalpha('g') != 2 || isalpha(0xe9) || isprint('\t') ||
        iswalpha(0xe9) != 0x102 || iswalpha(0x3b1) || iswctype(0xb2, 0xffff) != 0x14 ||
        iswctype('\t', 0xffff) != 0x68 || iswctype('A', 0xffff) != 0x181) return 57;
    char digits[40];
    if (!same8(_itoa(-42, digits, 10), "-42") || !same8(_itoa(-1, digits, 16), "ffffffff")) return 58;
    u16 wide[24];
    if (!same(_ui64tow(0x123456789abull, wide, 16), W("123456789ab"))) return 59;
    if (wcstoul(W("  77z"), 0, 8) != 63) return 60;
    return 0;
}

IMPORT int IsBadWritePtr(void*,u64);
IMPORT int IsBadReadPtr(const void*,u64);
IMPORT long CoInitializeEx(void*,u32);
IMPORT void CoUninitialize(void);
IMPORT long CoInitializeSecurity(void*,long,void*,void*,u32,u32,void*,u32,void*);
IMPORT long CoRegisterMessageFilter(void*,void**);
IMPORT u32 RtlLengthRequiredSid(u32);
IMPORT u32 RtlAllocateAndInitializeSid(const u8*,u8,u32,u32,u32,u32,u32,u32,u32,u32,void**);
IMPORT u8 RtlEqualSid(const void*,const void*);
IMPORT u8 RtlEqualPrefixSid(const void*,const void*);
IMPORT u32* RtlSubAuthoritySid(void*,u32);
IMPORT u8* RtlSubAuthorityCountSid(void*);
IMPORT u32 RtlLengthSid(const void*);
IMPORT u32 RtlCopySid(u32,void*,const void*);
IMPORT void* RtlFreeSid(void*);
typedef struct { int left, top, right, bottom; } rect;
IMPORT int SubtractRect(rect*,const rect*,const rect*);
IMPORT long UuidCreate(u8*);
IMPORT long UuidToStringA(const u8*,char**);
IMPORT long UuidFromStringW(const u16*,u8*);
IMPORT int UuidCompare(const u8*,const u8*,long*);
IMPORT int UuidIsNil(const u8*,long*);
IMPORT long RpcStringFreeA(char**);
IMPORT long DwmFlush(void);

IMPORT int MultiByteToWideChar(u32,u32,const char*,int,u16*,int);
IMPORT int WideCharToMultiByte(u32,u32,const u16*,int,char*,int,const char*,int*);
IMPORT int lstrcmpA(const char*,const char*);
IMPORT long PathCchAddExtension(u16*,u64,const u16*);
IMPORT long PathCchRenameExtension(u16*,u64,const u16*);
IMPORT long PathCchStripPrefix(u16*,u64);
IMPORT int PathIsUNCEx(const u16*,const u16**);
IMPORT long PathAllocCanonicalize(const u16*,u32,u16**);
IMPORT void* LocalFree(void*);

static int text(void) {
    // UTF-7 keeps set D and whitespace direct and encodes the rest in base64.
    static const u16 smile[] = {'A', 0x2672, '!', '+', 0};
    char narrow[32];
    u16 wide[32];
    int n = WideCharToMultiByte(65000, 0, smile, -1, narrow, sizeof narrow, 0, 0);
    if (n != 12 || !same8(narrow, "A+JnIAIQ-+-")) return 100;
    n = MultiByteToWideChar(65000, 0, narrow, -1, wide, 32);
    if (n != 5 || !same(wide, smile)) return 101;
    if (WideCharToMultiByte(65000, 1, smile, -1, narrow, sizeof narrow, 0, 0) || GetLastError() != 1004) return 102;
    if (lstrcmpA(0, "a") >= 0 || lstrcmpA("a", 0) <= 0 || lstrcmpA(0, 0)) return 103;

    u16 path[64];
    const u16* server = 0;
    static const u16 base[] = {'C',':','\\','d','\\','f','i','l','e',0};
    for (int i = 0; i < 10; ++i) path[i] = base[i];
    if (PathCchAddExtension(path, 64, W(".txt")) || !same(path, W("C:\\d\\file.txt"))) return 104;
    if (PathCchAddExtension(path, 64, W("log")) != 1) return 105;
    if (PathCchRenameExtension(path, 64, W("log")) || !same(path, W("C:\\d\\file.log"))) return 106;
    if (PathCchAddExtension(path, 64, W("a b")) != (long)0x80070057) return 107;
    static const u16 unc[] = {'\\','\\','?','\\','U','N','C','\\','s','\\','x',0};
    for (int i = 0; i < 12; ++i) path[i] = unc[i];
    if (PathCchStripPrefix(path, 64) || !same(path, W("\\\\s\\x"))) return 108;
    if (!PathIsUNCEx(path, &server) || server != path + 2) return 109;
    if (PathCchStripPrefix(path, 64) != 1) return 110;

    // An overlong path is out of range rather than unterminated.
    static u16 longest[40000];
    for (int i = 0; i < 39999; ++i) longest[i] = 'a';
    u16* allocated = (u16*)1;
    if (PathAllocCanonicalize(longest, 0, &allocated) != (long)0x800700ce) return 111;
    if (PathAllocCanonicalize(W("C:\\a\\..\\b"), 0, &allocated) || !same(allocated, W("C:\\b"))) return 112;
    LocalFree(allocated);
    return 0;
}

IMPORT u16* StrChrW(const u16*,u16);
IMPORT u16* StrStrIW(const u16*,const u16*);
IMPORT int StrToIntExW(const u16*,u32,int*);
IMPORT long UrlUnescapeW(u16*,u16*,u32*,u32);
IMPORT long UrlGetPartW(const u16*,u16*,u32*,u32,u32);
IMPORT long UrlCombineW(const u16*,const u16*,u16*,u32*,u32);
IMPORT void PathUndecorateW(u16*);
IMPORT u16* StrFormatByteSizeW(long long,u16*,u32);
IMPORT int wnsprintfW(u16*,int,const u16*,...);
IMPORT long SHGetDesktopFolder(void**);
IMPORT void ILFree(void*);
IMPORT void CoTaskMemFree(void*);

typedef struct folder_vtbl {
    long (*QueryInterface)(void*,const void*,void**);
    u32 (*AddRef)(void*);
    u32 (*Release)(void*);
    long (*ParseDisplayName)(void*,void*,void*,const u16*,u32*,void**,u32*);
    long (*EnumObjects)(void*,void*,u32,void**);
    long (*BindToObject)(void*,const void*,void*,const void*,void**);
    long (*BindToStorage)(void*,const void*,void*,const void*,void**);
    long (*CompareIDs)(void*,u64,const void*,const void*);
    long (*CreateViewObject)(void*,void*,const void*,void**);
    long (*GetAttributesOf)(void*,u32,const void**,u32*);
    long (*GetUIObjectOf)(void*,void*,u32,const void**,const void*,u32*,void**);
    long (*GetDisplayNameOf)(void*,const void*,u32,void*);
} folder_vtbl;
typedef struct { folder_vtbl* vtbl; } folder;
typedef struct { u32 type; u32 pad; u16* text; u8 rest[256]; } strret;

static int shell(void) {
    static const u16 text[] = {'a','B','c','b',0};
    if (StrChrW(text, 'c') != text + 2 || StrChrW(text, 'z')) return 120;
    if (StrStrIW(text, W("BC")) != text + 1 || StrStrIW(text, W(""))) return 121;
    int value = 0;
    if (!StrToIntExW(W(" 0x1F"), 1, &value) || value != 31) return 122;
    if (StrToIntExW(W("z"), 0, &value) || value) return 123;

    u16 buffer[128];
    u32 size = 128;
    if (UrlUnescapeW((u16*)W("a%20b%2"), buffer, &size, 0) || size != 5 || !same(buffer, W("a b%2"))) return 124;
    size = 128;
    if (UrlGetPartW(W("http://user@host:8080/p?q=1"), buffer, &size, 2, 0) || !same(buffer, W("host"))) return 125;
    size = 128;
    if (UrlGetPartW(W("http://user@host:8080/p?q=1"), buffer, &size, 5, 0) || !same(buffer, W("8080"))) return 126;
    size = 2;
    if (UrlGetPartW(W("http://host/"), buffer, &size, 2, 0) != (long)0x80004003 || size != 5) return 127;
    size = 128;
    if (UrlCombineW(W("http://h/a/b/c"), W("../d"), buffer, &size, 0) || !same(buffer, W("http://h/a/d"))) return 128;
    static const u16 decorated[] = {'f','[','2',']','.','t','x','t',0};
    for (int i = 0; i < 9; ++i) buffer[i] = decorated[i];
    PathUndecorateW(buffer);
    if (!same(buffer, W("f.txt"))) return 129;
    if (!same(StrFormatByteSizeW(1340, buffer, 64), W("1.30 KB"))) return 130;
    if (!same(StrFormatByteSizeW(532, buffer, 64), W("532 bytes"))) return 131;
    if (wnsprintfW(buffer, 6, W("%d-%s"), 42, W("abcdef")) != -1 || !same(buffer, W("42-ab"))) return 132;

    // The desktop folder parses absolute paths and names its children.
    folder* desktop = 0;
    if (SHGetDesktopFolder((void**)&desktop) || !desktop) return 133;
    void* id = 0;
    u32 eaten = 0, attributes = 0x20000000; // SFGAO_FOLDER
    if (desktop->vtbl->ParseDisplayName(desktop, 0, 0, W("C:\\"), &eaten, &id, &attributes) || !id)
        return 134;
    if (eaten != 3 || attributes != 0x20000000) return 135;
    strret name;
    if (desktop->vtbl->GetDisplayNameOf(desktop, id, 0x8000, &name) || name.type || !name.text) return 136;
    if (!same(name.text, W("C:\\"))) return 137;
    CoTaskMemFree(name.text);
    ILFree(id);
    if (desktop->vtbl->ParseDisplayName(desktop, 0, 0, W("C:\\no such dir"), 0, &id, 0) != (long)0x80070002)
        return 138;
    if (desktop->vtbl->Release(desktop)) return 139;
    return 0;
}

static int extras(void) {
    static const char readonly_text[] = "constant";
    u8 local[16];
    if (IsBadWritePtr(local, sizeof local) || IsBadReadPtr(local, sizeof local)) return 70;
    if (!IsBadWritePtr((void*)readonly_text, 1) || !IsBadWritePtr((void*)16, 1)) return 71;

    // SIDs: S-1-5-32-544 and a prefix match against S-1-5-32-545.
    static const u8 nt_authority[6] = {0,0,0,0,0,5};
    void *admins = 0, *users = 0;
    if (RtlLengthRequiredSid(2) != 16) return 72;
    if (RtlAllocateAndInitializeSid(nt_authority, 2, 32, 544, 0,0,0,0,0,0, &admins)) return 73;
    if (RtlAllocateAndInitializeSid(nt_authority, 2, 32, 545, 0,0,0,0,0,0, &users)) return 74;
    if (RtlLengthSid(admins) != 16 || *RtlSubAuthorityCountSid(admins) != 2 || *RtlSubAuthoritySid(admins, 1) != 544)
        return 75;
    if (RtlEqualSid(admins, users) || !RtlEqualPrefixSid(admins, users)) return 76;
    u8 copy[16];
    if (RtlCopySid(8, copy, admins) != 0xc0000023u || RtlCopySid(sizeof copy, copy, admins)) return 77;
    if (!RtlEqualSid(copy, admins)) return 78;
    RtlFreeSid(admins);
    RtlFreeSid(users);

    // SubtractRect only trims along an axis the second rectangle spans.
    rect out, a = {0,0,10,10}, b = {0,0,10,4}, c = {2,2,4,4}, all = {-1,-1,11,11};
    if (!SubtractRect(&out, &a, &b) || out.top != 4 || out.bottom != 10 || out.left != 0) return 79;
    if (!SubtractRect(&out, &a, &c) || out.top != 0 || out.right != 10) return 80;
    if (SubtractRect(&out, &a, &all) || out.right != out.left) return 81;

    // RPC UUIDs round-trip through their string form.
    u8 id[16], parsed[16];
    char* text = 0;
    long status = 1;
    if (UuidCreate(id) || (id[7] >> 4) != 4) return 82;
    // Round-trip a fixed value so no random bytes reach the final state.
    for (int i = 0; i < 16; ++i) id[i] = (u8)(i * 17 + 1);
    if (UuidToStringA(id, &text) || !text || !same8(text, "34231201-5645-7867-899a-abbccddeef00")) return 83;
    u16 wide_text[37];
    for (int i = 0; i < 37; ++i) wide_text[i] = (u8)text[i];
    if (UuidFromStringW(wide_text, parsed) || UuidCompare(id, parsed, &status) || status) return 84;
    if (RpcStringFreeA(&text) || text) return 85;
    if (UuidFromStringW(W("not-a-uuid"), parsed) != 1705) return 86;
    if (!UuidIsNil(0, &status) || UuidIsNil(id, &status)) return 87;

    // COM security is process-wide and set once. Message filters need a
    // single-threaded apartment.
    void* previous = (void*)1;
    if (CoRegisterMessageFilter(0, &previous) != (long)0x800401f0) return 88;
    if (CoInitializeEx(0, 2)) return 89;
    if (CoRegisterMessageFilter(0, &previous) || previous) return 90;
    if (CoInitializeSecurity(0,-1,0,0,0,3,0,0,0)) return 91;
    if (CoInitializeSecurity(0,-1,0,0,0,3,0,0,0) != (long)0x80010119) return 92;
    CoUninitialize();
    if (DwmFlush() != (long)0x80263001) return 93;
    return 0;
}

int entry(void) {
    int code = winrt();
    if (!code) code = kernel();
    if (!code) code = nt();
    if (!code) code = legacy();
    if (!code) code = nt_memory();
    if (!code) code = extras();
    if (!code) code = text();
    if (!code) code = shell();
    if (code) ExitProcess(code);
    PRINT("WinRT strings, activation contexts, NT strings and legacy files OK\n");
    return 0;
}
