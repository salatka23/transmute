#include "api.h"

typedef struct {
    u32 style;
    u64 (*proc)(handle,u32,u64,u64);
    int cls_extra, wnd_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 message; u64 w,l; u32 time; int x,y; u32 reserved; } msg;
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int PeekMessageW(msg*,handle,u32,u32,u32);
IMPORT int DestroyWindow(handle);
IMPORT handle GlobalAlloc(u32,u64);
IMPORT void* GlobalLock(handle);
IMPORT int GlobalUnlock(handle);
IMPORT handle GlobalFree(handle);
IMPORT u64 GlobalSize(handle);

IMPORT u32 RegisterClipboardFormatW(const u16*);
IMPORT u32 RegisterClipboardFormatA(const char*);
IMPORT int GetClipboardFormatNameW(u32,u16*,int);
IMPORT int AddClipboardFormatListener(handle);
IMPORT int RemoveClipboardFormatListener(handle);
IMPORT u32 GetClipboardSequenceNumber(void);
IMPORT handle GetClipboardOwner(void);
IMPORT handle GetOpenClipboardWindow(void);
IMPORT int OpenClipboard(handle);
IMPORT int CloseClipboard(void);
IMPORT int EmptyClipboard(void);
IMPORT handle SetClipboardData(u32,handle);
IMPORT handle GetClipboardData(u32);
IMPORT int IsClipboardFormatAvailable(u32);
IMPORT int CountClipboardFormats(void);
IMPORT u32 EnumClipboardFormats(u32);
IMPORT handle SetClipboardViewer(handle);
IMPORT int ChangeClipboardChain(handle,handle);
IMPORT handle GetClipboardViewer(void);

static u64 proc(handle h,u32 id,u64 w,u64 l) { return DefWindowProcW(h,id,w,l); }
static window_class cls;
static const u16 text[] = L"Local only \u03a9\r\n";
static u32 other_thread(void* unused) {
    (void)unused;
    return !OpenClipboard(0) && !CloseClipboard() && !GetClipboardData(13) ? 58 : 2;
}

int entry(void) {
    const u32 custom = RegisterClipboardFormatW(W("Example.Format"));
    if (custom < 0xc000 || custom > 0xffff || RegisterClipboardFormatA("example.FORMAT") != custom) return 1;
    u16 name[20];
    if (GetClipboardFormatNameW(custom,name,20) != 14 || name[0] != 'E' || name[13] != 't' || name[14] != 0 ||
        RegisterClipboardFormatW(W("Other")) == custom || CountClipboardFormats() || EmptyClipboard()) return 2;
    cls.proc = proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("GuestClipboard");
    if (!RegisterClassW(&cls)) return 3;
    handle window = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,0,0,50,50,0,0,cls.instance,0);
    if (!window || !AddClipboardFormatListener(window)) return 4;
    if (SetClipboardViewer(window) || GetClipboardViewer() != window || !ChangeClipboardChain(window,0) ||
        GetClipboardViewer()) return 5;
    handle block = GlobalAlloc(0x42,sizeof(text));
    u16* target = GlobalLock(block);
    if (!block || !target) return 6;
    for (unsigned i = 0; i < sizeof(text)/sizeof(u16); ++i) target[i] = text[i];
    GlobalUnlock(block);
    if (!OpenClipboard(0) || !EmptyClipboard() || SetClipboardData(13,block) || !CloseClipboard()) return 7;
    const u32 serial = GetClipboardSequenceNumber();
    if (!OpenClipboard(window) || GetOpenClipboardWindow() != window || !EmptyClipboard() ||
        GetClipboardOwner() != window || SetClipboardData(13,block) != block ||
        CountClipboardFormats() != 1 || EnumClipboardFormats(0) != 13 || EnumClipboardFormats(13)) return 8;
    handle worker = CreateThread(0,0,other_thread,0,0,0);
    u32 code = 0;
    if (!worker || WaitForSingleObject(worker,3000) || !GetExitCodeThread(worker,&code) ||
        code != 58 || !CloseHandle(worker)) return 9;
    if (!CloseClipboard() || GetOpenClipboardWindow() || serial == GetClipboardSequenceNumber() ||
        !IsClipboardFormatAvailable(13) || GetClipboardData(13)) return 10;
    msg message;
    if (!PeekMessageW(&message,window,0x31d,0x31d,1) || message.message != 0x31d) return 11;
    if (!RemoveClipboardFormatListener(window) || !OpenClipboard(window)) return 12;
    handle copy = GetClipboardData(13);
    const u16* read = GlobalLock(copy);
    if (!read || GlobalSize(copy) < sizeof(text)) return 13;
    for (unsigned i = 0; i < sizeof(text)/sizeof(u16); ++i) if (read[i] != text[i]) return 14;
    GlobalUnlock(copy);
    // Closing the clipboard added the other text formats.
    static const char narrow[] = "Local only \xce\xa9\r\n";
    if (CountClipboardFormats() != 4 || EnumClipboardFormats(13) != 16 || EnumClipboardFormats(16) != 1 ||
        EnumClipboardFormats(1) != 7 || EnumClipboardFormats(7)) return 17;
    handle ansi = GetClipboardData(1);
    const char* converted = GlobalLock(ansi);
    if (!converted || GlobalSize(ansi) != sizeof(narrow) || GetClipboardData(1) != ansi) return 18;
    for (unsigned i = 0; i < sizeof(narrow); ++i) if (converted[i] != narrow[i]) return 19;
    GlobalUnlock(ansi);
    const u32* language = GlobalLock(GetClipboardData(16));
    if (!language || *language != 0x409 || GetClipboardData(2)) return 20;
    GlobalUnlock(GetClipboardData(16));
    if (GlobalFree(copy) != copy || !EmptyClipboard() || IsClipboardFormatAvailable(13) ||
        IsClipboardFormatAvailable(1) || GlobalLock(block) || !CloseClipboard() || !DestroyWindow(window)) return 15;
    return PRINT("Guest clipboard, ownership and notifications OK\n") ? 0 : 16;
}
