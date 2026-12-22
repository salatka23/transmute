#include "win64/gui/gdiplus.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/bitmaps.hpp"
#include "win64/gui/gui.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/runtime/com_file.hpp"
#include "win64/runtime/com_wic.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <functional>
#include <numbers>
#include <optional>
#include <span>
#include <variant>
#include <vector>

// Public references for the flat API, enumerations and structure layouts:
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-flatapi-flat
// https://learn.microsoft.com/windows/win32/api/gdiplustypes/
// https://learn.microsoft.com/windows/win32/api/gdiplusenums/
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-constant-image-pixel-format-constants

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Byte = std::uint8_t;
using offscreen::Rect;

enum Status : Word {
    Ok = 0, GenericError = 1, InvalidParameter = 2, OutOfMemory = 3, ObjectBusy = 4,
    InsufficientBuffer = 5, NotImplemented = 6, Win32Error = 7, WrongState = 8, Aborted = 9,
    FileNotFound = 10, ValueOverflow = 11, AccessDenied = 12, UnknownImageFormat = 13,
    FontFamilyNotFound = 14, FontStyleNotFound = 15, NotTrueTypeFont = 16,
    UnsupportedGdiplusVersion = 17, GdiplusNotInitialized = 18, PropertyNotFound = 19,
    PropertyNotSupported = 20
};
struct Failure { Status status; };

constexpr Word format_1bpp = 0x30101, format_4bpp = 0x30402, format_8bpp = 0x30803;
constexpr Word format_24rgb = 0x21808, format_32rgb = 0x22009, format_32argb = 0x26200a,
               format_32pargb = 0xe200b, format_16rgb555 = 0x21005, format_16rgb565 = 0x21006;
constexpr int max_side = 16384;

struct Guid {
    Word a; std::uint16_t b, c; Byte d[8];
    bool operator==(const Guid&) const = default;
};
static_assert(sizeof(Guid) == 16);
constexpr Guid codec(Byte last) { return {0x557cf400u + last, 0x1a04, 0x11d3, {0x9a,0x73,0x00,0x00,0xf8,0x1e,0xf3,0x2e}}; }
constexpr Guid image_format(Word first) { return {first, 0x0728, 0x11d3, {0x9d,0x7b,0x00,0x00,0xf8,0x1e,0xf3,0x2e}}; }
constexpr Guid bmp_codec = codec(0), jpeg_codec = codec(1), png_codec = codec(6);
constexpr Guid format_memory = image_format(0xb96b3caa), format_bmp = image_format(0xb96b3cab),
               format_jpeg = image_format(0xb96b3cae), format_png = image_format(0xb96b3caf);
// FrameDimensionPage, FrameDimensionTime and FrameDimensionResolution.
constexpr Guid dimension_page{0x7462dc86,0x6180,0x4c7e,{0x8e,0x3f,0xee,0x73,0x33,0xa7,0xa4,0x83}};
constexpr Guid dimension_time{0x6aedbd6d,0x3fb5,0x418a,{0x83,0xa6,0x7f,0x45,0x22,0x9d,0xc8,0x72}};

struct PointF { float x, y; };
struct PointI { int x, y; };
struct RectF { float x, y, w, h; };
struct RectI { int x, y, w, h; };
static_assert(sizeof(RectF) == 16 && sizeof(RectI) == 16);

// ARGB is 0xAARRGGBB. Pixels hold the same value premultiplied by alpha;
// in memory they are the B, G, R, A bytes CoreGraphics calls BGRA.
Word premultiply(Word argb) {
    const Word a = argb >> 24;
    if (a == 255) return argb;
    auto ch = [&](unsigned shift) { return (((argb >> shift) & 255) * a + 127) / 255 << shift; };
    return (a << 24) | ch(16) | ch(8) | ch(0);
}
Word unpremultiply(Word p) {
    const Word a = p >> 24;
    if (a == 255 || !a) return a ? p : 0;
    auto ch = [&](unsigned shift) { return std::min<Word>(255, (((p >> shift) & 255) * 255 + a / 2) / a) << shift; };
    return (a << 24) | ch(16) | ch(8) | ch(0);
}
Word from_colorref(Word c) { return 0xff000000u | ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255); }
Word to_colorref(Word argb) { return ((argb >> 16) & 255) | (argb & 0xff00) | ((argb & 255) << 16); }

struct CfRelease { void operator()(CFTypeRef p) const { if (p) CFRelease(p); } };
template<class T> using Ref = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;
using PathRef = std::shared_ptr<const CGPath>;
PathRef share(CGPathRef p) { return PathRef(p, [](CGPathRef q) { if (q) CGPathRelease(q); }); }

const CGBitmapInfo bgra_info = CGBitmapInfo(kCGImageAlphaPremultipliedFirst) | CGBitmapInfo(kCGBitmapByteOrder32Little);

CGColorSpaceRef rgb_space() {
    static CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return space;
}
CGColorRef cg_color(Word argb) {
    const CGFloat parts[]{((argb >> 16) & 255) / 255., ((argb >> 8) & 255) / 255.,
                          (argb & 255) / 255., (argb >> 24) / 255.};
    return CGColorCreate(rgb_space(), parts);
}

// ---------------------------------------------------------------- objects

struct Property {
    Word id{}; std::uint16_t type{};
    std::vector<Byte> value;
};

struct Image {
    int width{}, height{};
    Word format{format_32argb};
    double dpi_x{96}, dpi_y{96};
    std::vector<Word> pixels;     // premultiplied ARGB, top-down
    std::vector<Byte> indices;    // indexed formats only
    std::vector<Word> palette;    // ARGB entries
    Word palette_flags{};
    Guid raw{format_memory};
    std::map<Word, Property> properties;
    bool locked{};
    Va external{};        // caller-owned Scan0 buffer shared with the image
    int external_stride{};
    struct Lock { Va scan{}; int x{}, y{}, w{}, h{}; Word format{}, mode{}; int stride{}; bool owned{}; } lock;

    Image(int w, int h, Word f) : width(w), height(h), format(f), pixels(std::size_t(w) * h) {
        if (indexed()) indices.resize(std::size_t(w) * h);
    }
    bool indexed() const { return (format & 0x10000) != 0; }
    bool alpha() const { return (format & 0x40000) != 0; }
    Word& at(int x, int y) { return pixels[std::size_t(y) * width + x]; }
    // Expand indices after a palette or index change.
    void expand() {
        if (!indexed()) return;
        for (std::size_t i = 0; i < indices.size(); ++i)
            pixels[i] = indices[i] < palette.size() ? premultiply(palette[indices[i]]) : 0xff000000u;
    }
};

struct Brush {
    enum Kind { Solid = 0, Hatch = 1, Texture = 2, PathGradient = 3, Linear = 4 } kind{Solid};
    Word color{0xff000000u}, back{};
    int hatch{};
    PointF from{}, to{};
    Word end{};
};

struct Pen {
    Word color{0xff000000u};
    float width{1};
    Word unit{};
    int dash{}, start_cap{}, end_cap{}, join{};
    float miter{10};
    std::vector<float> pattern;
    std::optional<Brush> brush;
};

struct Path {
    std::vector<PointF> points;
    std::vector<Byte> types;  // PathPointType: 0 start, 1 line, 3 bezier, 0x80 close
    int fill{};               // FillModeAlternate (0) or FillModeWinding (1)
    bool open_figure{};

    void begin(PointF p) {
        if (!open_figure || points.empty()) {
            points.push_back(p);
            types.push_back(0);
            open_figure = true;
        } else if (points.back().x != p.x || points.back().y != p.y) {
            points.push_back(p);
            types.push_back(1);
        }
    }
    void line(PointF p) { begin(points.empty() || !open_figure ? p : points.back()); points.push_back(p); types.push_back(1); }
    void bezier(PointF a, PointF b, PointF c) {
        for (auto q : {a, b, c}) { points.push_back(q); types.push_back(3); }
    }
    void close() {
        if (!types.empty() && open_figure) types.back() |= 0x80;
        open_figure = false;
    }
};

struct Matrix { CGAffineTransform m{CGAffineTransformIdentity}; };

struct Family { std::u16string name; bool mono{}; };
struct Font {
    Family family;
    float size{};
    int style{};   // FontStyleBold 1, Italic 2, Underline 4, Strikeout 8
    Word unit{3};  // UnitPoint
};

struct Format {
    Word flags{}, language{};
    int align{}, line_align{}, trimming{1}, hotkey{};
    bool typographic{};
    std::vector<std::pair<int,int>> ranges;
};

// A region is a tree of combine operations over path leaves; no root is
// the infinite region. Ops follow CombineMode: 1 intersect, 2 union,
// 3 xor, 4 exclude (a minus b), plus 0 for empty and 6 for complement.
struct Region {
    struct Node {
        int op{-1};  // -1 is a path leaf
        PathRef path;
        bool even_odd{};
        std::shared_ptr<const Node> a, b;
    };
    std::shared_ptr<const Node> root;
    bool infinite() const { return !root; }

    static Region leaf(PathRef path, bool even_odd = false) {
        auto node = std::make_shared<Node>();
        node->path = std::move(path);
        node->even_odd = even_odd;
        return {std::move(node)};
    }
    static Region empty() { auto node = std::make_shared<Node>(); node->op = 0; return {std::move(node)}; }
    static Region join(int op, Region a, Region b = {}) {
        auto node = std::make_shared<Node>();
        node->op = op;
        node->a = std::move(a.root);
        node->b = std::move(b.root);
        return {std::move(node)};
    }
};

struct Attributes { int wrap{}; Word color{}; bool clamp{}; };

struct Graphics {
    Va dc{}, hwnd{};
    bool owned_dc{};    // obtained with GetDC and released on delete
    Va image{};
    CGAffineTransform world{CGAffineTransformIdentity};
    Word page_unit{1};  // UnitDisplay
    float page_scale{1};
    int smoothing{1}, interpolation{2}, compositing_mode{}, compositing_quality{}, text_hint{},
        pixel_offset{}, text_contrast{4};
    Region clip;        // device coordinates
    Va borrowed_dc{}, borrowed_bitmap{}, borrowed_old{}, borrowed_bits{};
    double dpi() const { return 96; }
    CGAffineTransform page() const {
        double scale = page_scale;
        switch (page_unit) {
        case 3: scale *= dpi() / 72; break;        // UnitPoint
        case 4: scale *= dpi(); break;             // UnitInch
        case 5: scale *= dpi() / 300; break;       // UnitDocument
        case 6: scale *= dpi() / 25.4; break;      // UnitMillimeter
        default: break;                            // World, Display, Pixel
        }
        return CGAffineTransformMakeScale(scale, scale);
    }
    CGAffineTransform device() const { return CGAffineTransformConcat(world, page()); }
    bool antialias() const { return smoothing == 2 || smoothing >= 4; }
};

using Object = std::variant<Image, Brush, Pen, Path, Matrix, Family, Font, Format, Region, Attributes, Graphics>;

// ---------------------------------------------------------------- geometry

void add_arc(Path& path, RectF r, float start, float sweep, bool connect) {
    const double rx = r.w / 2., ry = r.h / 2., cx = r.x + rx, cy = r.y + ry;
    sweep = std::clamp(sweep, -360.f, 360.f);
    const int pieces = std::max(1, int(std::ceil(std::abs(sweep) / 90.f)));
    const double step = sweep / pieces * std::numbers::pi / 180;
    double angle = start * std::numbers::pi / 180;
    auto at = [&](double a) { return PointF{float(cx + rx * std::cos(a)), float(cy + ry * std::sin(a))}; };
    if (connect) path.line(at(angle)); else path.begin(at(angle));
    for (int i = 0; i < pieces; ++i) {
        const double k = 4. / 3 * std::tan(step / 4);
        const double a0 = angle, a1 = angle + step;
        PointF c1{float(cx + rx * (std::cos(a0) - k * std::sin(a0))), float(cy + ry * (std::sin(a0) + k * std::cos(a0)))};
        PointF c2{float(cx + rx * (std::cos(a1) + k * std::sin(a1))), float(cy + ry * (std::sin(a1) - k * std::cos(a1)))};
        path.bezier(c1, c2, at(a1));
        angle = a1;
    }
}

CGMutablePathRef build(const Path& path) {
    auto p = CGPathCreateMutable();
    for (std::size_t i = 0; i < path.points.size();) {
        const auto type = path.types[i] & 7;
        const auto pt = path.points[i];
        if (type == 0) { CGPathMoveToPoint(p, nullptr, pt.x, pt.y); ++i; }
        else if (type == 3 && i + 2 < path.points.size()) {
            const auto b = path.points[i+1], c = path.points[i+2];
            CGPathAddCurveToPoint(p, nullptr, pt.x, pt.y, b.x, b.y, c.x, c.y);
            i += 2;
            if (path.types[i] & 0x80) CGPathCloseSubpath(p);
            ++i;
            continue;
        } else { CGPathAddLineToPoint(p, nullptr, pt.x, pt.y); ++i; }
        if (path.types[i-1] & 0x80) CGPathCloseSubpath(p);
    }
    return p;
}

PathRef rect_path(CGRect r, const CGAffineTransform* m = nullptr) { return share(CGPathCreateWithRect(r, m)); }

bool finite(float v) { return std::isfinite(v) && std::abs(v) < 1e9f; }

// ---------------------------------------------------------------- text

bool monospace_name(std::u16string_view name) {
    std::u16string lower(name);
    for (auto& ch : lower) if (ch >= u'A' && ch <= u'Z') ch += 32;
    for (auto key : {u"courier", u"consolas", u"mono", u"lucida console", u"fixedsys", u"terminal"})
        if (lower.find(key) != lower.npos) return true;
    return false;
}

Ref<CTFontRef> make_font(const Font& font, double pixels) {
    pixels = std::clamp(pixels, 0.5, 4096.);
    Ref<CFStringRef> name(CFStringCreateWithCharacters(nullptr,
        reinterpret_cast<const UniChar*>(font.family.name.data()), CFIndex(font.family.name.size())));
    Ref<CTFontRef> result(CTFontCreateWithName(name.get(), pixels, nullptr));
    bool matched = false;
    if (result) {
        Ref<CFStringRef> family(CTFontCopyFamilyName(result.get()));
        matched = family && CFStringCompare(family.get(), name.get(), kCFCompareCaseInsensitive) == kCFCompareEqualTo;
    }
    if (!matched) // CoreText owns substitution, as for every GDI font.
        result.reset(CTFontCreateUIFontForLanguage(font.family.mono ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem,
                                                   pixels, nullptr));
    CTFontSymbolicTraits traits = 0;
    if (font.style & 1) traits |= kCTFontTraitBold;
    if (font.style & 2) traits |= kCTFontTraitItalic;
    if (traits && result) {
        if (auto styled = CTFontCreateCopyWithSymbolicTraits(result.get(), 0, nullptr, traits, traits))
            result.reset(styled);
    }
    return result;
}

struct Layout {
    struct Line { std::size_t start, length; double width; Ref<CTLineRef> line; };
    std::vector<Line> lines;
    double ascent{}, descent{}, leading{}, height{}, width{};
    std::size_t fitted{};
};

std::u16string displayed(std::u16string_view text, int hotkey) {
    std::u16string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (hotkey && text[i] == u'&') {
            if (i + 1 < text.size() && text[i+1] == u'&') { out.push_back(u'&'); ++i; }
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

Layout layout(std::u16string_view text, CTFontRef font, double max_width, double max_height, const Format& format) {
    Layout result;
    result.ascent = CTFontGetAscent(font);
    result.descent = CTFontGetDescent(font);
    result.leading = CTFontGetLeading(font);
    const double spacing = result.ascent + result.descent + result.leading;
    const bool wrap = max_width > 0 && !(format.flags & 0x1000); // StringFormatFlagsNoWrap
    std::size_t start = 0;
    while (start <= text.size()) {
        auto end = text.find(u'\n', start);
        if (end == text.npos) end = text.size();
        std::size_t stop = end;
        if (stop > start && text[stop-1] == u'\r') --stop;
        std::u16string_view piece = text.substr(start, stop - start);
        Ref<CFStringRef> string(CFStringCreateWithCharacters(nullptr,
            reinterpret_cast<const UniChar*>(piece.data()), CFIndex(piece.size())));
        const void* keys[]{kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
        const void* values[]{font, kCFBooleanTrue};
        Ref<CFDictionaryRef> attributes(CFDictionaryCreate(nullptr, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        Ref<CFAttributedStringRef> attributed(CFAttributedStringCreate(nullptr, string.get(), attributes.get()));
        Ref<CTTypesetterRef> setter(CTTypesetterCreateWithAttributedString(attributed.get()));
        CFIndex offset = 0;
        do {
            CFIndex count = CFIndex(piece.size()) - offset;
            if (wrap && count > 0) count = std::max<CFIndex>(1, CTTypesetterSuggestLineBreak(setter.get(), offset, max_width));
            Ref<CTLineRef> line(CTTypesetterCreateLine(setter.get(), CFRangeMake(offset, count)));
            const double width = CTLineGetTypographicBounds(line.get(), nullptr, nullptr, nullptr)
                                 - CTLineGetTrailingWhitespaceWidth(line.get());
            if (max_height > 0 && !result.lines.empty() &&
                (result.lines.size() + 1) * spacing > max_height + .5 && !(format.flags & 0x2000)) // NoClip
                return result;
            result.lines.push_back({start + std::size_t(offset), std::size_t(count), width, std::move(line)});
            result.width = std::max(result.width, width);
            offset += count;
            result.fitted = start + std::size_t(offset) + (offset == CFIndex(piece.size()) ? end - stop : 0);
        } while (offset < CFIndex(piece.size()));
        if (end == text.size()) break;
        start = end + 1;
        result.fitted = start;
    }
    result.height = result.lines.size() * spacing;
    return result;
}

// ---------------------------------------------------------------- codecs

struct Encoder { Guid clsid, format; const char16_t *name, *extensions, *mime; };
constexpr Encoder encoders[]{
    {bmp_codec, format_bmp, u"Built-in BMP Codec", u"*.BMP;*.DIB;*.RLE", u"image/bmp"},
    {jpeg_codec, format_jpeg, u"Built-in JPEG Codec", u"*.JPG;*.JPEG;*.JPE;*.JFIF", u"image/jpeg"},
    {png_codec, format_png, u"Built-in PNG Codec", u"*.PNG", u"image/png"},
};
struct CodecInfo {
    Guid clsid, format;
    Va name, dll, description, extensions, mime;
    Word flags, version, signatures, signature_size;
    Va pattern, mask;
};
static_assert(sizeof(CodecInfo) == 104);

} // namespace

struct GdiPlus::Impl {
    Memory& memory;
    VirtualMemory& vm;
    Gui& gui;
    Files& files;
    RegisterService service;
    mutable std::recursive_mutex mutex;
    std::map<Va, Object> objects;
    Va next{0x7d0000010};
    Va hook{}, unhook{};
    unsigned started{};
    Va generic_default{}, generic_typographic{};
    std::map<std::pair<Va, Word>, Graphics> saved;
    Word saved_counter{};

    Impl(Memory& m, VirtualMemory& v, Gui& g, Files& f) : memory(m), vm(v), gui(g), files(f) {}

    // ------------------------------------------------------------ handles
    Va add(Object value) {
        const auto id = next;
        next += 16;
        objects.emplace(id, std::move(value));
        return id;
    }
    template<class T> T& get(Va id) {
        auto it = objects.find(id);
        if (!id || it == objects.end()) throw Failure{InvalidParameter};
        auto* value = std::get_if<T>(&it->second);
        if (!value) throw Failure{InvalidParameter};
        return *value;
    }
    template<class T> void drop(Va id) {
        get<T>(id);
        objects.erase(id);
    }
    void out(Va address, Va value) {
        if (!address) throw Failure{InvalidParameter};
        memory.write<Va>(address, value);
    }
    template<class T> Va publish(Call& c, unsigned index, T value) {
        const auto target = c.arg(index);
        if (!target) throw Failure{InvalidParameter};
        const auto id = add(Object(std::move(value)));
        memory.write<Va>(target, id);
        return Ok;
    }

    float real(Call& c, unsigned i) {
        const float v = c.fp<float>(i);
        if (!finite(v)) throw Failure{InvalidParameter};
        return v;
    }
    int integer(Call& c, unsigned i) { return int(Word(c.arg(i))); }

    std::vector<PointF> points(Call& c, unsigned at, unsigned count_at, bool integers, unsigned minimum) {
        const int count = integer(c, count_at);
        if (!c.arg(at) || count < int(minimum) || count > (1 << 20)) throw Failure{InvalidParameter};
        std::vector<PointF> result(count);
        if (integers) {
            std::vector<PointI> raw(count);
            memory.read(c.arg(at), raw.data(), raw.size() * sizeof(PointI));
            for (int i = 0; i < count; ++i) result[i] = {float(raw[i].x), float(raw[i].y)};
        } else memory.read(c.arg(at), result.data(), result.size() * sizeof(PointF));
        for (auto p : result) if (!finite(p.x) || !finite(p.y)) throw Failure{InvalidParameter};
        return result;
    }

    // ------------------------------------------------------------ images
    static void check_size(int w, int h) {
        if (w <= 0 || h <= 0 || w > max_side || h > max_side || std::int64_t(w) * h > (64 << 20) / 4)
            throw Failure{InvalidParameter};
    }

    static void default_palette(Image& image) {
        const auto bits = (image.format >> 8) & 255;
        image.palette.clear();
        if (bits == 1) image.palette = {0xff000000u, 0xffffffffu};
        else if (bits == 4) {
            constexpr Word colors[]{0x000000,0x800000,0x008000,0x808000,0x000080,0x800080,0x008080,0x808080,
                                    0xc0c0c0,0xff0000,0x00ff00,0xffff00,0x0000ff,0xff00ff,0x00ffff,0xffffff};
            for (auto v : colors) image.palette.push_back(0xff000000u | v);
        } else if (bits == 8) {
            // The halftone palette: a 6x6x6 cube followed by grays.
            for (int r = 0; r < 6; ++r) for (int g = 0; g < 6; ++g) for (int b = 0; b < 6; ++b)
                image.palette.push_back(0xff000000u | Word(r * 51) << 16 | Word(g * 51) << 8 | Word(b * 51));
            while (image.palette.size() < 256) {
                const Word v = Word((image.palette.size() - 216) * 255 / 39);
                image.palette.push_back(0xff000000u | v << 16 | v << 8 | v);
            }
        }
        image.expand();
    }

    static bool supported_format(Word f) {
        switch (f) {
        case format_1bpp: case format_4bpp: case format_8bpp: case format_24rgb: case format_32rgb:
        case format_32argb: case format_32pargb: case format_16rgb555: case format_16rgb565: return true;
        default: return false;
        }
    }

    // Convert a row from a guest buffer in `format` to premultiplied pixels.
    static void import_row(const Byte* p, Word format, std::span<Word> row, Image* indexed = nullptr, int y = 0, int x0 = 0) {
        const auto bits = (format >> 8) & 255;
        for (std::size_t i = 0; i < row.size(); ++i) {
            switch (format) {
            case format_24rgb: row[i] = 0xff000000u | Word(p[i*3+2]) << 16 | Word(p[i*3+1]) << 8 | p[i*3]; break;
            case format_32rgb: { Word v; std::memcpy(&v, p + i*4, 4); row[i] = v | 0xff000000u; break; }
            case format_32argb: { Word v; std::memcpy(&v, p + i*4, 4); row[i] = premultiply(v); break; }
            case format_32pargb: { Word v; std::memcpy(&v, p + i*4, 4); row[i] = v; break; }
            case format_16rgb555: case format_16rgb565: {
                std::uint16_t v; std::memcpy(&v, p + i*2, 2);
                const bool six = format == format_16rgb565;
                const Word r = six ? (v >> 11) & 31 : (v >> 10) & 31, g = six ? (v >> 5) & 63 : (v >> 5) & 31, b = v & 31;
                row[i] = 0xff000000u | ((r * 255 / 31) << 16) | ((g * 255 / (six ? 63 : 31)) << 8) | (b * 255 / 31);
                break;
            }
            default: {
                const std::size_t bit = i * bits;
                const Byte index = Byte((p[bit / 8] >> (8 - bits - bit % 8)) & ((1u << bits) - 1));
                if (indexed) {
                    indexed->indices[std::size_t(y) * indexed->width + x0 + i] = index;
                    row[i] = index < indexed->palette.size() ? premultiply(indexed->palette[index]) : 0xff000000u;
                }
            }
            }
        }
    }

    static void export_row(Byte* p, Word format, std::span<const Word> row, const Image* indexed = nullptr, int y = 0, int x0 = 0) {
        const auto bits = (format >> 8) & 255;
        for (std::size_t i = 0; i < row.size(); ++i) {
            const auto v = row[i];
            switch (format) {
            case format_24rgb: {
                const auto s = unpremultiply(v);
                p[i*3] = Byte(s); p[i*3+1] = Byte(s >> 8); p[i*3+2] = Byte(s >> 16); break;
            }
            case format_32rgb: { const Word s = unpremultiply(v) | 0xff000000u; std::memcpy(p + i*4, &s, 4); break; }
            case format_32argb: { const Word s = unpremultiply(v); std::memcpy(p + i*4, &s, 4); break; }
            case format_32pargb: std::memcpy(p + i*4, &v, 4); break;
            case format_16rgb555: case format_16rgb565: {
                const auto s = unpremultiply(v);
                const Word r = (s >> 16) & 255, g = (s >> 8) & 255, b = s & 255;
                const std::uint16_t out = format == format_16rgb565
                    ? std::uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3))
                    : std::uint16_t((r >> 3) << 10 | (g >> 3) << 5 | (b >> 3));
                std::memcpy(p + i*2, &out, 2);
                break;
            }
            default: {
                const Byte index = indexed ? indexed->indices[std::size_t(y) * indexed->width + x0 + i] : 0;
                const std::size_t bit = i * bits;
                const int shift = int(8 - bits - bit % 8);
                p[bit / 8] = Byte((p[bit / 8] & ~(((1u << bits) - 1) << shift)) | (index << shift));
            }
            }
        }
    }

    static int row_bytes(int width, Word format) { return (width * int((format >> 8) & 255) + 7) / 8; }

    // A bitmap created over a caller's Scan0 buffer shares that memory:
    // read it before every use and write drawing results back.
    void sync_in(Image& image) {
        if (!image.external) return;
        std::vector<Byte> line(row_bytes(image.width, image.format));
        for (int y = 0; y < image.height; ++y) {
            memory.read(image.external + Va(std::int64_t(y) * image.external_stride), line.data(), line.size());
            import_row(line.data(), image.format, {&image.at(0, y), std::size_t(image.width)}, &image, y, 0);
        }
    }
    void sync_out(Image& image) {
        if (!image.external) return;
        std::vector<Byte> line(row_bytes(image.width, image.format));
        for (int y = 0; y < image.height; ++y) {
            export_row(line.data(), image.format, {&image.at(0, y), std::size_t(image.width)}, &image, y, 0);
            memory.write(image.external + Va(std::int64_t(y) * image.external_stride), line.data(), line.size());
        }
    }

    static int stride_of(int width, Word format) { return (width * int((format >> 8) & 255) + 31) / 32 * 4; }

    Image decode(std::span<const Byte> data) {
        imaging::Surface decoded;
        Guid raw = format_bmp;
        auto status = imaging::decode_bmp(data, decoded);
        if (status == imaging::Decode::Unknown) { raw = format_jpeg; status = imaging::decode_jpeg(data, decoded); }
        if (status == imaging::Decode::Unknown) {
            imaging::Image png;
            raw = format_png;
            status = imaging::decode_png(data, png);
            if (status == imaging::Decode::Success) {
                decoded.layout = imaging::Layout::Bgra32;
                decoded.width = png.width;
                decoded.height = png.height;
                decoded.bytes = std::move(png.bgra);
            }
        }
        if (status == imaging::Decode::TooLarge) throw Failure{OutOfMemory};
        if (status != imaging::Decode::Success) throw Failure{UnknownImageFormat};
        check_size(int(decoded.width), int(decoded.height));
        const bool alpha = decoded.layout == imaging::Layout::Bgra32;
        Image image(int(decoded.width), int(decoded.height), alpha ? format_32argb : format_24rgb);
        if (decoded.layout == imaging::Layout::Gray8) image.format = format_8bpp;
        image.raw = raw;
        image.dpi_x = decoded.dpi_x > 0 ? decoded.dpi_x : 96;
        image.dpi_y = decoded.dpi_y > 0 ? decoded.dpi_y : 96;
        const std::size_t count = std::size_t(image.width) * image.height;
        for (std::size_t i = 0; i < count; ++i) {
            const Byte* p;
            switch (decoded.layout) {
            case imaging::Layout::Bgr24: p = &decoded.bytes[i*3]; image.pixels[i] = 0xff000000u | Word(p[2]) << 16 | Word(p[1]) << 8 | p[0]; break;
            case imaging::Layout::Bgr32: p = &decoded.bytes[i*4]; image.pixels[i] = 0xff000000u | Word(p[2]) << 16 | Word(p[1]) << 8 | p[0]; break;
            case imaging::Layout::Bgra32: p = &decoded.bytes[i*4]; image.pixels[i] = premultiply(Word(p[3]) << 24 | Word(p[2]) << 16 | Word(p[1]) << 8 | p[0]); break;
            case imaging::Layout::Gray8: {
                const Word v = decoded.bytes[i];
                image.indices[i] = Byte(v);
                image.pixels[i] = 0xff000000u | v << 16 | v << 8 | v;
                break;
            }
            }
        }
        if (decoded.layout == imaging::Layout::Gray8) {
            image.palette.resize(256);
            for (Word v = 0; v < 256; ++v) image.palette[v] = 0xff000000u | v << 16 | v << 8 | v;
            image.palette_flags = 2; // PaletteFlagsGrayScale
        }
        return image;
    }

    std::vector<Byte> encode(const Image& image, const Guid& clsid) {
        imaging::Image raster;
        raster.width = unsigned(image.width);
        raster.height = unsigned(image.height);
        raster.bgra.resize(std::size_t(image.width) * image.height * 4);
        for (std::size_t i = 0; i < image.pixels.size(); ++i) {
            const auto v = unpremultiply(image.pixels[i]);
            std::memcpy(&raster.bgra[i*4], &v, 4);
        }
        std::vector<Byte> output;
        imaging::Encode status;
        if (clsid == png_codec) status = imaging::encode_png(raster, image.dpi_x, image.dpi_y, output);
        else if (clsid == bmp_codec) status = imaging::encode_bmp(raster, image.dpi_x, image.dpi_y, image.alpha(), output);
        else if (clsid == jpeg_codec) status = imaging::encode_jpeg(raster, image.dpi_x, image.dpi_y, false, output);
        else throw Failure{UnknownImageFormat};
        if (status == imaging::Encode::TooLarge) throw Failure{OutOfMemory};
        if (status != imaging::Encode::Success) throw Failure{GenericError};
        return output;
    }

    // Read an entire caller-owned IStream through its own Read method. No
    // lock is held across the call, which may be guest code.
    std::vector<Byte> read_stream(Call& c, Va stream) {
        if (!stream) throw Failure{InvalidParameter};
        constexpr Va chunk = 65536;
        const auto buffer = vm.allocate(chunk + 8);
        if (!buffer) throw Failure{OutOfMemory};
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, buffer};
        const auto read = memory.read<Va>(memory.read<Va>(stream) + 3 * sizeof(Va));
        std::vector<Byte> data;
        for (unsigned calls = 0; calls < 8192; ++calls) {
            memory.write<Word>(buffer, 0);
            const std::array<Va, 4> args{stream, buffer + 8, chunk, buffer};
            const auto hr = Word(c.callback(read, args));
            if (hr >> 31) throw Failure{Win32Error};
            const auto count = memory.read<Word>(buffer);
            if (count > chunk || data.size() + count > imaging::encoded_limit) throw Failure{OutOfMemory};
            const auto start = data.size();
            data.resize(start + count);
            if (count) memory.read(buffer + 8, data.data() + start, count);
            if (!count || hr == 1) return data;
        }
        throw Failure{Win32Error};
    }

    void write_stream(Call& c, Va stream, std::span<const Byte> data) {
        if (!stream) throw Failure{InvalidParameter};
        const auto write = memory.read<Va>(memory.read<Va>(stream) + 4 * sizeof(Va));
        constexpr std::size_t chunk = 65536;
        const auto buffer = vm.allocate(chunk + 8);
        if (!buffer) throw Failure{OutOfMemory};
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, buffer};
        for (std::size_t done = 0; done < data.size();) {
            const auto n = std::min(chunk, data.size() - done);
            memory.write(buffer + 8, data.data() + done, n);
            memory.write<Word>(buffer, 0);
            const std::array<Va, 4> args{stream, buffer + 8, n, buffer};
            const auto hr = Word(c.callback(write, args));
            if (hr >> 31) throw Failure{Win32Error};
            const auto wrote = memory.read<Word>(buffer);
            if (!wrote || wrote > n) throw Failure{Win32Error};
            done += wrote;
        }
    }

    std::vector<Byte> read_file(Call& c, Va name) {
        try {
            auto file = files.open(stream_files::name(c, name), stream_files::read, 1, 3);
            const auto size = file->size();
            if (size > imaging::encoded_limit) throw Failure{OutOfMemory};
            std::vector<Byte> data(size);
            for (std::size_t done = 0; done < size;) {
                const auto n = file->read_at(data.data() + done, std::min<std::size_t>(size - done, 65536), done);
                if (!n) throw Failure{Win32Error};
                done += n;
            }
            return data;
        } catch (const FileError& e) {
            c.error(e.code);
            throw Failure{e.code == 2 || e.code == 3 ? FileNotFound : Win32Error};
        }
    }

    void write_file(Call& c, Va name, std::span<const Byte> data) {
        try {
            auto file = files.open(stream_files::name(c, name), stream_files::write, 0, 2); // CREATE_ALWAYS
            for (std::size_t done = 0; done < data.size();) {
                const auto n = file->write_at(data.data() + done, data.size() - done, done);
                if (!n) throw Failure{Win32Error};
                done += n;
            }
        } catch (const FileError& e) {
            c.error(e.code);
            throw Failure{e.code == 5 ? AccessDenied : Win32Error};
        }
    }

    // ------------------------------------------------------------ rendering
    using Draw = std::function<void(CGContextRef)>;

    // Pixel centres are at integer coordinates unless PixelOffsetModeHalf or
    // HighQuality is set, so strokes (and anti-aliased fills) shift by half.
    static double offset(const Graphics& g, bool stroke) {
        if (g.pixel_offset == 2 || g.pixel_offset == 4) return 0;
        return stroke || g.antialias() ? .5 : 0;
    }

    void prepare(CGContextRef ctx, const Graphics& g, bool stroke, double origin_x, double origin_y) {
        CGContextSetShouldAntialias(ctx, g.antialias());
        CGContextSetAllowsAntialiasing(ctx, true);
        CGContextSetInterpolationQuality(ctx, g.interpolation == 5 || g.interpolation == 3 ? kCGInterpolationNone
                                            : g.interpolation >= 6 || g.interpolation == 2 ? kCGInterpolationHigh
                                            : kCGInterpolationDefault);
        if (g.compositing_mode == 1) CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        const double shift = offset(g, stroke);
        CGContextTranslateCTM(ctx, origin_x + shift, origin_y + shift);
        apply_clip(ctx, g.clip);
        CGContextConcatCTM(ctx, g.device());
    }

    // Run one primitive against the target. `box` is in device pixels.
    Status render(Va graphics, CGRect box, bool stroke, const Draw& draw) {
        auto& g = get<Graphics>(graphics);
        if (g.borrowed_dc) throw Failure{ObjectBusy};
        if (g.image) {
            auto& image = get<Image>(g.image);
            if (image.locked) throw Failure{WrongState};
            sync_in(image);
            Ref<CGContextRef> ctx(CGBitmapContextCreate(image.pixels.data(), image.width, image.height, 8,
                std::size_t(image.width) * 4, rgb_space(), bgra_info));
            if (!ctx) throw Failure{OutOfMemory};
            CGContextTranslateCTM(ctx.get(), 0, image.height);
            CGContextScaleCTM(ctx.get(), 1, -1);
            prepare(ctx.get(), g, stroke, 0, 0);
            draw(ctx.get());
            CGContextFlush(ctx.get());
            if (!image.alpha() && !image.indexed())
                for (auto& p : image.pixels) p = unpremultiply(p) | 0xff000000u;
            sync_out(image);
            return Ok;
        }
        bool rendered = false;
        const bool found = gui.with_dc(g.dc, [&](const gdi::Target& dc, gdi::Bitmaps& bitmaps) {
            const auto area = dc.surface->area();
            const double dx = dc.mapping.origin.x + dc.mapping.viewport.x - dc.mapping.window.x;
            const double dy = dc.mapping.origin.y + dc.mapping.viewport.y - dc.mapping.window.y;
            Rect r = area;
            if (!CGRectIsInfinite(box) && !CGRectIsNull(box)) {
                const auto b = CGRectInset(CGRectOffset(box, dx, dy), -2, -2);
                if (!(std::abs(b.origin.x) < 1e8 && std::abs(b.origin.y) < 1e8 &&
                      b.size.width < 1e8 && b.size.height < 1e8)) return;
                r = {std::max(area.left, int(std::floor(CGRectGetMinX(b)))), std::max(area.top, int(std::floor(CGRectGetMinY(b)))),
                     std::min(area.right, int(std::ceil(CGRectGetMaxX(b)))), std::min(area.bottom, int(std::ceil(CGRectGetMaxY(b))))};
            }
            if (r.empty()) { rendered = true; return; }
            const int w = r.right - r.left, h = r.bottom - r.top;
            std::vector<Word> pixels(std::size_t(w) * h);
            std::vector<offscreen::Color> row(w);
            for (int y = 0; y < h; ++y) {
                const Rect line{r.left, r.top + y, r.right, r.top + y + 1};
                if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line, row, false);
                else dc.surface->read(line, row);
                for (int x = 0; x < w; ++x) pixels[std::size_t(y) * w + x] = from_colorref(row[x]);
            }
            Ref<CGContextRef> ctx(CGBitmapContextCreate(pixels.data(), w, h, 8, std::size_t(w) * 4, rgb_space(),
                                                        bgra_info));
            if (!ctx) return;
            CGContextTranslateCTM(ctx.get(), 0, h);
            CGContextScaleCTM(ctx.get(), 1, -1);
            prepare(ctx.get(), g, stroke, dx - r.left, dy - r.top);
            draw(ctx.get());
            CGContextFlush(ctx.get());
            for (auto clip : dc.clip) {
                const Rect part{std::max(clip.left, r.left), std::max(clip.top, r.top),
                                std::min(clip.right, r.right), std::min(clip.bottom, r.bottom)};
                if (part.empty()) continue;
                std::vector<offscreen::Color> out(part.right - part.left);
                for (int y = part.top; y < part.bottom; ++y) {
                    for (int x = part.left; x < part.right; ++x) {
                        const auto v = unpremultiply(pixels[std::size_t(y - r.top) * w + x - r.left]);
                        out[x - part.left] = to_colorref(v) | 0xff000000u;
                    }
                    const Rect line{part.left, y, part.right, y + 1};
                    if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line, out, true);
                    else dc.surface->write(line, out);
                }
            }
            rendered = true;
        });
        if (!found) throw Failure{Win32Error};
        if (!rendered) throw Failure{ValueOverflow};
        return Ok;
    }

    static CGRect device_box(const Graphics& g, CGRect world, double margin) {
        if (CGRectIsNull(world)) return world;
        auto box = CGRectApplyAffineTransform(world, g.device());
        return CGRectInset(box, -margin, -margin);
    }

    void set_fill(CGContextRef ctx, const Brush& brush) {
        Ref<CGColorRef> color(cg_color(brush.color));
        CGContextSetFillColorWithColor(ctx, color.get());
    }

    // Fill the current path with a brush, including hatched and linear
    // gradient brushes. The context's path is consumed.
    void fill_path(CGContextRef ctx, CGPathRef path, bool even_odd, const Brush& brush) {
        if (brush.kind == Brush::Solid || brush.kind == Brush::Texture || brush.kind == Brush::PathGradient) {
            set_fill(ctx, brush);
            CGContextAddPath(ctx, path);
            if (even_odd) CGContextEOFillPath(ctx); else CGContextFillPath(ctx);
            return;
        }
        CGContextSaveGState(ctx);
        CGContextAddPath(ctx, path);
        if (even_odd) CGContextEOClip(ctx); else CGContextClip(ctx);
        const auto bounds = CGPathGetBoundingBox(path);
        if (brush.kind == Brush::Linear) {
            Ref<CGColorRef> a(cg_color(brush.color)), b(cg_color(brush.end));
            const void* colors[]{a.get(), b.get()};
            Ref<CFArrayRef> list(CFArrayCreate(nullptr, colors, 2, &kCFTypeArrayCallBacks));
            Ref<CGGradientRef> gradient(CGGradientCreateWithColors(rgb_space(), list.get(), nullptr));
            CGContextDrawLinearGradient(ctx, gradient.get(), CGPointMake(brush.from.x, brush.from.y),
                CGPointMake(brush.to.x, brush.to.y), kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
        } else {
            // HatchStyle 0-5 are line hatches on an 8-pixel lattice; the
            // remaining styles are drawn as their foreground coverage.
            Ref<CGColorRef> back(cg_color(brush.back)), fore(cg_color(brush.color));
            CGContextSetFillColorWithColor(ctx, back.get());
            CGContextFillRect(ctx, bounds);
            if (brush.hatch <= 5) {
                CGContextSetStrokeColorWithColor(ctx, fore.get());
                CGContextSetLineWidth(ctx, 1);
                const double x0 = std::floor(CGRectGetMinX(bounds) / 8) * 8, y0 = std::floor(CGRectGetMinY(bounds) / 8) * 8;
                const double x1 = CGRectGetMaxX(bounds) + 8, y1 = CGRectGetMaxY(bounds) + 8;
                const int h = brush.hatch;
                if (h == 0 || h == 4) for (double y = y0; y < y1; y += 8) { CGContextMoveToPoint(ctx, x0, y + .5); CGContextAddLineToPoint(ctx, x1, y + .5); }
                if (h == 1 || h == 4) for (double x = x0; x < x1; x += 8) { CGContextMoveToPoint(ctx, x + .5, y0); CGContextAddLineToPoint(ctx, x + .5, y1); }
                const double span = (x1 - x0) + (y1 - y0);
                if (h == 2 || h == 5) for (double d = -span; d < span; d += 8) { CGContextMoveToPoint(ctx, x0 + d, y0); CGContextAddLineToPoint(ctx, x0 + d + span, y0 + span); }
                if (h == 3 || h == 5) for (double d = 0; d < 2 * span; d += 8) { CGContextMoveToPoint(ctx, x0 + d, y0); CGContextAddLineToPoint(ctx, x0 + d - span, y0 + span); }
                CGContextStrokePath(ctx);
            } else {
                const double share = brush.hatch >= 6 && brush.hatch <= 17 ? std::min(0.9, 0.05 * (brush.hatch - 5) + 0.05) : 0.5;
                const Word fa = brush.color >> 24;
                Word mixed = Word(fa * share) << 24 | (brush.color & 0xffffff);
                Ref<CGColorRef> tint(cg_color(mixed));
                CGContextSetFillColorWithColor(ctx, tint.get());
                CGContextFillRect(ctx, bounds);
            }
        }
        CGContextRestoreGState(ctx);
    }

    void apply_pen(CGContextRef ctx, const Pen& pen) {
        Ref<CGColorRef> color(cg_color(pen.brush ? pen.brush->color : pen.color));
        CGContextSetStrokeColorWithColor(ctx, color.get());
        CGContextSetLineWidth(ctx, pen.width > 0 ? pen.width : 1);
        CGContextSetLineCap(ctx, pen.start_cap == 2 ? kCGLineCapRound : pen.start_cap == 1 ? kCGLineCapSquare : kCGLineCapButt);
        CGContextSetLineJoin(ctx, pen.join == 2 ? kCGLineJoinRound : pen.join == 1 ? kCGLineJoinBevel : kCGLineJoinMiter);
        CGContextSetMiterLimit(ctx, std::max(1.f, pen.miter));
        const double w = pen.width > 0 ? pen.width : 1;
        std::vector<CGFloat> dashes;
        switch (pen.dash) {
        case 1: dashes = {3 * w, w}; break;                      // DashStyleDash
        case 2: dashes = {w, w}; break;                          // DashStyleDot
        case 3: dashes = {3 * w, w, w, w}; break;                // DashStyleDashDot
        case 4: dashes = {3 * w, w, w, w, w, w}; break;          // DashStyleDashDotDot
        case 5: for (auto v : pen.pattern) dashes.push_back(v * w); break;
        default: break;
        }
        if (!dashes.empty()) CGContextSetLineDash(ctx, 0, dashes.data(), dashes.size());
    }

    // A cosmetic (zero-width) pen stays one device pixel wide.
    void stroke_path(CGContextRef ctx, CGPathRef path, const Pen& pen) {
        apply_pen(ctx, pen);
        if (pen.width <= 0) {
            const auto m = CGContextGetCTM(ctx);
            const double scale = std::sqrt(std::abs(m.a * m.d - m.b * m.c));
            CGContextSetLineWidth(ctx, scale > 0 ? 1 / scale : 1);
        }
        CGContextAddPath(ctx, path);
        CGContextStrokePath(ctx);
    }

    Status draw_path(Va graphics, Va pen_id, CGPathRef path) {
        auto pen = get<Pen>(pen_id);
        const auto& g = get<Graphics>(graphics);
        auto box = CGPathGetBoundingBox(path);
        const double width = std::max(1.f, pen.width) * std::max(1., std::sqrt(std::abs(g.device().a * g.device().d)));
        return render(graphics, device_box(g, box, width + pen.miter + 2), true, [&](CGContextRef ctx) {
            stroke_path(ctx, path, pen);
        });
    }

    Status fill(Va graphics, Va brush_id, CGPathRef path, bool even_odd) {
        auto brush = get<Brush>(brush_id);
        const auto& g = get<Graphics>(graphics);
        return render(graphics, device_box(g, CGPathGetBoundingBox(path), 2), false, [&](CGContextRef ctx) {
            fill_path(ctx, path, even_odd, brush);
        });
    }

    Ref<CGImageRef> cg_image(const Image& image, std::optional<CGRect> source = {}) {
        Ref<CFDataRef> data(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(image.pixels.data()),
                                         CFIndex(image.pixels.size() * 4)));
        Ref<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(data.get()));
        Ref<CGImageRef> result(CGImageCreate(image.width, image.height, 8, 32, std::size_t(image.width) * 4, rgb_space(),
            bgra_info, provider.get(), nullptr, false,
            kCGRenderingIntentDefault));
        if (!result) throw Failure{OutOfMemory};
        if (source) {
            auto cropped = CGImageCreateWithImageInRect(result.get(), *source);
            if (!cropped) throw Failure{InvalidParameter};
            result.reset(cropped);
        }
        return result;
    }

    Status draw_image(Va graphics, Va image_id, RectF dst, RectF src) {
        auto& image = get<Image>(image_id);
        if (image.locked) throw Failure{WrongState};
        if (graphics && get<Graphics>(graphics).image == image_id) throw Failure{ObjectBusy};
        sync_in(image);
        if (!dst.w || !dst.h || !src.w || !src.h) return Ok;
        // Normalize negative extents to mirroring.
        bool flip_x = (dst.w < 0) != (src.w < 0), flip_y = (dst.h < 0) != (src.h < 0);
        auto norm = [](RectF r) {
            if (r.w < 0) { r.x += r.w; r.w = -r.w; }
            if (r.h < 0) { r.y += r.h; r.h = -r.h; }
            return r;
        };
        dst = norm(dst); src = norm(src);
        const CGRect whole = CGRectMake(0, 0, image.width, image.height);
        const CGRect wanted = CGRectMake(src.x, src.y, src.w, src.h);
        const CGRect visible = CGRectIntersection(whole, wanted);
        if (CGRectIsNull(visible) || CGRectIsEmpty(visible)) return Ok;
        // Map the visible part of the source onto the corresponding part of dst.
        const double sx = dst.w / src.w, sy = dst.h / src.h;
        CGRect target = CGRectMake(dst.x + (CGRectGetMinX(visible) - src.x) * sx, dst.y + (CGRectGetMinY(visible) - src.y) * sy,
                                   CGRectGetWidth(visible) * sx, CGRectGetHeight(visible) * sy);
        if (flip_x) target.origin.x = dst.x + dst.w - (target.origin.x - dst.x) - target.size.width;
        if (flip_y) target.origin.y = dst.y + dst.h - (target.origin.y - dst.y) - target.size.height;
        auto picture = cg_image(image, CGRectIntegral(visible));
        const auto& g = get<Graphics>(graphics);
        return render(graphics, device_box(g, target, 2), false, [&](CGContextRef ctx) {
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, target.origin.x + (flip_x ? target.size.width : 0),
                                  target.origin.y + (flip_y ? 0 : target.size.height));
            CGContextScaleCTM(ctx, flip_x ? -1 : 1, flip_y ? 1 : -1);
            CGContextDrawImage(ctx, CGRectMake(0, 0, target.size.width, target.size.height), picture.get());
            CGContextRestoreGState(ctx);
        });
    }

    // ------------------------------------------------------------ fonts
    double em_pixels(const Font& font, const Graphics* g) {
        const double dpi = g ? g->dpi() : 96;
        double pixels = font.size;
        switch (font.unit) {
        case 3: pixels = font.size * dpi / 72; break;
        case 4: pixels = font.size * dpi; break;
        case 5: pixels = font.size * dpi / 300; break;
        case 6: pixels = font.size * dpi / 25.4; break;
        default: break;
        }
        return pixels;
    }
    // Font size in the graphics' world units.
    double em_world(const Font& font, const Graphics& g) {
        if (font.unit == 0) return font.size; // UnitWorld
        const auto page = g.page();
        return em_pixels(font, &g) / (page.a ? page.a : 1);
    }

    Format format_or_default(Va id) {
        if (!id) return {};
        return get<Format>(id);
    }

    struct Placed {
        Layout layout;
        Ref<CTFontRef> font;
        RectF box;
        std::vector<double> x;
        double top{}, spacing{};
        std::u16string text;
    };

    Placed place(Va graphics, Call& c, Va string, int length, Va font_id, RectF rect, Va format_id) {
        if (!string) throw Failure{InvalidParameter};
        std::u16string text;
        if (length < 0) text = c.wide(string);
        else {
            text.resize(std::size_t(length));
            if (length) memory.read(string, text.data(), text.size() * 2);
        }
        const auto& g = get<Graphics>(graphics);
        const auto& font = get<Font>(font_id);
        const auto format = format_or_default(format_id);
        Placed placed;
        placed.text = displayed(text, format.hotkey);
        const double em = em_world(font, g);
        placed.font = make_font(font, em);
        if (!placed.font) throw Failure{GenericError};
        const double pad = format.typographic ? 0 : em / 6;
        const double avail = rect.w > 0 ? std::max(0.0, rect.w - 2 * pad) : 0;
        placed.layout = layout(placed.text, placed.font.get(), avail, rect.h, format);
        const auto& lay = placed.layout;
        placed.spacing = lay.ascent + lay.descent + lay.leading;
        const double width = lay.width + 2 * pad, height = lay.height;
        auto aligned = [](int how, double start, double extent, double size) {
            return how == 1 ? start + (extent - size) / 2 : how == 2 ? start + extent - size : start;
        };
        double top = rect.h > 0 ? aligned(format.line_align, rect.y, rect.h, height)
                                : format.line_align == 1 ? rect.y - height / 2 : format.line_align == 2 ? rect.y - height : rect.y;
        double left = rect.w > 0 ? aligned(format.align, rect.x, rect.w, width)
                                 : format.align == 1 ? rect.x - width / 2 : format.align == 2 ? rect.x - width : rect.x;
        placed.top = top;
        for (const auto& line : lay.lines) {
            const double line_width = line.width + 2 * pad;
            double x = rect.w > 0 ? aligned(format.align, rect.x, rect.w, line_width)
                                  : format.align == 1 ? rect.x - line_width / 2 : format.align == 2 ? rect.x - line_width : rect.x;
            placed.x.push_back(x + pad);
        }
        placed.box = {float(left), float(top), float(width), float(height)};
        return placed;
    }

    // ------------------------------------------------------------ regions
    using Node = Region::Node;
    static bool contains(const Node* node, CGPoint p) {
        if (!node) return true;
        switch (node->op) {
        case -1: return CGPathContainsPoint(node->path.get(), nullptr, p, node->even_odd);
        case 0: return false;
        case 1: return contains(node->a.get(), p) && contains(node->b.get(), p);
        case 2: return contains(node->a.get(), p) || contains(node->b.get(), p);
        case 3: return contains(node->a.get(), p) != contains(node->b.get(), p);
        case 4: return contains(node->a.get(), p) && !contains(node->b.get(), p);
        default: return !contains(node->a.get(), p);
        }
    }
    static CGRect bounds(const Node* node) {
        constexpr double huge = 4194304;
        if (!node) return CGRectMake(-huge, -huge, 2 * huge, 2 * huge);
        switch (node->op) {
        case -1: return CGPathGetPathBoundingBox(node->path.get());
        case 0: return CGRectNull;
        case 1: return CGRectIntersection(bounds(node->a.get()), bounds(node->b.get()));
        case 2: case 3: return CGRectUnion(bounds(node->a.get()), bounds(node->b.get()));
        case 4: return bounds(node->a.get());
        default: return bounds(nullptr);
        }
    }
    static std::shared_ptr<const Node> transformed(const std::shared_ptr<const Node>& node, const CGAffineTransform& m) {
        if (!node) return node;
        auto copy = std::make_shared<Node>(*node);
        if (node->path) copy->path = share(CGPathCreateCopyByTransformingPath(node->path.get(), &m));
        copy->a = transformed(node->a, m);
        copy->b = transformed(node->b, m);
        return copy;
    }
    // A leaf or an intersection of leaves clips with paths directly.
    static bool simple(const Node* node, std::vector<const Node*>& leaves) {
        if (!node) return true;
        if (node->op == -1) { leaves.push_back(node); return true; }
        return node->op == 1 && simple(node->a.get(), leaves) && simple(node->b.get(), leaves);
    }

    static CGRect region_bounds(const Region& region) {
        const auto box = bounds(region.root.get());
        return CGRectIsNull(box) ? CGRectZero : box;
    }
    static bool region_contains(const Region& region, CGPoint p) { return contains(region.root.get(), p); }
    static Region transformed(const Region& region, CGAffineTransform m) { return {transformed(region.root, m)}; }

    // Clip a bitmap context to a region given in its current user space.
    // Other combinations become a coverage mask sampled at pixel centres.
    static void apply_clip(CGContextRef ctx, const Region& region) {
        std::vector<const Node*> leaves;
        if (region.root && region.root->op == 0) { CGContextClipToRect(ctx, CGRectZero); return; }
        if (simple(region.root.get(), leaves)) {
            for (auto leaf : leaves) {
                CGContextAddPath(ctx, leaf->path.get());
                if (leaf->even_odd) CGContextEOClip(ctx); else CGContextClip(ctx);
            }
            return;
        }
        const auto w = CGBitmapContextGetWidth(ctx), h = CGBitmapContextGetHeight(ctx);
        if (!w || !h) return;
        const auto ctm = CGContextGetCTM(ctx);
        const auto inverse = CGAffineTransformInvert(ctm);
        std::vector<Byte> coverage(w * h);
        for (std::size_t row = 0; row < h; ++row)
            for (std::size_t col = 0; col < w; ++col) {
                const auto p = CGPointApplyAffineTransform(CGPointMake(col + .5, h - row - .5), inverse);
                coverage[row * w + col] = contains(region.root.get(), p) ? 255 : 0;
            }
        Ref<CGColorSpaceRef> gray(CGColorSpaceCreateDeviceGray());
        Ref<CFDataRef> data(CFDataCreate(nullptr, coverage.data(), CFIndex(coverage.size())));
        Ref<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(data.get()));
        Ref<CGImageRef> mask(CGImageCreate(w, h, 8, 8, w, gray.get(), kCGImageAlphaNone, provider.get(),
                                           nullptr, false, kCGRenderingIntentDefault));
        CGContextConcatCTM(ctx, inverse);
        CGContextClipToMask(ctx, CGRectMake(0, 0, w, h), mask.get());
        CGContextConcatCTM(ctx, ctm);
    }

    static void combine(Region& target, const Region& other, int mode) {
        switch (mode) {
        case 0: target = other; break; // CombineModeReplace
        case 1: // Intersect
            if (target.infinite()) target = other;
            else if (!other.infinite()) target = Region::join(1, target, other);
            break;
        case 2: // Union
            target = target.infinite() || other.infinite() ? Region{} : Region::join(2, target, other);
            break;
        case 3: // Xor
            if (target.infinite() && other.infinite()) target = Region::empty();
            else if (target.infinite()) target = Region::join(6, other);
            else if (other.infinite()) target = Region::join(6, target);
            else target = Region::join(3, target, other);
            break;
        case 4: // Exclude: target minus other
            if (other.infinite()) target = Region::empty();
            else target = target.infinite() ? Region::join(6, other) : Region::join(4, target, other);
            break;
        case 5: // Complement: other minus target
            if (target.infinite()) target = Region::empty();
            else target = other.infinite() ? Region::join(6, target) : Region::join(4, other, target);
            break;
        default: throw Failure{InvalidParameter};
        }
    }

    Va make_hrgn(const Region& region) {
        if (region.infinite()) return 0;
        auto api = [&](std::string_view name, std::initializer_list<Va> args) {
            std::vector<Va> list(args);
            Call nested(memory, list);
            return gui.dispatch(name, nested).value_or(0);
        };
        const auto box = CGRectIntegral(region_bounds(region));
        const auto result = api("CreateRectRgn", {0, 0, 0, 0});
        if (!result || CGRectIsEmpty(box)) return result;
        const int x0 = int(CGRectGetMinX(box)), x1 = int(CGRectGetMaxX(box));
        const int y0 = int(CGRectGetMinY(box)), y1 = int(CGRectGetMaxY(box));
        if (std::int64_t(x1 - x0) * (y1 - y0) > (1 << 22)) {
            api("DeleteObject", {result});
            return api("CreateRectRgn", {Va(x0), Va(y0), Va(x1), Va(y1)});
        }
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1;) {
                while (x < x1 && !region_contains(region, CGPointMake(x + .5, y + .5))) ++x;
                const int start = x;
                while (x < x1 && region_contains(region, CGPointMake(x + .5, y + .5))) ++x;
                if (x > start) {
                    const auto piece = api("CreateRectRgn", {Va(start), Va(y), Va(x), Va(y + 1)});
                    api("CombineRgn", {result, result, piece, 2}); // RGN_OR
                    api("DeleteObject", {piece});
                }
            }
        }
        return result;
    }

    // ------------------------------------------------------------ dispatch
    Va invoke(std::string_view n, Call& c);
};

namespace {
// Flat API names grouped by family. Every name here has a handler.
constexpr std::string_view names[]{
    "GdiplusStartup", "GdiplusShutdown", "GdipAlloc", "GdipFree", "GdiplusNotificationHook", "GdiplusNotificationUnhook",
    // graphics
    "GdipCreateFromHDC", "GdipCreateFromHDC2", "GdipCreateFromHWND", "GdipDeleteGraphics", "GdipGetImageGraphicsContext",
    "GdipGetDC", "GdipReleaseDC", "GdipSetSmoothingMode", "GdipGetSmoothingMode", "GdipSetInterpolationMode",
    "GdipGetInterpolationMode", "GdipSetCompositingQuality", "GdipGetCompositingQuality", "GdipSetCompositingMode",
    "GdipGetCompositingMode", "GdipSetTextRenderingHint", "GdipGetTextRenderingHint", "GdipSetPixelOffsetMode",
    "GdipGetPixelOffsetMode", "GdipSetTextContrast", "GdipSetPageUnit", "GdipGetPageUnit", "GdipSetPageScale",
    "GdipGetPageScale", "GdipGetDpiX", "GdipGetDpiY", "GdipSetWorldTransform", "GdipGetWorldTransform",
    "GdipResetWorldTransform", "GdipRotateWorldTransform", "GdipScaleWorldTransform", "GdipTranslateWorldTransform",
    "GdipMultiplyWorldTransform", "GdipGetClip", "GdipSetClipRect", "GdipSetClipRectI", "GdipSetClipRegion",
    "GdipSetClipPath", "GdipSetClipGraphics", "GdipResetClip", "GdipGetClipBounds", "GdipGetClipBoundsI",
    "GdipIsClipEmpty", "GdipTranslateClip", "GdipTranslateClipI", "GdipGetVisibleClipBounds", "GdipGetVisibleClipBoundsI",
    "GdipSaveGraphics", "GdipRestoreGraphics", "GdipFlush", "GdipGraphicsClear", "GdipCreateBitmapFromGraphics",
    "GdipSetRenderingOrigin",
    // drawing
    "GdipDrawLine", "GdipDrawLineI", "GdipDrawLines", "GdipDrawLinesI", "GdipDrawBezier", "GdipDrawBezierI",
    "GdipDrawRectangle", "GdipDrawRectangleI", "GdipDrawRectangles", "GdipDrawRectanglesI", "GdipFillRectangle",
    "GdipFillRectangleI", "GdipFillRectangles", "GdipFillRectanglesI", "GdipDrawEllipse", "GdipDrawEllipseI",
    "GdipFillEllipse", "GdipFillEllipseI", "GdipDrawPolygon", "GdipDrawPolygonI", "GdipFillPolygon", "GdipFillPolygonI",
    "GdipFillPolygon2", "GdipFillPolygon2I", "GdipDrawArc", "GdipDrawArcI", "GdipDrawPie", "GdipDrawPieI",
    "GdipFillPie", "GdipFillPieI", "GdipDrawPath", "GdipFillPath", "GdipFillRegion",
    "GdipDrawImage", "GdipDrawImageI", "GdipDrawImageRect", "GdipDrawImageRectI", "GdipDrawImageRectRect",
    "GdipDrawImageRectRectI", "GdipDrawImagePointRect", "GdipDrawImagePointRectI",
    "GdipDrawString", "GdipMeasureString", "GdipMeasureCharacterRanges",
    // paths
    "GdipCreatePath", "GdipCreatePath2", "GdipCreatePath2I", "GdipDeletePath", "GdipClonePath", "GdipResetPath",
    "GdipStartPathFigure", "GdipClosePathFigure", "GdipClosePathFigures", "GdipAddPathLine", "GdipAddPathLineI",
    "GdipAddPathLine2", "GdipAddPathLine2I", "GdipAddPathBezier", "GdipAddPathBezierI", "GdipAddPathBeziers",
    "GdipAddPathBeziersI", "GdipAddPathArc", "GdipAddPathArcI", "GdipAddPathRectangle", "GdipAddPathRectangleI",
    "GdipAddPathRectangles", "GdipAddPathRectanglesI", "GdipAddPathEllipse", "GdipAddPathEllipseI",
    "GdipAddPathPolygon", "GdipAddPathPolygonI", "GdipAddPathPie", "GdipAddPathPieI", "GdipAddPathPath",
    "GdipGetPointCount", "GdipGetPathPoints", "GdipGetPathPointsI", "GdipGetPathTypes", "GdipGetPathFillMode",
    "GdipSetPathFillMode", "GdipGetPathWorldBounds", "GdipGetPathWorldBoundsI", "GdipTransformPath",
    "GdipWindingModeOutline", "GdipFlattenPath", "GdipIsVisiblePathPoint", "GdipIsVisiblePathPointI",
    // brushes and pens
    "GdipCreateSolidFill", "GdipSetSolidFillColor", "GdipGetSolidFillColor", "GdipDeleteBrush", "GdipCloneBrush",
    "GdipGetBrushType", "GdipCreateHatchBrush", "GdipGetHatchStyle", "GdipGetHatchForegroundColor",
    "GdipGetHatchBackgroundColor", "GdipCreateLineBrush", "GdipCreateLineBrushI", "GdipCreateLineBrushFromRect",
    "GdipCreateLineBrushFromRectI", "GdipGetLineColors", "GdipSetLineColors",
    "GdipCreatePen1", "GdipCreatePen2", "GdipDeletePen", "GdipClonePen", "GdipSetPenWidth", "GdipGetPenWidth",
    "GdipSetPenColor", "GdipGetPenColor", "GdipSetPenDashStyle", "GdipGetPenDashStyle", "GdipSetPenLineCap197819",
    "GdipSetPenStartCap", "GdipSetPenEndCap", "GdipSetPenLineJoin", "GdipSetPenMiterLimit", "GdipSetPenDashArray",
    "GdipGetPenUnit", "GdipSetPenBrushFill", "GdipGetPenBrushFill",
    // images
    "GdipLoadImageFromStream", "GdipLoadImageFromFile", "GdipCreateBitmapFromStream", "GdipCreateBitmapFromFile",
    "GdipLoadImageFromStreamICM", "GdipLoadImageFromFileICM", "GdipCreateBitmapFromStreamICM", "GdipCreateBitmapFromFileICM",
    "GdipCreateBitmapFromScan0", "GdipCreateBitmapFromHBITMAP", "GdipCreateHBITMAPFromBitmap", "GdipCreateBitmapFromGdiDib",
    "GdipCreateBitmapFromHICON", "GdipCreateHICONFromBitmap", "GdipCloneImage", "GdipCloneBitmapArea",
    "GdipCloneBitmapAreaI", "GdipDisposeImage", "GdipGetImageWidth", "GdipGetImageHeight", "GdipGetImageDimension",
    "GdipGetImageBounds", "GdipGetImagePixelFormat", "GdipGetImageType", "GdipGetImageFlags", "GdipGetImageRawFormat",
    "GdipGetImageHorizontalResolution", "GdipGetImageVerticalResolution", "GdipBitmapSetResolution",
    "GdipBitmapLockBits", "GdipBitmapUnlockBits", "GdipBitmapGetPixel", "GdipBitmapSetPixel",
    "GdipGetImagePalette", "GdipSetImagePalette", "GdipGetImagePaletteSize", "GdipImageGetFrameCount",
    "GdipImageGetFrameDimensionsCount", "GdipImageGetFrameDimensionsList", "GdipImageSelectActiveFrame",
    "GdipGetPropertyCount", "GdipGetPropertyIdList", "GdipGetPropertyItemSize", "GdipGetPropertyItem",
    "GdipSetPropertyItem", "GdipRemovePropertyItem", "GdipGetPropertySize", "GdipImageRotateFlip",
    "GdipGetImageEncodersSize", "GdipGetImageEncoders", "GdipGetImageDecodersSize", "GdipGetImageDecoders",
    "GdipSaveImageToStream", "GdipSaveImageToFile", "GdipGetEncoderParameterListSize",
    "GdipCreateImageAttributes", "GdipCloneImageAttributes", "GdipDisposeImageAttributes",
    "GdipSetImageAttributesWrapMode", "GdipSetImageAttributesColorMatrix", "GdipSetImageAttributesColorKeys",
    "GdipGetImageThumbnail",
    // fonts and text
    "GdipCreateFontFamilyFromName", "GdipDeleteFontFamily", "GdipCloneFontFamily", "GdipGetFamilyName",
    "GdipGetGenericFontFamilySansSerif", "GdipGetGenericFontFamilySerif", "GdipGetGenericFontFamilyMonospace",
    "GdipIsStyleAvailable", "GdipGetEmHeight", "GdipGetCellAscent", "GdipGetCellDescent", "GdipGetLineSpacing",
    "GdipCreateFont", "GdipCreateFontFromDC", "GdipCreateFontFromLogfontA", "GdipCreateFontFromLogfontW",
    "GdipDeleteFont", "GdipCloneFont", "GdipGetFamily", "GdipGetFontStyle", "GdipGetFontSize", "GdipGetFontUnit",
    "GdipGetFontHeight", "GdipGetFontHeightGivenDPI", "GdipGetLogFontA", "GdipGetLogFontW",
    "GdipCreateStringFormat", "GdipStringFormatGetGenericDefault", "GdipStringFormatGetGenericTypographic",
    "GdipCloneStringFormat", "GdipDeleteStringFormat", "GdipSetStringFormatAlign", "GdipGetStringFormatAlign",
    "GdipSetStringFormatLineAlign", "GdipGetStringFormatLineAlign", "GdipSetStringFormatTrimming",
    "GdipGetStringFormatTrimming", "GdipSetStringFormatFlags", "GdipGetStringFormatFlags",
    "GdipSetStringFormatHotkeyPrefix", "GdipGetStringFormatHotkeyPrefix",
    "GdipSetStringFormatMeasurableCharacterRanges", "GdipGetStringFormatMeasurableCharacterRangeCount",
    // regions
    "GdipCreateRegion", "GdipCreateRegionRect", "GdipCreateRegionRectI", "GdipCreateRegionPath", "GdipCreateRegionHrgn",
    "GdipCloneRegion", "GdipDeleteRegion", "GdipSetInfinite", "GdipSetEmpty", "GdipCombineRegionRect",
    "GdipCombineRegionRectI", "GdipCombineRegionPath", "GdipCombineRegionRegion", "GdipTranslateRegion",
    "GdipTranslateRegionI", "GdipGetRegionBounds", "GdipGetRegionBoundsI", "GdipGetRegionHRgn", "GdipIsEmptyRegion",
    "GdipIsInfiniteRegion", "GdipIsVisibleRegionPoint", "GdipIsVisibleRegionPointI",
    // matrices
    "GdipCreateMatrix", "GdipCreateMatrix2", "GdipCreateMatrix3", "GdipCreateMatrix3I", "GdipCloneMatrix",
    "GdipDeleteMatrix", "GdipSetMatrixElements", "GdipGetMatrixElements", "GdipMultiplyMatrix", "GdipTranslateMatrix",
    "GdipScaleMatrix", "GdipRotateMatrix", "GdipShearMatrix", "GdipInvertMatrix", "GdipTransformMatrixPoints",
    "GdipTransformMatrixPointsI", "GdipVectorTransformMatrixPoints", "GdipIsMatrixIdentity", "GdipIsMatrixInvertible",
};
} // namespace

Va GdiPlus::Impl::invoke(std::string_view n, Call& c) {
    // ---------------------------------------------------------- startup
    if (n == "GdiplusStartup") {
        if (!c.arg(0) || !c.arg(1)) return InvalidParameter;
        struct Input { Word version, pad; Va callback; Word suppress_thread, suppress_codecs; };
        const auto input = memory.read<Input>(c.arg(1));
        if (input.version < 1 || input.version > 3) return UnsupportedGdiplusVersion;
        if (input.suppress_thread) {
            if (!c.arg(2)) return InvalidParameter;
            std::lock_guard lock(mutex);
            if (!hook && service) {
                hook = service("GdiplusNotificationHook");
                unhook = service("GdiplusNotificationUnhook");
            }
            memory.write<Va>(c.arg(2), hook);
            memory.write<Va>(c.arg(2) + 8, unhook);
        }
        std::lock_guard lock(mutex);
        memory.write<Va>(c.arg(0), 0x6764690000ull + ++started);
        return Ok;
    }
    if (n == "GdiplusShutdown") { std::lock_guard lock(mutex); if (started) --started; return 0; }
    if (n == "GdiplusNotificationHook") {
        if (!c.arg(0)) return InvalidParameter;
        memory.write<Va>(c.arg(0), 0x6764697400ull);
        return Ok;
    }
    if (n == "GdiplusNotificationUnhook") return 0;
    if (n == "GdipAlloc") return c.arg(0) ? vm.allocate(c.arg(0)) : 0;
    if (n == "GdipFree") { if (c.arg(0)) vm.release(c.arg(0)); return 0; }

    // ---------------------------------------------------------- streams
    // These read guest IStreams or files before taking the object lock.
    if (n.starts_with("GdipLoadImageFrom") || n.starts_with("GdipCreateBitmapFromStream") ||
        n.starts_with("GdipCreateBitmapFromFile")) {
        if (!c.arg(1)) return InvalidParameter;
        memory.write<Va>(c.arg(1), 0);
        const bool file = n.find("File") != n.npos;
        auto data = file ? read_file(c, c.arg(0)) : read_stream(c, c.arg(0));
        auto image = decode(data);
        std::lock_guard lock(mutex);
        return publish(c, 1, std::move(image));
    }
    if (n == "GdipSaveImageToStream" || n == "GdipSaveImageToFile") {
        if (!c.arg(1) || !c.arg(2)) return InvalidParameter;
        const auto clsid = memory.read<Guid>(c.arg(2));
        std::vector<Byte> data;
        {
            std::lock_guard lock(mutex);
            auto& image = get<Image>(c.arg(0));
            if (image.locked) return WrongState;
            sync_in(image);
            data = encode(image, clsid);
        }
        if (n == "GdipSaveImageToFile") write_file(c, c.arg(1), data);
        else write_stream(c, c.arg(1), data);
        return Ok;
    }

    std::lock_guard lock(mutex);
    auto graphics_state = [&](auto member, bool set, int low, int high) -> Va {
        auto& g = get<Graphics>(c.arg(0));
        if (set) {
            const int v = integer(c, 1);
            if (v < low || v > high) return InvalidParameter;
            g.*member = v;
        } else {
            if (!c.arg(1)) return InvalidParameter;
            memory.write<int>(c.arg(1), g.*member);
        }
        return Ok;
    };

    // ---------------------------------------------------------- graphics
    if (n == "GdipCreateFromHDC" || n == "GdipCreateFromHDC2") {
        const unsigned out_index = n.ends_with('2') ? 2 : 1;
        if (!c.arg(out_index)) return InvalidParameter;
        memory.write<Va>(c.arg(out_index), 0);
        if (!gui.with_dc(c.arg(0), [](const gdi::Target&, gdi::Bitmaps&) {})) return OutOfMemory;
        Graphics g;
        g.dc = c.arg(0);
        return publish(c, out_index, std::move(g));
    }
    if (n == "GdipCreateFromHWND") {
        if (!c.arg(1)) return InvalidParameter;
        memory.write<Va>(c.arg(1), 0);
        const std::array<Va, 1> args{c.arg(0)};
        Call nested(memory, args);
        const auto dc = gui.dispatch("GetDC", nested).value_or(0);
        if (!dc) return OutOfMemory;
        Graphics g;
        g.dc = dc;
        g.hwnd = c.arg(0);
        g.owned_dc = true;
        return publish(c, 1, std::move(g));
    }
    if (n == "GdipDeleteGraphics") {
        auto& g = get<Graphics>(c.arg(0));
        if (g.owned_dc) {
            const std::array<Va, 2> args{g.hwnd, g.dc};
            Call nested(memory, args);
            gui.dispatch("ReleaseDC", nested);
        }
        for (auto it = saved.begin(); it != saved.end();)
            it = it->first.first == c.arg(0) ? saved.erase(it) : std::next(it);
        objects.erase(c.arg(0));
        return Ok;
    }
    if (n == "GdipGetImageGraphicsContext") {
        if (!c.arg(1)) return InvalidParameter;
        memory.write<Va>(c.arg(1), 0);
        auto& image = get<Image>(c.arg(0));
        if (image.indexed()) return OutOfMemory; // indexed images cannot be drawn on
        if (image.locked) return WrongState;
        Graphics g;
        g.image = c.arg(0);
        return publish(c, 1, std::move(g));
    }
    if (n == "GdipGetDC") {
        auto& g = get<Graphics>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        if (g.borrowed_dc) return ObjectBusy;
        if (g.dc) { g.borrowed_dc = g.dc; memory.write<Va>(c.arg(1), g.dc); return Ok; }
        // A bitmap graphics lends a memory DC whose DIB section mirrors the
        // pixels; GdipReleaseDC copies GDI's changes back.
        auto& image = get<Image>(g.image);
        sync_in(image);
        auto api = [&](std::string_view name, std::vector<Va> args) {
            Call nested(memory, args);
            return gui.dispatch(name, nested).value_or(0);
        };
        const auto scratch = vm.allocate(48);
        if (!scratch) return OutOfMemory;
        struct Header { Word size; int width, height; std::uint16_t planes, depth; Word compression, length; int xres, yres; Word used, important; };
        memory.write(scratch, Header{40, image.width, -image.height, 1, 32, 0, 0, 0, 0, 0, 0});
        const auto dc = api("CreateCompatibleDC", {0});
        const auto section = dc ? api("CreateDIBSection", {dc, scratch, 0, scratch + 40, 0, 0}) : 0;
        const auto bits = section ? memory.read<Va>(scratch + 40) : 0;
        vm.release(scratch);
        if (!bits) { if (dc) api("DeleteDC", {dc}); return OutOfMemory; }
        std::vector<Word> opaque(image.pixels.size());
        for (std::size_t i = 0; i < opaque.size(); ++i) opaque[i] = unpremultiply(image.pixels[i]) & 0xffffff;
        memory.write(bits, opaque.data(), opaque.size() * 4);
        g.borrowed_old = api("SelectObject", {dc, section});
        g.borrowed_dc = dc;
        g.borrowed_bitmap = section;
        g.borrowed_bits = bits;
        memory.write<Va>(c.arg(1), dc);
        return Ok;
    }
    if (n == "GdipReleaseDC") {
        auto& g = get<Graphics>(c.arg(0));
        if (!g.borrowed_dc || g.borrowed_dc != c.arg(1)) return InvalidParameter;
        if (g.image) {
            auto& image = get<Image>(g.image);
            std::vector<Word> drawn(image.pixels.size());
            memory.read(g.borrowed_bits, drawn.data(), drawn.size() * 4);
            for (std::size_t i = 0; i < drawn.size(); ++i) {
                const auto before = unpremultiply(image.pixels[i]);
                if ((before & 0xffffff) != (drawn[i] & 0xffffff)) image.pixels[i] = 0xff000000u | (drawn[i] & 0xffffff);
            }
            sync_out(image);
            auto api = [&](std::string_view name, std::vector<Va> args) {
                Call nested(memory, args);
                return gui.dispatch(name, nested).value_or(0);
            };
            api("SelectObject", {g.borrowed_dc, g.borrowed_old});
            api("DeleteObject", {g.borrowed_bitmap});
            api("DeleteDC", {g.borrowed_dc});
        }
        g.borrowed_dc = g.borrowed_bitmap = g.borrowed_old = g.borrowed_bits = 0;
        return Ok;
    }
    if (n == "GdipSetSmoothingMode") return graphics_state(&Graphics::smoothing, true, 0, 6);
    if (n == "GdipGetSmoothingMode") return graphics_state(&Graphics::smoothing, false, 0, 0);
    if (n == "GdipSetInterpolationMode") return graphics_state(&Graphics::interpolation, true, 0, 7);
    if (n == "GdipGetInterpolationMode") return graphics_state(&Graphics::interpolation, false, 0, 0);
    if (n == "GdipSetCompositingQuality") return graphics_state(&Graphics::compositing_quality, true, 0, 4);
    if (n == "GdipGetCompositingQuality") return graphics_state(&Graphics::compositing_quality, false, 0, 0);
    if (n == "GdipSetCompositingMode") return graphics_state(&Graphics::compositing_mode, true, 0, 1);
    if (n == "GdipGetCompositingMode") return graphics_state(&Graphics::compositing_mode, false, 0, 0);
    if (n == "GdipSetTextRenderingHint") return graphics_state(&Graphics::text_hint, true, 0, 5);
    if (n == "GdipGetTextRenderingHint") return graphics_state(&Graphics::text_hint, false, 0, 0);
    if (n == "GdipSetPixelOffsetMode") return graphics_state(&Graphics::pixel_offset, true, 0, 4);
    if (n == "GdipGetPixelOffsetMode") return graphics_state(&Graphics::pixel_offset, false, 0, 0);
    if (n == "GdipSetTextContrast") return graphics_state(&Graphics::text_contrast, true, 0, 12);
    if (n == "GdipSetRenderingOrigin") { get<Graphics>(c.arg(0)); return Ok; }
    if (n == "GdipFlush") { get<Graphics>(c.arg(0)); return Ok; }
    if (n == "GdipSetPageUnit") {
        auto& g = get<Graphics>(c.arg(0));
        const auto unit = Word(c.arg(1));
        if (unit == 0 || unit > 6) return InvalidParameter; // UnitWorld is not a page unit
        g.page_unit = unit;
        return Ok;
    }
    if (n == "GdipGetPageUnit") { memory.write<Word>(c.arg(1), get<Graphics>(c.arg(0)).page_unit); return Ok; }
    if (n == "GdipSetPageScale") {
        const float v = real(c, 1);
        if (v <= 0 || v > 1e9f) return InvalidParameter;
        get<Graphics>(c.arg(0)).page_scale = v;
        return Ok;
    }
    if (n == "GdipGetPageScale") { memory.write<float>(c.arg(1), get<Graphics>(c.arg(0)).page_scale); return Ok; }
    if (n == "GdipGetDpiX" || n == "GdipGetDpiY") {
        auto& g = get<Graphics>(c.arg(0));
        double dpi = g.dpi();
        if (g.image) { auto& im = get<Image>(g.image); dpi = n.ends_with('X') ? im.dpi_x : im.dpi_y; }
        memory.write<float>(c.arg(1), float(dpi));
        return Ok;
    }
    auto order = [&](CGAffineTransform& target, CGAffineTransform op, Word how) -> Va {
        if (how > 1) return InvalidParameter;
        target = how == 0 ? CGAffineTransformConcat(op, target) : CGAffineTransformConcat(target, op);
        return Ok;
    };
    if (n == "GdipSetWorldTransform") { get<Graphics>(c.arg(0)).world = get<Matrix>(c.arg(1)).m; return Ok; }
    if (n == "GdipGetWorldTransform") { get<Matrix>(c.arg(1)).m = get<Graphics>(c.arg(0)).world; return Ok; }
    if (n == "GdipResetWorldTransform") { get<Graphics>(c.arg(0)).world = CGAffineTransformIdentity; return Ok; }
    if (n == "GdipTranslateWorldTransform")
        return order(get<Graphics>(c.arg(0)).world, CGAffineTransformMakeTranslation(real(c, 1), real(c, 2)), Word(c.arg(3)));
    if (n == "GdipScaleWorldTransform")
        return order(get<Graphics>(c.arg(0)).world, CGAffineTransformMakeScale(real(c, 1), real(c, 2)), Word(c.arg(3)));
    if (n == "GdipRotateWorldTransform")
        return order(get<Graphics>(c.arg(0)).world, CGAffineTransformMakeRotation(real(c, 1) * std::numbers::pi / 180), Word(c.arg(2)));
    if (n == "GdipMultiplyWorldTransform")
        return order(get<Graphics>(c.arg(0)).world, get<Matrix>(c.arg(1)).m, Word(c.arg(2)));

    // Clips live in device space. Queries return them in world units.
    auto set_clip = [&](Graphics& g, Region region, Word mode) -> Va {
        if (mode > 5) return InvalidParameter;
        combine(g.clip, transformed(region, g.device()), int(mode));
        return Ok;
    };
    auto world_clip = [&](const Graphics& g) { return transformed(g.clip, CGAffineTransformInvert(g.device())); };
    if (n == "GdipSetClipRect" || n == "GdipSetClipRectI") {
        auto& g = get<Graphics>(c.arg(0));
        const bool ints = n.ends_with('I');
        auto v = [&](unsigned i) { return ints ? double(integer(c, i)) : double(real(c, i)); };
        auto r = Region::leaf(rect_path(CGRectStandardize(CGRectMake(v(1), v(2), v(3), v(4)))));
        return set_clip(g, r, Word(c.arg(5)));
    }
    if (n == "GdipSetClipRegion") return set_clip(get<Graphics>(c.arg(0)), get<Region>(c.arg(1)), Word(c.arg(2)));
    if (n == "GdipSetClipPath") {
        const auto& path = get<Path>(c.arg(1));
        auto r = Region::leaf(share(build(path)), path.fill == 0);
        return set_clip(get<Graphics>(c.arg(0)), r, Word(c.arg(2)));
    }
    if (n == "GdipSetClipGraphics") {
        auto other = get<Graphics>(c.arg(1)).clip;
        auto& g = get<Graphics>(c.arg(0));
        if (Word(c.arg(2)) > 5) return InvalidParameter;
        combine(g.clip, other, int(c.arg(2)));
        return Ok;
    }
    if (n == "GdipResetClip") { get<Graphics>(c.arg(0)).clip = {}; return Ok; }
    if (n == "GdipGetClip") { get<Region>(c.arg(1)) = world_clip(get<Graphics>(c.arg(0))); return Ok; }
    if (n == "GdipTranslateClip" || n == "GdipTranslateClipI") {
        auto& g = get<Graphics>(c.arg(0));
        const bool ints = n.ends_with('I');
        const double dx = ints ? integer(c, 1) : real(c, 1), dy = ints ? integer(c, 2) : real(c, 2);
        auto world = world_clip(g);
        world = transformed(world, CGAffineTransformMakeTranslation(dx, dy));
        g.clip = transformed(world, g.device());
        return Ok;
    }
    if (n.starts_with("GdipGetClipBounds") || n.starts_with("GdipGetVisibleClipBounds") || n == "GdipIsClipEmpty") {
        auto& g = get<Graphics>(c.arg(0));
        CGRect device = region_bounds(g.clip);
        if (n.starts_with("GdipGetVisible")) {
            CGRect surface = CGRectZero;
            if (g.image) { auto& im = get<Image>(g.image); surface = CGRectMake(0, 0, im.width, im.height); }
            else gui.with_dc(g.dc, [&](const gdi::Target& dc, gdi::Bitmaps&) {
                CGRect box = CGRectNull;
                for (auto r : dc.clip) box = CGRectUnion(box, CGRectMake(r.left, r.top, r.right - r.left, r.bottom - r.top));
                surface = CGRectIsNull(box) ? CGRectZero : box;
            });
            device = CGRectIntersection(device, surface);
            if (CGRectIsNull(device)) device = CGRectZero;
        }
        if (!c.arg(1)) return InvalidParameter;
        if (n == "GdipIsClipEmpty") {
            memory.write<Word>(c.arg(1), !g.clip.infinite() && CGRectIsEmpty(device));
            return Ok;
        }
        const auto box = g.clip.infinite() && !n.starts_with("GdipGetVisible")
                             ? device : CGRectApplyAffineTransform(device, CGAffineTransformInvert(g.device()));
        if (n.ends_with('I')) memory.write(c.arg(1), RectI{int(std::floor(box.origin.x)), int(std::floor(box.origin.y)),
                                                          int(std::ceil(box.size.width)), int(std::ceil(box.size.height))});
        else memory.write(c.arg(1), RectF{float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)});
        return Ok;
    }
    if (n == "GdipSaveGraphics" || n == "GdipRestoreGraphics") {
        auto& g = get<Graphics>(c.arg(0));
        if (n == "GdipSaveGraphics") {
            if (!c.arg(1)) return InvalidParameter;
            const Word state = ++saved_counter;
            saved[{c.arg(0), state}] = g;
            memory.write<Word>(c.arg(1), state);
            return Ok;
        }
        auto it = saved.find({c.arg(0), Word(c.arg(1))});
        if (it == saved.end()) return Ok; // GDI+ ignores an unknown state
        const auto keep_dc = g.borrowed_dc;
        g = it->second;
        g.borrowed_dc = keep_dc;
        // Restoring discards states saved after this one.
        for (auto next = saved.begin(); next != saved.end();)
            next = next->first.first == c.arg(0) && next->first.second >= Word(c.arg(1)) ? saved.erase(next) : std::next(next);
        return Ok;
    }
    if (n == "GdipGraphicsClear") {
        const Word color = Word(c.arg(1));
        auto& g = get<Graphics>(c.arg(0));
        auto saved = g.world;
        g.world = CGAffineTransformIdentity;
        const auto status = render(c.arg(0), CGRectInfinite, false, [&](CGContextRef ctx) {
            CGContextSetBlendMode(ctx, kCGBlendModeCopy);
            Ref<CGColorRef> fill(cg_color(color));
            CGContextSetFillColorWithColor(ctx, fill.get());
            CGContextFillRect(ctx, CGRectMake(-1e7, -1e7, 2e7, 2e7));
        });
        get<Graphics>(c.arg(0)).world = saved;
        return status;
    }
    if (n == "GdipCreateBitmapFromGraphics") {
        const int w = integer(c, 0), h = integer(c, 1);
        check_size(w, h);
        get<Graphics>(c.arg(2));
        return publish(c, 3, Image(w, h, format_32pargb));
    }

    // ---------------------------------------------------------- drawing
    if (n == "GdipDrawLine" || n == "GdipDrawLineI") {
        const bool ints = n.ends_with('I');
        auto v = [&](unsigned i) { return ints ? double(integer(c, i)) : double(real(c, i)); };
        auto path = CGPathCreateMutable();
        CGPathMoveToPoint(path, nullptr, v(2), v(3));
        CGPathAddLineToPoint(path, nullptr, v(4), v(5));
        auto shared = share(path);
        return draw_path(c.arg(0), c.arg(1), shared.get());
    }
    if (n == "GdipDrawLines" || n == "GdipDrawLinesI" || n == "GdipDrawPolygon" || n == "GdipDrawPolygonI" ||
        n == "GdipDrawBezier" || n == "GdipDrawBezierI") {
        const bool ints = n.ends_with('I');
        std::vector<PointF> pts;
        if (n.starts_with("GdipDrawBezier")) {
            for (unsigned i = 0; i < 4; ++i)
                pts.push_back(ints ? PointF{float(integer(c, 2 + 2*i)), float(integer(c, 3 + 2*i))}
                                   : PointF{real(c, 2 + 2*i), real(c, 3 + 2*i)});
        } else pts = points(c, 2, 3, ints, 2);
        auto path = CGPathCreateMutable();
        CGPathMoveToPoint(path, nullptr, pts[0].x, pts[0].y);
        if (n.starts_with("GdipDrawBezier"))
            CGPathAddCurveToPoint(path, nullptr, pts[1].x, pts[1].y, pts[2].x, pts[2].y, pts[3].x, pts[3].y);
        else for (std::size_t i = 1; i < pts.size(); ++i) CGPathAddLineToPoint(path, nullptr, pts[i].x, pts[i].y);
        if (n.starts_with("GdipDrawPolygon")) CGPathCloseSubpath(path);
        auto shared = share(path);
        return draw_path(c.arg(0), c.arg(1), shared.get());
    }
    auto rect_args = [&](unsigned first, bool ints) {
        auto v = [&](unsigned i) { return ints ? double(integer(c, i)) : double(real(c, i)); };
        return CGRectMake(v(first), v(first + 1), v(first + 2), v(first + 3));
    };
    auto rect_list = [&](bool ints) {
        const int count = integer(c, 3);
        if (!c.arg(2) || count <= 0 || count > (1 << 20)) throw Failure{InvalidParameter};
        std::vector<CGRect> result;
        for (int i = 0; i < count; ++i) {
            if (ints) { auto r = memory.read<RectI>(c.arg(2) + i * 16); result.push_back(CGRectMake(r.x, r.y, r.w, r.h)); }
            else { auto r = memory.read<RectF>(c.arg(2) + i * 16); result.push_back(CGRectMake(r.x, r.y, r.w, r.h)); }
        }
        return result;
    };
    if (n == "GdipDrawRectangle" || n == "GdipDrawRectangleI" || n == "GdipDrawRectangles" || n == "GdipDrawRectanglesI") {
        const bool ints = n.ends_with('I');
        auto rects = n.find("Rectangles") != n.npos ? rect_list(ints) : std::vector<CGRect>{rect_args(2, ints)};
        auto path = CGPathCreateMutable();
        for (auto r : rects) if (r.size.width >= 0 && r.size.height >= 0) CGPathAddRect(path, nullptr, r);
        auto shared = share(path);
        return draw_path(c.arg(0), c.arg(1), shared.get());
    }
    if (n == "GdipFillRectangle" || n == "GdipFillRectangleI" || n == "GdipFillRectangles" || n == "GdipFillRectanglesI") {
        const bool ints = n.ends_with('I');
        auto rects = n.find("Rectangles") != n.npos ? rect_list(ints) : std::vector<CGRect>{rect_args(2, ints)};
        auto path = CGPathCreateMutable();
        for (auto r : rects) if (r.size.width > 0 && r.size.height > 0) CGPathAddRect(path, nullptr, r);
        auto shared = share(path);
        return fill(c.arg(0), c.arg(1), shared.get(), false);
    }
    if (n == "GdipDrawEllipse" || n == "GdipDrawEllipseI" || n == "GdipFillEllipse" || n == "GdipFillEllipseI") {
        auto path = share(CGPathCreateWithEllipseInRect(CGRectStandardize(rect_args(2, n.ends_with('I'))), nullptr));
        return n.starts_with("GdipDraw") ? draw_path(c.arg(0), c.arg(1), path.get()) : fill(c.arg(0), c.arg(1), path.get(), false);
    }
    if (n.starts_with("GdipFillPolygon")) {
        const bool ints = n.ends_with('I');
        auto pts = points(c, 2, 3, ints, 1);
        const bool winding = !n.starts_with("GdipFillPolygon2") && Word(c.arg(4)) == 1;
        auto path = CGPathCreateMutable();
        CGPathMoveToPoint(path, nullptr, pts[0].x, pts[0].y);
        for (std::size_t i = 1; i < pts.size(); ++i) CGPathAddLineToPoint(path, nullptr, pts[i].x, pts[i].y);
        CGPathCloseSubpath(path);
        auto shared = share(path);
        return fill(c.arg(0), c.arg(1), shared.get(), !winding);
    }
    if (n.starts_with("GdipDrawArc") || n.starts_with("GdipDrawPie") || n.starts_with("GdipFillPie")) {
        const bool ints = n.ends_with('I');
        const auto r = rect_args(2, ints);
        Path p;
        const bool pie = n.find("Pie") != n.npos;
        const RectF box{float(r.origin.x), float(r.origin.y), float(r.size.width), float(r.size.height)};
        if (pie) p.begin({box.x + box.w / 2, box.y + box.h / 2});
        add_arc(p, box, real(c, 6), real(c, 7), pie);
        if (pie) p.close();
        auto shared = share(build(p));
        return n.starts_with("GdipFill") ? fill(c.arg(0), c.arg(1), shared.get(), false)
                                         : draw_path(c.arg(0), c.arg(1), shared.get());
    }
    if (n == "GdipDrawPath") { auto path = share(build(get<Path>(c.arg(2)))); return draw_path(c.arg(0), c.arg(1), path.get()); }
    if (n == "GdipFillPath") {
        const auto& source = get<Path>(c.arg(2));
        auto path = share(build(source));
        return fill(c.arg(0), c.arg(1), path.get(), source.fill == 0);
    }
    if (n == "GdipFillRegion") {
        auto brush = get<Brush>(c.arg(1));
        auto region = get<Region>(c.arg(2));
        auto& g = get<Graphics>(c.arg(0));
        auto box = region.infinite() ? CGRectInfinite : device_box(g, region_bounds(region), 2);
        return render(c.arg(0), box, false, [&](CGContextRef ctx) {
            apply_clip(ctx, region);
            auto all = rect_path(region.infinite() ? CGRectMake(-1e7, -1e7, 2e7, 2e7) : region_bounds(region));
            fill_path(ctx, all.get(), false, brush);
        });
    }
    if (n.starts_with("GdipDrawImage")) {
        const auto& image = get<Image>(c.arg(1));
        const auto& g = get<Graphics>(c.arg(0));
        const bool ints = n.ends_with('I');
        auto v = [&](unsigned i) { return ints ? float(integer(c, i)) : real(c, i); };
        const float natural_w = float(image.width * g.dpi() / image.dpi_x);
        const float natural_h = float(image.height * g.dpi() / image.dpi_y);
        RectF src{0, 0, float(image.width), float(image.height)};
        RectF dst{};
        if (n == "GdipDrawImage" || n == "GdipDrawImageI") dst = {v(2), v(3), natural_w, natural_h};
        else if (n.starts_with("GdipDrawImageRectRect")) {
            dst = {v(2), v(3), v(4), v(5)};
            src = {v(6), v(7), v(8), v(9)};
            if (Word(c.arg(10)) != 2 && Word(c.arg(10)) != 1) return NotImplemented; // UnitPixel or UnitDisplay
            if (c.arg(11)) get<Attributes>(c.arg(11));
        } else if (n.starts_with("GdipDrawImagePointRect")) {
            src = {v(4), v(5), v(6), v(7)};
            dst = {v(2), v(3), src.w, src.h};
        } else dst = {v(2), v(3), v(4), v(5)};
        return draw_image(c.arg(0), c.arg(1), dst, src);
    }
    if (n == "GdipDrawString" || n == "GdipMeasureString" || n == "GdipMeasureCharacterRanges") {
        if (!c.arg(4)) return InvalidParameter;
        const auto rect = memory.read<RectF>(c.arg(4));
        auto placed = place(c.arg(0), c, c.arg(1), integer(c, 2), c.arg(3), rect, c.arg(5));
        if (n == "GdipMeasureString") {
            if (!c.arg(6)) return InvalidParameter;
            memory.write(c.arg(6), placed.box);
            if (c.arg(7)) memory.write<int>(c.arg(7), int(std::min(placed.layout.fitted, placed.text.size())));
            if (c.arg(8)) memory.write<int>(c.arg(8), int(placed.layout.lines.size()));
            return Ok;
        }
        if (n == "GdipMeasureCharacterRanges") {
            const auto format = format_or_default(c.arg(5));
            const int count = integer(c, 6);
            if (count < 0 || std::size_t(count) < format.ranges.size() || (count && !c.arg(7))) return InvalidParameter;
            for (std::size_t i = 0; i < format.ranges.size(); ++i) {
                auto& region = get<Region>(memory.read<Va>(c.arg(7) + i * 8));
                const auto [first, length] = format.ranges[i];
                auto path = CGPathCreateMutable();
                for (std::size_t li = 0; li < placed.layout.lines.size(); ++li) {
                    const auto& line = placed.layout.lines[li];
                    const auto begin = std::max<std::size_t>(first, line.start);
                    const auto end = std::min<std::size_t>(first + length, line.start + line.length);
                    if (begin >= end) continue;
                    const double a = CTLineGetOffsetForStringIndex(line.line.get(), CFIndex(begin - line.start), nullptr);
                    const double b = CTLineGetOffsetForStringIndex(line.line.get(), CFIndex(end - line.start), nullptr);
                    CGPathAddRect(path, nullptr, CGRectMake(placed.x[li] + a, placed.top + li * placed.spacing, b - a, placed.spacing));
                }
                region = Region::leaf(share(path));
            }
            return Ok;
        }
        const auto brush = get<Brush>(c.arg(6));
        const auto& g = get<Graphics>(c.arg(0));
        const auto& font = get<Font>(c.arg(3));
        const auto format = format_or_default(c.arg(5));
        CGRect box = CGRectMake(placed.box.x, placed.box.y, placed.box.w, placed.box.h);
        const bool clip = rect.w > 0 && rect.h > 0 && !(format.flags & 0x4000); // StringFormatFlagsNoClip
        if (clip) box = CGRectIntersection(box, CGRectMake(rect.x, rect.y, rect.w, rect.h));
        if (CGRectIsEmpty(box) || CGRectIsNull(box)) return Ok;
        const bool smooth = g.text_hint == 0 || g.text_hint >= 3;
        return render(c.arg(0), device_box(g, box, 2), false, [&](CGContextRef ctx) {
            if (clip) CGContextClipToRect(ctx, CGRectMake(rect.x, rect.y, rect.w, rect.h));
            CGContextSetShouldAntialias(ctx, smooth);
            CGContextSetShouldSmoothFonts(ctx, false);
            Ref<CGColorRef> color(cg_color(brush.color));
            CGContextSetFillColorWithColor(ctx, color.get());
            CGContextSetStrokeColorWithColor(ctx, color.get());
            for (std::size_t i = 0; i < placed.layout.lines.size(); ++i) {
                const auto& line = placed.layout.lines[i];
                const double baseline = placed.top + i * placed.spacing + placed.layout.ascent;
                CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1, -1));
                CGContextSetTextPosition(ctx, placed.x[i], baseline);
                CTLineDraw(line.line.get(), ctx);
                if (font.style & 12) { // underline and strikeout
                    const double thickness = std::max(1.0, CTFontGetUnderlineThickness(placed.font.get()));
                    if (font.style & 4) CGContextFillRect(ctx, CGRectMake(placed.x[i], baseline - CTFontGetUnderlinePosition(placed.font.get()), line.width, thickness));
                    if (font.style & 8) CGContextFillRect(ctx, CGRectMake(placed.x[i], baseline - CTFontGetXHeight(placed.font.get()) / 2, line.width, thickness));
                }
            }
        });
    }

    // ---------------------------------------------------------- paths
    if (n == "GdipCreatePath") {
        if (Word(c.arg(0)) > 1) return InvalidParameter;
        Path p;
        p.fill = int(c.arg(0));
        return publish(c, 1, std::move(p));
    }
    if (n == "GdipCreatePath2" || n == "GdipCreatePath2I") {
        auto pts = points(c, 0, 2, n.ends_with('I'), 0);
        if (Word(c.arg(3)) > 1 || (!pts.empty() && !c.arg(1))) return InvalidParameter;
        Path p;
        p.points = std::move(pts);
        p.types.resize(p.points.size());
        if (!p.types.empty()) memory.read(c.arg(1), p.types.data(), p.types.size());
        p.fill = int(c.arg(3));
        p.open_figure = !p.types.empty() && !(p.types.back() & 0x80);
        return publish(c, 4, std::move(p));
    }
    if (n == "GdipDeletePath") { drop<Path>(c.arg(0)); return Ok; }
    if (n == "GdipClonePath") { auto copy = get<Path>(c.arg(0)); return publish(c, 1, std::move(copy)); }
    if (n == "GdipResetPath") { auto& p = get<Path>(c.arg(0)); p = Path{}; return Ok; }
    if (n == "GdipStartPathFigure") { get<Path>(c.arg(0)).open_figure = false; return Ok; }
    if (n == "GdipClosePathFigure") { get<Path>(c.arg(0)).close(); return Ok; }
    if (n == "GdipClosePathFigures") {
        auto& p = get<Path>(c.arg(0));
        for (std::size_t i = 0; i < p.types.size(); ++i)
            if (i + 1 == p.types.size() || (p.types[i + 1] & 7) == 0) p.types[i] |= 0x80;
        p.open_figure = false;
        return Ok;
    }
    if (n.starts_with("GdipAddPath")) {
        auto& p = get<Path>(c.arg(0));
        const bool ints = n.ends_with('I');
        auto v = [&](unsigned i) { return ints ? float(integer(c, i)) : real(c, i); };
        if (n == "GdipAddPathLine" || n == "GdipAddPathLineI") {
            p.begin({v(1), v(2)});
            p.points.push_back({v(3), v(4)});
            p.types.push_back(1);
            return Ok;
        }
        if (n == "GdipAddPathLine2" || n == "GdipAddPathLine2I" || n.starts_with("GdipAddPathPolygon")) {
            auto pts = points(c, 1, 2, ints, n.starts_with("GdipAddPathPolygon") ? 3 : 1);
            if (n.starts_with("GdipAddPathPolygon")) p.open_figure = false;
            p.begin(pts[0]);
            for (std::size_t i = 1; i < pts.size(); ++i) { p.points.push_back(pts[i]); p.types.push_back(1); }
            if (n.starts_with("GdipAddPathPolygon")) p.close();
            return Ok;
        }
        if (n == "GdipAddPathBezier" || n == "GdipAddPathBezierI") {
            p.begin({v(1), v(2)});
            p.bezier({v(3), v(4)}, {v(5), v(6)}, {v(7), v(8)});
            return Ok;
        }
        if (n == "GdipAddPathBeziers" || n == "GdipAddPathBeziersI") {
            auto pts = points(c, 1, 2, ints, 4);
            if ((pts.size() - 1) % 3) return InvalidParameter;
            p.begin(pts[0]);
            for (std::size_t i = 1; i + 2 < pts.size(); i += 3) p.bezier(pts[i], pts[i+1], pts[i+2]);
            return Ok;
        }
        if (n == "GdipAddPathArc" || n == "GdipAddPathArcI") {
            add_arc(p, {v(1), v(2), v(3), v(4)}, real(c, 5), real(c, 6), p.open_figure && !p.points.empty());
            return Ok;
        }
        if (n == "GdipAddPathPie" || n == "GdipAddPathPieI") {
            const RectF r{v(1), v(2), v(3), v(4)};
            p.open_figure = false;
            p.begin({r.x + r.w / 2, r.y + r.h / 2});
            add_arc(p, r, real(c, 5), real(c, 6), true);
            p.close();
            return Ok;
        }
        auto add_rect = [&](RectF r) {
            if (r.w <= 0 || r.h <= 0) return;
            p.open_figure = false;
            p.begin({r.x, r.y});
            for (PointF q : {PointF{r.x + r.w, r.y}, PointF{r.x + r.w, r.y + r.h}, PointF{r.x, r.y + r.h}}) {
                p.points.push_back(q); p.types.push_back(1);
            }
            p.close();
        };
        if (n == "GdipAddPathRectangle" || n == "GdipAddPathRectangleI") { add_rect({v(1), v(2), v(3), v(4)}); return Ok; }
        if (n == "GdipAddPathRectangles" || n == "GdipAddPathRectanglesI") {
            const int count = integer(c, 2);
            if (!c.arg(1) || count <= 0) return InvalidParameter;
            for (int i = 0; i < count; ++i) {
                if (ints) { auto r = memory.read<RectI>(c.arg(1) + i * 16); add_rect({float(r.x), float(r.y), float(r.w), float(r.h)}); }
                else add_rect(memory.read<RectF>(c.arg(1) + i * 16));
            }
            return Ok;
        }
        if (n == "GdipAddPathEllipse" || n == "GdipAddPathEllipseI") {
            p.open_figure = false;
            add_arc(p, {v(1), v(2), v(3), v(4)}, 0, 360, false);
            p.close();
            return Ok;
        }
        if (n == "GdipAddPathPath") {
            const auto other = get<Path>(c.arg(1));
            const bool connect = c.arg(2) != 0;
            for (std::size_t i = 0; i < other.points.size(); ++i) {
                auto type = other.types[i];
                if (i == 0 && connect && p.open_figure && !p.points.empty()) type = Byte((type & ~7) | 1);
                p.points.push_back(other.points[i]);
                p.types.push_back(type);
            }
            p.open_figure = other.open_figure;
            return Ok;
        }
    }
    if (n == "GdipGetPointCount") { memory.write<int>(c.arg(1), int(get<Path>(c.arg(0)).points.size())); return Ok; }
    if (n == "GdipGetPathPoints" || n == "GdipGetPathPointsI" || n == "GdipGetPathTypes") {
        const auto& p = get<Path>(c.arg(0));
        if (!c.arg(1) || integer(c, 2) < int(p.points.size())) return InsufficientBuffer;
        if (n == "GdipGetPathTypes") { memory.write(c.arg(1), p.types.data(), p.types.size()); return Ok; }
        for (std::size_t i = 0; i < p.points.size(); ++i) {
            if (n.ends_with('I')) memory.write(c.arg(1) + i * 8, PointI{int(std::lround(p.points[i].x)), int(std::lround(p.points[i].y))});
            else memory.write(c.arg(1) + i * 8, p.points[i]);
        }
        return Ok;
    }
    if (n == "GdipGetPathFillMode") { memory.write<int>(c.arg(1), get<Path>(c.arg(0)).fill); return Ok; }
    if (n == "GdipSetPathFillMode") {
        if (Word(c.arg(1)) > 1) return InvalidParameter;
        get<Path>(c.arg(0)).fill = int(c.arg(1));
        return Ok;
    }
    if (n == "GdipGetPathWorldBounds" || n == "GdipGetPathWorldBoundsI") {
        const auto& p = get<Path>(c.arg(0));
        auto path = share(build(p));
        CGAffineTransform m = c.arg(2) ? get<Matrix>(c.arg(2)).m : CGAffineTransformIdentity;
        auto box = p.points.empty() ? CGRectZero : CGRectApplyAffineTransform(CGPathGetPathBoundingBox(path.get()), m);
        if (c.arg(3)) { const float w = get<Pen>(c.arg(3)).width / 2; box = CGRectInset(box, -w, -w); }
        if (n.ends_with('I')) memory.write(c.arg(1), RectI{int(std::floor(box.origin.x)), int(std::floor(box.origin.y)),
                                                          int(std::ceil(box.size.width)), int(std::ceil(box.size.height))});
        else memory.write(c.arg(1), RectF{float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)});
        return Ok;
    }
    if (n == "GdipTransformPath" || n == "GdipWindingModeOutline" || n == "GdipFlattenPath") {
        auto& p = get<Path>(c.arg(0));
        if (c.arg(1)) {
            const auto m = get<Matrix>(c.arg(1)).m;
            for (auto& q : p.points) {
                const auto r = CGPointApplyAffineTransform(CGPointMake(q.x, q.y), m);
                q = {float(r.x), float(r.y)};
            }
        }
        if (n == "GdipWindingModeOutline") p.fill = 1; // the outline of the winding fill area
        if (n != "GdipTransformPath") {
            // Flatten Bezier segments into line segments.
            Path flat;
            flat.fill = p.fill;
            for (std::size_t i = 0; i < p.points.size(); ++i) {
                const auto type = p.types[i] & 7;
                if (type == 3 && i + 2 < p.points.size() && !flat.points.empty()) {
                    const auto a = flat.points.back(), b = p.points[i], cc = p.points[i+1], d = p.points[i+2];
                    for (int k = 1; k <= 16; ++k) {
                        const float t = k / 16.f, u = 1 - t;
                        flat.points.push_back({u*u*u*a.x + 3*u*u*t*b.x + 3*u*t*t*cc.x + t*t*t*d.x,
                                               u*u*u*a.y + 3*u*u*t*b.y + 3*u*t*t*cc.y + t*t*t*d.y});
                        flat.types.push_back(1);
                    }
                    if (p.types[i+2] & 0x80) flat.types.back() |= 0x80;
                    i += 2;
                } else { flat.points.push_back(p.points[i]); flat.types.push_back(p.types[i]); }
            }
            flat.open_figure = p.open_figure;
            p = std::move(flat);
        }
        return Ok;
    }
    if (n == "GdipIsVisiblePathPoint" || n == "GdipIsVisiblePathPointI") {
        const auto& p = get<Path>(c.arg(0));
        const bool ints = n.ends_with('I');
        const double x = ints ? integer(c, 1) : real(c, 1), y = ints ? integer(c, 2) : real(c, 2);
        auto path = share(build(p));
        if (!c.arg(4)) return InvalidParameter;
        memory.write<Word>(c.arg(4), CGPathContainsPoint(path.get(), nullptr, CGPointMake(x, y), p.fill == 0));
        return Ok;
    }

    // ---------------------------------------------------------- brushes
    if (n == "GdipCreateSolidFill") { Brush b; b.color = Word(c.arg(0)); return publish(c, 1, b); }
    if (n == "GdipSetSolidFillColor") {
        auto& b = get<Brush>(c.arg(0));
        if (b.kind != Brush::Solid) return InvalidParameter;
        b.color = Word(c.arg(1));
        return Ok;
    }
    if (n == "GdipGetSolidFillColor") {
        auto& b = get<Brush>(c.arg(0));
        if (b.kind != Brush::Solid || !c.arg(1)) return InvalidParameter;
        memory.write<Word>(c.arg(1), b.color);
        return Ok;
    }
    if (n == "GdipDeleteBrush") { drop<Brush>(c.arg(0)); return Ok; }
    if (n == "GdipCloneBrush") { auto b = get<Brush>(c.arg(0)); return publish(c, 1, b); }
    if (n == "GdipGetBrushType") { memory.write<int>(c.arg(1), int(get<Brush>(c.arg(0)).kind)); return Ok; }
    if (n == "GdipCreateHatchBrush") {
        if (Word(c.arg(0)) > 52) return InvalidParameter;
        Brush b;
        b.kind = Brush::Hatch;
        b.hatch = int(c.arg(0));
        b.color = Word(c.arg(1));
        b.back = Word(c.arg(2));
        return publish(c, 3, b);
    }
    if (n == "GdipGetHatchStyle" || n == "GdipGetHatchForegroundColor" || n == "GdipGetHatchBackgroundColor") {
        auto& b = get<Brush>(c.arg(0));
        if (b.kind != Brush::Hatch || !c.arg(1)) return InvalidParameter;
        memory.write<Word>(c.arg(1), n == "GdipGetHatchStyle" ? Word(b.hatch) : n.find("Fore") != n.npos ? b.color : b.back);
        return Ok;
    }
    if (n.starts_with("GdipCreateLineBrush")) {
        Brush b;
        b.kind = Brush::Linear;
        if (n == "GdipCreateLineBrush" || n == "GdipCreateLineBrushI") {
            if (!c.arg(0) || !c.arg(1)) return InvalidParameter;
            if (n.ends_with('I')) {
                auto a = memory.read<PointI>(c.arg(0)), z = memory.read<PointI>(c.arg(1));
                b.from = {float(a.x), float(a.y)}; b.to = {float(z.x), float(z.y)};
            } else { b.from = memory.read<PointF>(c.arg(0)); b.to = memory.read<PointF>(c.arg(1)); }
            b.color = Word(c.arg(2)); b.end = Word(c.arg(3));
            return publish(c, 5, b);
        }
        if (!c.arg(0)) return InvalidParameter;
        RectF r;
        if (n.ends_with('I')) { auto q = memory.read<RectI>(c.arg(0)); r = {float(q.x), float(q.y), float(q.w), float(q.h)}; }
        else r = memory.read<RectF>(c.arg(0));
        b.color = Word(c.arg(1)); b.end = Word(c.arg(2));
        switch (Word(c.arg(3))) { // LinearGradientMode
        case 0: b.from = {r.x, r.y}; b.to = {r.x + r.w, r.y}; break;
        case 1: b.from = {r.x, r.y}; b.to = {r.x, r.y + r.h}; break;
        case 2: b.from = {r.x, r.y}; b.to = {r.x + r.w, r.y + r.h}; break;
        case 3: b.from = {r.x + r.w, r.y}; b.to = {r.x, r.y + r.h}; break;
        default: return InvalidParameter;
        }
        return publish(c, 5, b);
    }
    if (n == "GdipGetLineColors") {
        auto& b = get<Brush>(c.arg(0));
        if (b.kind != Brush::Linear || !c.arg(1)) return InvalidParameter;
        memory.write<Word>(c.arg(1), b.color);
        memory.write<Word>(c.arg(1) + 4, b.end);
        return Ok;
    }
    if (n == "GdipSetLineColors") {
        auto& b = get<Brush>(c.arg(0));
        if (b.kind != Brush::Linear) return InvalidParameter;
        b.color = Word(c.arg(1)); b.end = Word(c.arg(2));
        return Ok;
    }

    // ---------------------------------------------------------- pens
    if (n == "GdipCreatePen1" || n == "GdipCreatePen2") {
        Pen pen;
        if (n == "GdipCreatePen2") { pen.brush = get<Brush>(c.arg(0)); pen.color = pen.brush->color; }
        else pen.color = Word(c.arg(0));
        pen.width = real(c, 1);
        pen.unit = Word(c.arg(2));
        if (pen.width < 0 || pen.unit > 6 || pen.unit == 1) return InvalidParameter;
        return publish(c, 3, std::move(pen));
    }
    if (n == "GdipDeletePen") { drop<Pen>(c.arg(0)); return Ok; }
    if (n == "GdipClonePen") { auto p = get<Pen>(c.arg(0)); return publish(c, 1, std::move(p)); }
    if (n == "GdipSetPenWidth") { const float w = real(c, 1); if (w < 0) return InvalidParameter; get<Pen>(c.arg(0)).width = w; return Ok; }
    if (n == "GdipGetPenWidth") { memory.write<float>(c.arg(1), get<Pen>(c.arg(0)).width); return Ok; }
    if (n == "GdipSetPenColor") { auto& p = get<Pen>(c.arg(0)); p.color = Word(c.arg(1)); p.brush.reset(); return Ok; }
    if (n == "GdipGetPenColor") { auto& p = get<Pen>(c.arg(0)); memory.write<Word>(c.arg(1), p.brush ? p.brush->color : p.color); return Ok; }
    if (n == "GdipSetPenDashStyle") { if (Word(c.arg(1)) > 5) return InvalidParameter; get<Pen>(c.arg(0)).dash = int(c.arg(1)); return Ok; }
    if (n == "GdipGetPenDashStyle") { memory.write<int>(c.arg(1), get<Pen>(c.arg(0)).dash); return Ok; }
    if (n == "GdipSetPenLineCap197819") { auto& p = get<Pen>(c.arg(0)); p.start_cap = int(c.arg(1)); p.end_cap = int(c.arg(2)); return Ok; }
    if (n == "GdipSetPenStartCap") { get<Pen>(c.arg(0)).start_cap = int(c.arg(1)); return Ok; }
    if (n == "GdipSetPenEndCap") { get<Pen>(c.arg(0)).end_cap = int(c.arg(1)); return Ok; }
    if (n == "GdipSetPenLineJoin") { if (Word(c.arg(1)) > 3) return InvalidParameter; get<Pen>(c.arg(0)).join = int(c.arg(1)); return Ok; }
    if (n == "GdipSetPenMiterLimit") { get<Pen>(c.arg(0)).miter = real(c, 1); return Ok; }
    if (n == "GdipSetPenDashArray") {
        auto& p = get<Pen>(c.arg(0));
        const int count = integer(c, 2);
        if (!c.arg(1) || count <= 0 || count > 1024) return InvalidParameter;
        std::vector<float> pattern(count);
        memory.read(c.arg(1), pattern.data(), pattern.size() * 4);
        for (auto v : pattern) if (!(v > 0) || !finite(v)) return InvalidParameter;
        p.pattern = std::move(pattern);
        p.dash = 5; // DashStyleCustom
        return Ok;
    }
    if (n == "GdipGetPenUnit") { memory.write<Word>(c.arg(1), get<Pen>(c.arg(0)).unit); return Ok; }
    if (n == "GdipSetPenBrushFill") { auto b = get<Brush>(c.arg(1)); auto& p = get<Pen>(c.arg(0)); p.brush = b; p.color = b.color; return Ok; }
    if (n == "GdipGetPenBrushFill") {
        auto& p = get<Pen>(c.arg(0));
        Brush b = p.brush ? *p.brush : Brush{};
        if (!p.brush) b.color = p.color;
        return publish(c, 1, b);
    }

    // ---------------------------------------------------------- images
    if (n == "GdipCreateBitmapFromScan0") {
        const int w = integer(c, 0), h = integer(c, 1), stride = integer(c, 2);
        const Word format = Word(c.arg(3));
        if (!c.arg(5)) return InvalidParameter;
        memory.write<Va>(c.arg(5), 0);
        check_size(w, h);
        if (!supported_format(format)) return InvalidParameter;
        Image image(w, h, format);
        if (image.indexed()) default_palette(image);
        if (c.arg(4)) {
            if (std::abs(stride) < row_bytes(w, format)) return InvalidParameter;
            image.external = c.arg(4);
            image.external_stride = stride;
            sync_in(image);
        } else if (!image.alpha() && !image.indexed()) {
            std::ranges::fill(image.pixels, 0xff000000u);
        }
        return publish(c, 5, std::move(image));
    }
    if (n == "GdipCreateBitmapFromGdiDib") {
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return InvalidParameter;
        struct Header { Word size; int width, height; std::uint16_t planes, depth; Word compression, length; int xres, yres; Word used, important; };
        const auto h = memory.read<Header>(c.arg(0));
        const int height = std::abs(h.height);
        check_size(h.width, height);
        Word format;
        switch (h.depth) {
        case 1: format = format_1bpp; break;
        case 4: format = format_4bpp; break;
        case 8: format = format_8bpp; break;
        case 16: format = format_16rgb555; break;
        case 24: format = format_24rgb; break;
        case 32: format = format_32rgb; break;
        default: return InvalidParameter;
        }
        if (h.compression && !(h.compression == 3 && (h.depth == 16 || h.depth == 32))) return NotImplemented;
        Image image(h.width, height, format);
        Va bits_at = c.arg(1);
        if (image.indexed()) {
            const Word count = h.used ? std::min<Word>(h.used, 1u << h.depth) : 1u << h.depth;
            image.palette.resize(count);
            for (Word i = 0; i < count; ++i) image.palette[i] = 0xff000000u | (memory.read<Word>(c.arg(0) + h.size + i * 4) & 0xffffff);
        }
        if (h.compression == 3 && h.depth == 16) {
            const auto green = memory.read<Word>(c.arg(0) + h.size + 4);
            if (green == 0x7e0) image.format = format = format_16rgb565;
        }
        const int stride = (h.width * h.depth + 31) / 32 * 4;
        std::vector<Byte> line(stride);
        for (int y = 0; y < height; ++y) {
            const int row = h.height < 0 ? y : height - 1 - y;
            memory.read(bits_at + Va(row) * stride, line.data(), line.size());
            import_row(line.data(), format, {&image.at(0, y), std::size_t(h.width)}, &image, y, 0);
        }
        return publish(c, 2, std::move(image));
    }
    auto api = [&](std::string_view name, std::vector<Va> args) {
        Call nested(memory, args);
        return gui.dispatch(name, nested).value_or(0);
    };
    // Read an HBITMAP through GetDIBits as top-down 32-bit pixels.
    auto read_hbitmap = [&](Va bitmap, int& width, int& height, int& depth) {
        struct Object { int type, width, height, stride; std::uint16_t planes, depth; Word pad; Va bits; };
        const auto scratch = vm.allocate(64);
        if (!scratch) throw Failure{OutOfMemory};
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
        if (api("GetObjectW", {bitmap, sizeof(Object), scratch}) < sizeof(Object)) throw Failure{InvalidParameter};
        const auto info = memory.read<Object>(scratch);
        width = info.width; height = info.height; depth = info.depth;
        check_size(width, height);
        struct Header { Word size; int width, height; std::uint16_t planes, depth; Word compression, length; int xres, yres; Word used, important; };
        memory.write(scratch, Header{40, width, -height, 1, 32, 0, 0, 0, 0, 0, 0});
        const auto bits = vm.allocate(std::size_t(width) * height * 4);
        if (!bits) throw Failure{OutOfMemory};
        struct ReleaseBits { VirtualMemory& vm; Va at; ~ReleaseBits() { vm.release(at); } } release_bits{vm, bits};
        const auto dc = api("CreateCompatibleDC", {0});
        const auto lines = dc ? api("GetDIBits", {dc, bitmap, 0, Va(height), bits, scratch, 0}) : 0;
        if (dc) api("DeleteDC", {dc});
        if (!lines) throw Failure{Win32Error};
        std::vector<Word> pixels(std::size_t(width) * height);
        memory.read(bits, pixels.data(), pixels.size() * 4);
        return pixels;
    };
    if (n == "GdipCreateBitmapFromHBITMAP") {
        if (!c.arg(2)) return InvalidParameter;
        memory.write<Va>(c.arg(2), 0);
        int w, h, depth;
        auto pixels = read_hbitmap(c.arg(0), w, h, depth);
        Image image(w, h, depth == 24 ? format_24rgb : format_32rgb);
        for (std::size_t i = 0; i < pixels.size(); ++i) image.pixels[i] = pixels[i] | 0xff000000u;
        return publish(c, 2, std::move(image));
    }
    if (n == "GdipCreateBitmapFromHICON") {
        if (!c.arg(1)) return InvalidParameter;
        memory.write<Va>(c.arg(1), 0);
        struct IconInfo { Word icon, x, y, pad; Va mask, color; };
        const auto scratch = vm.allocate(sizeof(IconInfo));
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
        if (!api("GetIconInfo", {c.arg(0), scratch})) return InvalidParameter;
        const auto info = memory.read<IconInfo>(scratch);
        int w, h, depth;
        std::vector<Word> color, mask;
        if (info.color) color = read_hbitmap(info.color, w, h, depth);
        int mw, mh, md;
        mask = read_hbitmap(info.mask, mw, mh, md);
        if (!info.color) { w = mw; h = mh / 2; color.assign(mask.begin(), mask.begin() + std::size_t(w) * h); }
        Image image(w, h, format_32argb);
        bool any_alpha = false;
        for (auto v : color) any_alpha |= (v >> 24) != 0;
        for (std::size_t i = 0; i < image.pixels.size(); ++i) {
            const bool clear = (mask[i] & 0xffffff) != 0;
            image.pixels[i] = any_alpha ? premultiply(color[i]) : clear ? 0 : (color[i] | 0xff000000u);
        }
        if (info.color) api("DeleteObject", {info.color});
        if (info.mask) api("DeleteObject", {info.mask});
        return publish(c, 1, std::move(image));
    }
    if (n == "GdipCreateHBITMAPFromBitmap" || n == "GdipCreateHICONFromBitmap") {
        const bool icon = n == "GdipCreateHICONFromBitmap";
        const auto out_at = c.arg(1);
        if (!out_at) return InvalidParameter;
        memory.write<Va>(out_at, 0);
        auto& image = get<Image>(c.arg(0));
        sync_in(image);
        const Word background = icon ? 0 : premultiply(Word(c.arg(2)));
        struct Header { Word size; int width, height; std::uint16_t planes, depth; Word compression, length; int xres, yres; Word used, important; };
        const auto scratch = vm.allocate(64);
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
        memory.write(scratch, Header{40, image.width, -image.height, 1, 32, 0, 0, 0, 0, 0, 0});
        const auto section = api("CreateDIBSection", {0, scratch, 0, scratch + 48, 0, 0});
        if (!section) return OutOfMemory;
        const auto bits = memory.read<Va>(scratch + 48);
        std::vector<Word> out(image.pixels.size());
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto p = image.pixels[i];
            const Word inverse = 255 - (p >> 24);
            auto ch = [&](unsigned s) { return std::min<Word>(255, ((p >> s) & 255) + (((background >> s) & 255) * inverse + 127) / 255) << s; };
            out[i] = ch(24) | ch(16) | ch(8) | ch(0);
            if (icon) out[i] = unpremultiply(p);
        }
        memory.write(bits, out.data(), out.size() * 4);
        if (!icon) { memory.write<Va>(out_at, section); return Ok; }
        const auto mask = api("CreateBitmap", {Va(image.width), Va(image.height), 1, 1, 0});
        struct IconInfo { Word icon, x, y, pad; Va mask, color; };
        memory.write(scratch, IconInfo{1, 0, 0, 0, mask, section});
        const auto handle = api("CreateIconIndirect", {scratch});
        api("DeleteObject", {section});
        if (mask) api("DeleteObject", {mask});
        if (!handle) return Win32Error;
        memory.write<Va>(out_at, handle);
        return Ok;
    }
    if (n == "GdipCloneImage") {
        sync_in(get<Image>(c.arg(0)));
        auto copy = get<Image>(c.arg(0));
        copy.locked = false;
        copy.lock = {};
        copy.external = 0;
        return publish(c, 1, std::move(copy));
    }
    if (n == "GdipCloneBitmapArea" || n == "GdipCloneBitmapAreaI") {
        const bool ints = n.ends_with('I');
        auto v = [&](unsigned i) { return ints ? integer(c, i) : int(std::lround(real(c, i))); };
        const int x = v(0), y = v(1), w = v(2), h = v(3);
        auto& source = get<Image>(c.arg(5));
        sync_in(source);
        Word format = Word(c.arg(4));
        if (!format) format = source.format;
        if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > source.width || y + h > source.height) return InvalidParameter;
        if (!supported_format(format)) return InvalidParameter;
        Image copy(w, h, format);
        copy.dpi_x = source.dpi_x; copy.dpi_y = source.dpi_y;
        if (copy.indexed()) {
            if (!source.indexed()) return NotImplemented; // no colour quantization
            copy.palette = source.palette;
            for (int j = 0; j < h; ++j)
                for (int i = 0; i < w; ++i)
                    copy.indices[std::size_t(j) * w + i] = source.indices[std::size_t(y + j) * source.width + x + i];
            copy.expand();
        } else {
            for (int j = 0; j < h; ++j)
                for (int i = 0; i < w; ++i) {
                    auto p = source.pixels[std::size_t(y + j) * source.width + x + i];
                    copy.at(i, j) = copy.alpha() ? p : (unpremultiply(p) | 0xff000000u);
                }
        }
        return publish(c, 6, std::move(copy));
    }
    if (n == "GdipDisposeImage") {
        auto& image = get<Image>(c.arg(0));
        if (image.locked) return ObjectBusy;
        objects.erase(c.arg(0));
        return Ok;
    }
    if (n == "GdipGetImageWidth" || n == "GdipGetImageHeight") {
        const auto& image = get<Image>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        memory.write<Word>(c.arg(1), Word(n.ends_with("Width") ? image.width : image.height));
        return Ok;
    }
    if (n == "GdipGetImageDimension") {
        const auto& image = get<Image>(c.arg(0));
        if (!c.arg(1) || !c.arg(2)) return InvalidParameter;
        memory.write<float>(c.arg(1), float(image.width));
        memory.write<float>(c.arg(2), float(image.height));
        return Ok;
    }
    if (n == "GdipGetImageBounds") {
        const auto& image = get<Image>(c.arg(0));
        if (!c.arg(1) || !c.arg(2)) return InvalidParameter;
        memory.write(c.arg(1), RectF{0, 0, float(image.width), float(image.height)});
        memory.write<Word>(c.arg(2), 2); // UnitPixel
        return Ok;
    }
    if (n == "GdipGetImagePixelFormat") { memory.write<Word>(c.arg(1), get<Image>(c.arg(0)).format); return Ok; }
    if (n == "GdipGetImageType") { get<Image>(c.arg(0)); memory.write<Word>(c.arg(1), 1); return Ok; } // ImageTypeBitmap
    if (n == "GdipGetImageFlags") {
        const auto& image = get<Image>(c.arg(0));
        Word flags = 0x10; // ImageFlagsColorSpaceRGB
        if (image.alpha()) flags |= 2;
        if (!(image.raw == format_memory)) flags |= 0x3000 | 0x10000; // real DPI and size, read-only source
        memory.write<Word>(c.arg(1), flags);
        return Ok;
    }
    if (n == "GdipGetImageRawFormat") { memory.write(c.arg(1), get<Image>(c.arg(0)).raw); return Ok; }
    if (n == "GdipGetImageHorizontalResolution" || n == "GdipGetImageVerticalResolution") {
        const auto& image = get<Image>(c.arg(0));
        memory.write<float>(c.arg(1), float(n.find("Horizontal") != n.npos ? image.dpi_x : image.dpi_y));
        return Ok;
    }
    if (n == "GdipBitmapSetResolution") {
        const float x = real(c, 1), y = real(c, 2);
        if (x <= 0 || y <= 0) return InvalidParameter;
        auto& image = get<Image>(c.arg(0));
        image.dpi_x = x; image.dpi_y = y;
        return Ok;
    }
    if (n == "GdipBitmapGetPixel" || n == "GdipBitmapSetPixel") {
        auto& image = get<Image>(c.arg(0));
        const int x = integer(c, 1), y = integer(c, 2);
        if (x < 0 || y < 0 || x >= image.width || y >= image.height) return InvalidParameter;
        if (image.locked) return WrongState;
        sync_in(image);
        if (n == "GdipBitmapGetPixel") {
            if (!c.arg(3)) return InvalidParameter;
            memory.write<Word>(c.arg(3), unpremultiply(image.at(x, y)));
            return Ok;
        }
        if (image.indexed()) return InvalidParameter;
        const Word argb = Word(c.arg(3));
        image.at(x, y) = image.alpha() ? premultiply(argb) : (argb | 0xff000000u);
        sync_out(image);
        return Ok;
    }
    if (n == "GdipBitmapLockBits") {
        auto& image = get<Image>(c.arg(0));
        const Word flags = Word(c.arg(2));
        Word format = Word(c.arg(3));
        const auto data_at = c.arg(4);
        if (!data_at || !(flags & 3) || (flags & ~7u)) return InvalidParameter;
        if (image.locked) return WrongState;
        RectI r{0, 0, image.width, image.height};
        if (c.arg(1)) r = memory.read<RectI>(c.arg(1));
        if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || r.x + r.w > image.width || r.y + r.h > image.height)
            return InvalidParameter;
        if (!supported_format(format)) return InvalidParameter;
        if ((format & 0x10000) && format != image.format) return InvalidParameter; // no quantization
        struct Data { Word width, height; int stride; Word format; Va scan; Va reserved; };
        Image::Lock lock{};
        lock.x = r.x; lock.y = r.y; lock.w = r.w; lock.h = r.h; lock.format = format; lock.mode = flags;
        if (flags & 4) { // ImageLockModeUserInputBuf
            const auto supplied = memory.read<Data>(data_at);
            if (!supplied.scan) return InvalidParameter;
            lock.scan = supplied.scan;
            lock.stride = supplied.stride;
        } else {
            lock.stride = stride_of(r.w, format);
            lock.scan = vm.allocate(std::size_t(lock.stride) * r.h);
            if (!lock.scan) return OutOfMemory;
            lock.owned = true;
        }
        sync_in(image);
        if (flags & 1) {
            std::vector<Byte> line(std::abs(lock.stride));
            for (int y = 0; y < r.h; ++y) {
                export_row(line.data(), format, {&image.at(r.x, r.y + y), std::size_t(r.w)}, &image, r.y + y, r.x);
                memory.write(lock.scan + Va(std::int64_t(y) * lock.stride), line.data(), (r.w * int((format >> 8) & 255) + 7) / 8);
            }
        }
        image.lock = lock;
        image.locked = true;
        memory.write(data_at, Data{Word(r.w), Word(r.h), lock.stride, format, lock.scan, 0});
        return Ok;
    }
    if (n == "GdipBitmapUnlockBits") {
        auto& image = get<Image>(c.arg(0));
        if (!image.locked) return WrongState;
        const auto lock = image.lock;
        if (lock.mode & 2) {
            std::vector<Byte> line((lock.w * int((lock.format >> 8) & 255) + 7) / 8);
            for (int y = 0; y < lock.h; ++y) {
                memory.read(lock.scan + Va(std::int64_t(y) * lock.stride), line.data(), line.size());
                import_row(line.data(), lock.format, {&image.at(lock.x, lock.y + y), std::size_t(lock.w)}, &image, lock.y + y, lock.x);
                if (!image.alpha() && !image.indexed())
                    for (int x = 0; x < lock.w; ++x) image.at(lock.x + x, lock.y + y) = unpremultiply(image.at(lock.x + x, lock.y + y)) | 0xff000000u;
            }
        }
        if (lock.mode & 2) sync_out(image);
        if (lock.owned) vm.release(lock.scan);
        image.locked = false;
        image.lock = {};
        return Ok;
    }
    if (n == "GdipGetImagePaletteSize") {
        const auto& image = get<Image>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        memory.write<int>(c.arg(1), int(8 + 4 * std::max<std::size_t>(1, image.palette.size())));
        return Ok;
    }
    if (n == "GdipGetImagePalette") {
        const auto& image = get<Image>(c.arg(0));
        const int size = integer(c, 2);
        if (!c.arg(1) || size < int(8 + 4 * image.palette.size())) return InvalidParameter;
        memory.write<Word>(c.arg(1), image.palette_flags);
        memory.write<Word>(c.arg(1) + 4, Word(image.palette.size()));
        if (!image.palette.empty()) memory.write(c.arg(1) + 8, image.palette.data(), image.palette.size() * 4);
        return Ok;
    }
    if (n == "GdipSetImagePalette") {
        auto& image = get<Image>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        const auto count = memory.read<Word>(c.arg(1) + 4);
        if (!count || count > 256) return InvalidParameter;
        image.palette_flags = memory.read<Word>(c.arg(1));
        image.palette.resize(count);
        memory.read(c.arg(1) + 8, image.palette.data(), count * 4);
        image.expand();
        return Ok;
    }
    if (n == "GdipImageGetFrameDimensionsCount") { get<Image>(c.arg(0)); memory.write<Word>(c.arg(1), 1); return Ok; }
    if (n == "GdipImageGetFrameDimensionsList") {
        get<Image>(c.arg(0));
        if (!c.arg(1) || Word(c.arg(2)) < 1) return InvalidParameter;
        memory.write(c.arg(1), dimension_page);
        return Ok;
    }
    if (n == "GdipImageGetFrameCount" || n == "GdipImageSelectActiveFrame") {
        get<Image>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        const auto dimension = memory.read<Guid>(c.arg(1));
        if (!(dimension == dimension_page) && !(dimension == dimension_time)) return InvalidParameter;
        if (n == "GdipImageGetFrameCount") { if (!c.arg(2)) return InvalidParameter; memory.write<Word>(c.arg(2), 1); return Ok; }
        return Word(c.arg(2)) == 0 ? Ok : InvalidParameter;
    }
    struct Item { Word id, length; std::uint16_t type, pad[3]; Va value; };
    static_assert(sizeof(Item) == 24);
    if (n == "GdipGetPropertyCount") { memory.write<Word>(c.arg(1), Word(get<Image>(c.arg(0)).properties.size())); return Ok; }
    if (n == "GdipGetPropertyIdList") {
        const auto& image = get<Image>(c.arg(0));
        if (Word(c.arg(1)) != image.properties.size() || (!c.arg(2) && !image.properties.empty())) return InvalidParameter;
        Va at = c.arg(2);
        for (const auto& [id, item] : image.properties) { memory.write<Word>(at, id); at += 4; }
        return Ok;
    }
    if (n == "GdipGetPropertyItemSize" || n == "GdipGetPropertyItem") {
        const auto& image = get<Image>(c.arg(0));
        auto it = image.properties.find(Word(c.arg(1)));
        if (it == image.properties.end()) return PropertyNotFound;
        const Word size = Word(sizeof(Item) + it->second.value.size());
        if (n == "GdipGetPropertyItemSize") { memory.write<Word>(c.arg(2), size); return Ok; }
        if (Word(c.arg(2)) != size || !c.arg(3)) return InvalidParameter;
        memory.write(c.arg(3), Item{it->first, Word(it->second.value.size()), it->second.type, {}, c.arg(3) + sizeof(Item)});
        memory.write(c.arg(3) + sizeof(Item), it->second.value.data(), it->second.value.size());
        return Ok;
    }
    if (n == "GdipGetPropertySize") {
        const auto& image = get<Image>(c.arg(0));
        Word total = 0;
        for (const auto& [id, item] : image.properties) total += Word(sizeof(Item) + item.value.size());
        memory.write<Word>(c.arg(1), total);
        memory.write<Word>(c.arg(2), Word(image.properties.size()));
        return Ok;
    }
    if (n == "GdipSetPropertyItem") {
        auto& image = get<Image>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        const auto item = memory.read<Item>(c.arg(1));
        if (item.length > (1u << 24) || (item.length && !item.value)) return InvalidParameter;
        Property property{item.id, item.type, std::vector<Byte>(item.length)};
        if (item.length) memory.read(item.value, property.value.data(), item.length);
        image.properties[item.id] = std::move(property);
        return Ok;
    }
    if (n == "GdipRemovePropertyItem") {
        return get<Image>(c.arg(0)).properties.erase(Word(c.arg(1))) ? Ok : PropertyNotFound;
    }
    if (n == "GdipImageRotateFlip") {
        auto& image = get<Image>(c.arg(0));
        const Word type = Word(c.arg(1));
        if (type > 7) return InvalidParameter;
        if (image.locked) return WrongState;
        sync_in(image);
        image.external = 0; // the rotated pixels no longer match the caller's buffer
        const int rotate = int(type & 3);       // 90-degree clockwise steps
        const bool flip = type >= 4;            // then flip horizontally
        const int w = image.width, h = image.height;
        const bool swap = rotate & 1;
        Image out(swap ? h : w, swap ? w : h, image.format);
        out.palette = image.palette; out.palette_flags = image.palette_flags;
        out.dpi_x = swap ? image.dpi_y : image.dpi_x; out.dpi_y = swap ? image.dpi_x : image.dpi_y;
        out.raw = image.raw; out.properties = image.properties;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int nx = x, ny = y;
                switch (rotate) {
                case 1: nx = h - 1 - y; ny = x; break;
                case 2: nx = w - 1 - x; ny = h - 1 - y; break;
                case 3: nx = y; ny = w - 1 - x; break;
                default: break;
                }
                if (flip) nx = out.width - 1 - nx;
                out.at(nx, ny) = image.at(x, y);
                if (image.indexed()) out.indices[std::size_t(ny) * out.width + nx] = image.indices[std::size_t(y) * w + x];
            }
        image = std::move(out);
        return Ok;
    }
    if (n == "GdipGetImageEncodersSize" || n == "GdipGetImageDecodersSize" ||
        n == "GdipGetImageEncoders" || n == "GdipGetImageDecoders") {
        std::size_t strings = 0;
        for (const auto& e : encoders) {
            for (auto text : {e.name, u"", e.name, e.extensions, e.mime})
                strings += (std::char_traits<char16_t>::length(text) + 1) * 2;
        }
        const Word count = Word(std::size(encoders));
        const Word size = Word(count * sizeof(CodecInfo) + strings);
        if (n.ends_with("Size")) {
            if (!c.arg(0) || !c.arg(1)) return InvalidParameter;
            memory.write<Word>(c.arg(0), count);
            memory.write<Word>(c.arg(1), size);
            return Ok;
        }
        if (Word(c.arg(0)) != count || Word(c.arg(1)) != size || !c.arg(2)) return InvalidParameter;
        const bool decoding = n.find("Decoders") != n.npos;
        Va text_at = c.arg(2) + count * sizeof(CodecInfo);
        auto put = [&](const char16_t* text) {
            const auto at = text_at;
            const auto bytes = (std::char_traits<char16_t>::length(text) + 1) * 2;
            memory.write(at, text, bytes);
            text_at += bytes;
            return at;
        };
        for (Word i = 0; i < count; ++i) {
            const auto& e = encoders[i];
            CodecInfo info{};
            info.clsid = e.clsid;
            info.format = e.format;
            info.name = put(e.name);
            info.dll = put(u"");
            info.description = put(e.name);
            info.extensions = put(e.extensions);
            info.mime = put(e.mime);
            info.flags = 0x10004u | (decoding ? 2u : 1u); // Encoder/Decoder, SupportBitmap, Builtin
            info.version = 1;
            memory.write(c.arg(2) + i * sizeof(CodecInfo), info);
        }
        return Ok;
    }
    if (n == "GdipGetEncoderParameterListSize") { get<Image>(c.arg(0)); return NotImplemented; }
    if (n == "GdipCreateImageAttributes") return publish(c, 0, Attributes{});
    if (n == "GdipCloneImageAttributes") { auto a = get<Attributes>(c.arg(0)); return publish(c, 1, a); }
    if (n == "GdipDisposeImageAttributes") { drop<Attributes>(c.arg(0)); return Ok; }
    if (n == "GdipSetImageAttributesWrapMode") {
        auto& a = get<Attributes>(c.arg(0));
        if (Word(c.arg(1)) > 4) return InvalidParameter;
        a.wrap = int(c.arg(1)); a.color = Word(c.arg(2)); a.clamp = c.arg(3) != 0;
        return Ok;
    }
    if (n == "GdipSetImageAttributesColorMatrix" || n == "GdipSetImageAttributesColorKeys") {
        get<Attributes>(c.arg(0));
        // Disabling an adjustment is always valid; enabling one is not.
        return c.arg(2) ? NotImplemented : Ok;
    }
    if (n == "GdipGetImageThumbnail") {
        auto& image = get<Image>(c.arg(0));
        sync_in(image);
        int w = integer(c, 1), h = integer(c, 2);
        if (!w && !h) w = h = 120;
        check_size(w, h);
        Image thumb(w, h, format_32pargb);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) thumb.at(x, y) = image.pixels[std::size_t(y * image.height / h) * image.width + x * image.width / w];
        return publish(c, 3, std::move(thumb));
    }

    // ---------------------------------------------------------- fonts
    if (n == "GdipCreateFontFamilyFromName") {
        if (!c.arg(0) || !c.arg(2)) return InvalidParameter;
        Family family{c.wide(c.arg(0), 64)};
        if (family.name.empty()) return FontFamilyNotFound;
        family.mono = monospace_name(family.name);
        return publish(c, 2, std::move(family));
    }
    if (n.starts_with("GdipGetGenericFontFamily")) {
        Family family;
        if (n.ends_with("SansSerif")) family.name = u"Microsoft Sans Serif";
        else if (n.ends_with("Serif")) family.name = u"Times New Roman";
        else { family.name = u"Courier New"; family.mono = true; }
        return publish(c, 0, std::move(family));
    }
    if (n == "GdipDeleteFontFamily") { drop<Family>(c.arg(0)); return Ok; }
    if (n == "GdipCloneFontFamily") { auto f = get<Family>(c.arg(0)); return publish(c, 1, std::move(f)); }
    if (n == "GdipGetFamilyName") {
        const auto& family = get<Family>(c.arg(0));
        if (!c.arg(1)) return InvalidParameter;
        auto name = family.name.substr(0, 31);
        name.push_back(0);
        memory.write(c.arg(1), name.data(), name.size() * 2);
        return Ok;
    }
    if (n == "GdipIsStyleAvailable") { get<Family>(c.arg(0)); memory.write<Word>(c.arg(2), 1); return Ok; }
    if (n == "GdipGetEmHeight" || n == "GdipGetCellAscent" || n == "GdipGetCellDescent" || n == "GdipGetLineSpacing") {
        const auto& family = get<Family>(c.arg(0));
        if (!c.arg(2)) return InvalidParameter;
        Font font{family, 2048, int(c.arg(1)), 2};
        auto face = make_font(font, 2048);
        double value = 2048;
        if (n == "GdipGetCellAscent") value = CTFontGetAscent(face.get());
        else if (n == "GdipGetCellDescent") value = CTFontGetDescent(face.get());
        else if (n == "GdipGetLineSpacing") value = CTFontGetAscent(face.get()) + CTFontGetDescent(face.get()) + CTFontGetLeading(face.get());
        memory.write<std::uint16_t>(c.arg(2), std::uint16_t(std::lround(std::clamp(value, 0., 65535.))));
        return Ok;
    }
    if (n == "GdipCreateFont") {
        Font font;
        font.family = get<Family>(c.arg(0));
        font.size = real(c, 1);
        font.style = int(c.arg(2));
        font.unit = Word(c.arg(3));
        if (font.size <= 0 || font.unit > 6 || font.unit == 1) return InvalidParameter;
        return publish(c, 4, std::move(font));
    }
    struct LogFont {
        int height, width, escapement, orientation, weight;
        Byte italic, underline, strike, charset, out_precision, clip_precision, quality, pitch;
    };
    static_assert(sizeof(LogFont) == 28);
    auto from_logfont = [&](const LogFont& lf, std::u16string face) {
        Font font;
        font.family.name = face.empty() ? u"Microsoft Sans Serif" : std::move(face);
        font.family.mono = monospace_name(font.family.name) || (lf.pitch & 3) == 1;
        // A positive height is a cell; scale it to the em using the face.
        double em = std::abs(lf.height);
        if (lf.height > 0) {
            auto face_font = make_font(font, 100);
            const double cell = CTFontGetAscent(face_font.get()) + CTFontGetDescent(face_font.get());
            if (cell > 0) em = lf.height * 100 / cell;
        }
        if (!lf.height) em = 13;
        font.size = float(em);
        font.unit = 0; // UnitWorld, i.e. device pixels for a DC graphics
        font.style = (lf.weight >= 600 ? 1 : 0) | (lf.italic ? 2 : 0) | (lf.underline ? 4 : 0) | (lf.strike ? 8 : 0);
        return font;
    };
    if (n == "GdipCreateFontFromLogfontW" || n == "GdipCreateFontFromLogfontA") {
        if (!c.arg(1) || !c.arg(2)) return InvalidParameter;
        const auto lf = memory.read<LogFont>(c.arg(1));
        std::u16string face;
        if (n.ends_with('W')) {
            for (int i = 0; i < 32; ++i) { auto ch = memory.read<char16_t>(c.arg(1) + 28 + i * 2); if (!ch) break; face.push_back(ch); }
        } else {
            std::string bytes;
            for (int i = 0; i < 32; ++i) { auto ch = memory.read<char>(c.arg(1) + 28 + i); if (!ch) break; bytes.push_back(ch); }
            face = utf16(bytes);
        }
        return publish(c, 2, from_logfont(lf, std::move(face)));
    }
    if (n == "GdipCreateFontFromDC") {
        if (!c.arg(1)) return InvalidParameter;
        const auto font = api("GetCurrentObject", {c.arg(0), 6}); // OBJ_FONT
        if (!font) return InvalidParameter;
        const auto scratch = vm.allocate(92);
        struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
        if (!api("GetObjectW", {font, 92, scratch})) return InvalidParameter;
        const auto lf = memory.read<LogFont>(scratch);
        std::u16string face;
        for (int i = 0; i < 32; ++i) { auto ch = memory.read<char16_t>(scratch + 28 + i * 2); if (!ch) break; face.push_back(ch); }
        return publish(c, 1, from_logfont(lf, std::move(face)));
    }
    if (n == "GdipDeleteFont") { drop<Font>(c.arg(0)); return Ok; }
    if (n == "GdipCloneFont") { auto f = get<Font>(c.arg(0)); return publish(c, 1, std::move(f)); }
    if (n == "GdipGetFamily") { auto f = get<Font>(c.arg(0)).family; return publish(c, 1, std::move(f)); }
    if (n == "GdipGetFontStyle") { memory.write<int>(c.arg(1), get<Font>(c.arg(0)).style); return Ok; }
    if (n == "GdipGetFontSize") { memory.write<float>(c.arg(1), get<Font>(c.arg(0)).size); return Ok; }
    if (n == "GdipGetFontUnit") { memory.write<Word>(c.arg(1), get<Font>(c.arg(0)).unit); return Ok; }
    if (n == "GdipGetFontHeight" || n == "GdipGetFontHeightGivenDPI") {
        const auto& font = get<Font>(c.arg(0));
        const bool given = n.ends_with("DPI");
        double pixels;
        const auto out_at = c.arg(2);
        if (!out_at) return InvalidParameter;
        if (given) {
            const float dpi = real(c, 1);
            Graphics g;
            pixels = em_pixels(font, &g) * dpi / 96;
        } else if (c.arg(1)) pixels = em_world(font, get<Graphics>(c.arg(1)));
        else pixels = em_pixels(font, nullptr);
        auto face = make_font(font, 100);
        const double spacing = (CTFontGetAscent(face.get()) + CTFontGetDescent(face.get()) + CTFontGetLeading(face.get())) / 100;
        memory.write<float>(out_at, float(pixels * spacing));
        return Ok;
    }
    if (n == "GdipGetLogFontW" || n == "GdipGetLogFontA") {
        const auto& font = get<Font>(c.arg(0));
        if (!c.arg(2)) return InvalidParameter;
        const double em = c.arg(1) ? em_world(font, get<Graphics>(c.arg(1))) * get<Graphics>(c.arg(1)).page().a : em_pixels(font, nullptr);
        LogFont lf{};
        lf.height = -int(std::lround(em));
        lf.weight = font.style & 1 ? 700 : 400;
        lf.italic = font.style & 2 ? 1 : 0;
        lf.underline = font.style & 4 ? 1 : 0;
        lf.strike = font.style & 8 ? 1 : 0;
        lf.charset = 1; // DEFAULT_CHARSET
        lf.quality = 5; // CLEARTYPE_QUALITY
        lf.pitch = font.family.mono ? 1 : 0;
        memory.write(c.arg(2), lf);
        auto name = font.family.name.substr(0, 31);
        if (n.ends_with('W')) {
            name.push_back(0);
            memory.write(c.arg(2) + 28, name.data(), name.size() * 2);
        } else {
            auto bytes = utf8(name).substr(0, 31);
            bytes.push_back(0);
            memory.write(c.arg(2) + 28, bytes.data(), bytes.size());
        }
        return Ok;
    }

    // ---------------------------------------------------------- string formats
    if (n == "GdipCreateStringFormat") {
        Format f;
        f.flags = Word(c.arg(0));
        f.language = Word(c.arg(1));
        return publish(c, 2, std::move(f));
    }
    if (n == "GdipStringFormatGetGenericDefault" || n == "GdipStringFormatGetGenericTypographic") {
        // The generic formats are shared objects that callers do not own.
        const bool typographic = n.ends_with("Typographic");
        auto& id = typographic ? generic_typographic : generic_default;
        if (!id) {
            Format f;
            if (typographic) {
                f.typographic = true;
                f.flags = 0x4000 | 0x2000 | 0x4; // NoClip, LineLimit, FitBlackBox
                f.trimming = 0;
            }
            id = add(Object(std::move(f)));
        }
        out(c.arg(0), id);
        return Ok;
    }
    if (n == "GdipCloneStringFormat") { auto f = get<Format>(c.arg(0)); return publish(c, 1, std::move(f)); }
    if (n == "GdipDeleteStringFormat") {
        get<Format>(c.arg(0));
        if (c.arg(0) != generic_default && c.arg(0) != generic_typographic) objects.erase(c.arg(0));
        return Ok;
    }
    auto format_field = [&](int Format::* member, int high) -> Va {
        auto& f = get<Format>(c.arg(0));
        if (n.starts_with("GdipSet")) {
            if (int(c.arg(1)) < 0 || int(c.arg(1)) > high) return InvalidParameter;
            f.*member = int(c.arg(1));
        } else {
            if (!c.arg(1)) return InvalidParameter;
            memory.write<int>(c.arg(1), f.*member);
        }
        return Ok;
    };
    if (n.ends_with("StringFormatAlign")) return format_field(&Format::align, 2);
    if (n.ends_with("StringFormatLineAlign")) return format_field(&Format::line_align, 2);
    if (n.ends_with("StringFormatTrimming")) return format_field(&Format::trimming, 5);
    if (n.ends_with("StringFormatHotkeyPrefix")) return format_field(&Format::hotkey, 2);
    if (n == "GdipSetStringFormatFlags") { get<Format>(c.arg(0)).flags = Word(c.arg(1)); return Ok; }
    if (n == "GdipGetStringFormatFlags") { memory.write<Word>(c.arg(1), get<Format>(c.arg(0)).flags); return Ok; }
    if (n == "GdipSetStringFormatMeasurableCharacterRanges") {
        auto& f = get<Format>(c.arg(0));
        const int count = integer(c, 1);
        if (count < 0 || count > 32 || (count && !c.arg(2))) return count > 32 ? ValueOverflow : InvalidParameter;
        f.ranges.clear();
        for (int i = 0; i < count; ++i)
            f.ranges.emplace_back(memory.read<int>(c.arg(2) + i * 8), memory.read<int>(c.arg(2) + i * 8 + 4));
        for (auto& [first, length] : f.ranges) {
            if (length < 0) { first += length; length = -length; }
            if (first < 0) return InvalidParameter;
        }
        return Ok;
    }
    if (n == "GdipGetStringFormatMeasurableCharacterRangeCount") {
        memory.write<int>(c.arg(1), int(get<Format>(c.arg(0)).ranges.size()));
        return Ok;
    }

    // ---------------------------------------------------------- regions
    if (n == "GdipCreateRegion") return publish(c, 0, Region{});
    if (n == "GdipCreateRegionRect" || n == "GdipCreateRegionRectI") {
        if (!c.arg(0)) return InvalidParameter;
        CGRect r;
        if (n.ends_with('I')) { auto q = memory.read<RectI>(c.arg(0)); r = CGRectMake(q.x, q.y, q.w, q.h); }
        else { auto q = memory.read<RectF>(c.arg(0)); r = CGRectMake(q.x, q.y, q.w, q.h); }
        auto region = Region::leaf(rect_path(CGRectStandardize(r)));
        return publish(c, 1, std::move(region));
    }
    if (n == "GdipCreateRegionPath") {
        const auto& p = get<Path>(c.arg(0));
        auto region = Region::leaf(share(build(p)), p.fill == 0);
        return publish(c, 1, std::move(region));
    }
    if (n == "GdipCreateRegionHrgn") {
        if (!c.arg(1)) return InvalidParameter;
        const auto size = api("GetRegionData", {c.arg(0), 0, 0});
        auto path = CGPathCreateMutable();
        if (size >= 32) {
            const auto buffer = vm.allocate(size);
            struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, buffer};
            if (api("GetRegionData", {c.arg(0), size, buffer}) == size) {
                const auto count = memory.read<Word>(buffer + 8);
                for (Word i = 0; i < count && 32 + Va(i) * 16 + 16 <= size; ++i) {
                    const auto r = memory.read<Rect>(buffer + 32 + i * 16);
                    CGPathAddRect(path, nullptr, CGRectMake(r.left, r.top, r.right - r.left, r.bottom - r.top));
                }
            }
        } else {
            const auto scratch = vm.allocate(16);
            struct Release { VirtualMemory& vm; Va at; ~Release() { vm.release(at); } } release{vm, scratch};
            if (!api("GetRgnBox", {c.arg(0), scratch})) { CGPathRelease(path); return InvalidParameter; }
            const auto r = memory.read<Rect>(scratch);
            CGPathAddRect(path, nullptr, CGRectMake(r.left, r.top, r.right - r.left, r.bottom - r.top));
        }
        auto region = Region::leaf(share(path));
        return publish(c, 1, std::move(region));
    }
    if (n == "GdipCloneRegion") { auto r = get<Region>(c.arg(0)); return publish(c, 1, std::move(r)); }
    if (n == "GdipDeleteRegion") { drop<Region>(c.arg(0)); return Ok; }
    if (n == "GdipSetInfinite") { get<Region>(c.arg(0)) = {}; return Ok; }
    if (n == "GdipSetEmpty") { auto& r = get<Region>(c.arg(0)); r = Region::empty(); return Ok; }
    if (n.starts_with("GdipCombineRegion")) {
        auto& target = get<Region>(c.arg(0));
        Region other;
        if (n == "GdipCombineRegionRect" || n == "GdipCombineRegionRectI") {
            if (!c.arg(1)) return InvalidParameter;
            CGRect r;
            if (n.ends_with('I')) { auto q = memory.read<RectI>(c.arg(1)); r = CGRectMake(q.x, q.y, q.w, q.h); }
            else { auto q = memory.read<RectF>(c.arg(1)); r = CGRectMake(q.x, q.y, q.w, q.h); }
            other = Region::leaf(rect_path(CGRectStandardize(r)));
        } else if (n == "GdipCombineRegionPath") {
            const auto& p = get<Path>(c.arg(1));
            other = Region::leaf(share(build(p)), p.fill == 0);
        } else other = get<Region>(c.arg(1));
        if (Word(c.arg(2)) > 5) return InvalidParameter;
        combine(target, other, int(c.arg(2)));
        return Ok;
    }
    if (n == "GdipTranslateRegion" || n == "GdipTranslateRegionI") {
        auto& r = get<Region>(c.arg(0));
        const bool ints = n.ends_with('I');
        const double dx = ints ? integer(c, 1) : real(c, 1), dy = ints ? integer(c, 2) : real(c, 2);
        r = transformed(r, CGAffineTransformMakeTranslation(dx, dy));
        return Ok;
    }
    if (n == "GdipGetRegionBounds" || n == "GdipGetRegionBoundsI") {
        const auto& r = get<Region>(c.arg(0));
        get<Graphics>(c.arg(1));
        if (!c.arg(2)) return InvalidParameter;
        const auto box = region_bounds(r);
        if (n.ends_with('I')) memory.write(c.arg(2), RectI{int(std::floor(box.origin.x)), int(std::floor(box.origin.y)),
                                                          int(std::ceil(box.size.width)), int(std::ceil(box.size.height))});
        else memory.write(c.arg(2), RectF{float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)});
        return Ok;
    }
    if (n == "GdipGetRegionHRgn") {
        const auto region = get<Region>(c.arg(0));
        get<Graphics>(c.arg(1));
        if (!c.arg(2)) return InvalidParameter;
        memory.write<Va>(c.arg(2), make_hrgn(region));
        return Ok;
    }
    if (n == "GdipIsEmptyRegion" || n == "GdipIsInfiniteRegion") {
        const auto& r = get<Region>(c.arg(0));
        get<Graphics>(c.arg(1));
        if (!c.arg(2)) return InvalidParameter;
        const bool value = n == "GdipIsInfiniteRegion" ? r.infinite() : (!r.infinite() && CGRectIsEmpty(region_bounds(r)));
        memory.write<Word>(c.arg(2), value);
        return Ok;
    }
    if (n == "GdipIsVisibleRegionPoint" || n == "GdipIsVisibleRegionPointI") {
        const auto& r = get<Region>(c.arg(0));
        const bool ints = n.ends_with('I');
        const double x = ints ? integer(c, 1) : real(c, 1), y = ints ? integer(c, 2) : real(c, 2);
        if (!c.arg(4)) return InvalidParameter;
        memory.write<Word>(c.arg(4), region_contains(r, CGPointMake(x, y)));
        return Ok;
    }

    // ---------------------------------------------------------- matrices
    if (n == "GdipCreateMatrix") return publish(c, 0, Matrix{});
    if (n == "GdipCreateMatrix2") return publish(c, 6, Matrix{CGAffineTransformMake(real(c, 0), real(c, 1), real(c, 2), real(c, 3), real(c, 4), real(c, 5))});
    if (n == "GdipCreateMatrix3" || n == "GdipCreateMatrix3I") {
        if (!c.arg(0) || !c.arg(1)) return InvalidParameter;
        RectF r;
        PointF p[3];
        if (n.ends_with('I')) {
            auto q = memory.read<RectI>(c.arg(0)); r = {float(q.x), float(q.y), float(q.w), float(q.h)};
            for (int i = 0; i < 3; ++i) { auto v = memory.read<PointI>(c.arg(1) + i * 8); p[i] = {float(v.x), float(v.y)}; }
        } else {
            r = memory.read<RectF>(c.arg(0));
            for (int i = 0; i < 3; ++i) p[i] = memory.read<PointF>(c.arg(1) + i * 8);
        }
        if (!r.w || !r.h) return InvalidParameter;
        // Map the rectangle's top-left, top-right and bottom-left corners.
        const double a = (p[1].x - p[0].x) / r.w, b = (p[1].y - p[0].y) / r.w;
        const double cc = (p[2].x - p[0].x) / r.h, d = (p[2].y - p[0].y) / r.h;
        const double tx = p[0].x - a * r.x - cc * r.y, ty = p[0].y - b * r.x - d * r.y;
        return publish(c, 2, Matrix{CGAffineTransformMake(a, b, cc, d, tx, ty)});
    }
    if (n == "GdipCloneMatrix") { auto m = get<Matrix>(c.arg(0)); return publish(c, 1, m); }
    if (n == "GdipDeleteMatrix") { drop<Matrix>(c.arg(0)); return Ok; }
    if (n == "GdipSetMatrixElements") {
        get<Matrix>(c.arg(0)).m = CGAffineTransformMake(real(c, 1), real(c, 2), real(c, 3), real(c, 4), real(c, 5), real(c, 6));
        return Ok;
    }
    if (n == "GdipGetMatrixElements") {
        const auto m = get<Matrix>(c.arg(0)).m;
        if (!c.arg(1)) return InvalidParameter;
        const float v[]{float(m.a), float(m.b), float(m.c), float(m.d), float(m.tx), float(m.ty)};
        memory.write(c.arg(1), v, sizeof(v));
        return Ok;
    }
    if (n == "GdipMultiplyMatrix") return order(get<Matrix>(c.arg(0)).m, get<Matrix>(c.arg(1)).m, Word(c.arg(2)));
    if (n == "GdipTranslateMatrix") return order(get<Matrix>(c.arg(0)).m, CGAffineTransformMakeTranslation(real(c, 1), real(c, 2)), Word(c.arg(3)));
    if (n == "GdipScaleMatrix") return order(get<Matrix>(c.arg(0)).m, CGAffineTransformMakeScale(real(c, 1), real(c, 2)), Word(c.arg(3)));
    if (n == "GdipRotateMatrix") return order(get<Matrix>(c.arg(0)).m, CGAffineTransformMakeRotation(real(c, 1) * std::numbers::pi / 180), Word(c.arg(2)));
    if (n == "GdipShearMatrix") return order(get<Matrix>(c.arg(0)).m, CGAffineTransformMake(1, real(c, 2), real(c, 1), 1, 0, 0), Word(c.arg(3)));
    if (n == "GdipInvertMatrix") {
        auto& m = get<Matrix>(c.arg(0)).m;
        if (std::abs(m.a * m.d - m.b * m.c) < 1e-12) return InvalidParameter;
        m = CGAffineTransformInvert(m);
        return Ok;
    }
    if (n == "GdipTransformMatrixPoints" || n == "GdipTransformMatrixPointsI" || n == "GdipVectorTransformMatrixPoints") {
        const auto m = get<Matrix>(c.arg(0)).m;
        const bool ints = n.ends_with('I');
        auto pts = points(c, 1, 2, ints, 1);
        const bool vector = n.starts_with("GdipVector");
        for (std::size_t i = 0; i < pts.size(); ++i) {
            auto q = vector ? CGPointApplyAffineTransform(CGPointMake(pts[i].x, pts[i].y), CGAffineTransformMake(m.a, m.b, m.c, m.d, 0, 0))
                            : CGPointApplyAffineTransform(CGPointMake(pts[i].x, pts[i].y), m);
            if (ints) memory.write(c.arg(1) + i * 8, PointI{int(std::lround(q.x)), int(std::lround(q.y))});
            else memory.write(c.arg(1) + i * 8, PointF{float(q.x), float(q.y)});
        }
        return Ok;
    }
    if (n == "GdipIsMatrixIdentity" || n == "GdipIsMatrixInvertible") {
        const auto m = get<Matrix>(c.arg(0)).m;
        if (!c.arg(1)) return InvalidParameter;
        const bool value = n == "GdipIsMatrixIdentity" ? CGAffineTransformIsIdentity(m) : std::abs(m.a * m.d - m.b * m.c) >= 1e-12;
        memory.write<Word>(c.arg(1), value);
        return Ok;
    }
    return NotImplemented;
}


GdiPlus::GdiPlus(Memory& memory, VirtualMemory& vm, Gui& gui, Files& files)
    : impl_(std::make_unique<Impl>(memory, vm, gui, files)) {}
GdiPlus::~GdiPlus() = default;

void GdiPlus::bind(RegisterService service) { impl_->service = std::move(service); }

// The rest of the documented flat API. Each function returns the GDI+
// status NotImplemented, so programs that resolve the whole table at
// startup (wxWidgets loads about 600 entry points) can run, and a call
// reports the failure instead of trapping.
constexpr std::string_view not_implemented[]{
    "GdipAddPathClosedCurve", "GdipAddPathClosedCurve2", "GdipAddPathClosedCurve2I",
    "GdipAddPathClosedCurveI", "GdipAddPathCurve", "GdipAddPathCurve2", "GdipAddPathCurve2I",
    "GdipAddPathCurve3", "GdipAddPathCurve3I", "GdipAddPathCurveI", "GdipAddPathString",
    "GdipAddPathStringI", "GdipBeginContainer", "GdipBeginContainer2", "GdipBeginContainerI",
    "GdipClearPathMarkers", "GdipCloneCustomLineCap", "GdipComment", "GdipCreateAdjustableArrowCap",
    "GdipCreateBitmapFromDirectDrawSurface", "GdipCreateBitmapFromResource", "GdipCreateCachedBitmap",
    "GdipCreateCustomLineCap", "GdipCreateFromHWNDICM", "GdipCreateLineBrushFromRectWithAngle",
    "GdipCreateLineBrushFromRectWithAngleI", "GdipCreateMetafileFromEmf", "GdipCreateMetafileFromFile",
    "GdipCreateMetafileFromStream", "GdipCreateMetafileFromWmf", "GdipCreateMetafileFromWmfFile",
    "GdipCreatePathGradient", "GdipCreatePathGradientFromPath", "GdipCreatePathGradientI",
    "GdipCreatePathIter", "GdipCreateRegionRgnData", "GdipCreateStreamOnFile", "GdipCreateTexture",
    "GdipCreateTexture2", "GdipCreateTexture2I", "GdipCreateTextureIA", "GdipCreateTextureIAI",
    "GdipDeleteCachedBitmap", "GdipDeleteCustomLineCap", "GdipDeletePathIter",
    "GdipDeletePrivateFontCollection", "GdipDrawBeziers", "GdipDrawBeziersI", "GdipDrawCachedBitmap",
    "GdipDrawClosedCurve", "GdipDrawClosedCurve2", "GdipDrawClosedCurve2I", "GdipDrawClosedCurveI",
    "GdipDrawCurve", "GdipDrawCurve2", "GdipDrawCurve2I", "GdipDrawCurve3", "GdipDrawCurve3I",
    "GdipDrawCurveI", "GdipDrawDriverString", "GdipDrawImagePoints", "GdipDrawImagePointsI",
    "GdipDrawImagePointsRect", "GdipDrawImagePointsRectI", "GdipEndContainer",
    "GdipEnumerateMetafileDestPoint", "GdipEnumerateMetafileDestPointI", "GdipEnumerateMetafileDestPoints",
    "GdipEnumerateMetafileDestPointsI", "GdipEnumerateMetafileDestRect", "GdipEnumerateMetafileDestRectI",
    "GdipEnumerateMetafileSrcRectDestPoint", "GdipEnumerateMetafileSrcRectDestPointI",
    "GdipEnumerateMetafileSrcRectDestPoints", "GdipEnumerateMetafileSrcRectDestPointsI",
    "GdipEnumerateMetafileSrcRectDestRect", "GdipEnumerateMetafileSrcRectDestRectI", "GdipFillClosedCurve",
    "GdipFillClosedCurve2", "GdipFillClosedCurve2I", "GdipFillClosedCurveI",
    "GdipGetAdjustableArrowCapFillState", "GdipGetAdjustableArrowCapHeight",
    "GdipGetAdjustableArrowCapMiddleInset", "GdipGetAdjustableArrowCapWidth", "GdipGetAllPropertyItems",
    "GdipGetCustomLineCapBaseCap", "GdipGetCustomLineCapBaseInset", "GdipGetCustomLineCapStrokeCaps",
    "GdipGetCustomLineCapStrokeJoin", "GdipGetCustomLineCapType", "GdipGetCustomLineCapWidthScale",
    "GdipGetEncoderParameterList", "GdipGetFontCollectionFamilyCount", "GdipGetFontCollectionFamilyList",
    "GdipGetHemfFromMetafile", "GdipGetImageAttributesAdjustedPalette", "GdipGetLineBlend",
    "GdipGetLineBlendCount", "GdipGetLineGammaCorrection", "GdipGetLinePresetBlend",
    "GdipGetLinePresetBlendCount", "GdipGetLineRect", "GdipGetLineRectI", "GdipGetLineTransform",
    "GdipGetLineWrapMode", "GdipGetMetafileDownLevelRasterizationLimit", "GdipGetMetafileHeaderFromEmf",
    "GdipGetMetafileHeaderFromFile", "GdipGetMetafileHeaderFromMetafile", "GdipGetMetafileHeaderFromStream",
    "GdipGetNearestColor", "GdipGetPathData", "GdipGetPathGradientBlend", "GdipGetPathGradientBlendCount",
    "GdipGetPathGradientCenterColor", "GdipGetPathGradientCenterPoint", "GdipGetPathGradientCenterPointI",
    "GdipGetPathGradientFocusScales", "GdipGetPathGradientGammaCorrection", "GdipGetPathGradientPath",
    "GdipGetPathGradientPointCount", "GdipGetPathGradientPresetBlend", "GdipGetPathGradientPresetBlendCount",
    "GdipGetPathGradientRect", "GdipGetPathGradientRectI", "GdipGetPathGradientSurroundColorCount",
    "GdipGetPathGradientSurroundColorsWithCount", "GdipGetPathGradientTransform",
    "GdipGetPathGradientWrapMode", "GdipGetPathLastPoint", "GdipGetPenCompoundArray",
    "GdipGetPenCompoundCount", "GdipGetPenCustomEndCap", "GdipGetPenCustomStartCap", "GdipGetPenDashArray",
    "GdipGetPenDashCap197819", "GdipGetPenDashCount", "GdipGetPenDashOffset", "GdipGetPenEndCap",
    "GdipGetPenFillType", "GdipGetPenLineJoin", "GdipGetPenMiterLimit", "GdipGetPenMode",
    "GdipGetPenStartCap", "GdipGetPenTransform", "GdipGetRegionData", "GdipGetRegionDataSize",
    "GdipGetRegionScans", "GdipGetRegionScansCount", "GdipGetRegionScansI", "GdipGetRenderingOrigin",
    "GdipGetStringFormatDigitSubstitution", "GdipGetStringFormatTabStopCount", "GdipGetStringFormatTabStops",
    "GdipGetTextContrast", "GdipGetTextureImage", "GdipGetTextureTransform", "GdipGetTextureWrapMode",
    "GdipImageForceValidation", "GdipIsEqualRegion", "GdipIsMatrixEqual", "GdipIsOutlineVisiblePathPoint",
    "GdipIsOutlineVisiblePathPointI", "GdipIsVisibleClipEmpty", "GdipIsVisiblePoint", "GdipIsVisiblePointI",
    "GdipIsVisibleRect", "GdipIsVisibleRectI", "GdipIsVisibleRegionRect", "GdipIsVisibleRegionRectI",
    "GdipMeasureDriverString", "GdipMultiplyLineTransform", "GdipMultiplyPathGradientTransform",
    "GdipMultiplyPenTransform", "GdipMultiplyTextureTransform", "GdipNewInstalledFontCollection",
    "GdipNewPrivateFontCollection", "GdipPathIterCopyData", "GdipPathIterEnumerate", "GdipPathIterGetCount",
    "GdipPathIterGetSubpathCount", "GdipPathIterHasCurve", "GdipPathIterIsValid", "GdipPathIterNextMarker",
    "GdipPathIterNextMarkerPath", "GdipPathIterNextPathType", "GdipPathIterNextSubpath",
    "GdipPathIterNextSubpathPath", "GdipPathIterRewind", "GdipPlayMetafileRecord", "GdipPrivateAddFontFile",
    "GdipPrivateAddMemoryFont", "GdipRecordMetafile", "GdipRecordMetafileFileName",
    "GdipRecordMetafileFileNameI", "GdipRecordMetafileI", "GdipRecordMetafileStream",
    "GdipRecordMetafileStreamI", "GdipResetImageAttributes", "GdipResetLineTransform",
    "GdipResetPageTransform", "GdipResetPathGradientTransform", "GdipResetPenTransform",
    "GdipResetTextureTransform", "GdipReversePath", "GdipRotateLineTransform",
    "GdipRotatePathGradientTransform", "GdipRotatePenTransform", "GdipRotateTextureTransform", "GdipSaveAdd",
    "GdipSaveAddImage", "GdipScaleLineTransform", "GdipScalePathGradientTransform", "GdipScalePenTransform",
    "GdipScaleTextureTransform", "GdipSetAdjustableArrowCapFillState", "GdipSetAdjustableArrowCapHeight",
    "GdipSetAdjustableArrowCapMiddleInset", "GdipSetAdjustableArrowCapWidth", "GdipSetClipHrgn",
    "GdipSetCustomLineCapBaseCap", "GdipSetCustomLineCapBaseInset", "GdipSetCustomLineCapStrokeCaps",
    "GdipSetCustomLineCapStrokeJoin", "GdipSetCustomLineCapWidthScale",
    "GdipSetImageAttributesCachedBackground", "GdipSetImageAttributesGamma", "GdipSetImageAttributesNoOp",
    "GdipSetImageAttributesOutputChannel", "GdipSetImageAttributesOutputChannelColorProfile",
    "GdipSetImageAttributesRemapTable", "GdipSetImageAttributesThreshold",
    "GdipSetImageAttributesToIdentity", "GdipSetLineBlend", "GdipSetLineGammaCorrection",
    "GdipSetLineLinearBlend", "GdipSetLinePresetBlend", "GdipSetLineSigmaBlend", "GdipSetLineTransform",
    "GdipSetLineWrapMode", "GdipSetMetafileDownLevelRasterizationLimit", "GdipSetPathGradientBlend",
    "GdipSetPathGradientCenterColor", "GdipSetPathGradientCenterPoint", "GdipSetPathGradientCenterPointI",
    "GdipSetPathGradientFocusScales", "GdipSetPathGradientGammaCorrection", "GdipSetPathGradientLinearBlend",
    "GdipSetPathGradientPath", "GdipSetPathGradientPresetBlend", "GdipSetPathGradientSigmaBlend",
    "GdipSetPathGradientSurroundColorsWithCount", "GdipSetPathGradientTransform",
    "GdipSetPathGradientWrapMode", "GdipSetPathMarker", "GdipSetPenCompoundArray", "GdipSetPenCustomEndCap",
    "GdipSetPenCustomStartCap", "GdipSetPenDashCap197819", "GdipSetPenDashOffset", "GdipSetPenMode",
    "GdipSetPenTransform", "GdipSetPenUnit", "GdipSetStringFormatDigitSubstitution",
    "GdipSetStringFormatTabStops", "GdipSetTextureTransform", "GdipSetTextureWrapMode", "GdipTestControl",
    "GdipTransformPoints", "GdipTransformPointsI", "GdipTransformRegion", "GdipTranslateLineTransform",
    "GdipTranslatePathGradientTransform", "GdipTranslatePenTransform", "GdipTranslateTextureTransform",
    "GdipVectorTransformMatrixPointsI", "GdipWarpPath", "GdipWidenPath",
};

bool GdiPlus::supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names) ||
           std::ranges::find(not_implemented, name) != std::end(not_implemented);
}

Va GdiPlus::live_objects() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->objects.size();
}

std::optional<Va> GdiPlus::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    if (std::ranges::find(not_implemented, name) != std::end(not_implemented)) return NotImplemented;
    try {
        return impl_->invoke(name, c);
    } catch (const Failure& f) {
        return f.status;
    } catch (const MemoryFault&) {
        return InvalidParameter;
    } catch (const std::bad_alloc&) {
        return OutOfMemory;
    }
}

} // namespace transmute::win64
