#pragma once

#include "win64/graphics/ddraw.hpp"
#include "win64/graphics/ddraw_pixels.hpp"
#include "win64/runtime/vm.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

// The objects shared by DirectDraw (ddraw.cpp) and Direct3D 7 (d3d7.cpp).
namespace transmute::win64::ddraw {

using d3d9::Guid;
using Name = std::string_view;

constexpr Dword error(Dword code) { return 0x88760000 | code; }
constexpr Dword ok = 0, fail = 0x80004005, unsupported = 0x80004001, invalid_params = 0x80070057,
                no_memory = 0x8007000e, no_interface = 0x80004002, no_aggregation = 0x80040110,
                not_initialized = 0x800401f0, already_initialized = error(5), cannot_attach = error(10),
                cannot_detach = error(20), invalid_caps = error(100), invalid_mode = error(120),
                invalid_object = error(130), invalid_pixel_format = error(145), invalid_rect = error(150),
                no_clip_list = error(205), no_cooperative_level = error(212), no_color_key = error(215),
                no_exclusive_mode = error(225), not_found = error(255), no_overlay = error(260),
                no_raster_op = error(280), no_color_key_range = error(220), already_attached = error(410),
                surface_busy = error(430), surface_lost = error(450), not_attached = error(460),
                primary_exists = error(564), region_too_small = error(566), clipper_uses_window = error(567),
                no_clipper = error(568), no_palette = error(572), bltfast_cannot_clip = error(574),
                exclusive_already_set = error(581), not_flippable = error(582), not_locked = error(584),
                cannot_create_dc = error(585), no_dc = error(586), wrong_mode = error(587),
                window_already_set = error(571), dc_exists = error(620), not_palettized = error(589),
                more_data = error(690), expired = error(691), invalid_surface_type = error(592),
                not_overlay = error(580), no_focus_window = error(602), no_window = error(569), not_on_sublevel = error(603);

enum Caps : Dword {
    BackBuffer = 4, Complex = 8, Flip = 0x10, FrontBuffer = 0x20, OffscreenPlain = 0x40, Overlay = 0x80,
    PaletteCaps = 0x100, Primary = 0x200, SystemMemory = 0x800, TextureCaps = 0x1000, Device3D = 0x2000,
    VideoMemory = 0x4000, Visible = 0x8000, WriteOnly = 0x10000, DepthBuffer = 0x20000, OwnDc = 0x40000,
    LiveVideo = 0x80000, HardwareCodec = 0x100000, MipMap = 0x400000, AllocOnLoad = 0x4000000,
    VideoPort = 0x8000000, LocalMemory = 0x10000000, NonLocalMemory = 0x20000000
};
enum Caps2 : Dword {
    HintDynamic = 4, HintStatic = 8, TextureManage = 0x10, CubeMap = 0x200, CubeFaces = 0xfc00,
    MipSubLevel = 0x10000, D3DTextureManage = 0x20000
};
enum DescFlags : Dword {
    HasCaps = 1, HasHeight = 2, HasWidth = 4, HasPitch = 8, HasBackBuffers = 0x20, HasDepthBits = 0x40,
    HasMemory = 0x800, HasFormat = 0x1000, HasTargetOverlayKey = 0x2000, HasTargetKey = 0x4000,
    HasSourceOverlayKey = 0x8000, HasSourceKey = 0x10000, HasMipMaps = 0x20000, HasRefresh = 0x40000,
    HasLinearSize = 0x80000, HasTextureStage = 0x100000
};

// DDSURFACEDESC2 on Win64. DDSURFACEDESC is its first 120 bytes.
struct SurfaceDesc {
    Dword size, flags, height, width, pitch, back_buffers, mip_maps, alpha_bits, reserved, pad;
    Va memory;
    KeyRange keys[4];                  // target overlay, target blt, source overlay, source blt
    PixelFormat format;
    std::array<Dword,4> caps;
    Dword stage, pad2;
};
static_assert(sizeof(SurfaceDesc) == 136 && offsetof(SurfaceDesc, memory) == 40 && offsetof(SurfaceDesc, caps) == 112);
constexpr Dword old_desc_size = 120;

// Interfaces of each object, in the order of their vtable slots.
enum DrawFace : unsigned { Draw1, Draw2, Draw3, Draw4, Draw7, D3D7, DrawFaces };
enum SurfaceFace : unsigned { Surface1, Surface2, Surface3, Surface4, Surface7, Gamma, SurfaceFaces };

// A COM object is a guest block with one vtable pointer per interface, and
// counts references separately for each, as DirectDraw does.
struct Unknown {
    Va block{};
    std::array<Dword,6> references{};
    bool dead{};                       // released, kept for late calls
    Dword total() const {
        Dword n = 0;
        for (auto r : references) n += r;
        return n;
    }
};

struct PrivateData { std::vector<std::byte> bytes; Dword flags{}; Va object{}; };

enum PaletteFlags : Dword {
    Bit4 = 1, Entries8 = 2, Bit8 = 4, OnPrimary = 0x10, Allow256 = 0x40, Bit1 = 0x100, Bit2 = 0x200, AlphaEntries = 0x400
};

struct Palette : Unknown {
    Va draw{};
    unsigned draw_face{};
    Dword caps{}, bits{8};
    std::array<Dword,256> entries{};   // PALETTEENTRY: red in the low byte
    Va primary{};                      // the primary surface showing it
    // The first and last color stay black and white unless ALLOW256 is given.
    void fix_ends() {
        if ((caps & (Bit8 | Allow256)) != Bit8) return;
        entries[0] = 0;
        entries[255] = 0xffffff;
    }
};

struct Clipper : Unknown {
    Va draw{};
    Va window{};
    bool has_list{};
    std::vector<Rect> list;
};

struct DirectDraw : Unknown {
    bool initialized{};
    bool ex{};                         // from ddrawex.dll: one count for all interfaces
    Dword level{};
    bool level_set{}, old_level{};     // SetCooperativeLevel succeeded; through version 1
    Va window{}, focus{}, device_window{};
    bool own_window{};
    Va primary{};
    bool mode_changed{};
    // IDirect3D7 shares the count of the IDirectDraw7 it belongs to.
    unsigned slot(unsigned face) const { return ex ? 0 : face == D3D7 ? Draw7 : face; }
    Dword add_ref(unsigned face) { return ++references[slot(face)]; }
};

// Pixel storage, which Flip moves between the surfaces of a chain.
struct Storage {
    Va memory{};
    std::shared_ptr<void> block; // the allocation it is in, which the levels of a mipmap share
    bool user{}, gdi{};
    // Copies in the Direct3D 9 core: a render target or depth buffer, and in
    // the first level of a texture all its levels in one core texture.
    Va target{}, texture{};
    bool target_newer{}, target_old{}, texture_old{};
    std::optional<KeyRange> texture_key; // whose texels are transparent there
    bool texture_solid{};              // and all others opaque
    std::vector<std::pair<Rect,Dword>> depth_fills; // to do in `target`, after the upload if it is old
};

struct Surface : Unknown {
    Va draw{};
    unsigned draw_face{Draw7};         // the interface that created it and holds a reference
    bool holds_draw{}, implicit{};
    std::array<Dword,4> caps{};
    Dword width{}, height{}, pitch{};
    PixelFormat format{};
    Storage storage;
    Dword created_flags{};
    // Complex surfaces: the owner, the flip chain (in the owner), the next
    // mipmap level and the other cube faces (in the first).
    Va root{};
    std::vector<Va> chain, children;
    Va next_level{};
    std::vector<Va> faces;
    Dword mip_maps{};
    struct Attachment { Va surface; unsigned face; };
    std::vector<Attachment> attached;
    Va palette{};
    Va clipper{};
    std::array<std::optional<KeyRange>,4> keys;
    std::vector<Rect> locks;
    bool lock_read_only{};
    Va dc{}, bitmap{}, old_bitmap{}, bits{};
    std::vector<std::byte> dc_before;
    Dword generation{};                // display generation it was created or restored in
    bool lost{};
    Dword priority{}, lod{}, unique{1};
    std::map<Guid, PrivateData> data;
    using GammaRamp = std::array<std::uint16_t,768>;
    std::unique_ptr<GammaRamp> ramp;
    // ddrawex.dll surfaces in both kinds of memory keep one device context,
    // which draws straight into their pixels.
    bool shares_dc() const { return (caps[0] & (SystemMemory | VideoMemory)) == (SystemMemory | VideoMemory); }
};

struct Failure { Dword code; };

// What callbacks of the Enum* methods return to see more: DDENUMRET_OK.
constexpr Dword enumerate_more = 1;

// ---- Direct3D 7 --------------------------------------------------------

// Everything a state block can hold, in the order it is sent to the core.
enum class StateKind : unsigned { Render, Stage, Texture, Transform, Material, Viewport, Clip, Light, LightOn };
struct StateKey {
    StateKind kind;
    Dword a{}, b{};
    auto operator<=>(const StateKey&) const = default;
};
using StateValue = std::array<Dword,26>; // up to a D3DLIGHT7
using StateMap = std::map<StateKey, StateValue>;

struct Device : Unknown {
    Va draw{};
    Guid id{};
    Va target{};
    StateMap state;
    std::optional<StateMap> record;
    std::map<Dword, StateMap> blocks;
    std::array<Dword,8> clip_status{};
    bool in_scene{};
};

struct VertexBuffer : Unknown {
    Va draw{};
    Dword caps{}, fvf{}, count{}, stride{};
    Va memory{};
    bool optimized{};
};

// The one core device all IDirect3DDevice7 objects take turns on.
struct Pipeline {
    Va direct3d{}, device{};
    Va current{};                      // whose state the core has
    Va target{}, depth{};
    StateValue viewport{};
    std::array<Va,8> textures{};
    Dword fvf{};
    bool keyed{};                      // the alpha test rejects color keys
};

struct Scratch {
    VirtualMemory& vm;
    Va address;
    Scratch(VirtualMemory& v, std::size_t size);
    ~Scratch();
    Scratch(const Scratch&) = delete;
    operator Va() const { return address; }
};

struct Runtime::Impl {
    Host host;
    Memory& memory;
    std::map<Va, DirectDraw> draws;
    std::map<Va, Surface> surfaces;
    std::map<Va, Palette> palettes;
    std::map<Va, Clipper> clippers;
    std::map<Va, Unknown> factories;
    std::map<Va, Device> devices;
    std::map<Va, VertexBuffer> buffers;
    Pipeline pipeline;
    Dword next_block{1};
    std::deque<Va> graveyard;
    std::map<std::string, Va> vtables, services;
    struct Hook { Va old; bool wide; };
    std::map<Va, Hook> hooks;          // windows of exclusive programs
    Va screen_dc{}, device_texts{};
    Dword depth{32};                   // bits per pixel of the display mode
    Dword generation{};                // counts display mode changes

    explicit Impl(Host h);
    ~Impl();

    Va service(Name library, Name name);   // the address of a runtime function
    // Guest calls. The lock is released, so look objects up again afterwards.
    Va guest(Call& c, Va target, std::initializer_list<Va> args);
    Va system(Call& c, Name library, Name name, std::initializer_list<Va> args);

    template<class T> static T* find(std::map<Va, T>& objects, Va self, unsigned* face = nullptr) {
        auto it = objects.upper_bound(self);
        if (it == objects.begin()) return nullptr;
        --it;
        const auto slot = (self - it->first) / 8;
        if (slot >= std::size(it->second.references) || (self & 7) || it->second.dead) return nullptr;
        if (face) *face = unsigned(slot);
        return &it->second;
    }
    template<class T> static T& need(std::map<Va, T>& objects, Va self, unsigned* face = nullptr) {
        auto* o = find(objects, self, face);
        if (!o) throw Failure{invalid_params};
        return *o;
    }
    Va vtable(const std::string& name, std::span<const Name> methods);
    template<class T> T& create(std::map<Va, T>& objects, std::span<const Va> tables);
    void bury(Va block);

    // Surfaces.
    Surface& surface(Va self) { return need(surfaces, self); }
    std::size_t surface_bytes(const Surface& s) const { return s.pitch * rows(s.format, s.height); }
    void sync_cpu(Surface& s);         // brings the guest copy up to date
    void touched(Surface& s);          // the guest copy changed
    void recolored(Surface& s);        // or only its palette
    const Colors* colors(const Surface& s, Colors& out);
    bool is_lost(Call& c, Surface& s);
    std::vector<Va> attached(const Surface& s) const;
    void show(Call& c, Va primary, Rect area);
    void write_desc(const Surface& s, SurfaceDesc& d, Dword size) const;

    Va dispatch(Name name, Call& c);
    Va draw_method(Name op, Call& c);
    Va surface_method(Name op, Call& c);
    Va palette_method(Name op, Call& c);
    Va clipper_method(Name op, Call& c);
    Va gamma_method(Name op, Call& c);
    Va factory_method(Name op, Call& c);
    Va export_call(Name name, Call& c);

    Va create_instance(const Guid& id, const Guid& iid, Va out);
    Va enumerate_drivers(Call& c, Name name, Va callback, Va context, Dword flags);
    Va create_clipper(Va draw, Va out);
    Va create_draw(Va out, unsigned face, bool initialized);
    Va release_draw(Call& c, DirectDraw& d, unsigned face);
    Va query_draw(DirectDraw& d, unsigned face, Va iid, Va out);
    Va create_surface(Call& c, DirectDraw& d, unsigned face, Va desc, Va out);
    Surface& make_surface(DirectDraw& d, unsigned face, const SurfaceDesc& desc);
    void place(Va first);              // gives a surface and its lower levels their memory
    void destroy_surface(Call& c, Va block);
    Dword release_surface(Call& c, Surface& s, unsigned face);
    Va set_level(Call& c, DirectDraw& d, unsigned face, Va window, Dword flags);
    Va set_mode(Call& c, DirectDraw& d, Dword width, Dword height, Dword bits);
    void restore_mode(Call& c, DirectDraw& d);
    void cover_screen(Call& c, DirectDraw& d, bool enter);
    DirectDraw* exclusive_owner(Call& c, Va except);
    void hook(Call& c, Va window);
    void leave_exclusive(Call& c, DirectDraw& d);
    Va window_procedure(Call& c);
    std::pair<Dword,Dword> display_size(Call& c);
    Va enumerate_modes(Call& c, unsigned face);
    Va enumerate_surfaces(Call& c, DirectDraw& d, unsigned face);
    Va write_caps(Va out, bool emulation);
    Va lock(Call& c, Surface& s);
    Va unlock(Call& c, Surface& s, unsigned face);
    Va blt(Call& c, Surface& s, unsigned face);
    Va blt_fast(Call& c, Surface& s);
    Va copy(Call& c, Surface& target, Rect to, Surface* source, Rect from, const std::vector<Rect>& clips,
            const Transfer& options, std::optional<Dword> color);
    Va flip(Call& c, Surface& s, Va target, Dword flags);
    Va get_dc(Call& c, Surface& s, Va out);
    Va release_dc(Call& c, Surface& s, Va dc);
    Va restore(Call& c, Surface& s);
    Va set_palette(Call& c, Surface& s, Va palette, unsigned face);
    Dword release_palette(Call& c, Palette& p);
    Dword release_clipper(Clipper& p);
    std::vector<Rect> clip_list(Call& c, Clipper& clipper);

    // Direct3D 7, in d3d7.cpp.
    template<class... T> Va core(Name method, T... values) {
        return host.core().invoke(method, d3d9::Args{Va(values)...});
    }
    Va direct3d_vtable();
    Va direct3d_method(Name op, Call& c);
    Va device_method(Name op, Call& c);
    Va buffer_method(Name op, Call& c);
    Va create_device(DirectDraw& d, Va id, Va target, Va out);
    void release_device(Call& c, Device& d);
    void release_mirrors(Storage& s);
    Va target_mirror(Surface& s);
    Va texture_mirror(Surface& s, const std::optional<KeyRange>& key, bool solid);
    void set_state(Call& c, Device& d, const StateKey& key, const StateValue& value);
    void forward(const StateKey& key, const StateValue& value);
    void activate(Device& d);
    bool prepare(Device& d);
    void drew_depth(Device& d);
    Va draw(Device& d, Dword type, Dword fvf, Va vertices, Dword count, Va indices, Dword index_count, bool indexed);
    Va draw_strided(Device& d, Call& c, bool indexed);
    Va clear(Device& d, Call& c);
    Va load(Call& c);
    Va process_vertices(Call& c, bool strided);
    Va private_data(Name op, Surface& s, Call& c);
};

template<class T> T& Runtime::Impl::create(std::map<Va, T>& objects, std::span<const Va> faces) {
    const auto block = host.vm.allocate(8 * std::size(T{}.references), true);
    if (!block) throw std::bad_alloc();
    for (std::size_t i = 0; i < faces.size(); ++i) memory.write(block + i * 8, faces[i]);
    auto& o = objects[block];
    o.block = block;
    return o;
}

} // namespace transmute::win64::ddraw
