// Freestanding AMD64 guest that uses DirectShow the way players and capture
// programs do: a file rendered in its window and to the sound device, pictures
// taken out by the sample grabber, a jump into the middle with a still picture,
// and a copy written through the capture graph builder. directshow.py compares
// what is seen, heard and written.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void**))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)
int _fltused;

#define QUARTZ(name, a) static const Guid name = {a, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}}
QUARTZ(iid_filter, 0x56a86895);
QUARTZ(iid_graph, 0x56a868a9);
QUARTZ(iid_control, 0x56a868b1);
QUARTZ(iid_basic_video, 0x56a868b5);
QUARTZ(iid_event, 0x56a868b6);
static const Guid class_graph = {0xe436ebb3, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_seeking = {0x36b73880, 0xc2c8, 0x11cf, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}},
    class_grabber = {0xc1f400a0, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}},
    class_null = {0xc1f400a4, 0x3f08, 0x11d3, {0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37}},
    iid_grabber = {0x6b652fff, 0x11fe, 0x4fce, {0x92, 0xad, 0x02, 0x66, 0xb5, 0xd7, 0xc7, 0x8f}},
    class_builder = {0xbf87b6e1, 0x8c27, 0x11d0, {0xb3, 0xf0, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5}},
    iid_builder = {0x93e5a4e0, 0x2d50, 0x11d2, {0xab, 0xfa, 0x00, 0xa0, 0xc9, 0xc6, 0xe3, 0x8d}},
    kind_avi = {0xe436eb88, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    kind_rgb32 = {0xe436eb7e, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    kind_video = {0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
typedef struct { Guid major, sub; int fixed, temporal; u32 size; Guid format; void* unknown; u32 length; void* block; } MediaType;

enum { width = 160, height = 96, picture = width * height * 4, complete = 1 };
static const u16* film;
static void **graph, **control, **event, **seeking;

static u32 make(const Guid* class, const Guid* id, void*** out) { return CoCreateInstance(class, 0, 1, id, (void**)out); }
static u32 begin(void) {
    CHECK(!make(&class_graph, &iid_graph, &graph));
    CHECK(!CALL(graph, 0, &iid_control, &control) && !CALL(graph, 0, &iid_event, &event) && !CALL(graph, 0, &iid_seeking, &seeking));
    return 0;
}
static u32 play_to_the_end(void) {
    int code = 0;
    CHECK(!(CALL(control, 7) >> 31) && !CALL(event, 9, 30000u, &code) && code == complete && !CALL(control, 9));
    return 0;
}
static u32 end(void) {
    CALL(seeking, 2); CALL(event, 2); CALL(control, 2);
    CHECK(!CALL(graph, 2));
    return 0;
}
static u32 write_file(const u16* name, const void* data, u32 size) {
    const handle file = CreateFileW(name, 0x40000000, 0, 0, 2, 0x80, 0);
    u32 done = 0;
    CHECK(file != (handle)-1 && WriteFile(file, data, size, &done, 0) && done == size);
    CloseHandle(file);
    return 0;
}

static u32 player(void) {
    void** video = 0;
    int w = 0, h = 0;
    long long length = 0;
    u32 line;
    if ((line = begin())) return line;
    CHECK(!CALL(graph, 13, film, 0) && !CALL(graph, 0, &iid_basic_video, &video));
    CHECK(!CALL(video, 10, &w) && !CALL(video, 11, &h) && w == width && h == height);
    CALL(video, 2);
    CHECK(!CALL(seeking, 10, &length) && length == 10000000);
    if ((line = play_to_the_end())) return line;
    return end();
}

// The picture on display half way, and then the rest of the film.
static u32 middle(void) {
    static struct { u8 header[40], bits[picture]; } image;
    void** video = 0;
    long long from = 5000000, at = 0;
    int size = 0;
    u32 state = 9, line;
    if ((line = begin())) return line;
    CHECK(!CALL(graph, 13, film, 0) && !CALL(graph, 0, &iid_basic_video, &video));
    CHECK(!CALL(seeking, 14, &from, 1u, 0, 0u) && !(CALL(control, 8) >> 31) && !CALL(control, 10, 10000u, &state) && state == 1);
    CHECK(!CALL(seeking, 12, &at) && at == from);
    CHECK(!CALL(video, 36, &size, 0) && size == sizeof image && !CALL(video, 36, &size, &image));
    CALL(video, 2);
    if ((line = write_file(W("C:\\still"), image.bits, picture))) return line;
    if ((line = play_to_the_end())) return line;
    return end();
}

// ISampleGrabberCB, which writes the pictures to a file.
static handle seen;
static volatile u32 trouble;
static u32 query(void* self, const Guid* id, void** out) { (void)id; *out = self; return 0; }
static u32 count(void* self) { (void)self; return 1; }
static u32 on_sample(void* self, double time, void* sample) { (void)self; (void)time; (void)sample; return 0; }
static u32 on_picture(void* self, double time, const u8* data, int size) {
    (void)self;
    u32 done = 0;
    if (size != picture || !WriteFile(seen, &time, 8, &done, 0) || !WriteFile(seen, data, picture, &done, 0) || done != picture) trouble = __LINE__;
    return 0;
}
static void* callback_table[] = {query, count, count, on_sample, on_picture};
static void** callback[] = {callback_table};

static u32 grabber(void) {
    void **filter = 0, **null = 0, **grabber = 0, **builder = 0, **source = 0;
    const MediaType wanted = {.major = kind_video, .sub = kind_rgb32};
    u32 line;
    seen = CreateFileW(W("C:\\seen"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(seen != (handle)-1);
    if ((line = begin())) return line;
    CHECK(!make(&class_grabber, &iid_filter, &filter) && !make(&class_null, &iid_filter, &null) && !CALL(filter, 0, &iid_grabber, &grabber));
    CHECK(!CALL(grabber, 4, &wanted) && !CALL(grabber, 9, callback, 1u));
    CHECK(!CALL(graph, 3, filter, W("Grabber")) && !CALL(graph, 3, null, W("Null")));
    CHECK(!make(&class_builder, &iid_builder, &builder) && !CALL(builder, 3, graph) && !CALL(graph, 14, film, W("Source"), &source));
    CHECK(!CALL(builder, 7, 0, 0, source, filter, null) && !CALL(builder, 7, 0, 0, source, 0, 0)); // the pictures, the sound
    if ((line = play_to_the_end())) return line;
    CALL(grabber, 2); CALL(filter, 2); CALL(null, 2); CALL(source, 2); CALL(builder, 2);
    if ((line = end())) return line;
    CloseHandle(seen);
    return trouble;
}

// Both streams go through the builder one after the other, as in programs that compress a file anew.
static u32 copy(void) {
    void **builder = 0, **mux = 0, **sink = 0, **source = 0;
    u32 line;
    if ((line = begin())) return line;
    CHECK(!make(&class_builder, &iid_builder, &builder) && !CALL(builder, 3, graph));
    CHECK(!CALL(builder, 5, &kind_avi, W("C:\\copy.avi"), &mux, &sink) && !CALL(graph, 14, film, W("Source"), &source));
    CHECK(!CALL(builder, 7, 0, 0, source, 0, mux) && !CALL(builder, 7, 0, 0, source, 0, mux));
    CALL(mux, 2); CALL(sink, 2); CALL(source, 2); CALL(builder, 2);
    if ((line = play_to_the_end())) return line;
    return end();
}

#define LOAD(lib,result,name,args) if (!(name = (result(*)args)GetProcAddress(LoadLibraryW(W(lib)), #name))) ExitProcess(__LINE__);
void entry(u64 mode) {
    APIS(LOAD)
    if (CoInitializeEx(0, 0)) ExitProcess(__LINE__);
    film = W("C:\\film.avi");
    ExitProcess(mode == 0 ? player() : mode == 1 ? middle() : mode == 2 ? grabber() : copy());
}
