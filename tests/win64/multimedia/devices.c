// Freestanding AMD64 guest that has devices to itself: raw input without
// messages, DirectInput in exclusive mode, and game controllers through
// XInput, DirectInput and winmm. It makes the input up itself, with
// SendInput and with the file that the runner reads controllers from; an
// event script presses one more key.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define CALLED(x) do { const u32 line_ = (x); if (line_) return line_; } while (0)
#define APIS(X) \
    X("dinput8.dll", u32, DirectInput8Create, (handle,u32,const void*,void***,void*)) \
    X("dinput.dll", u32, DirectInputCreateA, (handle,u32,void***,void*)) \
    X("xinput1_4.dll", u32, XInputGetState, (u32,void*)) \
    X("xinput1_4.dll", u32, XInputSetState, (u32,const void*)) \
    X("xinput1_4.dll", u32, XInputGetCapabilities, (u32,u32,void*)) \
    X("xinput1_4.dll", u32, XInputGetBatteryInformation, (u32,u8,u8*)) \
    X("xinput1_4.dll", u32, XInputGetKeystroke, (u32,u32,void*)) \
    X("xinput1_4.dll", void, XInputEnable, (int)) \
    X("winmm.dll", u32, joyGetNumDevs, (void)) \
    X("winmm.dll", u32, joyGetDevCapsW, (u64,void*,u32)) \
    X("winmm.dll", u32, joyGetPos, (u32,void*)) \
    X("winmm.dll", u32, joyGetPosEx, (u32,void*)) \
    X("user32.dll", handle, CreateWindowExW, (u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,void*)) \
    X("user32.dll", int, SetForegroundWindow, (handle)) \
    X("user32.dll", u64, DispatchMessageW, (const void*)) \
    X("user32.dll", int, PeekMessageW, (void*,handle,u32,u32,u32)) \
    X("user32.dll", int, PostMessageW, (handle,u32,u64,u64)) \
    X("user32.dll", int, DestroyWindow, (handle)) \
    X("user32.dll", short, GetAsyncKeyState, (int)) \
    X("user32.dll", int, SetCursorPos, (int,int)) \
    X("user32.dll", handle, LoadCursorW, (handle,const u16*)) \
    X("user32.dll", handle, SetCursor, (handle)) \
    X("user32.dll", int, GetCursorInfo, (void*)) \
    X("user32.dll", u32, SendInput, (u32,const void*,int)) \
    X("user32.dll", int, RegisterRawInputDevices, (const void*,u32,u32)) \
    X("user32.dll", u32, GetRegisteredRawInputDevices, (void*,u32*,u32)) \
    X("user32.dll", u32, GetRawInputDeviceList, (void*,u32*,u32)) \
    X("user32.dll", u32, GetRawInputDeviceInfoW, (handle,u32,void*,u32*)) \
    X("user32.dll", u32, GetRawInputData, (u64,u32,void*,u32*,u32)) \
    X("user32.dll", u32, GetRawInputBuffer, (void*,u32*,u32))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; } Message;
typedef struct { u16 page, usage; u32 flags; handle target; } Registration;
typedef struct { u32 type, size; handle device; u64 w; } Header;
typedef struct {
    Header head;
    union {
        struct { u16 flags, pad, buttons, data; u32 raw; int x, y; u32 extra; } mouse;
        struct { u16 code, flags, reserved, key; u32 message, extra; } key;
    };
} Raw;
typedef struct { u32 type, pad; union { struct { int x, y; u32 data, flags, time; u64 extra; } mouse; struct { u16 key, scan; u32 flags, time; u64 extra; } key; }; } Input;
typedef struct { u32 size, flags; handle cursor; int x, y; } CursorInfo;
_Static_assert(sizeof(Raw) == 48 && sizeof(Input) == 40 && sizeof(Registration) == 16 && sizeof(CursorInfo) == 24, "layouts");
enum { wm_input = 0xff, key_down = 0x100, key_up = 0x101, mouse_move = 0x200, button_down = 0x201, button_up = 0x202 };
enum { none = 0, no_legacy = 0x30, removal = 1 };

static void press(u16 key, int up) {
    Input i = {1, 0, {.key = {key, 0x1e, up ? 2 : 0, 0, 0}}};
    SendInput(1, &i, sizeof i);
}
static void move(int x, int y, u32 flags) {
    Input i = {0, 0, {.mouse = {x, y, 0, flags, 0, 0}}};
    SendInput(1, &i, sizeof i);
}

// The next message about input, or zero.
static Message last;
static u32 next(void) {
    while (PeekMessageW(&last, 0, 0, 0, 1)) {
        if (last.id == wm_input || (last.id >= key_down && last.id <= 0x109) || (last.id >= mouse_move && last.id <= 0x20e)) return last.id;
        DispatchMessageW(&last);
    }
    return 0;
}
static u32 raw(Raw* r) {
    u32 size = 0;
    CHECK(!GetRawInputData(last.l, 0x10000003, 0, &size, sizeof(Header)) && size && size <= sizeof *r);
    CHECK(GetRawInputData(last.l, 0x10000003, r, &size, sizeof(Header)) == size && r->head.size == size);
    return 0;
}
static int enroll(u32 flags, handle target) {
    const Registration both[2] = {{1, 2, flags, target}, {1, 6, flags, target}};
    return RegisterRawInputDevices(both, 2, sizeof both[0]);
}

static u32 test_raw(handle window) {
    Raw r;
    struct { handle device; u32 type; } list[8];
    u32 count = 8;
    CHECK(GetRawInputDeviceList(list, &count, 16) == 2 && list[0].type + list[1].type == 1);
    const handle keyboard = list[0].type == 1 ? list[0].device : list[1].device;
    static u16 name[128];
    count = 128;
    CHECK(GetRawInputDeviceInfoW(keyboard, 0x20000007, name, &count) > 10 && name[0] == '\\');
    u32 about[8];
    count = sizeof about;
    CHECK(GetRawInputDeviceInfoW(keyboard, 0x2000000b, about, &count) == 32 && about[1] == 1);

    CHECK(enroll(none, 0));
    Registration told[4];
    count = 4;
    CHECK(GetRegisteredRawInputDevices(told, &count, 16) == 2 && told[0].usage == 2 && told[1].usage == 6);

    // The script presses a key of the keyboard. The device speaks first,
    // then come the messages.
    CHECK(next() == wm_input);
    CALLED(raw(&r));
    CHECK(r.head.device == keyboard && r.key.key == 'B' && r.key.code == 0x30 && !r.key.flags && next() == key_down);
    CHECK(next() == wm_input);
    CALLED(raw(&r));
    CHECK(r.key.flags == 1 && next() == key_up && !next());

    CHECK(SetCursorPos(150, 150) && next() == mouse_move && !next());
    move(5, -3, 1);
    CHECK(next() == wm_input && last.window == window && !last.w);
    CALLED(raw(&r));
    CHECK(!r.head.type && r.mouse.x == 5 && r.mouse.y == -3 && !r.mouse.buttons);
    CHECK(next() == mouse_move && !next());
    press('A', 0);
    CHECK(next() == wm_input);
    CALLED(raw(&r));
    CHECK(r.head.type == 1 && r.key.code == 0x1e && !r.key.flags && r.key.key == 'A' && r.key.message == key_down);
    CHECK(next() == key_down && last.w == 'A');
    press('A', 1);
    CHECK(next() == wm_input);
    CALLED(raw(&r));
    CHECK(r.key.flags == 1 && r.key.message == key_up && next() == key_up && !next());

    // Without messages.
    CHECK(enroll(no_legacy, 0));
    press('A', 0);
    move(0, 0, 2);
    CHECK(GetAsyncKeyState('A') < 0 && GetAsyncKeyState(1) < 0);
    CHECK(next() == wm_input && next() == wm_input);
    CALLED(raw(&r));
    CHECK(r.mouse.buttons == 1 && !next());
    PostMessageW(window, key_down, 'Z', 0); // not from the device
    CHECK(next() == key_down && last.w == 'Z');
    press('A', 1);
    move(0, 0, 4);
    CHECK(next() == wm_input && next() == wm_input && !next() && GetAsyncKeyState('A') >= 0);

    // All at once, without looking at messages.
    for (int i = 1; i < 6; ++i) move(i, 0, 1);
    static Raw many[8];
    count = 0;
    CHECK(!GetRawInputBuffer(0, &count, sizeof(Header)) && count == 48);
    count = sizeof many;
    CHECK(GetRawInputBuffer(many, &count, sizeof(Header)) == 5 && many[0].mouse.x == 1 && many[4].mouse.x == 5 && !next());

    CHECK(enroll(removal, 0));
    press('A', 0);
    press('A', 1);
    CHECK(next() == key_down && next() == key_up && !next());
    return 0;
}

typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct { const Guid* id; u32 offset, type, flags; } Object;
typedef struct { u32 size, object_size, flags, data_size, count; const Object* objects; } Format;
typedef struct { u32 size, header, object, how, value; } Number;
typedef struct { u32 size, header, object, how; int low, high; } Range;
typedef struct { u32 offset, data, time, sequence; u64 app; } Record;
typedef struct { u32 size; Guid instance, product; u32 type; u16 name[260], product_name[260]; Guid driver; u16 page, usage; } Device;
_Static_assert(sizeof(Device) == 1100, "layouts");
#define DIRECT(n) {n, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}}
#define DEVICE(n) {n, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}}
static const Guid input8w = {0xbf798031, 0x483a, 0x4da2, {0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00}};
static const Guid sys_mouse = DEVICE(0x6f1d2b60), sys_keyboard = DEVICE(0x6f1d2b61), first_joystick = DEVICE(0x6f1d2b70);
static const Guid x_axis = DIRECT(0xa36d02e0), y_axis = DIRECT(0xa36d02e1), z_axis = DIRECT(0xa36d02e2);
static const Guid x_turn = DIRECT(0xa36d02f4), y_turn = DIRECT(0xa36d02f5), slider = DIRECT(0xa36d02e4);
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
enum { input_lost = 0x8007001e, not_acquired = 0x8007000c, unplugged = 0x80040209, not_connected = 1167 };

static Object keys[256];
static const Object mouse_parts[] = {{&x_axis, 0, 0x00ffff03, 0}, {&y_axis, 4, 0x00ffff03, 0}, {&z_axis, 8, 0x80ffff03, 0}, {0, 12, 0x00ffff0c, 0}};
static const Format keyboard_format = {32, 24, 2, 256, 256, keys}, mouse_format = {32, 24, 2, 16, 4, mouse_parts};

static int pointer_shown(void) {
    CursorInfo info = {sizeof info, 0, 0, 0, 0};
    return GetCursorInfo(&info) && info.flags == 1;
}

static u32 test_exclusive(void** input, handle window) {
    static u8 state[256];
    struct { int x, y, wheel; u8 buttons[4]; } mouse_state;
    void **keyboard, **mouse;
    CHECK(!CALL(input, 3, &sys_keyboard, &keyboard, (void*)0) && !CALL(input, 3, &sys_mouse, &mouse, (void*)0));
    CHECK(!CALL(keyboard, 11, &keyboard_format) && !CALL(mouse, 11, &mouse_format));
    CHECK(!CALL(keyboard, 13, window, 5u) && !CALL(mouse, 13, window, 5u)); // foreground, exclusive
    SetCursor(LoadCursorW(0, (const u16*)32512)); // IDC_ARROW
    CHECK(pointer_shown() && !CALL(mouse, 7) && !pointer_shown());
    press('A', 0);
    move(3, 4, 1);
    move(0, 0, 2);
    CHECK(next() == key_down && !next());
    CHECK(!CALL(keyboard, 7));
    move(0, 0, 4);
    press('A', 1);
    press('A', 0);
    CHECK(!next() && !CALL(keyboard, 9, 256u, state) && state[0x1e] == 0x80);
    CHECK(!CALL(mouse, 9, 16u, &mouse_state) && mouse_state.x == 3 && mouse_state.y == 4 && !mouse_state.buttons[0]);
    CHECK(!CALL(keyboard, 8) && !CALL(mouse, 8) && pointer_shown());
    press('A', 1);
    move(1, 1, 1);
    CHECK(next() == key_up && next() == mouse_move && !next());

    // Letting the device go ends it too.
    CHECK(!CALL(mouse, 7) && !pointer_shown() && !CALL(mouse, 2) && pointer_shown());
    CHECK(!CALL(keyboard, 2));
    return 0;
}

// ---- Controllers ----

static int plug(const char* text) {
    const handle file = CreateFileW(W("C:\\pads.txt"), 0x40000000, 0, 0, 2, 0, 0);
    u32 size = 0, done = 0;
    while (text[size]) ++size;
    return WriteFile(file, text, size, &done, 0) && CloseHandle(file) && done == size;
}

typedef struct { u32 packet; u16 buttons; u8 left, right; short lx, ly, rx, ry; } PadState;
typedef struct { u16 key, character, flags; u8 user, code; } Keystroke;

static u32 test_xinput(void) {
    PadState s;
    Keystroke k;
    u8 info[20], power[2];
    CHECK(XInputGetState(0, &s) == not_connected && XInputGetKeystroke(255, 0, &k) == not_connected);
    CHECK(plug("1 wireless charge=2\n"));
    CHECK(XInputGetState(0, &s) == not_connected && !XInputGetState(1, &s));
    CHECK(!s.buttons && !s.left && !s.lx && XInputGetKeystroke(255, 0, &k) == 4306);
    const u32 packet = s.packet;
    CHECK(!XInputGetState(1, &s) && s.packet == packet);
    CHECK(plug("1 buttons=0x1009 lt=255 lx=-32768 ry=1234 wireless charge=2\n"));
    CHECK(!XInputGetState(1, &s) && s.packet != packet && s.buttons == 0x1009 && s.left == 255 && !s.right);
    CHECK(s.lx == -32768 && !s.ly && s.ry == 1234);
    CHECK(!XInputGetCapabilities(1, 1, info) && info[0] == 1 && info[1] == 1 && info[2] == 2);
    CHECK(!XInputGetBatteryInformation(1, 0, power) && power[0] == 3 && power[1] == 2);
    static const u16 pressed[] = {0x5800, 0x5806, 0x5810, 0x5813, 0x5823};
    for (u32 i = 0; i < 5; ++i) CHECK(!XInputGetKeystroke(1, 0, &k) && k.key == pressed[i] && k.flags == 1 && k.user == 1);
    CHECK(XInputGetKeystroke(1, 0, &k) == 4306);
    const u16 motors[2] = {0x4000, 0xffff};
    CHECK(!XInputSetState(1, motors) && XInputSetState(0, motors) == not_connected && XInputSetState(4, motors) == 160);
    XInputEnable(0);
    CHECK(!XInputGetState(1, &s) && !s.buttons && !s.lx);
    XInputEnable(1);
    CHECK(!XInputGetState(1, &s) && s.buttons == 0x1009);
    return 0;
}

static u32 found;
static Device pad_info;
static int pad_found(const Device* device, void* context) {
    if (context == &found && !found++)
        for (u32 i = 0; i < sizeof pad_info; ++i) ((volatile u8*)&pad_info)[i] = ((const u8*)device)[i];
    return 1;
}
static u32 parts;
static int part_found(const u32* object, void* context) {
    if (context == &parts) ++parts;
    return object[0] != 0;
}

// The layout of DIJOYSTATE.
static const Object joystick_parts[] = {
    {&x_axis, 0, 0x80ffff03, 0x100}, {&y_axis, 4, 0x80ffff03, 0x100}, {&z_axis, 8, 0x80ffff03, 0x100}, {&x_turn, 12, 0x80ffff03, 0x100},
    {&y_turn, 16, 0x80ffff03, 0x100}, {&slider, 24, 0x80ffff03, 0x100}, {0, 32, 0x80ffff10, 0}, {0, 36, 0x80ffff10, 0},
#define B(n) {0, 48 + n, 0x80ffff0c, 0}
    B(0), B(1), B(2), B(3), B(4), B(5), B(6), B(7), B(8), B(9), B(10), B(11)};
static const Format joystick_format = {32, 24, 1, 80, 20, joystick_parts};
typedef struct { int x, y, z, rx, ry, rz, slider[2]; u32 hat[4]; u8 buttons[32]; } Joystick;
_Static_assert(sizeof(Joystick) == 80, "layouts");

static u32 test_joystick(void** input, handle window) {
    Joystick s;
    Record records[32];
    void** pad = 0;
    CHECK(plug(""));
    CHECK(!CALL(input, 4, 4u, pad_found, &found, 1u) && !found);
    CHECK(CALL(input, 3, &first_joystick, &pad, (void*)0) && !pad);
    CHECK(plug("0\n"));
    CHECK(!CALL(input, 4, 4u, pad_found, &found, 1u) && found == 1);
    CHECK((pad_info.type & 0xff) == 0x15 && pad_info.product.a == 0x028e045e && pad_info.name[0] == 'C' && pad_info.usage == 5);
    CHECK(!CALL(input, 3, &pad_info.instance, &pad, (void*)0) && pad);
    u32 caps[11] = {44};
    CHECK(!CALL(pad, 3, caps) && caps[1] & 1 && caps[3] == 5 && caps[4] == 10 && caps[5] == 1);
    CHECK(!CALL(pad, 4, part_found, &parts, 0u) && parts == 16);
    CHECK(!CALL(pad, 11, &joystick_format) && !CALL(pad, 13, window, 10u)); // background, not exclusive
    Range range = {24, 16, 0, 1, -1000, 1000};
    CHECK(!CALL(pad, 6, (void*)4, &range)); // DIPROP_RANGE of X, by its offset
    Number number = {20, 16, 0, 1, 5000};
    CHECK(!CALL(pad, 6, (void*)5, &number)); // DIPROP_DEADZONE
    number = (Number){20, 16, 0, 0, 32};
    CHECK(!CALL(pad, 6, (void*)1, &number)); // DIPROP_BUFFERSIZE
    const handle event = CreateEventW(0, 0, 0, 0);
    CHECK(!CALL(pad, 12, event) && CALL(pad, 9, 80u, &s) == not_acquired);
    CHECK(!CALL(pad, 7) && !CALL(pad, 25) && !CALL(pad, 9, 80u, &s));
    CHECK(!s.x && s.y == 32767 && s.z == 32767 && s.rx == 32767 && s.ry == 32767 && !s.slider[0]);
    CHECK(s.hat[0] == 0xffffffff && s.hat[1] == 0xffffffff && !s.buttons[0]);

    CHECK(plug("0 lx=16000 ly=32767 rt=255 buttons=0x2009\n"));
    CHECK(!WaitForSingleObject(event, 10000));
    CHECK(!CALL(pad, 9, 80u, &s) && !s.x && !s.y && !s.z && s.hat[0] == 4500 && s.buttons[1] == 0x80 && !s.buttons[0]);
    u32 count = 32;
    CHECK(!CALL(pad, 10, 24u, records, &count, 0u) && count == 4 && records[0].offset == 4 && !records[0].data);
    CHECK(plug("0 lx=32767 ly=-32768 lt=255\n"));
    CHECK(!CALL(pad, 9, 80u, &s) && s.x == 1000 && s.y == 65535 && s.z == 65535 && s.hat[0] == 0xffffffff && !s.buttons[1]);

    CHECK(plug(""));
    CHECK(CALL(pad, 9, 80u, &s) == input_lost && CALL(pad, 9, 80u, &s) == not_acquired && CALL(pad, 7) == unplugged);
    CHECK(plug("0\n") && !CALL(pad, 7) && !CALL(pad, 8));
    CHECK(!CALL(pad, 2) && CloseHandle(event));

    // The interfaces of version 5 for the first joystick.
    void **old = 0;
    CHECK(!DirectInputCreateA(GetModuleHandleW(0), 0x500, &old, 0));
    CHECK(!CALL(old, 3, &first_joystick, &pad, (void*)0) && pad);
    CHECK(!CALL(pad, 11, &joystick_format) && !CALL(pad, 7) && !CALL(pad, 9, 80u, &s) && s.x == 32767);
    CHECK(!CALL(pad, 2) && !CALL(old, 2));
    return 0;
}

static u32 test_winmm(void) {
    static u8 caps[728];
    u32 info[13] = {52, 0xff};
    CHECK(joyGetNumDevs() == 16 && plug("") && joyGetPosEx(0, info) == 167);
    CHECK(plug("0 lx=-32768 ly=32767 ry=-32768 buttons=0x9004\n"));
    CHECK(!joyGetDevCapsW(0, caps, sizeof caps) && *(u32*)(caps + 68 + 24) == 10 && *(u16*)caps == 0x45e);
    CHECK(!joyGetPosEx(0, info) && !info[2] && !info[3] && info[4] == 32767 && info[5] == 65535 && info[6] == 32768);
    CHECK(info[8] == 9 && info[9] == 2 && info[10] == 27000);
    CHECK(!joyGetPos(0, info) && !info[0] && info[3] == 9);
    return 0;
}

static u32 test(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    for (u32 i = 0; i < 256; ++i) keys[i] = (Object){0, i, 0x8000000cu | i << 8, 0};
    void** input = 0;
    CHECK(!DirectInput8Create(GetModuleHandleW(0), 0x800, &input8w, &input, 0) && input);
    const handle window = CreateWindowExW(0, W("STATIC"), W("Devices"), 0x10cf0000, 50, 50, 300, 200, 0, 0, 0, 0);
    CHECK(window && SetForegroundWindow(window));
    CALLED(test_raw(window));
    CALLED(test_exclusive(input, window));
    CALLED(test_xinput());
    CALLED(test_joystick(input, window));
    CALLED(test_winmm());
    CHECK(DestroyWindow(window) && !CALL(input, 2));
    return 0;
}

void entry(void) {
    const u32 line = test();
    if (!line) PRINT("had the devices to itself\n");
    ExitProcess(line);
}
