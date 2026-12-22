// USER32 odds and ends: character classes and OEM text, window stations,
// keyboard names, and window, input and session queries.
#include "api.h"

typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu, *name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { u32 size; rect window, client; u32 style, ex_style, status, border_x, border_y; u16 type, version; } window_info;
typedef struct { u32 size, flags; handle active, focus, capture, menu, move, caret; rect caret_rect; } thread_info;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT int DestroyWindow(handle);
IMPORT handle GetActiveWindow(void);
IMPORT handle GetFocus(void);
IMPORT int IsWindowVisible(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT int SetPropW(handle, const u16*, handle);
IMPORT int IsCharAlphaW(u16);
IMPORT int IsCharAlphaNumericW(u16);
IMPORT int IsCharLowerW(u16);
IMPORT int IsCharUpperW(u16);
IMPORT int IsCharAlphaA(char);
IMPORT u16 *CharNextW(const u16*);
IMPORT u16 *CharPrevW(const u16*, const u16*);
IMPORT char *CharNextExA(u16, const char*, u32);
IMPORT char *CharUpperA(char*);
IMPORT char *CharLowerA(char*);
IMPORT u32 CharUpperBuffA(char*, u32);
IMPORT u32 CharLowerBuffA(char*, u32);
IMPORT int CharToOemW(const u16*, char*);
IMPORT int CharToOemBuffW(const u16*, char*, u32);
IMPORT int CharToOemA(const char*, char*);
IMPORT int OemToCharW(const char*, u16*);
IMPORT int OemToCharBuffW(const char*, u16*, u32);
IMPORT int OemToCharBuffA(const char*, char*, u32);
IMPORT handle GetProcessWindowStation(void);
IMPORT handle GetThreadDesktop(u32);
IMPORT int GetUserObjectInformationW(handle, int, void*, u32, u32*);
IMPORT handle CreateDesktopW(const u16*, const u16*, void*, u32, u32, void*);
IMPORT handle OpenDesktopW(const u16*, u32, int, u32);
IMPORT handle OpenInputDesktop(u32, int, u32);
IMPORT int CloseDesktop(handle);
IMPORT int CloseWindowStation(handle);
IMPORT u16 VkKeyScanW(u16);
IMPORT u16 VkKeyScanExW(u16, handle);
IMPORT int GetKeyNameTextW(u32, u16*, int);
IMPORT int GetKeyboardLayoutNameA(char*);
IMPORT handle LoadKeyboardLayoutA(const char*, u32);
IMPORT handle ActivateKeyboardLayout(handle, u32);
IMPORT handle GetTopWindow(handle);
IMPORT handle ChildWindowFromPoint(handle, u64);
IMPORT handle RealChildWindowFromPoint(handle, u64);
IMPORT handle WindowFromDC(handle);
IMPORT int GetWindowInfo(handle, window_info*);
IMPORT u32 RealGetWindowClassW(handle, u16*, u32);
IMPORT handle GetShellWindow(void);
IMPORT int ShowWindowAsync(handle, int);
IMPORT int ShowOwnedPopups(handle, int);
IMPORT int IsHungAppWindow(handle);
IMPORT int GetLayeredWindowAttributes(handle, u32*, u8*, u32*);
IMPORT int SetLayeredWindowAttributes(handle, u32, u8, u32);
IMPORT int RegisterTouchWindow(handle, u32);
IMPORT int IsTouchWindow(handle, u32*);
IMPORT int UnregisterTouchWindow(handle);
IMPORT int SetWindowDisplayAffinity(handle, u32);
IMPORT int GetWindowDisplayAffinity(handle, u32*);
IMPORT int DragDetect(handle, u64);
IMPORT int EnumPropsExW(handle, void*, u64);
IMPORT int EnumPropsA(handle, void*);
IMPORT int GetLastInputInfo(u32*);
IMPORT u32 GetGuiResources(handle, u32);
IMPORT int SetCaretBlinkTime(u32);
IMPORT u32 GetCaretBlinkTime(void);
IMPORT int SetSysColors(int, const int*, const u32*);
IMPORT u32 GetSysColor(int);
IMPORT int GetGUIThreadInfo(u32, thread_info*);
IMPORT handle RegisterDeviceNotificationW(handle, void*, u32);
IMPORT int UnregisterDeviceNotification(handle);
IMPORT int GetTouchInputInfo(handle, u32, void*, int);
IMPORT int WinHelpW(handle, const u16*, u32, u64);
IMPORT int GetProcessDefaultLayout(u32*);
IMPORT int BlockInput(int);

static int color_changes;
static u64 __stdcall proc(handle w, u32 m, u64 wp, u64 lp) {
    if (m == 0x15) ++color_changes; // WM_SYSCOLORCHANGE
    return DefWindowProcW(w, m, wp, lp);
}

static int same(const u16 *a, const char *b) {
    while (*a && *a == (u16)*b) { ++a; ++b; }
    return *a == (u16)*b;
}
static int same_bytes(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int props_seen;
static u64 data_sum;
static int __stdcall each_prop(handle w, u16 *name, handle data, u64 extra) {
    (void)w; (void)name;
    ++props_seen;
    data_sum += (u64)data + extra;
    return 1;
}
static int __stdcall each_prop_a(handle w, char *name, handle data) {
    (void)w; (void)data;
    return name[0] == 'K' ? 7 : 0;
}

static const u16 class_name[] = {'M', 'i', 's', 'c', 0};
static const u16 button_class[] = {'B', 'U', 'T', 'T', 'O', 'N', 0};

int entry(void) {
    // Character classes and stepping.
    if (!IsCharAlphaW(0xe9) || IsCharAlphaW('5') || !IsCharAlphaNumericW('5') || IsCharAlphaNumericW('-')) return 1;
    if (!IsCharLowerW(0x3b1) || IsCharLowerW(0x391) || !IsCharUpperW(0x391) || IsCharAlphaA((char)0xc3)) return 2;
    static const u16 combined[] = {'e', 0x301, 'x', 0xd83d, 0xde00, 0};
    if (CharNextW(combined) != combined + 2 || CharNextW(combined + 3) != combined + 5 ||
        CharNextW(combined + 5) != combined + 5 || CharPrevW(combined, combined + 2) != combined ||
        CharPrevW(combined, combined + 5) != combined + 3) return 3;
    static const char utf8[] = "\xc3\xa9t\xc3\xa9";
    if (CharNextExA(65001, utf8, 0) != utf8 + 2 || CharNextExA(1252, utf8, 0) != utf8 + 1) return 4;
    char text[] = "CAF\xc3\x89 Ok";
    if (CharLowerA(text) != text || !same_bytes(text, "caf\xc3\xa9 ok")) return 5;
    if (CharUpperBuffA(text, 3) != 3 || !same_bytes(text, "CAF\xc3\xa9 ok")) return 6;
    if ((u64)CharUpperA((char*)(u64)'q') != 'Q' || (u64)CharLowerA((char*)(u64)'Q') != 'q') return 7;
    if (CharUpperBuffA(text, sizeof(text) - 1) != sizeof(text) - 1 || !same_bytes(text, "CAF\xc3\x89 OK")) return 8;
    if (CharLowerBuffA(text, sizeof(text) - 1) != sizeof(text) - 1 || !same_bytes(text, "caf\xc3\xa9 ok")) return 8;

    // OEM text is UTF-8 here.
    char oem[16] = {0};
    static const u16 wide_cafe[] = {'c', 'a', 'f', 0xe9, 0};
    if (!CharToOemW(wide_cafe, oem) || !same_bytes(oem, "caf\xc3\xa9")) return 9;
    char narrow[4] = {'x', 'x', 'x', 'x'};
    if (!CharToOemBuffW(wide_cafe, narrow, 4) || narrow[2] != 'f' || narrow[3] != 'x') return 10; // é needs 2 bytes
    u16 back[8] = {0};
    if (!OemToCharW(oem, back) || !same(back, "caf\xe9") ) {
        if (back[3] != 0xe9 || back[4]) return 11;
    }
    u16 counted[8] = {0};
    if (!OemToCharBuffW("ab\xc3\xa9", counted, 4) || counted[2] != 0xe9 || counted[3]) return 12;
    char copied[8] = {0};
    if (!OemToCharBuffA("hello", copied, 3) || copied[2] != 'l' || copied[3]) return 13;
    if (!CharToOemA("plain", copied) || !same_bytes(copied, "plain")) return 14;

    // Window stations and desktops.
    handle station = GetProcessWindowStation(), desk = GetThreadDesktop(GetCurrentThreadId());
    u16 name[32];
    u32 needed = 0;
    if (!station || !desk || !GetUserObjectInformationW(station, 2, name, sizeof(name), &needed) ||
        !same(name, "WinSta0") || needed != 16) return 15;
    if (!GetUserObjectInformationW(desk, 3, name, sizeof(name), &needed) || !same(name, "Desktop")) return 16;
    SetLastError(0);
    if (GetUserObjectInformationW(desk, 2, name, 4, &needed) || GetLastError() != 122 || needed != 16) return 17;
    u32 flags[3];
    if (!GetUserObjectInformationW(station, 1, flags, sizeof(flags), &needed) || flags[2] != 1) return 18; // WSF_VISIBLE
    if (CloseDesktop(desk) || CloseWindowStation(station)) return 19; // in use by this thread and process
    static const u16 side[] = {'S', 'i', 'd', 'e', 0};
    handle created = CreateDesktopW(side, 0, 0, 0, 0x10000000, 0);
    handle opened = OpenDesktopW(side, 0, 0, 0x10000000);
    handle input = OpenInputDesktop(0, 0, 0x100);
    if (!created || !opened || created == opened || !input) return 20;
    if (!GetUserObjectInformationW(opened, 2, name, sizeof(name), &needed) || !same(name, "Side")) return 21;
    if (!CloseDesktop(created) || !CloseDesktop(opened) || CloseDesktop(opened) || !CloseDesktop(input)) return 22;
    if (OpenDesktopW(side, 0, 0, 0)) return 23;

    // Keyboard layout names.
    if (VkKeyScanW('a') != 'A' || VkKeyScanW('A') != 0x141 || VkKeyScanW('!') != 0x131 ||
        VkKeyScanExW(0x0d, 0) != 0x0d || VkKeyScanW(0x263a) != 0xffff) return 24;
    u16 key[32];
    if (GetKeyNameTextW(0x1e << 16, key, 32) != 1 || !same(key, "A")) return 25;
    if (GetKeyNameTextW((0x1d << 16) | (1 << 24), key, 32) != 10 || !same(key, "Right Ctrl")) return 26;
    if (GetKeyNameTextW((0x1d << 16) | (3 << 24), key, 32) != 4 || !same(key, "Ctrl")) return 27;
    if (GetKeyNameTextW(0x3c << 16, key, 32) != 2 || !same(key, "F2")) return 28;
    if (GetKeyNameTextW(0x39 << 16, key, 3) != 2 || !same(key, "Sp")) return 29;
    char layout[9];
    if (!GetKeyboardLayoutNameA(layout) || !same_bytes(layout, "00000409")) return 30;
    handle us = LoadKeyboardLayoutA("00000409", 1);
    if (!us || ActivateKeyboardLayout(us, 0) != us || LoadKeyboardLayoutA("00000407", 1)) return 31;

    // Windows.
    window_class cls = {0, proc, 0, 0, 0, 0, 0, 0, 0, class_name};
    if (!RegisterClassW(&cls)) return 32;
    handle main = CreateWindowExW(0x80000, class_name, class_name, 0x10cf0000, 10, 20, 300, 200, 0, 0, 0, 0);
    handle child = CreateWindowExW(0, button_class, class_name, 0x50000000, 5, 5, 50, 20, main, (handle)7, 0, 0);
    handle hidden = CreateWindowExW(0, button_class, class_name, 0x40000000, 100, 5, 50, 20, main, (handle)8, 0, 0);
    handle popup = CreateWindowExW(0, class_name, class_name, 0x90000000, 50, 50, 80, 60, main, 0, 0, 0);
    if (!main || !child || !hidden || !popup) return 33;
    if (GetTopWindow(main) != child && GetTopWindow(main) != hidden) return 34;
    if (!GetTopWindow(0)) return 35;
    if (ChildWindowFromPoint(main, 6 | (6ull << 32)) != child || ChildWindowFromPoint(main, 110 | (6ull << 32)) != hidden ||
        RealChildWindowFromPoint(main, 110 | (6ull << 32)) != main) return 36;
    handle dc = GetDC(child);
    if (WindowFromDC(dc) != child || !ReleaseDC(child, dc)) return 37;
    window_info info = {sizeof(info)};
    if (!GetWindowInfo(main, &info) || info.window.left != 10 || info.window.top != 20 ||
        info.style != 0x14cf0000 || info.ex_style != 0x80100) return 38; // with WS_CLIPSIBLINGS, WS_EX_WINDOWEDGE
    u16 real[16];
    if (RealGetWindowClassW(child, real, 16) != 6 || !same(real, "Button")) {
        if (!same(real, "BUTTON")) return 39;
    }
    if (GetShellWindow() || IsHungAppWindow(main)) return 40;
    if (!ShowOwnedPopups(main, 0) || IsWindowVisible(popup)) return 41;
    if (!ShowOwnedPopups(main, 1) || !IsWindowVisible(popup)) return 42;
    if (!ShowWindowAsync(hidden, 5) || !IsWindowVisible(hidden)) return 43;
    u32 key_color = 0, layer = 0;
    u8 alpha = 0;
    if (GetLayeredWindowAttributes(main, &key_color, &alpha, &layer)) return 44;
    if (!SetLayeredWindowAttributes(main, 0xff00ff, 128, 3) || !GetLayeredWindowAttributes(main, &key_color, &alpha, &layer) ||
        key_color != 0xff00ff || alpha != 128 || layer != 3) return 45;
    u32 touch = 9;
    if (IsTouchWindow(main, &touch) || !RegisterTouchWindow(main, 2) || !IsTouchWindow(main, &touch) || touch != 2 ||
        !UnregisterTouchWindow(main) || IsTouchWindow(main, 0)) return 46;
    u32 affinity = 9;
    if (!SetWindowDisplayAffinity(main, 0x11) || !GetWindowDisplayAffinity(main, &affinity) || affinity != 0x11 ||
        SetWindowDisplayAffinity(child, 1)) return 47;
    if (DragDetect(main, 0)) return 48; // the left button is up
    static const u16 first[] = {'O', 'n', 'e', 0}, second[] = {'K', 'e', 'y', 0};
    if (EnumPropsExW(main, (void*)each_prop, 100) != -1) return 49;
    SetPropW(main, first, (handle)1);
    SetPropW(main, second, (handle)2);
    if (EnumPropsExW(main, (void*)each_prop, 100) != 1 || props_seen != 2 || data_sum != 203) return 50;
    int a_result = EnumPropsA(main, (void*)each_prop_a);
    if (a_result != 0 && a_result != 7) return 51;

    // Session and input state.
    u32 last[2] = {8, 0};
    if (!GetLastInputInfo(last) || GetGuiResources((handle)-1, 1) < 4 || GetGuiResources((handle)-1, 9)) return 52;
    if (!SetCaretBlinkTime(250) || GetCaretBlinkTime() != 250 || !SetCaretBlinkTime(530)) return 53;
    const int index = 5;
    const u32 pink = 0xff80ff, white = 0xffffff;
    if (!SetSysColors(1, &index, &pink) || GetSysColor(5) != pink || color_changes < 2) return 54;
    SetSysColors(1, &index, &white);
    thread_info gui = {sizeof(gui)};
    if (!GetGUIThreadInfo(0, &gui)) return 55;
    if (gui.active != GetActiveWindow() || gui.focus != GetFocus()) return 62;
    if (GetGUIThreadInfo(0x7777, &gui)) return 63;
    struct { u32 size, type, reserved; u8 guid[16]; u16 name[1]; } filter = {sizeof(filter), 5};
    handle note = RegisterDeviceNotificationW(main, &filter, 0);
    if (!note || !UnregisterDeviceNotification(note) || UnregisterDeviceNotification(note)) return 56;
    if (GetTouchInputInfo((handle)1, 1, 0, 48)) return 57;
    static const u16 help[] = {'a', '.', 'h', 'l', 'p', 0};
    if (WinHelpW(main, help, 3, 0) || !WinHelpW(main, help, 2, 0)) return 58;
    u32 direction = 9;
    if (!GetProcessDefaultLayout(&direction) || direction || BlockInput(1)) return 59;
    if (!DestroyWindow(main)) return 60;
    return PRINT("GUI user32 miscellany OK\n") ? 0 : 61;
}
