// Freestanding AMD64 guest that plays through DirectSound. dsound.py knows
// every sample it plays and computes what must reach the output.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define APIS(X) \
    X("dsound.dll", u32, DirectSoundCreate8, (const void*,void***,void*)) \
    X("dsound.dll", u32, DirectSoundEnumerateA, (void*,void*)) \
    X("user32.dll", handle, GetDesktopWindow, (void)) \
    X("kernel32.dll", u32, GetTickCount, (void))
int _fltused;
__declspec(dllimport) u16* GetCommandLineW(void);
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct { u16 tag, channels; u32 rate, average; u16 align, bits, extra; } Format;
typedef struct { u32 size, flags, bytes, reserved; const Format* format; Guid algorithm; } Description;
typedef struct { u32 offset; handle event; } Notice;
typedef struct { u32 size, flags; Guid id; u64 reserved[2]; } EffectChoice;
_Static_assert(sizeof(Description) == 40 && sizeof(Notice) == 16 && sizeof(EffectChoice) == 40, "layouts");

static const Guid buffer8 = {0x6825a449, 0x7524, 0x4d82, {0x92, 0x0f, 0x50, 0xe3, 0x6a, 0xb3, 0xab, 0x1e}};
static const Guid notify = {0xb0210783, 0x89cd, 0x11d0, {0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16}};
static const Guid space = {0x279afa86, 0x4981, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}};
static const Guid listener = {0x279afa84, 0x4981, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}};
static const Guid gargle = {0xdafd8210, 0x5711, 0x4b91, {0x9f, 0xe3, 0xf7, 0x5b, 0x7a, 0xe2, 0x79, 0xbf}};
static const Guid gargle_settings = {0xd616f352, 0xd622, 0x11ce, {0xaa, 0xc5, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3}};
enum { primary = 1, in_space = 0x10, any_rate = 0x20, pan = 0x40, volume = 0x80, positions = 0x100, effects = 0x200 };

#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
// The third to fifth arguments of these are float.
#define PLACE(object, slot, x, y, z) (((u32 (*)(void*, float, float, float, u32))(*(void***)(object))[slot])((object), x, y, z, 0))

static u32 seed = 1;
static u16 noise(void) { return (u16)((seed = seed * 1103515245 + 12345) >> 16); }

static void** make(void** sound, u32 flags, u32 channels, u32 rate, u32 bits, u32 frames) {
    const u32 align = channels * bits / 8;
    const Format format = {1, (u16)channels, rate, rate * align, (u16)align, (u16)bits, 0};
    const Description d = {40, flags, frames * align, 0, &format, {0}};
    void** buffer = 0;
    if (CALL(sound, 3, &d, &buffer, (void*)0)) return 0;
    void* first = 0;
    u32 size = 0;
    if (CALL(buffer, 11, 0u, 0u, &first, &size, (void*)0, (void*)0, 2u) || size != frames * align) return 0;
    for (u32 i = 0; i < size * 8 / bits; ++i)
        if (bits == 8) ((u8*)first)[i] = (u8)noise();
        else ((u16*)first)[i] = noise();
    return CALL(buffer, 19, first, size, (void*)0, 0u) ? 0 : buffer;
}

static u32 devices;
static int device_found(const Guid* id, const char* name, const char* module, void* context) {
    if (context != &devices || !name[0] || !id != !module[0]) devices = 100;
    ++devices;
    return 1;
}

// Plays a buffer once and waits for its end.
static u32 play(void** buffer) {
    void** notices = 0;
    u32 status = 9;
    const Notice end = {0xffffffff, CreateEventW(0, 0, 0, 0)};
    CHECK(!CALL(buffer, 0, &notify, &notices) && notices);
    CHECK(!CALL(notices, 3, 1u, &end));
    CHECK(!CALL(buffer, 12, 0u, 0u, 0u));
    CHECK(WaitForSingleObject(end.event, 5000) == 0);
    CHECK(!CALL(buffer, 9, &status) && status == 0);
    CHECK(!CALL(notices, 2));
    CloseHandle(end.event);
    return 0;
}

static u32 test_sounds(void** sound) {
    // As it is; at half the rate; quieter and to the left; twice as fast.
    void** plain = make(sound, positions, 2, 44100, 16, 3000);
    CHECK(plain && !play(plain));
    void** slow = make(sound, positions, 1, 22050, 8, 1000);
    CHECK(slow && !play(slow));
    void** quiet = make(sound, positions | volume | pan, 2, 44100, 16, 1000);
    CHECK(quiet && !CALL(quiet, 15, (u32)-600) && !CALL(quiet, 16, (u32)-1000) && !play(quiet));
    void** fast = make(sound, positions | any_rate, 1, 44100, 16, 1000);
    CHECK(fast && !CALL(fast, 17, 88200u) && !play(fast));
    // Another view of the same samples, from its middle.
    void** again = 0;
    CHECK(!CALL(sound, 5, plain, &again) && again && !CALL(again, 13, 1000u * 4) && !play(again));
    CHECK(!CALL(plain, 2) && !CALL(slow, 2) && !CALL(quiet, 2) && !CALL(fast, 2) && !CALL(again, 2));
    return 0;
}

static u32 test_space(void** sound) {
    const Description d = {40, primary | in_space, 0, 0, 0, {0}};
    void **output = 0, **ears = 0, **place = 0;
    CHECK(!CALL(sound, 3, &d, &output, (void*)0) && !CALL(output, 0, &listener, &ears));
    // Four times the distance where the sound is loudest, straight ahead.
    void** buffer = make(sound, positions | in_space, 1, 44100, 16, 1000);
    CHECK(buffer && !CALL(buffer, 0, &space, &place));
    CHECK(!PLACE(ears, 14, 0, 0, 2) && !PLACE(place, 19, 0, 0, 6) && !play(buffer));
    CHECK(!CALL(place, 2) && !CALL(buffer, 2) && !CALL(ears, 2) && !CALL(output, 2));
    return 0;
}

static u32 test_effect(void** sound) {
    // A square wave of 441 Hz switches the sound off every other 50 samples.
    void **buffer = make(sound, positions | effects, 1, 44100, 16, 1000), **eight = 0, **settings = 0;
    const EffectChoice choice = {40, 0, gargle, {0, 0}};
    const u32 wanted[2] = {441, 1};
    u32 result = 9;
    CHECK(buffer && !CALL(buffer, 0, &buffer8, &eight));
    CHECK(!CALL(eight, 21, 1u, &choice, &result) && result == 2);
    CHECK(!CALL(eight, 23, &gargle, 0u, &gargle_settings, &settings) && !CALL(settings, 3, wanted) && !play(buffer));
    // Both interfaces of a buffer count as one.
    CALL(settings, 2);
    CHECK(CALL(eight, 2) == 1 && !CALL(buffer, 2));
    return 0;
}

// Positions follow the clock, and events come in their order.
static u32 test_clock(void** sound) {
    void **buffer = make(sound, positions, 1, 8000, 16, 1600), **notices = 0;
    const Notice at[3] = {{800, CreateEventW(0, 0, 0, 0)}, {2400, CreateEventW(0, 0, 0, 0)}, {0xffffffff, CreateEventW(0, 0, 0, 0)}};
    CHECK(buffer && !CALL(buffer, 0, &notify, &notices) && !CALL(notices, 3, 3u, at));
    CHECK(!CALL(buffer, 12, 0u, 0u, 1u));
    u32 start = GetTickCount(), before = 0, passed = 0, place, writing, status;
    for (int i = 0; i < 4; ++i) {
        CHECK(WaitForSingleObject(at[i & 1].event, 2000) == 0);
        CHECK(!CALL(buffer, 4, &place, &writing) && place < 3200 && !(place & 1) && writing != place);
        passed += (place + 3200 - before) % 3200;
        before = place;
    }
    const u32 took = GetTickCount() - start; // 350 ms and what the waits took
    CHECK(passed >= 5600 && took >= 340 && passed / 16 <= took + 16 && took <= passed / 16 + 200);
    CHECK(!CALL(buffer, 9, &status) && status == 5);
    CHECK(WaitForSingleObject(at[2].event, 0) == 258 && !CALL(buffer, 18) && WaitForSingleObject(at[2].event, 0) == 0);
    CHECK(!CALL(buffer, 9, &status) && status == 0);
    CHECK(!CALL(notices, 2) && !CALL(buffer, 2));
    return 0;
}

static u32 run(void) {
#define LOAD(lib,result,name,args) CHECK(name = (result(*)args)GetProcAddress(LoadLibraryW(W(lib)), #name));
    APIS(LOAD)
    CHECK(!DirectSoundEnumerateA((void*)device_found, &devices) && devices == 2);
    void** sound = 0;
    CHECK(!DirectSoundCreate8(0, &sound, 0) && sound && !CALL(sound, 6, GetDesktopWindow(), 2u));
    u32 line = test_sounds(sound);
    if (!line) line = test_space(sound);
    if (!line) line = test_effect(sound);
    // With an argument also what cannot be told to the sample.
    const u16* command = GetCommandLineW();
    while (command[0] && command[1]) ++command;
    if (!line && command[0] == 'k') line = test_clock(sound);
    if (line) return line;
    CHECK(!CALL(sound, 2));
    return 0;
}

void entry(void) {
    const u32 line = run();
    ExitProcess(line);
}
