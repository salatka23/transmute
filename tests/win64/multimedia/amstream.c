// Freestanding AMD64 guest that reads a film through multimedia streaming the
// way the players of its time do: each picture brought into a DirectDraw
// surface on request while the sound plays by itself, or pictures and sound
// both fetched into memory of the program. amstream.py compares what is seen
// and heard with what the film holds.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void**)) \
    X("ddraw.dll", u32, DirectDrawCreate, (const Guid*,void***,void*)) \
    X("kernel32.dll", u32, WaitForMultipleObjects, (u32,const handle*,int,u32))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)
int _fltused;

static const Guid class_multimedia = {0x49c47ce5, 0x9ba4, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}},
    iid_multimedia = {0xbebe595c, 0x9a6f, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}},
    primary_video = {0xa35ff56a, 0x9fda, 0x11d0, {0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}},
    primary_audio = {0xa35ff56b, 0x9fda, 0x11d0, {0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}},
    iid_draw_stream = {0xf4104fce, 0x9a70, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}},
    iid_audio_stream = {0xf7537560, 0xa3be, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}},
    class_audio_data = {0xf2468580, 0xaf8a, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}},
    iid_event = {0x56a868b6, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_audio_data = {0x54c719c0, 0xaf60, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}};

enum { width = 160, height = 96, end_of_stream = 0x40003, pending = 0x40001, piece = 4410 * 4 };
typedef struct {
    u32 size, flags, height, width; int pitch; u32 back_buffers, mips, alpha, reserved; u8* bits; u32 keys[8];
    u32 format[8], caps; // the size, flags, four characters, bits and masks of a pixel
} Surface;
_Static_assert(sizeof(Surface) == 120, "DDSURFACEDESC");

static void **streams, **draw, **video, **picture, **surface;
static handle seen, heard;

static int write(handle file, const void* data, u32 size) {
    u32 done = 0;
    return WriteFile(file, data, size, &done, 0) && done == size;
}

static u32 begin(int with_renderer) {
    void **stream = 0, **back = 0;
    Surface d = {sizeof d};
    CHECK(!DirectDrawCreate(0, &draw, 0) && !CALL(draw, 20, 0, 8u)); // no window, DDSCL_NORMAL
    CHECK(!CoCreateInstance(&class_multimedia, 0, 1, &iid_multimedia, (void**)&streams));
    CHECK(!CALL(streams, 12, 0u, 0u, 0)); // to read
    CHECK(!CALL(streams, 15, draw, &primary_video, 0u, 0) && !CALL(streams, 15, 0, &primary_audio, with_renderer ? 1u : 0u, 0));
    CHECK(!CALL(streams, 16, W("C:\\film.avi"), with_renderer ? 0u : 4u)); // without a clock when nothing plays
    CHECK(!CALL(streams, 4, &primary_video, &stream) && !CALL(stream, 0, &iid_draw_stream, &video));
    CALL(stream, 2);
    CHECK(!CALL(video, 9, &d, 0, 0, 0) && d.width == width && d.height == height);
    if (d.format[3] != 32) { // the decoder must agree to other pixels
        const u32 wanted[8] = {32, 0x40, 0, 32, 0xff0000, 0xff00, 0xff, 0};
        for (int i = 0; i < 8; ++i) d.format[i] = wanted[i];
        d.flags = 0x1000;
        CHECK(!CALL(video, 10, &d, 0) && !CALL(video, 9, &d, 0, 0, 0) && d.width == width && d.height == height && d.format[3] == 32);
    }
    d.flags |= 1, d.caps = 0x840; // offscreen in system memory
    CHECK(!CALL(draw, 6, &d, &surface, 0) && !CALL(video, 13, surface, 0, 0u, &picture));
    CHECK(!CALL(picture, 8, &back, 0) && back == surface);
    CALL(back, 2);
    seen = CreateFileW(W("C:\\seen"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(seen != (handle)-1);
    return 0;
}

static u32 keep_picture(void) {
    Surface d = {sizeof d};
    long long time = 0;
    CHECK(!CALL(picture, 4, &time, 0, 0) && write(seen, &time, 8) && !CALL(surface, 25, 0, &d, 1u, 0));
    for (int y = 0; y < height; ++y) CHECK(write(seen, d.bits + y * d.pitch, width * 4));
    CHECK(!CALL(surface, 32, 0));
    return 0;
}

static u32 end(void) {
    CHECK(!CALL(streams, 7, 0u)); // stop
    CHECK(!CALL(picture, 2) && !CALL(surface, 2));
    CALL(video, 2);
    CHECK(!CALL(streams, 2));
    CloseHandle(seen);
    CALL(draw, 2);
    return 0;
}

// Pictures one by one, each when it is due.
static u32 player(void) {
    void **graph = 0, **events = 0;
    handle over = 0;
    u32 line, hr;
    int code = 0;
    if ((line = begin(1))) return line;
    CHECK(!CALL(streams, 11, &over) && WaitForSingleObject(over, 0) == 258);
    CHECK(!CALL(streams, 7, 1u)); // run
    while (!(hr = CALL(picture, 6, 0u, 0, 0, 0)))
        if ((line = keep_picture())) return line;
    CHECK(hr == end_of_stream && !WaitForSingleObject(over, 20000));
    // The sound is longer than the pictures, and only the graph knows about it.
    CHECK(!CALL(streams, 13, &graph) && !CALL(graph, 0, &iid_event, &events) && !CALL(events, 9, 20000u, &code) && code == 1);
    CALL(events, 2); CALL(graph, 2);
    return end();
}

// Both streams at once: whichever is done goes on with its next piece.
static u32 reader(void) {
    static u8 sound[piece];
    struct { u16 tag, channels; u32 rate, speed; u16 block, bits, extra; } wave = {0};
    void **stream = 0, **audio = 0, **data = 0, **sample = 0;
    handle ready[2] = {CreateEventW(0, 0, 0, 0), CreateEventW(0, 0, 0, 0)};
    u32 line, open = 3;
    if ((line = begin(0))) return line;
    heard = CreateFileW(W("C:\\heard"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(heard != (handle)-1);
    CHECK(!CALL(streams, 4, &primary_audio, &stream) && !CALL(stream, 0, &iid_audio_stream, &audio) && !CALL(audio, 9, &wave));
    CHECK(wave.tag == 1 && wave.bits == 16);
    CHECK(!CoCreateInstance(&class_audio_data, 0, 1, &iid_audio_data, (void**)&data));
    CHECK(!CALL(data, 3, piece, sound, 0u) && !CALL(data, 7, &wave) && !CALL(audio, 11, data, 0u, &sample));
    CHECK(!CALL(streams, 7, 1u));
    CHECK(CALL(picture, 6, 0u, ready[0], 0, 0) == pending && CALL(sample, 6, 0u, ready[1], 0, 0) == pending);
    while (open) {
        const u32 which = WaitForMultipleObjects(2, ready, 0, 20000);
        CHECK(which < 2 && open >> which & 1);
        void** const done = which ? sample : picture;
        u32 hr = CALL(done, 7, 0u, 0u), size = 0;
        if (hr != end_of_stream) {
            CHECK(!hr);
            if (which) CHECK(!CALL(data, 4, 0, 0, &size) && write(heard, sound, size));
            else if ((line = keep_picture())) return line;
            hr = CALL(done, 6, 0u, ready[which], 0, 0);
        }
        if (hr == end_of_stream) open &= ~(1u << which);
        else CHECK(hr == pending);
    }
    CALL(sample, 2); CALL(data, 2); CALL(audio, 2); CALL(stream, 2);
    CloseHandle(heard);
    return end();
}

#define LOAD(lib,result,name,args) if (!(name = (result(*)args)GetProcAddress(LoadLibraryW(W(lib)), #name))) ExitProcess(__LINE__);
void entry(u64 mode) {
    APIS(LOAD)
    if (CoInitializeEx(0, 0)) ExitProcess(__LINE__);
    ExitProcess(mode ? reader() : player());
}
