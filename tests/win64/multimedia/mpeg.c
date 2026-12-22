// Freestanding AMD64 guest that opens an MPEG-1 film with MCI, paints the
// pictures a file names on its own bitmap, and plays the film to the end.
// mpeg.py makes the film and checks the pictures.
#include "api.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define APIS(X) \
    X("winmm.dll", handle, mmioOpenW, (const u16*,void*,u32)) \
    X("winmm.dll", u32, mmioClose, (handle,u32)) \
    X("winmm.dll", int, mmioRead, (handle,void*,int)) \
    X("winmm.dll", int, mmioWrite, (handle,const void*,int)) \
    X("winmm.dll", u32, mciSendStringW, (const u16*,u16*,u32,handle)) \
    X("winmm.dll", u32, mciSendCommandW, (u32,u32,u64,void*)) \
    X("winmm.dll", u32, mciGetDeviceIDW, (const u16*)) \
    X("gdi32.dll", handle, CreateCompatibleDC, (handle)) \
    X("gdi32.dll", handle, CreateDIBSection, (handle,const void*,u32,void**,handle,u32)) \
    X("gdi32.dll", handle, SelectObject, (handle,handle)) \
    X("gdi32.dll", int, GdiFlush, (void))
#define API(lib,result,name,args) static result (*name) args;
APIS(API)

enum { width = 160, height = 96, frames = 25 };
typedef struct { u32 size; int width, height; u16 planes, bits; u32 rest[6]; } Bitmap;
typedef struct { u64 callback; u32 to; } Seek;
typedef struct { u64 callback; int rect[4]; handle dc; } Update;

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static u32 tell(const u16* command) { return mciSendStringW(command,0,0,0); }

u32 entry(void) {
#define LOAD(lib,result,name,args) \
    CHECK((name = (result (*) args)GetProcAddress(LoadLibraryW(W(lib)),#name)));
    APIS(LOAD)
    u16 text[64];
    u8 order[256];
    handle file = mmioOpenW(W("C:\\order"),0,0x10000);
    CHECK(file);
    const int count = mmioRead(file,order,sizeof order);
    CHECK(count > 0 && !mmioClose(file,0));

    CHECK(!tell(W("open C:\\film.mpg alias film")) && !tell(W("set film time format frames")));
    CHECK(!mciSendStringW(W("status film length"),text,64,0) && same(text,W("25")));
    CHECK(!mciSendStringW(W("where film source"),text,64,0) && same(text,W("0 0 160 96")));
    CHECK(!mciSendStringW(W("status film nominal frame rate"),text,64,0) && same(text,W("25000")));

    const Bitmap format = {40,width,-height,1,32};
    void* bits;
    const handle dc = CreateCompatibleDC(0), bitmap = CreateDIBSection(dc,&format,0,&bits,0,0);
    CHECK(dc && bitmap && SelectObject(dc,bitmap));
    const u32 film = mciGetDeviceIDW(W("film"));
    CHECK(film && (file = mmioOpenW(W("C:\\seen"),0,0x1001)));
    for (int i = 0; i < count; ++i) {
        Seek seek = {0,order[i]};
        CHECK(!mciSendCommandW(film,0x807,0xa,&seek)); // MCI_SEEK with TO and WAIT
        Update update = {0,{0},dc};
        CHECK(!mciSendCommandW(film,0x854,0x20000,&update) && GdiFlush()); // MCI_UPDATE with HDC
        CHECK(mmioWrite(file,bits,width * height * 4) == width * height * 4);
    }
    CHECK(!mmioClose(file,0));
    CHECK(!tell(W("play film from 0 wait")));
    CHECK(!mciSendStringW(W("status film position"),text,64,0) && same(text,W("25")));
    CHECK(!tell(W("close film")));
    return 0;
}
