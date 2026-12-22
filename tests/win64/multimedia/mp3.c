// Freestanding AMD64 guest that decodes MP3 frames with the decoder that is a
// DirectX media object, the way programs use it that get frames from a file or
// the network, and then plays the file with MCI. mp3.py makes the frames and
// judges the sound.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
#define APIS(X) \
    X("winmm.dll", u32, mciSendStringW, (const u16*,u16*,u32,handle)) \
    X("ole32.dll", u32, CoInitializeEx, (void*,u32)) \
    X("ole32.dll", u32, CoCreateInstance, (const Guid*,void*,u32,const Guid*,void***))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

#pragma pack(push, 1)
typedef struct { u16 tag, channels; u32 rate, average; u16 align, bits, extra; u16 more[6]; } Format;
#pragma pack(pop)
typedef struct { Guid major, sub; u32 fixed, temporal, size; Guid kind; void* object; u32 bytes; void* format; } Type;
typedef struct { void* buffer; u32 status; long long start, length; } Output;
typedef struct { void** methods; u32 users, used, room; u8* data; } Buffer;
_Static_assert(sizeof(Type) == 88 && sizeof(Output) == 32, "layouts");
#define CALL(object, slot, ...) (((u32 (*)(void*, ...))(*(void***)(object))[slot])((object), ##__VA_ARGS__))
enum { set_input = 8, set_output, output_size = 13, flush = 16, discontinuity, process_input = 21, process_output };

static u32 buffer_query(Buffer* b, const Guid* id, void** out) { (void)b; (void)id; *out = 0; return 0x80004002; }
static u32 buffer_add(Buffer* b) { return ++b->users; }
static u32 buffer_release(Buffer* b) { return --b->users; }
static u32 buffer_set(Buffer* b, u32 size) { b->used = size; return size <= b->room ? 0 : 0x80070057; }
static u32 buffer_room(Buffer* b, u32* out) { *out = b->room; return 0; }
static u32 buffer_get(Buffer* b, u8** data, u32* size) { if (data) *data = b->data; if (size) *size = b->used; return 0; }
static void* buffer_methods[] = {buffer_query, buffer_add, buffer_release, buffer_set, buffer_room, buffer_get};

static const Guid decoder_class = {0xbbeea841, 0x0a63, 0x4f52, {0xa7, 0xab, 0xa9, 0xb3, 0xa8, 0x4e, 0xd3, 0x8a}};
static const Guid iid_object = {0xd8ad0f58, 0x5494, 0x4102, {0x97, 0xc5, 0xec, 0x79, 0x8e, 0x59, 0xbc, 0xf4}};
static const Guid sound = {0x73647561, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}}, mp3 = {0x55, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}},
    pcm = {1, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}}, wave = {0x05589f81, 0xc356, 0x11ce, {0xbf, 1, 0, 0xaa, 0, 0x55, 0x59, 0x5a}};
static u8 file[1 << 16], decoded[8192];

static u32 decode(const u16* name, u32 size, u32 rate, u16 channels) {
    void** object;
    CHECK(!CoCreateInstance(&decoder_class,0,1,&iid_object,&object));
    Format from = {0x55,1,44100,8000,1,0,12,{1,0,2,208,1,0}}, to = {1,channels,rate,rate * channels * 2,(u16)(channels * 2),16};
    Type in = {sound,mp3,0,0,0,wave,0,30,&from}, out = {sound,pcm,1,0,(u32)(channels * 2),wave,0,18,&to};
    CHECK(CALL(object,set_output,0,&out,0) == 0x80040203); // the input comes first
    CHECK(!CALL(object,set_input,0,&in,0));
    if (channels > from.channels) {
        CHECK(CALL(object,set_output,0,&out,0) == 0x80040205); // DMO_E_TYPE_NOT_ACCEPTED
        CALL(object,2);
        return 0;
    }
    CHECK(!CALL(object,set_output,0,&out,0));
    u32 largest, alignment, written, status;
    CHECK(!CALL(object,output_size,0,&largest,&alignment) && largest <= sizeof decoded);

    const handle target = CreateFileW(name,0x40000000,0,0,2,0x80,0);
    CHECK(target != (handle)-1);
    u64 frames = 0;
    // Pieces of three frames that do not begin where a frame does.
    for (u32 at = 0; at < size;) {
        const u32 part = at ? 624 : 100, left = size - at < part ? size - at : part;
        Buffer piece = {buffer_methods,1,left,left,file + at};
        const u32 hr = CALL(object,process_input,0,&piece,0,0ll,0ll);
        at += left;
        CHECK(hr == (left > 208 ? 0u : at == size ? hr : 1u) && hr <= 1);
        for (int more = !hr; more;) {
            CHECK(piece.users == 2);
            Buffer result = {buffer_methods,1,0,largest,decoded};
            Output record = {&result};
            const u32 got = CALL(object,process_output,0,1,&record,&status);
            more = record.status >> 24 & 1;
            CHECK(got <= 1 && (more || piece.users == 1));
            if (got) break;
            const u32 count = result.used / to.align;
            CHECK(count && record.start == (long long)(frames * 10000000 / rate) && record.length == (long long)(count * 10000000ull / rate));
            frames += count;
            CHECK(WriteFile(target,decoded,result.used,&written,0) && written == result.used);
        }
        CHECK(piece.users == 1);
    }
    CHECK(!CALL(object,discontinuity,0));
    for (;;) { // what is left in the filter
        Buffer result = {buffer_methods,1,0,largest,decoded};
        Output record = {&result};
        const u32 hr = CALL(object,process_output,0,1,&record,&status);
        CHECK(hr <= 1);
        if (hr) break;
        CHECK(WriteFile(target,decoded,result.used,&written,0) && written == result.used);
    }
    CHECK(CloseHandle(target) && !CALL(object,flush) && !CALL(object,2));
    return 0;
}

u32 entry(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    const handle source = CreateFileW(W("C:\\tune.mp3"),0x80000000,1,0,3,0,0);
    u32 size = 0;
    CHECK(source != (handle)-1 && ReadFile(source,file,sizeof file,&size,0) && size && CloseHandle(source));
    CHECK(CoInitializeEx(0,0) <= 1);
    u32 line = decode(W("C:\\whole"),size,44100,1);
    if (!line) line = decode(W("C:\\half"),size,22050,1);
    if (!line) line = decode(W("C:\\none"),size,44100,2);
    if (line) return line;
    CHECK(!mciSendStringW(W("open C:\\tune.mp3 alias tune"),0,0,0) && !mciSendStringW(W("play tune wait"),0,0,0));
    CHECK(!mciSendStringW(W("close tune"),0,0,0));
    return 0;
}
