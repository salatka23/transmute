// An owned, self-contained PE installer. Only the guest can see the resource
// bytes, virtual HKCU key and file paths used by this program.
#include "api.h"

struct startup { u32 cb; u32 rest[25]; };
struct process { handle process, thread; u32 pid, tid; };
_Static_assert(sizeof(struct startup) == 104 && sizeof(struct process) == 24, "Win64 ABI");

IMPORT const u16* GetCommandLineW(void);
IMPORT handle FindResourceW(handle,const u16*,const u16*);
IMPORT handle LoadResource(handle,handle);
IMPORT u32 SizeofResource(handle,handle);
IMPORT const void* LockResource(handle);
IMPORT int RemoveDirectoryW(const u16*);
IMPORT int MoveFileW(const u16*,const u16*);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,struct startup*,struct process*);
IMPORT int GetExitCodeProcess(handle,u32*);
IMPORT long RegOpenKeyExW(handle,const u16*,u32,u32,handle*);
IMPORT long RegCreateKeyExW(handle,const u16*,u32,u16*,u32,u32,void*,handle*,u32*);
IMPORT long RegSetValueExW(handle,const u16*,u32,u32,const void*,u32);
IMPORT long RegQueryValueExW(handle,const u16*,u32*,u32*,void*,u32*);
IMPORT long RegDeleteKeyW(handle,const u16*);
IMPORT long RegCloseKey(handle);

#define HKCU ((handle)0xffffffff80000001ULL)
#define KEY W("Software\\Transmute\\Editor")
#define DIR W("C:\\Editor Δ")
#define TEMP W("C:\\Editor Δ\\editor.tmp")
static const u16 program[] = L"C:\\Editor Δ\\edit.exe";
static const u8* payload;
static u32 length;

static int equal(const u16* left, const u16* right) {
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

static int install(void) {
    if (!CreateDirectoryW(DIR,0)) {
        if (GetLastError()!=183) return 7;
        PRINT("already installed\n");
        return 80;
    }
    handle out=CreateFileW(TEMP,0x40000000,0,0,1,0x80,0);
    if (out==(handle)-1) goto remove_dir;
    u32 count=0;
    int wrote=WriteFile(out,payload,length,&count,0);
    if (!CloseHandle(out) || !wrote || count!=length || !MoveFileW(TEMP,program)) {
        DeleteFileW(TEMP);
        goto remove_dir;
    }
    handle key;
    u32 disposition=0;
    if (RegCreateKeyExW(HKCU,KEY,0,0,0,0xf003f,0,&key,&disposition)) goto remove_file;
    if (disposition!=1 || RegSetValueExW(key,W("Program"),0,1,program,sizeof(program))) {
        RegCloseKey(key);
        if (disposition==1) RegDeleteKeyW(HKCU,KEY);
        goto remove_file;
    }
    RegCloseKey(key);
    return PRINT("installed\n") ? 0 : 6;
remove_file:
    DeleteFileW(program);
remove_dir:
    RemoveDirectoryW(DIR);
    return 8;
}

static int installed(void) {
    handle key;
    if (RegOpenKeyExW(HKCU,KEY,0,0x20019,&key)) return 0;
    u16 name[128];
    u32 bytes=sizeof(name), type=0;
    long err=RegQueryValueExW(key,W("Program"),0,&type,name,&bytes);
    RegCloseKey(key);
    if (err || type!=1 || bytes!=sizeof(program) || name[bytes/2-1] || !equal(name,program)) return 0;
    // Refuse to launch or delete a different file under the same name.
    handle in=CreateFileW(program,0x80000000,1,0,3,0,0);
    if (in==(handle)-1) return 0;
    long long size;
    int ok=GetFileSizeEx(in,&size) && size==length;
    u8 page[512];
    for (u32 pos=0;ok && pos<length;) {
        u32 n=0, want=length-pos>sizeof(page) ? sizeof(page) : length-pos;
        ok=ReadFile(in,page,want,&n,0) && n==want;
        for (u32 j=0;ok && j<n;++j) if (page[j]!=payload[pos+j]) ok=0;
        pos+=want;
    }
    CloseHandle(in);
    return ok;
}

u32 entry(void) {
    handle res=FindResourceW(0,(const u16*)101,(const u16*)10);
    if (!res || !(length=SizeofResource(0,res))) return 10;
    payload=LockResource(LoadResource(0,res));
    if (!payload || length<512 || payload[0]!='M' || payload[1]!='Z') return 11;
    const u16* command=GetCommandLineW();
    const u16* action=command;
    for (;*command;++command) if (*command==' ') action=command+1;
    if (equal(action,W("/install"))) return install();
    if (!installed()) { PRINT("absent\n"); return 2; }
    if (equal(action,W("/launch"))) {
        static struct startup si;
        struct process pi;
        si.cb=sizeof(si);
        // A window program receives this program's output handles only by inheritance.
        if (!CreateProcessW(program,0,0,0,1,0x08000000,0,0,&si,&pi)) return 12;
        u32 code=0;
        int ok=WaitForSingleObject(pi.process,15000)==0 && GetExitCodeProcess(pi.process,&code) && !code;
        CloseHandle(pi.thread);
        CloseHandle(pi.process);
        if (!ok) return 13;
        return PRINT("launched\n") ? 0 : 14;
    }
    if (equal(action,W("/uninstall"))) {
        if (!DeleteFileW(program) || !RemoveDirectoryW(DIR) || RegDeleteKeyW(HKCU,KEY)) return 15;
        return PRINT("uninstalled\n") ? 0 : 16;
    }
    return 87;
}
