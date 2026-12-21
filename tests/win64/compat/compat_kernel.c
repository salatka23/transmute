// Initialization files, atoms, the service manager and small process
// services as documented on Microsoft Learn.
#include "api.h"

IMPORT u32 GetPrivateProfileStringW(const u16*,const u16*,const u16*,u16*,u32,const u16*);
IMPORT u32 GetPrivateProfileStringA(const char*,const char*,const char*,char*,u32,const char*);
IMPORT u32 GetPrivateProfileIntW(const u16*,const u16*,int,const u16*);
IMPORT u32 GetPrivateProfileSectionW(const u16*,u16*,u32,const u16*);
IMPORT u32 GetPrivateProfileSectionNamesW(u16*,u32,const u16*);
IMPORT int WritePrivateProfileStringW(const u16*,const u16*,const u16*,const u16*);
IMPORT int WritePrivateProfileStringA(const char*,const char*,const char*,const char*);
IMPORT int WritePrivateProfileSectionW(const u16*,const u16*,const u16*);
IMPORT u16 GlobalAddAtomW(const u16*);
IMPORT u16 GlobalFindAtomW(const u16*);
IMPORT u32 GlobalGetAtomNameW(u16,u16*,int);
IMPORT u16 GlobalDeleteAtom(u16);
IMPORT u16 AddAtomA(const char*);
IMPORT u32 GetAtomNameA(u16,char*,int);
IMPORT u32 GetAtomNameW(u16,u16*,int);
IMPORT u32 GlobalGetAtomNameA(u16,char*,int);
IMPORT u32 SetHandleCount(u32);
IMPORT int HeapSetInformation(handle,int,void*,u64);
IMPORT handle GetProcessHeap(void);
IMPORT void GlobalMemoryStatus(void*);
IMPORT u32 SetThreadExecutionState(u32);
IMPORT int GetCommState(handle,void*);
IMPORT handle OpenSCManagerW(const u16*,const u16*,u32);
IMPORT handle OpenServiceW(handle,const u16*,u32);
IMPORT handle CreateServiceW(handle,const u16*,const u16*,u32,u32,u32,u32,const u16*,const u16*,u32*,const u16*,const u16*,const u16*);
IMPORT int CloseServiceHandle(handle);
IMPORT int StartServiceCtrlDispatcherW(const void*);
IMPORT handle RegisterEventSourceW(const u16*,const u16*);
IMPORT int ReportEventW(handle,u16,u16,u32,void*,u16,u32,const u16**,void*);
IMPORT int DeregisterEventSource(handle);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}
static int same_bytes(const void* a, const void* b, u32 n) {
    const u8 *x = a, *y = b;
    for (u32 i = 0; i < n; ++i) if (x[i] != y[i]) return 0;
    return 1;
}
static int narrow_same(const char* a, const char* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

#define INI W("C:\\settings.ini")

static int profiles(void) {
    u16 buffer[64];
    char narrow[32];
    // A missing file yields the default with trailing blanks removed.
    if (GetPrivateProfileStringW(W("Main"), W("Name"), W("none  "), buffer, 64, INI) != 4 ||
        !same(buffer, W("none")) || GetLastError() != 2) return 1;
    if (!WritePrivateProfileStringW(W("Main"), W("Name"), W("Transmute"), INI) ||
        !WritePrivateProfileStringW(W("Main"), W("Count"), W(" 42 "), INI) ||
        !WritePrivateProfileStringA("Other", "Quoted", "\"spaced value\"", "C:\\settings.ini") ||
        !WritePrivateProfileStringW(W("main"), W("name"), W("Updated"), INI)) return 2;
    if (GetPrivateProfileStringW(W("MAIN"), W("NAME"), W(""), buffer, 64, INI) != 7 ||
        !same(buffer, W("Updated"))) return 3;
    if (GetPrivateProfileIntW(W("Main"), W("Count"), 7, INI) != 42 ||
        GetPrivateProfileIntW(W("Main"), W("Missing"), 7, INI) != 7) return 4;
    if (GetPrivateProfileStringA("Other", "Quoted", "", narrow, 32, "C:\\settings.ini") != 12 ||
        !narrow_same(narrow, "spaced value")) return 5;
    // Truncation reports size - 1 for a value.
    if (GetPrivateProfileStringW(W("Main"), W("Name"), W(""), buffer, 4, INI) != 3 ||
        !same(buffer, W("Upd"))) return 6;
    // Key and section enumeration as double-NUL lists.
    static const u16 keys[] = L"Name\0Count\0";
    if (GetPrivateProfileStringW(W("Main"), 0, W(""), buffer, 64, INI) != 11 ||
        !same_bytes(buffer, keys, sizeof(keys))) return 7;
    static const u16 sections[] = L"Main\0Other\0";
    if (GetPrivateProfileSectionNamesW(buffer, 64, INI) != 11 ||
        !same_bytes(buffer, sections, sizeof(sections))) return 8;
    static const u16 section[] = L"Name=Updated\0Count=42\0";
    if (GetPrivateProfileSectionW(W("Main"), buffer, 64, INI) != 22 ||
        !same_bytes(buffer, section, sizeof(section))) return 9;
    // Delete a key, replace and delete whole sections.
    if (!WritePrivateProfileStringW(W("Main"), W("Count"), 0, INI) ||
        GetPrivateProfileIntW(W("Main"), W("Count"), 5, INI) != 5) return 10;
    if (!WritePrivateProfileSectionW(W("Other"), W("A=1\0B=2\0"), INI) ||
        GetPrivateProfileIntW(W("Other"), W("B"), 0, INI) != 2 ||
        GetPrivateProfileStringW(W("Other"), W("Quoted"), W("gone"), buffer, 64, INI) != 4) return 11;
    if (!WritePrivateProfileStringW(W("Other"), 0, 0, INI) ||
        GetPrivateProfileSectionNamesW(buffer, 64, INI) != 5 || !same(buffer, W("Main"))) return 12;
    // A bare file name lives in the Windows directory.
    if (!WritePrivateProfileStringW(W("S"), W("K"), W("V"), W("bare.ini")) ||
        GetPrivateProfileStringW(W("S"), W("K"), W(""), buffer, 64, W("C:\\Windows\\bare.ini")) != 1) return 13;
    return 0;
}

static int atoms(void) {
    u16 name[32];
    char narrow[32];
    const u16 a = GlobalAddAtomW(W("Transmute.Atom"));
    if (a < 0xc000 || GlobalAddAtomW(W("transmute.atom")) != a || GlobalFindAtomW(W("TRANSMUTE.ATOM")) != a) return 20;
    if (GlobalGetAtomNameW(a, name, 32) != 14 || !same(name, W("Transmute.Atom"))) return 21;
    if (GlobalAddAtomW(W("#123")) != 123 || GlobalGetAtomNameW(123, name, 32) != 4 || !same(name, W("#123"))) return 22;
    // Two references: the first delete keeps the atom.
    if (GlobalDeleteAtom(a) || GlobalFindAtomW(W("Transmute.Atom")) != a) return 23;
    if (GlobalDeleteAtom(a) || GlobalFindAtomW(W("Transmute.Atom")) || GetLastError() != 2) return 24;
    const u16 b = AddAtomA("Narrow");
    if (b < 0xc000 || GetAtomNameA(b, narrow, 32) != 6 || !narrow_same(narrow, "Narrow")) return 25;
    // A short buffer: the global W form fills it without a terminator, the
    // global A form truncates and fails, the local forms truncate.
    for (u32 i = 0; i < 32; ++i) name[i] = '.', narrow[i] = '.';
    SetLastError(77);
    if (GlobalGetAtomNameW(b, name, 6) != 6 || GetLastError() != 77 || name[5] != 'w' || name[6] != '.') return 26;
    if (GlobalGetAtomNameA(b, narrow, 6) || GetLastError() != 234 || !narrow_same(narrow, "Narro") || narrow[6] != '.') return 27;
    SetLastError(77);
    if (GetAtomNameW(b, name, 6) != 5 || !same(name, W("Narro")) || GetAtomNameA(b, narrow, 4) != 3 ||
        !narrow_same(narrow, "Nar") || GetLastError() != 77) return 28;
    if (GetAtomNameA(123, narrow, 1) || GetLastError() != 122) return 29;
    // Atom 0 has no name, and adding it leaves the last error alone.
    if (GetAtomNameA(0, narrow, 32) || GetLastError() != 87) return 15;
    SetLastError(77);
    if (GlobalAddAtomW(0) || GetLastError() != 77) return 16;
    return 0;
}

static int services(void) {
    handle scm = OpenSCManagerW(0, 0, 1);
    if (!scm) return 30;
    if (OpenServiceW(scm, W("Spooler"), 4) || GetLastError() != 1060) return 31;
    if (CreateServiceW(scm, W("x"), W("x"), 0xf01ff, 16, 3, 1, W("C:\\x.exe"), 0, 0, 0, 0, 0) ||
        GetLastError() != 5) return 32;
    if (!CloseServiceHandle(scm) || CloseServiceHandle(scm) || GetLastError() != 6) return 33;
    if (OpenSCManagerW(W("\\\\remote"), 0, 1) || GetLastError() != 1722) return 34;
    static const u16* table[4];
    if (StartServiceCtrlDispatcherW(table) || GetLastError() != 1063) return 35;
    handle log = RegisterEventSourceW(0, W("Transmute"));
    if (!log || !ReportEventW(log, 4, 0, 1, 0, 0, 0, 0, 0) || !DeregisterEventSource(log)) return 36;
    return 0;
}

static int process(void) {
    u64 status[7];
    if (SetHandleCount(77) != 77) return 40;
    if (!HeapSetInformation(GetProcessHeap(), 1, 0, 0) ||
        HeapSetInformation(GetProcessHeap(), 9, 0, 0) || GetLastError() != 87) return 41;
    status[0] = 0;
    GlobalMemoryStatus(status);
    if ((u32)status[0] != 56 || (status[0] >> 32) > 100 || !status[1] || status[2] > status[1]) return 42;
    if (SetThreadExecutionState(0x80000001u) != 0x80000000u || SetThreadExecutionState(0x80000000u) != 0x80000001u) return 43;
    u8 dcb[28];
    if (GetCommState(GetStdHandle((u32)-11), dcb) || GetLastError() != 1) return 44;
    return 0;
}

int entry(void) {
    int code = profiles();
    if (!code) code = atoms();
    if (!code) code = services();
    if (!code) code = process();
    if (code) ExitProcess(code);
    PRINT("profiles, atoms, services and process state OK\n");
    return 0;
}
