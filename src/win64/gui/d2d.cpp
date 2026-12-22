#include "win64/gui/d2d.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/bitmaps.hpp"
#include "win64/gui/dwrite.hpp"
#include "win64/gui/dwrite_core.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/vm.hpp"

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <map>
#include <mutex>
#include <numbers>
#include <type_traits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Name = std::string_view;
using offscreen::Rect;
constexpr Word invalid = 0x80070057u, bad_pointer = 0x80004003u, no_interface = 0x80004002u;
constexpr Word unimplemented = 0x80004001u, no_memory = 0x8007000eu, pixel_format = 0x88982f80u;
constexpr Word wrong_state = 0x88990001u, unsupported = 0x88990003u, recreate = 0x8899000cu;
constexpr Word wrong_factory = 0x88990012u, wrong_domain = 0x88990015u, unbalanced = 0x88990016u;
constexpr int max_side = 16384, max_pixels = 16 << 20;
struct Failure { Word code; };

struct Guid {
    Word first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> tail;
    bool operator==(const Guid&) const = default;
};
constexpr Guid guid(Word first) {
    return {first,0x12e2,0x11dc,{0x9f,0xed,0,0x11,0x43,0xa0,0x55,0xf9}};
}
constexpr Guid unknown{0,0,0,{0xc0,0,0,0,0,0,0,0x46}}, resource = guid(0x2cd90691);
constexpr Guid render_id = guid(0x2cd90694), brush_id = guid(0x2cd906a8);

enum Kind : unsigned { Factory, Target, Brush, Rectangle, RoundRectangle, Ellipse, Transformed };
constexpr Guid identity[]{
    {0x06152247,0x6f50,0x465a,{0x92,0x45,0x11,0x8b,0xfd,0x3b,0x60,0x07}},
    {0x1c51bc64,0xde61,0x46fd,{0x98,0x99,0x63,0xa5,0xd8,0xf0,0x39,0x50}},
    guid(0x2cd906a9), guid(0x2cd906a2), guid(0x2cd906a3), guid(0x2cd906a4), guid(0x2cd906bb)
};
constexpr Name tags[]{"D2D.Factory.", "D2D.DC.", "D2D.Solid.", "D2D.Rect.",
                      "D2D.Round.", "D2D.Ellipse.", "D2D.Transformed."};
constexpr unsigned slots[]{17, 58, 10, 18, 18, 18, 19};
static_assert(std::size(slots) == std::size(tags) && std::size(slots) == std::size(identity));

struct Pair { float x{}, y{}; };
struct UintPair { Word x{}, y{}; };
struct Color { float r{}, g{}, b{}, a{}; };
struct Bounds { float left, top, right, bottom; };
struct Matrix {
    float xx{1}, xy{}, yx{}, yy{1}, x{}, y{};
    bool valid() const {
        return std::isfinite(xx) && std::isfinite(xy) && std::isfinite(yx) &&
               std::isfinite(yy) && std::isfinite(x) && std::isfinite(y);
    }
};
struct BrushProperties { float opacity{1}; Matrix transform; };
struct Properties {
    Word type;
    UintPair pixel;
    Pair dpi;
    Word usage, level;
};
static_assert(sizeof(BrushProperties) == 28 && sizeof(Properties) == 28 && sizeof(Guid) == 16);
static_assert(sizeof(Matrix) == 24 && sizeof(Rect) == 16 && sizeof(Color) == 16);

template<class T> T read(Call& c, unsigned i) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    return c.memory.read<T>(c.arg(i));
}

template<class T> void put(Call& c, unsigned i, T value) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), value);
}

// Win64 COM member methods returning records take an implicit return buffer
// immediately after 'this', even for an eight-byte size or pixel format.
template<class T> Va record(Call& c, T value) {
    put(c, 1, value);
    return c.arg(1);
}

float unit(float v) {
    if (!std::isfinite(v)) throw Failure{invalid};
    return std::clamp(v, 0.f, 1.f);
}

Color color(Call& c, unsigned i) {
    auto col = read<Color>(c, i);
    return {unit(col.r), unit(col.g), unit(col.b), unit(col.a)};
}

bool valid(Pair value) { return std::isfinite(value.x) && std::isfinite(value.y); }

Bounds bounds(Call& c, unsigned i) {
    auto b = read<Bounds>(c, i);
    if (!valid({b.left, b.top}) || !valid({b.right, b.bottom})) throw Failure{invalid};
    return b;
}

Word check(const Properties& props) {
    if (props.type > 2 || !valid(props.dpi) || props.dpi.x < 0 || props.dpi.y < 0 ||
        (!props.dpi.x != !props.dpi.y) || props.usage > 3) return invalid;
    if (props.pixel.x != 87 || (props.pixel.y != 1 && props.pixel.y != 3)) return pixel_format;
    if (props.type == 2) return 0x8899000bu; // D2DERR_NO_HARDWARE_DEVICE
    if (props.level) return unsupported;
    return 0;
}

Rect cut(Rect a, Rect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top),
            std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

struct Point { double x, y; };
struct Box {
    double left, top, right, bottom;

    Rect pixels(Rect clip, bool aliased) const {
        if (clip.empty() || left >= clip.right || top >= clip.bottom ||
            right <= clip.left || bottom <= clip.top) return {};
        // Clamp before integer conversion, including very distant transforms.
        auto start = [&](double v) { return int(aliased ? std::ceil(v - .5) : std::floor(v)); };
        auto end = [&](double v) { return int(std::ceil(aliased ? v - .5 : v)); };
        return {start(std::max(left, double(clip.left))), start(std::max(top, double(clip.top))),
                end(std::min(right, double(clip.right))), end(std::min(bottom, double(clip.bottom)))};
    }

    double coverage(int x, int y) const {
        auto w = std::min(right, x + 1.) - std::max(left, double(x));
        auto h = std::min(bottom, y + 1.) - std::max(top, double(y));
        return std::max(w, 0.) * std::max(h, 0.);
    }
};

struct Device {
    double xx, xy, yx, yy, x, y;

    Device(const Matrix& m, Pair dpi) {
        double sx = dpi.x / 96., sy = dpi.y / 96.;
        xx = m.xx * sx; yx = m.yx * sx; x = m.x * sx;
        xy = m.xy * sy; yy = m.yy * sy; y = m.y * sy;
    }

    double determinant() const { return xx * yy - yx * xy; }
    bool aligned() const { return (!xy && !yx) || (!xx && !yy); }

    Point map(double a, double b) const { return {a*xx + b*yx + x, a*xy + b*yy + y}; }
    Point inverse(double a, double b) const {
        const auto d = determinant();
        a -= x; b -= y;
        return {(a*yy - b*yx) / d, (b*xx - a*xy) / d};
    }

    Box map(Box b) const {
        auto p = map(b.left, b.top), q = map(b.right, b.bottom);
        auto r = map(b.right, b.top), s = map(b.left, b.bottom);
        return {std::min({p.x, q.x, r.x, s.x}), std::min({p.y, q.y, r.y, s.y}),
                std::max({p.x, q.x, r.x, s.x}), std::max({p.y, q.y, r.y, s.y})};
    }
};

struct RoundedRect { Bounds box; float x, y; };
struct Oval { Pair center; float x, y; };
static_assert(sizeof(RoundedRect) == 24 && sizeof(Oval) == 16);

using Path = std::unique_ptr<std::remove_pointer_t<CGPathRef>, decltype(&CGPathRelease)>;
using Context = std::unique_ptr<std::remove_pointer_t<CGContextRef>, decltype(&CGContextRelease)>;

Path path(CGPathRef result) {
    if (!result) throw Failure{no_memory};
    return Path(result, CGPathRelease);
}

CGAffineTransform affine(const Matrix& m) {
    if (!m.valid()) throw Failure{invalid};
    return CGAffineTransformMake(m.xx, m.xy, m.yx, m.yy, m.x, m.y);
}

CGAffineTransform optional_transform(Call& c, unsigned i) {
    return c.arg(i) ? affine(read<Matrix>(c, i)) : CGAffineTransformIdentity;
}

CGAffineTransform concatenate(CGAffineTransform a, CGAffineTransform b) {
    const auto m = CGAffineTransformConcat(a, b);
    for (auto v : {m.a, m.b, m.c, m.d, m.tx, m.ty})
        if (!std::isfinite(v) || std::abs(v) > 1e15) throw Failure{invalid};
    return m;
}

float positive(Call& c, unsigned i) {
    const auto value = c.fp<float>(i);
    if (!std::isfinite(value) || value < 0) throw Failure{invalid};
    return value;
}

Pair point(Call& c, unsigned i) {
    auto p = std::bit_cast<Pair>(c.arg(i));
    if (!valid(p)) throw Failure{invalid};
    return p;
}

Path stroke(CGPathRef source, float width, Va style) {
    if (style) throw Failure{unsupported};
    return path(CGPathCreateCopyByStrokingPath(source, nullptr, width,
                                                kCGLineCapButt, kCGLineJoinMiter, 10));
}

Bounds extent(CGPathRef p) {
    auto r = CGPathGetPathBoundingBox(p);
    if (CGRectIsNull(r)) return {};
    return {float(CGRectGetMinX(r)), float(CGRectGetMinY(r)),
            float(CGRectGetMaxX(r)), float(CGRectGetMaxY(r))};
}

// The factory produces immutable shapes. A creation transform is applied
// before stroking. The render target's world transform applies afterwards.
struct Geometry {
    Kind kind{};
    RoundedRect rect{};
    Oval oval{};
    Va source{};
    unsigned depth{};
    Matrix relative;
    CGAffineTransform baked{CGAffineTransformIdentity};

    static Geometry make(Call& c, Kind kind, unsigned i) {
        Geometry g;
        g.kind = kind;
        if (kind == Ellipse) {
            g.oval = read<Oval>(c, i);
            auto [p, x, y] = g.oval;
            if (!valid(p) || !valid({x,y}) || x < 0 || y < 0) throw Failure{invalid};
            g.rect = {{p.x-x, p.y-y, p.x+x, p.y+y}, x, y};
        } else if (kind == RoundRectangle) g.rect = read<RoundedRect>(c, i);
        else g.rect = {bounds(c, i), 0, 0};
        const auto& [b, x, y] = g.rect;
        if (!valid({b.left, b.top}) || !valid({b.right, b.bottom}) || !valid({x, y}) ||
            b.left > b.right || b.top > b.bottom || x < 0 || y < 0) throw Failure{invalid};
        return g;
    }

    double width() const { return double(rect.box.right) - rect.box.left; }
    double height() const { return double(rect.box.bottom) - rect.box.top; }
    double rx() const { return std::min<double>(rect.x, width() / 2); }
    double ry() const { return std::min<double>(rect.y, height() / 2); }

    Path outline() const {
        auto box = CGRectMake(rect.box.left, rect.box.top, width(), height());
        if (kind == Ellipse) return path(CGPathCreateWithEllipseInRect(box, &baked));
        if (kind == RoundRectangle && rx() && ry())
            return path(CGPathCreateWithRoundedRect(box, rx(), ry(), &baked));
        return path(CGPathCreateWithRect(box, &baked));
    }

    Bounds box(CGAffineTransform world) const {
        // The support of a rounded rectangle is the sum of the inner
        // rectangle's projected half-width and the corner ellipse's radius.
        auto m = concatenate(baked, world);
        auto center = CGPointApplyAffineTransform(
            CGPointMake(rect.box.left + width()/2, rect.box.top + height()/2), m);
        auto half = [&](double x, double y) {
            return std::abs(x)*(width()/2 - rx()) + std::abs(y)*(height()/2 - ry()) +
                   std::hypot(x*rx(), y*ry());
        };
        auto x = half(m.a, m.c), y = half(m.b, m.d);
        return {float(center.x-x), float(center.y-y), float(center.x+x), float(center.y+y)};
    }

    double area(CGAffineTransform world) const {
        auto m = concatenate(baked, world);
        return (width()*height() - (4 - std::numbers::pi)*rx()*ry()) * std::abs(m.a*m.d - m.b*m.c);
    }

    double length(CGAffineTransform world) const {
        auto m = concatenate(baked, world);
        const auto horizontal = std::hypot(m.a, m.b), vertical = std::hypot(m.c, m.d);
        if (!rx() || !ry()) return 2*(width()*horizontal + height()*vertical);
        // Four corner arcs together trace one complete transformed ellipse.
        // Integrate speed over half a turn and use central symmetry.
        double arcs{};
        constexpr int steps = 256;
        for (int i = 0; i < steps; ++i) {
            auto a = (i+.5)*std::numbers::pi / steps;
            auto dx = -rx()*std::sin(a), dy = ry()*std::cos(a);
            arcs += std::hypot(m.a*dx + m.c*dy, m.b*dx + m.d*dy);
        }
        return 2*((width()-2*rx())*horizontal + (height()-2*ry())*vertical +
                  arcs*std::numbers::pi / steps);
    }
};

Word byte(double value) { return Word(std::clamp(value + .5, 0., 255.)); }

// Render-target pixels use the GUI's COLORREF byte order, with premultiplied
// alpha in byte 3. Direct2D solid brush colors arrive in straight alpha.
Word over(Word dest, Color source, double coverage) {
    const auto alpha = source.a * coverage;
    const auto channel = [&](unsigned shift, double v) {
        return byte(255 * v * alpha + ((dest >> shift) & 255) * (1 - alpha)) << shift;
    };
    return channel(0, source.r) | channel(8, source.g) | channel(16, source.b) | channel(24, 1);
}

Word lerp(Word a, Word b, double weight) {
    Word out{};
    for (unsigned shift : {0, 8, 16, 24})
        out |= byte(((a >> shift) & 255) * (1 - weight) + ((b >> shift) & 255) * weight) << shift;
    return out;
}

struct Clip {
    Rect area;
    struct Edge { int index; Word prior; double coverage; };
    std::vector<Edge> edges;
};

// A pending DC batch retains no borrowed surface or clip pointer. Snapshot
// when drawing begins and re-check the DC and selected bitmap at publication.
struct Batch {
    Va bitmap{};
    int width{}, height{};
    std::vector<Word> pixels;
    std::vector<Clip> clips;
    Rect changed{};

    Rect clip() const { return clips.empty() ? Rect{0,0,width,height} : clips.back().area; }

    void transfer(Gui& gui, Va handle, Rect area, bool store, bool opaque) {
        if (store && changed.empty()) return;
        bool found = gui.with_dc(handle, [&](const gdi::Target& dc, gdi::Bitmaps& bitmaps) {
            if (store && bitmap != dc.bitmap) throw Failure{recreate};
            bitmap = dc.bitmap;
            auto visible = cut(area, dc.surface->area());
            if (store) visible = cut(visible, {area.left + changed.left, area.top + changed.top,
                                               area.left + changed.right, area.top + changed.bottom});
            // A GDI region limits publication, not the contents of the
            // intermediate surface. It may change before EndDraw.
            auto parts = store ? dc.clip : std::span<const Rect>(&visible, 1);
            for (auto part : parts) {
                auto r = cut(visible, part);
                if (r.empty()) continue;
                for (int y = r.top; y < r.bottom; ++y) {
                    const auto first = (y - area.top)*width + r.left - area.left;
                    auto row = std::span(pixels).subspan(first, r.right - r.left);
                    const Rect line{r.left, y, r.right, y+1};
                    if (bitmap) bitmaps.blend_row(bitmap, line, row, store);
                    else if (store) dc.surface->write(line, row);
                    else dc.surface->read(line, row);
                    if (opaque && !store)
                        for (auto& pixel : row) pixel |= 0xff000000u;
                }
            }
        });
        if (!found) throw Failure{recreate};
        changed = {};
    }

    void touch(Rect r) {
        if (r.empty()) return;
        if (changed.empty()) changed = r;
        else changed = {std::min(changed.left, r.left), std::min(changed.top, r.top),
                        std::max(changed.right, r.right), std::max(changed.bottom, r.bottom)};
    }

    void push(Box box, bool aliased) {
        if (clips.size() >= 64) throw Failure{no_memory};
        auto r = box.pixels(clip(), aliased);
        Clip entry{r, {}};
        if (!aliased && !r.empty()) {
            // Save fractional borders once. Compositing each primitive
            // against the clip would over-darken overlapping draws.
            auto edge = [&](int x, int y) {
                const auto amount = box.coverage(x, y);
                const int index = y*width + x;
                if (amount < 1) entry.edges.push_back({index, pixels[index], amount});
            };
            for (int x = r.left; x < r.right; ++x) {
                edge(x, r.top);
                if (r.bottom - r.top > 1) edge(x, r.bottom-1);
            }
            for (int y = r.top+1; y < r.bottom-1; ++y) {
                edge(r.left, y);
                if (r.right - r.left > 1) edge(r.right-1, y);
            }
        }
        clips.push_back(std::move(entry));
    }

    void pop() {
        if (clips.empty()) throw Failure{unbalanced};
        for (auto [index, prior, amount] : clips.back().edges)
            pixels[index] = lerp(prior, pixels[index], amount);
        clips.pop_back();
    }

    void clear(Color color) {
        auto r = clip();
        if (r.empty()) return;
        touch(r);
        const auto value = over(0, color, 1);
        for (int y = r.top; y < r.bottom; ++y)
            std::fill(pixels.begin() + y*width + r.left, pixels.begin() + y*width + r.right, value);
    }

    void fill(const Device& matrix, Bounds b, Color color, bool aliased) {
        if (b.left >= b.right || b.top >= b.bottom || !matrix.determinant() || !color.a) return;
        auto box = matrix.map({b.left, b.top, b.right, b.bottom});
        const auto r = box.pixels(clip(), aliased);
        if (r.empty()) return;
        touch(r);
        const auto inside = [&](double x, double y) {
            auto p = matrix.inverse(x, y);
            return p.x >= b.left && p.x < b.right && p.y >= b.top && p.y < b.bottom;
        };
        for (int y = r.top; y < r.bottom; ++y) {
            for (int x = r.left; x < r.right; ++x) {
                double coverage{};
                if (matrix.aligned()) coverage = aliased ? 1. : box.coverage(x, y);
                else if (aliased) coverage = inside(x + .5, y + .5);
                else {
                    // A fixed subpixel grid handles the general affine case.
                    for (int j = 0; j < 4; ++j)
                        for (int i = 0; i < 4; ++i)
                            coverage += inside(x + (i+.5)/4, y + (j+.5)/4) / 16.;
                }
                auto& dest = pixels[y*width+x];
                dest = over(dest, color, coverage);
            }
        }
    }

    void shape(const Device& device, CGPathRef outline, Color color, bool aliased) {
        if (!color.a || clip().empty() || !device.determinant()) return;
        CGAffineTransform m{device.xx, device.xy, device.yx, device.yy, device.x, device.y};
        auto pixels_path = path(CGPathCreateCopyByTransformingPath(outline, &m));
        auto b = CGPathGetPathBoundingBox(pixels_path.get());
        if (CGRectIsEmpty(b)) return;
        Box box{CGRectGetMinX(b), CGRectGetMinY(b), CGRectGetMaxX(b), CGRectGetMaxY(b)};
        if (!(std::abs(box.left) < 1e9 && std::abs(box.top) < 1e9 &&
              std::abs(box.right) < 1e9 && std::abs(box.bottom) < 1e9)) throw Failure{invalid};
        const auto r = box.pixels(clip(), false);
        if (r.empty()) return;
        if (aliased) {
            // Quartz's non-AA rasterizer includes partially covered pixels.
            // Direct2D aliased geometry samples the pixel center instead.
            touch(r);
            for (int y = r.top; y < r.bottom; ++y) {
                for (int x = r.left; x < r.right; ++x) {
                    if (!CGPathContainsPoint(pixels_path.get(), nullptr, CGPointMake(x+.5,y+.5), false))
                        continue;
                    auto& dest = pixels[y*width+x];
                    dest = over(dest, color, 1);
                }
            }
            return;
        }
        int w = r.right - r.left, h = r.bottom - r.top;
        std::vector<std::uint8_t> coverage(w*h);
        Context mask(CGBitmapContextCreate(coverage.data(), w, h, 8, w, nullptr, kCGImageAlphaOnly),
                     CGContextRelease);
        if (!mask) throw Failure{no_memory};
        CGContextTranslateCTM(mask.get(), -r.left, r.bottom);
        CGContextScaleCTM(mask.get(), 1, -1);
        CGContextSetShouldAntialias(mask.get(), true);
        CGContextAddPath(mask.get(), pixels_path.get());
        CGContextFillPath(mask.get());
        CGContextFlush(mask.get());
        touch(r);
        for (int y = r.top; y < r.bottom; ++y) {
            for (int x = r.left; x < r.right; ++x) {
                auto alpha = coverage[(y-r.top)*w + x-r.left];
                auto& dest = pixels[y*width+x];
                if (alpha) dest = over(dest, color, alpha / 255.);
            }
        }
    }

    // Text coverage in device pixels, inside `area` in DIPs if given.
    void text(const Device& matrix, const DirectWrite::Layer& mask, Color color, const Bounds* area) {
        if (!color.a) return;
        const auto r = Box{double(mask.x), double(mask.y), double(mask.x) + mask.width, double(mask.y) + mask.height}.pixels(clip(), false);
        if (r.empty()) return;
        touch(r);
        for (int y = r.top; y < r.bottom; ++y) {
            for (int x = r.left; x < r.right; ++x) {
                if (area) {
                    const auto p = matrix.inverse(x + .5, y + .5);
                    if (p.x < area->left || p.x >= area->right || p.y < area->top || p.y >= area->bottom) continue;
                }
                const auto sample = mask.coverage[std::size_t(y - mask.y) * std::size_t(mask.width) + std::size_t(x - mask.x)];
                auto& dest = pixels[y*width+x];
                if (sample) dest = over(dest, color, sample / 255.);
            }
        }
    }
};

struct Rendering {
    Properties props{};
    Va dc{};
    Rect area{};
    Matrix transform;
    Word antialias{}, text_antialias{};
    Va tag1{}, tag2{}, first{}, second{};
    Word error{};
    bool drawing{};
    std::unique_ptr<Batch> batch;

    explicit Rendering(Properties p) : props(p) {
        if (!props.dpi.x) props.dpi = {96, 96};
    }

    bool opaque() const { return props.pixel.y == 3; }
    Device device() const { return Device(transform, props.dpi); }

    void fail(Word code) {
        if (error) return;
        error = code;
        first = tag1;
        second = tag2;
    }

    Word bind(Gui& gui, Va handle, Rect rect) {
        if (drawing) return wrong_state;
        auto w = std::int64_t(rect.right) - rect.left, h = std::int64_t(rect.bottom) - rect.top;
        if (w <= 0 || w > max_side || h <= 0 || h > max_side || w*h > max_pixels ||
            !gui.with_dc(handle, [](const auto&, auto&) {})) return invalid;
        dc = handle;
        area = rect;
        return 0;
    }

    void begin(Gui& gui) {
        if (drawing) { fail(wrong_state); return; }
        drawing = true;
        if (!dc) { fail(wrong_state); return; }
        auto next = std::make_unique<Batch>();
        next->width = area.right - area.left;
        next->height = area.bottom - area.top;
        next->pixels.resize(next->width * next->height);
        next->transfer(gui, dc, area, false, opaque());
        batch = std::move(next);
    }

    Word finish(Gui& gui, Call& c, bool end) {
        if (!drawing || !batch) fail(wrong_state);
        if (!error && !batch->clips.empty()) fail(end ? unbalanced : 0x88990017u);
        if (!error) {
            try { batch->transfer(gui, dc, area, true, opaque()); }
            catch (Failure e) { fail(e.code); }
            catch (const MemoryFault&) { fail(bad_pointer); }
            catch (const std::bad_alloc&) { fail(no_memory); }
        }
        if (end) {
            drawing = false;
            batch.reset();
        }
        const auto result = std::exchange(error, 0);
        if (c.arg(1)) put(c, 1, result ? first : 0);
        if (c.arg(2)) put(c, 2, result ? second : 0);
        return result;
    }
};

struct Object {
    Kind kind{};
    Word refs{1};
    Va factory{}, domain{};
    std::unique_ptr<Rendering> rendering;
    std::unique_ptr<Geometry> geometry;
    BrushProperties brush;
    Color ink;

    bool supports(const Guid& id) const {
        if (id == unknown || id == identity[kind]) return true;
        if (kind == Factory) return false;
        if (geometry) return id == resource || id == guid(0x2cd906a1);
        return id == resource || id == (kind == Target ? render_id : brush_id);
    }
};

void set_matrix(Call& c, Matrix& matrix) {
    auto updated = read<Matrix>(c, 1);
    if (!updated.valid()) throw Failure{invalid};
    matrix = updated;
}

Va brush_method(Call& c, Object& object, Word slot) {
    auto& style = object.brush;
    switch (slot) {
    case 4: style.opacity = unit(c.fp<float>(1)); break;
    case 5: set_matrix(c, style.transform); break;
    case 6: c.return_float(style.opacity); break;
    case 7: put(c, 1, style.transform); break;
    case 8: object.ink = color(c, 1); break;
    case 9: return record(c, object.ink);
    default: return unimplemented;
    }
    return 0;
}

} // namespace

struct Direct2D::Impl {
    Memory& memory;
    VirtualMemory& vm;
    Gui& gui;
    DirectWrite& text;
    RegisterService service;
    mutable std::mutex mutex;
    std::map<Va, Object> objects;
    std::array<Va, std::size(slots)> tables{};
    Va next_domain{1};

    Impl(Memory& m, VirtualMemory& v, Gui& g, DirectWrite& t)
        : memory(m), vm(v), gui(g), text(t) {}
    ~Impl() {
        for (const auto& [address, object] : objects) vm.release(address);
        for (auto table : tables) if (table) vm.release(table);
    }

    Object& get(Va address) {
        auto it = objects.find(address);
        if (it == objects.end()) throw Failure{invalid};
        return it->second;
    }

    Va allocate(std::span<const Va> data) {
        auto address = vm.allocate(data.size_bytes());
        if (!address) throw Failure{no_memory};
        try { memory.write(address, data.data(), data.size_bytes()); }
        catch (...) { vm.release(address); throw; }
        return address;
    }

    Va table(Kind kind) {
        if (tables[kind]) return tables[kind];
        if (!service) throw Failure{unsupported};
        std::vector<Va> methods;
        for (unsigned i = 0; i < slots[kind]; ++i)
            methods.push_back(service(std::string(tags[kind]) + std::to_string(i)));
        return tables[kind] = allocate(methods);
    }

    Va create(Object obj) {
        auto parent = obj.factory;
        auto source = obj.geometry ? obj.geometry->source : 0;
        const auto methods = table(obj.kind);
        auto address = allocate({&methods, 1});
        try {
            if (!objects.emplace(address, std::move(obj)).second) throw Failure{invalid};
        } catch (...) {
            vm.release(address);
            throw;
        }
        if (parent) ++get(parent).refs;
        if (source) ++get(source).refs;
        return address;
    }

    Word release(Va address) {
        auto& object = get(address);
        if (--object.refs) return object.refs;
        auto parent = object.factory;
        auto source = object.geometry ? object.geometry->source : 0;
        objects.erase(address);
        vm.release(address);
        if (source) release(source);
        if (parent) release(parent);
        return 0;
    }

    Word factory(Call& c) {
        put(c, 3, Va{});
        if (Word(c.arg(0)) > 1 || (c.arg(2) && read<Word>(c, 2) > 3)) return invalid;
        if (!Object{}.supports(read<Guid>(c, 1))) return no_interface;
        put(c, 3, create(Object{}));
        return 0;
    }

    Word make_geometry(Call& c, Word slot) {
        auto output = slot == 9 ? 3u : 2u;
        put(c, output, Va{});
        Object obj;
        obj.factory = c.arg(0);
        if (slot == 9) {
            const auto& original = get(c.arg(1));
            if (!original.geometry) return invalid;
            if (original.factory != obj.factory) return wrong_factory;
            obj.kind = Transformed;
            obj.geometry = std::make_unique<Geometry>(*original.geometry);
            auto& shape = *obj.geometry;
            if (++shape.depth > 128) return no_memory;
            shape.source = c.arg(1);
            shape.relative = read<Matrix>(c, 2);
            shape.baked = concatenate(shape.baked, affine(shape.relative));
        } else {
            obj.kind = slot == 5 ? Rectangle : slot == 6 ? RoundRectangle : Ellipse;
            obj.geometry = std::make_unique<Geometry>(Geometry::make(c, obj.kind, 1));
        }
        put(c, output, create(std::move(obj)));
        return 0;
    }

    Word geometry_method(Call& c, Object& obj, Word slot) {
        const auto& g = *obj.geometry;
        switch (slot) {
        case 4: put(c, 2, g.box(optional_transform(c, 1))); break;
        case 5: {
            auto width = positive(c, 1);
            auto world = optional_transform(c, 3);
            positive(c, 4);
            auto outline = stroke(g.outline().get(), width, c.arg(2));
            auto widened = path(CGPathCreateCopyByTransformingPath(outline.get(), &world));
            put(c, 5, extent(widened.get()));
            break;
        }
        case 6: case 7: {
            bool border = slot == 6;
            auto p = point(c, 1);
            auto world = optional_transform(c, border ? 4 : 2);
            positive(c, border ? 5 : 3);
            auto outline = g.outline();
            if (border) outline = stroke(outline.get(), positive(c, 2), c.arg(3));
            // CGPathContainsPoint's transform argument maps the point.
            // Direct2D instead applies worldTransform to the geometry.
            auto shape = path(CGPathCreateCopyByTransformingPath(outline.get(), &world));
            auto inside = CGPathContainsPoint(shape.get(), nullptr, CGPointMake(p.x,p.y), false);
            put(c, border ? 6 : 4, Word(inside));
            break;
        }
        case 13: case 14: {
            auto world = optional_transform(c, 1);
            positive(c, 2);
            put(c, 3, float(slot == 13 ? g.area(world) : g.length(world)));
            break;
        }
        case 17:
            if (obj.kind == Transformed) {
                put(c, 1, g.source);
                ++get(g.source).refs;
            } else if (obj.kind == Rectangle) put(c, 1, g.rect.box);
            else if (obj.kind == Ellipse) put(c, 1, g.oval);
            else put(c, 1, g.rect);
            break;
        case 18: put(c, 1, g.relative); break;
        default: return unimplemented;
        }
        return 0;
    }

    Word factory_method(Call& c, Word slot) {
        if (slot == 3) return 0; // ReloadSystemMetrics, fixed virtual desktop.
        if (slot == 4) {
            put(c, 1, 96.f);
            put(c, 2, 96.f);
            return 0;
        }
        if ((slot >= 5 && slot <= 7) || slot == 9) return make_geometry(c, slot);
        if (slot != 16) return unimplemented;
        put(c, 2, Va{});
        auto props = read<Properties>(c, 1);
        if (auto failure = check(props)) return failure;
        Object target;
        target.kind = Target;
        target.factory = c.arg(0);
        target.domain = next_domain++;
        target.rendering = std::make_unique<Rendering>(props);
        put(c, 2, create(std::move(target)));
        return 0;
    }

    Word solid(Call& c, const Object& target) {
        put(c, 3, Va{});
        Object brush;
        brush.kind = Brush;
        brush.factory = target.factory;
        // Domains outlive individual guest heap addresses. A brush from a
        // released target cannot become valid by allocator address reuse.
        brush.domain = target.domain;
        brush.ink = color(c, 1);
        if (c.arg(2)) {
            brush.brush = read<BrushProperties>(c, 2);
            brush.brush.opacity = unit(brush.brush.opacity);
            if (!brush.brush.transform.valid()) return invalid;
        }
        put(c, 3, create(std::move(brush)));
        return 0;
    }

    Color ink(Va address, const Object& target) {
        auto& brush = get(address);
        if (brush.kind != Brush) throw Failure{invalid};
        if (brush.factory != target.factory) throw Failure{wrong_factory};
        if (brush.domain != target.domain) throw Failure{wrong_domain};
        auto result = brush.ink;
        result.a *= brush.brush.opacity;
        return result;
    }

    void draw_shape(Call& c, Object& target, Word slot) {
        auto& rt = *target.rendering;
        const auto color = ink(c.arg(slot == 15 ? 3 : 2), target);
        auto draw = [&](CGPathRef outline) {
            rt.batch->shape(rt.device(), outline, color, rt.antialias != 0);
        };
        if (slot == 15) {
            auto a = point(c, 1), b = point(c, 2);
            auto* line = CGPathCreateMutable();
            auto owned = path(line);
            CGPathMoveToPoint(line, nullptr, a.x, a.y);
            CGPathAddLineToPoint(line, nullptr, b.x, b.y);
            draw(stroke(line, positive(c, 4), c.arg(5)).get());
            return;
        }
        Geometry shape;
        if (slot == 22 || slot == 23) {
            const auto& obj = get(c.arg(1));
            if (!obj.geometry) throw Failure{invalid};
            if (obj.factory != target.factory) throw Failure{wrong_factory};
            if (slot == 23 && c.arg(3)) throw Failure{unsupported};
            shape = *obj.geometry;
        } else {
            auto kind = slot == 16 ? Rectangle : slot < 20 ? RoundRectangle : Ellipse;
            shape = Geometry::make(c, kind, 1);
        }
        auto outline = shape.outline();
        if (!(slot & 1)) outline = stroke(outline.get(), positive(c, 3), c.arg(4));
        draw(outline.get());
    }

    // DrawText, DrawTextLayout and DrawGlyphRun. Drawing effects and inline
    // objects may call the program, so the target is held meanwhile.
    void draw_text(Call& c, Object& target, Word slot) {
        auto& rt = *target.rendering;
        const bool layout = slot == 28, run = slot == 29;
        const auto color = ink(c.arg(slot == 27 ? 5 : 3), target);
        const auto options = run ? 1 : Word(c.arg(layout ? 4 : 6));
        const auto measuring = Word(c.arg(run ? 4 : 7));
        if (options & ~15u || (!layout && measuring > 2)) throw Failure{invalid};
        const auto world = rt.device();
        if (!world.determinant()) return;
        DirectWrite::View view{{float(world.xx), float(world.xy), float(world.yx), float(world.yy), float(world.x), float(world.y)},
                               0, 0, !(options & 1), rt.text_antialias == 3};
        const auto address = c.arg(0);
        const auto length = Word(c.arg(2));
        if (slot == 27 && length > (1u << 20)) throw Failure{invalid};
        Bounds area = slot == 27 ? bounds(c, 4) : Bounds{};
        const auto origin = slot == 27 ? Pair{area.left, area.top} : point(c, 1);
        view.x = origin.x;
        view.y = origin.y;
        DirectWrite::Drawing drawn;
        ++target.refs;
        if (slot == 27) {
            drawn = text.draw_text(c, c.arg(1), length, c.arg(3), area.right - area.left, area.bottom - area.top, measuring, view);
        } else {
            drawn = layout ? text.draw_layout(c, c.arg(2), view) : text.draw_run(c, c.arg(2), view);
            area = {origin.x, origin.y, origin.x + drawn.width, origin.y + drawn.height};
        }
        if (target.refs == 1) { release(address); return; }
        --target.refs;
        if (drawn.error) throw Failure{drawn.error};
        if (!rt.drawing || !rt.batch) return;
        for (const auto& layer : drawn.layers) {
            const auto brush = objects.find(layer.effect);
            const bool own = brush != objects.end() && brush->second.kind == Brush && brush->second.factory == target.factory &&
                             brush->second.domain == target.domain;
            rt.batch->text(world, layer, own ? ink(layer.effect, target) : color, options & 2 ? &area : nullptr);
        }
    }

    Va target_method(Call& c, Object& target, Word slot) {
        auto& rt = *target.rendering;
        auto& dpi = rt.props.dpi;
        switch (slot) {
        case 8: return solid(c, target);
        case 30: set_matrix(c, rt.transform); return 0;
        case 31: put(c, 1, rt.transform); return 0;
        case 32:
            if (Word(c.arg(1)) > 1) throw Failure{invalid};
            rt.antialias = Word(c.arg(1));
            return 0;
        case 33: return rt.antialias;
        case 34:
            if (Word(c.arg(1)) > 3) throw Failure{invalid};
            rt.text_antialias = Word(c.arg(1));
            return 0;
        case 35: return rt.text_antialias;
        case 38: rt.tag1 = c.arg(1); rt.tag2 = c.arg(2); return 0;
        case 39:
            if (c.arg(1)) put(c, 1, rt.tag1);
            if (c.arg(2)) put(c, 2, rt.tag2);
            return 0;
        case 42: case 49: return rt.finish(gui, c, slot == 49);
        case 48: rt.begin(gui); return 0;
        case 50: return record(c, rt.props.pixel);
        case 51: {
            Pair value{c.fp<float>(1), c.fp<float>(2)};
            if (!valid(value) || value.x < 0 || value.y < 0) throw Failure{invalid};
            if (!value.x && !value.y) dpi = {96,96};
            else if (value.x && value.y) dpi = value;
            return 0;
        }
        case 52: put(c, 1, dpi.x); put(c, 2, dpi.y); return 0;
        case 53: return record(c, Pair{(rt.area.right - rt.area.left) * 96.f / dpi.x,
                                       (rt.area.bottom - rt.area.top) * 96.f / dpi.y});
        case 54: return record(c, UintPair{Word(rt.area.right - rt.area.left),
                                           Word(rt.area.bottom - rt.area.top)});
        case 55: return max_side;
        case 56: return check(read<Properties>(c, 1)) == 0;
        case 57: return rt.bind(gui, c.arg(1), read<Rect>(c, 2));
        default: break;
        }
        if (slot < 15) return unimplemented;
        if (rt.error) return 0;
        if (!rt.drawing || !rt.batch) throw Failure{wrong_state};
        switch (slot) {
        case 15: case 16: case 18: case 19: case 20: case 21: case 22: case 23:
            draw_shape(c, target, slot);
            break;
        case 17:
            rt.batch->fill(rt.device(), bounds(c, 1), ink(c.arg(2), target), rt.antialias != 0);
            break;
        case 27: case 28: case 29: draw_text(c, target, slot); break;
        case 45: {
            auto b = bounds(c, 1);
            if (Word(c.arg(2)) > 1) throw Failure{invalid};
            Box box{};
            if (b.left < b.right && b.top < b.bottom)
                box = rt.device().map({b.left, b.top, b.right, b.bottom});
            rt.batch->push(box, Word(c.arg(2)) != 0);
            break;
        }
        case 46: rt.batch->pop(); break;
        case 47: {
            auto clear = c.arg(1) ? color(c, 1) : Color{};
            if (rt.opaque()) clear.a = 1;
            rt.batch->clear(clear);
            break;
        }
        default: throw Failure{unimplemented};
        }
        return 0;
    }

    Va method(Name name, Call& c) {
        auto address = c.arg(0);
        auto& obj = get(address);
        if (!name.starts_with(tags[obj.kind])) return invalid;
        name.remove_prefix(tags[obj.kind].size());
        Word slot{};
        auto end = name.data() + name.size();
        auto parsed = std::from_chars(name.data(), end, slot);
        if (parsed.ec != std::errc{} || parsed.ptr != end || slot >= slots[obj.kind]) return invalid;
        if (!slot) {
            put(c, 2, Va{});
            if (!obj.supports(read<Guid>(c, 1))) return no_interface;
            put(c, 2, address);
            ++obj.refs;
            return 0;
        }
        if (slot == 1) return ++obj.refs;
        if (slot == 2) return release(address);
        if (obj.kind == Factory) return factory_method(c, slot);
        if (slot == 3) {
            put(c, 1, obj.factory);
            ++get(obj.factory).refs;
            return 0;
        }
        if (obj.kind == Brush) return brush_method(c, obj, slot);
        if (obj.geometry) return geometry_method(c, obj, slot);
        // Draw commands are void. Surface the first error and its tags from
        // Flush or EndDraw, without overwriting subsequent guest registers.
        if (slot < 15 || slot >= 49 || slot == 42) return target_method(c, obj, slot);
        try { return target_method(c, obj, slot); }
        catch (Failure e) { obj.rendering->fail(e.code); }
        catch (const MemoryFault&) { obj.rendering->fail(bad_pointer); }
        catch (const std::bad_alloc&) { obj.rendering->fail(no_memory); }
        return 0;
    }
};

Direct2D::Direct2D(Memory& memory, VirtualMemory& vm, Gui& gui, DirectWrite& text)
    : impl_(std::make_unique<Impl>(memory, vm, gui, text)) {}
Direct2D::~Direct2D() = default;

void Direct2D::bind(RegisterService service) {
    std::lock_guard lock(impl_->mutex);
    impl_->service = std::move(service);
}

bool Direct2D::supports(Name name) { return name == "D2D1CreateFactory"; }

std::optional<Va> Direct2D::dispatch(Name name, Call& c) {
    if (!supports(name) && !name.starts_with("D2D.")) return {};
    dwrite::Hold lock(impl_->mutex); // released while DirectWrite calls the program
    try { return supports(name) ? impl_->factory(c) : impl_->method(name, c); }
    catch (Failure e) { return e.code; }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const std::bad_alloc&) { return no_memory; }
}

Va Direct2D::live_objects() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->objects.size();
}

} // namespace transmute::win64
