// Freestanding AMD64 guest that sends sound and pictures through chains of
// Media Foundation transforms. codecs.py makes the input and compares what
// comes out with it.
#include "samples.h"

#define APIS(X) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void**))
APIS(API)

static const Guid transform_id = {0xbf94c121, 0x5b05, 0x4e6f, {0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d}},
    aac_encoder = {0x93af0c51, 0x2275, 0x45d2, {0xa3, 0x5b, 0xf2, 0xba, 0x21, 0xca, 0xed, 0x00}},
    aac_decoder = {0x32d186a7, 0x218f, 0x4c75, {0x88, 0x76, 0xdd, 0x77, 0x27, 0x3a, 0x89, 0x99}},
    resampler = {0xf447b69e, 0x1884, 0x4a7e, {0x80, 0x55, 0x34, 0x6f, 0x74, 0xd6, 0xed, 0xb3}},
    video_processor = {0x88753b26, 0x5b24, 0x49bd, {0xb2, 0xe7, 0x0c, 0x44, 0x5c, 0x78, 0xc9, 0x82}},
    h264_encoder = {0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}},
    h264_decoder = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
enum { need_input = 0xc00d6d72, stream_change = 0xc00d6d61, not_accepting = 0xc00d36b5, own_samples = 0x100 };

static Samples first, second, third, fourth;
static void** made; // the last output type of the last transform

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
    SAMPLE_APIS(LOAD)
    APIS(LOAD)
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0)) ExitProcess(__LINE__);
    u32 line = sound();
    if (!line) line = pictures();
    if (!line && MFShutdown()) line = __LINE__;
    if (!line) PRINT("sound and pictures\n");
    ExitProcess(line);
}
