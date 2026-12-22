// Freestanding AMD64 guest that writes sound and video files through mmio,
// the ACM and AVIFile, plays them through MCI, and reads them back.
// files.py decodes the files again with its own readers.
#include "api.h"

typedef long long i64;
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define API(lib,result,name,args) static result (*name) args;
#define APIS(X) \
    X("winmm.dll", handle, mmioOpenW, (const u16*,void*,u32)) \
    X("winmm.dll", u32, mmioClose, (handle,u32)) \
    X("winmm.dll", int, mmioRead, (handle,void*,int)) \
    X("winmm.dll", int, mmioWrite, (handle,const void*,int)) \
    X("winmm.dll", u32, mmioCreateChunk, (handle,void*,u32)) \
    X("winmm.dll", u32, mmioDescend, (handle,void*,const void*,u32)) \
    X("winmm.dll", u32, mmioAscend, (handle,void*,u32)) \
    X("winmm.dll", u32, mciSendStringW, (const u16*,u16*,u32,handle)) \
    X("winmm.dll", int, PlaySoundW, (const u16*,handle,u32)) \
    X("msacm32.dll", u32, acmFormatSuggest, (handle,void*,void*,u32,u32)) \
    X("msacm32.dll", u32, acmStreamOpen, (handle*,handle,void*,void*,void*,u64,u64,u32)) \
    X("msacm32.dll", u32, acmStreamSize, (handle,u32,u32*,u32)) \
    X("msacm32.dll", u32, acmStreamPrepareHeader, (handle,void*,u32)) \
    X("msacm32.dll", u32, acmStreamConvert, (handle,void*,u32)) \
    X("msacm32.dll", u32, acmStreamUnprepareHeader, (handle,void*,u32)) \
    X("msacm32.dll", u32, acmStreamClose, (handle,u32)) \
    X("avifil32.dll", void, AVIFileInit, (void)) \
    X("avifil32.dll", void, AVIFileExit, (void)) \
    X("avifil32.dll", u32, AVIFileOpenW, (handle*,const u16*,u32,const void*)) \
    X("avifil32.dll", u32, AVIFileCreateStreamW, (handle,handle*,void*)) \
    X("avifil32.dll", u32, AVIFileGetStream, (handle,handle*,u32,int)) \
    X("avifil32.dll", u32, AVIFileRelease, (handle)) \
    X("avifil32.dll", u32, AVIMakeCompressedStream, (handle*,handle,void*,const void*)) \
    X("avifil32.dll", u32, AVIStreamSetFormat, (handle,int,void*,int)) \
    X("avifil32.dll", u32, AVIStreamWrite, (handle,int,int,void*,int,u32,int*,int*)) \
    X("avifil32.dll", int, AVIStreamLength, (handle)) \
    X("avifil32.dll", u32, AVIStreamRelease, (handle)) \
    X("avifil32.dll", handle, AVIStreamGetFrameOpen, (handle,void*)) \
    X("avifil32.dll", void*, AVIStreamGetFrame, (handle,int)) \
    X("avifil32.dll", u32, AVIStreamGetFrameClose, (handle)) \
    X("user32.dll", handle, CreateWindowExW, (u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,void*)) \
    X("user32.dll", int, PeekMessageW, (void*,handle,u32,u32,u32)) \
    X("user32.dll", int, DestroyWindow, (handle))
APIS(API)

typedef struct { u32 id, size, type, data, flags; } Chunk;
typedef struct __attribute__((packed)) { u16 tag, channels; u32 rate, average; u16 align, bits, extra; u8 more[32]; } Format;
typedef struct __attribute__((packed)) {
    u32 size, status; u64 user;
    const void* in; u32 in_length, in_used; u64 in_user;
    void* out; u32 out_length, out_used; u64 out_user;
    u32 reserved[15];
} Convert;
typedef struct {
    u32 size; int width, height; u16 planes, bits; u32 compression, bytes; int xd, yd; u32 used, important;
} Bitmap;
typedef struct {
    u32 type, handler, flags, caps; u16 priority, language;
    u32 scale, rate, start, length, initial, buffer, quality, sample;
    int frame[4]; u32 edits, changes; u16 name[64];
} Stream;
typedef struct {
    u32 type, handler, every, quality, rate, flags; void* format; u32 format_size; void* params; u32 params_size, interleave;
} Options;
_Static_assert(sizeof(Bitmap) == 40 && sizeof(Stream) == 204 && sizeof(Options) == 56, "layouts");
#define CC(a,b,c,d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)

enum { rate = 8000, samples = 4000, width = 32, height = 24, frames = 10 };
static short sound[samples], back[samples + 2000];
static u8 packed[8000], picture[width * height * 3];
static Format pcm = {1,1,rate,2*rate,2,16,0}, ima = {0x11};

static u32 load(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    // A triangle of 200 Hz and growing amplitude.
    for (int i = 0; i < samples; ++i) {
        const int phase = i % 40, height_ = phase < 20 ? phase * 2 - 20 : 60 - phase * 2;
        sound[i] = (short)(height_ * i / 4);
    }
    return 0;
}

static u32 write_wave(const u16* name, const Format* f, u32 format_size, const void* data, u32 size) {
    handle file = mmioOpenW(name,0,0x11001); // CREATE, ALLOCBUF and WRITE
    CHECK(file);
    Chunk riff = {0,0,CC('W','A','V','E')}, chunk = {CC('f','m','t',' ')};
    CHECK(!mmioCreateChunk(file,&riff,0x20) && riff.id == CC('R','I','F','F'));
    CHECK(!mmioCreateChunk(file,&chunk,0) && mmioWrite(file,f,(int)format_size) == (int)format_size);
    CHECK(!mmioAscend(file,&chunk,0));
    chunk.id = CC('d','a','t','a');
    CHECK(!mmioCreateChunk(file,&chunk,0) && mmioWrite(file,data,(int)size) == (int)size);
    CHECK(!mmioAscend(file,&chunk,0) && !mmioAscend(file,&riff,0) && !mmioClose(file,0));
    return 0;
}

static u32 riff(void) {
    u32 line = write_wave(W("C:\\pcm.wav"),&pcm,16,sound,sizeof sound);
    if (line) return line;
    handle file = mmioOpenW(W("C:\\pcm.wav"),0,0x10000);
    CHECK(file);
    Chunk riff = {0,0,CC('W','A','V','E')}, chunk = {CC('d','a','t','a')}, none = {CC('n','o','n','e')};
    CHECK(!mmioDescend(file,&riff,0,0x20) && riff.size == 36 + sizeof sound && riff.data == 8);
    CHECK(!mmioDescend(file,&chunk,&riff,0x10) && chunk.size == sizeof sound && chunk.data == 44);
    CHECK(mmioRead(file,back,sizeof back) == sizeof sound);
    for (int i = 0; i < samples; ++i) CHECK(back[i] == sound[i]);
    CHECK(mmioDescend(file,&none,&riff,0x10) == 265); // MMIOERR_CHUNKNOTFOUND
    CHECK(!mmioClose(file,0));
    return 0;
}

static u32 convert(const void* in_format, const void* out_format, const void* in, u32 in_size, void* out, u32 room, u32* size) {
    handle stream;
    CHECK(!acmStreamOpen(&stream,0,(void*)in_format,(void*)out_format,0,0,0,4)); // NONREALTIME
    u32 needed;
    CHECK(!acmStreamSize(stream,in_size,&needed,0) && needed && needed <= room);
    Convert c = {sizeof c,0,0,in,in_size,0,0,out,room};
    CHECK(!acmStreamPrepareHeader(stream,&c,0) && c.status & 0x20000);
    CHECK(!acmStreamConvert(stream,&c,0x30) && c.status & 0x10000 && c.in_used == in_size && c.out_used <= needed);
    CHECK(!acmStreamUnprepareHeader(stream,&c,0) && !acmStreamClose(stream,0));
    *size = c.out_used;
    return 0;
}

static u32 compress(void) {
    CHECK(!acmFormatSuggest(0,&pcm,&ima,sizeof ima,0x10000)); // WFORMATTAG
    CHECK(ima.tag == 0x11 && ima.channels == 1 && ima.rate == rate && ima.bits == 4 && ima.extra == 2);
    u32 size, line;
    if ((line = convert(&pcm,&ima,sound,sizeof sound,packed,sizeof packed,&size))) return line;
    CHECK(size && size % ima.align == 0 && size < sizeof sound / 3);
    if ((line = write_wave(W("C:\\ima.wav"),&ima,20,packed,size))) return line;
    if ((line = convert(&ima,&pcm,packed,size,back,sizeof back,&size))) return line;
    CHECK(size >= sizeof sound);
    // The step size adapts within the first samples.
    for (int i = 20; i < samples; ++i) CHECK(back[i] - sound[i] < 1500 && sound[i] - back[i] < 1500);
    return write_wave(W("C:\\decoded.wav"),&pcm,16,back,size);
}

static void draw(int n) {
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            u8* p = picture + 3 * (y * width + x);
            const int box = x >= 2*n && x < 2*n + 8 && y >= 8 && y < 16;
            p[0] = (u8)(box ? 0 : x * 8);
            p[1] = (u8)(box ? 0 : y * 10);
            p[2] = box ? 255 : 0;
        }
}

static u32 video(void) {
    AVIFileInit();
    handle file, raw, small, audio;
    CHECK(!AVIFileOpenW(&file,W("C:\\movie.avi"),0x1001,0));
    Stream info = {CC('v','i','d','s')};
    info.scale = 1;
    info.rate = 10;
    info.buffer = sizeof picture;
    info.frame[2] = width;
    info.frame[3] = height;
    CHECK(!AVIFileCreateStreamW(file,&raw,&info));
    Options options = {CC('v','i','d','s'),CC('m','s','v','c'),5,9000,0,8 | 4}; // VALID, KEYFRAMES
    CHECK(!AVIMakeCompressedStream(&small,raw,&options,0));
    Bitmap bitmap = {40,width,height,1,24,0,sizeof picture};
    CHECK(!AVIStreamSetFormat(small,0,&bitmap,40));
    for (int n = 0; n < frames; ++n) {
        draw(n);
        CHECK(!AVIStreamWrite(small,n,1,picture,sizeof picture,n ? 0 : 0x10,0,0));
    }
    Stream tone = {CC('a','u','d','s')};
    tone.scale = 1;
    tone.rate = rate;
    tone.sample = 2;
    CHECK(!AVIFileCreateStreamW(file,&audio,&tone) && !AVIStreamSetFormat(audio,0,&pcm,16));
    CHECK(!AVIStreamWrite(audio,0,samples,sound,sizeof sound,0,0,0));
    AVIStreamRelease(audio);
    AVIStreamRelease(small);
    AVIStreamRelease(raw);
    CHECK(!AVIFileRelease(file));

    CHECK(!AVIFileOpenW(&file,W("C:\\movie.avi"),0,0) && !AVIFileGetStream(file,&raw,CC('v','i','d','s'),0));
    CHECK(AVIStreamLength(raw) == frames && !AVIFileGetStream(file,&audio,CC('a','u','d','s'),0));
    CHECK(AVIStreamLength(audio) == samples);
    const handle get = AVIStreamGetFrameOpen(raw,&bitmap);
    CHECK(get);
    // Backwards, so that every frame has to be built from its key frame.
    for (int n = frames; n-- > 0;) {
        const Bitmap* got = AVIStreamGetFrame(get,n);
        CHECK(got && got->width == width && got->height == height && got->bits == 24 && !got->compression);
        const u8* p = (const u8*)got + got->size;
        draw(n);
        u32 error = 0;
        for (u32 i = 0; i < sizeof picture; ++i) error += (u32)((p[i] - picture[i]) * (p[i] - picture[i]));
        CHECK(error / sizeof picture < 200);
    }
    CHECK(!AVIStreamGetFrameClose(get));
    AVIStreamRelease(raw);
    AVIStreamRelease(audio);
    AVIFileRelease(file);
    AVIFileExit();
    return 0;
}

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static u32 play(void) {
    u16 text[64];
    CHECK(!mciSendStringW(W("open C:\\ima.wav type waveaudio alias tune"),text,64,0) && same(text,W("1")));
    CHECK(!mciSendStringW(W("set tune time format milliseconds"),0,0,0));
    CHECK(!mciSendStringW(W("status tune length"),text,64,0) && text[0] == '5' && text[3] == 0);
    CHECK(!mciSendStringW(W("play tune wait"),0,0,0));
    CHECK(!mciSendStringW(W("status tune mode"),text,64,0) && same(text,W("stopped")));
    CHECK(!mciSendStringW(W("seek tune to start"),0,0,0));
    const handle window = CreateWindowExW(0,W("STATIC"),0,0,0,0,0,0,0,0,0,0);
    CHECK(window && !mciSendStringW(W("play tune from 100 to 200 notify"),0,0,window));
    struct { handle window; u32 message; u64 wparam; i64 lparam; u64 rest[3]; } message;
    u32 found = 0;
    for (int i = 0; i < 500 && !found; ++i) {
        while (PeekMessageW(&message,window,0x3b9,0x3b9,1)) ++found; // MM_MCINOTIFY
        if (!found) WaitForSingleObject(GetCurrentThread(),10);
    }
    CHECK(found == 1 && message.wparam == 1 && message.lparam == 1); // MCI_NOTIFY_SUCCESSFUL
    CHECK(!mciSendStringW(W("close tune"),0,0,0) && mciSendStringW(W("status tune mode"),text,64,0) == 263);
    CHECK(PlaySoundW(W("C:\\pcm.wav"),0,0x20000)); // SND_FILENAME
    CHECK(!PlaySoundW(W("C:\\none.wav"),0,0x20002)); // and SND_NODEFAULT
    CHECK(DestroyWindow(window));
    return 0;
}

u32 entry(void) {
    u32 line = load();
    if (!line) line = riff();
    if (!line) line = compress();
    if (!line) line = video();
    if (!line) line = play();
    return line;
}
