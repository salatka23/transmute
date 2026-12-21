// Probes whichever Direct3D 9, 11 and 12 runtimes the process was given
// (`--d3d dxvk`, `--d3d vkd3d`) and prints one line per runtime with the
// HRESULT of each step, so the opt-in routes can be measured on a host
// without a working device. Declarations are written from the documented
// COM vtable order; no SDK headers are used.
#include "api.h"

IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT u32 GetPixel(handle, int, int);

int _fltused;

#define METHOD(object, index, type) ((type)(*(void***)(object))[index])
typedef u32 (*release_fn)(void*);

static char line[256];
static u32 used;

static void put(const char* text) {
    while (*text && used < sizeof line - 1) line[used++] = *text++;
}

static void put_hex(const char* label, u32 value) {
    static const char digits[] = "0123456789abcdef";
    char text[11] = "0x";
    for (int i = 0; i < 8; ++i) text[2 + i] = digits[(value >> (28 - 4 * i)) & 15];
    text[10] = 0;
    put(label);
    put(text);
}

static void finish(void) {
    put("\n");
    print_text(line, used);
    used = 0;
}

typedef struct {
    u32 width, height, format, count, multisample, quality, swap_effect;
    handle window;
    int windowed, auto_depth;
    u32 depth_format, flags, refresh, interval;
} Present9;
_Static_assert(sizeof(Present9) == 64, "D3DPRESENT_PARAMETERS is 64 bytes on x64");

typedef void* (*create9_fn)(u32);
typedef u32 (*adapter_count_fn)(void*);
typedef u32 (*create_device9_fn)(void*, u32, u32, handle, u32, Present9*, void**);
typedef u32 (*clear_fn)(void*, u32, const void*, u32, u32, float, u32);
typedef u32 (*scene_fn)(void*);
typedef u32 (*present_fn)(void*, const void*, const void*, handle, const void*);

static void probe_d3d9(void) {
    handle module = LoadLibraryW(W("d3d9.dll"));
    put("d3d9:");
    create9_fn create = module ? (create9_fn)GetProcAddress(module, "Direct3DCreate9") : 0;
    if (!create) {
        put(" unavailable");
        return finish();
    }
    void* d3d = create(32); // D3D_SDK_VERSION
    if (!d3d) {
        put(" Direct3DCreate9 failed");
        return finish();
    }
    const u32 adapters = METHOD(d3d, 4, adapter_count_fn)(d3d);
    put_hex(" adapters=", adapters);
    handle window = CreateWindowExW(0, W("STATIC"), W("d3d9"), 0, 0, 0, 64, 48, 0, 0, GetModuleHandleW(0), 0);
    Present9 present = {64, 48, 22 /* X8R8G8B8 */, 1, 0, 0, 1 /* DISCARD */, window, 1, 0, 0, 0, 0, 0};
    void* device = 0;
    // CreateDevice(adapter 0, HAL, focus window, SOFTWARE_VERTEXPROCESSING).
    const u32 created = METHOD(d3d, 16, create_device9_fn)(d3d, 0, 1, window, 0x20, &present, &device);
    put_hex(" create=", created);
    if (!created && device) {
        put_hex(" clear=", METHOD(device, 43, clear_fn)(device, 0, 0, 1, 0xff00ff00u, 1.0f, 0));
        put_hex(" scene=", METHOD(device, 41, scene_fn)(device) | METHOD(device, 42, scene_fn)(device));
        put_hex(" present=", METHOD(device, 17, present_fn)(device, 0, 0, 0, 0));
        // Presentation may run on the runtime's own thread; give it 2 s.
        handle never = CreateEventW(0, 1, 0, 0);
        u32 pixel = 0;
        for (int i = 0; i < 100 && pixel != 0x00ff00u; ++i) {
            if (i) WaitForSingleObject(never, 20);
            handle dc = GetDC(window);
            pixel = GetPixel(dc, 10, 10);
            ReleaseDC(window, dc);
        }
        CloseHandle(never);
        put_hex(" pixel=", pixel);
        METHOD(device, 2, release_fn)(device);
    }
    METHOD(d3d, 2, release_fn)(d3d);
    DestroyWindow(window);
    finish();
}

typedef u32 (*create11_fn)(void*, u32, void*, u32, const u32*, u32, u32, void**, u32*, void**);

static void probe_d3d11(void) {
    static const u32 levels[] = {0xb000, 0xa100, 0xa000, 0x9300, 0x9200, 0x9100};
    handle module = LoadLibraryW(W("d3d11.dll"));
    put("d3d11:");
    create11_fn create = module ? (create11_fn)GetProcAddress(module, "D3D11CreateDevice") : 0;
    if (!create) {
        put(" unavailable");
        return finish();
    }
    void *device = 0, *context = 0;
    u32 level = 0;
    // HARDWARE driver, feature levels 11_0 down to 9_1, D3D11_SDK_VERSION.
    put_hex(" create=", create(0, 1, 0, 0, levels, 6, 7, &device, &level, &context));
    put_hex(" level=", level);
    if (context) METHOD(context, 2, release_fn)(context);
    if (device) METHOD(device, 2, release_fn)(device);
    finish();
}

typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef u32 (*create12_fn)(void*, u32, const Guid*, void**);
typedef u32 (*create_queue_fn)(void*, const void*, const Guid*, void**);

static void probe_d3d12(void) {
    static const Guid device_iid = {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
    static const Guid queue_iid = {0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
    handle module = LoadLibraryW(W("d3d12.dll"));
    put("d3d12:");
    create12_fn create = module ? (create12_fn)GetProcAddress(module, "D3D12CreateDevice") : 0;
    if (!create) {
        put(" unavailable");
        return finish();
    }
    void* device = 0;
    const u32 created = create(0, 0xb000 /* FEATURE_LEVEL_11_0 */, &device_iid, &device);
    put_hex(" create=", created);
    if (!created && device) {
        // D3D12_COMMAND_QUEUE_DESC: type DIRECT, priority 0, flags 0, node 0.
        static const u32 desc[4] = {0, 0, 0, 0};
        void* queue = 0;
        put_hex(" queue=", METHOD(device, 8, create_queue_fn)(device, desc, &queue_iid, &queue));
        if (queue) METHOD(queue, 2, release_fn)(queue);
        METHOD(device, 2, release_fn)(device);
    }
    finish();
}

int entry(void) {
    probe_d3d9();
    probe_d3d11();
    probe_d3d12();
    return 0;
}
