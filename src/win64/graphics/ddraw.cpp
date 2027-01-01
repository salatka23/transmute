#include "win64/graphics/ddraw_impl.hpp"
#include "win64/graphics/upload.hpp"

#include "win64/gui/display.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace transmute::win64::ddraw {
namespace {

constexpr Guid unknown_id{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid draw_ids[] = {
    {0x6c14db80, 0xa733, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}},
    {0xb3a6f3e0, 0x2b43, 0x11cf, {0xa2, 0xde, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56}},
    {0x618f8ad4, 0x8b7a, 0x11d0, {0x8f, 0xcc, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}},
    {0x9c59509a, 0x39bd, 0x11d1, {0x8c, 0x4a, 0x00, 0xc0, 0x4f, 0xd9, 0x30, 0xc5}},
    {0x15e65ec0, 0x3b9c, 0x11d2, {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}},
    {0xf5049e77, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}},
};
constexpr Guid surface_ids[] = {
    {0x6c14db81, 0xa733, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}},
    {0x57805885, 0x6eec, 0x11cf, {0x94, 0x41, 0xa8, 0x23, 0x03, 0xc1, 0x0e, 0x27}},
    {0xda044e00, 0x69b2, 0x11d0, {0xa1, 0xd5, 0x00, 0xaa, 0x00, 0xb8, 0xdf, 0xbb}},
    {0x0b2b8630, 0xad35, 0x11d0, {0x8e, 0xa6, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}},
    {0x06675a80, 0x3b9b, 0x11d2, {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}},
    {0x69c11c3e, 0xb46b, 0x11d1, {0xad, 0x7a, 0x00, 0xc0, 0x4f, 0xc2, 0x9b, 0x4e}},
};
constexpr Guid palette_id{0x6c14db84, 0xa733, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}};
constexpr Guid clipper_id{0x6c14db85, 0xa733, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60}};
constexpr Guid draw_class{0xd7b70ee0, 0x4340, 0x11cf, {0xb0, 0x63, 0x00, 0x20, 0xaf, 0xc2, 0xcd, 0x35}};
constexpr Guid draw7_class{0x3c305196, 0x50db, 0x11d3, {0x9c, 0xfe, 0x00, 0xc0, 0x4f, 0xd9, 0x30, 0xc5}};
constexpr Guid clipper_class{0x593817a0, 0x7db3, 0x11cf, {0xa2, 0xde, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56}};
constexpr Guid factory_class{0x4fd2a832, 0x86c8, 0x11d0, {0x8f, 0xca, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
constexpr Guid factory_id{0x4fd2a833, 0x86c8, 0x11d0, {0x8f, 0xca, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
constexpr Guid device_id{0x544d4444, 0x5744, 0x4d54, {0x54, 0x52, 0x41, 0x4e, 0x53, 0x4d, 0x55, 0x54}};

// Vtable layouts, as published. Each version extends the one before it.
constexpr Name draw_names[] = {
    "QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette", "CreateSurface",
    "DuplicateSurface", "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface", "GetCaps", "GetDisplayMode",
    "GetFourCCCodes", "GetGDISurface", "GetMonitorFrequency", "GetScanLine", "GetVerticalBlankStatus", "Initialize",
    "RestoreDisplayMode", "SetCooperativeLevel", "SetDisplayMode", "WaitForVerticalBlank",
    "GetAvailableVidMem", "GetSurfaceFromDC", "RestoreAllSurfaces", "TestCooperativeLevel", "GetDeviceIdentifier",
    "StartModeTest", "EvaluateMode"
};
constexpr std::size_t draw_counts[] = {23, 24, 25, 28, 30};
constexpr Name surface_names[] = {
    "QueryInterface", "AddRef", "Release", "AddAttachedSurface", "AddOverlayDirtyRect", "Blt", "BltBatch", "BltFast",
    "DeleteAttachedSurface", "EnumAttachedSurfaces", "EnumOverlayZOrders", "Flip", "GetAttachedSurface",
    "GetBltStatus", "GetCaps", "GetClipper", "GetColorKey", "GetDC", "GetFlipStatus", "GetOverlayPosition",
    "GetPalette", "GetPixelFormat", "GetSurfaceDesc", "Initialize", "IsLost", "Lock", "ReleaseDC", "Restore",
    "SetClipper", "SetColorKey", "SetOverlayPosition", "SetPalette", "Unlock", "UpdateOverlay",
    "UpdateOverlayDisplay", "UpdateOverlayZOrder", "GetDDInterface", "PageLock", "PageUnlock", "SetSurfaceDesc",
    "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetUniquenessValue", "ChangeUniquenessValue",
    "SetPriority", "GetPriority", "SetLOD", "GetLOD"
};
constexpr std::size_t surface_counts[] = {36, 39, 40, 45, 49};
constexpr Name palette_names[] = {"QueryInterface", "AddRef", "Release", "GetCaps", "GetEntries", "Initialize", "SetEntries"};
constexpr Name clipper_names[] = {
    "QueryInterface", "AddRef", "Release", "GetClipList", "GetHWnd", "Initialize", "IsClipListChanged", "SetClipList", "SetHWnd"
};
constexpr Name gamma_names[] = {"QueryInterface", "AddRef", "Release", "GetGammaRamp", "SetGammaRamp"};
constexpr Name factory_names[] = {"QueryInterface", "AddRef", "Release", "CreateDirectDraw", "DirectDrawEnumerate"};

constexpr Name export_names[] = {
    "DirectDrawCreate", "DirectDrawCreateEx", "DirectDrawCreateClipper", "DirectDrawEnumerateA", "DirectDrawEnumerateW",
    "DirectDrawEnumerateExA", "DirectDrawEnumerateExW", "GetSurfaceFromDC"
};

enum Level : Dword {
    Fullscreen = 1, NoWindowChanges = 4, Normal = 8, Exclusive = 0x10, SetFocus = 0x80, SetDevice = 0x100, CreateDevice = 0x200
};
enum BltFlags : Dword {
    ColorFill = 0x400, Effects = 0x800, KeyTarget = 0x2000, KeyTargetOverride = 0x4000, KeySource = 0x8000,
    KeySourceOverride = 0x10000, Rop = 0x20000, Rotate = 0x40000, DepthFill = 0x2000000
};

struct BltFx {                         // DDBLTFX
    Dword size, effects, rop, ddrop, rotation, z_op, z_low, z_high, z_base, z_target_bits;
    Va z_target;
    Dword z_source_bits, pad;
    Va z_source;
    Dword edge_bits, edge, reserved, alpha_target_bits;
    Va alpha_target;
    Dword alpha_source_bits, pad2;
    Va alpha_source;
    Dword fill, fill_high;
    KeyRange target_key, source_key;
};
static_assert(sizeof(BltFx) == 128 && offsetof(BltFx, fill) == 104);

constexpr Dword video_memory = 256u << 20;
constexpr Dword key_flags[] = {HasTargetOverlayKey, HasTargetKey, HasSourceOverlayKey, HasSourceKey};

// Releases the lock while guest code runs.
struct Unlocked {
    std::mutex& mutex;
    explicit Unlocked(std::mutex& m) : mutex(m) { mutex.unlock(); }
    ~Unlocked() { mutex.lock(); }
};

std::chrono::steady_clock::duration refresh() { return std::chrono::nanoseconds(1'000'000'000 / 60); }

// The vtables of an object with five interfaces, one extending the other.
std::array<Va,5> tables(Runtime::Impl& impl, const std::string& kind, std::span<const Name> names, const std::size_t (&counts)[5]) {
    std::array<Va,5> out;
    for (std::size_t i = 0; i < 5; ++i) out[i] = impl.vtable(kind + std::to_string(i), names.first(counts[i]));
    return out;
}

} // namespace

// ---- Objects -----------------------------------------------------------

Runtime::Impl::Impl(Host h) : host(std::move(h)), memory(host.memory) {}
Runtime::Impl::~Impl() = default;

Scratch::Scratch(VirtualMemory& v, std::size_t size) : vm(v), address(v.allocate(size, true)) {
    if (!address) throw std::bad_alloc();
}
Scratch::~Scratch() { vm.release(address); }

Va Runtime::Impl::guest(Call& c, Va target, std::initializer_list<Va> args) {
    const std::vector<Va> values(args);
    Unlocked unlocked(host.mutex);
    return c.callback(target, values);
}

Va Runtime::Impl::system(Call& c, Name library, Name name, std::initializer_list<Va> args) {
    return guest(c, service(library, name), args);
}

Va Runtime::Impl::service(Name library, Name name) {
    auto& address = services[std::string(library) + '!' + std::string(name)];
    if (!address) address = host.service(library, name);
    return address;
}

// `kind` ends in the interface number; methods are registered without it.
Va Runtime::Impl::vtable(const std::string& kind, std::span<const Name> methods) {
    auto& table = vtables[kind];
    if (!table) {
        table = host.vm.allocate(methods.size() * 8, true);
        if (!table) throw std::bad_alloc();
        const auto prefix = "DDRAW." + kind.substr(0, kind.size() - 1) + ".";
        for (std::size_t i = 0; i < methods.size(); ++i)
            memory.write(table + i * 8, host.service("ddraw.dll", prefix + std::string(methods[i])));
    }
    return table;
}

// Programs release back buffers after the primary surface that owned them.
// Keep the vtables of dead objects readable for a while.
void Runtime::Impl::bury(Va block) {
    graveyard.push_back(block);
    if (graveyard.size() <= 256) return;
    const auto old = graveyard.front();
    graveyard.pop_front();
    draws.erase(old);
    factories.erase(old);
    devices.erase(old);
    buffers.erase(old);
    surfaces.erase(old);
    palettes.erase(old);
    clippers.erase(old);
    host.vm.release(old);
}

Va Runtime::Impl::create_draw(Va out, unsigned face, bool initialized) {
    const auto faces = tables(*this, "Draw", draw_names, draw_counts);
    std::array<Va,6> all;
    std::copy(faces.begin(), faces.end(), all.begin());
    all[D3D7] = direct3d_vtable();
    auto& d = create(draws, all);
    d.references[face] = 1;
    d.initialized = initialized;
    memory.write(out, d.block + face * 8);
    return ok;
}

Va Runtime::Impl::query_draw(DirectDraw& d, unsigned face, Va iid, Va out) {
    if (!out) return invalid_params;
    if (!iid) { memory.write(out, Va{}); return invalid_params; }
    const auto id = memory.read<Guid>(iid);
    if (id == unknown_id) face = Draw1;
    else {
        const auto it = std::find(std::begin(draw_ids), std::end(draw_ids), id);
        const bool newest = face == Draw7 || face == D3D7;
        face = unsigned(it - std::begin(draw_ids));
        if (face == DrawFaces || (face == Draw3 && !d.ex) || (face == D3D7 && !newest)) { memory.write(out, Va{}); return no_interface; }
    }
    d.add_ref(face);
    memory.write(out, d.block + face * 8);
    return ok;
}

Va Runtime::Impl::release_draw(Call& c, DirectDraw& d, unsigned face) {
    auto& references = d.references[d.slot(face)];
    if (!references) return 0;
    if (--references || d.total()) return references;
    const auto block = d.block;
    if (d.level & Exclusive) leave_exclusive(c, d);
    if (d.mode_changed) restore_mode(c, d);
    if (d.own_window) system(c, "user32.dll", "DestroyWindow", {d.device_window});
    for (auto& [address, s] : surfaces) if (s.draw == block) s.draw = 0;
    for (auto& [address, p] : palettes) if (p.draw == block) p.draw = 0;
    draws[block].dead = true;
    bury(block);
    return 0;
}

// ---- Display -----------------------------------------------------------

std::pair<Dword,Dword> Runtime::Impl::display_size(Call& c) {
    const auto w = Dword(system(c, "user32.dll", "GetSystemMetrics", {0}));
    const auto h = Dword(system(c, "user32.dll", "GetSystemMetrics", {1}));
    return {w, h};
}

Va Runtime::Impl::set_mode(Call& c, DirectDraw& d, Dword width, Dword height, Dword bits) {
    if (!width && !height && !bits) return invalid_mode;
    if (bits && bits != 8 && bits != 16 && bits != 24 && bits != 32) return invalid_mode;
    const auto [w, h] = display_size(c);
    if (!width) width = w;
    if (!height) height = h;
    if (!bits) bits = depth;
    if (!desktop::Display::valid({0, 0, int(width), int(height)})) return invalid_mode;
    const auto block = d.block;
    if (w != width || h != height) {
        // DEVMODEW with DM_PELSWIDTH and DM_PELSHEIGHT, for this session only.
        Scratch mode(host.vm, 220);
        memory.write<std::uint16_t>(mode + 68, 220);
        memory.write<Dword>(mode + 72, 0x180000);
        memory.write(mode + 172, std::array<Dword,2>{width, height});
        if (system(c, "user32.dll", "ChangeDisplaySettingsExW", {0, mode, 0, 4, 0})) return invalid_mode;
    }
    auto* self = find(draws, block);
    if (!self) return ok;
    if (w != width || h != height || bits != depth) ++generation;
    depth = bits;
    self->mode_changed = true;
    if (self->level & Exclusive) cover_screen(c, *self, true);
    return ok;
}

void Runtime::Impl::restore_mode(Call& c, DirectDraw& d) {
    const auto block = d.block;
    d.mode_changed = false;
    if (exclusive_owner(c, block)) return;
    const auto before = display_size(c);
    system(c, "user32.dll", "ChangeDisplaySettingsExW", {0, 0, 0, 4, 0});
    if (depth != 32 || display_size(c) != before) ++generation;
    depth = 32;
    if (auto* self = find(draws, block); self && (self->level & Exclusive)) cover_screen(c, *self, true);
}

// Another object that holds the display exclusively, through a living window.
DirectDraw* Runtime::Impl::exclusive_owner(Call& c, Va except) {
    for (auto& [address, other] : draws)
        if (address != except && !other.dead && (other.level & Exclusive) &&
            system(c, "user32.dll", "IsWindow", {other.device_window ? other.device_window : other.window})) return &other;
    return nullptr;
}

// Watches the window of an exclusive program. A program that installs its own
// procedure on top keeps it, and the hook stays below.
void Runtime::Impl::hook(Call& c, Va window) {
    if (hooks.contains(window)) return;
    const bool wide = system(c, "user32.dll", "IsWindowUnicode", {window});
    const auto ours = service("ddraw.dll", "DDRAW.Window.Procedure");
    if (const auto old = system(c, "user32.dll", wide ? "SetWindowLongPtrW" : "SetWindowLongPtrA", {window, Va(-4), ours}))
        hooks[window] = {old, wide};
}

void Runtime::Impl::leave_exclusive(Call& c, DirectDraw& d) {
    const auto window = d.device_window ? d.device_window : d.window;
    if (const auto it = hooks.find(window); it != hooks.end()) {
        const auto [old, wide] = it->second;
        const auto current = system(c, "user32.dll", wide ? "GetWindowLongPtrW" : "GetWindowLongPtrA", {window, Va(-4)});
        if (!current) hooks.erase(window); // the window is gone
        else if (current == service("ddraw.dll", "DDRAW.Window.Procedure")) {
            hooks.erase(window);
            system(c, "user32.dll", wide ? "SetWindowLongPtrW" : "SetWindowLongPtrA", {window, Va(-4), old});
        }
    }
    cover_screen(c, d, false);
}

Va Runtime::Impl::window_procedure(Call& c) {
    const auto window = c.arg(0), message = c.arg(1);
    const auto it = hooks.find(window);
    if (it == hooks.end()) return system(c, "user32.dll", "DefWindowProcW", {window, message, c.arg(2), c.arg(3)});
    const auto [old, wide] = it->second;
    if (Dword(message) == 0x7e)            // WM_DISPLAYCHANGE: follow the new size first
        for (auto& [address, d] : draws)
            if (!d.dead && (d.level & Exclusive) && (d.device_window ? d.device_window : d.window) == window) {
                cover_screen(c, d, true);
                break;
            }
    if (Dword(message) == 0x82) hooks.erase(window); // WM_NCDESTROY
    return system(c, "user32.dll", wide ? "CallWindowProcW" : "CallWindowProcA", {old, window, message, c.arg(2), c.arg(3)});
}

// An exclusive program's window fills the display and stays on top.
void Runtime::Impl::cover_screen(Call& c, DirectDraw& d, bool enter) {
    const auto window = d.device_window ? d.device_window : d.window;
    if (!window || (d.level & NoWindowChanges)) return;
    if (!enter) {
        system(c, "user32.dll", "SetWindowPos", {window, Va(-2), 0, 0, 0, 0, 0x13}); // NOTOPMOST; keep size, place, focus
        return;
    }
    const auto [w, h] = display_size(c);
    system(c, "user32.dll", "SetWindowPos", {window, Va(-1), 0, 0, w, h, 0x60}); // SHOWWINDOW | FRAMECHANGED
}

Va Runtime::Impl::set_level(Call& c, DirectDraw& d, unsigned face, Va window, Dword flags) {
    const auto block = d.block;
    const bool child = window && (system(c, "user32.dll", "GetWindowLongW", {window, Va(-16)}) & 0x40000000);
    if ((flags & Exclusive) && !(flags & Fullscreen)) return invalid_params;
    if (flags & SetFocus) {
        constexpr Dword device = CreateDevice | Exclusive | Fullscreen;
        if ((flags & ~(SetFocus | NoWindowChanges)) && (flags & ~(SetFocus | NoWindowChanges)) != device) return invalid_params;
        if ((d.level & Exclusive) && !d.own_window) return window_already_set;
        if (!(flags & CreateDevice)) {
            d.focus = window;
            d.level_set = true;
            if (face == Draw1) d.old_level = true;
            return ok;
        }
    } else if (flags & CreateDevice) {
        if ((flags & Normal) || !(flags & Exclusive)) return invalid_params;
        if (!d.focus) return no_focus_window;
    } else if (!(flags & (Normal | Exclusive))) return invalid_params;
    if ((flags & Exclusive) && !(flags & CreateDevice) && (!window || child)) return invalid_params;
    if ((flags & Normal) && child && (flags & Fullscreen)) return invalid_params;
    if (flags & Exclusive)
        if (const auto* other = exclusive_owner(c, block); other && other->window != window) return exclusive_already_set;

    if (d.own_window) {
        system(c, "user32.dll", "DestroyWindow", {d.device_window});
        d.own_window = false;
        d.device_window = 0;
    }
    if (flags & CreateDevice) {
        const auto [w, h] = display_size(c);
        Scratch text(host.vm, 256);
        constexpr char16_t name[] = u"DirectDrawDeviceWnd";
        memory.write(text, name, sizeof name);
        // WNDCLASSW: DefWindowProcW and the name. Registering twice is harmless.
        memory.write(text + 128 + 8, service("user32.dll", "DefWindowProcW"));
        memory.write<Va>(text + 128 + 64, text);
        system(c, "user32.dll", "RegisterClassW", {text + 128});
        const auto device = system(c, "user32.dll", "CreateWindowExW", {8, text, text, 0x90000000, 0, 0, w, h, 0, 0, 0, 0});
        d.device_window = device;
        d.own_window = true;
        if (flags & SetFocus) {
            if (!window) return no_window;
            d.focus = window;
        }
        window = device;
    }

    const bool was = d.level & Exclusive, is = flags & Exclusive;
    if (was && (!is || d.window != window)) {
        // Version 1 leaves the display mode alone here. The others restore it
        // while the window, perhaps a new one, still covers the screen.
        const bool restore = !is && d.mode_changed && !d.old_level;
        if (d.window != window || !restore) leave_exclusive(c, d);
        if (restore) {
            if (auto* self = find(draws, block); self && self->window != window && !self->own_window) {
                self->window = window;
                if (window) hook(c, window);
            }
            restore_mode(c, d);
            leave_exclusive(c, d);
        }
    }
    auto* self = find(draws, block);
    if (!self) return ok;
    if (face == Draw1) self->old_level = true;
    if (is && !was) ++generation;
    if (flags & Normal) self->focus = 0;
    self->level = flags;
    self->level_set = true;
    if (!self->own_window) self->window = window;
    if (is) {
        if (!(flags & NoWindowChanges)) hook(c, window);
        cover_screen(c, *self, true);
        if (!was) system(c, "user32.dll", "SetForegroundWindow", {self->focus ? self->focus : window});
        // Covering the screen activates the window, whose procedure may set
        // another level. The outer call completes last, so its level counts.
        if (auto* now = find(draws, block); now && !now->dead && now->level != flags) {
            now->level = flags;
            if (!now->own_window) now->window = window;
            if (!(flags & NoWindowChanges)) hook(c, window);
        }
    }
    return ok;
}

namespace {
constexpr Dword mode_depths[] = {8, 16, 24, 32};
} // namespace

Va Runtime::Impl::enumerate_modes(Call& c, unsigned face) {
    const auto flags = Dword(c.arg(1));
    const auto filter = c.arg(2), context = c.arg(3), callback = c.arg(4);
    if (!callback) return invalid_params;
    const Dword size = face >= Draw4 ? sizeof(SurfaceDesc) : old_desc_size;
    SurfaceDesc wanted{};
    if (filter) memory.read(filter, &wanted, size);
    Scratch out(host.vm, sizeof(SurfaceDesc));
    // Ascending sizes, as display drivers list them.
    for (auto mode = std::rbegin(desktop::Display::modes); mode != std::rend(desktop::Display::modes); ++mode)
        for (const auto bits : mode_depths) {
            SurfaceDesc d{};
            d.size = size;
            d.flags = HasHeight | HasWidth | HasPitch | HasFormat | HasRefresh;
            d.width = Dword(mode->right);
            d.height = Dword(mode->bottom);
            d.format = rgb_format(bits);
            d.pitch = Dword(row_bytes(d.format, d.width));
            d.mip_maps = flags & 1 ? 60 : 0;   // DDEDM_REFRESHRATES
            if ((wanted.flags & HasWidth) && wanted.width != d.width) continue;
            if ((wanted.flags & HasHeight) && wanted.height != d.height) continue;
            if ((wanted.flags & HasFormat) && wanted.format.bits != bits) continue;
            if ((wanted.flags & HasRefresh) && wanted.mip_maps && wanted.mip_maps != 60) continue;
            memory.write(out, &d, size);
            if (Dword(guest(c, callback, {out, context})) != enumerate_more) return ok;
        }
    return ok;
}

// ---- Surfaces ----------------------------------------------------------

void Runtime::Impl::touched(Surface& s) {
    s.storage.target_old = s.storage.texture_old = true;
    s.storage.depth_fills.clear();
}

void Runtime::Impl::recolored(Surface& s) {
    if (const auto texture = std::exchange(s.storage.texture, 0)) core("Release", texture);
}

const Colors* Runtime::Impl::colors(const Surface& s, Colors& out) {
    if (!(s.format.flags & indexed)) return nullptr;
    const auto* p = s.palette ? find(palettes, s.palette) : nullptr;
    if (!p && !s.palette && s.root != s.block)
        if (const auto* root = find(surfaces, s.root); root && root->palette) p = find(palettes, root->palette);
    // Palettized surfaces without a palette show the colors of the screen.
    if (!p)
        if (const auto d = draws.find(s.draw); d != draws.end())
            if (const auto* primary = find(surfaces, d->second.primary)) p = find(palettes, primary->palette);
    if (!p) return nullptr;
    for (std::size_t i = 0; i < 256; ++i) {
        const auto e = p->entries[i];
        out[i] = (e & 255) << 16 | (e & 0xff00) | (e >> 16 & 255);
    }
    return &out;
}

bool Runtime::Impl::is_lost(Call& c, Surface& s) {
    if ((s.caps[0] & SystemMemory) || (s.caps[1] & (TextureManage | D3DTextureManage))) return false;
    // The program can also change the display mode through USER32.
    if ((s.caps[0] & Primary) && display_size(c) != std::pair(s.width, s.height)) s.lost = true;
    return s.lost || s.generation != generation;
}

void Runtime::Impl::write_desc(const Surface& s, SurfaceDesc& d, Dword size) const {
    d = {};
    d.size = size;
    d.flags = HasCaps | HasHeight | HasWidth | HasFormat;
    d.height = s.height;
    d.width = s.width;
    d.pitch = s.pitch;
    if (block_format(s.format)) {
        d.flags |= HasLinearSize;
        d.pitch = s.storage.user ? ~0u : Dword(surface_bytes(s));
    } else d.flags |= HasPitch;
    if (!s.chain.empty() && s.root == s.block) {
        d.flags |= HasBackBuffers;
        d.back_buffers = Dword(s.chain.size() - 1);
    }
    if (s.mip_maps) {
        d.flags |= HasMipMaps;
        d.mip_maps = s.mip_maps;
    }
    for (unsigned i = 0; i < 4; ++i) if (s.keys[i]) {
        d.flags |= key_flags[i];
        d.keys[i] = *s.keys[i];
    }
    d.format = s.format;
    d.caps = s.caps;
    // The first structure gives the depth of a z-buffer in a field of its own.
    if ((s.caps[0] & DepthBuffer) && size == old_desc_size) {
        d.flags = (d.flags & ~HasFormat) | HasDepthBits;
        d.mip_maps = s.format.bits;
    }
}

Surface& Runtime::Impl::make_surface(DirectDraw& d, unsigned face, const SurfaceDesc& desc) {
    const auto faces = tables(*this, "Surface", surface_names, surface_counts);
    std::array<Va,6> all;
    std::copy(faces.begin(), faces.end(), all.begin());
    all[Gamma] = vtable("Gamma0", gamma_names);
    auto& s = create(surfaces, all);
    s.root = s.block;
    s.draw = d.block;
    s.draw_face = face;
    // The interface numbering of the two families differs by IDirectDraw3.
    constexpr unsigned made[] = {Surface1, Surface1, Surface1, Surface4, Surface7};
    s.references[made[face]] = 1;
    s.caps = desc.caps;
    s.width = desc.width;
    s.height = desc.height;
    s.format = desc.format;
    s.format.size = 32;
    s.generation = generation;
    const bool system_memory = s.caps[0] & SystemMemory;
    const auto row = row_bytes(s.format, s.width);
    s.pitch = Dword(system_memory ? (row + 3) & ~std::size_t{3} : (row + 7) & ~std::size_t{7});
    if (block_format(s.format)) s.pitch = Dword(row);
    if (desc.flags & HasMemory) {
        s.storage.memory = desc.memory;
        s.storage.user = true;
        if (!block_format(s.format)) s.pitch = desc.pitch;
    }
    return s;
}

// The levels follow each other like those of the Direct3D 9 core, because
// some programs write all of them through the address of the first.
void Runtime::Impl::place(Va first) {
    std::size_t total = 0;
    const auto levels = [&](auto&& use) {
        for (auto at = first; at; at = surface(at).next_level) if (auto& s = surface(at); !s.storage.user) use(s);
    };
    levels([&](Surface& s) { total += surface_bytes(s); });
    if (!total) return;
    auto at = host.vm.allocate(total, true);
    if (!at) {
        const auto root = surface(first).root;
        if (auto& d = need(draws, surface(root).draw); d.primary == root) d.primary = 0;
        for (const auto child : surface(root).children) surfaces.erase(child);
        surfaces.erase(root);
        throw Failure{no_memory};
    }
    const std::shared_ptr<void> block(nullptr, [this, at](void*) { host.vm.release(at); });
    levels([&](Surface& s) {
        s.storage.memory = at;
        s.storage.block = block;
        at += surface_bytes(s);
    });
}

namespace {

// The first DDSCAPS problem of a new surface.
Dword check_caps(const SurfaceDesc& d, const DirectDraw& draw, unsigned face) {
    const auto caps = d.caps[0], caps2 = d.caps[1];
    const Dword managed = caps2 & (TextureManage | D3DTextureManage);
    // Version 1 lets programs build flip chains from separate surfaces.
    if (caps & (BackBuffer | FrontBuffer))
        if (face != Draw1 || (caps & Flip) || ((caps & Primary) && (caps & BackBuffer))) return invalid_caps;
    if (caps & Visible) return invalid_caps;
    if ((caps & VideoMemory) && (caps & SystemMemory) && !draw.ex) return invalid_caps;
    if ((caps & (LocalMemory | NonLocalMemory)) && !(caps & VideoMemory)) return invalid_caps;
    if ((caps & LocalMemory) && (caps & NonLocalMemory)) return invalid_caps;
    if ((caps & WriteOnly) && !((caps & TextureCaps) && managed)) return invalid_caps;
    if ((caps & AllocOnLoad) && !(caps & TextureCaps)) return invalid_caps;
    if (caps & Overlay) return no_overlay;
    if (managed && (!(caps & TextureCaps) || (caps & (VideoMemory | SystemMemory)))) return invalid_caps;
    if ((caps & Primary) && (caps & (TextureCaps | OffscreenPlain | DepthBuffer))) return invalid_caps;
    if ((caps & MipMap) && !(caps & TextureCaps)) return invalid_caps;
    if ((caps & MipMap) && !(caps & Complex) && (d.flags & HasMipMaps)) return invalid_caps;
    const bool counted = (d.flags & HasBackBuffers) && d.back_buffers;
    if ((caps2 & CubeFaces) && !(caps2 & CubeMap)) return invalid_caps;
    if (caps2 & CubeMap) {
        if (!(caps2 & CubeFaces)) return invalid_params;
        if (!(caps & TextureCaps) || !(caps & Complex)) return invalid_caps;
        if (d.flags & HasBackBuffers) return d.back_buffers ? invalid_params : invalid_caps;
        if (caps & Flip) return invalid_caps;
    } else if ((caps & Flip) || (d.flags & HasBackBuffers)) {
        if (!(caps & Flip) || !(caps & Complex) || !counted) return invalid_caps;
        if ((caps & Primary) && !(draw.level & Exclusive)) return no_exclusive_mode;
    } else if ((caps & Complex) && !(caps & MipMap)) return invalid_caps;
    if (d.flags & HasMemory) {
        if (!(caps & SystemMemory)) return invalid_caps;
        if (face < Draw4) return invalid_params;
        if (caps & Complex) return invalid_caps;
        if (!d.memory) return invalid_params;
        if (block_format(d.format)) {
            if ((d.flags & HasPitch) || !(d.flags & HasLinearSize) || d.pitch < row_bytes(d.format, d.width) * rows(d.format, d.height))
                return invalid_params;
        } else if ((d.pitch & 3) || !(d.flags & HasPitch) || d.pitch < row_bytes(d.format, d.width)) return invalid_params;
    }
    return ok;
}

bool supported_format(const PixelFormat& f) {
    if (f.flags & FourCC) return block_format(f) || f.fourcc == yuy2 || f.fourcc == uyvy || f.fourcc == yv12;
    if (f.flags & ZBuffer) return f.bits == 16 || f.bits == 24 || f.bits == 32;
    if (f.flags & indexed)
        return f.bits == (f.flags & Indexed8 ? 8u : f.flags & Indexed4 ? 4u : f.flags & Indexed2 ? 2u : 1u);
    if (f.flags & (Luminance | AlphaOnly | BumpDuDv)) return f.bits == 8 || f.bits == 16 || f.bits == 32;
    if (!(f.flags & Rgb)) return false;
    const auto mask = f.red | f.green | f.blue;
    return (f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32) && f.red && f.green && f.blue &&
           (f.bits == 32 || !(mask >> f.bits)) && !(f.red & f.green) && !(f.green & f.blue) && !(f.red & f.blue);
}

} // namespace

Va Runtime::Impl::create_surface(Call& c, DirectDraw& d, unsigned face, Va desc, Va out) {
    if (!d.level_set) return no_cooperative_level;
    if (!desc || !out) return invalid_params;
    const auto block = d.block;
    SurfaceDesc in{};
    memory.read(desc, &in, face >= Draw4 ? sizeof in : old_desc_size);
    if (face < Draw4) in.caps[1] = in.caps[2] = in.caps[3] = in.stage = 0;
    if (in.size != (face >= Draw4 ? sizeof in : old_desc_size)) return invalid_params;
    memory.write(out, Va{});
    const auto [screen_w, screen_h] = display_size(c);
    auto& draw = need(draws, block);
    const bool primary = in.caps[0] & Primary;
    if (primary) {
        if (in.flags & (HasWidth | HasHeight | HasFormat)) return invalid_params;
        if (draw.primary) return primary_exists;
        in.width = screen_w;
        in.height = screen_h;
        in.format = rgb_format(depth);
    } else {
        if (!(in.flags & HasWidth) || !(in.flags & HasHeight) || !in.width || !in.height) return invalid_params;
        if (in.caps[0] & DepthBuffer) {
            if (in.flags & HasFormat) {
                if (!(in.format.flags & ZBuffer)) return invalid_pixel_format;
            } else if (in.flags & HasDepthBits) {
                const auto bits = in.mip_maps;
                in.format = {32, ZBuffer, 0, bits, 0, bits >= 32 ? ~0u : (1u << bits) - 1, 0, 0};
            } else return invalid_params;
        } else if (!(in.flags & HasFormat) || !in.format.flags) in.format = rgb_format(depth);
        if (!supported_format(in.format)) return invalid_pixel_format;
        if (block_format(in.format) && ((in.width | in.height) & 3)) return invalid_params;
        if ((in.caps[0] & TextureCaps) && (in.format.flags & FourCC) && !block_format(in.format)) return invalid_pixel_format;
    }
    if (const auto r = check_caps(in, draw, face); r != ok) return r;
    for (unsigned i = 0; i < 4; ++i)
        if ((in.flags & key_flags[i]) && in.keys[i].low != in.keys[i].high) return no_color_key_range;

    // Fill in what the program left to the driver.
    auto& caps = in.caps[0];
    if (primary) caps |= Visible;
    const bool managed = in.caps[1] & (TextureManage | D3DTextureManage);
    if (managed) caps |= SystemMemory;
    else if (!(caps & SystemMemory)) caps |= VideoMemory | (caps & NonLocalMemory ? 0 : LocalMemory);
    Dword levels = 0;
    if (caps & TextureCaps) {
        const auto full = Dword(std::bit_width(face == Draw7 ? std::max(in.width, in.height) : std::min(in.width, in.height)));
        if (in.flags & HasMipMaps) {
            if (!in.mip_maps || in.mip_maps > full) return invalid_params;
            levels = in.mip_maps;
        } else levels = !(caps & MipMap) ? 0 : caps & Complex ? full : 1;
        if (levels && (caps & MipMap) == 0) levels = levels > 1 ? levels : 0;
    }
    const Dword back_buffers = caps & Flip ? in.back_buffers : 0;

    auto& root = make_surface(draw, face, in);
    root.mip_maps = levels;
    root.created_flags = in.flags;
    const auto root_block = root.block;
    if (primary) {
        root.storage.gdi = true;
        draw.primary = root_block;
    }
    const auto child = [&](const SurfaceDesc& desc) -> Surface& {
        auto& s = make_surface(need(draws, block), face, desc);
        s.root = root_block;
        s.implicit = true;
        surfaces.at(root_block).children.push_back(s.block);
        return s;
    };
    if (back_buffers) {
        root.caps[0] |= FrontBuffer;
        root.chain.push_back(root_block);
        for (Dword i = 0; i < back_buffers; ++i) {
            auto next = in;
            next.caps[0] &= ~Dword(Visible | Primary);
            if (!i) next.caps[0] |= BackBuffer;
            next.flags &= ~HasMemory;
            const auto back = child(next).block;
            surfaces.at(root_block).chain.push_back(back);
            place(back);
        }
    }
    const unsigned faces = in.caps[1] & CubeMap ? 6 : 1;
    for (unsigned f = 0; f < faces; ++f) {
        const Dword face_cap = faces > 1 ? 0x400u << f : 0;
        if (faces > 1 && !(in.caps[1] & face_cap)) continue;
        auto at = in;
        at.flags &= ~HasMemory;
        if (faces > 1) at.caps[1] = (at.caps[1] & ~CubeFaces) | face_cap;
        Va previous;
        if (surfaces.at(root_block).faces.empty()) {
            previous = root_block;
            if (faces > 1) surfaces.at(root_block).caps[1] = at.caps[1];
        } else {
            auto& s = child(at);
            s.mip_maps = levels;
            previous = s.block;
        }
        surfaces.at(root_block).faces.push_back(previous);
        for (Dword l = 1; l < levels; ++l) {
            at.width = std::max<Dword>(1, in.width >> l);
            at.height = std::max<Dword>(1, in.height >> l);
            if (face == Draw7) at.caps[1] |= MipSubLevel;
            auto& s = child(at);
            s.mip_maps = levels - l;
            surfaces.at(previous).next_level = s.block;
            previous = s.block;
        }
        place(surfaces.at(root_block).faces.back());
    }
    auto& made = surfaces.at(root_block);
    if (face >= Draw4) {
        made.holds_draw = true;
        need(draws, block).add_ref(face);
    }
    for (unsigned i = 0; i < 4; ++i) if (in.flags & key_flags[i]) made.keys[i] = in.keys[i];
    const auto slot = unsigned(std::find_if(made.references.begin(), made.references.end(), [](Dword r) { return r != 0; }) -
                               made.references.begin());
    memory.write(out, root_block + slot * 8);
    return ok;
}

void Runtime::Impl::destroy_surface(Call& c, Va block) {
    auto* s = find(surfaces, block);
    if (!s) return;
    const auto children = s->children;
    for (const auto child : children) destroy_surface(c, child);
    if (s->dc) release_dc(c, *s, s->dc);
    s = find(surfaces, block);
    if (!s) return;
    if (s->palette) set_palette(c, *s, 0, Surface1);
    if (s->clipper) if (auto* p = find(clippers, s->clipper)) release_clipper(*p);
    auto attached = std::move(s->attached);
    for (const auto& a : attached)
        if (auto* other = find(surfaces, a.surface)) {
            release_surface(c, *other, a.face);
        }
    for (auto& [id, data] : s->data) if (data.object) guest(c, memory.read<Va>(memory.read<Va>(data.object) + 16), {data.object});
    release_mirrors(s->storage);
    s->storage = {};
    s->dead = true;
    if (auto* d = find(draws, s->draw)) {
        if (d->primary == block) {
            d->primary = 0;
            // The window gets to draw over what the surface showed.
            if (const auto window = d->window) system(c, "user32.dll", "InvalidateRect", {window, 0, 1});
        }
        if (s->holds_draw) release_draw(c, *d, s->draw_face);
    }
    bury(block);
}

Dword Runtime::Impl::release_surface(Call& c, Surface& s, unsigned face) {
    if (!s.references[face]) return 0;
    const auto left = --s.references[face];
    // Parts of a complex surface live as long as the whole.
    if (!s.total() && !s.implicit) destroy_surface(c, s.block);
    return left;
}

std::vector<Va> Runtime::Impl::attached(const Surface& s) const {
    std::vector<Va> out;
    if (const auto root = surfaces.find(s.root); root != surfaces.end() && !root->second.chain.empty()) {
        const auto& chain = root->second.chain;
        const auto at = std::find(chain.begin(), chain.end(), s.block);
        if (at != chain.end()) out.push_back(chain[std::size_t(at - chain.begin() + 1) % chain.size()]);
    }
    if (s.faces.size() > 1) out.insert(out.end(), s.faces.rbegin(), s.faces.rend() - 1);
    if (s.next_level) out.push_back(s.next_level);
    for (const auto& a : s.attached) out.push_back(a.surface);
    return out;
}

// ---- Presentation ------------------------------------------------------

// Shows an area of the primary surface: the whole frame of an exclusive
// program, or the changed part of the window below it.
void Runtime::Impl::show(Call& c, Va primary, Rect area) {
    auto* s = find(surfaces, primary);
    auto* d = s ? find(draws, s->draw) : nullptr;
    if (!d || area.empty()) return;
    sync_cpu(*s);
    const bool exclusive = d->level & Exclusive;
    auto window = d->device_window ? d->device_window : d->window;
    if (!exclusive)
        if (const auto* clip = s->clipper ? find(clippers, s->clipper) : nullptr; clip && clip->window) window = clip->window;
    if (!window) {
        const auto x = Dword(area.left + area.width() / 2), y = Dword(area.top + area.height() / 2);
        window = system(c, "user32.dll", "WindowFromPoint", {Va(y) << 32 | x});
        if (!window) return;
    }
    Rect client{0, 0, int(s->width), int(s->height)};
    if (!exclusive) {
        Scratch points(host.vm, 32);
        if (!system(c, "user32.dll", "GetClientRect", {window, points})) return;
        client = memory.read<Rect>(points);
        memory.write(points + 16, Va{});
        system(c, "user32.dll", "ClientToScreen", {window, points + 16});
        const auto x = memory.read<int>(points + 16), y = memory.read<int>(points + 20);
        client = {client.left + x, client.top + y, client.right + x, client.bottom + y};
        s = find(surfaces, primary);
        if (!s) return;
    }
    auto part = intersect(exclusive ? client : area, {0, 0, int(s->width), int(s->height)});
    part = intersect(part, client);
    if (part.empty()) return;
    std::vector<std::byte> bytes(std::size_t(s->pitch) * unsigned(part.height()));
    memory.read(s->storage.memory + std::size_t(s->pitch) * unsigned(part.top), bytes.data(), bytes.size());
    Colors table;
    const Image image{bytes, s->pitch, s->format, s->width, unsigned(part.height()), colors(*s, table)};
    std::vector<Dword> frame(std::size_t(part.width()) * unsigned(part.height()));
    if ((s->format.flags & indexed) && !image.colors) std::fill(frame.begin(), frame.end(), 0xff000000);
    else to_bgra(image, {part.left, 0, part.right, part.height()}, frame.data());
    if (s->ramp && exclusive)
        for (auto& pixel : frame)
            pixel = 0xff000000 | Dword((*s->ramp)[pixel >> 16 & 255] >> 8) << 16 |
                    Dword((*s->ramp)[256 + (pixel >> 8 & 255)] >> 8) << 8 | Dword((*s->ramp)[512 + (pixel & 255)] >> 8);
    if (part == client) {
        auto w = unsigned(part.width()), h = unsigned(part.height());
        if (host.present(window, w, h, true, std::as_bytes(std::span(frame)))) {
            ++host.stats.presents;
            return;
        }
    }
    // Part of a window: draw through GDI, which clips to what is visible.
    Scratch dib(host.vm, 40 + frame.size() * 4);
    memory.write(dib, std::array<Dword,10>{40, Dword(part.width()), Dword(-part.height()), 0x200001, 0, 0, 0, 0, 0, 0});
    memory.write(dib + 40, frame.data(), frame.size() * 4);
    const auto dc = system(c, "user32.dll", "GetDC", {window});
    if (!dc) return;
    const auto w = Dword(part.width()), h = Dword(part.height());
    system(c, "gdi32.dll", "SetDIBitsToDevice", {dc, Va(part.left - client.left), Va(part.top - client.top), w, h, 0, 0, 0, h,
                                                 dib + 40, dib, 0});
    system(c, "user32.dll", "ReleaseDC", {window, dc});
    ++host.stats.presents;
}

// ---- Locking and blitting ----------------------------------------------

Va Runtime::Impl::lock(Call& c, Surface& s) {
    const auto area = c.arg(1), out = c.arg(2);
    const auto flags = Dword(c.arg(3));
    if (!out) return invalid_params;
    const auto size = memory.read<Dword>(out);
    // Objects made by version 7 check the arguments only of driver surfaces.
    const bool loose = s.draw_face == Draw7 && (s.caps[0] & TextureCaps) && !(s.caps[0] & VideoMemory);
    if (size != old_desc_size && size != sizeof(SurfaceDesc) && !loose) return invalid_params;
    const Dword bytes = size >= sizeof(SurfaceDesc) ? sizeof(SurfaceDesc) : old_desc_size;
    if (is_lost(c, s)) return surface_lost;
    const Rect whole{0, 0, int(s.width), int(s.height)};
    Rect r = whole;
    if (area) {
        r = memory.read<Rect>(area);
        if (!loose && (r.left > r.right || r.top > r.bottom || r.left < 0 || r.top < 0 || r.right > whole.right || r.bottom > whole.bottom)) {
            memory.write(out + offsetof(SurfaceDesc, memory), Va{});
            return invalid_params;
        }
    }
    if (s.dc && !s.shares_dc()) return surface_busy;
    for (const auto& held : s.locks)
        if (held == r || held == whole || r == whole || !intersect(held, r).empty()) return surface_busy;
    sync_cpu(s);
    s.locks.push_back(r);
    s.lock_read_only = flags & 0x10;
    SurfaceDesc d;
    write_desc(s, d, bytes);
    d.size = size;
    const bool blocks = block_format(s.format);
    d.memory = s.storage.memory + (blocks ? std::size_t(r.top / 4) * s.pitch : std::size_t(r.top) * s.pitch) + row_bytes(s.format, unsigned(r.left));
    memory.write(out, &d, bytes);
    return ok;
}

Va Runtime::Impl::unlock(Call& c, Surface& s, unsigned face) {
    if (s.locks.empty()) return not_locked;
    // Version 7 and 4 name the rectangle, the others the address.
    Rect r{0, 0, int(s.width), int(s.height)};
    if (s.locks.size() == 1) r = s.locks[0], s.locks.clear();
    else {
        const auto which = c.arg(1);
        auto it = std::find_if(s.locks.begin(), s.locks.end(), [&](const Rect& held) {
            if (!which) return held == r;
            if (face >= Surface4) return held == memory.read<Rect>(which);
            return s.storage.memory + std::size_t(held.top) * s.pitch + row_bytes(s.format, unsigned(held.left)) == which;
        });
        if (it == s.locks.end()) return not_locked;
        r = *it;
        s.locks.erase(it);
    }
    if (s.lock_read_only) return ok;
    touched(s);
    // The program may have written the lower levels too.
    for (auto at = s.next_level; at; at = surface(at).next_level)
        if (auto& level = surface(at); !level.storage.target_newer) touched(level);
    if (s.caps[0] & Primary) show(c, s.block, r);
    return ok;
}

std::vector<Rect> Runtime::Impl::clip_list(Call& c, Clipper& clipper) {
    if (!clipper.window) {
        if (!clipper.has_list) throw Failure{no_clip_list};
        return clipper.list;
    }
    Scratch r(host.vm, 32);
    const auto window = clipper.window;
    if (!system(c, "user32.dll", "GetClientRect", {window, r})) throw Failure{fail};
    system(c, "user32.dll", "ClientToScreen", {window, r + 16});
    const auto client = memory.read<Rect>(r);
    const auto x = memory.read<int>(r + 16), y = memory.read<int>(r + 20);
    return {{client.left + x, client.top + y, client.right + x, client.bottom + y}};
}

Va Runtime::Impl::copy(Call& c, Surface& target, Rect to, Surface* source, Rect from, const std::vector<Rect>& clips,
                       const Transfer& options, std::optional<Dword> color) {
    const bool encoded = target.format.flags & FourCC;
    // Only the rows involved are copied out of guest memory and back.
    const Rect whole{0, 0, int(target.width), int(target.height)};
    if (color && clips.size() == 1 && intersect(to, clips[0]) == whole) target.storage.target_newer = false;
    sync_cpu(target);
    if (source) sync_cpu(*source);
    auto touch = encoded ? whole : intersect(to, whole);
    if (touch.empty()) return ok;
    auto load = [&](const Surface& s, Rect rows_of, std::vector<std::byte>& bytes, Colors& table, bool preserve = true) {
        const bool all = s.format.flags & FourCC;
        bytes.resize(all ? surface_bytes(s) : std::size_t(s.pitch) * unsigned(rows_of.height()));
        if (preserve) memory.read(s.storage.memory + (all ? 0 : std::size_t(s.pitch) * unsigned(rows_of.top)), bytes.data(), bytes.size());
        return Image{bytes, s.pitch, s.format, s.width, all ? s.height : unsigned(rows_of.height()), colors(s, table)};
    };
    auto shift = [](Rect r, int y) { return Rect{r.left, r.top + y, r.right, r.bottom + y}; };
    std::vector<std::byte> target_bytes, source_bytes;
    Colors target_colors, source_colors;
    // Skip the destination read only when every byte of every staged row
    // will be replaced. Keyed, packed and padded rows need their old bytes.
    const auto bits = target.format.bits;
    const bool overwrite = !encoded && clips.size() == 1 && intersect(touch, clips[0]) == touch &&
        !touch.left && touch.right == whole.right && (bits == 8 || bits == 16 || bits == 24 || bits == 32) &&
        target.pitch == row_bytes(target.format, target.width) &&
        (color || (!from.empty() && !options.target_key && !options.source_key));
    // A validated, nonoverlapping flat source can be copied straight
    // through Memory::write. Keep staging for aliases, keys and conversion.
    if (overwrite && source && !color && !options.mirror_x && !options.mirror_y &&
        from.width() == to.width() && from.height() == to.height() && to == touch && from.left == 0 &&
        source->pitch == target.pitch && same_layout(source->format, target.format) &&
        !(bits == 32 && (target.format.flags & AlphaPixels) && !(source->format.flags & AlphaPixels))) {
        const auto src = source->storage.memory + std::size_t(target.pitch) * unsigned(from.top);
        const auto dst = target.storage.memory + std::size_t(target.pitch) * unsigned(touch.top);
        const auto size = std::size_t(target.pitch) * unsigned(touch.height());
        if (std::max(src, dst) - std::min(src, dst) >= size) {
            if (auto bytes = graphics::flat_bytes(memory, src, size); !bytes.empty()) {
                memory.write(dst, bytes.data(), bytes.size());
                touched(target);
                if (target.caps[0] & Primary) show(c, target.block, touch);
                return ok;
            }
        }
    }
    const auto image = load(target, touch, target_bytes, target_colors, !overwrite);
    const int up = encoded ? 0 : -touch.top;
    Image input;
    int source_up = 0;
    if (source) {
        input = load(*source, from, source_bytes, source_colors);
        source_up = source->format.flags & FourCC ? 0 : -from.top;
        if ((source->format.flags & indexed) && !input.colors && !same_layout(source->format, target.format)) return no_palette;
    }
    Rect changed{0, 0, 0, 0};
    for (const auto& clip : clips) {
        const auto part = intersect(intersect(to, clip), whole);
        if (part.empty()) continue;
        if (color) fill(image, shift(part, up), *color);
        else if (!transfer(image, shift(to, up), input, shift(from, source_up), shift(part, up), options)) return unsupported;
        changed = changed.empty() ? part : Rect{std::min(changed.left, part.left), std::min(changed.top, part.top),
                                                std::max(changed.right, part.right), std::max(changed.bottom, part.bottom)};
    }
    if (changed.empty()) return ok;
    memory.write(target.storage.memory + (encoded ? 0 : std::size_t(target.pitch) * unsigned(touch.top)), target_bytes.data(), target_bytes.size());
    if (color && (target.caps[0] & DepthBuffer)) {
        // Every frame starts with one of these; the GPU repeats it.
        auto& m = target.storage;
        for (const auto& clip : clips) {
            const auto part = intersect(intersect(to, clip), whole);
            if (part.empty()) continue;
            if (part == whole) {
                m.depth_fills.clear();
                m.target_old = false;
            }
            m.depth_fills.emplace_back(part, *color);
        }
        m.texture_old = true;
    } else touched(target);
    if (target.caps[0] & Primary) show(c, target.block, changed);
    return ok;
}

namespace {

// Surfaces of two DirectDraw objects can be combined only in system memory
// and without converting pixels.
bool other_owner(const Surface& a, const Surface& b) {
    return a.draw && b.draw && a.draw != b.draw &&
           !((a.caps[0] & b.caps[0] & SystemMemory) && same_layout(a.format, b.format));
}

} // namespace

Va Runtime::Impl::blt(Call& c, Surface& s, unsigned face) {
    const auto to_at = c.arg(1), source_at = c.arg(2), from_at = c.arg(3), fx_at = c.arg(5);
    const auto flags = Dword(c.arg(4));
    BltFx fx{};
    if (fx_at) {
        memory.read(fx_at, &fx, sizeof fx);
        if (fx.size != sizeof fx) return invalid_params;
    }
    if ((flags & (ColorFill | DepthFill | Effects | Rop | KeySourceOverride | KeyTargetOverride)) && !fx_at) return invalid_params;
    if (flags & Rotate) return error(290); // DDERR_NOROTATIONHW
    auto* source = source_at ? find(surfaces, source_at) : nullptr;
    if (source_at && !source) return invalid_params;
    if (is_lost(c, s) || (source && is_lost(c, *source))) return surface_lost;
    if (source && other_owner(s, *source)) return unsupported;

    Transfer options;
    std::optional<Dword> color;
    const bool depth_target = s.caps[0] & DepthBuffer;
    if (flags & (ColorFill | DepthFill)) {
        if (source || (flags & Rop)) return invalid_params;
        if (block_format(s.format)) return flags & ColorFill ? unsupported : invalid_params;
        if (depth_target ? flags & ColorFill : !(flags & ColorFill)) return invalid_params;
        color = fx.fill;
    } else if (flags & Rop) {
        constexpr Dword source_copy = 0xcc0020, blackness = 0x42, whiteness = 0xff0062;
        if (fx.rop == blackness || fx.rop == whiteness) {
            if (s.format.flags & FourCC) return no_raster_op;
            color = fx.rop == whiteness ? ~0u : 0;
        } else if (fx.rop != source_copy) return no_raster_op;
    }
    if (!color && !source) return invalid_params;
    const Rect whole{0, 0, int(s.width), int(s.height)};
    const auto to = to_at ? memory.read<Rect>(to_at) : whole;
    if (to.empty()) return invalid_rect;
    Rect from{};
    if (source) {
        from = from_at ? memory.read<Rect>(from_at) : Rect{0, 0, int(source->width), int(source->height)};
        if (from.empty() || from.left < 0 || from.top < 0 || from.right > int(source->width) || from.bottom > int(source->height))
            return invalid_rect;
        if (color) source = nullptr;       // the raster operation ignores it
    }
    if (source) {
        const bool source_depth = source->caps[0] & DepthBuffer;
        if (source_depth != depth_target) return invalid_pixel_format;
        if (flags & KeySource) {
            if (flags & KeySourceOverride) return invalid_params;
            if (!source->keys[3]) return invalid_params;
            options.source_key = source->keys[3];
        } else if (flags & KeySourceOverride) options.source_key = fx.source_key;
        if (flags & KeyTarget) {
            if (flags & KeyTargetOverride) return invalid_params;
            // Versions before 4 look for the key in the source surface.
            const auto& key = (face >= Surface4 || !source->keys[1] ? s : *source).keys[1];
            if (!key) return invalid_params;
            options.target_key = key;
        } else if (flags & KeyTargetOverride) options.target_key = fx.target_key;
        if (flags & Effects) {
            if (fx.effects & 0xf0) return error(290);
            options.mirror_x = fx.effects & 2;
            options.mirror_y = fx.effects & 4;
        }
    }
    std::vector<Rect> clips{whole};
    if (s.clipper) {
        if (auto* clipper = find(clippers, s.clipper)) clips = clip_list(c, *clipper);
    } else if (to.left < 0 || to.top < 0 || to.right > whole.right || to.bottom > whole.bottom) return invalid_rect;
    return copy(c, s, to, source, from, clips, options, color);
}

Va Runtime::Impl::blt_fast(Call& c, Surface& s) {
    const int x = int(Dword(c.arg(1))), y = int(Dword(c.arg(2)));
    const auto from_at = c.arg(4);
    const auto flags = Dword(c.arg(5));
    auto* source = find(surfaces, c.arg(3));
    if (!source) return invalid_params;
    if (s.clipper) return bltfast_cannot_clip;
    if (is_lost(c, s) || is_lost(c, *source)) return surface_lost;
    if (other_owner(s, *source)) return unsupported;
    const auto from = from_at ? memory.read<Rect>(from_at) : Rect{0, 0, int(source->width), int(source->height)};
    if (from.empty() || from.left < 0 || from.top < 0 || from.right > int(source->width) || from.bottom > int(source->height))
        return invalid_rect;
    const Rect to{x, y, x + from.width(), y + from.height()}, whole{0, 0, int(s.width), int(s.height)};
    if (x < 0 || y < 0 || to.right > whole.right || to.bottom > whole.bottom) return invalid_rect;
    if ((source->caps[0] ^ s.caps[0]) & DepthBuffer) return invalid_pixel_format;
    Transfer options;
    if (flags & 1) {                       // DDBLTFAST_SRCCOLORKEY
        if (!source->keys[3]) return invalid_params;
        options.source_key = source->keys[3];
    }
    if (flags & 2) {                       // DDBLTFAST_DESTCOLORKEY
        if (!s.keys[1]) return invalid_params;
        options.target_key = s.keys[1];
    }
    return copy(c, s, to, source, from, {whole}, options, {});
}

Va Runtime::Impl::flip(Call& c, Surface& s, Va target, Dword) {
    auto order = s.chain;
    if (order.empty()) {
        // A chain the program built from separate surfaces.
        order.push_back(s.block);
        for (std::size_t i = 0; i < order.size(); ++i) {
            auto add = [&](Va other) {
                if ((surface(other).caps[0] & (Primary | FrontBuffer | BackBuffer)) && std::find(order.begin(), order.end(), other) == order.end())
                    order.push_back(other);
            };
            for (const auto& a : surface(order[i]).attached) add(a.surface);
            for (const auto& [address, other] : surfaces)
                for (const auto& a : other.attached) if (!other.dead && a.surface == order[i]) add(address);
        }
    }
    if (!(s.caps[0] & (FrontBuffer | Primary)) || order.size() < 2) return not_flippable;
    if (is_lost(c, s)) return surface_lost;
    const auto* d = find(draws, s.draw);
    if ((s.caps[0] & Primary) && !(d && (d->level & Exclusive))) return no_exclusive_mode;
    if (target) {
        const auto* other = find(surfaces, target);
        if (!other || other->block == s.block || std::find(order.begin(), order.end(), other->block) == order.end()) return not_flippable;
        order = {s.block, other->block};
    }
    // The contents move forward; the surfaces themselves stay in place.
    for (std::size_t i = 1; i < order.size(); ++i) std::swap(surface(order[i - 1]).storage, surface(order[i]).storage);
    if (s.caps[0] & Primary) {
        const auto block = s.block;
        {
            // One frame per refresh, as programs rely on.
            static std::chrono::steady_clock::time_point last;
            const auto now = std::chrono::steady_clock::now(), next = last + refresh();
            last = std::max(now, next);
            Unlocked unlocked(host.mutex);
            if (now < next) std::this_thread::sleep_until(next);
        }
        if (find(surfaces, block)) show(c, block, {0, 0, 16384, 16384});
    }
    return ok;
}

// ---- Device contexts ---------------------------------------------------

Va Runtime::Impl::get_dc(Call& c, Surface& s, Va out) {
    if (!out) return invalid_params;
    if (s.dc && s.shares_dc()) { memory.write(out, s.dc); return ok; }
    if (s.dc) return dc_exists;
    if (is_lost(c, s)) { memory.write(out, Va{}); return surface_lost; }
    const auto& f = s.format;
    if ((f.flags & (FourCC | ZBuffer | Luminance | AlphaOnly | BumpDuDv)) || f.bits < 8 || (f.bits == 8 && !(f.flags & Indexed8))) {
        memory.write(out, Va{});
        return cannot_create_dc;
    }
    sync_cpu(s);
    const auto block = s.block;
    // BITMAPINFO of a top-down bitmap with this surface's layout. GDI has no
    // 16-bit bitmaps, so those surfaces are drawn on in 32 bits.
    const Dword bits_per_pixel = f.bits == 16 ? 32 : f.bits;
    Scratch info(host.vm, 40 + 1024 + 8);
    memory.write(info, std::array<Dword,10>{40, s.width, Dword(-int(s.height)), 1 | bits_per_pixel << 16, 0, 0, 0, 0, 0, 0});
    if (f.flags & Indexed8) {
        Colors table{};
        if (!colors(s, table))
            for (Dword i = 0; i < 256; ++i) table[i] = i * 0x10101;
        memory.write(info + 40, table);
    }
    const auto dc = system(c, "gdi32.dll", "CreateCompatibleDC", {0});
    const auto bitmap = system(c, "gdi32.dll", "CreateDIBSection", {dc, info, 0, info + 1064, 0, 0});
    const auto bits = memory.read<Va>(info + 1064);
    if (!dc || !bitmap || !bits) {
        memory.write(out, Va{});
        return cannot_create_dc;
    }
    const auto old = system(c, "gdi32.dll", "SelectObject", {dc, bitmap});
    auto& self = surface(block);
    self.dc = dc;
    self.bitmap = bitmap;
    self.old_bitmap = old;
    self.bits = bits;
    const auto stride = (std::size_t(self.width) * bits_per_pixel / 8 + 3) & ~std::size_t{3};
    std::vector<std::byte> row(self.pitch);
    self.dc_before.resize(stride * self.height);
    for (Dword y = 0; y < self.height; ++y) {
        const auto out = self.dc_before.data() + y * stride;
        memory.read(self.storage.memory + std::size_t(y) * self.pitch, row.data(), row.size());
        if (bits_per_pixel == self.format.bits) std::memcpy(out, row.data(), row_bytes(self.format, self.width));
        else {
            const Rect line{0, 0, int(self.width), 1};
            transfer({{out, stride}, stride, rgb_format(32), self.width, 1}, line, {row, self.pitch, self.format, self.width, 1}, line, line, {});
        }
    }
    memory.write(bits, self.dc_before.data(), self.dc_before.size());
    if (self.shares_dc()) {
        self.storage.block.reset();
        self.storage.memory = bits;
        self.storage.user = true;
        self.pitch = Dword(stride);
    }
    memory.write(out, dc);
    return ok;
}

Va Runtime::Impl::release_dc(Call& c, Surface& s, Va dc) {
    if (!s.dc || s.dc != dc) return no_dc;
    if (s.shares_dc() && s.total()) return ok;
    const auto block = s.block, bitmap = s.bitmap, old = s.old_bitmap;
    system(c, "gdi32.dll", "GdiFlush", {});
    auto& self = surface(block);
    const bool wide = self.format.bits == 16;
    const auto stride = (std::size_t(self.width) * (wide ? 32 : self.format.bits) / 8 + 3) & ~std::size_t{3};
    const auto used = wide ? stride : row_bytes(self.format, self.width);
    std::vector<std::byte> row(self.pitch);
    std::vector<std::byte> after(stride * self.height);
    memory.read(self.bits, after.data(), after.size());
    int top = int(self.height), bottom = 0;
    for (Dword y = 0; y < self.height; ++y) {
        if (!std::memcmp(after.data() + y * stride, self.dc_before.data() + y * stride, used)) continue;
        const auto address = self.storage.memory + std::size_t(y) * self.pitch;
        const auto now = after.data() + y * stride, before = self.dc_before.data() + y * stride;
        if (wide) {
            // Only the pixels GDI changed go through the conversion back.
            memory.read(address, row.data(), row.size());
            for (int x = 0; x < int(self.width); ++x) {
                if (!std::memcmp(now + x * 4, before + x * 4, 4)) continue;
                const Rect pixel{x, 0, x + 1, 1};
                transfer({row, self.pitch, self.format, self.width, 1}, pixel, {{now, stride}, stride, rgb_format(32), self.width, 1}, pixel, pixel, {});
            }
            memory.write(address, row.data(), row.size());
        } else memory.write(address, now, used);
        top = std::min(top, int(y));
        bottom = int(y) + 1;
    }
    self.dc = self.bitmap = self.old_bitmap = self.bits = 0;
    if (self.dc_before.capacity() > (1u << 20)) std::vector<std::byte>().swap(self.dc_before);
    else self.dc_before.clear();
    system(c, "gdi32.dll", "SelectObject", {dc, old});
    system(c, "gdi32.dll", "DeleteDC", {dc});
    system(c, "gdi32.dll", "DeleteObject", {bitmap});
    if (auto* still = find(surfaces, block); still && top < bottom) {
        touched(*still);
        if (still->caps[0] & Primary) show(c, block, {0, top, int(still->width), bottom});
    }
    return ok;
}

// ---- Surface methods ---------------------------------------------------

Va Runtime::Impl::restore(Call& c, Surface& s) {
    if (s.implicit) return error(588);     // DDERR_IMPLICITLYCREATED
    if (!is_lost(c, s)) return ok;
    const auto block = s.block;
    if (s.caps[0] & Primary) {
        const auto [w, h] = display_size(c);
        auto& self = surface(block);
        if (w != self.width || h != self.height || depth != self.format.bits) return wrong_mode;
    }
    auto& self = surface(block);
    self.generation = generation;
    self.lost = false;
    for (const auto child : self.children) {
        auto& s = surface(child);
        s.generation = generation;
        s.lost = false;
    }
    return ok;
}

Va Runtime::Impl::set_palette(Call& c, Surface& s, Va palette, unsigned face) {
    auto* p = palette ? find(palettes, palette) : nullptr;
    if (palette && !p) return invalid_params;
    if (s.caps[1] & MipSubLevel) return not_on_sublevel;
    if (p && (p->caps & AlphaEntries) && !(s.caps[0] & TextureCaps)) return invalid_surface_type;
    if (p && !(s.format.flags & indexed)) return face >= Surface4 ? invalid_surface_type : invalid_pixel_format;
    const auto block = s.block;
    const auto old = s.palette;
    if (p) {
        ++p->references[0];
        if (s.caps[0] & Primary) {
            p->caps |= OnPrimary;
            p->primary = block;
        }
    }
    s.palette = p ? p->block : 0;
    if (old)
        if (auto* q = find(palettes, old)) {
            if (q->primary == block && q != p) {
                q->primary = 0;
                q->caps &= ~Dword(OnPrimary);
            }
            release_palette(c, *q);
        }
    recolored(s);
    if (p && (s.caps[0] & Primary)) show(c, block, {0, 0, int(s.width), int(s.height)});
    return ok;
}

namespace {
// Whether `have` offers every capability in `want`.
bool offers(const std::array<Dword,4>& have, const std::array<Dword,4>& want) {
    for (unsigned i = 0; i < 2; ++i) if ((have[i] & want[i]) != want[i]) return false;
    return true;
}
} // namespace

Va Runtime::Impl::private_data(Name op, Surface& s, Call& c) {
    if (!c.arg(1)) return invalid_params;
    const auto id = memory.read<Guid>(c.arg(1));
    const auto block = s.block;
    auto drop = [&](const Guid& id) {
        auto it = surface(block).data.find(id);
        if (it == surface(block).data.end()) return false;
        const auto object = it->second.object;
        surface(block).data.erase(it);
        if (object) guest(c, memory.read<Va>(memory.read<Va>(object) + 16), {object});
        return true;
    };
    if (op == "FreePrivateData") return drop(id) ? ok : not_found;
    if (op == "SetPrivateData") {
        const auto data = c.arg(2);
        const auto size = Dword(c.arg(3)), flags = Dword(c.arg(4));
        if (!data) return invalid_params;
        PrivateData entry;
        entry.flags = flags;
        if (flags & 1) {                   // DDSPD_IUNKNOWNPOINTER
            if (size != 8) return invalid_params;
            entry.object = data;
            guest(c, memory.read<Va>(memory.read<Va>(data) + 8), {data});
            entry.bytes.resize(8);
            std::memcpy(entry.bytes.data(), &data, 8);
        } else {
            entry.bytes.resize(size);
            memory.read(data, entry.bytes.data(), size);
        }
        drop(id);
        surface(block).data[id] = std::move(entry);
        return ok;
    }
    const auto it = s.data.find(id);
    if (it == s.data.end()) return not_found;
    const auto size = c.arg(3);
    if (!size) return invalid_params;
    const auto have = memory.read<Dword>(size);
    const auto need = Dword(it->second.bytes.size());
    if (have >= need && !c.arg(2)) return invalid_params;
    memory.write(size, need);
    if (have < need) return more_data;
    memory.write(c.arg(2), it->second.bytes.data(), need);
    return ok;
}

Va Runtime::Impl::surface_method(Name op, Call& c) {
    unsigned face{};
    auto& s = need(surfaces, c.arg(0), &face);
    const auto a = c.arg(1), b = c.arg(2);
    if (op == "AddRef") return ++s.references[face];
    if (op == "Release") return release_surface(c, s, face);
    if (op == "QueryInterface") {
        if (!b) return invalid_params;
        memory.write(b, Va{});
        if (!a) return invalid_params;
        const auto id = memory.read<Guid>(a);
        unsigned wanted = Surface1;
        if (id != unknown_id) {
            const auto it = std::find(std::begin(surface_ids), std::end(surface_ids), id);
            if (it == std::end(surface_ids)) return no_interface;
            wanted = unsigned(it - std::begin(surface_ids));
        }
        ++s.references[wanted];
        memory.write(b, s.block + wanted * 8);
        return ok;
    }
    if (op == "Lock") return lock(c, s);
    if (op == "Unlock") return unlock(c, s, face);
    if (op == "Blt") return blt(c, s, face);
    if (op == "BltFast") return blt_fast(c, s);
    if (op == "Flip") return flip(c, s, a, Dword(b));
    if (op == "GetDC") return get_dc(c, s, a);
    if (op == "ReleaseDC") return release_dc(c, s, a);
    if (op == "IsLost") return is_lost(c, s) ? surface_lost : ok;
    if (op == "Restore") return restore(c, s);
    if (op == "GetBltStatus" || op == "GetFlipStatus") return a == 1 || a == 2 ? ok : invalid_params;
    if (op == "GetSurfaceDesc") {
        if (!a) return invalid_params;
        const Dword size = face >= Surface4 ? sizeof(SurfaceDesc) : old_desc_size;
        if (memory.read<Dword>(a) != size) return invalid_params;
        SurfaceDesc d;
        write_desc(s, d, size);
        if ((s.caps[0] & Primary) && s.format.bits != depth) d.format = rgb_format(depth);
        memory.write(a, &d, size);
        return ok;
    }
    if (op == "GetCaps") {
        if (!a) return invalid_params;
        memory.write(a, s.caps.data(), face >= Surface4 ? 16 : 4);
        return ok;
    }
    if (op == "GetPixelFormat") {
        if (!a || memory.read<Dword>(a) != sizeof(PixelFormat)) return invalid_params;
        memory.write(a, s.format);
        return ok;
    }
    if (op == "GetAttachedSurface") {
        if (!b) return invalid_params;
        memory.write(b, Va{});
        if (!a) return invalid_params;
        if (is_lost(c, s)) return surface_lost;
        std::array<Dword,4> want{};
        memory.read(a, want.data(), face >= Surface4 ? 16 : 4);
        for (const auto address : attached(s)) {
            auto& other = surface(address);
            if (!offers(other.caps, want)) continue;
            ++other.references[face];
            memory.write(b, other.block + face * 8);
            return ok;
        }
        return not_found;
    }
    if (op == "EnumAttachedSurfaces") {
        if (!b) return invalid_params;
        Scratch desc(host.vm, sizeof(SurfaceDesc));
        const Dword size = face >= Surface4 ? sizeof(SurfaceDesc) : old_desc_size;
        const auto self = s.block;
        for (const auto address : attached(s)) {
            auto* other = find(surfaces, address);
            if (!other || address == self) continue;
            ++other->references[face];
            SurfaceDesc d;
            write_desc(*other, d, size);
            memory.write(desc, &d, size);
            if (Dword(guest(c, b, {address + face * 8, desc, a})) != enumerate_more) break;
        }
        return ok;
    }
    if (op == "AddAttachedSurface") {
        unsigned other_face{};
        auto* other = a ? find(surfaces, a, &other_face) : nullptr;
        if (!other || other == &s) return cannot_attach;
        const auto holds = [](const Surface& a, const Surface& b) {
            return std::find_if(a.attached.begin(), a.attached.end(), [&](const auto& x) { return x.surface == b.block; });
        };
        if (const auto it = holds(s, *other); it != s.attached.end()) return it->face == other_face ? already_attached : cannot_attach;
        if (holds(*other, s) != other->attached.end()) return already_attached;
        const bool depth = other->caps[0] & DepthBuffer;
        if (other->width != s.width || other->height != s.height || (s.caps[0] & DepthBuffer)) return cannot_attach;
        // Before version 7 any two plain surfaces of one size can be attached.
        if (!depth && (face >= Surface7 || ((s.caps[0] | other->caps[0]) & TextureCaps))) return cannot_attach;
        s.attached.push_back({other->block, other_face});
        ++other->references[other_face];
        return ok;
    }
    if (op == "DeleteAttachedSurface") {
        unsigned other_face{};
        if (Dword(a)) return invalid_params;
        if (!b) {
            auto all = std::move(s.attached);
            s.attached.clear();
            for (const auto& item : all) if (auto* other = find(surfaces, item.surface)) {
                release_surface(c, *other, item.face);
            }
            return ok;
        }
        auto* other = find(surfaces, b, &other_face);
        if (!other) return cannot_detach;
        const auto it = std::find_if(s.attached.begin(), s.attached.end(), [&](const auto& item) {
            return item.surface == other->block && item.face == other_face;
        });
        if (it == s.attached.end()) {
            const bool reversed = std::any_of(other->attached.begin(), other->attached.end(), [&](const auto& x) { return x.surface == s.block; });
            return reversed || (other->implicit && other->root == s.root) ? cannot_detach : not_attached;
        }
        s.attached.erase(it);
        release_surface(c, *other, other_face);
        return ok;
    }
    if (op == "GetClipper") {
        if (!a) return invalid_params;
        memory.write(a, Va{});
        auto* clipper = find(clippers, s.clipper);
        if (!clipper) return no_clipper;
        ++clipper->references[0];
        memory.write(a, clipper->block);
        return ok;
    }
    if (op == "SetClipper") {
        auto* clipper = a ? find(clippers, a) : nullptr;
        if (a && !clipper) return invalid_params;
        const auto old = s.clipper;
        if (!clipper && !old) return no_clipper;
        if (clipper) ++clipper->references[0];
        s.clipper = clipper ? clipper->block : 0;
        if (old) if (auto* p = find(clippers, old)) release_clipper(*p);
        return ok;
    }
    if (op == "GetPalette") {
        if (!a) return invalid_params;
        memory.write(a, Va{});
        auto* p = find(palettes, s.palette);
        if (!p) return no_palette;
        ++p->references[0];
        memory.write(a, p->block);
        return ok;
    }
    if (op == "SetPalette") return set_palette(c, s, a, face);
    if (op == "GetColorKey" || op == "SetColorKey") {
        const auto flags = Dword(a);
        const auto kind = flags & ~1u;     // DDCKEY_COLORSPACE
        const int index = kind == 4 ? 0 : kind == 2 ? 1 : kind == 16 ? 2 : kind == 8 ? 3 : -1;
        if (index < 0) return invalid_params;
        if (op == "GetColorKey") {
            if (!b) return invalid_params;
            if (!s.keys[unsigned(index)]) return no_color_key;
            memory.write(b, *s.keys[unsigned(index)]);
            return ok;
        }
        if (s.caps[1] & MipSubLevel) return not_on_sublevel;
        if (!b) s.keys[unsigned(index)].reset();
        else {
            auto key = memory.read<KeyRange>(b);
            if (!(flags & 1)) key.high = key.low;
            if (key.low != key.high) return no_color_key_range;
            s.keys[unsigned(index)] = key;
        }
        return ok;
    }
    if (op == "GetDDInterface") {
        if (!a) return invalid_params;
        auto* d = find(draws, s.draw);
        if (!d) return invalid_object;
        d->add_ref(s.draw_face);
        memory.write(a, d->block + s.draw_face * 8);
        return ok;
    }
    if (op == "SetSurfaceDesc") {
        if (!a) return invalid_params;
        const Dword size = face >= Surface4 ? sizeof(SurfaceDesc) : old_desc_size;
        SurfaceDesc d{};
        memory.read(a, &d, size);
        if (d.size != size) return invalid_params;
        const bool managed = s.caps[1] & (TextureManage | D3DTextureManage);
        if (!(s.caps[0] & SystemMemory) || managed || (s.caps[0] & Primary)) return invalid_surface_type;
        constexpr Dword allowed = HasMemory | HasPitch | HasWidth | HasHeight | HasFormat | HasCaps;
        if (Dword(b) || !(d.flags & HasMemory) || !d.memory || (d.flags & ~allowed)) return invalid_params;
        if ((d.flags & HasCaps) && d.caps[0]) return invalid_caps;
        if (bool(d.flags & HasPitch) != bool(d.flags & HasWidth)) return invalid_params;
        if ((d.flags & HasWidth) && (!d.width || int(d.pitch) <= 0 || (d.pitch & 3))) return invalid_params;
        if ((d.flags & HasHeight) && !d.height) return invalid_params;
        if ((d.flags & HasFormat) && !supported_format(d.format)) return invalid_pixel_format;
        if (d.flags & HasWidth) { s.width = d.width; s.pitch = d.pitch; }
        if (d.flags & HasHeight) s.height = d.height;
        if (d.flags & HasFormat) s.format = d.format;
        s.storage.block.reset();
        s.storage.memory = d.memory;
        s.storage.user = true;
        release_mirrors(s.storage);
        touched(s);
        return ok;
    }
    if (op.ends_with("PrivateData")) return private_data(op, s, c);
    if (op == "GetUniquenessValue") {
        if (!a) return invalid_params;
        memory.write(a, s.unique);
        return ok;
    }
    if (op == "ChangeUniquenessValue") { ++s.unique; return ok; }
    const bool managed = s.caps[1] & (TextureManage | D3DTextureManage);
    if (op == "SetPriority" || op == "GetPriority") {
        if (!(s.caps[0] & TextureCaps)) return invalid_object;
        if (!managed || s.implicit) return invalid_params;
        if (op.front() == 'S') { s.priority = Dword(a); return ok; }
        if (!a) return invalid_params;
        memory.write(a, s.priority);
        return ok;
    }
    if (op == "SetLOD" || op == "GetLOD") {
        if (!managed || s.implicit) return invalid_object;
        if (op.front() == 'S') { s.lod = Dword(a); recolored(s); return ok; }
        if (!a) return invalid_params;
        memory.write(a, s.lod);
        return ok;
    }
    if (op == "PageLock" || op == "PageUnlock") return ok;
    if (op == "Initialize") return already_initialized;
    if (op == "EnumOverlayZOrders") return ok;
    if (op == "GetOverlayPosition" || op == "SetOverlayPosition" || op == "UpdateOverlay" || op == "UpdateOverlayZOrder") return not_overlay;
    return unsupported;                    // BltBatch, AddOverlayDirtyRect, UpdateOverlayDisplay
}

Va Runtime::Impl::gamma_method(Name op, Call& c) {
    auto& s = need(surfaces, c.arg(0));
    if (op == "QueryInterface" || op == "AddRef" || op == "Release") return surface_method(op, c);
    if (!c.arg(2) || Dword(c.arg(1)) > 1) return invalid_params;
    if (!(s.caps[0] & Primary)) return invalid_surface_type;
    if (op == "GetGammaRamp") {
        if (s.ramp) memory.write(c.arg(2), *s.ramp);
        else {
            Surface::GammaRamp ramp;
            for (unsigned i = 0; i < ramp.size(); ++i) ramp[i] = std::uint16_t((i & 255) * 257);
            memory.write(c.arg(2), ramp);
        }
        return ok;
    }
    const auto ramp = memory.read<Surface::GammaRamp>(c.arg(2));
    if (!s.ramp) s.ramp = std::make_unique<Surface::GammaRamp>();
    *s.ramp = ramp;
    return ok;
}

// ---- Palettes and clippers ---------------------------------------------

Dword Runtime::Impl::release_palette(Call& c, Palette& p) {
    if (!p.references[0]) return 0;
    if (const auto left = --p.references[0]) return left;
    const auto block = p.block, draw = p.draw;
    const auto face = p.draw_face;
    if (auto* s = p.primary ? find(surfaces, p.primary) : nullptr; s && s->palette == block) s->palette = 0;
    p.dead = true;
    if (face >= Draw4) if (auto* d = find(draws, draw)) release_draw(c, *d, face);
    bury(block);
    return 0;
}

static void read_palette(Memory& memory, Va address, std::span<Dword> entries, bool indices) {
    if (entries.empty()) return;
    if (indices) {
        std::array<std::uint8_t,256> bytes;
        memory.read(address, bytes.data(), entries.size());
        std::copy_n(bytes.begin(), entries.size(), entries.begin());
    } else memory.read(address, entries.data(), entries.size_bytes());
}

Va Runtime::Impl::palette_method(Name op, Call& c) {
    auto& p = need(palettes, c.arg(0));
    if (op == "AddRef") return ++p.references[0];
    if (op == "Release") return release_palette(c, p);
    if (op == "QueryInterface") {
        if (!c.arg(2) || !c.arg(1)) return invalid_params;
        const auto id = memory.read<Guid>(c.arg(1));
        const bool known = id == unknown_id || id == palette_id;
        memory.write(c.arg(2), known ? p.block : 0);
        if (known) ++p.references[0];
        return known ? ok : no_interface;
    }
    if (op == "GetCaps") {
        if (!c.arg(1)) return invalid_params;
        memory.write(c.arg(1), p.caps);
        return ok;
    }
    if (op == "Initialize") return already_initialized;
    const auto start = Dword(c.arg(2)), count = Dword(c.arg(3));
    const auto entries = c.arg(4);
    if (!entries || Dword(c.arg(1)) || start > 256 || count > 256 - start) return invalid_params;
    const bool indices = p.caps & Entries8;
    if (op == "GetEntries") {
        if (!count) return ok;
        if (indices) {
            std::array<std::uint8_t,256> bytes;
            for (Dword i = 0; i < count; ++i) bytes[i] = std::uint8_t(p.entries[start + i]);
            memory.write(entries, bytes.data(), count);
        } else memory.write(entries, p.entries.data() + start, count * sizeof(Dword));
        return ok;
    }
    read_palette(memory, entries, std::span(p.entries).subspan(start, count), indices);
    p.fix_ends();
    const auto block = p.block;
    for (auto& [address, s] : surfaces) if (s.palette == block && !s.dead) recolored(s);
    if (auto* s = p.primary ? find(surfaces, p.primary) : nullptr; s && !is_lost(c, *s))
        show(c, p.primary, {0, 0, int(s->width), int(s->height)});
    return ok;
}

Va Runtime::Impl::create_clipper(Va draw, Va out) {
    auto& p = create(clippers, std::array<Va,1>{vtable("Clipper0", clipper_names)});
    p.references[0] = 1;
    p.draw = draw;
    memory.write(out, p.block);
    return ok;
}

Dword Runtime::Impl::release_clipper(Clipper& p) {
    if (!p.references[0]) return 0;
    if (const auto left = --p.references[0]) return left;
    p.dead = true;
    bury(p.block);
    return 0;
}

Va Runtime::Impl::clipper_method(Name op, Call& c) {
    auto& p = need(clippers, c.arg(0));
    const auto a = c.arg(1), b = c.arg(2);
    if (op == "AddRef") return ++p.references[0];
    if (op == "Release") return release_clipper(p);
    if (op == "QueryInterface") {
        if (!a || !b) return invalid_params;
        const auto id = memory.read<Guid>(a);
        const bool known = id == unknown_id || id == clipper_id;
        memory.write(b, known ? p.block : 0);
        if (known) ++p.references[0];
        return known ? ok : no_interface;
    }
    if (op == "GetHWnd") {
        if (!a) return invalid_params;
        memory.write(a, p.window);
        return ok;
    }
    if (op == "SetHWnd") {
        if (Dword(a)) return invalid_params;
        if (b && !system(c, "user32.dll", "IsWindow", {b})) return 0x80070578; // ERROR_INVALID_WINDOW_HANDLE
        need(clippers, c.arg(0)).window = b;
        return ok;
    }
    if (op == "IsClipListChanged") {
        if (!a) return invalid_params;
        memory.write<Dword>(a, 0);
        return ok;
    }
    if (op == "Initialize") return already_initialized;
    if (op == "SetClipList") {
        if (p.window) return clipper_uses_window;
        p.list.clear();
        p.has_list = a;
        if (!a) return ok;
        const auto count = memory.read<Dword>(a + 8);
        if (count > 1u << 20) return error(110); // DDERR_INVALIDCLIPLIST
        std::vector<Rect> list(count);
        if (count) memory.read(a + 32, list.data(), count * sizeof(Rect));
        p.list = std::move(list);
        return ok;
    }
    // GetClipList(LPRECT area, LPRGNDATA list, LPDWORD size)
    const auto size = c.arg(3);
    if (!size) return invalid_params;
    auto list = clip_list(c, p);
    if (a) {
        const auto area = memory.read<Rect>(a);
        for (auto& r : list) r = intersect(r, area);
        std::erase_if(list, [](const Rect& r) { return r.empty(); });
    }
    const auto bytes = Dword(32 + list.size() * 16);
    const auto have = memory.read<Dword>(size);
    memory.write(size, bytes);
    if (!b) return ok;
    if (have < bytes) return region_too_small;
    Rect bound{};
    for (const auto& r : list)
        bound = bound.empty() ? r : Rect{std::min(bound.left, r.left), std::min(bound.top, r.top),
                                         std::max(bound.right, r.right), std::max(bound.bottom, r.bottom)};
    memory.write(b, std::array<Dword,4>{32, 1, Dword(list.size()), Dword(list.size() * 16)});
    memory.write(b + 16, bound);
    if (!list.empty()) memory.write(b + 32, list.data(), list.size() * sizeof(Rect));
    return ok;
}

// ---- DirectDraw methods ------------------------------------------------

Va Runtime::Impl::write_caps(Va out, bool emulation) {
    // DDCAPS, dword by dword.
    std::array<Dword,95> d{};
    const auto size = memory.read<Dword>(out);
    if (size < 4 || size > sizeof d) return invalid_params;
    // 3D, BLT, BLTSTRETCH, GDI, PALETTE, READSCANLINE, ZBLTS, COLORKEY, ALPHA,
    // BLTCOLORFILL, BLTDEPTHFILL, CANCLIP, CANBLTSYSMEM and so on.
    constexpr Dword blt = 0x1 | 0x40 | 0x200 | 0x400 | 0x8000 | 0x10000 | 0x20000 | 0x400000 | 0x800000 | 0x1000000 |
                          0x4000000 | 0x10000000 | 0x20000000 | 0x80000000;
    // Source and destination color keys for blits, with ranges.
    constexpr Dword keys = 0x1 | 0x2 | 0x4 | 0x8 | 0x200 | 0x400 | 0x800 | 0x1000;
    constexpr Dword effects = 0x40 | 0x100 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000; // mirroring and stretching
    d[0] = size;
    d[1] = blt | 0x2000;                   // DDCAPS_...
    d[2] = 0x20000 | 0x8 | 0x80000 | 0x20000000; // CANRENDERWINDOWED, CERTIFIED..., WIDESURFACES, FLIPNOVSYNC
    d[3] = keys;
    d[4] = effects;
    d[6] = 0x4 | 0x40 | 0x10;              // 8-bit palettes, primary, ALLOW256
    d[14] = 0x400 | 0x200 | 0x100;         // 16, 24 and 32 bit depth buffers
    Dword used = 0;
    for (const auto& [address, s] : surfaces)
        if (!s.dead && (s.caps[0] & VideoMemory)) used += Dword(surface_bytes(s));
    d[15] = video_memory;
    d[16] = video_memory - std::min(used, video_memory);
    d[19] = 8;                             // GetFourCCCodes
    constexpr Dword surface_caps = BackBuffer | Complex | Flip | FrontBuffer | OffscreenPlain | PaletteCaps | Primary |
                                   SystemMemory | TextureCaps | Device3D | VideoMemory | Visible | DepthBuffer | MipMap |
                                   LocalMemory;
    constexpr Dword software_caps = Flip | OffscreenPlain | PaletteCaps | Primary | TextureCaps | DepthBuffer | MipMap;
    if (emulation) d[14] = 0x400;
    d[33] = emulation ? software_caps : surface_caps;
    d[35] = 1; d[36] = 32767000;
    auto rops = [&](std::size_t at) { d[at + 6] = 0x1000; }; // SRCCOPY in bit 0xcc
    rops(25);
    for (const std::size_t at : {43, 54, 65, 80}) { // system to video, video to system, system to system, non-local
        d[at] = blt; d[at + 1] = keys; d[at + 2] = effects;
        rops(at + 3);
    }
    d[91] = d[33];
    d[92] = TextureManage | CubeMap | D3DTextureManage;
    memory.write(out, d.data(), size);
    return ok;
}

Va Runtime::Impl::enumerate_surfaces(Call& c, DirectDraw& d, unsigned face) {
    const auto flags = Dword(c.arg(1));
    const auto filter = c.arg(2), context = c.arg(3), callback = c.arg(4);
    constexpr Dword all = 1, match = 2, no_match = 4, can_create = 8, exists = 16;
    if (!callback || !(flags & (can_create | exists))) return invalid_params;
    const Dword size = face >= Draw4 ? sizeof(SurfaceDesc) : old_desc_size;
    SurfaceDesc wanted{};
    if (filter) {
        memory.read(filter, &wanted, size);
        if (wanted.size != size) return invalid_params;
    }
    const auto block = d.block;
    Scratch out(host.vm, sizeof(SurfaceDesc) + 8);
    constexpr unsigned made[] = {Surface1, Surface1, Surface1, Surface4, Surface7};
    const auto surface_face = made[face];
    if (flags & can_create) {
        if (!(flags & match) || (flags & (all | no_match)) || !filter) return invalid_params;
        std::vector<std::pair<Dword,Dword>> sizes;
        if (wanted.flags & (HasWidth | HasHeight)) sizes.emplace_back(wanted.width, wanted.height);
        else for (auto mode = std::rbegin(desktop::Display::modes); mode != std::rend(desktop::Display::modes); ++mode)
            sizes.emplace_back(Dword(mode->right), Dword(mode->bottom));
        for (const auto& [w, h] : sizes) {
            auto trial = wanted;
            trial.flags |= HasWidth | HasHeight;
            trial.width = w;
            trial.height = h;
            memory.write(out, &trial, size);
            if (create_surface(c, need(draws, block), face, out, out + sizeof(SurfaceDesc)) != ok) continue;
            const auto made_surface = memory.read<Va>(out + sizeof(SurfaceDesc));
            SurfaceDesc found;
            auto& s = surface(made_surface);
            write_desc(s, found, size);
            release_surface(c, s, surface_face);
            memory.write(out, &found, size);
            if (Dword(guest(c, callback, {0, out, context})) != enumerate_more) return ok;
        }
        return ok;
    }
    if ((flags & (all | match | no_match)) == 0 && !filter) return invalid_params;
    std::vector<Va> found;
    for (const auto& [address, s] : surfaces) {
        if (s.dead || s.draw != block) continue;
        if (flags & (match | no_match)) {
            bool same = true;
            if (wanted.flags & HasWidth) same &= wanted.width == s.width;
            if (wanted.flags & HasHeight) same &= wanted.height == s.height;
            if (wanted.flags & HasCaps) same &= offers(s.caps, wanted.caps);
            if (wanted.flags & HasFormat) same &= same_layout(wanted.format, s.format);
            if (same == bool(flags & no_match)) continue;
        }
        found.push_back(address);
    }
    for (const auto address : found) {
        auto* s = find(surfaces, address);
        if (!s) continue;
        ++s->references[surface_face];
        SurfaceDesc desc;
        write_desc(*s, desc, size);
        memory.write(out, &desc, size);
        if (Dword(guest(c, callback, {address + surface_face * 8, out, context})) != enumerate_more) break;
    }
    return ok;
}

Va Runtime::Impl::draw_method(Name op, Call& c) {
    unsigned face{};
    auto& d = need(draws, c.arg(0), &face);
    const auto block = d.block;
    const auto a = c.arg(1), b = c.arg(2);
    if (op == "QueryInterface") return query_draw(d, face, a, b);
    if (op == "AddRef") return d.add_ref(face);
    if (op == "Release") return release_draw(c, d, face);
    if (op == "Initialize") {
        if (d.initialized) return already_initialized;
        d.initialized = true;
        return ok;
    }
    if (!d.initialized) return not_initialized;
    if (op == "CreateSurface") return c.arg(3) ? Va(no_aggregation) : create_surface(c, d, face, a, b);
    if (op == "CreateClipper") {
        if (c.arg(3)) return no_aggregation;
        if (!b) return invalid_params;
        return create_clipper(block, b);
    }
    if (op == "CreatePalette") {
        const auto flags = Dword(a);
        const auto out = c.arg(3);
        if (c.arg(4)) return no_aggregation;
        if (!d.level_set) return no_cooperative_level;
        if (!b || !out) return invalid_params;
        memory.write(out, Va{});
        const Dword kind = flags & (Bit4 | Bit8 | Bit1 | Bit2);
        if (!std::has_single_bit(kind) || ((flags & Entries8) && kind == Bit8)) return invalid_params;
        auto& p = create(palettes, std::array<Va,1>{vtable("Palette0", palette_names)});
        p.references[0] = 1;
        p.draw = block;
        p.draw_face = face;
        p.caps = flags;
        const Dword count = kind == Bit8 ? 256 : kind == Bit4 ? 16 : kind == Bit2 ? 4 : 2;
        read_palette(memory, b, std::span(p.entries).first(count), flags & Entries8);
        p.fix_ends();
        if (face >= Draw4) need(draws, block).add_ref(face);
        memory.write(out, p.block);
        return ok;
    }
    if (op == "DuplicateSurface") {
        unsigned source_face{};
        auto* source = a ? find(surfaces, a, &source_face) : nullptr;
        if (!source || !b) return invalid_params;
        memory.write(b, Va{});
        if (source->caps[0] & (Primary | Complex)) return error(583); // DDERR_CANTDUPLICATE
        SurfaceDesc desc;
        write_desc(*source, desc, sizeof desc);
        desc.caps[0] &= ~Dword(LocalMemory);
        // Two surfaces over the same pixels.
        desc.flags |= HasMemory | HasPitch;
        desc.pitch = source->pitch;
        desc.memory = source->storage.memory;
        auto& copy = make_surface(d, face, desc);
        copy.caps = source->caps;
        copy.storage.block = source->storage.block;
        const auto slot = std::find(copy.references.begin(), copy.references.end(), 1u) - copy.references.begin();
        memory.write(b, copy.block + Va(slot) * 8);
        return ok;
    }
    if (op == "EnumDisplayModes") return enumerate_modes(c, face);
    if (op == "EnumSurfaces") return enumerate_surfaces(c, d, face);
    if (op == "GetCaps") {
        if (!a && !b) return invalid_params;
        for (const auto out : {a, b}) if (out) if (const auto r = write_caps(out, out == b); r != ok) return r;
        return ok;
    }
    if (op == "GetDisplayMode") {
        if (!a) return invalid_params;
        const auto size = memory.read<Dword>(a);
        if (size != old_desc_size && size != sizeof(SurfaceDesc)) return invalid_params;
        const auto [w, h] = display_size(c);
        SurfaceDesc mode{};
        mode.size = face >= Draw4 ? sizeof(SurfaceDesc) : old_desc_size;
        mode.flags = HasHeight | HasWidth | HasPitch | HasFormat | HasRefresh;
        mode.width = w;
        mode.height = h;
        mode.format = rgb_format(depth);
        mode.pitch = Dword(row_bytes(mode.format, w));
        mode.mip_maps = 60;
        memory.write(a, &mode, size);
        return ok;
    }
    if (op == "GetFourCCCodes") {
        constexpr Dword codes[] = {yuy2, uyvy, yv12, fourcc("DXT1"), fourcc("DXT2"), fourcc("DXT3"), fourcc("DXT4"), fourcc("DXT5")};
        if (!a) return invalid_params;
        const auto room = b ? memory.read<Dword>(a) : 0;
        memory.write(a, Dword(std::size(codes)));
        for (Dword i = 0; i < std::min<Dword>(room, std::size(codes)); ++i) memory.write(b + i * 4, codes[i]);
        return ok;
    }
    if (op == "GetGDISurface" || op == "FlipToGDISurface") {
        const bool get = op.front() == 'G';
        if (get && !a) return invalid_params;
        if (get) memory.write(a, Va{});
        auto* primary = find(surfaces, d.primary);
        if (!primary) return not_found;
        Va shown = primary->block;
        for (const auto link : primary->chain) if (surface(link).storage.gdi) shown = link;
        if (get) {
            constexpr unsigned made[] = {Surface1, Surface1, Surface1, Surface4, Surface7};
            ++surface(shown).references[made[face]];
            memory.write(a, shown + made[face] * 8);
            return ok;
        }
        if (primary->chain.size() < 2) return not_flippable;
        return shown == primary->block ? ok : flip(c, *primary, shown, 0);
    }
    if (op == "GetMonitorFrequency") {
        if (!a) return invalid_params;
        memory.write<Dword>(a, 60);
        return ok;
    }
    if (op == "GetScanLine" || op == "GetVerticalBlankStatus") {
        if (!a) return invalid_params;
        const auto h = display_size(c).second;
        // A virtual beam, with 45 lines of vertical blank.
        const auto now = std::chrono::steady_clock::now().time_since_epoch() % refresh();
        const auto line = Dword(now.count() * (h + 45) / refresh().count());
        if (op == "GetScanLine") {
            memory.write(a, line);
            return line >= h ? Va(error(537)) : Va(ok); // DDERR_VERTICALBLANKINPROGRESS
        }
        memory.write<Dword>(a, line >= h);
        return ok;
    }
    if (op == "WaitForVerticalBlank") {
        if (Dword(a) == 2) return unsupported; // DDWAITVB_BLOCKBEGINEVENT
        if (Dword(a) != 1 && Dword(a) != 4) return invalid_params;
        const auto now = std::chrono::steady_clock::now();
        const auto next = now + (refresh() - now.time_since_epoch() % refresh());
        Unlocked unlocked(host.mutex);
        std::this_thread::sleep_until(next);
        return ok;
    }
    if (op == "RestoreDisplayMode") {
        if (d.mode_changed) restore_mode(c, d);
        return ok;
    }
    if (op == "SetCooperativeLevel") return set_level(c, d, face, a, Dword(b));
    if (op == "SetDisplayMode") {
        if (!(d.level & Exclusive) && exclusive_owner(c, block)) return no_exclusive_mode;
        if (face != Draw1 && Dword(c.arg(4)) && Dword(c.arg(4)) != 60) return invalid_mode;
        return set_mode(c, d, Dword(a), Dword(b), Dword(c.arg(3)));
    }
    if (op == "GetAvailableVidMem") {
        if (!c.arg(2) && !c.arg(3)) return invalid_params;
        Dword used = 0;
        for (const auto& [address, s] : surfaces)
            if (!s.dead && (s.caps[0] & VideoMemory)) used += Dword(surface_bytes(s));
        if (c.arg(2)) memory.write(c.arg(2), video_memory);
        if (c.arg(3)) memory.write(c.arg(3), video_memory - std::min(used, video_memory));
        return ok;
    }
    if (op == "GetSurfaceFromDC") {
        if (!b) return face == Draw3 ? 0x80004003 : invalid_params; // E_POINTER
        memory.write(b, Va{});
        for (auto& [address, s] : surfaces) if (a && !s.dead && s.dc == a) {
            const auto slot = face >= Draw7 ? Surface7 : Surface1;
            ++s.references[slot];
            memory.write(b, address + slot * 8);
            return ok;
        }
        return not_found;
    }
    if (op == "RestoreAllSurfaces") {
        std::vector<Va> all;
        for (const auto& [address, s] : surfaces) if (!s.dead && s.draw == block && !s.implicit) all.push_back(address);
        for (const auto address : all)
            if (auto* s = find(surfaces, address)) if (const auto r = restore(c, *s); r != ok) return r;
        return ok;
    }
    if (op == "TestCooperativeLevel") return d.level_set ? ok : no_cooperative_level;
    if (op == "GetDeviceIdentifier") {
        if (!a) return invalid_params;
        std::array<char,1024> names{};
        std::snprintf(names.data(), 512, "transmute_ddraw.dll");
        std::snprintf(names.data() + 512, 512, "Transmute Metal");
        memory.write(a, names);
        memory.write(a + 1024, std::array<Dword,6>{1, 9u << 16 | 18, 0x106b, 1, 0, 0});
        memory.write(a + 1048, device_id);
        if (face == Draw7) memory.write<Dword>(a + 1064, 1);
        return ok;
    }
    if (op == "StartModeTest" || op == "EvaluateMode") return op.front() == 'S' && !a && Dword(c.arg(2)) ? invalid_params : ok;
    return ok;                             // Compact
}

// ---- Exports -----------------------------------------------------------

Va Runtime::Impl::factory_method(Name op, Call& c) {
    const auto a = c.arg(1), b = c.arg(2);
    auto& self = need(factories, c.arg(0));
    if (op == "AddRef") return ++self.references[0];
    if (op == "Release") {
        const auto left = --self.references[0];
        if (!left) {
            self.dead = true;
            bury(self.block);
        }
        return left;
    }
    if (op == "QueryInterface") {
        if (!a || !b) return invalid_params;
        const auto id = memory.read<Guid>(a);
        const bool known = id == unknown_id || id == factory_id;
        memory.write(b, known ? self.block : 0);
        self.references[0] += known;
        return known ? ok : no_interface;
    }
    if (op == "DirectDrawEnumerate") return enumerate_drivers(c, "DirectDrawEnumerateA", a, b, 0);
    // CreateDirectDraw(guid, window, level, reserved, outer, out)
    const auto out = c.arg(6);
    if (c.arg(5)) return no_aggregation;
    if (!out) return invalid_params;
    create_draw(out, Draw1, true);
    const auto made = memory.read<Va>(out);
    need(draws, made).ex = true;
    const auto r = set_level(c, need(draws, made), Draw2, b, Dword(c.arg(3)));
    if (r != ok) {
        if (auto* d = find(draws, made)) release_draw(c, *d, Draw1);
        memory.write(out, Va{});
    }
    return r;
}

Va Runtime::Impl::enumerate_drivers(Call& c, Name name, Va callback, Va context, Dword flags) {
    // Windows exports the wide versions but never implemented them.
    if (name.ends_with('W')) return unsupported;
    const bool ex = name == "DirectDrawEnumerateExA";
    if (!callback || (ex && (flags & ~7u))) return invalid_params;
    memory.read<std::uint8_t>(callback);   // faults on a bad pointer
    Scratch text(host.vm, 256);
    auto put = [&](Va at, const char* s) { memory.write(at, s, std::strlen(s) + 1); };
    put(text, "Primary Display Driver");
    put(text + 64, "display");
    // The non-Ex callbacks ignore the fifth argument.
    if (!Dword(guest(c, callback, {0, text, text + 64, context, 0}))) return ok;
    if (ex && (flags & 1)) {               // DDENUM_ATTACHEDSECONDARYDEVICES
        put(text, "Transmute Metal");
        put(text + 64, "\\\\.\\DISPLAY1");
        memory.write(text + 128, device_id);
        const auto monitor = system(c, "user32.dll", "MonitorFromPoint", {0, 1});
        guest(c, callback, {text + 128, text, text + 64, context, monitor});
    }
    return ok;
}

Va Runtime::Impl::export_call(Name name, Call& c) {
    const auto a = c.arg(0), b = c.arg(1);
    if (name == "DirectDrawCreate") {
        if (c.arg(2)) return no_aggregation;
        if (!b) return invalid_params;
        memory.write(b, Va{});
        if (a > 2 && memory.read<Guid>(a) != device_id) return error(561); // DDERR_INVALIDDIRECTDRAWGUID
        return create_draw(b, Draw1, true);
    }
    if (name == "DirectDrawCreateEx") {
        if (c.arg(3)) return no_aggregation;
        if (!b) return invalid_params;
        memory.write(b, Va{});
        if (!c.arg(2) || memory.read<Guid>(c.arg(2)) != draw_ids[Draw7]) return invalid_params;
        if (a > 2 && memory.read<Guid>(a) != device_id) return error(561);
        return create_draw(b, Draw7, true);
    }
    if (name == "DirectDrawCreateClipper") {
        if (c.arg(2)) return no_aggregation;
        if (!b || Dword(a)) return invalid_params;
        return create_clipper(0, b);
    }
    if (name.starts_with("DirectDrawEnumerate")) return enumerate_drivers(c, name, a, b, Dword(c.arg(2)));
    // GetSurfaceFromDC(dc, surface, device context)
    const auto device = c.arg(2);
    if (!b) return invalid_params;
    memory.write(b, Va{});
    if (!device) return invalid_params;
    memory.write(device, Va{});
    for (auto& [address, s] : surfaces) if (a && !s.dead && s.dc == a) {
        ++s.references[Surface1];
        memory.write(b, address);
        if (!screen_dc) screen_dc = system(c, "user32.dll", "GetDC", {0});
        memory.write(device, screen_dc);
        return ok;
    }
    return not_found;
}

// CoCreateInstance.
Va Runtime::Impl::create_instance(const Guid& id, const Guid& iid, Va out) try {
    if (id == factory_class) {
        if (iid != unknown_id && iid != factory_id) return no_interface;
        auto& f = create(factories, std::array<Va,1>{vtable("Factory0", factory_names)});
        f.references[0] = 1;
        memory.write(out, f.block);
        return ok;
    }
    if (id == clipper_class) {
        if (iid != unknown_id && iid != clipper_id) return no_interface;
        return create_clipper(0, out);
    }
    const auto face = unsigned(std::find(std::begin(draw_ids), std::end(draw_ids), iid) - std::begin(draw_ids));
    if (iid != unknown_id && (face >= D3D7 || face == Draw3)) return no_interface;
    return create_draw(out, iid == unknown_id ? unsigned(Draw1) : face, false);
} catch (const std::bad_alloc&) {
    return no_memory;
}

Va Runtime::Impl::dispatch(Name name, Call& c) {
    try {
        if (!name.starts_with("DDRAW.")) return export_call(name, c);
        name.remove_prefix(6);
        const auto dot = name.find('.');
        const auto kind = name.substr(0, dot), op = name.substr(dot + 1);
        if (kind == "Surface") return surface_method(op, c);
        if (kind == "Draw") return draw_method(op, c);
        if (kind == "Palette") return palette_method(op, c);
        if (kind == "Clipper") return clipper_method(op, c);
        if (kind == "Gamma") return gamma_method(op, c);
        if (kind == "Factory") return factory_method(op, c);
        if (kind == "Window") return window_procedure(c);
        if (kind == "Direct3D") return direct3d_method(op, c);
        if (kind == "Device") return device_method(op, c);
        if (kind == "VertexBuffer") return buffer_method(op, c);
    } catch (const Failure& failure) {
        // The counts of objects that are gone are zero.
        return name.ends_with(".AddRef") || name.ends_with(".Release") ? 0 : failure.code;
    } catch (const MemoryFault&) {
        return invalid_params;
    } catch (const std::bad_alloc&) {
        return no_memory;
    }
    return unsupported;
}

Runtime::Runtime(Host host) : impl_(std::make_unique<Impl>(std::move(host))) {}
Runtime::~Runtime() = default;

bool Runtime::exports(Name name) {
    return std::find(std::begin(export_names), std::end(export_names), name) != std::end(export_names);
}

Va Runtime::dispatch(Name name, Call& call) { return impl_->dispatch(name, call); }

std::span<const Guid> Runtime::classes() {
    static constexpr Guid all[] = {draw_class, draw7_class, clipper_class, factory_class};
    return all;
}

Va Runtime::create(const Guid& id, const Guid& iid, Va out) { return impl_->create_instance(id, iid, out); }

std::size_t Runtime::live() const {
    std::size_t n = 0;
    auto count = [&](const auto& objects) { for (const auto& [address, o] : objects) n += !o.dead; };
    count(impl_->draws);
    count(impl_->surfaces);
    count(impl_->palettes);
    count(impl_->clippers);
    count(impl_->devices);
    count(impl_->buffers);
    return n;
}

} // namespace transmute::win64::ddraw
