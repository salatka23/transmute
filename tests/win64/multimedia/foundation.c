// Freestanding AMD64 guest that reads media files with a Media Foundation
// media source: descriptors through its own calls, samples through callbacks
// on a work queue. foundation.py compares the samples with the files.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define APIS(X) \
    X("mfplat.dll", u32, MFStartup, (u32,u32)) \
    X("mfplat.dll", u32, MFShutdown, (void)) \
    X("mfplat.dll", u32, MFCreateSourceResolver, (void**)) \
    X("mfplat.dll", u32, MFAllocateWorkQueue, (u32*)) \
    X("mfplat.dll", u32, MFUnlockWorkQueue, (u32))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct { u16 type, pad[3]; u64 value, more; } Variant;
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))

static const Guid major_type = {0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}},
    subtype = {0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}},
    sample_rate = {0x5faeeae7, 0x0290, 0x4c31, {0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba}},
    duration = {0x6c990d33, 0xbb8e, 0x477a, {0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a}},
    unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}},
    async_callback = {0xa27003cf, 0x2354, 0x4f2a, {0x8d, 0x6a, 0xab, 0x7c, 0xff, 0x15, 0x43, 0x7e}};

enum { source_started = 201, stream_started = 202, new_stream = 205, stream_end = 212, media_sample = 213 };

static void** stream;
static handle output, finished;
static u32 queue, reader_line, samples, main_thread;
static long long position;

static int same(const Guid* a, const Guid* b) {
    for (u32 i = 0; i < 16; ++i) if (((const u8*)a)[i] != ((const u8*)b)[i]) return 0;
    return 1;
}

// ---- The callback object -----------------------------------------------

static u32 query(void* self, const Guid* id, void** out) {
    if (!same(id, &unknown) && !same(id, &async_callback)) { *out = 0; return 0x80004002; }
    *out = self;
    return 0;
}
static u32 count(void* self) { (void)self; return 2; }
static u32 parameters(void* self, u32* flags, u32* which) {
    (void)self;
    *flags = 0;
    *which = queue;
    return 0;
}
static u32 next_event(void);

static u32 write_sample(void** sample) {
    long long time = -1, length = -1;
    CHECK(!CALL(sample, 35, &time) && !CALL(sample, 37, &length));
    // The clock of a file has the resolution of its samples.
    CHECK(time - position < 1000 && position - time < 1000 && length > 0);
    position = time + length;
    void** buffer = 0;
    u8* data = 0;
    u32 room = 0, size = 0, done = 0;
    CHECK(!CALL(sample, 41, &buffer) && !CALL(buffer, 3, &data, &room, &size) && size && size <= room);
    CHECK(WriteFile(output, &size, 4, &done, 0) && WriteFile(output, data, size, &done, 0) && done == size);
    CHECK(!CALL(buffer, 4) && CALL(buffer, 2) == 1); // the sample keeps it
    ++samples;
    return 0;
}

static u32 read_event(void* result) {
    void** event = 0;
    u32 type = 0, status = 1;
    CHECK(GetCurrentThreadId() != main_thread);
    CHECK(!CALL(stream, 5, result, &event) && !CALL(event, 33, &type) && !CALL(event, 35, &status) && !status);
    if (type == stream_end) {
        CHECK(!CALL(event, 2));
        SetEvent(finished);
        return 0;
    }
    if (type == media_sample) {
        Variant value = {0};
        CHECK(!CALL(event, 36, &value) && value.type == 13);
        const u32 line = write_sample((void**)value.value);
        if (line) return line;
        CALL((void*)value.value, 2);
    } else CHECK(type == stream_started);
    CHECK(!CALL(event, 2));
    CHECK(!CALL(stream, 9, (void*)0)); // RequestSample
    return next_event();
}
static u32 invoke(void* self, void* result) {
    (void)self;
    if ((reader_line = read_event(result))) SetEvent(finished);
    return 0;
}
static void* const callback_methods[] = {query, count, count, parameters, invoke};
static const struct { void* const* methods; } callback = {callback_methods};
static u32 next_event(void) { CHECK(!CALL(stream, 4, &callback, (void*)0)); return 0; }

// ---- One file ----------------------------------------------------------

static u32 read_file(void** resolver, const u16* name, const u16* written, u32 tag, u32 rate, long long* length) {
    u32 kind = 9, streams = 0, value = 0, type = 0;
    int selected = 0;
    void **source = 0, **presentation = 0, **descriptor = 0, **handler = 0, **format = 0, **event = 0;
    CHECK(!CALL(resolver, 3, name, 1u, (void*)0, &kind, &source) && !kind && source);
    CHECK(!CALL(source, 8, &presentation) && !CALL(presentation, 33, &streams) && streams == 1);
    CHECK(!CALL(presentation, 8, &duration, length));
    CHECK(!CALL(presentation, 34, 0u, &selected, &descriptor) && selected && !CALL(descriptor, 34, &handler));
    Guid id;
    CHECK(!CALL(handler, 7, &format) && !CALL(format, 10, &major_type, &id) && id.a == 0x73647561);
    CHECK(!CALL(format, 10, &subtype, &id) && id.a == tag && !CALL(format, 7, &sample_rate, &value) && value == rate);

    output = CreateFileW(written, 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(output != (handle)-1);
    position = 0;
    samples = 0;
    const Variant beginning = {0};
    CHECK(!CALL(source, 9, presentation, (void*)0, &beginning));
    CHECK(!CALL(source, 3, 0u, &event) && !CALL(event, 33, &type) && type == new_stream);
    Variant announced = {0};
    CHECK(!CALL(event, 36, &announced) && announced.type == 13 && !CALL(event, 2));
    stream = (void**)announced.value;
    CHECK(!CALL(source, 3, 0u, &event) && !CALL(event, 33, &type) && type == source_started && !CALL(event, 2));
    CHECK(!next_event() && !WaitForSingleObject(finished, 30000));
    if (reader_line) return reader_line;
    const long long missing = *length - position;
    CHECK(samples && missing < 1000 && missing > -1000);

    CHECK(!CALL(source, 12) && CALL(source, 9, presentation, (void*)0, &beginning) == 0xc00d3e85); // MF_E_SHUTDOWN
    CALL(stream, 2);
    CALL(format, 2);
    CALL(handler, 2);
    CALL(descriptor, 2);
    CALL(presentation, 2);
    CHECK(!CALL(source, 2) && CloseHandle(output));
    return 0;
}

static u32 test(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    main_thread = GetCurrentThreadId();
    CHECK(!MFStartup(0x20070, 0) && !MFAllocateWorkQueue(&queue) && (finished = CreateEventW(0, 0, 0, 0)));
    void **resolver = 0, **source = 0;
    u32 kind = 0, line;
    long long length;
    CHECK(!MFCreateSourceResolver((void**)&resolver));
    CHECK(CALL(resolver, 3, W("C:\\missing.wav"), 1u, (void*)0, &kind, &source) == 0x80070002 && !source);
    CHECK(CALL(resolver, 3, W("C:\\noise.wav"), 1u, (void*)0, &kind, &source) == 0xc00d36c4 && !source); // unsupported bytes
    if ((line = read_file(resolver, W("C:\\tone.wav"), W("C:\\wave.out"), 1, 8000, &length))) return line;
    CHECK(length == 7500000);
    if ((line = read_file(resolver, W("file:///C:/tone.m4a"), W("C:\\aac.out"), 0x1610, 44100, &length))) return line;
    CHECK(!CALL(resolver, 2) && !MFUnlockWorkQueue(queue) && !MFShutdown());
    return 0;
}

void entry(void) {
    const u32 line = test();
    if (!line) PRINT("read the sources\n");
    ExitProcess(line);
}
