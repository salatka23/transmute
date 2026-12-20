// Owned Win64 launcher. CreateProcessW must carry the quoted path, arguments
// and inherited standard handles into a child with a managed entry point.
#include "api.h"

struct security { u32 size; void* descriptor; int inherit; };
struct startup { u32 size, unused[14], flags; u64 reserved[2]; handle in, out, err; };
struct process { handle process, thread; u32 pid, tid; };
_Static_assert(sizeof(struct startup) == 104 && sizeof(struct process) == 24, "Win64 ABI");

IMPORT int CreatePipe(handle*,handle*,struct security*,u32);
IMPORT int SetHandleInformation(handle,u32,u32);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,struct startup*,struct process*);
IMPORT int GetExitCodeProcess(handle,u32*);

unsigned entry(void) {
    static struct startup si;
    static struct process child;
    struct security attr = {sizeof(attr),0,1};
    static u16 command[] = L"\"C:\\程序集 Ω\\mixed app.exe\" 3 \"α β 🚀\"";
    handle input, output, error;
    if (!CreatePipe(&si.in,&input,&attr,0) || !CreatePipe(&output,&si.out,&attr,0) ||
        !CreatePipe(&error,&si.err,&attr,0)) return 1;
    if (!SetHandleInformation(input,1,0) || !SetHandleInformation(output,1,0) ||
        !SetHandleInformation(error,1,0)) return 2;
    si.size = sizeof(si);
    si.flags = 0x100;
    if (!CreateProcessW(0,command,0,0,1,0x08000000,0,0,&si,&child)) return 3;
    if (!CloseHandle(si.in) || !CloseHandle(si.out) || !CloseHandle(si.err) || !CloseHandle(input)) return 4;
    if (WaitForSingleObject(child.process,10000)) return 5;
    u32 status, n;
    if (!GetExitCodeProcess(child.process,&status) || status != 114) return 6;
    if (!CloseHandle(child.process) || !CloseHandle(child.thread)) return 7;
    // Force short reads across UTF-8 code points. The outer verifier checks
    // the exact reassembled byte stream against independent expected text.
    char bytes[5];
    while (ReadFile(output,bytes,sizeof(bytes),&n,0)) {
        if (!n || !print_text(bytes,n)) return 8;
    }
    if (GetLastError() != 109 || !CloseHandle(output)) return 9;
    if (ReadFile(error,bytes,sizeof(bytes),&n,0) || GetLastError() != 109 || !CloseHandle(error)) return 10;
    return 0;
}
