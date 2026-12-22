// Freestanding AMD64 guest that plays a film with sound: through a topology
// and the media session, with the pictures handed to a callback, and with the
// player on top of them. play.py compares what is seen and heard.
#include "samples.h"

#define APIS(X) \
    X("kernel32.dll", u64, GetTickCount64, (void)) \
    X("mfplat.dll", u32, MFCreateSourceResolver, (void**)) \
    X("mf.dll", u32, MFCreateTopology, (void**)) \
    X("mf.dll", u32, MFCreateTopologyNode, (u32,void**)) \
    X("mf.dll", u32, MFCreateMediaSession, (void*,void**)) \
    X("mf.dll", u32, MFCreateAudioRendererActivate, (void**)) \
    X("mf.dll", u32, MFCreateSampleGrabberSinkActivate, (void*,void*,void**)) \
    X("user32.dll", void*, CreateWindowExW, (u32,const u16*,const u16*,u32,int,int,int,int,void*,void*,void*,void*)) \
    X("user32.dll", int, PeekMessageW, (void*,void*,u32,u32,u32)) \
    X("user32.dll", u64, DispatchMessageW, (const void*)) \
    X("user32.dll", int, DestroyWindow, (void*)) \
    X("mfplay.dll", u32, MFPCreateMediaPlayer, (const u16*,int,u32,void*,void*,void**))
APIS(API)

static const Guid none = {0}, media_source = {0x279a808d, 0xaec7, 0x40c8, {0x9c, 0x6b, 0xa6, 0xb4, 0x92, 0xc7, 0x8a, 0x66}},
    node_source = {0x835c58ec, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6}},
    node_presentation = {0x835c58ed, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6}},
    node_stream = {0x835c58ee, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6}};
typedef struct { u16 type, pad[3]; long long value; u64 more; } Variant;
static const u16* film;
int _fltused;

static u32 query(void* self, const Guid* id, void** out) { (void)id; *out = self; return 0; }
static u32 count(void* self) { (void)self; return 1; }

// ---- The session -------------------------------------------------------

// IMFSampleGrabberSinkCallback, which writes the pictures to a file.
static handle seen;
static volatile u32 trouble;
static u32 on_clock(void* self, long long time, long long at) { (void)self; (void)time; (void)at; return 0; }
static u32 on_clock_stop(void* self, long long time) { (void)self; (void)time; return 0; }
static u32 on_clock_rate(void* self, long long time, float rate) { (void)self; (void)time; (void)rate; return 0; }
static u32 on_set_clock(void* self, void* clock) { (void)self; (void)clock; return 0; }
static u32 on_picture(void* self, const Guid* major, u32 flags, long long time, long long length, const u8* data, u32 size) {
    (void)self; (void)flags;
    const long long times[] = {time, length};
    u32 done = 0;
    if (major->a != video || size != width * height * 4 || !WriteFile(seen, times, 16, &done, 0) || !WriteFile(seen, data, size, &done, 0) || done != size)
        trouble = __LINE__;
    return 0;
}
static u32 on_shutdown(void* self) { (void)self; return 0; }
static void* grabber_table[] = {query, count, count, on_clock, on_clock_stop, on_clock_stop, on_clock_stop, on_clock_rate, on_set_clock, on_picture, on_shutdown};
static void** grabber[] = {grabber_table};

// Waits for an event of the session. Nothing on the way may have failed.
static u32 wait_for(void** session, u32 wanted) {
    for (;;) {
        void** event = 0;
        u32 kind = 0, status = 1;
        CHECK(!CALL(session, 3, 0u, &event) && !CALL(event, 33, &kind) && !CALL(event, 35, &status));
        CALL(event, 2);
        if (status) return __LINE__;
        if (kind == wanted) return 0;
    }
}
static u32 open(const u16* name, void*** source, void*** presentation) {
    void **resolver = 0, **object = 0;
    u32 kind = 9;
    CHECK(!MFCreateSourceResolver((void**)&resolver) && !CALL(resolver, 3, name, 1u, 0ull, &kind, &object) && !kind);
    CHECK(!CALL(object, 0, &media_source, source) && !CALL(*source, 8, presentation));
    CALL(object, 2);
    CALL(resolver, 2);
    return 0;
}
// One branch for each stream, and the session is left to find out what goes between the ends.
static u32 connect(void** source, void** presentation, void*** topology) {
    u32 streams = 0;
    CHECK(!MFCreateTopology((void**)topology) && !CALL(presentation, 33, &streams) && streams == 2);
    for (u32 i = 0; i < streams; ++i) {
        void **stream = 0, **types = 0, **from = 0, **to = 0, **sink = 0, **type = 0;
        u32 selected = 0, line;
        Guid major;
        CHECK(!CALL(presentation, 34, i, &selected, &stream) && selected && !CALL(stream, 34, &types) && !CALL(types, 8, &major));
        CHECK(!MFCreateTopologyNode(1, (void**)&from) && !MFCreateTopologyNode(0, (void**)&to));
        CHECK(!CALL(from, 27, &node_source, source) && !CALL(from, 27, &node_presentation, presentation) && !CALL(from, 27, &node_stream, stream));
        if (major.a == video) {
            if ((line = make_type(&type, video, rgb32))) return line;
            CHECK(!MFCreateSampleGrabberSinkActivate(type, grabber, (void**)&sink));
            CALL(type, 2);
        } else CHECK(!MFCreateAudioRendererActivate((void**)&sink));
        CHECK(!CALL(to, 33, sink) && !CALL(*topology, 34, from) && !CALL(*topology, 34, to) && !CALL(from, 40, 0u, to, 0u));
        CALL(stream, 2); CALL(types, 2); CALL(from, 2); CALL(to, 2); CALL(sink, 2);
    }
    return 0;
}
static u32 session(void) {
    void **source = 0, **presentation = 0, **topology = 0, **session = 0;
    Variant start = {0};
    u32 line;
    seen = CreateFileW(W("C:\\seen"), 0x40000000, 0, 0, 2, 0x80, 0);
    CHECK(seen != (handle)-1);
    if ((line = open(film, &source, &presentation)) || (line = connect(source, presentation, &topology))) return line;
    CHECK(!MFCreateMediaSession(0, (void**)&session) && !CALL(session, 7, 0u, topology) && !CALL(session, 9, &none, &start));
    if ((line = wait_for(session, 103)) || (line = wait_for(session, 107))) return line; // started, ended
    CHECK(!CALL(session, 12));
    if ((line = wait_for(session, 106))) return line; // closed
    CHECK(!CALL(source, 12) && !CALL(session, 13));
    CALL(session, 2); CALL(topology, 2); CALL(presentation, 2); CALL(source, 2);
    CloseHandle(seen);
    return trouble;
}

// ---- The player --------------------------------------------------------

typedef struct { u32 type, status; void* player; u32 state; void* store; } Event;
static struct { u32 type, state; } events[64];
static volatile u32 happened;
static u32 known;
static handle news;
static u32 on_player(void* self, const Event* e) {
    (void)self;
    if (e->status || happened == 64) trouble = __LINE__;
    else {
        events[happened].type = e->type;
        events[happened].state = e->state;
        ++happened;
    }
    SetEvent(news);
    return 0;
}
static void* player_table[] = {query, count, count, on_player};
static void** player_callback[] = {player_table};
enum { played, paused, stopped, position_set, item_set = 6, ended = 11 };

// The window belongs to this thread, which looks after it between two waits.
static void rest(void) {
    u64 message[6];
    WaitForSingleObject(news, 10);
    while (PeekMessageW(message, 0, 0, 0, 1)) DispatchMessageW(message);
}
// The next event of the player and its state then.
static u32 expect(u32 type, u32 state) {
    for (int patience = 2000; happened == known; --patience) {
        CHECK(!trouble && patience);
        rest();
    }
    CHECK(!trouble && events[known].type == type && events[known].state == state);
    ++known;
    return 0;
}
static u32 player(int seeks) {
    void** player = 0;
    Variant value = {0};
    struct { int x, y; } size = {0, 0}, shape;
    u32 line, state = 9;
    float volume = 0;
    CHECK(news = CreateEventW(0, 0, 0, 0));
    void* window = CreateWindowExW(0, W("Static"), W("film"), 0x10cf0000, 10, 10, 2 * width, 2 * height, 0, 0, 0, 0);
    CHECK(window && !MFPCreateMediaPlayer(film, 0, 1, player_callback, window, (void**)&player));
    if ((line = expect(item_set, 1))) return line;
    CHECK(!CALL(player, 9, &none, &value) && value.type == 21 && value.value == 10000000);
    CHECK(!CALL(player, 25, &size, &shape) && size.x == width && size.y == height);
    CHECK(!CALL(player, 19, &volume) && volume == 1);
    if (seeks) {
        // The second half only.
        value.type = 20;
        value.value = 5000000;
        CHECK(!CALL(player, 7, &none, &value));
        if ((line = expect(position_set, 1))) return line;
        CHECK(!CALL(player, 3));
        if ((line = expect(played, 2))) return line;
    } else {
        // All of it, with a pause.
        CHECK(!CALL(player, 3));
        if ((line = expect(played, 2))) return line;
        // Early enough on a slow host too: the film lasts a second.
        for (u64 start = GetTickCount64(); GetTickCount64() - start < 150;) rest();
        CHECK(!CALL(player, 4));
        if ((line = expect(paused, 3))) return line;
        CHECK(!CALL(player, 13, &state) && state == 3);
        CHECK(!CALL(player, 8, &none, &value) && value.value > 0 && value.value < 10000000);
        const long long there = value.value;
        for (int i = 0; i < 10; ++i) rest();
        CHECK(!CALL(player, 8, &none, &value) && value.value == there);
        CHECK(!CALL(player, 3));
        if ((line = expect(played, 2))) return line;
    }
    if ((line = expect(ended, 1))) return line;
    CHECK(!CALL(player, 13, &state) && state == 1 && !CALL(player, 38));
    CALL(player, 2);
    CHECK(DestroyWindow(window));
    return trouble ? trouble : happened == known ? 0 : __LINE__;
}

void entry(u64 mode) {
    SAMPLE_APIS(LOAD)
    APIS(LOAD)
    if (CoInitializeEx(0, 0) || MFStartup(0x20070, 0)) ExitProcess(__LINE__);
    film = W("C:\\film.avi");
    u32 line = mode ? player(mode == 2) : session();
    if (!line && MFShutdown()) line = __LINE__;
    ExitProcess(line);
}
