// Freestanding AMD64 guest that plays through the MIDI output: single
// messages, a stream with callbacks, and a file through the MCI sequencer.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define APIS(X) \
    X("kernel32.dll", u64, GetTickCount64, (void)) \
    X("kernel32.dll", void, Sleep, (u32)) \
    X("winmm.dll", u32, midiOutGetNumDevs, (void)) \
    X("winmm.dll", u32, midiInGetNumDevs, (void)) \
    X("winmm.dll", u32, midiOutGetDevCapsW, (u64,void*,u32)) \
    X("winmm.dll", u32, midiOutOpen, (handle*,u32,void*,u64,u32)) \
    X("winmm.dll", u32, midiOutClose, (handle)) \
    X("winmm.dll", u32, midiOutShortMsg, (handle,u32)) \
    X("winmm.dll", u32, midiOutLongMsg, (handle,void*,u32)) \
    X("winmm.dll", u32, midiOutPrepareHeader, (handle,void*,u32)) \
    X("winmm.dll", u32, midiOutUnprepareHeader, (handle,void*,u32)) \
    X("winmm.dll", u32, midiOutSetVolume, (handle,u32)) \
    X("winmm.dll", u32, midiStreamOpen, (handle*,u32*,u32,void*,u64,u32)) \
    X("winmm.dll", u32, midiStreamClose, (handle)) \
    X("winmm.dll", u32, midiStreamOut, (handle,void*,u32)) \
    X("winmm.dll", u32, midiStreamRestart, (handle)) \
    X("winmm.dll", u32, midiStreamStop, (handle)) \
    X("winmm.dll", u32, midiStreamPosition, (handle,void*,u32)) \
    X("winmm.dll", u32, midiStreamProperty, (handle,void*,u32)) \
    X("winmm.dll", u32, mciSendStringA, (const char*,char*,u32,void*))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

#pragma pack(push, 1)
typedef struct { void* data; u32 bytes, recorded; u64 user; u32 flags; void* next; u64 reserved; u32 offset; u64 more[8]; } Header;
#pragma pack(pop)
_Static_assert(sizeof(Header) == 112, "MIDIHDR");
enum { with_function = 0x30000, opened = 0x3c7, closed, done, position };

static handle finished;
static struct { u32 message; u32 offset; Header* header; } seen[16];
static volatile u32 count;
static void on_midi(handle out, u32 message, u64 instance, Header* header, u64 zero) {
    (void)out; (void)zero;
    if (instance != 77 || count == 16) return;
    seen[count].message = message;
    seen[count].header = header;
    seen[count].offset = header ? header->offset : 0;
    ++count;
    if (message == done && header->user == 2) SetEvent(finished);
}

static u32 live(void) {
    u16 caps[42];
    handle out = 0;
    CHECK(midiOutGetNumDevs() == 1 && !midiInGetNumDevs() && !midiOutGetDevCapsW(0, caps, 84) && caps[36] == 7 && caps[39] == 0xffff);
    CHECK(!midiOutGetDevCapsW(0xffffffff, caps, 84) && caps[36] == 5 && midiOutGetDevCapsW(1, caps, 84) == 2);
    CHECK(midiOutOpen(&out, 1, 0, 0, 0) == 2 && !midiOutOpen(&out, 0xffffffff, on_midi, 77, with_function));
    CHECK(count == 1 && seen[0].message == opened);
    CHECK(!midiOutShortMsg(out, 0x4fc3) && !midiOutShortMsg(out, 0x645193)); // ocarina, a note on channel 4
    Sleep(200);
    u8 volume[] = {0xf0, 0x7f, 0x7f, 4, 1, 0, 0x40, 0xf7};
    Header h = {volume, sizeof(volume)};
    CHECK(midiOutLongMsg(out, &h, sizeof(h)) == 64 && !midiOutPrepareHeader(out, &h, sizeof(h)));
    CHECK(!midiOutLongMsg(out, &h, sizeof(h)) && h.flags == 3 && count == 2 && seen[1].message == done && seen[1].header == &h);
    CHECK(!midiOutUnprepareHeader(out, &h, sizeof(h)) && h.flags == 1);
    CHECK(!midiOutSetVolume(out, 0x80008000) && !midiOutShortMsg(out, 0x5183));
    Sleep(50);
    CHECK(!midiOutClose(out) && midiOutClose(out) == 5 && count == 3 && seen[2].message == closed);
    return 0;
}

static u32 ticks(handle stream) {
    u32 time[3] = {32};
    return midiStreamPosition(stream, time, 12) || time[0] != 32 ? ~0u : time[1];
}
static u32 stream(int instant) {
    // At 96 to the quarter and 100 quarters a minute: a note of 96 ticks and
    // one of 48 at twice the speed, a quarter of a second in the second buffer.
    static u32 first[] = {0, 0, 0x01000000 | 600000, 0, 0, 0x4fc3, 0, 0, 0x40645193, 96, 0, 0x5183, 0, 0, 0x01000000 | 300000};
    static u32 second[] = {0, 0, 0x645493, 48, 0, 0x5483, 0, 0, 0x80000006, 0x017f7ff0, 0xf703, 48, 0, 0x42000000};
    u32 device = 0, division[2] = {8, 96}, tempo[2] = {8};
    handle out = 0;
    count = 0;
    finished = CreateEventW(0, 0, 0, 0);
    CHECK(!midiStreamOpen(&out, &device, 1, on_midi, 77, with_function) && !midiStreamProperty(out, division, 0x80000001));
    CHECK(!midiStreamProperty(out, tempo, 0x40000002) && tempo[1] == 500000);
    Header a = {first, sizeof(first), sizeof(first), 1}, b = {second, sizeof(second), sizeof(second), 2};
    CHECK(midiStreamOut(out, &a, sizeof(a)) == 64 && !midiOutPrepareHeader(out, &a, sizeof(a)) && !midiOutPrepareHeader(out, &b, sizeof(b)));
    CHECK(!midiStreamOut(out, &a, sizeof(a)) && !midiStreamOut(out, &b, sizeof(b)));
    CHECK(count == 1 && midiStreamOut(out, &a, sizeof(a)) == 65 && ticks(out) == 0); // it starts paused
    const u64 start = GetTickCount64();
    CHECK(!midiStreamRestart(out) && !WaitForSingleObject(finished, 20000));
    const u64 took = GetTickCount64() - start;
    CHECK(instant || (took >= 880 && took < 3000)); // 0.6 + 0.15 + 0.15 seconds
    CHECK(count == 5 && seen[1].message == position && seen[1].header == &a && seen[1].offset == 24);
    CHECK(seen[2].message == done && seen[2].header == &a && seen[3].message == position && seen[3].offset == 44 && seen[4].header == &b);
    CHECK((a.flags & 13) == 9 && ticks(out) >= 192 && ticks(out) < 400 + 200 * !instant);
    CHECK(!midiStreamProperty(out, tempo, 0x40000002) && tempo[1] == 300000);
    CHECK(!midiStreamStop(out) && ticks(out) == 0 && !midiOutUnprepareHeader(out, &a, sizeof(a)) && !midiStreamClose(out));
    return 0;
}

static int says(const char* command, const char* wanted) {
    char got[64];
    if (mciSendStringA(command, got, sizeof(got), 0)) return 0;
    u32 i = 0;
    while (wanted[i] && got[i] == wanted[i]) ++i;
    return !wanted[i] && !got[i];
}
static int does(const char* command) { return !mciSendStringA(command, 0, 0, 0); }
static u32 sequencer(int instant) {
    // Half a second at 120 quarters a minute and one second at 60.
    CHECK(does("open C:\\song.mid type sequencer alias song") && says("status song time format", "song pointer"));
    CHECK(says("status song length", "8") && says("status song division type", "PPQN") && says("status song tempo", "120"));
    CHECK(does("set song time format milliseconds") && says("status song length", "1500") && says("capability song device type", "sequencer"));
    const u64 start = GetTickCount64();
    CHECK(does("play song wait") && says("status song position", "1500") && says("status song mode", "stopped") && says("status song tempo", "60"));
    CHECK(instant || GetTickCount64() - start >= 1400);
    CHECK(does("seek song to 1000") && does("set song time format song pointer") && says("status song position", "6") && does("close song"));
    CHECK(mciSendStringA("open C:\\broken.mid alias song", 0, 0, 0) == 296);
    return 0;
}

__declspec(dllimport) u16* GetCommandLineW(void);
int entry(void) {
    const u16* args = GetCommandLineW();
    while (args[1]) ++args; // the last word is "paced" or "instant"
    const int instant = *args == 't';
#define LOAD(lib,result,name,args) if (!(name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)), #name))) return 1;
    APIS(LOAD)
    u32 line = live();
    if (!line) line = stream(instant);
    if (!line) line = sequencer(instant);
    return line;
}
