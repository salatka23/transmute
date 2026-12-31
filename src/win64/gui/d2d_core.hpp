#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/dwrite.hpp"
#include "win64/gui/gui.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/runtime/vm.hpp"

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "win64/gui/core_graphics.hpp"

// Shared by gui/d2d*.cpp. Direct2D objects are reference-counted native
// objects behind guest pointers; everything is drawn in software, into the
// pixels of a bitmap that may stand for a window, a DC, a WIC bitmap or a
// Direct3D surface.
namespace transmute::win64::d2d {

using Word = std::uint32_t;
using Name = std::string_view;
using offscreen::Rect;

constexpr Word invalid = 0x80070057u, bad_pointer = 0x80004003u, no_interface = 0x80004002u;
constexpr Word unimplemented = 0x80004001u, no_memory = 0x8007000eu, pixel_format = 0x88982f80u, failed = 0x80004005u;
constexpr Word wrong_state = 0x88990001u, unsupported = 0x88990003u, no_hardware = 0x8899000bu, recreate = 0x8899000cu;
constexpr Word invalid_call = 0x8899000au, wrong_factory = 0x88990012u, layer_in_use = 0x88990013u, pop_mismatch = 0x88990014u;
constexpr Word wrong_domain = 0x88990015u, unbalanced = 0x88990016u, open_clip = 0x88990017u, brush_types = 0x88990018u;
constexpr Word not_gdi = 0x8899001au, too_large = 0x8899001du, no_effect = 0x88990028u, cannot_draw = 0x88990021u;
constexpr Word invalid_target = 0x88990024u;
constexpr int max_side = 16384;
struct Failure { Word code; };
inline void require(bool condition, Word code = invalid) { if (!condition) throw Failure{code}; }

struct Guid {
    Word first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> tail;
    bool operator==(const Guid&) const = default;
};
constexpr Guid guid(Word first) { return {first, 0x12e2, 0x11dc, {0x9f, 0xed, 0, 0x11, 0x43, 0xa0, 0x55, 0xf9}}; }
constexpr Guid unknown_id{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}}, resource_id = guid(0x2cd90691);

struct Pair { float x{}, y{}; };
struct UintPair { Word x{}, y{}; bool operator==(const UintPair&) const = default; };
struct Color { float r{}, g{}, b{}, a{}; };
struct Bounds { float left{}, top{}, right{}, bottom{}; };
struct Matrix {
    float xx{1}, xy{}, yx{}, yy{1}, x{}, y{};
    bool valid() const {
        return std::isfinite(xx) && std::isfinite(xy) && std::isfinite(yx) && std::isfinite(yy) && std::isfinite(x) && std::isfinite(y);
    }
};
struct Format { Word format{}, alpha{}; bool operator==(const Format&) const = default; };
enum : Word { rgba8 = 28, a8 = 65, bgra8 = 87, bgrx8 = 88 };           // DXGI_FORMAT
enum : Word { alpha_unknown, premultiplied, straight, ignored };       // D2D1_ALPHA_MODE
enum : Word { can_target = 1, no_draw = 2, cpu_read = 4, gdi_shared = 8 }; // D2D1_BITMAP_OPTIONS
struct BrushProperties { float opacity{1}; Matrix transform; };
struct Properties { Word type{}; Format pixel; Pair dpi; Word usage{}, level{}; };
struct RoundedRect { Bounds box; float x, y; };
struct Oval { Pair center; float x, y; };
struct Stop { float at; Color color; };
static_assert(sizeof(BrushProperties) == 28 && sizeof(Properties) == 28 && sizeof(Guid) == 16);
static_assert(sizeof(Matrix) == 24 && sizeof(Color) == 16 && sizeof(RoundedRect) == 24 && sizeof(Oval) == 16 && sizeof(Stop) == 20);

inline bool finite(Pair p) { return std::isfinite(p.x) && std::isfinite(p.y); }
inline bool finite(Bounds b) { return finite(Pair{b.left, b.top}) && finite(Pair{b.right, b.bottom}); }

using Affine = CGAffineTransform;
inline Affine affine(const Matrix& m) {
    require(m.valid());
    return CGAffineTransformMake(m.xx, m.xy, m.yx, m.yy, m.x, m.y);
}
inline double determinant(const Affine& m) { return m.a * m.d - m.b * m.c; }
inline bool usable(const Affine& m) {
    for (const auto v : {m.a, m.b, m.c, m.d, m.tx, m.ty}) if (!std::isfinite(v) || std::abs(v) > 1e15) return false;
    return true;
}

using Path = std::unique_ptr<std::remove_pointer_t<CGPathRef>, decltype(&CGPathRelease)>;
inline Path own(CGPathRef p) {
    require(p != nullptr, no_memory);
    return Path(p, CGPathRelease);
}
Path moved(CGPathRef path, const Affine& by);

// ---- Objects

enum Table : unsigned {
    FactoryTable, DeviceTable, TargetTable, DcTable, WindowTable, OffscreenTable, ContextTable, InteropTable,
    BitmapTable, SolidTable, TextureTable, LinearTable, RadialTable, StopsTable, StyleTable, LayerTable,
    MeshTable, TrianglesTable, StateTable, ShapeTable, GroupTable, PathTable, TransformedTable, SinkTable,
    RealizationTable, ImageBrushTable, table_count
};

class Engine;

struct Object {
    Engine& engine;
    Va address{};
    Word refs{1};
    std::vector<Table> faces;      // one vtable pointer each, from address on

    Object(Engine& e, std::vector<Table> list) : engine(e), faces(std::move(list)) {}
    virtual ~Object() = default;
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;
    // The interface answering to an id, or -1.
    virtual int face(const Guid& id) const = 0;
    virtual Va call(Call& c, Table table, Word slot) = 0;
};

// Drops one reference; the last one destroys the object.
Word release(Object& object);

template<class T> class Ref {
    T* p_{};
public:
    Ref() = default;
    explicit Ref(T* p) : p_(p) { if (p_) ++p_->refs; }
    static Ref adopt(T* p) { Ref r; r.p_ = p; return r; }
    Ref(const Ref& o) : Ref(o.p_) {}
    Ref(Ref&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    template<class U> requires std::derived_from<U, T> Ref(Ref<U> o) : p_(o.detach()) {}
    Ref& operator=(Ref o) noexcept { std::swap(p_, o.p_); return *this; }
    ~Ref() { if (p_) release(*p_); }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    T& operator*() const { return *p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T* detach() { return std::exchange(p_, nullptr); }
};

struct Factory;

struct Resource : Object {
    Ref<Factory> factory;
    Resource(Engine& e, Ref<Factory> f, std::vector<Table> list) : Object(e, std::move(list)), factory(std::move(f)) {}
};

class Engine {
public:
    Memory& memory;
    VirtualMemory& vm;
    Gui& gui;
    DirectWrite& text;
    std::function<Va(Name)> service;
    struct Entry { Object* object; unsigned face; };
    std::unordered_map<Va, Entry> objects;
    std::array<Va, table_count> tables{};
    Va next_domain{1};
    std::uint64_t batch{};         // counts BeginDraw calls
    std::vector<Va> dropped;       // references of ours to the program's objects, to release

    Engine(Memory& m, VirtualMemory& v, Gui& g, DirectWrite& t) : memory(m), vm(v), gui(g), text(t) {}
    ~Engine();

    template<class T, class... Args> Ref<T> make(Args&&... args) {
        auto object = std::make_unique<T>(*this, std::forward<Args>(args)...);
        attach(*object);
        return Ref<T>::adopt(object.release());
    }
    template<class T> T* find(Va address) const {
        const auto it = objects.find(address);
        return it == objects.end() ? nullptr : dynamic_cast<T*>(it->second.object);
    }
    template<class T> T& get(Va address) const {
        auto* object = find<T>(address);
        require(object != nullptr);
        return *object;
    }
    template<class T> T* maybe(Va address) const { return address ? &get<T>(address) : nullptr; }
    void detach(Object& object);
    void drain(Call& c);

    // Another service for the same guest thread.
    Va user(Call& c, Name name, std::initializer_list<Va> args);
    Word create_factory(Call& c);

private:
    void attach(Object& object);
};

// Memory of the program for the length of a call.
struct Scratch {
    VirtualMemory& vm;
    Va at;
    Scratch(VirtualMemory& v, std::size_t n) : vm(v), at(v.allocate(std::max<std::size_t>(n, 16))) { require(at != 0, no_memory); }
    ~Scratch() { vm.release(at); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

// A method of a COM object that may belong to the program.
Va invoke(Call& c, Va object, unsigned slot, std::initializer_list<Va> args = {});
// A reference to such an object, released again.
class Foreign {
    Call& c_;
    Va p_;
public:
    Foreign(Call& c, Va p) : c_(c), p_(p) {}
    ~Foreign() { if (p_) invoke(c_, p_, 2); }
    Foreign(const Foreign&) = delete;
    Foreign& operator=(const Foreign&) = delete;
    Va get() const { return p_; }
    // An interface of it, or 0 with the error left in `code`.
    static Va query(Call& c, Engine& e, Va object, const Guid& id, Word& code);
};

// ---- Arguments

template<class T> T read(Call& c, unsigned i) {
    require(c.arg(i) != 0, bad_pointer);
    return c.memory.read<T>(c.arg(i));
}
template<class T> std::optional<T> maybe(Call& c, unsigned i) {
    return c.arg(i) ? std::optional(c.memory.read<T>(c.arg(i))) : std::nullopt;
}
template<class T> std::vector<T> list(Call& c, unsigned i, std::size_t count) {
    require(count <= (std::size_t(1) << 24));
    require(!count || c.arg(i), bad_pointer);
    std::vector<T> out(count);
    if (count) c.memory.read(c.arg(i), out.data(), count * sizeof(T));
    return out;
}
template<class T> void put(Call& c, unsigned i, const T& value) {
    require(c.arg(i) != 0, bad_pointer);
    c.memory.write(c.arg(i), value);
}
template<class T> Word give(Call& c, unsigned i, Ref<T> object) {
    put(c, i, object ? object->address : Va{});
    object.detach();
    return 0;
}
// COM methods returning records take the address for the result right after
// the object, however small the record is.
template<class T> Va record(Call& c, const T& value) {
    put(c, 1, value);
    return c.arg(1);
}
inline Pair point(Call& c, unsigned i) {
    const auto p = std::bit_cast<Pair>(c.arg(i));
    require(finite(p));
    return p;
}
inline float positive(Call& c, unsigned i) {
    const auto value = c.fp<float>(i);
    require(std::isfinite(value) && value >= 0);
    return value;
}
inline Affine transform(Call& c, unsigned i) { return c.arg(i) ? affine(read<Matrix>(c, i)) : CGAffineTransformIdentity; }

// ---- Geometry

enum : Word { flat_cap, square_cap, round_cap, triangle_cap };
struct StyleProperties { Word start{}, end{}, dash_cap{}, join{}; float miter{10}; Word dash{}; float offset{}; Word transform{}; };
static_assert(sizeof(StyleProperties) == 32);

struct Style final : Resource {
    StyleProperties props;
    std::vector<float> dashes;
    Style(Engine& e, Ref<Factory> f, StyleProperties p, std::vector<float> list)
        : Resource(e, std::move(f), {StyleTable}), props(p), dashes(std::move(list)) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};
Ref<Style> make_style(Call& c, Engine& e, Ref<Factory> f, bool extended);


struct Segment {
    enum Type : Word { Line, Bezier, Quadratic, Arc } type{Line};
    Word flags{};                  // D2D1_PATH_SEGMENT
    std::array<Pair, 3> points{};  // the last one used ends the segment; an arc has its end and size
    float angle{};
    Word sweep{}, large{};
    Pair end() const { return points[type == Bezier ? 2 : type == Quadratic ? 1 : 0]; }
};
struct Figure {
    Pair start;
    bool filled{true}, closed{true};
    std::vector<Segment> segments;
    bool box{};                    // a rectangle, with corners even if it is empty
};
enum class Part { Fill, Stroke };

// The outline of a stroke, to fill with the nonzero rule. Without a style it
// is solid with flat ends and mitered corners.
Path stroke(std::span<const Figure> figures, double width, const Style* style);
void move(std::vector<Figure>& list, const Affine& by);

struct Geometry : Resource {
    using Resource::Resource;
    // Lines and curves only.
    virtual std::vector<Figure> figures() const;
    virtual Path outline(Part part) const = 0;
    virtual bool winding() const { return false; }
    virtual unsigned depth() const { return 0; }
    virtual Bounds box(const Affine& world) const;
    virtual double area(const Affine& world, double error) const;
    // Whether the edge of a stroke is outside, and no tolerance means none.
    virtual bool strict() const { return false; }
    virtual double length(const Affine& world) const;
    bool implements(const Guid& id) const { return id == unknown_id || id == resource_id || id == guid(0x2cd906a1); }
    Va common(Call& c, Word slot);
};

// A rectangle, rounded rectangle or ellipse, also as drawn directly.
struct Shape {
    enum Kind { Rectangle, Rounded, Ellipse } kind{};
    RoundedRect rect{};
    static Shape read(Call& c, Kind kind, unsigned i);
    double width() const { return double(rect.box.right) - rect.box.left; }
    double height() const { return double(rect.box.bottom) - rect.box.top; }
    double rx() const { return kind == Rectangle ? 0 : std::min(std::abs(width()) / 2, double(rect.x)); }
    double ry() const { return kind == Rectangle ? 0 : std::min(std::abs(height()) / 2, double(rect.y)); }
    Path outline() const;
    std::vector<Figure> figures() const;
};

struct Realization final : Resource {
    Ref<Geometry> source;
    Path outline;
    bool winding;
    Realization(Engine& e, Ref<Factory> f, Ref<Geometry> g, Path p, bool w)
        : Resource(e, std::move(f), {RealizationTable}), source(std::move(g)), outline(std::move(p)), winding(w) {}
    int face(const Guid& id) const override;
    Va call(Call&, Table, Word) override { return unimplemented; }
};

struct Mesh final : Resource {
    std::vector<Pair> corners;     // three for each triangle
    enum { New, Open, Closed } state{New};
    Mesh(Engine& e, Ref<Factory> f) : Resource(e, std::move(f), {MeshTable}) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};

// CreateRectangleGeometry (5) to CreatePathGeometry (10) of a factory.
Word make_geometry(Call& c, Engine& e, Ref<Factory> f, Word slot);

// ---- Pixels: premultiplied, red in the low byte.

struct Pixels {
    int width{}, height{};
    std::vector<Word> data;
    Pixels(int w, int h) : width(w), height(h), data(std::size_t(w) * h) {}
    std::span<Word> row(int y) { return std::span(data).subspan(std::size_t(y) * width, width); }
    std::span<const Word> row(int y) const { return std::span(data).subspan(std::size_t(y) * width, width); }
};

inline Rect cut(Rect a, Rect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}
// Each channel times weight / 255, rounded.
inline Word scaled(Word v, Word weight) {
    const auto two = [&](Word lanes) {
        const Word t = lanes * weight + 0x800080u;
        return ((t + ((t >> 8) & 0xff00ffu)) >> 8) & 0xff00ffu;
    };
    return two(v & 0xff00ffu) | two((v >> 8) & 0xff00ffu) << 8;
}
Word premultiply(Color color, double opacity = 1);

// What a brush looks like at each device pixel.
struct Shader {
    std::optional<Word> solid;
    virtual ~Shader() = default;
    virtual void row(int x, int y, std::span<Word> out) const { (void)x; (void)y; std::ranges::fill(out, solid.value_or(0)); }
};
std::unique_ptr<Shader> solid(Word value);

struct Texture final : Shader {
    std::shared_ptr<const Pixels> source;
    Affine map{};                  // device pixels to pixels of the source
    Rect limit;                    // sampled part of the source
    Word extend_x{}, extend_y{};   // 0 clamp, 1 wrap, 2 mirror
    bool smooth{}, opaque{};
    Word opacity{255};
    void row(int x, int y, std::span<Word> out) const override;
};

// Coverage of the pixels of `area`; empty where it is all of them.
struct Mask {
    Rect area{};
    std::vector<std::uint8_t> cover;
    bool empty() const { return area.empty(); }
    std::uint8_t* row(int y) { return cover.data() + std::size_t(y - area.top) * (area.right - area.left); }
    const std::uint8_t* row(int y) const { return cover.empty() ? nullptr : const_cast<Mask*>(this)->row(y); }
    void fill();                   // make room for coverage, all of it full
};
struct Box { double left, top, right, bottom; };
Box bounding(const Affine& m, Bounds b);
Mask mask(const Box& box, bool aliased, Rect clip);
Mask mask(CGPathRef device, bool winding, bool aliased, Rect clip);
void multiply(Mask& mask, const Shader& by);  // by its alpha

enum : Word { source_over, source_copy, blend_min, blend_add, blend_max }; // D2D1_PRIMITIVE_BLEND

struct Canvas {
    std::shared_ptr<Pixels> base;
    bool opaque;                   // the target ignores alpha
    Rect changed{};
    Canvas(std::shared_ptr<Pixels> p, bool o) : base(std::move(p)), opaque(o) {}

    Rect area() const { return {0, 0, base->width, base->height}; }
    Rect clip() const { return levels_.empty() ? area() : levels_.back().area; }
    bool open() const { return !levels_.empty(); }
    void push(const Box& box, bool aliased);
    void push_layer(Mask mask);
    void pop(bool layer);
    void clear(Word value);
    void paint(const Mask& mask, const Shader& shader, Word blend = source_over);

private:
    struct Edge { int x, y; Word prior; std::uint8_t cover; };
    struct Level {
        Rect area;
        bool layer{};
        std::vector<Edge> edges;   // of an antialiased clip, for the end of it
        Mask mask;
        std::unique_ptr<Pixels> own;
        Rect plane{};              // where `own` lies
    };
    std::vector<Level> levels_;
    // Pixels of the innermost layer or the base, from (x, y) on.
    Word* at(int x, int y);
    void touch(Rect r);
};

// ---- Bitmaps

struct Device;
struct Bitmap final : Resource {
    // What the pixels stand for. Such a bitmap is read before and written
    // after each batch of drawing.
    enum Backing { Memory, Dc, Window, Wic, Surface };
    std::shared_ptr<Pixels> pixels;
    Pair dpi{96, 96};
    std::optional<Pair> told;      // `dpi` as the program gave it for a surface
    Format format{bgra8, premultiplied};
    Word options{};
    Va domain{};
    Ref<Device> home;              // Direct3D, for GetSurface
    Backing backing{Memory};
    Va handle{};                   // DC, window, IWICBitmap or IDXGISurface
    Rect area{};                   // of the DC
    Va selected{};                 // bitmap of the DC when it was read
    bool stale{};                  // `pixels` are older than the surface
    std::uint64_t seen{};          // batch of the last load
    Va mapped{};
    bool writable{};               // the program may map a surface for writing
    bool changing{};               // and has done so
    Va lock{};                     // IWICBitmapLock of the pixels

    Bitmap(Engine& e, Ref<Factory> f);
    ~Bitmap() override;
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
    Pair size() const { return {pixels->width * 96.f / dpi.x, pixels->height * 96.f / dpi.y}; }
    bool opaque() const { return format.alpha == ignored; }
    void load(Call& c);
    void store(Call& c, Rect changed);
    // The program may change a surface between batches at any time.
    void refresh(Call& c) { if (stale || (backing == Surface && seen != engine.batch)) load(c); }
    std::pair<Va, Word> locked(Call& c); // bits and pitch of a WIC bitmap
    void share(Call& c);           // move the pixels to a surface
    // Between rows of the program and ours.
    void import(std::span<const Word> from, std::span<Word> to) const;
    void export_row(std::span<const Word> from, std::span<Word> to) const;
    void read_guest(Call& c, Va from, std::size_t pitch, Rect to);
};
Ref<Bitmap> make_bitmap(Call& c, Engine& e, Ref<Factory> f, UintPair size, Va data, Word pitch, Format format, Pair dpi, Word options);
Ref<Bitmap> bitmap_from_wic(Call& c, Engine& e, Ref<Factory> f, Va source, std::optional<Format> wanted, Pair dpi, Word options);
Ref<Bitmap> bitmap_on_wic(Call& c, Engine& e, Ref<Factory> f, Va bitmap, Format wanted, Pair dpi);
Ref<Bitmap> bitmap_on_surface(Call& c, Engine& e, Ref<Factory> f, Va surface, Format wanted, Pair dpi, std::optional<Word> options);

// ---- Brushes

struct Stops final : Resource {
    std::vector<Stop> stops;
    Word gamma{}, extend{}, precision{}, mode{};
    std::vector<Word> ramp;        // premultiplied, over 0 to 1
    Stops(Engine& e, Ref<Factory> f) : Resource(e, std::move(f), {StopsTable}) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
    void build();
    Word at(double t) const;
};

struct Brush : Resource {
    BrushProperties props;
    Va domain{};
    Brush(Engine& e, Ref<Factory> f, Table table, Va d, BrushProperties p) : Resource(e, std::move(f), {table}), props(p), domain(d) {}
    bool implements(const Guid& id) const { return id == unknown_id || id == resource_id || id == guid(0x2cd906a8); }
    bool common(Call& c, Word slot);
    // `world` maps the brush's space to device pixels.
    std::unique_ptr<Shader> shader(Call& c, const Affine& world);
protected:
    virtual std::unique_ptr<Shader> shade(Call& c, const Affine& inverse, Word opacity) = 0;
};
struct Solid final : Brush {
    Color ink;
    Solid(Engine& e, Ref<Factory> f, Va d, BrushProperties p, Color color) : Brush(e, std::move(f), SolidTable, d, p), ink(color) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
protected:
    std::unique_ptr<Shader> shade(Call& c, const Affine& inverse, Word opacity) override;
};
BrushProperties brush_properties(Call& c, unsigned i);
// CreateBitmapBrush, CreateGradientStopCollection and the gradient brushes.
Word make_brush(Call& c, Engine& e, Ref<Factory> f, Va domain, Word slot, bool extended);
Word make_image_brush(Call& c, Engine& e, Ref<Factory> f, Va domain);
bool is_texture(const Brush& brush);

// ---- Render targets

struct Layer final : Resource {
    Pair size;
    bool used{};
    Layer(Engine& e, Ref<Factory> f, Pair s) : Resource(e, std::move(f), {LayerTable}), size(s) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};
struct DrawingState { Word antialias{}, text_antialias{}; Va tag1{}, tag2{}; Matrix transform; Word blend{}, unit{}; };
struct StateBlock final : Resource {
    DrawingState state;
    Va text{};                     // IDWriteRenderingParams
    StateBlock(Engine& e, Ref<Factory> f) : Resource(e, std::move(f), {StateTable}) {}
    ~StateBlock() override { if (text) engine.dropped.push_back(text); }
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};
struct Device final : Resource {
    Va dxgi;                       // IDXGIDevice
    Va domain;
    std::uint64_t texture_memory{};
    Device(Engine& e, Ref<Factory> f, Va d) : Resource(e, std::move(f), {DeviceTable}), dxgi(d), domain(e.next_domain++) {}
    ~Device() override { if (dxgi) engine.dropped.push_back(dxgi); }
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};
// Creation methods 13 to 16 of a factory, and D2D1CreateDevice(Context).
Word make_target(Call& c, Engine& e, Ref<Factory> f, Word slot);
// The pixels of a render target.
Bitmap& drawn(Engine& e, Va target);
Word make_device(Call& c, Engine& e, Ref<Factory> f, Va dxgi, unsigned out);
// The device of a surface. Those of one Direct3D device share a domain.
Ref<Device> device_of(Call& c, Engine& e, Ref<Factory> f, Va surface);
Word make_surface_context(Call& c, Engine& e, Ref<Factory> f, Va surface, Format format, Pair dpi, unsigned out);

struct Factory final : Object {
    Word type;
    Va domain;                     // of the targets without Direct3D
    explicit Factory(Engine& e, Word t) : Object(e, {FactoryTable}), type(t), domain(e.next_domain++) {}
    int face(const Guid& id) const override;
    Va call(Call& c, Table table, Word slot) override;
};

} // namespace transmute::win64::d2d
