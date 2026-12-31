#pragma once

#include "win64/gui/fonts.hpp"
#include "win64/gui/regions.hpp"
#include "win64/memory.hpp"

#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/core_text.hpp"

namespace transmute::win64 { class Gui; }

// The objects behind the GDI+ flat API and the drawing they share.
//
// Public references:
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-flatapi-flat
// https://learn.microsoft.com/windows/win32/api/gdiplustypes/
// https://learn.microsoft.com/windows/win32/api/gdiplusenums/
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-constant-image-pixel-format-constants
// and [MS-EMFPLUS] for the stored form of regions and paths.
namespace transmute::win64::gdip {

using Word = std::uint32_t;
using Short = std::uint16_t;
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
inline void require(bool good, Status status = InvalidParameter) { if (!good) throw Failure{status}; }

struct CfRelease { void operator()(CFTypeRef p) const { if (p) CFRelease(p); } };
template<class T> using Ref = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;

using Point = CGPoint;
using Transform = CGAffineTransform;
struct PointF { float x, y; bool operator==(const PointF&) const = default; };
struct PointI { int x, y; };
struct RectF { float x, y, w, h; };
struct RectI { int x, y, w, h; };
static_assert(sizeof(RectF) == 16 && sizeof(RectI) == 16);

inline Point apply(PointF p, const Transform& m) { return CGPointApplyAffineTransform(CGPointMake(p.x, p.y), m); }
inline double determinant(const Transform& m) { return m.a * m.d - m.b * m.c; }
inline double scale_of(const Transform& m) { return std::sqrt(std::abs(determinant(m))); }

struct Object { virtual ~Object() = default; };

struct MatrixObject final : Object {
    Transform m{CGAffineTransformIdentity};
    explicit MatrixObject(Transform t = CGAffineTransformIdentity) : m(t) {}
};

// ------------------------------------------------------------------ colours

// Colours are straight 0xAARRGGBB unless a name says otherwise.
inline Word premultiply(Word argb) {
    const Word a = argb >> 24;
    if (a == 255) return argb;
    const auto ch = [&](unsigned shift) { return (((argb >> shift) & 255) * a + 127) / 255 << shift; };
    return (a << 24) | ch(16) | ch(8) | ch(0);
}
inline Word unpremultiply(Word p) {
    const Word a = p >> 24;
    if (a == 255 || !a) return a ? p : 0;
    const auto ch = [&](unsigned shift) { return std::min<Word>(255, (((p >> shift) & 255) * 255 + a / 2) / a) << shift; };
    return (a << 24) | ch(16) | ch(8) | ch(0);
}
// Straight colours mixed by premultiplied weight; `t` is 0 for a, 1 for b.
Word mix(Word a, Word b, double t, bool gamma = false);
// `source` over or, with `copy`, instead of `under`, through `coverage`.
Word blend(Word under, Word source, unsigned coverage, bool copy);

// ------------------------------------------------------------------- paths

enum PointType : Byte { type_start = 0, type_line = 1, type_bezier = 3, type_mask = 7,
                        type_dash = 0x10, type_marker = 0x20, type_close = 0x80 };

struct Path final : Object {
    std::vector<PointF> points;
    std::vector<Byte> types;
    int fill{};             // FillModeAlternate (0) or FillModeWinding (1)
    bool fresh{true};       // the next point starts a figure

    void start(PointF p);                    // the first point of an addition
    void line(PointF p) { points.push_back(p); types.push_back(type_line); }
    void bezier(PointF a, PointF b, PointF c);
    void close();
    void polygon(std::span<const PointF> list);
    void rectangle(RectF r);
    void ellipse(RectF r);
    void arc(RectF r, float from, float sweep);
    void pie(RectF r, float from, float sweep);
    void curve(std::span<const PointF> list, float tension, std::size_t first, std::size_t segments);
    void closed_curve(std::span<const PointF> list, float tension);
    void append(const Path& other, bool connect);
    void transform(const Transform& m);
    void flatten(const Transform& m, float flatness);   // into as many lines as GDI+ makes
    void reverse();
    RectF bounds(const Transform& m) const;  // of every point, control points too
};
// Figures as a [first, last] range of points each.
std::vector<std::pair<std::size_t, std::size_t>> figures(const Path& path);

struct PathIterator final : Object {
    Path path;
    std::size_t subpath{}, marker{}, kind{}, kind_end{};
};

struct Polyline { std::vector<Point> points; bool closed{}; };
std::vector<Polyline> polylines(const Path& path, const Transform& m, double tolerance = .1);
std::vector<Polyline> polylines(CGPathRef path, double tolerance = .1);
Ref<CGPathRef> outline(std::span<const Polyline> lines);
Path to_path(CGPathRef path, int fill);

// ----------------------------------------------------------------- regions

// The tree that GdipGetRegionData stores: operations over rectangles and
// paths. CombineMode gives the operation numbers.
struct Region final : Object {
    enum Kind : Word { Intersect = 1, Union = 2, Xor = 3, Exclude = 4, Complement = 5,
                       Rectangle = 0x10000000, Figure = 0x10000001, Empty = 0x10000002, Infinite = 0x10000003 };
    struct Node {
        Word kind{Infinite};
        RectF rect{};
        Path path;
        std::shared_ptr<const Node> a, b;
    };
    using Tree = std::shared_ptr<const Node>;
    Tree root;

    Region();
    explicit Region(Tree t) : root(std::move(t)) {}
    explicit Region(RectF r);
    explicit Region(const Path& p);
    static Region nothing();

    bool infinite() const { return root->kind == Infinite; }
    void combine(const Region& other, int mode);
    void transform(const Transform& m);
    // Whole pixels, for the region seen through a transform.
    regions::Region scans(const Transform& m = CGAffineTransformIdentity) const;
    std::vector<Byte> store() const;
    static Region load(std::span<const Byte> data);
};
constexpr int far = 4194304; // an infinite region reaches this far from 0

// ------------------------------------------------------------------ images

struct Guid {
    Word a; Short b, c; Byte d[8];
    bool operator==(const Guid&) const = default;
};
static_assert(sizeof(Guid) == 16);
constexpr Guid codec(Byte last) { return {0x557cf400u + last, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}}; }
constexpr Guid image_format(Byte last) { return {0xb96b3c00u + last, 0x0728, 0x11d3, {0x9d, 0x7b, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}}; }
constexpr Guid raw_undefined = image_format(0xa9), raw_memory = image_format(0xaa), raw_bmp = image_format(0xab),
               raw_emf = image_format(0xac), raw_wmf = image_format(0xad), raw_jpeg = image_format(0xae),
               raw_png = image_format(0xaf), raw_gif = image_format(0xb0), raw_tiff = image_format(0xb1),
               raw_icon = image_format(0xb5);

constexpr Word format_1bpp = 0x30101, format_4bpp = 0x30402, format_8bpp = 0x30803, format_16gray = 0x101004,
               format_16rgb555 = 0x21005, format_16rgb565 = 0x21006, format_16argb1555 = 0x61007,
               format_24rgb = 0x21808, format_32rgb = 0x22009, format_32argb = 0x26200a, format_32pargb = 0xe200b,
               format_48rgb = 0x10300c, format_64argb = 0x34400d, format_64pargb = 0x1c400e;
constexpr bool indexed(Word format) { return format & 0x10000; }
constexpr bool has_alpha(Word format) { return format & 0x40000; }
constexpr int bits(Word format) { return int(format >> 8 & 255); }
constexpr Word format_32cmyk = 0x200f;
bool known_format(Word format);      // that a bitmap can have
bool convertible(Word format);       // that GDI+ can read as colours
constexpr std::size_t stride_of(int width, Word format) { return (std::size_t(width) * bits(format) + 31) / 32 * 4; }
constexpr std::size_t row_bytes(int width, Word format) { return (std::size_t(width) * bits(format) + 7) / 8; }

struct Palette { Word flags{}; std::vector<Word> entries; };
Palette default_palette(Word format);
unsigned nearest(const Palette& palette, Word argb);
// Pixels of a row from `x` on, between a stored format and straight ARGB.
void read_pixels(const Byte* row, Word format, const Palette& palette, int x, std::span<Word> out);
void write_pixels(Byte* row, Word format, const Palette& palette, int x, std::span<const Word> in);

struct Property {
    Word id{};
    Short type{};
    std::vector<Byte> value;
};

struct Image;
// The frames of a file with more than one, made when they are asked for.
struct Frames {
    std::size_t count{1};
    bool timed{};                    // frames follow in time, not as pages
    std::mutex mutex;
    virtual ~Frames() = default;
    virtual std::shared_ptr<Image> make(std::size_t index) = 0;
};

// Pixels are kept in their own format, top row first unless a caller's
// buffer says otherwise. Once a program locks them they live in guest memory,
// where a caller's Scan0 buffer always is.
struct Image final : Object {
    int width{}, height{};
    Word format{format_32argb};
    std::ptrdiff_t stride{};
    std::vector<Byte> pixels;        // empty when they are in guest memory
    Va external{};
    Memory* memory{};
    std::shared_ptr<void> hold;      // keeps the guest memory, unless it is the caller's
    double dpi_x{96}, dpi_y{96};
    Palette palette;
    Guid raw{raw_memory};
    Word flags{};
    std::vector<Property> properties;
    std::shared_ptr<Frames> frames;
    std::size_t frame{};
    struct Lock { Va scan{}; RectI area{}; Word format{}, mode{}; std::ptrdiff_t stride{}; bool direct{}, owned{}, active{}; } lock;
    struct Saving { Guid codec; std::u16string file; Va stream{}; std::vector<std::shared_ptr<const Image>> pages; };
    std::optional<Saving> saving;    // a file that further pages can join

    Image(int w, int h, Word f);
    // Bytes of one row, from the byte `from` on.
    void read_row(int y, Byte* to, std::size_t from, std::size_t count) const;
    void write_row(int y, const Byte* data, std::size_t from, std::size_t count);
    // Straight colours.
    void read(int x, int y, std::span<Word> out) const;
    void write(int x, int y, std::span<const Word> in);
    std::vector<Word> read_all() const;
    std::shared_ptr<Image> copy(RectI area, Word format) const;
    std::shared_ptr<Image> clone() const { return copy({0, 0, width, height}, format); }
    void select(std::size_t index);
    void turn(int rotate_flip);
};
void check_size(std::int64_t w, std::int64_t h);
// Up to `count` colours that stand for the image's own.
Palette optimal_palette(const Image& image, unsigned count);
Palette halftone_palette();

struct Codec {
    Guid id, raw;
    const char16_t *name, *kind, *extensions, *mime;
    bool encodes;
    std::vector<Byte> mask, pattern;  // of `length` bytes for each signature
    Word signatures, length;
};
std::span<const Codec> codecs();      // encoders first
std::shared_ptr<Image> decode_image(std::span<const Byte> data);
// A bitmap info header with its palette, and the pixels that go with it.
std::shared_ptr<Image> decode_dib(std::span<const Byte> info, std::span<const Byte> bits, bool icon = false);
std::size_t dib_info_size(std::span<const Byte> header); // with the palette
std::vector<Byte> encode_image(std::span<const std::shared_ptr<const Image>> pages, const Guid& codec, int quality);

// One set of adjustments per ColorAdjustType.
struct Adjustment {
    bool set{}, noop{};
    std::optional<std::array<float, 25>> matrix, grays;
    int matrix_flags{};
    std::optional<std::pair<Word, Word>> key;
    std::optional<float> gamma, threshold;
    std::vector<std::pair<Word, Word>> remap;
    bool active() const { return !noop && (matrix || key || gamma || threshold || !remap.empty()); }
    Word operator()(Word argb) const;
};
struct Attributes final : Object {
    std::array<Adjustment, 5> kinds;  // default, bitmap, brush, pen, text
    int wrap{4};
    Word outside{};
    const Adjustment& of(int kind) const { return kinds[kind].set ? kinds[kind] : kinds[0]; }
};

// ------------------------------------------------------------------ brushes

enum Wrap { Tile = 0, FlipX = 1, FlipY = 2, FlipXY = 3, Clamp = 4 };

struct Gradient { // how a position turns into a mixture
    std::vector<float> factors{1}, positions{0};
    std::vector<Word> colors;             // a preset blend
    std::vector<float> color_positions;
    bool gamma{};
    double factor(double t) const;
    Word operator()(double t, Word from, Word to) const;
};

struct Brush final : Object {
    enum Kind { Solid = 0, Hatch = 1, Texture = 2, PathGradient = 3, Linear = 4 } kind{Solid};
    Word color{0xff000000u}, back{};      // or the ends of a linear gradient
    int hatch{};
    int wrap{Tile};
    Transform transform{CGAffineTransformIdentity};
    Gradient gradient;
    // Linear: from the left to the right edge of `area`, which `transform`
    // turns into the line asked for.
    RectF area{};
    // Path: towards the centre.
    Path path;
    PointF center{};
    std::vector<Word> surround;
    PointF focus{};
    // Texture
    std::shared_ptr<Image> image;
    std::shared_ptr<Attributes> attributes;
};
constexpr int hatch_styles = 53;
// The gradient across `r` at an angle in degrees, clockwise.
void set_line(Brush& brush, RectF r, double angle, bool scalable);
void set_line(Brush& brush, PointF from, PointF to);

// A row of straight colours for the device pixels from (x, y) on.
using Shader = std::function<void(int x, int y, std::span<Word> out)>;
// `device` takes brush space to pixels, whose centres are half a pixel in.
// Pictures are sampled where Graphics::shift puts the centres instead.
Shader shader(const Brush& brush, const Transform& device, PointI origin, bool smooth, double shift);

// Pixels to sample from: a part of an image, premultiplied so that colours
// can be averaged, with what lies around the image.
struct Tiles {
    int width{}, height{}, wrap{Clamp};
    Word outside{};
    Rect part{};                     // of the image that `pixels` holds
    std::vector<Word> pixels;
    Tiles(const Image& image, int wrap, Rect part, const Adjustment* adjust = nullptr);

    Word at(long x, long y) const;
    // Positions count from the centre of the first pixel.
    // Halves go up, also when a scale in single precision makes them a little less.
    Word nearest(double u, double v) const { return at(long(std::floor(u + .5 + 1e-5)), long(std::floor(v + .5 + 1e-5))); }
    Word linear(double u, double v) const;
    Word cubic(double u, double v) const;
    void shrink(int w, int h);       // to an average, for the whole image only
};

// --------------------------------------------------------------------- pens

struct Cap final : Object {
    bool arrow{};
    Path fill, stroke;
    int base{}, start{}, end{}, join{};
    float inset{}, scale{1};
    float height{}, width{}, middle{};  // AdjustableArrowCap
    bool filled{true};
    void shape();                       // makes `fill` or `stroke` of the arrow
};

struct Pen final : Object {
    Brush brush;
    float width{1};
    Word unit{};
    int dash{}, start{}, end{}, dash_cap{}, join{}, mode{};
    float miter{10}, offset{};
    std::vector<float> pattern, compound;
    std::shared_ptr<Cap> start_cap, end_cap;
    Transform transform{CGAffineTransformIdentity};
};
// The area a pen covers along lines that are in the pen's own space.
struct Shape { Ref<CGPathRef> path; bool even_odd{}; };
std::vector<Shape> stroke(const Pen& pen, std::vector<Polyline> lines, double width);
std::vector<double> dashes(const Pen& pen);

// --------------------------------------------------------------------- text

struct Family final : Object {
    std::u16string name;
    std::vector<offscreen::fonts::FacePtr> faces;
};
std::shared_ptr<Family> find_family(std::u16string_view name); // the same one each time, or null
const offscreen::fonts::FacePtr& pick(const Family& family, int style);
std::vector<std::shared_ptr<Family>> group_families(std::span<const offscreen::fonts::FacePtr> faces);
std::vector<std::u16string> installed_families();

struct Collection final : Object {
    bool installed{};
    std::vector<std::shared_ptr<Family>> families;
};

struct Font final : Object {
    std::shared_ptr<Family> family;
    float size{};
    int style{};             // FontStyleBold 1, Italic 2, Underline 4, Strikeout 8
    Word unit{3};            // UnitPoint
};
struct FamilyMetrics { int em, ascent, descent, spacing; };
FamilyMetrics metrics(const Family& family, int style);

struct Format final : Object {
    Word flags{}, language{};
    int align{}, line_align{}, trimming{1}, hotkey{}, digits{}, digit_language{};
    float lead{1.f / 6}, trail{1.f / 6}, tracking{1.03f};
    float first_tab{};
    std::vector<float> tabs;
    std::vector<std::pair<int, int>> ranges;
    bool generic{};          // shared, so that no caller deletes it
};
enum : Word { format_rtl = 1, format_vertical = 2, format_no_fit = 4, format_controls = 0x20, format_no_fallback = 0x400,
              format_trailing = 0x800, format_no_wrap = 0x1000, format_line_limit = 0x2000, format_no_clip = 0x4000 };

// Text laid out for one string. Lines keep their own size, `zoom` times that
// of the caller's units, so that very small units stay exact; positions are
// in the caller's units. A vertical format turns the finished lines.
struct TextLine {
    Ref<CTLineRef> line;
    std::size_t start{}, length{};   // in the shown text
    double x{}, top{}, width{};
};
struct TextLayout {
    std::vector<TextLine> lines;
    std::vector<std::size_t> source; // the given index of each shown unit, and of the end
    double zoom{1}, em{}, ascent{}, spacing{};
    std::size_t fitted{};            // units of the given text
    RectF box{};
    Transform turn{CGAffineTransformIdentity};
    CGRect clip{CGRectNull};         // null when nothing clips
    std::vector<std::size_t> marked; // shown units with a hot key's underline
    int style{};
    double thickness{}, underline{}, strike{}; // below the baseline
    bool bold{};
    // The boxes that some of the given characters take up.
    std::vector<CGRect> boxes(std::size_t first, std::size_t count) const;
};
TextLayout lay_out(std::u16string_view text, const Font& font, double em, RectF area, const Format& format);
Path text_path(const TextLayout& layout);
void draw_text(CGContextRef ctx, const TextLayout& layout);
// One face for the driver string calls. A made-up bold is drawn with a line
// around the glyphs.
struct FaceAt { Ref<CTFontRef> font; bool bold{}; };
FaceAt face_at(const Family& family, int style, double em);
constexpr double bold_line = 1. / 28; // of the em

// ---------------------------------------------------------------- graphics

struct Graphics final : Object {
    Va dc{}, window{};
    bool owned_dc{};                 // obtained with GetDC and released on delete
    std::shared_ptr<Image> image;
    double dpi_x{96}, dpi_y{96};

    struct State {
        Transform world{CGAffineTransformIdentity};
        Transform container{CGAffineTransformIdentity}; // page space to pixels of the container
        Word page_unit{1};           // UnitDisplay
        float page_scale{1};
        int smoothing{}, interpolation{3}, compositing{}, quality{}, text_hint{}, pixel_offset{}, contrast{4};
        PointI origin{};
        Region clip;                 // in pixels
        std::optional<Region> outer; // the clip a container started with
    } now;
    struct Saved { Word id; State state; bool container; };
    std::vector<Saved> saved;

    // What a device context was like when the graphics was made for it.
    PointI base{};
    Va base_bitmap{};
    regions::Region base_clip;
    // The clip as pixels, kept while its trees stay the same.
    struct { Region::Tree clip, outer; regions::Region pixels; } seen;
    // A bitmap lends a memory DC of its own, which lasts as long as this.
    Va lent_dc{}, lent_bitmap{}, lent_old{}, lent_bits{};
    bool busy{};                     // while a program has the DC

    double unit(Word unit, bool vertical = false) const; // pixels in one unit
    double per_page_unit(bool vertical = false) const;   // with the page scale, which UnitDisplay goes without
    Transform page() const;
    Transform device() const { return CGAffineTransformConcat(now.world, page()); }
    bool smooth() const { return now.smoothing == 2 || now.smoothing >= 4; }
    // Pixels have their centres on whole coordinates unless told otherwise.
    double shift() const { return now.pixel_offset == 2 || now.pixel_offset == 4 ? 0 : .5; }
};

struct CachedBitmap final : Object { std::shared_ptr<Image> image; };

// Coverage of the pixels in `area`, row by row.
struct Mask {
    Rect area{};
    std::vector<Byte> cover;
    int width() const { return area.right - area.left; }
    Byte* row(int y) { return cover.data() + std::size_t(y - area.top) * width(); }
};
Mask mask_of(std::span<const Shape> shapes, Rect limit, double shift, bool smooth);
Mask thin_lines(std::span<const Polyline> lines, Rect limit, double shift);
Rect pixel_box(CGRect box);

// ----------------------------------------------------------------- drawing

void attach(Gui& gui, Graphics& g);              // remembers the state of its DC
regions::Region visible(Gui& gui, Graphics& g);  // pixels that drawing can reach
void clear(Gui& gui, Graphics& g, Word color);
void fill(Gui& gui, Graphics& g, const Brush& brush, const Path& path);
void fill(Gui& gui, Graphics& g, const Brush& brush, const Region& region);
void draw(Gui& gui, Graphics& g, const Pen& pen, const Path& path);
// `place` takes pixels of the image to world space; `source` is in pixels.
void draw(Gui& gui, Graphics& g, const Image& image, const Transform& place, RectF source, const Attributes* attributes);
void draw(Gui& gui, Graphics& g, const Brush& brush, const TextLayout& text);
struct Glyphs { FaceAt face; std::vector<CGGlyph> glyphs; std::vector<Point> at; Transform turn; double em; };
void draw(Gui& gui, Graphics& g, const Brush& brush, const Glyphs& glyphs);
// The area of a pen's line along a path, seen through a transform.
std::vector<Shape> pen_shapes(const Graphics& g, const Pen& pen, const Path& path);

} // namespace transmute::win64::gdip
