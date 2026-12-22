// Freestanding AMD64 guest that writes sound and pictures to files with the
// sink writer and reads them back with the source reader, waiting for samples
// and with a callback. record.py compares both.
#include "samples.h"

#define APIS(X) \
    X("mfplat.dll", u32, MFCreateAttributes, (void**,u32)) \
    X("mfreadwrite.dll", u32, MFCreateSinkWriterFromURL, (const u16*,void*,void*,void**)) \
    X("mfreadwrite.dll", u32, MFCreateSourceReaderFromURL, (const u16*,void*,void**))
APIS(API)

static const Guid container = {0x150ff23f, 0x4abc, 0x478b, {0xac, 0x4f, 0xe1, 0x91, 0x6f, 0xba, 0x1c, 0xca}},
    in_pieces = {0x9ba876f1, 0x419f, 0x4b77, {0xa1, 0xe0, 0x35, 0x95, 0x9d, 0x9d, 0x40, 0x04}},
    read_callback = {0x1e3dbeac, 0xbb43, 0x4c35, {0xb5, 0x07, 0xcd, 0x64, 0x44, 0x64, 0xc9, 0x65}},
    processing = {0xfb394f3d, 0xccf1, 0x42ee, {0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d}},
    advanced = {0x0f81da2c, 0xb537, 0x4672, {0xa8, 0xb2, 0xa6, 0x81, 0xb1, 0x73, 0x07, 0xa3}};
enum { first_video = 0xfffffffc, first_audio = 0xfffffffd, all_streams = 0xfffffffe, at_end = 2 };

static Samples sounds, pictures;

// ---- Writing -----------------------------------------------------------

static u32 write(const u16* name, void* options, int with_pictures) {
    void **writer = 0, **type = 0;
    u32 line, picture_stream = 0, sound_stream = 0;
    CHECK(!MFCreateSinkWriterFromURL(name, 0, options, (void**)&writer));
    if (with_pictures) {
        if ((line = picture_type(&type, h264))) return line;
        CHECK(!CALL(writer, 3, type, &picture_stream));
        CALL(type, 2);
        if ((line = picture_type(&type, rgb32))) return line;
        CHECK(!CALL(writer, 4, picture_stream, type, 0ull));
        CALL(type, 2);
    }
    if ((line = with_pictures ? sound_type(&type, aac, 2, 44100, 16, 16000) : sound_type(&type, pcm, 2, 44100, 16, 176400))) return line;
    CHECK(!CALL(writer, 3, type, &sound_stream));
    CALL(type, 2);
    if ((line = sound_type(&type, pcm, 2, 44100, 16, 176400))) return line;
    CHECK(!CALL(writer, 4, sound_stream, type, 0ull));
    CALL(type, 2);
    CHECK(!CALL(writer, 5));

    // Ten pieces of sound a second, and 25 pictures.
    if ((line = load(W("C:\\tone.pcm"), 4 * 4410, 1000000, &sounds)) || (line = load(W("C:\\film.rgb"), width * height * 4, 400000, &pictures))) return line;
    for (u32 s = 0, p = 0; s < sounds.count || p < pictures.count;) {
        const int sound_now = s < sounds.count && (p >= pictures.count || s * 10 <= p * 4);
        void** sample = sound_now ? sounds.items[s++] : pictures.items[p++];
        if (sound_now || with_pictures) CHECK(!CALL(writer, 6, sound_now ? sound_stream : picture_stream, sample));
        CALL(sample, 2);
    }
    struct { u32 size; long long times[5]; u64 counts[4]; u32 queued; u64 bytes; u32 rates[4]; } about = {sizeof about};
    CHECK(sizeof about == 112 && !CALL(writer, 13, sound_stream, &about) && about.counts[0] == 10);
    CHECK(!CALL(writer, 11));
    return CALL(writer, 2) ? __LINE__ : 0;
}

// ---- Reading -----------------------------------------------------------

// IMFSourceReaderCallback, for one stream at a time.
static void** reading;
static Samples* into;
static handle done;
static volatile u32 trouble;
static u32 query(void* self, const Guid* id, void** out) { (void)id; *out = self; return 0; }
static u32 count(void* self) { (void)self; return 1; }
static u32 on_sample(void* self, u32 hr, u32 stream, u32 flags, long long time, void** sample) {
    (void)self; (void)time;
    if (hr || flags & ~(at_end | 0x20) || (sample && into->count == most)) trouble = __LINE__;
    if (sample && !trouble) {
        CALL(sample, 1);
        into->items[into->count++] = sample;
    }
    if (trouble || flags & at_end) SetEvent(done);
    else if (CALL(reading, 9, stream, 0u, 0ull, 0ull, 0ull, 0ull)) { trouble = __LINE__; SetEvent(done); }
    return 0;
}
static u32 on_flush(void* self, u32 stream) { (void)self; (void)stream; return 0; }
static u32 on_event(void* self, u32 stream, void* event) { (void)self; (void)stream; (void)event; return 0; }
static void* callback_table[] = {query, count, count, on_sample, on_flush, on_event};
static void** callback[] = {callback_table};

static u32 take(void** reader, u32 stream, void** type, int waits, Samples* out) {
    CHECK(!CALL(reader, 4, all_streams, 0u) && !CALL(reader, 4, stream, 1u));
    CHECK(!CALL(reader, 7, stream, 0ull, type));
    out->count = 0;
    if (waits) {
        for (;;) {
            u32 index = 0, flags = 0;
            long long time = 0;
            void** sample = 0;
            CHECK(!CALL(reader, 9, stream, 0u, &index, &flags, &time, &sample) && !(flags & ~(at_end | 0x20)));
            if (sample) { CHECK(out->count < most); out->items[out->count++] = sample; }
            if (flags & at_end) return sample ? __LINE__ : 0;
        }
    }
    into = out;
    reading = reader;
    CHECK(!CALL(reader, 9, stream, 0u, 0ull, 0ull, 0ull, 0ull));
    CHECK(!WaitForSingleObject(done, 60000));
    return trouble;
}
static u32 read(const u16* name, const u16* sound_name, const u16* film_name, const Guid* mode, int waits) {
    void **reader = 0, **options = 0, **type = 0;
    u32 line;
    CHECK(!MFCreateAttributes((void**)&options, 2) && !CALL(options, 21, mode, 1u));
    if (!waits) CHECK(!CALL(options, 27, &read_callback, callback));
    CHECK(!MFCreateSourceReaderFromURL(name, options, (void**)&reader));
    CALL(options, 2);
    if ((line = sound_type(&type, real, 1, 48000, 32, 192000)) || (line = take(reader, first_audio, type, waits, &sounds))) return line;
    CALL(type, 2);
    // Sound that was coded may begin and end between two units of time.
    if ((line = save(sound_name, &sounds, 10))) return line;
    if (film_name) {
        // The other stream from the start.
        Guid no_format = {0};
        struct { u16 type, pad[3]; long long value; u64 more; } start = {20, {0}, 0, 0};
        CHECK(!CALL(reader, 8, &no_format, &start));
        if ((line = make_type(&type, video, rgb32)) || (line = take(reader, first_video, type, waits, &pictures))) return line;
        CALL(type, 2);
        if ((line = save(film_name, &pictures, 0))) return line;
    }
    return CALL(reader, 2) ? __LINE__ : 0;
}

static u32 files(void) {
    void** options = 0;
    u32 line;
    if ((line = write(W("C:\\whole.mp4"), 0, 1)) || (line = read(W("C:\\whole.mp4"), W("C:\\whole.sound"), W("C:\\whole.film"), &processing, 1))) return line;
    CHECK(!MFCreateAttributes((void**)&options, 1) && !CALL(options, 24, &container, &in_pieces));
    if ((line = write(W("C:\\pieces.mp4"), options, 1))) return line;
    CALL(options, 2);
    if ((line = read(W("C:\\pieces.mp4"), W("C:\\pieces.sound"), W("C:\\pieces.film"), &advanced, 0))) return line;
    if ((line = write(W("C:\\plain.wav"), 0, 0))) return line;
    return read(W("C:\\plain.wav"), W("C:\\plain.sound"), 0, &processing, 1);
}

void entry(void) {
    SAMPLE_APIS(LOAD)
    APIS(LOAD)
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0) || !(done = CreateEventW(0, 0, 0, 0))) ExitProcess(__LINE__);
    u32 line = files();
    if (!line && MFShutdown()) line = __LINE__;
    if (!line) PRINT("whole, pieces, plain\n");
    ExitProcess(line);
}
