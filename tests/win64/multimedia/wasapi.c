// Freestanding AMD64 guest that plays through the Windows audio session API
// and records what the device plays. wasapi.py knows every sample.
#include "api.h"

typedef short i16;
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
int _fltused;
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("kernel32.dll", void, Sleep, (u32)) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void***)) \
    X("ole32.dll", void, CoTaskMemFree, (void*)) \
    X("ole32.dll", u32, PropVariantClear, (void*)) \
    X("mmdevapi.dll", u32, ActivateAudioInterfaceAsync, (const u16*,const Guid*,void*,void*,void***))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

#pragma pack(push, 1)
typedef struct { u16 tag, channels; u32 rate, average; u16 align, bits, extra, valid; u32 mask; Guid type; } Format;
#pragma pack(pop)
typedef struct { u16 type, unused[3]; union { const u16* text; u32 number; struct { u32 size; void* data; } blob; } u; u64 more; } Variant;
typedef struct { Guid set; u32 number; } Key;

#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
#define VOLUME(object, slot, value) (((u32 (*)(void*, float, const Guid*))(*(void***)(object))[slot])((object), value, &reason))
#define LEVEL(object, channel, value) (((u32 (*)(void*, u32, float))(*(void***)(object))[4])((object), channel, value))
enum { release = 2 };
enum { initialize = 3, buffer_size, latency, padding, supported, mix_format, device_period, start, stop, reset, set_event, get_service };

static const Guid class_enumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}},
                  iid_unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}},
                  iid_agile = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}},
                  iid_enumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}},
                  iid_client = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}},
                  iid_render = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}},
                  iid_capture = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}},
                  iid_clock = {0xcd63314f, 0x3fba, 0x4a1b, {0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7}},
                  iid_levels = {0x93014887, 0x242d, 0x4068, {0x8a, 0x15, 0xcf, 0x5e, 0x93, 0xb9, 0x0f, 0xe3}},
                  iid_volume = {0x87ce5498, 0x68d6, 0x44e5, {0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8}},
                  iid_control = {0xf4b1a599, 0x7266, 0x4319, {0xa8, 0xca, 0xe7, 0x0a, 0xcb, 0x11, 0xe8, 0xcd}},
                  iid_meter = {0xc02216f6, 0x8c67, 0x4b5b, {0x9d, 0x00, 0xd0, 0x08, 0xe7, 0x3e, 0x00, 0x64}},
                  reason = {1, 2, 3, {4}}, quiet_session = {5, 6, 7, {8}};

static int same(const void* a, const void* b, u64 n) {
    const u8 *p = a, *q = b;
    while (n--) if (*p++ != *q++) return 0;
    return 1;
}
static u32 seed = 1;
static i16 noise(void) { return (i16)((seed = seed * 1103515245 + 12345) >> 16); }

// ---- Callbacks ---------------------------------------------------------

static handle told;
static u32 users, main_thread, volume_events, state_events, bad_event, activations;
static void **activated;
static u32 any_query(void** self, const Guid* id, void** out) {
    *out = 0;
    if (!same(id, &iid_unknown, 16) && !same(id, &iid_agile, 16)) return 0x80004002;
    ++users;
    return *out = self, 0;
}
static u32 any_add(void* self) { (void)self; return ++users; }
static u32 any_release(void* self) { (void)self; return --users; }
static u32 on_text(void* self, const u16* text, const Guid* why) { (void)self; (void)text; (void)why; return 0; }
static u32 on_volume(void* self, float volume, u32 mute, const Guid* why) {
    (void)self;
    if (volume != 0.5f || mute || !same(why, &reason, 16) || GetCurrentThreadId() == main_thread) ++bad_event;
    ++volume_events;
    SetEvent(told);
    return 0;
}
static u32 on_levels(void* self, u32 count, const float* v, u32 changed, const Guid* why) { (void)self; (void)count; (void)v; (void)changed; (void)why; return 0; }
static u32 on_state(void* self, u32 state) { (void)self; state_events |= 1 << state; SetEvent(told); return 0; }
static u32 disconnections;
static u32 on_disconnected(void* self, u32 why) { (void)self; disconnections |= 1 << why; SetEvent(told); return 0; }
static void* session_table[] = {any_query, any_add, any_release, on_text, on_text, on_volume, on_levels, on_text, on_state, on_disconnected};
static void** session_listener[] = {session_table};
static u32 on_activated(void* self, void** operation) {
    (void)self;
    u32 hr = 1;
    if (CALL(operation, 3, &hr, &activated) || GetCurrentThreadId() == main_thread) ++bad_event;
    activations = hr;
    SetEvent(told);
    return 0;
}
static void* completion_table[] = {any_query, any_add, any_release, on_activated};
static void** completion[] = {completion_table};

// ---- Sounds ------------------------------------------------------------

enum { frames = 30000 };
static float sound[2 * frames];
static u32 recorded;

// Takes the packets there are and compares them with what is played.
static u32 record(void** capture) {
    for (;;) {
        u32 count = 0, flags = 0, next;
        float* data;
        u64 position, time;
        const u32 hr = CALL(capture, 3, &data, &count, &flags, &position, &time);
        if (hr == 0x08890001) return 0;
        CHECK(!hr && !CALL(capture, 5, &next) && next == count);
        CHECK(position == recorded && !(flags & 1) == !!recorded && time);
        for (u32 i = 0; i < 2 * count; ++i) CHECK(data[i] == sound[2 * recorded + i] * (i & 1 ? 0.125f : 0.25f));
        recorded += count;
        CHECK(!CALL(capture, 4, count));
    }
}

static u32 floats(void** device) {
    void **client, **loop, **render, **capture, **clock, **levels, **volume, **control, **same_control, **meter;
    Format* f;
    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &client) && !CALL(device, 3, &iid_client, 23, (void*)0, &loop));
    CHECK(CALL(client, start) == 0x88890001 && !CALL(client, mix_format, &f));
    CHECK(f->tag == 0xfffe && f->channels == 2 && f->bits == 32 && f->type.a == 3 && f->rate == 44100);
    void* closest = f;
    CHECK(!CALL(client, supported, 0, f, &closest) && !closest);
    CHECK(!CALL(client, initialize, 0, 0x40000, 2000000ull, 0ull, f, (void*)0));
    CHECK(CALL(client, initialize, 0, 0x40000, 2000000ull, 0ull, f, (void*)0) == 0x88890002);
    CHECK(!CALL(loop, initialize, 0, 0x20000, 20000000ull, 0ull, f, (void*)0));
    CoTaskMemFree(f);
    CHECK(CALL(loop, get_service, &iid_render, &render) == 0x88890003 && CALL(client, get_service, &iid_capture, &capture) == 0x88890003);
    CHECK(!CALL(client, get_service, &iid_render, &render) && !CALL(loop, get_service, &iid_capture, &capture));
    CHECK(!CALL(client, get_service, &iid_clock, &clock) && !CALL(client, get_service, &iid_levels, &levels));
    CHECK(!CALL(client, get_service, &iid_volume, &volume) && !CALL(client, get_service, &iid_control, &control));
    CHECK(!CALL(client, get_service, &iid_control, &same_control) && control == same_control && CALL(same_control, release));

    u32 size, held, state;
    const handle ready = CreateEventW(0, 0, 0, 0);
    CHECK(!CALL(client, buffer_size, &size) && size == 8820);
    CHECK(CALL(client, start) == 0x88890014 && !CALL(client, set_event, ready));

    // The listener hears of the change from another thread.
    CHECK(!CALL(control, 10, session_listener) && users == 1);
    CHECK(!VOLUME(volume, 3, 0.5f) && !WaitForSingleObject(told, 5000) && volume_events == 1);
    CHECK(!LEVEL(levels, 0, 0.5f) && !LEVEL(levels, 1, 0.25f) && LEVEL(levels, 2, 0.5f) == 0x80070057);

    for (u32 i = 0; i < 2 * frames; ++i) sound[i] = (float)noise() / 32768;
    CHECK(!CALL(loop, start) && !CALL(control, 3, &state) && state == 1);
    float* data;
    u32 written = 0;
    for (int started = 0; written < frames;) {
        CHECK(!CALL(client, padding, &held) && held <= size);
        u32 room = size - held;
        if (room > frames - written) room = frames - written;
        if (room) {
            CHECK(!CALL(render, 3, room, &data));
            for (u32 i = 0; i < 2 * room; ++i) data[i] = sound[2 * written + i];
            CHECK(CALL(render, 3, 1, &data) == 0x88890007 && !data);
            CHECK(!CALL(render, 4, room, 0));
            written += room;
        }
        if (!started++) CHECK(!CALL(client, start) && CALL(client, start) == 0x88890005);
        CHECK(!WaitForSingleObject(ready, 5000));
        const u32 line = record(capture);
        if (line) return line;
    }
    for (held = 1; held;) CHECK(!WaitForSingleObject(ready, 5000) && !CALL(client, padding, &held));
    const u32 line = record(capture);
    if (line) return line;
    CHECK(recorded == frames);
    u64 position, time = 0, frequency;
    CHECK(!CALL(clock, 3, &frequency) && frequency == 44100 * 8);
    // The last period is still being heard.
    do CHECK(!CALL(clock, 4, &position, &time) && position <= 8ull * frames && time); while (position < 8ull * frames);
    float peak = 1;
    CHECK(!CALL(device, 3, &iid_meter, 23, (void*)0, &meter) && !CALL(meter, 3, &peak) && peak <= 1 && !CALL(meter, release));
    CHECK(!CALL(client, stop) && CALL(client, stop) == 1 && !CALL(client, reset) && !CALL(clock, 4, &position, &time) && !position);
    CHECK(!CALL(loop, stop) && !CALL(control, 3, &state) && !state);
    for (u32 i = 0; state_events != 3; ++i) { CHECK(i < 5000); Sleep(1); }
    CHECK(!CALL(control, 11, session_listener));
    for (u32 i = 0; users; ++i) { CHECK(i < 5000); Sleep(1); }
    CHECK(!VOLUME(volume, 3, 1.0f));

    // The services keep the client.
    CHECK(CALL(client, release) && !CALL(clock, release) && !CALL(levels, release) && !CALL(render, 3, 10, &data) && !CALL(render, 4, 10, 2));
    CALL(volume, release);
    CHECK(!CALL(control, release) && !CALL(render, release) && !CALL(capture, release) && !CALL(loop, release));
    CloseHandle(ready);
    return 0;
}

// Writes everything before it starts, so that the number of frames that come
// out at another rate does not depend on the time.
static u32 converted(void** client, u32 rate, u32 channels, const Guid* session, int mute) {
    const Format f = {1, (u16)channels, rate, 2 * channels * rate, (u16)(2 * channels), 16, 0, 0, 0, {0}};
    void **render, **volume, *closest = 0;
    u32 held;
    i16* data;
    CHECK(CALL(client, supported, 0, &f, &closest) == 1 && closest);
    CoTaskMemFree(closest);
    CHECK(CALL(client, initialize, 0, 0, 1000000ull, 0ull, &f, session) == 0x88890008);
    CHECK(!CALL(client, initialize, 0, 0x88000000, 1000000ull, 0ull, &f, session));
    CHECK(!CALL(client, get_service, &iid_render, &render) && !CALL(client, get_service, &iid_volume, &volume));
    CHECK(!CALL(volume, 5, mute, (void*)0) && !CALL(volume, release));
    CHECK(!CALL(render, 3, 4000, &data));
    for (u32 i = 0; i < 4000 * channels; ++i) data[i] = noise();
    CHECK(!CALL(render, 4, 4000, 0) && !CALL(client, start));
    for (held = 1; held; Sleep(1)) CHECK(!CALL(client, padding, &held));
    Sleep(100); // what the conversion holds back
    CHECK(!CALL(client, stop) && CALL(render, release) == 0 && !CALL(client, release));
    return 0;
}

// The device alone, with two buffers of ten milliseconds that take turns.
static u32 exclusive(void** device) {
    static const Format whole = {1, 2, 44100, 176400, 4, 16, 0, 0, 0, {0}}, real = {3, 2, 44100, 352800, 8, 32, 0, 0, 0, {0}};
    enum { buffers = 40 };
    void **shared, **control, **client, **late, **render, **clock, **levels, *closest = &told;
    u32 size, held, written = 0;
    u64 usual, shortest, position, frequency, time;
    i16* data;
    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &shared) && !CALL(device, 3, &iid_client, 23, (void*)0, &client));
    CHECK(!CALL(shared, initialize, 0, 0, 1000000ull, 0ull, &real, (void*)0) && !CALL(shared, start));
    CHECK(!CALL(shared, get_service, &iid_control, &control) && !CALL(control, 10, session_listener));

    CHECK(!CALL(client, supported, 1, &whole, &closest) && !closest && !CALL(client, supported, 1, &whole, (void*)0));
    CHECK(CALL(client, supported, 1, &real, (void*)0) == 0x88890008); // sound cards take whole numbers
    CHECK(!CALL(client, device_period, &usual, &shortest) && shortest == 100000);
    CHECK(CALL(client, initialize, 1, 0x40000, 200000ull, 100000ull, &whole, (void*)0) == 0x88890013);
    CHECK(CALL(client, initialize, 1, 0x40000, 100000ull, 100000ull, &real, (void*)0) == 0x88890008);
    disconnections = 0;
    CHECK(!CALL(client, initialize, 1, 0x40000, 100000ull, 100000ull, &whole, (void*)0));

    // The shared stream is over, and there is no other.
    for (u32 i = 0; disconnections != 1 << 5; ++i) { CHECK(i < 5000); Sleep(1); }
    CHECK(CALL(shared, padding, &held) == 0x88890004 && CALL(shared, start) == 0x88890004);
    CHECK(!CALL(control, 11, session_listener) && CALL(control, release) == 0 && !CALL(shared, release));
    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &late));
    CHECK(CALL(late, initialize, 0, 0, 1000000ull, 0ull, &real, (void*)0) == 0x8889000a && !CALL(late, release));

    const handle empty = CreateEventW(0, 0, 0, 0);
    CHECK(!CALL(client, buffer_size, &size) && size == 441 && !CALL(client, set_event, empty));
    CHECK(!CALL(client, get_service, &iid_render, &render) && !CALL(client, get_service, &iid_clock, &clock));
    CHECK(!CALL(client, get_service, &iid_levels, &levels) && !LEVEL(levels, 0, 0.5f) && !CALL(levels, release)); // no effect
    CHECK(CALL(render, 3, 100, &data) == 0x88890016 && !data);
    do {
        CHECK(!CALL(render, 3, size, &data));
        for (u32 i = 0; i < 2 * size; ++i) data[i] = noise();
        CHECK(!CALL(render, 4, size, 0));
        if (!written++) CHECK(!CALL(client, start));
        CHECK(!WaitForSingleObject(empty, 5000));
    } while (written < buffers);
    for (held = 1; held; Sleep(1)) CHECK(!CALL(client, padding, &held) && held <= size);
    CHECK(!CALL(clock, 3, &frequency) && frequency == 44100);
    do CHECK(!CALL(clock, 4, &position, &time) && position <= buffers * size); while (position < buffers * size);
    CHECK(!CALL(client, stop) && !CALL(clock, release) && !CALL(render, release) && !CALL(client, release));

    // Without the event it is one buffer of whole periods. The device is free again.
    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &client));
    CHECK(!CALL(client, initialize, 1, 0, 1000000ull, 150000ull, &whole, (void*)0) && !CALL(client, buffer_size, &size) && size == 6 * 662);
    CHECK(!CALL(client, latency, &time) && time >= 150000 && !CALL(client, release));
    CloseHandle(empty);
    return 0;
}

static u32 properties(void** device) {
    static const Key name = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14},
                     form = {{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0},
                     nothing = {{1, 2, 3, {4}}, 5};
    void** store;
    Variant v = {0};
    CHECK(!CALL(device, 4, 0, &store) && !CALL(store, 5, &name, &v) && v.type == 31 && v.u.text[0] == 'T' && !PropVariantClear(&v));
    CHECK(!CALL(store, 5, &form, &v) && v.type == 19 && v.u.number == 1 && !CALL(store, 5, &nothing, &v) && !v.type);
    CHECK(!CALL(store, release));
    return 0;
}

static u32 test(void) {
    void **enumerator, **all, **device, **client, **operation;
    u32 count, line;
    main_thread = GetCurrentThreadId();
    told = CreateEventW(0, 0, 0, 0);
    CHECK(!CoInitializeEx(0, 0) && !CoCreateInstance(&class_enumerator, 0, 1, &iid_enumerator, &enumerator));
    CHECK(!CALL(enumerator, 3, 2, 15, &all) && !CALL(all, 3, &count) && count == 1 && !CALL(all, release));
    CHECK(CALL(enumerator, 4, 1, 0, &device) == 0x80070490 && !device); // nothing records
    CHECK(!CALL(enumerator, 4, 0, 0, &device));
    if ((line = properties(device)) || (line = floats(device))) return line;

    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &client));
    if ((line = converted(client, 44100, 1, 0, 0))) return line;
    CHECK(!CALL(device, 3, &iid_client, 23, (void*)0, &client));
    if ((line = converted(client, 48000, 2, &quiet_session, 1))) return line;

    users = 0;
    if ((line = exclusive(device))) return line;
    for (u32 i = 0; users; ++i) { CHECK(i < 5000); Sleep(1); }
    WaitForSingleObject(told, 0); // forget the changes of state
    CHECK(!ActivateAudioInterfaceAsync(W("{E6327CAD-DCEC-4949-AE8A-991E976A79D2}"), &iid_client, 0, completion, &operation));
    CHECK(!WaitForSingleObject(told, 5000) && !activations && activated);
    CALL(activated, release);
    CALL(operation, release);
    for (u32 i = 0; users; ++i) { CHECK(i < 5000); Sleep(1); }
    CHECK(!bad_event);
    CHECK(!CALL(device, release));
    CALL(enumerator, release);
    return 0;
}

static u32 run(void) {
#define LOAD(lib,result,name,args) if (!(name = GetProcAddress(LoadLibraryW(W(lib)), #name))) return 9999;
    APIS(LOAD)
    return test();
}
void entry(void) { ExitProcess(run()); }
