// Freestanding AMD64 guest that plays through XAudio2 2.7 and 2.9.
// xaudio2.py knows every sample it plays and computes what must reach the
// output.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
int _fltused;
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("xaudio2_9.dll", u32, XAudio2Create, (void***,u32,u32)) \
    X("xaudio2_9.dll", u32, CreateAudioVolumeMeter, (void***)) \
    X("xaudio2_9.dll", u32, X3DAudioInitialize, (u32,float,void*)) \
    X("xaudio2_9.dll", void, X3DAudioCalculate, (const void*,const void*,const void*,u32,void*)) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void***)) \
    X("ole32.dll", void*, CoTaskMemAlloc, (u64))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

#pragma pack(push, 1)
typedef struct { u16 tag, channels; u32 rate, average; u16 align, bits, extra; } Format;
typedef struct { u32 flags, bytes; const void* data; u32 begin, length, loop_begin, loop_length, loops; void* context; } Buffer;
typedef struct { void* context; u32 queued; u64 played; } State;
typedef struct { u32 flags; void** voice; } Send;
typedef struct { u32 count; const Send* sends; } Sends;
typedef struct { void** effect; u32 enabled, channels; } Effect;
typedef struct { u32 count; const Effect* effects; } Chain;
typedef struct { void* data; u32 state, frames; } Area;
typedef struct { float *peaks, *means; u32 channels; } Levels;
typedef struct { float front[3], top[3], position[3], velocity[3]; void* cone; } Listener;
typedef struct {
    void* cone; float front[3], top[3], position[3], velocity[3], radius, angle; u32 channels; float channel_radius; float* azimuths;
    void* curves[5]; float scale, doppler;
} Emitter;
typedef struct { float *matrix, *delays; u32 from, to; float direct, reverb_filter, reverb, doppler, angle, distance, speeds[2]; } Settings;
#pragma pack(pop)
_Static_assert(sizeof(Buffer) == 44 && sizeof(State) == 20 && sizeof(Emitter) == 128 && sizeof(Settings) == 56, "layouts");

#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
#define VOLUME(voice, value, set) (((u32 (*)(void*, float, u32))(*(void***)(voice))[12])((voice), value, set))
#define RATIO(voice, value) (((u32 (*)(void*, float, u32))(*(void***)(voice))[26])((voice), value, 0))
enum { get_voice = 0, set_outputs, set_chain, get_effect = 7, set_levels = 14, set_matrix = 16, get_matrix, destroy, start, stop, submit, flush, discontinuity, exit_loop, get_state };
typedef u32 (*MakeSource)(void*, void***, const Format*, u32, float, void*, const Sends*, const Chain*);

static u32 seed = 1;
static u16 noise(void) { return (u16)((seed = seed * 1103515245 + 12345) >> 16); }
static u16 sound[4][4096];
static void fill(int n, u32 count) { for (u32 i = 0; i < count; ++i) sound[n][i] = noise(); }

// ---- Callbacks ---------------------------------------------------------

static handle ended;
static u32 begun, over, loops, streams, asked;
static void* last_context;
static void pass_start(void* self, u32 bytes) { (void)self; asked = bytes; }
static void pass_end(void* self) { (void)self; }
static void stream_end(void* self) { (void)self; ++streams; SetEvent(ended); }
static void buffer_start(void* self, void* context) { (void)self; (void)context; ++begun; }
static void buffer_end(void* self, void* context) { (void)self; last_context = context; ++over; }
static void loop_end(void* self, void* context) { (void)self; (void)context; ++loops; }
static void trouble(void* self, void* context, u32 hr) { (void)self; (void)context; (void)hr; streams = 1000; }
static void* listening[] = {pass_start, pass_end, stream_end, buffer_start, buffer_end, loop_end, trouble};
static void** listener[] = {listening};

// ---- An effect of the program, which swaps the channels ----------------

static const Guid iid_effect = {0xa410b984, 0x9839, 0x4819, {0xa0, 0xbe, 0x28, 0x56, 0xae, 0x6b, 0x3a, 0xdb}};
static u32 effect_users, locked, processed;
static u32 effect_query(void** self, const Guid* id, void** out) {
    *out = 0;
    if (id->a != iid_effect.a && id->a) return 0x80004002;
    *out = self;
    ++effect_users;
    return 0;
}
static u32 effect_add(void* self) { (void)self; return ++effect_users; }
static u32 effect_release(void* self) { (void)self; return --effect_users; }
static u32 effect_about(void* self, u8** out) {
    (void)self;
    *out = CoTaskMemAlloc(1068);
    for (int i = 0; i < 1068; ++i) (*out)[i] = 0;
    ((u32*)(*out + 1040))[2] = 0xf; // not in place
    for (int i = 3; i < 7; ++i) ((u32*)(*out + 1040))[i] = 1;
    return 0;
}
static u32 effect_format(void* self, const Format* other, const Format* own, void** out) { (void)self; (void)out; return other->bits == 32 && own->channels == 2 ? 0 : 0x88970001; }
static u32 effect_initialize(void* self, const void* data, u32 size) { (void)self; (void)data; (void)size; return 0; }
static void effect_reset(void* self) { (void)self; }
static u32 effect_lock(void* self, u32 in, const void* from, u32 out, const void* to) { (void)self; (void)from; (void)to; ++locked; return in == 1 && out == 1 ? 0 : 0x80004005; }
static void effect_unlock(void* self) { (void)self; --locked; }
static void effect_process(void* self, u32 in, const Area* from, u32 out, Area* to, u32 enabled) {
    (void)self; (void)in; (void)out;
    const float* a = from->data;
    float* b = to->data;
    if ((u64)a & 15 || (u64)b & 15 || a == b || !enabled) processed = 0x80000000;
    for (u32 i = 0; i < from->frames; ++i) b[2 * i] = a[2 * i + 1], b[2 * i + 1] = a[2 * i];
    to->state = from->state;
    to->frames = from->frames;
    ++processed;
}
static u32 effect_frames(void* self, u32 n) { (void)self; return n; }
static void* effect_table[] = {effect_query, effect_add, effect_release, effect_about, effect_format, effect_format, effect_initialize, effect_reset,
                               effect_lock, effect_unlock, effect_process, effect_frames, effect_frames};
static void** effect[] = {effect_table};

// ---- Sounds ------------------------------------------------------------

static u32 make_source(void** engine, int old, void*** voice, u32 channels, u32 rate, const Sends* sends) {
    const Format f = {1, (u16)channels, rate, rate * 2 * channels, (u16)(2 * channels), 16, 0};
    return ((MakeSource)(*(void***)engine)[old ? 8 : 5])(engine, voice, &f, 0, 4.0f, listener, sends, 0);
}
static u32 give(void** voice, int n, u32 frames, u32 channels, u32 flags) {
    const Buffer b = {flags, frames * 2 * channels, sound[n], 0, 0, 0, 0, 0, sound[n]};
    return CALL(voice, submit, &b, (void*)0);
}
static u32 wait(void) { return WaitForSingleObject(ended, 5000); }

static u32 play(void** engine, int old) {
    void **master = 0, **voice = 0, **other = 0, **mixer = 0;
    State state;
    fill(0, 2000);
    fill(1, 1000);
    fill(2, 1000);
    if (old) CHECK(!CALL(engine, 10, &master, 2u, 44100u, 0u, 0u, (void*)0) && master);
    else CHECK(!CALL(engine, 7, &master, 2u, 44100u, 0u, (void*)0, (void*)0, 6u) && master);

    // Two buffers one after the other, without a gap.
    begun = over = loops = streams = 0;
    CHECK(!make_source(engine, old, &voice, 2, 44100, 0) && voice);
    CHECK(!give(voice, 0, 600, 2, 0) && !give(voice, 1, 500, 2, 0x40));
    CALL(voice, get_state, &state, 0u);
    CHECK(state.context == sound[0] && state.queued == 2 && !state.played);
    CHECK(!CALL(voice, start, 0u, 0u) && !wait());
    CHECK(begun == 2 && over == 2 && streams == 1 && !loops && last_context == sound[1]);
    CALL(voice, get_state, &state, 0u);
    CHECK(!state.context && !state.queued && !state.played);

    // From 100 to 300, then twice from 50 to 250, and on to 300.
    const Buffer looped = {0x40, 4000, sound[0], 100, 200, 50, 200, 2, 0};
    CHECK(!CALL(voice, submit, &looped, (void*)0) && !wait() && loops == 2 && over == 3);
    CALL(voice, destroy);

    // At half and at twice the speed.
    CHECK(!make_source(engine, old, &voice, 1, 22050, 0));
    CHECK(!give(voice, 1, 1000, 1, 0x40) && !CALL(voice, start, 0u, 0u) && !wait());
    CHECK(!RATIO(voice, 4.0f) && !give(voice, 1, 1000, 1, 0x40) && !wait());
    CALL(voice, destroy);

    // Two at once, one of them through a mixer that the program tunes.
    if (old) CHECK(!CALL(engine, 9, &mixer, 2u, 44100u, 0u, 0u, (void*)0, (void*)0));
    else {
        const Effect swap = {(void**)effect, 1, 2};
        const Chain chain = {1, &swap};
        CHECK(!CALL(engine, 6, &mixer, 2u, 44100u, 0u, 0u, (void*)0, &chain) && locked == 1);
    }
    const Send send = {0, mixer};
    const Sends sends = {1, &send};
    CHECK(!make_source(engine, old, &voice, 2, 44100, &sends) && !make_source(engine, old, &other, 1, 44100, 0));
    CALL(engine, old ? 12 : 9); // StopEngine
    const float matrix[4] = {0.5f, 0.25f, 0, 1};
    CHECK(!CALL(voice, set_matrix, mixer, 2u, 2u, matrix, 0u));
    CHECK(!VOLUME(mixer, 0.5f, 7) && !VOLUME(other, 0.25f, 0));
    float now = 0;
    CHECK(!CALL(mixer, 13, &now) && now == 1);
    CHECK(!CALL(engine, old ? 13 : 10, 7u) && !CALL(mixer, 13, &now) && now == 0.5f); // CommitChanges
    CHECK(!give(voice, 0, 1000, 2, 0) && !give(other, 2, 1000, 1, 0x40));
    CHECK(!CALL(voice, start, 0u, 0u) && !CALL(other, start, 0u, 0u) && !CALL(engine, old ? 11 : 8));
    CHECK(!wait());
    CALL(engine, old ? 12 : 9);
    CALL(voice, get_state, &state, 0u);
    CHECK(state.played == 1000 && !state.queued);

    // A voice that others send to stays.
    u32 details[4] = {0};
    CALL(mixer, destroy);
    CALL(mixer, get_voice, details);
    CHECK(details[old ? 1 : 2] == 2 && details[old ? 2 : 3] == 44100);
    CALL(voice, destroy);
    CALL(other, destroy);
    if (!old) CHECK(processed >= 3 && processed < 100);
    CALL(mixer, destroy);
    CHECK(!effect_users && !locked);
    CHECK(!CALL(engine, old ? 11 : 8));
    CALL(master, destroy);
    return 0;
}

static u32 near_to(float a, float b) { return a - b < 1e-4f && b - a < 1e-4f; }
static u32 test_space(void) {
    u32 instance[5];
    float matrix[2], half = 0.70710678f;
    Listener l = {{0, 0, 1}, {0, 1, 0}, {0, 0, 0}, {0, 0, 0}, 0};
    Emitter e = {0, {0, 0, 1}, {0, 1, 0}, {4, 0, 0}, {-34, 0, 0}, 0, 0, 1, 0, 0, {0}, 1, 1};
    Settings s = {matrix, 0, 1, 2, 0, 0, 0, 0, 0, 0, {0}};
    CHECK(!X3DAudioInitialize(3, 340, instance));
    X3DAudioCalculate(instance, &l, &e, 0x61, &s); // the matrix, Doppler effect and angle
    CHECK(near_to(matrix[0], 0) && near_to(matrix[1], 0.25f) && near_to(s.distance, 4));
    CHECK(near_to(s.doppler, 340.0f / 306) && near_to(s.angle, 1.5707963f));
    e.position[0] = 0;
    e.position[2] = 1;
    X3DAudioCalculate(instance, &l, &e, 1, &s);
    CHECK(near_to(matrix[0], half) && near_to(matrix[1], half));
    return 0;
}

static u32 run(void) {
#define LOAD(lib,result,name,args) CHECK((name = (result(*)args)GetProcAddress(LoadLibraryW(W(lib)), #name)));
    APIS(LOAD)
    static const Guid class27 = {0x5a508685, 0xa254, 0x4fba, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}};
    static const Guid iid27 = {0x8bcf1f58, 0x9fe7, 0x4583, {0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb}};
    void **engine = 0;
    u32 line;
    CHECK(!CoInitializeEx(0, 0) && (ended = CreateEventW(0, 0, 0, 0)));
    CHECK(!XAudio2Create(&engine, 0, 1) && engine);
    if ((line = play(engine, 0))) return line;
    CHECK(!CALL(engine, 2));
    CHECK(!CoCreateInstance(&class27, 0, 1, &iid27, &engine) && !CALL(engine, 5, 0u, 1u));
    if ((line = play(engine, 1))) return line;
    CHECK(!CALL(engine, 2));
    return test_space();
}

void entry(void) { ExitProcess(run()); }
