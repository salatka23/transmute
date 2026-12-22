// Freestanding AMD64 guest. Output consists of wire records checked by verify.py.
#include "api.h"

typedef struct {
    u16 tag, channels;
    u32 rate, average;
    u16 align, bits, extra, valid;
    u32 mask, subtype;
    u8 tail[12];
} Format;
typedef struct {
    const void* data;
    u32 length, recorded;
    u64 user;
    u32 flags, loops;
    u64 next, reserved;
} Header;
typedef struct { u32 type, value, guard; } Position;
typedef void (*WaveProc)(handle,u32,u64,u64,u64);
_Static_assert(sizeof(Format) == 40 && __builtin_offsetof(Format,extra) == 16 &&
               __builtin_offsetof(Format,subtype) == 24, "format layout");
_Static_assert(sizeof(Header) == 48 && __builtin_offsetof(Header,flags) == 24 &&
               sizeof(Position) == 12, "output layouts");

IMPORT void Sleep(u32);
IMPORT u32 waveOutGetNumDevs(void);
IMPORT u32 waveInGetNumDevs(void);
IMPORT u32 waveOutGetDevCapsA(u64,void*,u32);
IMPORT u32 waveOutGetDevCapsW(u64,void*,u32);
IMPORT u32 waveOutGetErrorTextA(u32,char*,u32);
IMPORT u32 waveOutGetErrorTextW(u32,u16*,u32);
IMPORT u32 waveOutOpen(handle*,u32,const void*,WaveProc,u64,u32);
IMPORT u32 waveOutGetID(handle,u32*);
IMPORT u32 waveOutPrepareHeader(handle,Header*,u32);
IMPORT u32 waveOutWrite(handle,Header*,u32);
IMPORT u32 waveOutUnprepareHeader(handle,Header*,u32);
IMPORT u32 waveOutGetPosition(handle,Position*,u32);
IMPORT u32 waveOutPause(handle);
IMPORT u32 waveOutRestart(handle);
IMPORT u32 waveOutReset(handle);
IMPORT u32 waveOutClose(handle);
IMPORT u32 waveOutBreakLoop(handle);
IMPORT u32 waveOutGetVolume(handle,u32*);
IMPORT u32 waveOutSetVolume(handle,u32);
IMPORT u32 timeGetDevCaps(u32*,u32);
IMPORT u32 timeBeginPeriod(u32);
IMPORT u32 timeEndPeriod(u32);
IMPORT u32 timeGetTime(void);

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define WRITE(p,n) CHECK(print_text((const char*)(p),(n)))
#define PREPARE(s,h) waveOutPrepareHeader((s),(h),sizeof(Header))
#define SUBMIT(s,h) waveOutWrite((s),(h),sizeof(Header))
#define RELEASE(s,h) waveOutUnprepareHeader((s),(h),sizeof(Header))
#define QUERY(f) waveOutOpen(0,~0u,(f),0,0,1)
#define BAD ((void*)~(u64)0)
#define MARKER 0x7ae1bcf0u
#define INSTANCE 0xfedcba9876543210ull

static Format format = {1,1,8000,8000,1,8,0,0,0,0,
                        {0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
static Header a, b;
static handle output;
static u8 caps[88];
static u32 errors[80], error_count;
static u8 pcm8[] = {0,1,127,128,129,254,255,37,240,64,200,191};
static const u16 pcm16[] = {0x8000,0x7fff,0xffff,0,1,0x8001,0x7ffe,0x1234,0xabcd,0x8080,0x00ff,0xff00};
// IEEE single-precision input includes NaN, infinities, denormals and clipping.
static const u32 floats[] = {
    0xff800000,0x7f800000,0x7fc08200,0x80000000,0x00000001,0x80000001,
    0xbf800000,0x3f800000,0xc0000000,0x40000000,0xbe800000,0x3f000000,
    0xbf7fffff,0x3f7fffff,0x3f19999a,0xbf19999a,0xb8000000,0x38000000
};

static void init(Header* h, const void* data, u32 length) {
    h->data = data;
    h->length = length;
    h->recorded = MARKER;
    h->user = INSTANCE;
    h->flags = 0;
    h->loops = 0;
    h->next = 0x0122334455667788ull;
    h->reserved = 0x8899aabbccddeeffull;
}

static int preserved(const Header* h) {
    return h->recorded == MARKER && h->user == INSTANCE && !h->loops &&
           h->next == 0x0122334455667788ull && h->reserved == 0x8899aabbccddeeffull;
}

static void unexpected(handle h, u32 msg, u64 instance, u64 p1, u64 p2) {
    error_count = 100;
}

static u32 metadata(void) {
    static const char* const names[] = {
        "waveOutGetNumDevs","waveInGetNumDevs","waveOutGetDevCapsA","waveOutGetDevCapsW",
        "waveOutGetErrorTextA","waveOutGetErrorTextW","waveOutOpen","waveOutGetID",
        "waveOutPrepareHeader","waveOutWrite","waveOutUnprepareHeader","waveOutGetPosition",
        "waveOutPause","waveOutRestart","waveOutReset","waveOutClose",
        "waveOutBreakLoop","waveOutGetVolume","waveOutSetVolume",
        "timeGetDevCaps","timeBeginPeriod","timeEndPeriod","timeGetTime"
    };
    handle mm = GetModuleHandleW(W("WINMM.DLL")), kernel = GetModuleHandleW(W("kernel32.dll"));
    CHECK(mm && kernel);
    for (u32 i = 0; i < sizeof names / sizeof *names; ++i) {
        CHECK(GetProcAddress(mm,names[i]));
        CHECK(!GetProcAddress(kernel,names[i]) && GetLastError() == 127);
    }
    CHECK(!GetProcAddress(mm,"WaveOutOpen") && GetLastError() == 127);
    CHECK(!GetProcAddress(mm,"GetLastError") && GetLastError() == 127);
    CHECK(waveOutGetNumDevs() == 1 && !waveInGetNumDevs());
    CHECK(!waveOutGetDevCapsA(0,0,0) && !waveOutGetDevCapsW(~0u,0,0));
    caps[52] = 0xe7;
    CHECK(!waveOutGetDevCapsA(0,caps,sizeof caps) && caps[52] == 0xe7);
    WRITE(caps,53);
    caps[84] = 0x8c;
    CHECK(!waveOutGetDevCapsW(~(u64)0,caps,sizeof caps) && caps[84] == 0x8c);
    WRITE(caps,85);
    caps[11] = 0xa5;
    CHECK(!waveOutGetDevCapsA(~0u,caps,11) && caps[11] == 0xa5);
    WRITE(caps,12);

    char narrow[32];
    u16 wide[9];
    wide[8] = 0x55aa;
    CHECK(!waveOutGetErrorTextA(34,narrow,sizeof narrow));
    CHECK(!waveOutGetErrorTextW(32,wide,8));
    WRITE(narrow,20);
    WRITE(wide,sizeof wide);
    CHECK(!waveOutGetErrorTextW(35,wide,1) && !wide[0] && wide[1] == 'n');
    CHECK(!waveOutGetErrorTextA(~0u,0,0));

    u32 times[2];
    CHECK(!timeGetDevCaps(times,8));
    WRITE(times,8);
    u32 start = timeGetTime();
    CHECK(!timeBeginPeriod(1) && !timeBeginPeriod(7) && !timeBeginPeriod(1));
    CHECK(!timeEndPeriod(1) && !timeEndPeriod(7) && !timeEndPeriod(1));
    CHECK(timeEndPeriod(1) == 97 && timeGetTime()-start < 0x80000000u);

    // A PCM caller is allowed to supply only the 16-byte base structure.
    u8* page = VirtualAlloc(0,8192,MEM_COMMIT | MEM_RESERVE,PAGE_READWRITE);
    u32 old;
    CHECK(page && VirtualProtect(page+4096,4096,1,&old));
    for (u32 i = 0; i < 16; ++i) page[4080+i] = ((const u8*)&format)[i];
    handle untouched = BAD;
    CHECK(!QUERY(page+4080));
    CHECK(!waveOutOpen(&untouched,0,page+4080,unexpected,INSTANCE,0x30001));
    CHECK(untouched == BAD && !error_count && VirtualFree(page,0,MEM_RELEASE));
    return 0;
}

#define RECORD(x) do { \
    u32 code_ = (x); \
    CHECK(code_ && error_count < sizeof errors / sizeof *errors && GetLastError() == MARKER); \
    errors[error_count++] = code_; \
} while (0)

static u32 invalid(void) {
    handle other, untouched = BAD;
    u32 id = MARKER;
    Position pos = {2,MARKER,MARKER};
    SetLastError(MARKER);
    caps[0] = 0x44;
    RECORD(waveOutGetDevCapsA(1,caps,52));
    RECORD(waveOutGetDevCapsW(0,0,84));
    RECORD(waveOutGetDevCapsA(0,BAD,52));
    RECORD(waveOutGetErrorTextA(99,(char*)caps,4));
    RECORD(waveOutGetErrorTextW(0,0,2));
    CHECK(caps[0] == 0x44);
    RECORD(timeGetDevCaps(0,8));
    RECORD(timeGetDevCaps(&id,4));
    RECORD(timeBeginPeriod(0));
    RECORD(timeBeginPeriod(1000001));
    RECORD(timeEndPeriod(10));
    CHECK(id == MARKER && !timeBeginPeriod(3));
    RECORD(timeEndPeriod(4));
    CHECK(!timeEndPeriod(3));
    RECORD(timeEndPeriod(3));

    RECORD(waveOutOpen(&untouched,1,&format,0,0,0));
    RECORD(waveOutOpen(&untouched,0,&format,0,0,0x80));
    RECORD(waveOutOpen(&untouched,0,&format,0,0,0x50000)); // CALLBACK_EVENT without one
    RECORD(waveOutOpen(&untouched,0,&format,0,0,0x30000));
    RECORD(waveOutOpen(&untouched,0,&format,(WaveProc)pcm8,0,0x30000));
    RECORD(waveOutOpen(0,0,&format,0,0,0));
    RECORD(waveOutOpen(BAD,0,&format,unexpected,0,0x30000));
    RECORD(QUERY(0));
    RECORD(QUERY(BAD));
    CHECK(untouched == BAD);
    format.tag = 0x7777; RECORD(QUERY(&format));
    // Only the mapper converts, and not when asked for the device alone.
    format.tag = 7; CHECK(!QUERY(&format));
    RECORD(waveOutOpen(0,~0u,&format,0,0,9));
    RECORD(waveOutOpen(0,0,&format,0,0,1));
    format.tag = 1; format.channels = 3; RECORD(QUERY(&format));
    format.channels = 1; format.rate = 0; RECORD(QUERY(&format));
    format.rate = 8000; format.average = 7999; RECORD(QUERY(&format));
    format.average = 8000; format.align = 2; RECORD(QUERY(&format));
    format.align = 3; format.bits = 24; format.average = 24000; CHECK(!QUERY(&format));
    format.align = 4; RECORD(QUERY(&format));
    format.tag = 3; format.align = 2; format.bits = 16; format.average = 16000; RECORD(QUERY(&format));
    format.align = 4; format.bits = 32; format.average = 32000; format.extra = 1; RECORD(QUERY(&format));
    format.tag = 0xfffe; format.subtype = 3; format.valid = 32; RECORD(QUERY(&format));
    format.extra = 22; format.mask = 3; RECORD(QUERY(&format));
    format.mask = 4; format.valid = 24; RECORD(QUERY(&format));
    format.valid = 32; format.tail[11] = 0; RECORD(QUERY(&format));
    format.tail[11] = 0x71; format.subtype = 0x10003; RECORD(QUERY(&format));

    format.tag = 1; format.bits = 16; format.channels = 2; format.extra = 0;
    CHECK(!waveOutOpen(&output,0,&format,0,0,0) && output);
    CHECK(!waveOutOpen(&other,~0u,&format,0,0,0) && other && output != other);
    CHECK(!CloseHandle(output) && GetLastError() == 6);
    SetLastError(MARKER);
    RECORD(waveOutGetID(output,0));
    RECORD(waveOutGetPosition(output,&pos,8));
    RECORD(waveOutGetPosition(output,BAD,12));
    CHECK(pos.value == MARKER && pos.guard == MARKER);
    RECORD(PREPARE(output,0));
    RECORD(PREPARE(output,BAD));
    RECORD(waveOutPrepareHeader(output,&a,47));
    init(&a,pcm16,0); RECORD(PREPARE(output,&a));
    a.length = 8; a.data = BAD; RECORD(PREPARE(output,&a));
    init(&a,pcm16,8);
    CHECK(!RELEASE(output,&a));
    RECORD(SUBMIT(output,&a));
    a.flags = 2; RECORD(SUBMIT(output,&a)); // Forged WHDR_PREPARED.
    a.flags = 0;
    CHECK(!PREPARE(output,&a) && a.flags == 2);
    RECORD(PREPARE(other,&a));
    RECORD(SUBMIT(other,&a));
    RECORD(RELEASE(other,&a));
    a.length = 12; CHECK(!PREPARE(output,&a)); // Idempotence cannot enlarge capacity.
    RECORD(SUBMIT(output,&a));
    a.length = 8; a.data = pcm8; RECORD(SUBMIT(output,&a));
    a.data = pcm16; a.length = 0; RECORD(SUBMIT(output,&a));
    a.length = 8; a.flags = 34; RECORD(SUBMIT(output,&a)); // an unknown flag
    a.flags = 18; RECORD(SUBMIT(output,&a));
    a.flags = 2;
    CHECK(!waveOutPause(output) && !SUBMIT(output,&a) && a.flags == 18);
    a.flags = 2; // The runtime owns the queued state.
    RECORD(SUBMIT(output,&a));
    RECORD(RELEASE(output,&a));
    RECORD(waveOutClose(output));
    CHECK(!waveOutReset(output) && a.flags == 3 && preserved(&a));
    CHECK(!waveOutClose(output));
    RECORD(waveOutClose(output));
    RECORD(waveOutGetDevCapsA((u64)output,caps,52));
    RECORD(waveOutGetID(output,&id));
    RECORD(waveOutGetPosition(output,&pos,12));
    RECORD(PREPARE(output,&a));
    RECORD(SUBMIT(output,&a));
    RECORD(RELEASE(output,&a));
    RECORD(waveOutReset(output));
    RECORD(SUBMIT(other,&a)); // Idle registrations die at close.
    CHECK(id == MARKER && pos.value == MARKER);
    CHECK(!PREPARE(other,&a) && !RELEASE(other,&a) && a.flags == 1);
    CHECK(!waveOutClose(other));
    WRITE(errors,error_count*4);
    return 0;
}

static u32 positions(handle device) {
    static const u32 types[] = {2,4,1,16};
    for (u32 i = 0; i < 4; ++i) {
        Position p = {types[i],MARKER,MARKER};
        CHECK(!waveOutGetPosition(device,&p,sizeof p));
        WRITE(&p,sizeof p);
    }
    return 0;
}

static u32 playback(u32 type) {
    static const u32 rates[] = {8000,11025,22050,44100,48000,96000};
    const void* input = type < 2 ? (const void*)pcm8 : type < 4 ? (const void*)pcm16 : (const void*)floats;
    u32 bytes = type < 2 ? sizeof pcm8 : type < 4 ? sizeof pcm16 : sizeof floats;
    format.channels = 1 + (type & 1);
    format.bits = 8u << (type/2);
    format.align = format.channels * format.bits / 8;
    format.rate = rates[type];
    format.average = format.rate * format.align;
    format.tag = type < 4 ? 1 : 3;
    if (type == 3 || type == 4) {
        format.subtype = format.tag;
        format.tag = 0xfffe;
        format.extra = 22;
        format.valid = format.bits;
        format.mask = type == 3 ? 3 : 4;
    }
    const u32 align = format.align;
    CHECK(!QUERY(&format));
    CHECK(!waveOutOpen(&output,~0u,&format,0,INSTANCE,8) && output);
    format.rate = format.align = 0; // No retained pointer to caller's WAVEFORMATEX.
    u32 id = MARKER;
    CHECK(!waveOutGetID(output,&id) && id == ~0u); // as it was opened
    CHECK(!waveOutGetDevCapsW((u64)output,caps,84) && caps[8] == 'T' && !caps[9]);
    init(&a,input,bytes);
    CHECK(!PREPARE(output,&a) && !PREPARE(output,&a) && a.flags == 2);
    a.length = 3*align;
    CHECK(!SUBMIT(output,&a) && a.flags == 3 && preserved(&a));
    a.length = bytes;
    CHECK(!SUBMIT(output,&a) && a.flags == 3 && a.data == input && a.length == bytes);
    CHECK(!positions(output));
    CHECK(!waveOutReset(output) && a.flags == 3 && !positions(output));
    CHECK(!RELEASE(output,&a) && !RELEASE(output,&a) && a.flags == 1 && preserved(&a));
    CHECK(!waveOutClose(output));
    return 0;
}

static u32 events[12][3], event_count, callback_error;
static u8 left[] = {0x10,0xf5}, right[] = {0,0x80,0xff};

static u32 query_worker(void* device) {
    u32 id = MARKER;
    Position p = {2,MARKER,MARKER};
    CHECK(!waveOutGetID(device,&id) && !id) /* opened by number */;
    CHECK(!waveOutGetPosition(device,&p,sizeof p) && !p.value);
    return 0;
}

static u32 notification(handle h, u32 message, u64 instance, Header* block, u64 p2) {
    CHECK(h && h == output && instance == INSTANCE && !p2);
    CHECK(event_count < sizeof events / sizeof *events);
    const u32 n = event_count++;
    events[n][0] = message;
    if (message == 0x3bc) { // WOM_CLOSE runs after the handle has been retired.
        CHECK(!block && waveOutReset(h) == 5);
        return 0;
    }
    Position p = {2,MARKER,MARKER};
    CHECK(!waveOutGetPosition(h,&p,sizeof p) && p.type == 2 && p.guard == MARKER);
    events[n][2] = p.value;
    if (message == 0x3bb) {
        CHECK(!n && !block && !p.value);
        // Cross-thread reentry must work while the caller waits in WOM_OPEN.
        handle worker = CreateThread(0,0,query_worker,h,0,0);
        u32 code = MARKER;
        CHECK(worker && !WaitForSingleObject(worker,5000));
        CHECK(GetExitCodeThread(worker,&code) && !code && CloseHandle(worker));
        return 0;
    }
    CHECK(message == 0x3bd && (block == &a || block == &b));
    CHECK(block->flags == 3 && preserved(block));
    events[n][1] = block == &a ? 1 : 2;
    if (n == 3) {
        CHECK(block == &a && b.flags == 18);
        a.length = 1;
        CHECK(!SUBMIT(h,&a) && a.flags == 18);
        CHECK(!waveOutPause(h));
    } else if (n == 4) {
        CHECK(block == &b && !RELEASE(h,&b) && b.flags == 1);
    } else if (n == 5) {
        CHECK(block == &a && !RELEASE(h,&a) && a.flags == 1);
        CHECK(!waveOutClose(h)); // Nested WOM_CLOSE invalidates the outer stream.
    }
    return 0;
}

static void on_wave(handle h, u32 message, u64 instance, u64 p1, u64 p2) {
    const u32 failure = notification(h,message,instance,(Header*)p1,p2);
    if (failure) callback_error = failure;
}

static u32 queue(void) {
    CHECK(!waveOutOpen(&output,0,&format,on_wave,INSTANCE,0x30000));
    if (callback_error) return callback_error;
    CHECK(event_count == 1);
    init(&a,left,sizeof left);
    init(&b,right,sizeof right);
    CHECK(!PREPARE(output,&a) && !PREPARE(output,&b));
    CHECK(!waveOutPause(output) && !waveOutPause(output));
    CHECK(!SUBMIT(output,&a) && !SUBMIT(output,&b));
    CHECK(event_count == 1 && a.flags == 18 && b.flags == 18);
    CHECK(!positions(output));
    CHECK(!waveOutReset(output));
    if (callback_error) return callback_error;
    CHECK(event_count == 3 && a.flags == 3 && b.flags == 3);
    CHECK(!waveOutPause(output));
    CHECK(!SUBMIT(output,&a) && !SUBMIT(output,&b));
    left[0] = 0x81; // The first queued block retains its original snapshot.
    CHECK(!waveOutRestart(output));
    if (callback_error) return callback_error;
    CHECK(event_count == 4 && a.flags == 18 && b.flags == 18);
    CHECK(!positions(output));
    CHECK(!waveOutRestart(output));
    if (callback_error) return callback_error;
    CHECK(event_count == 7 && waveOutClose(output) == 5);
    WRITE(events,event_count*sizeof events[0]);
    return 0;
}

static u32 boundaries(void) {
    u32 old;
    u8* pages = VirtualAlloc(0,16384,MEM_COMMIT | MEM_RESERVE,PAGE_READWRITE);
    CHECK(pages && !waveOutOpen(&output,0,&format,0,0,0));
    Header* h = (Header*)pages;
    init(h,pages+4097,8192);
    CHECK(!PREPARE(output,h));
    CHECK(VirtualProtect(pages+12288,4096,1,&old));
    CHECK(SUBMIT(output,h) == 11 && h->flags == 2); // Last byte is inaccessible.
    init(&b,pages+4097,8192);
    CHECK(PREPARE(output,&b) == 11 && !b.flags);
    CHECK(VirtualProtect(pages+12288,4096,PAGE_READWRITE,&old));
    CHECK(VirtualProtect(pages,4096,PAGE_READONLY,&old));
    CHECK(SUBMIT(output,h) == 11 && RELEASE(output,h) == 11 && h->flags == 2);
    CHECK(VirtualProtect(pages,4096,PAGE_READWRITE,&old));
    CHECK(!positions(output));
    CHECK(!RELEASE(output,h) && !h->flags && !waveOutClose(output));
    CHECK(VirtualFree(pages,0,MEM_RELEASE));
    return 0;
}

static u8 pattern[1+4099*4];

static u32 bulk(void) {
    volatile u8* data = pattern+1;
    for (u32 i = 0; i < sizeof pattern-1; ++i)
        data[i] = (u8)(i*13 + (i >> 8) + 71);
    format.channels = 2;
    format.rate = 44100;
    format.average = 176400;
    format.align = 4;
    format.bits = 16;
    CHECK(!waveOutOpen(&output,0,&format,0,0,0));
    init(&a,pattern+1,sizeof pattern-1);
    CHECK(!PREPARE(output,&a));
    for (u32 i = 0; i < 7; ++i) CHECK(!SUBMIT(output,&a) && a.flags == 3);
    CHECK(!positions(output));
    CHECK(!RELEASE(output,&a) && !waveOutClose(output));
    return 0;
}

// Exercise an ordinary unpaused write and every unsigned 8-bit value.
// Each refill must be delivered after the previous callback returns.
static u32 completed, inside_refill;
static u8 next_sample = 11;

static u32 refill(handle h, u32 message, u64 instance, u64 p1, u64 p2) {
    CHECK(h == output && instance == INSTANCE && !p2 && !inside_refill);
    if (message == 0x3bb) { CHECK(!p1 && !completed); return 0; }
    if (message == 0x3bc) { CHECK(!p1 && completed == 257); return 0; }
    CHECK(message == 0x3bd && p1 == (u64)&a && a.flags == 3 && preserved(&a));
    Position p = {2,MARKER,MARKER};
    CHECK(!waveOutGetPosition(h,&p,sizeof p) && p.value == ++completed);
    if (completed < 257) {
        next_sample += 37;
        inside_refill = 1;
        CHECK(!SUBMIT(h,&a) && a.flags == 18);
        inside_refill = 0;
    }
    return 0;
}

static void on_refill(handle h, u32 message, u64 instance, u64 p1, u64 p2) {
    const u32 failure = refill(h,message,instance,p1,p2);
    if (failure) callback_error = failure;
}

static u32 streaming(void) {
    handle other;
    CHECK(!waveOutOpen(&output,0,&format,on_refill,INSTANCE,0x30000));
    format.channels = 2;
    format.bits = 16;
    format.align = 4;
    format.average = 32000;
    CHECK(!waveOutOpen(&other,0,&format,0,0,0) && output != other);
    init(&a,&next_sample,1);
    init(&b,pcm16,8);
    CHECK(!PREPARE(output,&a) && !PREPARE(other,&b));
    CHECK(!SUBMIT(other,&b) && !SUBMIT(output,&a));
    if (callback_error) return callback_error;
    CHECK(completed == 257 && a.flags == 3 && !positions(output));
    CHECK(!waveOutReset(output) && !positions(other));
    CHECK(!RELEASE(output,&a) && !waveOutClose(output));
    CHECK(!RELEASE(other,&b) && !waveOutClose(other));
    return callback_error;
}

// Formats that are not stereo 16 bit PCM: 24 bit, a cut sample at the end,
// and one the mapper decodes.
static u32 formats(void) {
    static const u8 deep[] = {0x55,0x34,0x12, 0xff,0xff,0x7f, 0,0,0x80, 0xff,0xff,0xff, 0xee};
    static const u8 law[] = {0x00,0x80,0xff,0x7f,0x55,0xaa};
    format.bits = 24; format.align = 3; format.average = 24000;
    CHECK(!waveOutOpen(&output,0,&format,0,0,0));
    init(&a,deep,sizeof deep);
    CHECK(!PREPARE(output,&a) && !SUBMIT(output,&a) && a.flags == 3);
    CHECK(!positions(output) && !RELEASE(output,&a) && !waveOutClose(output));
    format.tag = 7; format.bits = 8; format.align = 1; format.average = 8000;
    CHECK(!waveOutOpen(&output,~0u,&format,0,0,0));
    init(&a,law,sizeof law);
    CHECK(!PREPARE(output,&a) && !SUBMIT(output,&a) && a.flags == 3);
    CHECK(!positions(output) && !RELEASE(output,&a) && !waveOutClose(output));
    return 0;
}

// Two buffers played three times, then once more until the loop is broken.
static u32 loops(void) {
    static const u8 one[] = {0x81,0x82}, two[] = {0x7f};
    CHECK(!waveOutOpen(&output,0,&format,0,0,0));
    init(&a,one,sizeof one);
    init(&b,two,sizeof two);
    CHECK(!PREPARE(output,&a) && !PREPARE(output,&b));
    a.flags |= 4; a.loops = 3;
    b.flags |= 8;
    CHECK(!waveOutPause(output) && !SUBMIT(output,&a) && !SUBMIT(output,&b));
    CHECK(a.flags == 22 && b.flags == 26 && !waveOutRestart(output));
    CHECK(a.flags == 7 && b.flags == 11 && a.loops == 3);
    CHECK(!positions(output) && !waveOutPause(output));
    CHECK(!SUBMIT(output,&a) && !SUBMIT(output,&b) && !waveOutBreakLoop(output));
    CHECK(!waveOutReset(output) && a.flags == 7 && b.flags == 11);
    CHECK(!RELEASE(output,&a) && !RELEASE(output,&b) && !waveOutClose(output));
    CHECK(waveOutBreakLoop(output) == 5);
    return 0;
}

// Each side has a volume; new streams start with the device's.
static u32 volume(void) {
    u32 v = MARKER;
    CHECK(!waveOutGetVolume(0,&v) && v == ~0u && waveOutGetVolume(0,0) == 11);
    CHECK(!waveOutSetVolume(0,0x80004000));
    format.channels = 2; format.bits = 16; format.align = 4; format.average = 32000;
    CHECK(!waveOutOpen(&output,0,&format,0,0,0));
    CHECK(!waveOutGetVolume(output,&v) && v == 0x80004000);
    init(&a,pcm16,8);
    CHECK(!PREPARE(output,&a) && !SUBMIT(output,&a));
    CHECK(!waveOutSetVolume(output,0x0000ffff) && !waveOutGetVolume(0,&v) && v == 0x80004000);
    CHECK(!SUBMIT(output,&a) && !RELEASE(output,&a) && !waveOutClose(output));
    CHECK(waveOutGetVolume((handle)0x1234,&v) == 5);
    return 0;
}

// In real time a buffer stays queued for as long as it lasts, and the
// position moves with the clock.
static u32 paced(void) {
    static u8 silence[2000]; // a quarter of a second
    CHECK(!waveOutOpen(&output,0,&format,0,0,0));
    for (u32 i = 0; i < sizeof silence; ++i) silence[i] = 0x80;
    init(&a,silence,sizeof silence);
    init(&b,silence,800);
    CHECK(!PREPARE(output,&a) && !PREPARE(output,&b));
    const u32 start = timeGetTime();
    CHECK(!SUBMIT(output,&a) && !SUBMIT(output,&b) && a.flags == 18 && b.flags == 18);
    CHECK(waveOutWrite(output,&a,sizeof a) == 33 && RELEASE(output,&a) == 33 && waveOutClose(output) == 33);
    Position p = {2,MARKER,MARKER};
    u32 last = 0;
    while (((volatile Header*)&a)->flags == 18) {
        CHECK(!waveOutGetPosition(output,&p,sizeof p) && p.value >= last && p.value <= 2800);
        CHECK(p.value <= (timeGetTime() - start + 2) * 8);
        last = p.value;
        Sleep(5);
        CHECK(timeGetTime() - start < 10000);
    }
    CHECK(a.flags == 3 && last && timeGetTime() - start >= 248);
    // Pausing holds the position.
    CHECK(!waveOutPause(output) && !waveOutGetPosition(output,&p,sizeof p));
    last = p.value;
    Sleep(150);
    CHECK(!waveOutGetPosition(output,&p,sizeof p) && p.value == last && b.flags == 18);
    CHECK(!waveOutRestart(output));
    while (((volatile Header*)&b)->flags == 18) { Sleep(5); CHECK(timeGetTime() - start < 10000); }
    CHECK(timeGetTime() - start >= 498 && b.flags == 3 && !positions(output));
    CHECK(!RELEASE(output,&a) && !RELEASE(output,&b) && !waveOutClose(output));
    return 0;
}

u32 entry(u32 tag, u32 phase) {
    // Refuse to run as an ordinary Windows executable.
    CHECK(tag == 0x6d6d7063);
    if (phase == 0) return metadata();
    if (phase == 1) return invalid();
    if (phase < 8) return playback(phase-2);
    if (phase == 8) return queue();
    if (phase == 9) return boundaries();
    if (phase == 10) return bulk();
    if (phase == 11) return streaming();
    if (phase == 12) return formats();
    if (phase == 13) return loops();
    if (phase == 14) return volume();
    if (phase == 15) return paced();
    return __LINE__;
}
