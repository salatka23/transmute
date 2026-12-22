// Media types and samples of Media Foundation for the fixtures, and the files
// their contents come from and go to.
#pragma once
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define SAMPLE_APIS(X) \
    X("mfplat.dll", u32, MFStartup, (u32,u32)) \
    X("mfplat.dll", u32, MFShutdown, (void)) \
    X("mfplat.dll", u32, MFCreateMediaType, (void**)) \
    X("mfplat.dll", u32, MFCreateSample, (void**)) \
    X("mfplat.dll", u32, MFCreateMemoryBuffer, (u32,void**)) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32))
#define API(lib,result,name,args) static result (*name) args;
SAMPLE_APIS(API)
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
    bitrate = {0x20332624, 0xfb0d, 0x4d9e, {0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e}};

enum { audio = 0x73647561, video = 0x73646976, pcm = 1, real = 3, aac = 0x1610, nv12 = 0x3231564e, h264 = 0x34363248, rgb32 = 22 };
enum { most = 256, width = 160, height = 96 };

#define MAYBE_UNUSED __attribute__((unused)) // not every fixture needs all of it
typedef struct { void** items[most]; u32 count; } Samples;

static u32 make_type(void*** out, u32 major, u32 kind) {
    Guid id = {0, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    CHECK(!MFCreateMediaType((void**)out));
    id.a = major;
    CHECK(!CALL(*out, 24, &major_type, &id));
    id.a = kind;
    CHECK(!CALL(*out, 24, &subtype, &id));
    return 0;
}
static MAYBE_UNUSED u32 sound_type(void*** out, u32 kind, u32 n, u32 rate, u32 depth, u32 bytes) {
    const u32 line = make_type(out, audio, kind);
    if (line) return line;
    CHECK(!CALL(*out, 21, &channels, n) && !CALL(*out, 21, &sample_rate, rate) && !CALL(*out, 21, &bits, depth));
    CHECK(!CALL(*out, 21, &average_bytes, bytes) && (kind == aac || !CALL(*out, 21, &block_align, n * depth / 8)));
    return 0;
}
static MAYBE_UNUSED u32 picture_type(void*** out, u32 kind) {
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

static MAYBE_UNUSED u32 load(const u16* name, u32 size, long long length, Samples* out) {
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
static MAYBE_UNUSED u32 save(const u16* name, Samples* in, long long slack) {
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

#define LOAD(lib,result,name,args) \
    if (!(name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name))) ExitProcess(__LINE__);
