// Input, audio-device and shell entry points that games call while starting
// up, on an offscreen session that has no controllers,
// digitizers or certificates. Also draws icons that CreateIconFromResource
// builds from in-memory RT_ICON/RT_CURSOR images and checks every pixel.
#include "api.h"

typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
typedef struct { u32 icon, x, y; handle mask, color; } icon_info;
typedef struct { u16 page, usage; u32 flags; handle target; } raw_device;
typedef struct { u32 size; int width, height; u16 planes, bits; u32 compression, image, xppm, yppm, used, important; } bitmap_header;

static u32 failure;
#define CHECK(c) do { if (!(c)) { failure = __LINE__; goto done; } } while (0)

static handle library(const char* name) {
    u16 wide[32];
    int i = 0;
    for (; name[i] && i < 31; ++i) wide[i] = (u16)name[i];
    wide[i] = 0;
    return LoadLibraryW(wide);
}

static int enum_calls;
static int __stdcall count_device(const void* instance, void* context) {
    (void)instance; (void)context;
    ++enum_calls;
    return 1;
}

// 4x4 32-bit icon: alpha is either 0 or 255 so blending is exact.
static u32 icon_pixel(int x, int y) {
    return ((x + y) & 1) ? 0 : 0xff000000u | (u32)(x * 0x40) << 16 | (u32)(y * 0x40) << 8 | 0x11;
}

typedef u32 (*xinput_state)(u32, void*);
typedef handle (*create_icon)(const void*, u32, int, u32);
typedef int (*draw_icon)(handle, int, int, handle, int, int, u32, handle, u32);
typedef int (*icon_query)(handle, icon_info*);
typedef int (*destroy)(handle);
typedef handle (*memory_dc)(handle);
typedef handle (*dib_section)(handle, const void*, u32, void**, handle, u32);
typedef handle (*select)(handle, handle);
typedef u32 (*dinput_create)(handle, u32, const guid*, void**, void*);
typedef u32 (*dsound_create)(const guid*, void**, void*);
typedef handle (*av_set)(const u16*, u32*);
typedef int (*av_revert)(handle);
typedef handle (*store_open)(handle, const u16*);
typedef const void* (*store_enum)(handle, const void*);
typedef int (*store_close)(handle, u32);
typedef int (*raw_register)(const raw_device*, u32, u32);
typedef u32 (*raw_list)(void*, u32*, u32);
typedef int (*font_add)(const u16*, u32, void*);

void entry(void) {
    u8 state[16];
    u8 image[4 + 40 + 64 + 16];
    u32* dib = 0;
    handle user = library("user32.dll"), gdi = library("gdi32.dll");
    handle xinput = library("xinput1_4.dll"), dinput = library("dinput8.dll"), dsound = library("dsound.dll");
    handle avrt = library("avrt.dll"), crypt = library("crypt32.dll");
    CHECK(user && gdi && xinput && dinput && dsound && avrt && crypt);

    // No game controllers are connected; indexes above 3 are invalid.
    xinput_state get_state = (xinput_state)GetProcAddress(xinput, "XInputGetState");
    CHECK(get_state && get_state(0, state) == 1167 && get_state(3, state) == 1167 && get_state(4, state) == 160);

    // DirectInput 8 offers the keyboard and the mouse, and no controller.
    // multimedia/input.c reads them.
    {
        static const guid iid_w = {0xbf798031, 0x483a, 0x4da2, {0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00}};
        static const guid keyboard = {0x6f1d2b61, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
        dinput_create create = (dinput_create)GetProcAddress(dinput, "DirectInput8Create");
        void** object = 0;
        CHECK(create && create(GetModuleHandleW(0), 0x0700, &iid_w, (void**)&object, 0) == 0x80070481 && !object);
        CHECK(create(GetModuleHandleW(0), 0x0800, &iid_w, (void**)&object, 0) == 0 && object);
        void** vtbl = *(void***)object;
        u32 (*add_ref)(void*) = (u32 (*)(void*))vtbl[1];
        u32 (*release)(void*) = (u32 (*)(void*))vtbl[2];
        u32 (*create_device)(void*, const guid*, void**, void*) = (u32 (*)(void*, const guid*, void**, void*))vtbl[3];
        u32 (*enum_devices)(void*, u32, void*, void*, u32) = (u32 (*)(void*, u32, void*, void*, u32))vtbl[4];
        void* device = (void*)1;
        CHECK(enum_devices(object, 4, (void*)count_device, 0, 0) == 0 && enum_calls == 0);
        CHECK(enum_devices(object, 0, (void*)count_device, 0, 0) == 0 && enum_calls == 2);
        CHECK(create_device(object, &iid_w, &device, 0) == 0x80040154 && !device);
        CHECK(create_device(object, &keyboard, &device, 0) == 0 && device);
        CHECK(((u32 (*)(void*))(*(void***)device)[2])(device) == 0);
        CHECK(add_ref(object) == 2 && release(object) == 1 && release(object) == 0);
    }

    // DirectSound plays on the offline output. multimedia/dsound.c listens.
    {
        dsound_create create = (dsound_create)GetProcAddress(dsound, "DirectSoundCreate8");
        void* sound = 0;
        CHECK(create && create(0, &sound, 0) == 0 && sound);
        CHECK(((u32 (*)(void*))(*(void***)sound)[2])(sound) == 0);
    }

    // MMCSS task registration round-trips.
    {
        av_set set = (av_set)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
        av_revert revert = (av_revert)GetProcAddress(avrt, "AvRevertMmThreadCharacteristics");
        u32 index = 0;
        handle task = set ? set(W("Games"), &index) : 0;
        CHECK(task && index);
        CHECK(revert(task) == 1);
        SetLastError(0);
        CHECK(!revert(task) && GetLastError() == 6);
    }

    // The ROOT store opens, holds no certificates and closes.
    {
        store_open open = (store_open)GetProcAddress(crypt, "CertOpenSystemStoreW");
        store_enum next = (store_enum)GetProcAddress(crypt, "CertEnumCertificatesInStore");
        store_close close = (store_close)GetProcAddress(crypt, "CertCloseStore");
        handle store = open ? open(0, W("ROOT")) : 0;
        CHECK(store && next && close);
        CHECK(!next(store, 0) && GetLastError() == 0x80092004);
        CHECK(close(store, 0) == 1);
    }

    // Raw input registration succeeds. The devices are a mouse and a keyboard.
    // The size of a list entry, RAWINPUTDEVICELIST, is 16.
    {
        raw_register reg = (raw_register)GetProcAddress(user, "RegisterRawInputDevices");
        raw_list list = (raw_list)GetProcAddress(user, "GetRawInputDeviceList");
        raw_device mouse = {1, 2, 0, 0};
        u32 count = 7;
        CHECK(reg && list && reg(&mouse, 1, sizeof mouse) == 1 && !reg(&mouse, 1, 8));
        CHECK(list(0, &count, 24) == ~0u && list(0, &count, 16) == 0 && count == 2);
    }

    // Private font files cannot be loaded: no font is added.
    {
        font_add add = (font_add)GetProcAddress(gdi, "AddFontResourceExW");
        SetLastError(0);
        CHECK(add && add(W("C:\\Windows\\Fonts\\none.ttf"), 0x10, 0) == 0 && GetLastError() == 2);
        CHECK(add(0, 0x10, 0) == 0 && GetLastError() == 87);
    }

    // CreateIconFromResource: a 32-bit icon with no AND mask, then a cursor
    // with a hotspot and a 1-bit mask, both drawn over a known background.
    {
        create_icon create = (create_icon)GetProcAddress(user, "CreateIconFromResource");
        draw_icon draw = (draw_icon)GetProcAddress(user, "DrawIconEx");
        icon_query query = (icon_query)GetProcAddress(user, "GetIconInfo");
        destroy destroy_icon = (destroy)GetProcAddress(user, "DestroyIcon");
        destroy destroy_cursor = (destroy)GetProcAddress(user, "DestroyCursor");
        destroy delete_object = (destroy)GetProcAddress(gdi, "DeleteObject");
        destroy delete_dc = (destroy)GetProcAddress(gdi, "DeleteDC");
        memory_dc compatible = (memory_dc)GetProcAddress(gdi, "CreateCompatibleDC");
        dib_section section = (dib_section)GetProcAddress(gdi, "CreateDIBSection");
        select pick = (select)GetProcAddress(gdi, "SelectObject");
        CHECK(create && draw && query && destroy_icon && destroy_cursor && compatible && section && pick);

        bitmap_header* header = (bitmap_header*)image;
        bitmap_header info = {40, 4, 8, 1, 32, 0, 64, 0, 0, 0, 0};
        *header = info;
        u32* pixels = (u32*)(image + 40);
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x) pixels[(3 - y) * 4 + x] = icon_pixel(x, y);
        SetLastError(0);
        CHECK(!create(image, 30, 1, 0x30000) && GetLastError());
        handle icon = create(image, 40 + 64, 1, 0x30000);
        CHECK(icon);
        icon_info details;
        CHECK(query(icon, &details) && details.icon == 1 && details.mask && details.color);
        delete_object(details.mask);
        delete_object(details.color);

        bitmap_header target = {40, 4, -4, 1, 32, 0, 0, 0, 0, 0, 0};
        handle dc = compatible(0);
        handle bitmap = section(dc, &target, 0, (void**)&dib, 0, 0);
        CHECK(dc && bitmap && dib);
        handle old = pick(dc, bitmap);
        for (int i = 0; i < 16; ++i) dib[i] = 0x00336699;
        CHECK(draw(dc, 0, 0, icon, 4, 4, 0, 0, 3));
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x) {
                const u32 want = ((x + y) & 1) ? 0x00336699 : icon_pixel(x, y) & 0xffffff;
                CHECK((dib[y * 4 + x] & 0xffffff) == want);
            }
        CHECK(destroy_icon(icon));

        // Cursor: hotspot WORDs, opaque colors (alpha 0) and an AND mask
        // that makes the left column transparent.
        image[0] = 1; image[1] = 0; image[2] = 2; image[3] = 0;
        bitmap_header* cursor_header = (bitmap_header*)(image + 4);
        *cursor_header = info;
        u32* cursor_pixels = (u32*)(image + 44);
        for (int i = 0; i < 16; ++i) cursor_pixels[i] = 0x00a0b0c0;
        for (int row = 0; row < 4; ++row) { image[108 + row * 4] = 0x80; image[109 + row * 4] = image[110 + row * 4] = image[111 + row * 4] = 0; }
        handle cursor = create(image, sizeof image, 0, 0x30000);
        CHECK(cursor && query(cursor, &details) && details.icon == 0 && details.x == 1 && details.y == 2);
        delete_object(details.mask);
        delete_object(details.color);
        for (int i = 0; i < 16; ++i) dib[i] = 0x00336699;
        CHECK(draw(dc, 0, 0, cursor, 4, 4, 0, 0, 3));
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
                CHECK((dib[y * 4 + x] & 0xffffff) == (x ? 0x00a0b0c0u : 0x00336699u));
        CHECK(destroy_cursor(cursor));
        pick(dc, old);
        delete_object(bitmap);
        delete_dc(dc);
    }

done:
    if (failure) {
        char text[] = "devices failed at line 0000\n";
        for (int i = 0, n = (int)failure; i < 4; ++i, n /= 10) text[26 - i] = (char)('0' + n % 10);
        print_text(text, sizeof text - 1);
        ExitProcess(failure);
    }
    PRINT("input, audio, MMCSS, certificate, raw input, font and icon resources verified 32 pixels\n");
    ExitProcess(0);
}
