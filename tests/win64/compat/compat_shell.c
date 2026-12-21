// ShellExecute(Ex) of a guest program and SHFileOperation copy, rename,
// move and recycle-bin deletion within the prefix.
#include "api.h"

typedef struct {
    u32 cbSize, fMask; handle hwnd; const u16 *verb, *file, *parameters, *directory;
    int show; handle instance; void *idlist; const u16* klass; handle hkey; u32 hotkey;
    handle icon, process;
} ExecInfo;
_Static_assert(sizeof(ExecInfo) == 112, "SHELLEXECUTEINFOW");
typedef struct {
    handle hwnd; u32 func; const u16 *from, *to; u16 flags; int aborted; void* mappings; const u16* title;
} FileOp;
_Static_assert(sizeof(FileOp) == 56, "SHFILEOPSTRUCTW");

IMPORT int ShellExecuteExW(ExecInfo*);
IMPORT handle ShellExecuteW(handle,const u16*,const u16*,const u16*,const u16*,int);
IMPORT int SHFileOperationW(FileOp*);
IMPORT const u16* GetCommandLineW(void);
IMPORT u32 WaitForSingleObject(handle,u32);
IMPORT int GetExitCodeProcess(handle,u32*);
IMPORT int CloseHandle(handle);
IMPORT int CreateDirectoryW(const u16*,void*);
IMPORT handle CreateFileW(const u16*,u32,u32,void*,u32,u32,handle);
IMPORT u32 GetFileAttributesW(const u16*);

static int ends_with_child(const u16* line) {
    const u16* end = line;
    while (*end) ++end;
    return end - line >= 5 && end[-5] == 'c' && end[-4] == 'h' && end[-3] == 'i' && end[-2] == 'l' && end[-1] == 'd';
}
static int touch(const u16* path) {
    handle h = CreateFileW(path, 0x40000000, 0, 0, 2, 0x80, 0);
    if (h == (handle)-1) return 0;
    u32 done;
    WriteFile(h, "x", 1, &done, 0);
    return CloseHandle(h);
}
static int present(const u16* path) { return GetFileAttributesW(path) != 0xffffffffu; }

int entry(void) {
    if (ends_with_child(GetCommandLineW())) return 37;
    ExecInfo info = {sizeof(ExecInfo), 0x40};
    info.file = W("C:\\shell.exe");
    info.parameters = W("child");
    info.show = 0;
    if (!ShellExecuteExW(&info) || (u64)info.instance <= 32 || !info.process) ExitProcess(1);
    u32 code = 0;
    if (WaitForSingleObject(info.process, 30000) || !GetExitCodeProcess(info.process, &code) || code != 37)
        ExitProcess(2);
    CloseHandle(info.process);
    // A document without an association, and a URL, never leave the guest.
    if ((u64)ShellExecuteW(0, W("open"), W("C:\\shell.exe.unknownext"), 0, 0, 1) > 32) ExitProcess(3);
    if ((u64)ShellExecuteW(0, 0, W("https://example.invalid/"), 0, 0, 1) != 31) ExitProcess(4);

    if (!CreateDirectoryW(W("C:\\src"), 0) || !CreateDirectoryW(W("C:\\src\\deep"), 0) ||
        !touch(W("C:\\src\\a.txt")) || !touch(W("C:\\src\\deep\\b.txt")) || !touch(W("C:\\src\\c.log")))
        ExitProcess(5);
    FileOp op = {0, 2, W("C:\\src\0"), W("C:\\copy\0"), 0x0614};
    if (SHFileOperationW(&op) || !present(W("C:\\copy\\deep\\b.txt"))) ExitProcess(6);
    FileOp wild = {0, 2, W("C:\\src\\*.txt\0"), W("C:\\copy\\deep\0"), 0x0614};
    if (SHFileOperationW(&wild) || !present(W("C:\\copy\\deep\\a.txt"))) ExitProcess(7);
    FileOp rename = {0, 4, W("C:\\copy\\c.log\0"), W("renamed.log\0"), 0x0614};
    if (SHFileOperationW(&rename) || !present(W("C:\\copy\\renamed.log")) || present(W("C:\\copy\\c.log")))
        ExitProcess(8);
    FileOp move = {0, 1, W("C:\\copy\\renamed.log\0"), W("C:\\src\0"), 0x0614};
    if (SHFileOperationW(&move) || !present(W("C:\\src\\renamed.log"))) ExitProcess(9);
    FileOp recycle = {0, 3, W("C:\\copy\0"), 0, 0x0654};
    if (SHFileOperationW(&recycle) || present(W("C:\\copy")) || !present(W("C:\\$Recycle.Bin\\copy\\deep\\b.txt")))
        ExitProcess(10);
    FileOp erase = {0, 3, W("C:\\src\0"), 0, 0x0614};
    if (SHFileOperationW(&erase) || present(W("C:\\src"))) ExitProcess(11);
    FileOp missing = {0, 3, W("C:\\nothing\0"), 0, 0x0614};
    if (!SHFileOperationW(&missing)) ExitProcess(12);
    PRINT("shell execution and file operations OK\n");
    return 0;
}
