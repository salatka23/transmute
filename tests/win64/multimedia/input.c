// Freestanding AMD64 guest that reads the keyboard and the mouse through
// DirectInput 8 while an event script and mouse_event act on its window.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define APIS(X) \
    X("dinput8.dll", u32, DirectInput8Create, (handle,u32,const void*,void***,void*)) \
    X("xinput1_4.dll", u32, XInputGetState, (u32,void*)) \
    X("user32.dll", handle, CreateWindowExW, (u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,void*)) \
    X("user32.dll", int, SetForegroundWindow, (handle)) \
    X("user32.dll", int, GetMessageW, (void*,handle,u32,u32)) \
    X("user32.dll", u64, DispatchMessageW, (const void*)) \
    X("user32.dll", int, DestroyWindow, (handle)) \
    X("user32.dll", void, mouse_event, (u32,u32,u32,u32,u64))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct { const Guid* id; u32 offset, type, flags; } Object;
typedef struct { u32 size, object_size, flags, data_size, count; const Object* objects; } Format;
typedef struct { u32 size, header, object, how, value; } Number;
typedef struct { u32 offset, data, time, sequence; u64 app; } Record;
typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; } Message;
typedef struct { int x, y, wheel; u8 buttons[4]; } Mouse;
_Static_assert(sizeof(Object) == 24 && sizeof(Format) == 32 && sizeof(Record) == 24 && sizeof(Mouse) == 16, "layouts");

#define DIRECT(n) {n, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}}
#define DEVICE(n) {n, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}}
static const Guid input8w = {0xbf798031, 0x483a, 0x4da2, {0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00}};
static const Guid sys_mouse = DEVICE(0x6f1d2b60), sys_keyboard = DEVICE(0x6f1d2b61);
static const Guid x_axis = DIRECT(0xa36d02e0), y_axis = DIRECT(0xa36d02e1), z_axis = DIRECT(0xa36d02e2);
enum { shift_key = 0x2a, a_key = 0x1e, left_key = 0xcb, clear = 2, not_acquired = 0x8007000c, no_priority = 0x80070005 };

static Object keys[256];
static const Object mouse_parts[] = {
    {&x_axis, 0, 0x00ffff03, 0}, {&y_axis, 4, 0x00ffff03, 0}, {&z_axis, 8, 0x80ffff03, 0},
    {0, 12, 0x00ffff0c, 0}, {0, 13, 0x00ffff0c, 0}, {0, 14, 0x80ffff0c, 0}, {0, 15, 0x80ffff0c, 0},
};
static const Format keyboard_format = {32, 24, 2, 256, 256, keys}, mouse_format = {32, 24, 2, 16, 7, mouse_parts};

#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
static u32 found, kinds;
static int device_found(const u32* instance, void* context) {
    CHECK(context == &found);
    ++found;
    kinds |= 1u << (instance[9] & 0xff); // dwDevType
    return 1;
}

static u32 buffered(void* device, u32 size) {
    const Number number = {20, 16, 0, 0, size};
    return CALL(device, 6, (void*)1, &number);
}

static u32 test_keyboard(void** input, handle window) {
    static u8 state[256];
    void** keyboard = 0;
    Record records[16];
    u32 count = 16;
    CHECK(!CALL(input, 3, &sys_keyboard, &keyboard, (void*)0) && keyboard);
    CHECK(!CALL(keyboard, 11, &keyboard_format));
    CHECK(!CALL(keyboard, 13, window, 6u)); // foreground, not exclusive
    CHECK(!buffered(keyboard, 16));
    handle event = CreateEventW(0, 0, 0, 0);
    CHECK(!CALL(keyboard, 12, event));
    CHECK(CALL(keyboard, 9, 256u, state) == not_acquired);
    CHECK(!CALL(keyboard, 7) && WaitForSingleObject(event, 0) == 258);

    // The script presses and releases shift, A and the left arrow key.
    Message message;
    int down = 0;
    while (GetMessageW(&message, 0, 0, 0) > 0 && message.id != 0x111) {
        DispatchMessageW(&message);
        if (message.id != 0x100) continue;
        CHECK(!CALL(keyboard, 9, 256u, state));
        if (message.w == 0x41) CHECK(state[a_key] == 0x80 && state[shift_key] == 0x80 && !state[left_key]);
        if (message.w == 0x25) CHECK(state[left_key] == 0x80 && !state[a_key] && !state[0x4b]);
        ++down;
    }
    CHECK(down == 3 && WaitForSingleObject(event, 0) == 0);
    CHECK(!CALL(keyboard, 10, 24u, records, &count, 1u) && count == 6); // peek
    count = 16;
    CHECK(!CALL(keyboard, 10, 24u, records, &count, 0u) && count == 6);
    static const u8 order[6][2] = {
        {shift_key, 0x80}, {a_key, 0x80}, {a_key, 0}, {shift_key, 0}, {left_key, 0x80}, {left_key, 0}};
    for (u32 i = 0; i < 6; ++i) {
        CHECK(records[i].offset == order[i][0] && records[i].data == order[i][1]);
        CHECK(!i || (int)(records[i].sequence - records[i - 1].sequence) > 0);
    }
    count = 16;
    CHECK(!CALL(keyboard, 10, 24u, records, &count, 0u) && !count);
    CHECK(!CALL(keyboard, 9, 256u, state));
    for (u32 i = 0; i < 256; ++i) CHECK(!state[i]);
    CHECK(!CALL(keyboard, 8) && CALL(keyboard, 8) == 1);
    CHECK(!CALL(keyboard, 12, (void*)0) && CloseHandle(event));
    CHECK(!CALL(keyboard, 2));
    return 0;
}

static u32 test_mouse(void** input, handle window) {
    void** mouse = 0;
    void** rival = 0;
    Mouse state;
    Record records[16];
    u32 count = 16;
    CHECK(!CALL(input, 3, &sys_mouse, &mouse, (void*)0) && !CALL(input, 3, &sys_mouse, &rival, (void*)0));
    CHECK(!CALL(mouse, 11, &mouse_format) && !CALL(rival, 11, &mouse_format));
    CHECK(!CALL(mouse, 13, window, 5u) && !CALL(rival, 13, window, 5u)); // foreground, exclusive
    CHECK(!buffered(mouse, 16));
    CHECK(!CALL(mouse, 7) && CALL(rival, 7) == no_priority);

    mouse_event(1, (u32)-12, 7, 0, 0);
    mouse_event(2, 0, 0, 0, 0);
    mouse_event(0x800, 0, 0, (u32)-120, 0);
    CHECK(!CALL(mouse, 9, 16u, &state));
    CHECK(state.x == -12 && state.y == 7 && state.wheel == -120 && state.buttons[0] == 0x80 && !state.buttons[1]);
    CHECK(!CALL(mouse, 9, 16u, &state)); // movement is relative to the last look
    CHECK(!state.x && !state.y && !state.wheel && state.buttons[0] == 0x80);
    mouse_event(4, 0, 0, 0, 0);
    CHECK(!CALL(mouse, 9, 16u, &state) && !state.buttons[0]);
    CHECK(!CALL(mouse, 10, 24u, records, &count, 0u) && count == 5);
    static const int moves[5][2] = {{0, -12}, {4, 7}, {12, 0x80}, {8, -120}, {12, 0}};
    for (u32 i = 0; i < 5; ++i) CHECK((int)records[i].offset == moves[i][0] && (int)records[i].data == moves[i][1]);
    CHECK(records[0].sequence == records[1].sequence); // one action

    CHECK(!CALL(mouse, 8) && !CALL(rival, 7) && !CALL(rival, 8));
    CHECK(!CALL(mouse, 2) && !CALL(rival, 2));
    return 0;
}

static u32 test(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    for (u32 i = 0; i < 256; ++i) keys[i] = (Object){0, i, 0x8000000cu | i << 8, 0};
    void** input = 0;
    u8 pad[16];
    CHECK(DirectInput8Create(GetModuleHandleW(0), 0x700, &input8w, &input, 0) == 0x80070481 && !input);
    CHECK(!DirectInput8Create(GetModuleHandleW(0), 0x800, &input8w, &input, 0) && input);
    // One mouse, one keyboard and no game controllers.
    CHECK(!CALL(input, 4, 0u, device_found, &found, 0u) && found == 2 && kinds == (1u << 0x12 | 1u << 0x13));
    found = 0;
    CHECK(!CALL(input, 4, 4u, device_found, &found, 1u) && !found);
    CHECK(XInputGetState(0, pad) == 1167 && XInputGetState(4, pad) == 160);

    handle window = CreateWindowExW(0, W("STATIC"), W("Input"), 0x10cf0000, 50, 50, 300, 200, 0, 0, 0, 0);
    CHECK(window && SetForegroundWindow(window));
    u32 line = test_keyboard(input, window);
    if (!line) line = test_mouse(input, window);
    CHECK(DestroyWindow(window) && !CALL(input, 2));
    return line;
}

void entry(void) {
    const u32 line = test();
    if (!line) PRINT("read the keyboard and the mouse\n");
    ExitProcess(line);
}
