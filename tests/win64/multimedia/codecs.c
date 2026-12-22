// Freestanding AMD64 guest that sends sound and pictures through chains of
// Media Foundation transforms. codecs.py makes the input and compares what
// comes out with it.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("mfplat.dll", u32, MFStartup, (u32,u32)) \
    X("mfplat.dll", u32, MFShutdown, (void)) \
    X("mfplat.dll", u32, MFCreateMediaType, (void**)) \
    X("mfplat.dll", u32, MFCreateSample, (void**)) \
    X("mfplat.dll", u32, MFCreateMemoryBuffer, (u32,void**)) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void**))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))

static const Guid major_type = {0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}},
    subtype = {0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}},
    channels = {0x37e48bf5, 0x645e, 0x4c5b, {0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a}},
    sample_rate = {0x5faeeae7, 0x0290, 0x4c31, {0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba}},
    average_bytes = {0x1aab75c8, 0xcfef, 0x451c, {0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31}},
    block_align = {0x322de230, 0x9eeb, 0x43bd, {0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d}},
    bits = {0xf2deb57f, 0x40fa, 0x4764, {0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69}},
    frame_size = {0x1652c33d, 0xd6b2, 0x4012, {0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d}},
    frame_rate = {0xc459a2e8, 0x3d2c, 0x4e44, {0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0}},
    interlace = {0xe2724bb8, 0xe676, 0x4806, {0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd}},
    bitrate = {0x20332624, 0xfb0d, 0x4d9e, {0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e}},
    transform_id = {0xbf94c121, 0x5b05, 0x4e6f, {0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d}},
    aac_encoder = {0x93af0c51, 0x2275, 0x45d2, {0xa3, 0x5b, 0xf2, 0xba, 0x21, 0xca, 0xed, 0x00}},
    aac_decoder = {0x32d186a7, 0x218f, 0x4c75, {0x88, 0x76, 0xdd, 0x77, 0x27, 0x3a, 0x89, 0x99}},
    resampler = {0xf447b69e, 0x1884, 0x4a7e, {0x80, 0x55, 0x34, 0x6f, 0x74, 0xd6, 0xed, 0xb3}},
    video_processor = {0x88753b26, 0x5b24, 0x49bd, {0xb2, 0xe7, 0x0c, 0x44, 0x5c, 0x78, 0xc9, 0x82}},
    h264_encoder = {0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}},
    h264_decoder = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};

enum { need_input = 0xc00d6d72, stream_change = 0xc00d6d61, not_accepting = 0xc00d36b5, own_samples = 0x100 };
enum { audio = 0x73647561, video = 0x73646976, pcm = 1, real = 3, aac = 0x1610, nv12 = 0x3231564e, h264 = 0x34363248, rgb32 = 22 };
enum { most = 256, width = 160, height = 96 };

typedef struct { void** items[most]; u32 count; } Samples;
static Samples first, second, third, fourth;
static void** made; // the last output type of the last transform

static u32 make_type(void*** out, u32 major, u32 kind) {
    Guid id = {0, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    CHECK(!MFCreateMediaType((void**)out));
    id.a = major;
    CHECK(!CALL(*out, 24, &major_type, &id));
    id.a = kind;
    CHECK(!CALL(*out, 24, &subtype, &id));
    return 0;
}
static u32 sound_type(void*** out, u32 kind, u32 n, u32 rate, u32 depth, u32 bytes) {
    const u32 line = make_type(out, audio, kind);
    if (line) return line;
    CHECK(!CALL(*out, 21, &channels, n) && !CALL(*out, 21, &sample_rate, rate) && !CALL(*out, 21, &bits, depth));
    CHECK(!CALL(*out, 21, &average_bytes, bytes) && (kind == aac || !CALL(*out, 21, &block_align, n * depth / 8)));
    return 0;
}
static u32 picture_type(void*** out, u32 kind) {
    const u32 line = make_type(out, video, kind);
    if (line) return line;
    CHECK(!CALL(*out, 22, &frame_size, (u64)width << 32 | height) && !CALL(*out, 22, &frame_rate, 25ull << 32 | 1) && !CALL(*out, 21, &interlace, 2u));
    return kind != h264 || !CALL(*out, 21, &bitrate, 2000000u) ? 0 : __LINE__;
}

static u32 make_sample(void*** out, u32 room) {
    void** buffer = 0;
    CHECK(!MFCreateSample((void**)out) && !MFCreateMemoryBuffer(room, (void**)&buffer) && !CALL(*out, 42, buffer));
    CALL(buffer, 2);
    return 0;
}

// Takes what a transform has ready.
static u32 pull(void** transform, Samples* out) {
    for (;;) {
        u32 info[3], status = 0;
        CHECK(!CALL(transform, 7, 0u, info));
        struct { u32 stream; void** sample; u32 status; void* events; } data = {0};
        u32 line = make_sample(&data.sample, info[1] > 4 ? info[1] : 8192);
        if (line) return line;
        const u32 hr = CALL(transform, 25, 0u, 1u, &data, &status);
        if (hr == stream_change) {
            void** type = 0;
            CHECK(data.status == 0x100 && !CALL(transform, 14, 0u, 0u, &type) && !CALL(transform, 16, 0u, type, 0u));
            CALL(type, 2);
            CALL(data.sample, 2);
            continue;
        }
        if (hr == need_input) {
            CALL(data.sample, 2);
            return 0;
        }
        CHECK(!hr && out->count < most);
        out->items[out->count++] = data.sample;
    }
}

// Sends all of `in` through a transform and lets go of it.
static u32 run(const Guid* class, void** from, void** to, int output_first, Samples* in, Samples* out) {
    void** transform = 0;
    u32 line;
    CHECK(!CoCreateInstance(class, 0, 1, &transform_id, (void**)&transform));
    if (output_first) CHECK(!CALL(transform, 16, 0u, to, 0u) && !CALL(transform, 15, 0u, from, 0u));
    else CHECK(!CALL(transform, 15, 0u, from, 0u) && !CALL(transform, 16, 0u, to, 0u));
    out->count = 0;
    for (u32 i = 0; i < in->count; ++i) {
        const u32 hr = CALL(transform, 24, 0u, in->items[i], 0u);
        CHECK(!hr || hr == not_accepting);
        if ((line = pull(transform, out))) return line;
        if (hr) --i;
        else CALL(in->items[i], 2);
    }
    CHECK(!CALL(transform, 23, 1u, 0ull)); // drain
    if ((line = pull(transform, out))) return line;
    if (made) CALL(made, 2);
    CHECK(!CALL(transform, 18, 0u, &made) && !CALL(transform, 2));
    return 0;
}

static u32 load(const u16* name, u32 size, long long length, Samples* out) {
    const handle file = CreateFileW(name, 0x80000000, 1, 0, 3, 0, 0);
    CHECK(file != (handle)-1);
    for (out->count = 0; out->count < most; ++out->count) {
        void **sample = 0, **buffer = 0;
        u8* data = 0;
        u32 done = 0, line = make_sample(&sample, size);
        if (line) return line;
        CHECK(!CALL(sample, 40, 0u, &buffer) && !CALL(buffer, 3, &data, 0ull, 0ull) && ReadFile(file, data, size, &done, 0) && !CALL(buffer, 4));
        CHECK(!CALL(buffer, 6, done));
        CALL(buffer, 2);
        if (!done) { CALL(sample, 2); break; }
        CHECK(!CALL(sample, 36, out->count * length) && !CALL(sample, 38, length));
        out->items[out->count] = sample;
    }
    CloseHandle(file);
    return out->count && out->count < most ? 0 : __LINE__;
}
// The times of samples follow from the lengths of the ones before.
static u32 save(const u16* name, Samples* in, long long slack) {
    const handle file = CreateFileW(name, 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(file != (handle)-1 && in->count);
    long long expected = 0;
    for (u32 i = 0; i < in->count; ++i) {
        void** buffer = 0;
        u8* data = 0;
        u32 room = 0, size = 0, done = 0;
        long long time = -1, length = -1;
        CHECK(!CALL(in->items[i], 35, &time) && !CALL(in->items[i], 37, &length) && length > 0);
        CHECK(time - expected <= slack && expected - time <= slack);
        expected = time + length;
        CHECK(!CALL(in->items[i], 41, &buffer) && !CALL(buffer, 3, &data, &room, &size) && size);
        CHECK(WriteFile(file, data, size, &done, 0) && done == size && !CALL(buffer, 4));
        CALL(buffer, 2);
        CALL(in->items[i], 2);
    }
    CloseHandle(file);
    return 0;
}

static u32 sound(void) {
    void **plain, **coded, **other;
    u32 line;
    if ((line = load(W("C:\\tone.pcm"), 4 * 4410, 1000000, &first))) return line;
    if ((line = sound_type(&plain, pcm, 2, 44100, 16, 176400)) || (line = sound_type(&coded, aac, 2, 44100, 16, 16000))) return line;
    if ((line = run(&aac_encoder, plain, coded, 1, &first, &second))) return line;
    // The decoder wants the configuration the encoder reports.
    if ((line = run(&aac_decoder, made, plain, 0, &second, &third))) return line;
    if ((line = sound_type(&other, real, 1, 48000, 32, 192000)) || (line = run(&resampler, plain, other, 0, &third, &fourth))) return line;
    CALL(plain, 2);
    CALL(coded, 2);
    CALL(other, 2);
    return save(W("C:\\tone.out"), &fourth, 10);
}
static u32 pictures(void) {
    void **plain, **middle, **coded;
    u32 line;
    if ((line = load(W("C:\\film.rgb"), width * height * 4, 400000, &first))) return line;
    if ((line = picture_type(&plain, rgb32)) || (line = picture_type(&middle, nv12)) || (line = picture_type(&coded, h264))) return line;
    if ((line = run(&video_processor, plain, middle, 0, &first, &second))) return line;
    if ((line = run(&h264_encoder, middle, coded, 1, &second, &third))) return line;
    if ((line = run(&h264_decoder, coded, middle, 0, &third, &fourth))) return line;
    // The coded picture is larger than the one shown.
    if ((line = run(&video_processor, made, plain, 0, &fourth, &first))) return line;
    CALL(plain, 2);
    CALL(middle, 2);
    CALL(coded, 2);
    return save(W("C:\\film.out"), &first, 0);
}

void entry(void) {
#define LOAD(lib,result,name,args) \
    if (!(name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name))) ExitProcess(__LINE__);
    APIS(LOAD)
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0)) ExitProcess(__LINE__);
    u32 line = sound();
    if (!line) line = pictures();
    if (!line && MFShutdown()) line = __LINE__;
    if (!line) PRINT("sound and pictures\n");
    ExitProcess(line);
}
