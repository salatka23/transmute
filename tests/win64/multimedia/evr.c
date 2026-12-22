// Freestanding AMD64 guest that takes over parts of the enhanced video
// renderer. Its presenter shows a film from a filter graph and pictures from a
// media sink, writing what the mixer gives it to a file; its mixer stands in
// front of the one of the system and works for the presenter of the system.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define SLOT(object, slot) ((*(void***)(object))[slot])
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))SLOT(object, slot))((object), ##__VA_ARGS__))
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void**)) \
    X("ole32.dll", u32, CoRegisterClassObject, (const Guid*,void*,u32,u32,u32*)) \
    X("kernel32.dll", void, Sleep, (u32)) \
    X("user32.dll", handle, GetDesktopWindow, (void)) \
    X("d3d9.dll", void**, Direct3DCreate9, (u32)) \
    X("dxva2.dll", u32, DXVA2CreateDirect3DDeviceManager9, (u32*,void***)) \
    X("evr.dll", u32, MFCreateVideoMixer, (void*,const Guid*,const Guid*,void***)) \
    X("evr.dll", u32, MFCreateVideoSampleFromSurface, (void*,void***)) \
    X("mf.dll", u32, MFCreateVideoRendererActivate, (handle,void***)) \
    X("mf.dll", u32, MFCreatePresentationClock, (void***)) \
    X("mfplat.dll", u32, MFStartup, (u32,u32)) \
    X("mfplat.dll", u32, MFCreateSystemTimeSource, (void***)) \
    X("mfplat.dll", u32, MFCreateMediaType, (void***)) \
    X("mfplat.dll", u32, MFCreateSample, (void***)) \
    X("mfplat.dll", u32, MFCreateMemoryBuffer, (u32,void***))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)
int _fltused;

static const Guid iid_unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}}, iid_factory = {1, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}},
    iid_transform = {0xbf94c121, 0x5b05, 0x4e6f, {0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d}},
    iid_presenter = {0x29aff080, 0x182a, 0x4a5d, {0xaf, 0x3b, 0x44, 0x8f, 0x3a, 0x63, 0x46, 0xcb}},
    iid_clock_sink = {0xf6696e82, 0x74f7, 0x4f3d, {0xa1, 0x78, 0x8a, 0x5e, 0x09, 0xc3, 0x65, 0x9f}},
    iid_client = {0xfa99388a, 0x4383, 0x415a, {0xa9, 0x30, 0xdd, 0x47, 0x2a, 0x8c, 0xf6, 0xf7}},
    iid_device_id = {0xa38d9567, 0x5a9c, 0x4f3c, {0xb2, 0x93, 0x8e, 0xb4, 0x15, 0xb2, 0x79, 0xba}},
    iid_get_service = {0xfa993888, 0x4383, 0x415a, {0xa9, 0x30, 0xdd, 0x47, 0x2a, 0x8c, 0xf6, 0xf7}},
    iid_manager = {0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75}},
    iid_device = {0xd0223b96, 0xbf7a, 0x43fd, {0x92, 0xbd, 0xa4, 0x3b, 0x0d, 0x82, 0xb9, 0xeb}},
    iid_clock = {0x2eb1e945, 0x18b8, 0x4139, {0x9b, 0x1a, 0xd5, 0xd5, 0x84, 0x81, 0x85, 0x30}},
    iid_events = {0x56a868a2, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_renderer = {0xdfdfd197, 0xa9ca, 0x43d8, {0xb3, 0x41, 0x6a, 0xf3, 0x50, 0x37, 0x92, 0xcd}},
    iid_display = {0xa490b1e4, 0xab84, 0x4d31, {0xa1, 0xb2, 0x18, 0x1e, 0x03, 0xb1, 0x07, 0x7a}},
    iid_sink = {0x6ef2a660, 0x47c0, 0x4666, {0xb1, 0x3d, 0xcb, 0xb7, 0x17, 0xf2, 0xfa, 0x2c}},
    render_service = {0x1092a86c, 0xab1a, 0x459a, {0xa3, 0x36, 0x83, 0x1f, 0xbc, 0x4d, 0x11, 0xff}},
    mixer_service = {0x073cd2fc, 0x6cf4, 0x40b7, {0x88, 0x59, 0xe8, 0x95, 0x52, 0xc8, 0x41, 0xf8}},
    presenter_class = {0x12345678, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}},
    presenter_key = {0xba491364, 0xbe50, 0x451e, {0x95, 0xab, 0x6d, 0x4a, 0xcc, 0xc7, 0xda, 0xd8}},
    frame_size = {0x1652c33d, 0xd6b2, 0x4012, {0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d}},
    major_type = {0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}},
    subtype = {0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}},
    independent = {0xc9173739, 0x5e56, 0x461c, {0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f}},
    stride_key = {0x644b4e48, 0x1e02, 0x4516, {0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6}},
    video = {0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}},
    rgb32 = {22, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

enum { frames = 20 }; // of the film
enum { flush, new_type, input, begin, end, end_of_stream, need_input = 0xc00d6d72, no_interface = 0x80004002 };
static volatile u32 trouble, shown, started, stopped, ended, fed;
#define EXPECT(x) do { if (!(x) && !trouble) trouble = __LINE__; } while (0)

static int same(const Guid* a, const Guid* b) {
    for (u32 i = 0; i < 16; ++i) if (((const u8*)a)[i] != ((const u8*)b)[i]) return 0;
    return 1;
}
static u32 count(void* self) { (void)self; return 2; }

// ---- The presenter -----------------------------------------------------

static u32 presenter_query(void* self, const Guid* id, void** out);
static void **mixer, **clock, **host, **device, **manager, **target, **surface;
static handle seen;
static u32 width, height;

static u32 prepare(void) {
    static struct { u32 width, height, format, count, samples, quality, effect, pad; handle window; u32 windowed, depth, depth_format, flags, refresh, interval; } p;
    u32 token = 0;
    void** d3d = Direct3DCreate9(32);
    p.width = p.height = 16, p.format = 22, p.count = p.effect = p.windowed = 1, p.window = GetDesktopWindow(), p.interval = 0x80000000;
    CHECK(d3d && !CALL(d3d, 16, 0u, 1u, p.window, 0x24u, &p, &device));
    CHECK(!DXVA2CreateDirect3DDeviceManager9(&token, &manager) && !CALL(manager, 3, device, token));
    seen = CreateFileW(W("C:\\seen"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(seen != (handle)-1);
    return 0;
}
static u32 choose_type(void) {
    void** type = 0;
    u64 size = 0;
    if (target) CALL(target, 2), CALL(surface, 2), target = surface = 0;
    CHECK(!CALL(mixer, 14, 0u, 0u, &type) && !CALL(type, 8, &frame_size, &size) && !CALL(mixer, 16, 0u, type, 0u));
    CALL(type, 2);
    width = (u32)(size >> 32), height = (u32)size;
    CHECK(!CALL(device, 28, width, height, 21u, 0u, 0u, 1, &surface, 0) && !MFCreateVideoSampleFromSurface(surface, &target));
    return 0;
}
static u32 show_all(void) {
    struct { u32 stream, pad; void* sample; u32 status, pad2; void* events; } out = {0, 0, target, 0, 0, 0};
    struct { int pitch, pad; u8* bits; } lock;
    long long time = 0;
    u32 status = 0, done = 0, hr;
    CHECK(target);
    while (!(hr = CALL(mixer, 25, 0u, 1u, &out, &status))) {
        CHECK(!CALL(target, 35, &time) && WriteFile(seen, &time, 8, &done, 0));
        CHECK(!CALL(surface, 13, &lock, 0, 0x10u));
        for (u32 y = 0; y < height; ++y) CHECK(WriteFile(seen, lock.bits + (long long)y * lock.pitch, width * 4, &done, 0) && done == width * 4);
        CHECK(!CALL(surface, 14));
        ++shown;
    }
    CHECK(hr == need_input);
    return 0;
}
static u32 start(void* self, long long now, long long offset) { (void)self; (void)now; (void)offset; ++started; return 0; }
static u32 stop(void* self, long long now) { (void)self; (void)now; ++stopped; return 0; }
static u32 other(void* self, long long now) { (void)self; (void)now; return 0; }
static u32 message(void* self, u32 what, u64 data) {
    (void)self; (void)data;
    if (!mixer) return 0xc00d36b2;
    if (what == new_type) return choose_type() ? 0xc00d36b4 : 0;
    if (what == input) { const u32 line = show_all(); if (line && !trouble) trouble = line; }
    if (what == end_of_stream) {
        long long now = -10000000, system = 0;
        u32 state = 9;
        // The clock of the renderer runs, though a graph starts it a little before zero.
        EXPECT(started && clock && !CALL(clock, 4, 0u, &now, &system) && now >= -1000000 && system > 0 && !CALL(clock, 6, 0u, &state) && state == 1);
        ended = shown;
        EXPECT(!CALL(host, 3, 1u, (u64)0, (u64)0)); // EC_COMPLETE
    }
    return 0;
}
static u32 current_type(void* self, void** out) { (void)self; *out = 0; return 0x80004001; }

static u32 look(void** lookup, const Guid* service, const Guid* id, void*** out) {
    u32 n = 1;
    *out = 0;
    return CALL(lookup, 3, 0u, 0u, service, id, out, &n);
}
static u32 connect(void* self, void** lookup) {
    (void)self;
    EXPECT(!look(lookup, &mixer_service, &iid_transform, &mixer) && !look(lookup, &render_service, &iid_events, &host) && !look(lookup, &render_service, &iid_clock, &clock));
    return trouble ? 0x80004005 : 0;
}
static u32 disconnect(void* self) {
    (void)self;
    if (mixer) CALL(mixer, 2), CALL(host, 2), CALL(clock, 2);
    mixer = host = clock = 0;
    return 0;
}
static u32 device_kind(void* self, Guid* out) { (void)self; *out = iid_device; return 0; }
static u32 service(void* self, const Guid* service, const Guid* id, void** out) {
    if (!same(service, &render_service)) { *out = 0; return 0xc00d36ba; }
    return presenter_query(self, id, out);
}
static void *presenter_table[] = {presenter_query, count, count, start, stop, other, other, other, message, current_type}, *client_table[] = {presenter_query, count, count, connect, disconnect},
            *device_table[] = {presenter_query, count, count, device_kind}, *service_table[] = {presenter_query, count, count, service};
static void **presenter[] = {presenter_table}, **client[] = {client_table}, **kind[] = {device_table}, **services[] = {service_table};
static u32 presenter_query(void* self, const Guid* id, void** out) {
    (void)self;
    *out = same(id, &iid_unknown) || same(id, &iid_presenter) || same(id, &iid_clock_sink) ? (void*)presenter : same(id, &iid_client) ? (void*)client
         : same(id, &iid_device_id) ? (void*)kind : same(id, &iid_get_service) ? (void*)services : 0;
    if (same(id, &iid_manager)) CALL(manager, 1), *out = manager;
    return *out ? 0 : no_interface;
}
static u32 create(void* self, void* outer, const Guid* id, void** out) { (void)self; return outer ? 0x80040110 : presenter_query(presenter, id, out); }
static u32 factory_query(void* self, const Guid* id, void** out) {
    *out = same(id, &iid_unknown) || same(id, &iid_factory) ? self : 0;
    return *out ? 0 : no_interface;
}
static void* factory_table[] = {factory_query, count, count, create, other};
static void** factory[] = {factory_table};

// ---- A film from a graph -----------------------------------------------

static const Guid class_graph = {0xe436ebb3, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_graph = {0x56a868a9, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_control = {0x56a868b1, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_event = {0x56a868b6, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    iid_filter = {0x56a86895, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}},
    class_evr = {0xfa10746c, 0x9b63, 0x4b6c, {0xbc, 0x49, 0xfc, 0x30, 0x0e, 0xa5, 0xf2, 0x56}};
static u32 film(void) {
    void **graph = 0, **control = 0, **event = 0, **filter = 0, **renderer = 0;
    int code = 0;
    u32 line = prepare();
    if (line) return line;
    CHECK(!CoCreateInstance(&class_graph, 0, 1, &iid_graph, (void**)&graph) && !CoCreateInstance(&class_evr, 0, 1, &iid_filter, (void**)&filter));
    CHECK(!CALL(filter, 0, &iid_renderer, &renderer) && !CALL(renderer, 3, 0, presenter) && mixer && host && clock);
    CHECK(!CALL(graph, 3, filter, W("EVR")) && !CALL(graph, 13, W("C:\\film.avi"), 0));
    CHECK(!CALL(graph, 0, &iid_control, &control) && !CALL(graph, 0, &iid_event, &event));
    CHECK(!(CALL(control, 7) >> 31) && !CALL(event, 9, 30000u, &code) && code == 1 && !CALL(control, 9));
    CHECK(started == 1 && stopped == 1 && ended == frames && shown == frames);
    CALL(renderer, 2); CALL(control, 2); CALL(event, 2);
    CHECK(!CALL(graph, 2) && !CALL(filter, 2) && !mixer);
    CloseHandle(seen);
    return trouble;
}

// ---- Pictures through a media sink -------------------------------------

enum { side = 32, pictures = 6 };
static u32 color(u32 n) { return 0xff000000 | (n * 40) << 16 | (255 - n * 30) << 8 | n * 17; }
static u32 next(void** stream, u32 wanted) {
    for (;;) {
        void** event = 0;
        u32 type = 0, status = 1;
        CHECK(!CALL(stream, 3, 0u, &event) && !CALL(event, 33, &type) && !CALL(event, 35, &status) && !status);
        CALL(event, 2);
        if (type == wanted) return 0;
    }
}
static u32 play(void** sink) {
    void **stream = 0, **handler = 0, **type = 0, **time = 0, **source = 0;
    u32 line;
    CHECK(!CALL(sink, 7, 0u, &stream) && !CALL(stream, 9, &handler) && !MFCreateMediaType(&type));
    CHECK(!CALL(type, 24, &major_type, &video) && !CALL(type, 24, &subtype, &rgb32) && !CALL(type, 22, &frame_size, (u64)side << 32 | side) && !CALL(type, 21, &independent, 1u) &&
          !CALL(type, 21, &stride_key, side * 4u));
    CHECK(!CALL(handler, 6, type));
    CALL(type, 2); CALL(handler, 2);
    CHECK(!MFCreatePresentationClock(&time) && !MFCreateSystemTimeSource(&source) && !CALL(time, 8, source) && !CALL(sink, 9, time) && !CALL(time, 13, (u64)0));
    for (u32 n = 0; n < pictures; ++n) {
        void **sample = 0, **buffer = 0;
        u32* bits = 0;
        if ((line = next(stream, 305))) return line; // MEStreamSinkRequestSample
        CHECK(!MFCreateSample(&sample) && !MFCreateMemoryBuffer(side * side * 4, &buffer) && !CALL(buffer, 3, &bits, 0, 0));
        for (u32 i = 0; i < side * side; ++i) bits[i] = color(n) ^ i % side;
        CHECK(!CALL(buffer, 4) && !CALL(buffer, 6, side * side * 4u) && !CALL(sample, 42, buffer) && !CALL(sample, 36, n * 400000ull) && !CALL(sample, 38, 400000ull));
        CHECK(!CALL(stream, 10, sample));
        CALL(buffer, 2); CALL(sample, 2);
    }
    CHECK(!CALL(stream, 11, 1u, 0, 0)); // the end of a segment
    if ((line = next(stream, 306))) return line; // MEStreamSinkMarker, when all was shown
    CHECK(!CALL(time, 14));
    if ((line = next(stream, 302))) return line;
    CALL(stream, 2);
    CALL(source, 2);
    CHECK(!CALL(sink, 9, 0));
    CALL(time, 2);
    return trouble;
}
static u32 make_sink(void** activate, void*** sink) {
    CHECK(!CALL(activate, 33, &iid_sink, sink));
    return 0;
}
static u32 sink_with_presenter(void) {
    void **activate = 0, **sink = 0;
    u32 line = prepare(), cookie = 0;
    if (line) return line;
    CHECK(!CoRegisterClassObject(&presenter_class, factory, 1, 1, &cookie) && !MFCreateVideoRendererActivate(0, &activate) && !CALL(activate, 24, &presenter_key, &presenter_class));
    if ((line = make_sink(activate, &sink)) || (line = play(sink))) return line;
    CHECK(started == 1 && stopped == 1 && ended == pictures && shown == pictures);
    CHECK(!CALL(sink, 11) && !mixer);
    CALL(sink, 2); CALL(activate, 2);
    CloseHandle(seen);
    return trouble;
}

// ---- A mixer in front of the mixer -------------------------------------

static void** real;
static u32 mixer_query(void* self, const Guid* id, void** out) {
    if (!same(id, &iid_unknown) && !same(id, &iid_transform)) return CALL(real, 0, id, out);
    *out = self;
    return 0;
}
#define PASS(n) static u32 pass##n(void* self, u64 a, u64 b, u64 c, u64 d) { (void)self; const u32 hr = CALL(real, n, a, b, c, d); if (n == 24 && !hr) ++fed; return hr; }
#define SLOTS(X) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25)
SLOTS(PASS)
#define NAME(n) pass##n,
static void* front_table[] = {mixer_query, count, count, SLOTS(NAME)};
static void** front[] = {front_table};

static u32 sink_with_mixer(void) {
    void **activate = 0, **sink = 0, **renderer = 0, **services = 0, **display = 0;
    struct { u32 size; int width, height; u16 planes, bits; u32 rest[6]; } header = {40};
    u32 *image = 0, bytes = 0, line;
    long long time = 0;
    CHECK(!MFCreateVideoMixer(0, &iid_device, &iid_transform, &real) && !MFCreateVideoRendererActivate(0, &activate));
    if ((line = make_sink(activate, &sink))) return line;
    CHECK(!CALL(sink, 0, &iid_renderer, &renderer) && !CALL(renderer, 3, front, 0) && !CALL(sink, 0, &iid_get_service, &services));
    CHECK(!CALL(services, 3, &render_service, &iid_display, &display));
    if ((line = play(sink))) return line;
    CHECK(fed == pictures && !CALL(display, 12, &header, &image, &bytes, &time));
    CHECK(header.width == side && header.height == side && header.bits == 32 && time == (pictures - 1) * 400000ll);
    for (u32 i = 0; i < side * side; ++i) CHECK(((image[i] ^ color(pictures - 1) ^ i % side) & 0xffffff) == 0);
    CALL(display, 2); CALL(services, 2); CALL(renderer, 2);
    CHECK(!CALL(sink, 11));
    CALL(sink, 2); CALL(activate, 2);
    return trouble;
}

#define LOAD(lib,result,name,args) if (!(name = (result(*)args)GetProcAddress(LoadLibraryW(W(lib)), #name))) ExitProcess(__LINE__);
void entry(u64 mode) {
    APIS(LOAD)
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0)) ExitProcess(__LINE__);
    ExitProcess(mode == 0 ? film() : mode == 1 ? sink_with_presenter() : sink_with_mixer());
}
