// Freestanding AMD64 guest that reads files from a web server: as byte streams
// and with the source reader. web.py is the server and knows what was sent.
#include "samples.h"

#define APIS(X) \
    X("mfplat.dll", u32, MFCreateSourceResolver, (void**)) \
    X("mfreadwrite.dll", u32, MFCreateSourceReaderFromURL, (const u16*,void*,void**)) \
    X("ole32.dll", void, CoTaskMemFree, (void*)) \
    X("kernel32.dll", u32, GetTickCount, (void))
APIS(API)
int _fltused;

static const Guid byte_stream = {0xad4c1b00, 0x4bf7, 0x422f, {0x91, 0x75, 0x75, 0x66, 0x93, 0xd9, 0x13, 0x0d}},
    attributes = {0x2cd2d921, 0xc447, 0x44a7, {0xa1, 0x3c, 0x4a, 0xda, 0xbf, 0xc2, 0x47, 0xe3}},
    cache_control = {0x71ce469c, 0xf34b, 0x49ea, {0xa5, 0x6b, 0x2d, 0x2a, 0x10, 0xe5, 0x11, 0x49}},
    origin_name = {0xfc358288, 0x3cb6, 0x460c, {0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a}},
    content_type = {0xfc358289, 0x3cb6, 0x460c, {0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a}},
    modified = {0xfc35828b, 0x3cb6, 0x460c, {0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a}},
    effective_url = {0x9afa0209, 0x89d1, 0x42af, {0x84, 0x56, 0x1d, 0xe6, 0xb5, 0x62, 0xd6, 0x91}}, none = {0};
enum { readable = 1, seekable = 4, slow_seek = 0x100, partly_here = 0x200, no_network = 0x800, length = 600000 };
enum { server_not_found = 0xc00d0035, file_not_found = 0xc00d001a, wrong_type = 0xc00d36c4, wrong_scheme = 0xc00d36c3, unknown_length = 0xc00d36fb,
       name_not_resolved = 0x80072ee7 };

static u64 port;
static u16 address[128];
static u8 data[length + 1];
static const u16* url(const u16* scheme, const u16* name) {
    u16 digits[8], *out = address;
    u32 n = 0;
    while (*scheme) *out++ = *scheme++;
    for (const u16* host = W("://127.0.0.1:"); *host;) *out++ = *host++;
    for (u64 left = port; left; left /= 10) digits[n++] = (u16)('0' + left % 10);
    while (n) *out++ = digits[--n];
    while (*name) *out++ = *name++;
    *out = 0;
    return address;
}
static u32 resolve(const u16* name, void*** out) {
    void **resolver = 0, **object = 0;
    u32 kind = 9, hr = MFCreateSourceResolver((void**)&resolver);
    if (hr) return hr;
    hr = CALL(resolver, 3, name, 2u, 0ull, &kind, &object); // a byte stream
    CALL(resolver, 2);
    if (hr) return hr;
    if (kind != 1 || CALL(object, 0, &byte_stream, out)) return __LINE__;
    CALL(object, 2);
    return 0;
}
static u8 at(u32 place) { return (u8)(place * 7 + (place >> 8) * 13 + (place >> 16)); } // as web.py makes it
static u32 read(void** stream, u64 place, u32 size) {
    u32 done = 0;
    CHECK(!CALL(stream, 7, place) && !CALL(stream, 9, data, size, &done) && done == (place + size > length ? length - (u32)place : size));
    for (u32 i = 0; i < done; ++i) if (data[i] != at((u32)place + i)) return __LINE__;
    return 0;
}
static u32 caps(void** stream) { u32 v = 0; return CALL(stream, 3, &v) ? 0 : v; }
static int same(const u16* a, const u16* b) { while (*a && *a == *b) ++a, ++b; return *a == *b; }

static u32 file_with_size(const u16* name, u32 expected, int moved) {
    void **stream = 0, **about = 0, **cache = 0;
    u64 size = 0, *ranges = 0;
    u16 text[128];
    u32 line, n = 0, active = 9, at_end = 9;
    u8 stamp[8];
    CHECK(!resolve(url(W("http"), name), &stream) && caps(stream) == expected && !CALL(stream, 4, &size) && size == length);
    CHECK(!CALL(stream, 0, &attributes, &about) && CALL(about, 3, &origin_name, 0ull) == 0xc00d36e6);
    CHECK(!CALL(about, 12, &effective_url, text, 128u, &n) && same(text, url(W("http"), moved ? W("/ranged") : name)));
    CHECK(!CALL(about, 12, &content_type, text, 128u, &n) && same(text, W("application/x-noise")));
    CHECK(!CALL(about, 15, &modified, stamp, 8u, &n) && n == 8 && *(u64*)stamp == 0x01b99460a37c4180ull);
    CALL(about, 2);
    if ((line = read(stream, length - 1000, 2000))) return line;
    CHECK(!CALL(stream, 8, &at_end) && at_end == 1);
    if ((line = read(stream, 5, 1000)) || (line = read(stream, 400000, 100000))) return line;
    CHECK(!CALL(stream, 8, &at_end) && !at_end);
    CHECK(!CALL(stream, 0, &cache_control, &cache) && !CALL(cache, 6, &active) && !active && !CALL(cache, 4, &n, &ranges));
    CHECK(n == (expected & slow_seek ? 1 : 3) && (n == 1 ? ranges[0] == 0 && ranges[1] == length : ranges[0] == 5 && ranges[4] <= length - 1000 && ranges[5] == length));
    CoTaskMemFree(ranges);
    CALL(cache, 2);
    if ((line = read(stream, 0, length))) return line;
    CHECK(caps(stream) == (readable | seekable | no_network));
    CHECK(!CALL(stream, 17) && CALL(stream, 9, data, 10u, &n)); // Close
    CALL(stream, 2);
    return 0;
}
static u32 endless(void) {
    void** stream = 0;
    u64 size = 0;
    u32 line, end = 9, place = 0;
    CHECK(!resolve(url(W("http"), W("/endless")), &stream) && caps(stream) == (readable | partly_here));
    CHECK(CALL(stream, 4, &size) == unknown_length && !CALL(stream, 8, &end) && !end);
    for (; place < length; place += 10007) if ((line = read(stream, place, 10007))) return line;
    CHECK(!CALL(stream, 4, &size) && size == length && caps(stream) == (readable | seekable | no_network));
    line = read(stream, 5000, 5000);
    CALL(stream, 2);
    return line;
}
static u32 errors(int private) {
    void** stream = 0;
    if (private) {
        CHECK(resolve(W("http://nowhere.invalid/film.avi"), &stream) == server_not_found);
        CHECK(resolve(W("httpd://nowhere.invalid/film.avi"), &stream) == name_not_resolved);
        CHECK(resolve(W("mms://nowhere.invalid/film.avi"), &stream) == name_not_resolved);
        return 0;
    }
    CHECK(resolve(url(W("http"), W("/missing")), &stream) == file_not_found && resolve(url(W("mms"), W("/missing")), &stream) == file_not_found);
    CHECK(resolve(url(W("httpt"), W("/ranged")), &stream) == wrong_type && resolve(url(W("httpu"), W("/ranged")), &stream) == wrong_type);
    CHECK(resolve(url(W("gopher"), W("/ranged")), &stream) == wrong_scheme);
    CHECK(!resolve(url(W("mms"), W("/ranged")), &stream));
    return CALL(stream, 2) ? __LINE__ : 0;
}

// A read that waits for the server ends when the stream is closed.
static handle told;
static u32 query(void* self, const Guid* id, void** out) { (void)id; *out = self; return 0; }
static u32 count(void* self) { (void)self; return 1; }
static u32 parameters(void* self, u32* flags, u32* queue) { (void)self; (void)flags; (void)queue; return 0x80004001; }
static void** stalled;
static volatile u32 outcome, read_done;
static u32 invoked(void* self, void* result) {
    u32 done = 9;
    (void)self;
    outcome = CALL(stalled, 11, result, &done);
    read_done = done;
    SetEvent(told);
    return 0;
}
static void* callback_table[] = {query, count, count, parameters, invoked};
static void** callback[] = {callback_table};
static u32 stall(void) {
    told = CreateEventW(0, 0, 0, 0);
    CHECK(!resolve(url(W("http"), W("/stall")), &stalled) && !CALL(stalled, 10, data, 5000u, callback, 0ull));
    CHECK(WaitForSingleObject(told, 300) == 258); // the server says no more for now
    const u32 before = GetTickCount();
    CHECK(!CALL(stalled, 17) && !WaitForSingleObject(told, 5000) && GetTickCount() - before < 3000);
    CHECK(outcome && !read_done);
    CALL(stalled, 2);
    return 0;
}

// Every sample goes to a file: its stream, time and size, and the data.
static u32 samples(const u16* name, int jump) {
    typedef struct { u16 type, pad[3]; long long value; u64 more; } Variant;
    void** reader = 0;
    const handle out = CreateFileW(W("C:\\seen"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(out != (handle)-1 && !MFCreateSourceReaderFromURL(url(W("http"), name), 0, (void**)&reader));
    CHECK(!CALL(reader, 4, 0xfffffffeu, 1u));
    for (u32 n = 0;; ++n) {
        if (jump && n == 5) {
            const Variant to = {.type = 20, .value = 1500000000}; // 150 seconds
            CHECK(!CALL(reader, 8, &none, &to));
        }
        if (jump && n == 10) break;
        void **sample = 0, **buffer = 0;
        u32 stream = 0, flags = 0, size = 0, done = 0;
        long long time = 0;
        u8* bytes = 0;
        CHECK(!CALL(reader, 9, 0xfffffffeu, 0u, &stream, &flags, &time, &sample));
        if (!sample) {
            CHECK(flags & 2);
            // Any other stream ends, too.
            if (CALL(reader, 9, 0xfffffffeu, 0u, &stream, &flags, &time, &sample) || !sample) break;
        }
        CHECK(!CALL(sample, 41, &buffer) && !CALL(buffer, 3, &bytes, 0ull, &size));
        const long long head[3] = {stream, time, size};
        CHECK(WriteFile(out, head, 24, &done, 0) && WriteFile(out, bytes, size, &done, 0) && done == size);
        CALL(buffer, 4); CALL(buffer, 2); CALL(sample, 2);
    }
    CALL(reader, 2);
    CloseHandle(out);
    return 0;
}

void entry(u64 mode, u64 at_port) {
    SAMPLE_APIS(LOAD)
    APIS(LOAD)
    port = at_port;
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0)) ExitProcess(__LINE__);
    u32 line = __LINE__;
    switch (mode) {
    case 0: line = file_with_size(W("/ranged"), readable | seekable | partly_here, 0); break;
    case 1: line = file_with_size(W("/plain"), readable | seekable | slow_seek | partly_here, 0); break;
    case 2: line = file_with_size(W("/broken"), readable | seekable | partly_here, 0); break;
    case 3: line = file_with_size(W("/moved"), readable | seekable | partly_here, 1); break;
    case 4: line = endless(); break;
    case 5: line = errors(0); break;
    case 6: line = errors(1); break;
    case 7: line = stall(); break;
    case 8: line = samples(W("/film.avi"), 0); break;
    case 9: line = samples(W("/song.mp3"), 1); break;
    case 10: line = samples(W("/radio"), 0); break;
    }
    if (!line && MFShutdown()) line = __LINE__;
    ExitProcess(line);
}
