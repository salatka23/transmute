#include "win64/gui/bitmaps.hpp"
#include "win64/gui/dib.hpp"
#include "win64/gui/font.hpp"
#include "win64/gui/gdi_shapes.hpp"
#include "win64/gui/icon.hpp"
#include "win64/runtime/resources.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace transmute::win64::gdi {
namespace {
using Word = std::uint32_t;
using Byte = std::uint8_t;
using dib::Header;
using offscreen::Color;
using offscreen::Rect;
using offscreen::Surface;
constexpr Color transparent = 0xffffffff, white = 0xffffff;
constexpr std::int64_t max_pixels = 64 * 1024 * 1024;
constexpr int max_extent = 1 << 27;
constexpr Va dib_begin = 0x61000000000, dib_end = 0x62000000000;

struct Object {
    int type{}, width{}, height{}, stride{};
    std::uint16_t planes{1}, depth{};
    Word pad{};
    Va bits{};
};
struct Section {
    Object bm;
    Header info;
    Word masks[3]{}, pad{};
    Va section{};
    Word offset{}, tail{};
};
static_assert(sizeof(Object) == 32 && sizeof(Section) == 104);

struct Invalid { unsigned error{87}; };

// Dimensions of a picture that is converted or scaled in memory.
bool valid(int width, int height) {
    return width > 0 && width <= max_extent && height > 0 && height <= max_extent &&
           std::int64_t(width) * height <= max_pixels;
}

int magnitude(int n) {
    if (n < -max_extent || n > max_extent) throw Invalid{};
    return n < 0 ? -n : n;
}

int stride(int width, int depth, int alignment = 32) {
    return int((std::int64_t(width) * depth + alignment - 1) / alignment * (alignment / 8));
}

Rect cut(Rect a, Rect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top),
            std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

struct Image {
    int width, height;
    std::vector<Color> colors;
    Image(int w, int h) : width(w), height(h), colors(std::size_t(w) * std::size_t(h)) {}
    Color& at(int x, int y) { return colors[std::size_t(y) * std::size_t(width) + std::size_t(x)]; }
    const Color& at(int x, int y) const { return colors[std::size_t(y) * std::size_t(width) + std::size_t(x)]; }
};

Image scale(const Image& image, int width, int height) {
    if (!valid(width, height)) throw Invalid{};
    Image result(width, height);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            result.at(x, y) = image.at(int(std::int64_t(x) * image.width / width),
                                       int(std::int64_t(y) * image.height / height));
    return result;
}

// Rows of a bare plane, such as the bits of CreateBitmap or CreateIcon.
Image read_image(Memory& memory, Va bits, int width, int height, int depth, int alignment = 32) {
    if (!valid(width, magnitude(height)) || !bits) throw Invalid{};
    Image image(width, magnitude(height));
    dib::Layout layout;
    layout.width = width;
    layout.height = image.height;
    layout.depth = depth;
    layout.masks = dib::default_masks(depth);
    layout.table = dib::default_table(depth);
    const auto pitch = stride(width, depth, alignment);
    std::vector<Byte> row(std::size_t(pitch), 0);
    for (int i = 0; i < image.height; ++i) {
        memory.read(bits + Va(i) * Va(pitch), row.data(), row.size());
        const auto y = height < 0 ? i : image.height - i - 1;
        dib::decode(layout, row.data(), {&image.at(0, y), std::size_t(width)});
    }
    return image;
}

// Pixels taken from a DIB or a device, with a flag for those that
// run-length encoded bits skip or that lie outside the source.
struct Picture : Image {
    std::vector<Byte> absent;  // empty when every pixel is present
    using Image::Image;
    Picture(Image image) : Image(std::move(image)) {}
    bool missing(int x, int y) const {
        return !absent.empty() && absent[std::size_t(y) * std::size_t(width) + std::size_t(x)];
    }
};

// Rows [top, top + rows) of a DIB, counted from its upper edge.
Picture read_dib(Memory& memory, const dib::Layout& layout, Va bits, int top = 0, int rows = -1) {
    if (rows < 0) rows = layout.height;
    if (!valid(layout.width, rows)) throw Invalid{8};
    Picture image(layout.width, rows);
    if (layout.encoded()) {
        if (layout.length > (256u << 20)) throw Invalid{8};
        std::vector<Byte> bytes(layout.length);
        memory.read(bits, bytes.data(), bytes.size());
        image.absent.assign(image.colors.size(), 1);
        dib::expand(layout, bytes, [&](int x, int scan, Byte index) {
            const int y = layout.height - 1 - scan - top;
            if (y < 0 || y >= rows) return;
            image.at(x, y) = layout.table[index];
            image.absent[std::size_t(y) * std::size_t(image.width) + std::size_t(x)] = 0;
        });
        return image;
    }
    const auto pitch = layout.stride();
    std::vector<Byte> row(std::size_t(pitch), 0);
    for (int y = 0; y < rows; ++y) {
        const auto at = layout.top_down ? top + y : layout.height - 1 - top - y;
        memory.read(bits + Va(at) * Va(pitch), row.data(), row.size());
        dib::decode(layout, row.data(), {&image.at(0, y), std::size_t(image.width)});
    }
    return image;
}

// A bitmap keeps its pixels in guest memory (a DIB section), in private
// rows of its own depth (a device-dependent bitmap below 24 bpp) or only
// in the drawing surface. The first two are authoritative: the surface is
// brought up to date before it is read, and written back after drawing.
struct Bitmap {
    Header info;
    dib::Layout layout;
    bool stock{};
    Memory* memory{};
    Va bits{}, size{};
    Va section{}, view{};     // a file mapping and the view of it
    Word offset{};
    std::vector<Byte> raw;    // DWORD aligned, top row first
    // The usual GDI surface is opaque. A 32-bit device-dependent bitmap
    // keeps its fourth bytes here once one of them is not zero.
    std::vector<Byte> alpha;
    dib::Nearest nearest;

    Bitmap(Header h, dib::Layout l) : info(h), layout(std::move(l)) {}

    int width() const { return layout.width; }
    int height() const { return layout.height; }
    Rect area() const { return {0, 0, layout.width, layout.height}; }
    bool backed() const { return bits || !raw.empty(); }
    bool exact() const { return layout.depth >= 24 && layout.compression != dib::bitfields; }

    Surface& surface() {
        if (!surface_) {
            if (std::int64_t(width()) * height() > max_pixels * 4) throw Invalid{8};
            surface_ = std::make_unique<Surface>(width(), height(), nullptr, 0, 0, true);
            surface_->fill(surface_->area(), 0);
        }
        return *surface_;
    }

    void map(Memory& m) {
        info.length = Word(layout.size());
        size = (Va(layout.size()) + page_size - 1) & ~Va(page_size - 1);
        for (Va at = dib_begin; at <= dib_end - size;) {
            const auto hole = m.region(at);
            if (!hole.allocation_base && hole.end - at >= size) {
                m.map(at, size, Read | Write);
                memory = &m;
                bits = at;
                return;
            }
            at = (hole.end + 0xffff) & ~Va(0xffff);
        }
        throw Invalid{8};
    }

    int row_of(int y) const { return bits && !layout.top_down ? height() - y - 1 : y; }
    std::pair<std::size_t, std::size_t> bytes_of(int left, int right) const {
        return {std::size_t(left) * std::size_t(layout.depth) / 8,
                (std::size_t(right) * std::size_t(layout.depth) + 7) / 8};
    }
    void check_write(Rect line) {
        if (!bits) return;
        const auto [from, to] = bytes_of(line.left, line.right);
        memory->check_write(bits + Va(row_of(line.top)) * Va(layout.stride()) + from, to - from);
    }
    // The bytes that hold one row's pixels [left, right), at their offsets.
    void load(int y, int left, int right, Byte* row) {
        const auto pitch = std::size_t(layout.stride());
        const auto [from, to] = bytes_of(left, right);
        const auto at = std::size_t(row_of(y)) * pitch + from;
        if (bits) memory->read(bits + at, row + from, to - from);
        else std::memcpy(row + from, raw.data() + at, to - from);
    }
    void load(int y, int left, int right, std::vector<Byte>& row) {
        row.resize(std::size_t(layout.stride()));
        load(y, left, right, row.data());
    }
    void save(int y, int left, int right, const Byte* row) {
        const auto [from, to] = bytes_of(left, right);
        const auto at = std::size_t(row_of(y)) * std::size_t(layout.stride()) + from;
        if (bits) memory->write(bits + at, row + from, to - from);
        else std::memcpy(raw.data() + at, row + from, to - from);
    }
    void save(int y, int left, int right, const std::vector<Byte>& row) {
        save(y, left, right, row.data());
    }

    // Transfer one row with the fourth byte of 32-bit pixels. A stored row
    // comes back as the bitmap represents it.
    void blend_row(Rect line, std::span<Color> colors, bool store) {
        if (backed()) {
            const auto pitch = std::size_t(layout.stride());
            std::array<Byte, 16384> stack_row;
            std::vector<Byte> heap_row;
            Byte* row = stack_row.data();
            if (pitch > stack_row.size()) {
                heap_row.resize(pitch);
                row = heap_row.data();
            }
            if (!store) {
                load(line.top, line.left, line.right, row);
                dib::decode(layout, row, colors, line.left);
                return;
            }
            if (layout.depth < 8) load(line.top, line.left, line.right, row);
            dib::encode(layout, row, colors, nearest, line.left);
            save(line.top, line.left, line.right, row);
            if (surface_) {
                if (!exact()) dib::decode(layout, row, colors, line.left);
                surface_->write(line, colors);
            }
            return;
        }
        const std::size_t first = std::size_t(line.top) * std::size_t(width()) + std::size_t(line.left);
        if (!store) {
            surface().read(line, colors);
            if (!alpha.empty())
                for (std::size_t i = 0; i < colors.size(); ++i) colors[i] |= Word(alpha[first+i]) << 24;
            return;
        }
        surface().write(line, colors);
        if (layout.depth != 32) return;
        if (alpha.empty()) {
            if (std::ranges::none_of(colors, [](Color c) { return c >> 24; })) return;
            alpha.resize(std::size_t(width()) * std::size_t(height()));
        }
        for (std::size_t i = 0; i < colors.size(); ++i) alpha[first+i] = Byte(colors[i] >> 24);
    }

    void sync(Rect requested, bool store) {
        const auto r = cut(requested, area());
        if (r.empty()) return;
        if (!backed()) {
            if (store && !alpha.empty())
                for (int y = r.top; y < r.bottom; ++y)
                    std::fill_n(alpha.begin() + std::ptrdiff_t(y) * width() + r.left, r.right - r.left, Byte{});
            return;
        }
        if (store && !surface_) return;
        std::vector<Color> colors(std::size_t(r.right - r.left));
        for (int y = r.top; y < r.bottom; ++y) {
            const Rect line{r.left, y, r.right, y + 1};
            if (store) surface_->read(line, colors);
            blend_row(line, colors, store);
            if (!store) surface().write(line, colors);
        }
    }

    // The colour a drawing call leaves behind, and the one a pen draws
    // with: monochrome devices reserve the background colour for 1 bits.
    Color representable(Color color) {
        return layout.depth >= 24 ? color & white : dib::representable(layout, color, nearest);
    }
    Color pen(Color color, Color ink, Color background) {
        if (layout.depth != 1 || bits) return color;
        if (ink == 0 || background == white) return color == white || color == background ? white : 0;
        return color == 0 || color == background ? 0 : white;
    }

private:
    std::unique_ptr<Surface> surface_;
};

struct ImageList {
    int width, height;
    Word flags;
    std::vector<Image> images;
    std::map<int, std::pair<Va, Va>> views;
    bool system{};
    Color background{0xffffffff}; // CLR_NONE
};

// Original 16-unit silhouettes in guest COLORREF order. Both list sizes
// are generated from these shapes. No icon files or host themes are read.
Image glyph_image(shell_images::Glyph glyph, int side) {
    using namespace shell_images;
    Image out(side,side);
    std::ranges::fill(out.colors,transparent);
    auto box=[&](int left,int top,int right,int bottom,Color color) {
        for (int y=top*side/16;y<bottom*side/16;++y)
            for (int x=left*side/16;x<right*side/16;++x) out.at(x,y)=color;
    };
    constexpr Color ink=0x493729, blue=0xb86925, pale=0xffe6c8, amber=0x55c5ff;
    switch (glyph) {
    case folder: case open_folder: case archive:
        box(1,2,7,5,ink); box(2,3,6,5,amber); box(1,4,15,14,ink);
        box(2,5,14,13,amber);
        if (glyph==open_folder) {
            box(2,5,14,8,pale); box(3,6,13,8,white); box(1,8,15,9,ink);
        }
        if (glyph==archive) {
            box(7,4,9,12,ink);
            for (int y=5;y<12;++y) box(7+y%2,y,8+y%2,y+1,white);
        }
        break;
    case computer: case application: case network:
        box(1,2,15,12,ink); box(2,3,14,11,pale); box(2,3,14,5,blue);
        if (glyph==computer) { box(7,12,9,13,ink); box(4,13,12,14,ink); }
        if (glyph==network) { box(6,7,15,15,ink); box(7,8,14,14,amber); }
        if (glyph==application) { box(4,6,6,10,blue); box(6,7,9,9,blue); }
        break;
    case drive: case printer: case recycle:
        box(2,4,14,13,ink); box(3,5,13,12,pale); box(3,8,13,9,ink);
        box(10,10,12,11,0x296314);
        if (glyph==printer) { box(4,1,12,6,ink); box(5,2,11,5,white); box(5,10,11,15,white); }
        if (glyph==recycle) { box(1,3,15,5,ink); box(6,2,10,4,ink); box(5,5,6,12,ink); }
        break;
    case warning: case information: case error: case shield: case settings:
        box(2,3,14,13,ink); box(3,2,13,14,ink);
        box(3,3,13,13,glyph==warning ? amber : glyph==error ? 0x1f29cb : blue);
        if (glyph==shield) { box(3,3,8,8,amber); box(8,8,13,13,amber); }
        else if (glyph==settings) { box(5,5,11,11,white); box(7,7,9,9,ink); }
        else { box(7,4,9,9,white); box(7,10,9,12,white); }
        break;
    case users:
        box(2,9,14,14,ink); box(3,10,13,13,blue);
        box(5,2,11,9,ink); box(6,3,10,8,amber);
        break;
    default:
        box(3,1,13,15,ink); box(4,2,12,14,white); box(9,2,12,5,pale);
        if (glyph==text) for (int y=6;y<13;y+=2) box(5,y,11,y+1,blue);
        if (glyph==image) { box(5,5,11,12,blue); box(6,8,10,11,amber); }
        if (glyph==audio) { box(8,5,10,12,blue); box(5,10,9,13,blue); }
        if (glyph==video) { box(5,6,11,10,ink); box(7,7,9,9,white); }
        if (glyph==shortcut) { box(3,9,8,12,blue); box(7,7,9,10,blue); }
        break;
    }
    return out;
}

void decorate(Image& item, Word flags) {
    if (flags&0x10000) { // Selection is a copy blended with the highlight.
        for (auto& pixel : item.colors)
            if (pixel!=transparent) pixel=((pixel&0xfefefe)>>1)+((0xcf7028&0xfefefe)>>1);
    }
    if (flags&0x8000) { // Link overlay on the lower left of the copy.
        const int unit=item.width/16;
        for (int y=0;y<7*unit;++y)
            for (int x=0;x<7*unit;++x) {
                const int u=x/unit,v=y/unit;
                const bool arrow=(u+v==6 && u>0 && v>0) || (u==5 && v>=1 && v<=4) ||
                                 (v==1 && u>=2 && u<=5);
                item.at(x,item.height-7*unit+y)=arrow ? 0xa54214 : white;
            }
    }
}

Rect rectangle(int x, int y, int width, int height) {
    const auto x1 = std::int64_t(x) + width, y1 = std::int64_t(y) + height;
    if (!std::in_range<int>(x1) || !std::in_range<int>(y1)) throw Invalid{};
    return {std::min(x, int(x1)), std::min(y, int(y1)), std::max(x, int(x1)), std::max(y, int(y1))};
}

Point device(const Target& target, int x, int y) {
    Point p{x, y};
    if (!target.mapping.device(p)) throw Invalid{534};
    return p;
}

// The ROP3 byte is a truth table indexed by (pattern, source, destination).
// Evaluate all channels in parallel, the fourth byte included. In particular
// 0xcc selects source and 0xf0 selects the current brush, irrespective of
// old destination contents.
Color raster(Byte rop, Color pattern, Color source, Color destination) {
    if (rop == 0xcc) return source;
    if (rop == 0xf0) return pattern;
    Color result{};
    for (int i = 0; i < 8; ++i)
        if (rop & (1 << i)) result |= (i & 4 ? pattern : ~pattern) &
                                      (i & 2 ? source : ~source) &
                                      (i & 1 ? destination : ~destination);
    return result;
}
bool needs_source(Byte rop) { return ((rop ^ (rop >> 2)) & 0x33) != 0; }
bool needs_brush(Byte rop) { return (rop & 15) != (rop >> 4); }

// One direction of a block transfer. Both extents carry a sign; opposite
// signs mirror the picture, and the edge pixel then belongs to the
// reversed side. A source that reaches outside its device is cut before
// it is mirrored, as Windows does.
struct Axis {
    int to{}, count{};      // destination pixels
    int from{}, extent{};   // source pixels
    bool mirrored{};
    bool whole{};           // one pixel stands for every source pixel

    // Edges that only a mirrored device layout swaps are already exact.
    Axis(int d0, int d1, int s0, int s1, int low, int high, bool layout = false) {
        const std::int64_t w = std::int64_t(d1) - d0, sw = std::int64_t(s1) - s0;
        mirrored = (w < 0) != (sw < 0);
        const int edge = mirrored != layout;
        if (!w || !sw || std::abs(w) > max_extent || std::abs(sw) > max_extent) return;
        to = w < 0 ? d1 + edge : d0;
        from = sw < 0 ? s1 + edge : s0;
        count = int(std::abs(w));
        extent = int(std::abs(sw));
        const int cut_low = std::max(0, low - from), cut_high = std::max(0, from + extent - high);
        if (!cut_low && !cut_high) return;
        if (cut_low + std::int64_t(cut_high) >= extent) { count = extent = 0; return; }
        const int first = int(std::int64_t(cut_low) * count / extent);
        const int last = int(std::int64_t(extent - cut_high) * count / extent);
        from += cut_low;
        extent -= cut_low + cut_high;
        to += first;
        count = last - first;
    }
    bool stretched() const { return count != extent; }
    // Source pixels, relative to from, merged into one destination pixel.
    std::pair<int, int> merge(int pixel) const {
        const int i = mirrored ? count - 1 - (pixel - to) : pixel - to;
        if (count == extent) return {i, i + 1};
        const int first = int(std::int64_t(i) * extent / count);
        if (extent < count) return {first, first + 1};
        if (count == 1) return {0, mirrored || whole ? extent : std::max(1, extent - 1)};
        return {first, std::max(first + 1, int(std::int64_t(i + 1) * extent / count))};
    }
};

// Combine source pixels under a stretching mode: BLACKONWHITE,
// WHITEONBLACK, COLORONCOLOR or HALFTONE.
class Merger {
public:
    explicit Merger(int mode) : mode_(mode) { if (mode == 1) value_ = ~0u; }
    void add(Color c) {
        if (mode_ == 1) value_ &= c;
        else if (mode_ == 2) value_ |= c;
        else if (mode_ == 4) for (unsigned i = 0; i < 4; ++i) sums_[i] += (c >> (8 * i)) & 255;
        else if (!count_) value_ = c;
        ++count_;
    }
    bool empty() const { return !count_; }
    Color value() const {
        if (mode_ != 4) return value_;
        Color out{};
        for (unsigned i = 0; i < 4; ++i) out |= Color((sums_[i] + count_ / 2) / count_) << (8 * i);
        return out;
    }
private:
    int mode_;
    Color value_{};
    std::uint64_t count_{};
    std::array<std::uint64_t, 4> sums_{};
};
} // namespace

struct Bitmaps::Impl {
    ResourceApi* resources;
    handles::Table& table;
    Selected selected;
    std::vector<Va> retired;
    handles::Map<Bitmap> objects{table};
    System system;  // another Win32 service, run without the USER lock
    // Only the pure image/icon path is shared with shell worker threads.
    // The map and all HIMAGELIST mutations are serialized independently
    // of guest memory. No guest callback runs with this lock held.
    std::mutex image_mutex;
    std::map<int, Va> system_lists; // by icon size
    std::function<Va(int)> allocate_list;
    handles::Map<ImageList> lists{table};
    handles::Map<Image> icons{table};
    std::map<std::tuple<Va, Va, int, int, bool>, Va> shared;
    std::map<Va, std::pair<Word, Word>> hotspots;
    struct Drag {
        Va list{}, window{};
        int hot_x{}, hot_y{}, x{}, y{};
        bool entered{}, visible{};
        Rect saved{};
        std::optional<Image> prior;
    } drag;
    Va current_cursor{};
    int cursor_count{};

    Impl(ResourceApi* api, handles::Table& handles, Selected in_use)
        : resources(api), table(handles), selected(std::move(in_use)) {}

    Va bitmap_handle() { return table.issue(handles::Kind::gdi); }
    Va icon_handle() { return table.issue(handles::Kind::user); }
    Va list_handle() { return table.issue(handles::Kind::other); } // comctl32 objects, not USER handles

    Bitmap& object(Va id) {
        auto it = objects.find(id);
        if (it == objects.end()) throw Invalid{6};
        return it->second;
    }

    Target target(const Lookup& dc, Va id) {
        auto result = dc(id);
        if (!result.valid()) throw Invalid{6};
        if (result.bitmap) {
            const auto& bm = object(result.bitmap);
            result.monochrome = bm.layout.depth == 1 && !bm.bits;
        }
        return result;
    }

    static dib::Layout layout_of(int width, int height, int depth) {
        dib::Layout layout;
        layout.width = width;
        layout.height = magnitude(height);
        layout.top_down = height < 0;
        layout.depth = depth;
        layout.masks = dib::default_masks(depth);
        layout.table = dib::default_table(depth);
        return layout;
    }

    // A bitmap of its own depth, in guest memory when one is given.
    Va create(Header info, dib::Layout layout, Memory* memory = nullptr, Va handle = 0) {
        if (layout.width <= 0 || layout.height <= 0) throw Invalid{};
        if (layout.stride() > std::numeric_limits<int>::max() || layout.size() > dib::max_bytes) throw Invalid{8};
        const auto id = handle ? handle : bitmap_handle();
        auto& bm = objects.try_emplace(id, info, std::move(layout)).first->second;
        try {
            if (memory) bm.map(*memory);
            else if (bm.layout.depth < 24) bm.raw.resize(std::size_t(bm.layout.size()));
        } catch (...) {
            objects.erase(id);
            throw;
        }
        return id;
    }
    Va create(int width, int height, int depth, const Image* image = nullptr, Memory* memory = nullptr) {
        const auto id = create(Header{40, width, height, 1, std::uint16_t(depth)}, layout_of(width, height, depth), memory);
        if (image) {
            try { fill(id, *image); }
            catch (...) { discard(id); throw; }
        }
        return id;
    }

    // Store a whole picture with its fourth bytes.
    void fill(Va id, const Image& image) {
        auto& bm = object(id);
        std::vector<Color> row(std::size_t(bm.width()));
        for (int y = 0; y < bm.height(); ++y) {
            std::copy_n(&image.at(0, y), row.size(), row.data());
            bm.blend_row({0, y, bm.width(), y + 1}, row, true);
        }
    }

    // The stock monochrome bitmap, which any number of DCs may hold.
    Va default_bitmap() {
        const Va id = gdi::stock + 20;
        if (!objects.contains(id)) object(create(Header{40, 1, 1, 1, 1}, layout_of(1, 1, 1), nullptr, id)).stock = true;
        return id;
    }

    Va allocate(std::string_view name, Call& c, const Lookup& dc) {
        if (name == "CreateBitmap") {
            const int w = int(c.arg(0)), h = magnitude(int(c.arg(1)));
            if (!w || !h) return default_bitmap();
            const std::uint64_t bits = std::uint64_t(Word(c.arg(2))) * Word(c.arg(3));
            if (w < 0 || w >= 0x8000000 || !bits || bits > 32) throw Invalid{};
            const int depth = bits == 1 ? 1 : bits <= 4 ? 4 : bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 24 ? 24 : 32;
            const auto id = create(w, h, depth);
            if (c.arg(4)) {
                try { transfer_bits(c.memory, object(id), c.arg(4), std::numeric_limits<std::size_t>::max(), true); }
                catch (...) { discard(id); throw; }
            }
            return id;
        }
        if (name == "CreateCompatibleBitmap" || name == "CreateDiscardableBitmap") {
            auto src = target(dc, c.arg(0));
            const int w = int(c.arg(1)), h = int(c.arg(2));
            if (!w || !h) return default_bitmap();
            if (w < 0 || h < 0) throw Invalid{};
            if (!src.bitmap) return create(w, h, 32);
            const auto& bm = object(src.bitmap);
            if (!bm.bits) return create(w, h, bm.layout.depth);
            auto info = bm.info;
            auto layout = bm.layout;
            info.width = layout.width = w;
            info.height = layout.height = h;
            layout.top_down = false;
            return create(info, std::move(layout), &c.memory);
        }
        // CreateDIBSection(dc, info, usage, bits*, file mapping, offset)
        const auto fail = [&](unsigned error) -> Va {
            if (c.arg(3)) c.memory.write(c.arg(3), Va{});
            if (error) c.error(error);
            return 0;
        };
        if (!c.arg(1)) return fail(0);
        const Word usage = Word(c.arg(2));
        std::span<const Color> palette = dib::system_colors;
        if (usage == 1) {
            const auto device = dc(c.arg(0));
            if (!device.valid()) return fail(6);
            if (!device.palette.empty()) palette = device.palette;
        }
        const auto h = dib::read_header(c.memory, c.arg(1));
        auto layout = dib::parse(c.memory, c.arg(1), {.usage = usage, .palette = palette});
        if (!layout || (h.compression == dib::bitfields && usage) ||
            (h.planes != 1 && int(h.planes) * h.depth > 16)) return fail(0);
        Header info = h;
        info.size = 40;
        info.width = layout->width;
        info.height = layout->height;
        info.planes = 1;
        info.length = Word(layout->size());
        info.colors = layout->depth <= 8 ? 1u << layout->depth : 0;
        if (!c.arg(4)) {
            Va id{};
            try { id = create(info, std::move(*layout), &c.memory); }
            catch (const Invalid& e) { return fail(e.error); }
            if (c.arg(3)) c.memory.write(c.arg(3), object(id).bits);
            return id;
        }
        // The pixels are those of a file mapping, at an offset that need not
        // be aligned the way MapViewOfFile requires.
        const Word offset = Word(c.arg(5)), base = offset & ~0xffffu;
        const Va view = system ? system(c, "MapViewOfFile",
            {c.arg(4), 6, 0, base, Va(layout->size()) + (offset - base)}) : 0;
        if (!view) return fail(0);
        const auto id = bitmap_handle();
        auto& bm = objects.try_emplace(id, info, std::move(*layout)).first->second;
        bm.memory = &c.memory;
        bm.view = view;
        bm.bits = view + (offset - base);
        bm.section = c.arg(4);
        bm.offset = offset;
        if (c.arg(3)) c.memory.write(c.arg(3), bm.bits);
        return id;
    }

    // GetBitmapBits and SetBitmapBits rows: top-down and WORD aligned.
    static std::size_t transfer_bits(Memory& memory, Bitmap& bm, Va at, std::size_t limit, bool store) {
        const int w = bm.width(), h = bm.height(), depth = bm.layout.depth;
        const auto pitch = std::size_t(stride(w, depth, 16));
        const auto total = std::min(limit, pitch * std::size_t(h));
        std::vector<Byte> row(std::size_t(bm.layout.stride()));
        std::vector<Color> colors(std::size_t(w), 0);
        for (int y = 0; y < h && std::size_t(y) * pitch < total; ++y) {
            const auto from = std::size_t(y) * pitch, part = std::min(pitch, total - from);
            const Rect line{0, y, w, y + 1};
            if (!store || part < pitch) {
                if (bm.backed()) bm.load(y, 0, w, row);
                else {
                    bm.blend_row(line, colors, false);
                    dib::encode(bm.layout, row.data(), colors, bm.nearest);
                }
            }
            if (!store) { memory.write(at + from, row.data(), part); continue; }
            memory.read(at + from, row.data(), part);
            if (bm.backed()) bm.save(y, 0, w, row);
            else {
                dib::decode(bm.layout, row.data(), colors);
                bm.blend_row(line, colors, true);
            }
        }
        return total;
    }

    void sync(Va id, Rect area, bool store) {
        if (id) object(id).sync(area, store);
    }

    Image snapshot(const Target& dev, Rect r) {
        const auto area = dev.target_area();
        if (r.empty() || r.left < 0 || r.top < 0 || r.right > area.right || r.bottom > area.bottom)
            throw Invalid{};
        Image image(r.right - r.left, r.bottom - r.top);
        if (!dev.bitmap) { dev.surface->read(r, image.colors); return image; }
        auto& bm = object(dev.bitmap);
        for (int y = r.top; y < r.bottom; ++y)
            bm.blend_row({r.left, y, r.right, y + 1}, {&image.at(0, y - r.top), std::size_t(image.width)}, false);
        return image;
    }
    Image snapshot(Surface& surface, Va bitmap, Rect r) {
        const auto area = surface.area();
        if (r.empty() || r.left < 0 || r.top < 0 || r.right > area.right || r.bottom > area.bottom)
            throw Invalid{};
        Image image(r.right - r.left, r.bottom - r.top);
        if (!bitmap) { surface.read(r, image.colors); return image; }
        auto& bm = object(bitmap);
        for (int y = r.top; y < r.bottom; ++y)
            bm.blend_row({r.left, y, r.right, y + 1}, {&image.at(0, y - r.top), std::size_t(image.width)}, false);
        return image;
    }
    Image snapshot(Va bitmap) {
        auto& bm = object(bitmap);
        const auto r = bm.area();
        if (r.empty()) throw Invalid{};
        Image image(r.right - r.left, r.bottom - r.top);
        for (int y = r.top; y < r.bottom; ++y)
            bm.blend_row({r.left, y, r.right, y + 1}, {&image.at(0, y - r.top), std::size_t(image.width)}, false);
        return image;
    }
    // Image lists, icons and cursors reserve the fourth byte.
    Image opaque(Va bitmap) {
        auto image = snapshot(bitmap);
        for (auto& color : image.colors) color &= white;
        return image;
    }

    void row_transfer(const Target& device, Rect line, std::span<Color> row, bool store) {
        if (device.bitmap) object(device.bitmap).blend_row(line, row, store);
        else if (store) device.surface->write(line, row);
        else device.surface->read(line, row);
    }

    // Visit the drawable pixels of a device rectangle, a row at a time.
    template<class Paint>
    void paint(const Target& dst, Rect region, bool load, Paint paint) {
        region = cut(region, dst.target_area());
        if (region.empty()) return;
        std::vector<Color> row;
        for (const auto& clip : dst.clip) {
            const auto r = cut(clip, region);
            if (r.empty()) continue;
            row.assign(std::size_t(r.right - r.left), 0);
            for (int y = r.top; y < r.bottom; ++y) {
                const Rect line{r.left, y, r.right, y + 1};
                if (load) row_transfer(dst, line, row, false);
                paint(line, std::span<Color>(row));
                row_transfer(dst, line, row, true);
            }
        }
    }

    // An image with transparent and translucent pixels (icons, image lists,
    // gradients) drawn into a logical rectangle.
    void draw(const Target& dst, int x, int y, int width, int height, const Image* image) {
        auto box = rectangle(x, y, width, height);
        if (!dst.mapping.rectangle(box)) throw Invalid{534};
        const Axis across(box.left, box.right, 0, image->width, 0, image->width, dst.mapping.mirrored());
        const Axis down(box.top, box.bottom, 0, image->height, 0, image->height);
        // Translucent icons also give the destination an alpha channel.
        const bool layered = std::ranges::any_of(image->colors, [](Color c) { return c != transparent && c >> 24; });
        paint(dst, {across.to, down.to, across.to + across.count, down.to + down.count}, true,
              [&](Rect line, std::span<Color> row) {
            const int sy = down.merge(line.top).first;
            for (int i = line.left; i < line.right; ++i) {
                const auto src = image->at(across.merge(i).first, sy);
                auto& pixel = row[std::size_t(i - line.left)];
                if (src == transparent) continue;
                const Color alpha = src >> 24 ? src >> 24 : 255;
                if (alpha == 255) { pixel = (src & white) | (layered ? 0xff000000 : 0); continue; }
                Color mixed{};
                for (unsigned shift : {0, 8, 16}) {
                    const auto s = (src >> shift) & 255, d = (pixel >> shift) & 255;
                    mixed |= ((s * alpha + d * (255 - alpha) + 127) / 255) << shift;
                }
                pixel = mixed | (alpha + ((pixel >> 24) * (255 - alpha) + 127) / 255) << 24;
            }
        });
    }

    static bool turned(const Target& t) { return !t.mapping.straight(); }

    // Copy a source picture whose top left pixel is (left, top) of the
    // source device.
    void transfer(const Target& dst, const Axis& across, const Axis& down, const Picture* source,
                  int left, int top, Byte rop) {
        if (!across.count || !down.count) return;
        const bool load = rop != 0xcc && rop != 0xf0;
        const bool brush = needs_brush(rop);
        if (dst.hollow && brush) return;
        const bool plain = source && !across.stretched() && !across.mirrored && source->absent.empty() && rop == 0xcc;
        const Rect box{across.to, down.to, across.to + across.count, down.to + down.count};
        paint(dst, box, load || (source && !source->absent.empty()) || (dst.pattern && dst.pattern->kind == Pattern::hatch),
              [&](Rect line, std::span<Color> row) {
            const auto [y0, y1] = source ? down.merge(line.top) : std::pair{0, 1};
            const int oy = down.from - top, ox = across.from - left;
            if (plain && y1 == y0 + 1) {
                std::copy_n(&source->at(ox + line.left - across.to, oy + y0), row.size(), row.data());
                return;
            }
            for (int i = line.left; i < line.right; ++i) {
                auto& pixel = row[std::size_t(i - line.left)];
                Color src{};
                if (source) {
                    const auto [x0, x1] = across.merge(i);
                    if (x1 == x0 + 1 && y1 == y0 + 1) {
                        if (source->missing(ox + x0, oy + y0)) continue;
                        src = source->at(ox + x0, oy + y0);
                    } else {
                        Merger merger(dst.stretch);
                        for (int v = y0; v < y1; ++v)
                            for (int u = x0; u < x1; ++u)
                                if (!source->missing(ox + u, oy + v)) merger.add(source->at(ox + u, oy + v));
                        if (merger.empty()) continue;
                        src = merger.value();
                    }
                }
                Color pattern{};
                if (brush) {
                    const auto value = dst.brush_at(i, line.top);
                    if (!value) continue;
                    pattern = *value;
                }
                pixel = raster(rop, pattern, src, pixel);
            }
        });
    }

    // Copy through an affine map from device pixels to source pixels, for
    // rotated and sheared destinations. A mask selects source pixels.
    void warp(const Target& dst, Rect bounds, const Affine& back, const Picture* source, Rect from, Byte rop,
              const std::function<bool(int, int)>& mask = {}) {
        const bool brush = needs_brush(rop);
        if (dst.hollow && brush) return;
        paint(dst, bounds, true, [&](Rect line, std::span<Color> row) {
            for (int i = line.left; i < line.right; ++i) {
                const auto [u, v] = back(i + 0.5, line.top + 0.5);
                if (!(u >= from.left && u < from.right && v >= from.top && v < from.bottom)) continue;
                const int sx = int(std::floor(u)), sy = int(std::floor(v));
                Color src{}, pattern{};
                if (source) {
                    if (sx < 0 || sy < 0 || sx >= source->width || sy >= source->height || source->missing(sx, sy)) continue;
                    src = source->at(sx, sy);
                }
                if (mask && !mask(sx - from.left, sy - from.top)) continue;
                if (brush) {
                    const auto value = dst.brush_at(i, line.top);
                    if (!value) continue;
                    pattern = *value;
                }
                auto& pixel = row[std::size_t(i - line.left)];
                pixel = raster(rop, pattern, src, pixel);
            }
        });
    }

    // The colours a source device gives a destination. Monochrome bitmaps
    // take the destination's text and background colours; a monochrome
    // destination keeps 1 bits for the source's background colour.
    struct Converter {
        enum Kind { none, to_mono, from_mono } kind{none};
        Color key{}, ink{}, background{};
        void apply(std::span<Color> colors) const {
            if (kind == to_mono) {
                for (auto& color : colors) color = (color & white) == key ? white : 0;
            } else if (kind == from_mono) {
                for (auto& color : colors) color = color & white ? background : ink;
            }
        }
    };
    Converter converter(const Target& dst, const Target& src) {
        auto* from = src.bitmap ? &object(src.bitmap) : nullptr;
        auto* to = dst.bitmap ? &object(dst.bitmap) : nullptr;
        const bool mono = from && from->layout.depth == 1;
        const bool colours = mono && !from->bits;  // black and white stand for 0 and 1
        const bool to_mono = to && to->layout.depth == 1 && (!to->bits || !mono);
        if (to_mono) {
            if (colours) return {};
            const Color key = mono ? from->layout.table[from->nearest(from->layout.table, src.background)]
                                   : from ? from->representable(src.background) : src.background & white;
            return {Converter::to_mono, key, 0, 0};
        }
        if (colours) return {Converter::from_mono, 0, dst.ink & white, dst.background & white};
        return {};
    }
    void convert(const Target& dst, const Target& src, Image& image) {
        converter(dst, src).apply(image.colors);
    }

    Va blend(Call& c, const Lookup& dc) {
        if (!c.arg(5)) return 0; // no error
        const auto dst = target(dc, c.arg(0)), src = target(dc, c.arg(5));
        const int w = int(c.arg(3)), h = int(c.arg(4)), sw = int(c.arg(8)), sh = int(c.arg(9));
        const auto function = Word(c.arg(10));
        const bool pixel_alpha = function & 0x01000000u;
        const auto opacity = (function >> 16) & 255;
        if ((function & ~0x01ff0000u) || w < 0 || h < 0 || sw < 0 || sh < 0 ||
            (pixel_alpha && src.bitmap && !object(src.bitmap).layout.native())) throw Invalid{};
        if (!w || !h || !sw || !sh) return 1;
        auto to = rectangle(int(c.arg(1)), int(c.arg(2)), w, h);
        auto from = rectangle(int(c.arg(6)), int(c.arg(7)), sw, sh);
        if (!dst.mapping.rectangle(to) || !src.mapping.rectangle(from)) throw Invalid{534};
        const auto limit = src.target_area();
        if (src.mapping.mirrored()) std::swap(from.left, from.right);
        if (from.left > from.right || from.top > from.bottom) throw Invalid{};
        const bool same_target = dst.bitmap ? (dst.bitmap == src.bitmap) : (dst.surface == src.surface);
        if (same_target && std::max(to.left, from.left) < std::min(to.right, from.right) &&
            std::max(to.top, from.top) < std::min(to.bottom, from.bottom)) throw Invalid{}; // no overlap
        if (std::min(from.left, from.right) < 0 || std::min(from.top, from.bottom) < 0 ||
            std::max(from.left, from.right) > limit.right || std::max(from.top, from.bottom) > limit.bottom)
            throw Invalid{};
        const Axis across(to.left, to.right, from.left, from.right, 0, limit.right, dst.mapping.mirrored() != src.mapping.mirrored());
        const Axis down(to.top, to.bottom, from.top, from.bottom, 0, limit.bottom);
        if (!opacity || !across.count || !down.count) return 1;
        const auto conv = converter(dst, src);
        const bool force_opaque = src.bitmap && !object(src.bitmap).layout.native();
        std::vector<Color> src_row(std::size_t(across.extent));
        int cached_sy = -1;

        // AC_SRC_OVER receives premultiplied BGRA, not the straight-alpha
        // colors used by image lists. With pixel alpha the global opacity
        // scales the source first, and each step is rounded on its own.
        auto over = [=](Color s, Color d) {
            auto part = [](unsigned n) { return (n + 127) / 255; };
            const unsigned alpha = part((s >> 24) * opacity);
            Color result{};
            for (unsigned shift : {0, 8, 16, 24}) {
                auto source = (s >> shift) & 255;
                auto dest = (d >> shift) & 255;
                result |= (pixel_alpha ? std::min(255u, part(source * opacity) + part(dest * (255 - alpha)))
                                       : part(source * opacity + dest * (255 - opacity))) << shift;
            }
            return result;
        };
        paint(dst, {across.to, down.to, across.to + across.count, down.to + down.count}, true,
              [&](Rect line, std::span<Color> row) {
            const int sy = down.merge(line.top).first;
            if (sy != cached_sy) {
                row_transfer(src, {across.from, down.from + sy, across.from + across.extent, down.from + sy + 1}, src_row, false);
                conv.apply(src_row);
                if (force_opaque) for (auto& color : src_row) color |= 0xff000000;
                cached_sy = sy;
            }
            for (int i = line.left; i < line.right; ++i) {
                auto& pixel = row[std::size_t(i - line.left)];
                pixel = over(src_row[std::size_t(across.merge(i).first)], pixel);
            }
        });
        return 1;
    }

    // A logical rectangle from an origin and signed extents.
    static Rect extent(int x, int y, int w, int h) {
        const auto x1 = std::int64_t(x) + w, y1 = std::int64_t(y) + h;
        if (!std::in_range<int>(x1) || !std::in_range<int>(y1)) throw Invalid{};
        return {x, y, int(x1), int(y1)};
    }

    static Affine to_source(const Target& dst, Rect to, Rect from) {
        const auto back = dst.mapping.matrix().inverse();
        if (!back) throw Invalid{};
        const double sx = double(from.right - from.left) / (to.right - to.left);
        const double sy = double(from.bottom - from.top) / (to.bottom - to.top);
        return back->then({sx, 0, 0, sy, from.left - to.left * sx, from.top - to.top * sy});
    }

    Va blit(std::string_view name, Call& c, const Lookup& dc) {
        auto dst = target(dc, c.arg(0));
        const bool pattern = name == "PatBlt", stretch = name == "StretchBlt";
        const auto to = extent(int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4)));
        const Byte rop = Byte(c.arg(pattern ? 5 : stretch ? 10 : 8) >> 16);
        if (pattern && needs_source(rop)) throw Invalid{};
        if (to.left == to.right || to.top == to.bottom) return 1;
        auto box = to;
        if (!dst.mapping.rectangle(box)) throw Invalid{534};
        // ROPs independent of source accept a null source DC.
        if (!needs_source(rop)) {
            if (turned(dst)) {
                const Rect unit{0, 0, 1, 1};
                warp(dst, box, to_source(dst, to, unit), nullptr, unit, rop);
                return 1;
            }
            const auto ordered = [](int& a, int& b) { if (a > b) std::swap(a, b); };
            ordered(box.left, box.right);
            ordered(box.top, box.bottom);
            transfer(dst, Axis(box.left, box.right, 0, 1, 0, 1), Axis(box.top, box.bottom, 0, 1, 0, 1),
                     nullptr, 0, 0, rop);
            return 1;
        }
        auto src = target(dc, c.arg(5));
        auto from = extent(int(c.arg(6)), int(c.arg(7)), int(c.arg(stretch ? 8 : 3)), int(c.arg(stretch ? 9 : 4)));
        if (!src.mapping.rectangle(from) || turned(src)) throw Invalid{};
        const auto limit = src.target_area();
        if (turned(dst)) {
            Picture image(snapshot(src, limit));
            convert(dst, src, image);
            const Rect upright{std::min(from.left, from.right), std::min(from.top, from.bottom),
                               std::max(from.left, from.right), std::max(from.top, from.bottom)};
            warp(dst, box, to_source(dst, to, from), &image, upright, rop);
            return 1;
        }
        const Axis across(box.left, box.right, from.left, from.right, 0, limit.right, dst.mapping.mirrored() != src.mapping.mirrored());
        const Axis down(box.top, box.bottom, from.top, from.bottom, 0, limit.bottom);
        if (!across.count || !down.count) return 1;
        // Snapshot before drawing when source and target may overlap or scale.
        Rect used{across.from, down.from, across.from + across.extent, down.from + down.extent};
        const Rect dst_box{across.to, down.to, across.to + across.count, down.to + down.count};
        const Rect dst_bounds = dst.target_area();
        if (!across.stretched() && !across.mirrored) {
            // Read only what a clipped destination shows.
            Rect shown{};
            for (auto r : dst.clip) {
                r = cut(r, cut(dst_bounds, dst_box));
                if (r.empty()) continue;
                shown = shown.empty() ? r : Rect{std::min(shown.left, r.left), std::min(shown.top, r.top),
                                                 std::max(shown.right, r.right), std::max(shown.bottom, r.bottom)};
            }
            if (shown.empty()) return 1;
            used.left += shown.left - across.to;
            used.right = used.left + (shown.right - shown.left);
            if (!down.stretched() && !down.mirrored) {
                used.top += shown.top - down.to;
                used.bottom = used.top + (shown.bottom - shown.top);
                const bool same = dst.bitmap ? (dst.bitmap == src.bitmap) : (dst.surface == src.surface);
                const bool overlap = same && std::max(shown.left, used.left) < std::min(shown.right, used.right) &&
                                     std::max(shown.top, used.top) < std::min(shown.bottom, used.bottom);
                if (!overlap) {
                    const bool brush = needs_brush(rop);
                    if (dst.hollow && brush) return 1;
                    const auto conv = converter(dst, src);
                    const bool load = (rop != 0xcc && rop != 0xf0) || (brush && dst.pattern && dst.pattern->kind == Pattern::hatch);
                    std::vector<Color> src_row, dst_row;
                    for (const auto& clip : dst.clip) {
                        const auto r = cut(clip, cut(dst_bounds, dst_box));
                        if (r.empty()) continue;
                        const auto width = std::size_t(r.right - r.left);
                        src_row.resize(width);
                        if (rop != 0xcc) dst_row.resize(width);
                        for (int y = r.top; y < r.bottom; ++y) {
                            const int sx = across.from + (r.left - across.to);
                            const int sy = down.from + (y - down.to);
                            row_transfer(src, {sx, sy, sx + int(width), sy + 1}, src_row, false);
                            conv.apply(src_row);
                            const Rect line{r.left, y, r.right, y + 1};
                            if (rop == 0xcc) {
                                row_transfer(dst, line, src_row, true);
                                continue;
                            }
                            if (load) row_transfer(dst, line, dst_row, false);
                            else std::ranges::fill(dst_row, Color{});
                            for (std::size_t k = 0; k < width; ++k) {
                                Color pat{};
                                if (brush) {
                                    const auto value = dst.brush_at(r.left + int(k), y);
                                    if (!value) continue;
                                    pat = *value;
                                }
                                dst_row[k] = raster(rop, pat, src_row[k], dst_row[k]);
                            }
                            row_transfer(dst, line, dst_row, true);
                        }
                    }
                    return 1;
                }
            }
        }
        Picture image(snapshot(src, used));
        convert(dst, src, image);
        transfer(dst, across, down, &image, used.left, used.top, rop);
        return 1;
    }

    // PlgBlt(dst, POINT[3], src, x, y, w, h, mask, mask x, mask y)
    Va parallelogram(Call& c, const Lookup& dc) {
        auto dst = target(dc, c.arg(0)), src = target(dc, c.arg(2));
        if (!c.arg(1)) throw Invalid{};
        auto p = c.memory.read<std::array<Point, 3>>(c.arg(1));
        for (auto& point : p) if (!dst.mapping.device(point)) throw Invalid{534};
        auto from = extent(int(c.arg(3)), int(c.arg(4)), int(c.arg(5)), int(c.arg(6)));
        if (!src.mapping.rectangle(from) || turned(src)) throw Invalid{};
        const double w = from.right - from.left, h = from.bottom - from.top;
        if (!w || !h) return 1;
        const Affine map{(p[1].x - p[0].x) / w, (p[1].y - p[0].y) / w, (p[2].x - p[0].x) / h, (p[2].y - p[0].y) / h, 0, 0};
        const auto placed = Affine{1, 0, 0, 1, double(-from.left), double(-from.top)}.then(map)
                                .then({1, 0, 0, 1, double(p[0].x), double(p[0].y)});
        const auto back = placed.inverse();
        if (!back) return 0;
        const Point last{p[1].x + p[2].x - p[0].x, p[1].y + p[2].y - p[0].y};
        const Rect bounds{std::min({p[0].x, p[1].x, p[2].x, last.x}), std::min({p[0].y, p[1].y, p[2].y, last.y}),
                          std::max({p[0].x, p[1].x, p[2].x, last.x}) + 1, std::max({p[0].y, p[1].y, p[2].y, last.y}) + 1};
        Picture image(snapshot(src, src.target_area()));
        convert(dst, src, image);
        std::optional<Image> mask;
        if (c.arg(7)) {
            if (object(c.arg(7)).layout.depth != 1) throw Invalid{};
            mask = snapshot(c.arg(7));
        }
        const int mx = int(c.arg(8)), my = int(c.arg(9));
        const Rect upright{std::min(from.left, from.right), std::min(from.top, from.bottom),
                           std::max(from.left, from.right), std::max(from.top, from.bottom)};
        warp(dst, bounds, *back, &image, upright, 0xcc, mask ? std::function<bool(int, int)>([&](int x, int y) {
            x += mx; y += my;
            return x < 0 || y < 0 || x >= mask->width || y >= mask->height || (mask->at(x, y) & white) != 0;
        }) : nullptr);
        return 1;
    }

    static std::span<const Color> palette_of(const Target& t) {
        return t.palette.empty() ? std::span<const Color>(dib::system_colors) : t.palette;
    }

    Va stretch_dib(Call& c, const Lookup& dc) {
        // (dc, x, y, w, h, source x, y, w, h, bits, info, usage, rop)
        auto dst = target(dc, c.arg(0));
        if (!c.arg(9) || !c.arg(10)) throw Invalid{};
        const auto layout = dib::parse(c.memory, c.arg(10), {.usage = Word(c.arg(11)), .palette = palette_of(dst),
                                                             .indices = true, .encoded = true, .lax = true});
        if (!layout) throw Invalid{};
        const int w = int(c.arg(3)), h = int(c.arg(4)), sw = int(c.arg(7)), sh = int(c.arg(8));
        const bool scaled = w != sw || h != sh, reversed = sw < 0 || sh < 0;
        const Byte rop = Byte(c.arg(12) >> 16);
        if (reversed && (scaled || std::min(int(c.arg(5)), int(c.arg(5)) + sw) < 0 || std::min(int(c.arg(6)), int(c.arg(6)) + sh) < 0 ||
                         std::max(int(c.arg(5)), int(c.arg(5)) + sw) > layout->width ||
                         std::max(int(c.arg(6)), int(c.arg(6)) + sh) > layout->height)) return 0;
        // A plain copy counts the rows up to the end of the source
        // rectangle. Everything else counts the whole picture, with the
        // sign of its height.
        const bool copy = !scaled && rop == 0xcc;
        const Va result = copy && !reversed ? Va(std::int64_t(std::clamp<std::int64_t>(std::int64_t(int(c.arg(6))) + sh, 0, layout->height)))
                        : Va(std::int64_t(layout->top_down && !scaled && !copy ? -layout->height : layout->height));
        if (!w || !h || !sw || !sh) return result;
        const auto to = extent(int(c.arg(1)), int(c.arg(2)), w, h);
        auto box = to;
        if (!dst.mapping.rectangle(box)) throw Invalid{534};
        // The source origin counts from the lower left corner, except in an
        // unscaled top-down picture.
        const int sy = int(c.arg(6));
        const auto from = extent(int(c.arg(5)), layout->top_down && !scaled ? sy
                                 : int(std::int64_t(layout->height) - sy - sh), sw, sh);
        Axis across(box.left, box.right, from.left, from.right, 0, layout->width, dst.mapping.mirrored());
        Axis down(box.top, box.bottom, from.top, from.bottom, 0, layout->height);
        across.whole = down.whole = true;
        if (turned(dst)) {
            const auto image = read_dib(c.memory, *layout, c.arg(9));
            warp(dst, box, to_source(dst, to, from), &image, from, rop);
            return result;
        }
        if (!across.count || !down.count) return result;
        const auto image = read_dib(c.memory, *layout, c.arg(9), down.from, down.extent);
        transfer(dst, across, down, &image, 0, down.from, rop);
        return result;
    }

    Va set_device_bits(Call& c, const Lookup& dc) {
        // (dc, x, y, w, h, source x, source y, first scan, scans, bits, info, usage).
        // The bits hold only the given scans, counted from the bottom.
        auto dst = target(dc, c.arg(0));
        if (!c.arg(9) || !c.arg(10)) throw Invalid{};
        auto layout = dib::parse(c.memory, c.arg(10), {.usage = Word(c.arg(11)), .palette = palette_of(dst),
                                                       .indices = true, .encoded = true, .lax = true});
        if (!layout) throw Invalid{};
        const int w = int(c.arg(3)), h = int(c.arg(4)), sx = int(c.arg(5)), sy = int(c.arg(6));
        int start = int(Word(c.arg(7))), lines = int(std::min<Word>(Word(c.arg(8)), max_extent));
        const int full = layout->height;
        if (!lines) return 0;
        if (layout->encoded()) { start = 0; lines = full; }
        if (start < 0 || w < 0 || h < 0) return 0;
        const std::int64_t top = std::int64_t(sy) + h;  // the first scan above the source rectangle
        Va result = Va(lines);
        if (!layout->top_down && !layout->encoded()) {
            const auto last = std::min({std::int64_t(start) + lines, std::int64_t(full), top});
            if (last <= start) return 0;
            result = Va(last - start);
            lines = int(result);
        }
        if (!w || !h) return result;
        Point at{int(c.arg(1)), int(c.arg(2))};
        if (!dst.mapping.device(at)) throw Invalid{534};
        if (dst.mapping.mirrored()) at.x -= w - 1;
        layout->height = lines;
        // Scan s of the picture is row start + lines - 1 - s of these lines
        // and lands at device row at.y + h - 1 - (s - sy).
        const std::int64_t shift = std::int64_t(at.y) + h - 1 + sy - (std::int64_t(start) + lines - 1);
        const auto bounds = dst.target_area();
        const auto visible = cut(rectangle(at.x, at.y, w, h), bounds);
        const std::int64_t first = std::max<std::int64_t>(visible.top - shift, 0);
        const std::int64_t end = std::min<std::int64_t>(visible.bottom - shift, lines);
        if (visible.empty() || first >= end) return result;
        const auto image = read_dib(c.memory, *layout, c.arg(9), int(first), int(end - first));
        const int left = std::max(visible.left, int(std::max<std::int64_t>(std::int64_t(at.x) - sx, -max_extent)));
        const int right = int(std::min<std::int64_t>(visible.right, std::int64_t(at.x) - sx + layout->width));
        if (left >= right) return result;
        const int from = left - at.x + sx;
        transfer(dst, Axis(left, right, from, from + right - left, 0, layout->width),
                 Axis(int(first + shift), int(end + shift), int(first), int(end), 0, lines), &image, 0, int(first), 0xcc);
        return result;
    }

    // Rows whose indices mean the same colours move without conversion.
    static bool same_format(const dib::Layout& a, const Bitmap& bm) {
        return bm.backed() && a.depth == bm.layout.depth && a.depth <= 8 && a.table == bm.layout.table;
    }

    Va set_bits(Call& c, const Lookup& dc) {
        // (dc, bitmap, first scan, scans, bits, info, usage)
        auto& bm = object(c.arg(1));
        if (!c.arg(4) || !c.arg(5)) throw Invalid{};
        const auto device = dc(c.arg(0));
        const auto layout = dib::parse(c.memory, c.arg(5), {.usage = Word(c.arg(6)), .palette = palette_of(device),
                                                            .indices = bm.layout.depth == 1, .encoded = true});
        if (!layout) throw Invalid{};
        int start = int(Word(c.arg(2))), lines = int(std::min<Word>(Word(c.arg(3)), max_extent));
        if (!lines) return 0;
        const int full = layout->height, width = std::min(layout->width, bm.width());
        if (layout->encoded()) {
            // Whole picture, top edges aligned; skipped pixels stay.
            const auto image = read_dib(c.memory, *layout, c.arg(4));
            std::vector<Color> row(static_cast<std::size_t>(width));
            for (int y = 0; y < std::min(full, bm.height()); ++y) {
                const Rect line{0, y, width, y + 1};
                bm.blend_row(line, row, false);
                for (int x = 0; x < width; ++x) if (!image.missing(x, y)) row[std::size_t(x)] = image.at(x, y);
                bm.blend_row(line, row, true);
            }
            return full;
        }
        if (start < 0 || start >= full) return 0;
        if (!layout->top_down) lines = std::min(lines, full - start);
        const auto pitch = layout->stride();
        const bool direct = same_format(*layout, bm);
        std::vector<Byte> data(std::size_t(std::max(pitch, bm.layout.stride())));
        std::vector<Color> colors(static_cast<std::size_t>(width));
        for (int k = 0; k < lines; ++k) {
            const std::int64_t scan = layout->top_down ? std::int64_t(start) + lines - 1 - k : std::int64_t(start) + k;
            const std::int64_t y = full - 1 - scan;
            if (y < 0 || y >= bm.height()) continue;
            c.memory.read(c.arg(4) + Va(k) * Va(pitch), data.data(), std::size_t(pitch));
            const Rect line{0, int(y), width, int(y) + 1};
            if (direct && layout->width >= bm.width()) { bm.save(int(y), 0, width, data); continue; }
            dib::decode(*layout, data.data(), colors);
            bm.blend_row(line, colors, true);
        }
        return Va(lines);
    }

    Va get_bits(Call& c, const Lookup& dc) {
        // (dc, bitmap, first scan, scans, bits, info, usage)
        auto& bm = object(c.arg(1));
        const Va at = c.arg(5), bits = c.arg(4);
        const Word usage = Word(c.arg(6));
        if (!at || usage > 1) throw Invalid{};
        const auto device = dc(c.arg(0));
        if (!device.valid()) throw Invalid{};
        auto h = dib::read_header(c.memory, at);
        if (h.size != 12 && h.size < 40) throw Invalid{};
        if (!h.depth) {
            // Only a description is wanted. Colours are left alone.
            if (bits && Word(c.arg(3))) throw Invalid{};
            const auto& l = bm.layout;
            if (h.size == 12) {
                c.memory.write(at + 4, std::array<std::uint16_t, 4>{std::uint16_t(l.width), std::uint16_t(l.height), 1,
                                                                    std::uint16_t(l.depth)});
                return 1;
            }
            h.width = l.width;
            h.height = l.height;
            h.planes = 1;
            h.depth = std::uint16_t(l.depth);
            h.compression = l.depth == 16 || l.depth == 32 ? dib::bitfields : dib::rgb;
            h.length = Word(l.size());
            h.xres = h.yres = 0;
            h.colors = h.important = 0;
            c.memory.write(at, h);
            return 1;
        }
        const int lines = int(std::min<Word>(Word(c.arg(3)), max_extent));
        const bool query = !bits || !lines;
        dib::Layout out;
        out.width = h.width;
        out.top_down = h.height < 0;
        out.height = magnitude(h.height);
        out.depth = h.depth;
        out.compression = h.compression;
        const bool known = h.depth == 1 || h.depth == 4 || h.depth == 8 || h.depth == 16 || h.depth == 24 || h.depth == 32;
        const bool encoded = query && ((h.depth == 4 && h.compression == dib::rle4) || (h.depth == 8 && h.compression == dib::rle8));
        const bool fields = (h.depth == 16 || h.depth == 32) && h.compression == dib::bitfields;
        if (!known || (h.compression != dib::rgb && !encoded && !fields)) throw Invalid{};
        if (h.width <= 0 || !h.height || (!h.planes && !encoded && Word(c.arg(3)))) throw Invalid{};
        if (out.stride() > std::numeric_limits<int>::max() || out.size() > dib::max_bytes) throw Invalid{};
        if (fields) {
            out.masks = bm.layout.depth == h.depth ? bm.layout.masks
                      : h.depth == 16 ? std::array<Word, 3>{0xf800, 0x7e0, 0x1f} : dib::default_masks(32);
        } else out.masks = dib::default_masks(h.depth);
        if (h.depth <= 8) {
            const auto palette = palette_of(device);
            if (usage == 1) for (Word i = 0; i < (1u << h.depth); ++i) out.table.push_back(palette[i % palette.size()] & white);
            else out.table = bm.layout.depth == h.depth ? bm.layout.table : dib::default_table(h.depth);
        }
        auto describe = [&] {
            const auto table = dib::table_address(h, at);
            if (h.size != 12) {
                h.length = encoded ? h.length : Word(out.size());
                h.colors = h.important = 0;
                c.memory.write(at, h);
                if (fields) c.memory.write(at + 40, out.masks);
            }
            for (std::size_t i = 0; i < out.table.size(); ++i) {
                const auto color = dib::swapped(out.table[i] & white);
                if (usage == 1) c.memory.write(table + 2 * i, std::uint16_t(i));
                else if (h.size == 12) c.memory.write(table + 3 * i, std::array<Byte, 3>{Byte(color), Byte(color >> 8), Byte(color >> 16)});
                else c.memory.write(table + 4 * i, color);
            }
        };
        if (query) { describe(); return 1; }
        const int start = int(Word(c.arg(2)));
        if (start < 0 || start >= out.height) { describe(); return 1; }
        const int count = std::min(lines, out.height - start);
        const auto pitch = std::size_t(out.stride());
        const bool direct = same_format(out, bm);
        const int width = std::min(out.width, bm.width());
        std::vector<Byte> data(std::max(pitch, std::size_t(bm.layout.stride())));
        std::vector<Color> colors(std::size_t(out.width), 0);
        dib::Nearest nearest;
        Va copied = 0;
        for (int i = 0; i < count; ++i) {
            const int scan = out.top_down ? start + count - 1 - i : start + i, y = out.height - 1 - scan;
            std::ranges::fill(data, Byte{});
            if (y < bm.height()) {
                ++copied;
                if (direct && out.width == bm.width()) bm.load(y, 0, width, data);
                else {
                    std::ranges::fill(colors, 0u);
                    bm.blend_row({0, y, width, y + 1}, {colors.data(), std::size_t(width)}, false);
                    dib::encode(out, data.data(), colors, nearest);
                }
            }
            c.memory.write(bits + Va(i) * pitch, data.data(), pitch);
        }
        describe();
        return copied;
    }

    std::pair<Va, Va> find(Call& c, Va module, Va name, Word type) {
        if (!resources || !module || !name) throw Invalid{1812};
        auto api = [&](std::string_view operation, std::initializer_list<Va> args) {
            Call request(c.memory, args);
            auto value = resources->dispatch(operation, request).value();
            if (!value) throw Invalid{request.error() ? request.error() : 1812};
            return value;
        };
        auto token = api("FindResourceW", {module, name, type});
        auto length = api("SizeofResource", {module, token});
        auto loaded = api("LoadResource", {module, token});
        return {api("LockResource", {loaded}), length};
    }

    Image resource(Call& c, Va module, Va name) {
        auto [data, length] = find(c, module, name, 2);
        if (length < 12) throw Invalid{13};
        const auto h = dib::read_header(c.memory, data);
        const auto layout = dib::parse(c.memory, data, {.usage = 0, .palette = {}, .indices = false, .encoded = true, .lax = false});
        if (!layout) throw Invalid{13};
        const Va header = dib::table_address(h, data) - data +
                          Va(h.depth <= 8 ? dib::table_entries(h) : h.size == 12 ? 0 : h.colors) * (h.size == 12 ? 3 : 4);
        const Va size = layout->encoded() ? layout->length : Va(layout->size());
        if (header > length || size > length - header) throw Invalid{13};
        auto image = read_dib(c.memory, *layout, data + header);
        // Without an alpha channel the fourth bytes of 32-bit pixels are
        // reserved, but LoadImage keeps them for programs that use them.
        return image;
    }

    Va load_icon(std::string_view name, Call& c, bool scale_down = false) {
        const bool extended = name == "LoadImageW";
        const bool cursor = name == "LoadCursorW" || (extended && Word(c.arg(2)) == 2);
        Word flags = extended ? Word(c.arg(5)) : 0x8040; // LR_SHARED | LR_DEFAULTSIZE
        if (flags & ~0x8040u) throw Invalid{50}; // Never load paths supplied by the guest.
        int w = extended ? int(c.arg(3)) : 0;
        int h = extended ? int(c.arg(4)) : 0;
        if (w < 0 || w > 8192 || h < 0 || h > 8192) throw Invalid{};
        if (flags & 0x40) {
            if (!w) w = 32;
            if (!h) h = 32;
        }
        auto module = c.arg(0), id = c.arg(1);
        Va source = id, length{};
        if (module) {
            if (cursor) throw Invalid{50};
            std::tie(source, length) = find(c, module, id, 14);
        }
        const auto key = std::tuple(module, source, w, h, cursor);
        if (flags & 0x8000) {
            auto known = shared.find(key);
            if (known != shared.end()) return known->second;
        }
        Image image(32, 32);
        if (module) {
            auto entry = icon::choose(c.memory, source, length, w, h, scale_down);
            if (!entry || !entry->id) throw Invalid{13};
            auto [bits, size] = find(c, module, entry->id, 3);
            auto pixels = icon::decode(c.memory, bits, size, *entry);
            if (pixels.empty()) throw Invalid{13};
            image.colors = std::move(pixels);
            image.width = entry->width;
            image.height = entry->height;
        } else {
            // Opaque stock handles backed by original, private geometric
            // glyphs. Do not query or change the host pointer or desktop.
            constexpr Va cursors[]{32512,32513,32514,32515,32516,32640,32641,32642,
                                   32643,32644,32645,32646,32648,32649,32650,32651,32671,32672};
            if (cursor ? std::ranges::find(cursors, id) == std::end(cursors)
                       : id < 32512 || id > 32518) throw Invalid{1814};
            std::ranges::fill(image.colors, transparent);
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    if (cursor) {
                        if (id == 32513 ? (x == 15 || x == 16) : (x <= y / 2 && y < 24)) image.at(x,y) = 0;
                    } else if (x >= 4 && x < 28 && y >= 4 && y < 28)
                        image.at(x,y) = x == y || 31 - x == y ? white : 0x963622;
                }
        }
        if (!w) w = image.width;
        if (!h) h = image.height;
        if (w != image.width || h != image.height) image = scale(image, w, h);
        auto result = icon_handle();
        icons.emplace(result, std::move(image));
        if (cursor) hotspots[result] = {0, 0};
        if (flags & 0x8000) shared.emplace(key, result);
        return result;
    }

    // LoadImage replaces colours in the colour table of a bitmap: the greys
    // of a button by today's, and the first pixel's by the background.
    void recolor(Call& c, Image& image, Word flags) {
        const auto [address, length] = find(c, c.arg(0), c.arg(1), 2); // RT_BITMAP
        if (length < 16 || !image.width) return;
        const bool core = c.memory.read<Word>(address) == 12; // BITMAPCOREHEADER
        const auto depth = c.memory.read<std::uint16_t>(address + (core ? 10 : 14));
        if (!depth || depth > 8) return; // it has no colour table
        constexpr Color face = 0xf0f0f0, shadow = 0xa0a0a0, light = 0xe3e3e3;
        const bool map = flags & 0x1000;
        const Color first = image.at(0, 0);
        for (auto& color : image.colors) {
            if ((flags & 0x20) && color == first) color = map ? face : white; // COLOR_WINDOW
            else if (map) color = color == 0x808080 ? shadow : color == 0xc0c0c0 ? face : color == 0xdfdfdf ? light : color;
        }
    }

    Va load(std::string_view name, Call& c) {
        if (name == "LoadIconWithScaleDown" || name == "LoadIconMetric") {
            const bool metric = name == "LoadIconMetric";
            const auto dest = c.arg(metric ? 3 : 4);
            if (!dest) return 0x80004003u;
            c.memory.write(dest, Va{});
            const int w = metric ? (Word(c.arg(2)) ? 32 : 16) : int(c.arg(2));
            const int h = metric ? w : int(c.arg(3));
            if (!valid(w, h) || (metric && Word(c.arg(2)) > 1)) return 0x80070057u;
            std::array<Va, 6> args{c.arg(0), c.arg(1), 1, Va(w), Va(h), 0};
            Call request(c.memory, args);
            try {
                c.memory.write(dest, load_icon("LoadImageW", request, true));
                return 0;
            } catch (const Invalid& e) { return 0x80070000u | (e.error & 0xffff); }
        }
        if (name == "LoadIconW" || name == "LoadCursorW" ||
            (name == "LoadImageW" && (Word(c.arg(2)) == 1 || Word(c.arg(2)) == 2)))
            return load_icon(name, c);
        const bool extended = name == "LoadImageW";
        const Word flags = extended ? Word(c.arg(5)) : 0;
        // LR_LOADTRANSPARENT, LR_DEFAULTSIZE (for icons), LR_LOADMAP3DCOLORS,
        // LR_CREATEDIBSECTION and LR_SHARED. Never load paths.
        if (extended && (Word(c.arg(2)) != 0 || (flags & ~0xb060u))) throw Invalid{50};
        auto image = resource(c, c.arg(0), c.arg(1));
        if (flags & 0x1020) recolor(c, image, flags);
        int w = image.width, h = image.height;
        if (extended) {
            if (int(c.arg(3))) w = int(c.arg(3));
            if (int(c.arg(4))) h = int(c.arg(4));
            if (w != image.width || h != image.height) image = scale(image, w, h);
        }
        return create(w, h, 32, &image, flags & 0x2000 ? &c.memory : nullptr);
    }

    static void room(const ImageList& list, unsigned count) {
        if (list.images.size() + count > std::size_t(max_pixels / (list.width * list.height)))
            throw Invalid{8};
    }

    Va add(ImageList& list, Call& c, bool masked) {
        auto image = translucent(c.arg(1));
        // What is left at the end of the strip is no picture.
        if (image.width < list.width || image.height != list.height) throw Invalid{};
        const int count = image.width / list.width;
        room(list, count);
        Color key = masked ? Color(c.arg(2)) : transparent;
        if (key == 0xff000000) key = image.at(0, 0);
        std::optional<Image> mask;
        if (!masked && c.arg(2) && (list.flags & 1)) {
            mask = opaque(c.arg(2));
            if (mask->width != image.width || mask->height != image.height) throw Invalid{};
        }
        const auto first = list.images.size();
        for (int i = 0; i < count; ++i) {
            Image item(list.width, list.height);
            for (int y = 0; y < item.height; ++y) {
                for (int x = 0; x < item.width; ++x) {
                    const auto sx = i * list.width + x;
                    const auto color = image.at(sx, y);
                    bool clear = masked ? color == key : (mask && mask->at(sx, y) != 0);
                    item.at(x, y) = clear && (list.flags & 1) ? transparent : color;
                }
            }
            list.images.push_back(std::move(item));
        }
        return first;
    }

    Va cursor(std::string_view name, Call& c) {
        struct Info { Word icon, x, y, pad; Va mask, color; };
        static_assert(sizeof(Info) == 32);
        if (name == "GetCursor") return current_cursor;
        if (name == "SetCursor") {
            if (c.arg(0) && !hotspots.contains(c.arg(0))) throw Invalid{1402};
            return std::exchange(current_cursor, c.arg(0));
        }
        if (name == "ShowCursor") {
            cursor_count = int(Word(cursor_count) + (Word(c.arg(0)) ? 1u : -1u));
            return Word(cursor_count);
        }
        if (name == "GetCursorPos") {
            if (!c.arg(0)) throw Invalid{};
            // The guest desktop starts with no pointer motion. Never query
            // the host's live cursor position or synthesize host events.
            c.memory.write(c.arg(0), Va{});
            return 1;
        }
        if (name == "CreateIconFromResource") {
            // presbits is one RT_ICON/RT_CURSOR image: a cursor starts with its
            // hotspot WORDs, then a DIB (XOR plane over AND mask) or a PNG.
            Va data = c.arg(0), size = Word(c.arg(1));
            const bool is_icon = Word(c.arg(2)) != 0;
            if (!data) throw Invalid{};
            Word hx{}, hy{};
            if (!is_icon) {
                if (size < 4) throw Invalid{13};
                hx = c.memory.read<std::uint16_t>(data);
                hy = c.memory.read<std::uint16_t>(data + 2);
                data += 4;
                size -= 4;
            }
            if (size < 40) throw Invalid{13};
            icon::Entry entry{};
            entry.bytes = unsigned(size);
            if (c.memory.read<unsigned>(data) == 0x474e5089) {
                auto be = [&](Va at) { return __builtin_bswap32(c.memory.read<std::uint32_t>(at)); };
                entry.width = int(be(data + 16));
                entry.height = int(be(data + 20));
            } else {
                entry.width = c.memory.read<std::int32_t>(data + 4);
                entry.height = c.memory.read<std::int32_t>(data + 8) / 2;
                entry.depth = c.memory.read<std::uint16_t>(data + 14);
            }
            auto pixels = icon::decode(c.memory, data, size, entry, true);
            if (pixels.empty()) throw Invalid{13};
            Image image(entry.width, entry.height);
            image.colors = std::move(pixels);
            auto id = icon_handle();
            icons.emplace(id, std::move(image));
            if (!is_icon) hotspots[id] = {hx, hy};
            return id;
        }
        if (name == "CreateIconIndirect") {
            if (!c.arg(0)) throw Invalid{};
            auto info = c.memory.read<Info>(c.arg(0));
            if (!info.mask || object(info.mask).layout.depth != 1) throw Invalid{};
            auto mask = opaque(info.mask);
            Image image = info.color ? translucent(info.color) : Image(mask.width, mask.height / 2);
            if (!image.height || mask.width != image.width ||
                mask.height != image.height * (info.color ? 1 : 2)) throw Invalid{};
            for (int y = 0; y < image.height; ++y)
                for (int x = 0; x < image.width; ++x) {
                    if (!info.color) image.at(x, y) = mask.at(x, image.height + y);
                    if (mask.at(x, y)) image.at(x, y) = transparent;
                }
            auto id = icon_handle();
            icons.emplace(id, std::move(image));
            if (!info.icon) hotspots[id] = {info.x, info.y};
            return id;
        }
        auto id = c.arg(0);
        auto it = icons.find(id);
        if (it == icons.end()) throw Invalid{1414};
        auto spot = hotspots.find(id);
        if (name == "CopyIcon") {
            auto result=icon_handle();
            icons.emplace(result,it->second);
            if (spot!=hotspots.end()) hotspots[result]=spot->second;
            return result;
        }
        if (name == "GetIconInfo") {
            if (!c.arg(1)) throw Invalid{};
            auto color = it->second;
            auto w = color.width, h = color.height;
            Info info{1, Word(w / 2), Word(h / 2), 0, 0, 0};
            if (spot != hotspots.end()) {
                info.icon = 0;
                std::tie(info.x, info.y) = spot->second;
            }
            Image mask(w, h);
            const bool layered = has_alpha(color);
            for (std::size_t i = 0; i < color.colors.size(); ++i) {
                if (color.colors[i] == transparent) {
                    color.colors[i] = 0;
                    mask.colors[i] = white;
                } else if (layered && !(color.colors[i] >> 24)) color.colors[i] |= 0xff000000;
            }
            try {
                info.mask = create(w, h, 1, &mask);
                info.color = create(w, h, 32, &color);
                c.memory.write(c.arg(1), info);
            } catch (...) {
                objects.erase(info.mask);
                objects.erase(info.color);
                throw;
            }
            return 1;
        }
        if ((name == "DestroyCursor") != (spot != hotspots.end())) throw Invalid{6};
        if (std::ranges::any_of(shared, [id](const auto& pair) { return pair.second == id; })) return 1;
        if (current_cursor == id) current_cursor = 0;
        hotspots.erase(id);
        icons.erase(it);
        return 1;
    }

    void retire(ImageList& list) {
        // Image-list-owned views live until mutation. A view in a saved DC
        // must continue to work until that DC relinquishes the selection.
        for (auto& [index, pair] : list.views) {
            retired.push_back(pair.first);
            if (pair.second) retired.push_back(pair.second);
        }
        list.views.clear();
        std::erase_if(retired, [&](Va id) {
            if (selected(id)) return false;
            objects.erase(id);
            return true;
        });
    }

    Va image_info(Call& c, ImageList& list, int index) {
        struct Info { Va color, mask; int unused[2]; Rect rect; };
        static_assert(sizeof(Info) == 40);
        if (!c.arg(2)) throw Invalid{};
        if (!list.views.contains(index)) {
            auto color = list.images[index];
            Image mask(list.width, list.height);
            for (std::size_t i = 0; i < color.colors.size(); ++i) {
                if (color.colors[i] == transparent) {
                    mask.colors[i] = white;
                    color.colors[i] = 0;
                }
            }
            auto bitmap = create(list.width, list.height, 32, &color);
            object(bitmap).stock = true;
            Va alpha{};
            if (list.flags & 1) {
                alpha = create(list.width, list.height, 1, &mask);
                object(alpha).stock = true;
            }
            list.views.emplace(index, std::pair{bitmap, alpha});
        }
        const auto [bitmap, mask] = list.views.at(index);
        c.memory.write(c.arg(2), Info{bitmap, mask, {}, {0, 0, list.width, list.height}});
        return 1;
    }

    // Save and restore only the rectangle covered by the private drag
    // image. Coordinates here are guest client pixels, never NSEvents.
    void hide_drag(const Lookup& windows) {
        if (!drag.prior) return;
        auto surface = windows(drag.window).surface;
        if (surface) {
            auto r = cut(drag.saved, surface->area());
            if (!r.empty()) {
                for (auto y = r.top; y < r.bottom; ++y)
                    surface->write({r.left, y, r.right, y + 1},
                                   {&drag.prior->at(0, y - r.top), std::size_t(r.right - r.left)});
                surface->present();
            }
        }
        drag.prior.reset();
    }

    void show_drag(const Lookup& windows) {
        if (!drag.entered || !drag.visible || drag.prior) return;
        auto surface = windows(drag.window).surface;
        if (!surface) throw Invalid{1400};
        const auto& image = lists.at(drag.list).images.front();
        auto x = std::int64_t(drag.x) - drag.hot_x, y = std::int64_t(drag.y) - drag.hot_y;
        if (x + image.width <= 0 || y + image.height <= 0 ||
            x >= surface->area().right || y >= surface->area().bottom) return;
        auto area = cut(rectangle(int(x), int(y), image.width, image.height), surface->area());
        drag.prior = snapshot(*surface, 0, area);
        drag.saved = area;
        draw(Target{surface, {&area,1}}, int(x), int(y), image.width, image.height, &image);
        surface->present();
    }

    Va dragging(std::string_view name, Call& c, const Lookup& windows) {
        if (name == "ImageList_BeginDrag") {
            auto it = lists.find(c.arg(0));
            auto index = Word(c.arg(1));
            if (drag.list || it == lists.end() || index >= it->second.images.size()) throw Invalid{};
            const auto& source = it->second;
            auto id = list_handle();
            lists.emplace(id, ImageList{source.width, source.height, source.flags, {source.images[index]}, {}});
            drag.list = id;
            drag.hot_x = int(c.arg(2));
            drag.hot_y = int(c.arg(3));
            return 1;
        }
        if (!drag.list) return 0;
        if (name == "ImageList_GetDragImage") {
            if (c.arg(0)) c.memory.write(c.arg(0), std::array{drag.x, drag.y});
            if (c.arg(1)) c.memory.write(c.arg(1), std::array{drag.hot_x, drag.hot_y});
            return drag.list;
        }
        if (name == "ImageList_EndDrag") {
            hide_drag(windows);
            retire(lists.at(drag.list));
            lists.erase(drag.list);
            drag = {};
            return 0;
        }
        if (name == "ImageList_DragEnter") {
            if (drag.entered || !windows(c.arg(0)).surface) return 0;
            drag.window = c.arg(0);
            drag.x = int(c.arg(1));
            drag.y = int(c.arg(2));
            drag.entered = drag.visible = true;
        } else if (name == "ImageList_DragLeave") {
            if (!drag.entered || drag.window != c.arg(0)) return 0;
            hide_drag(windows);
            drag.entered = false;
        } else if (name == "ImageList_DragMove") {
            hide_drag(windows);
            drag.x = int(c.arg(0));
            drag.y = int(c.arg(1));
        } else if (name == "ImageList_DragShowNolock") {
            drag.visible = Word(c.arg(0)) != 0;
            if (!drag.visible) hide_drag(windows);
        } else throw std::logic_error("unrecognized image drag operation");
        show_drag(windows);
        return 1;
    }

    static bool extra(std::string_view name) {
        constexpr std::string_view names[]{
            "GetBitmapBits", "SetBitmapBits", "CreateBitmapIndirect", "GetDIBColorTable", "SetDIBColorTable",
            "CreateIconFromResourceEx", "CreateIconFromResource", "CreateCursor", "CreateIcon", "CopyImage",
            "ImageList_Copy", "ImageList_DrawEx", "ImageList_DrawIndirect", "ImageList_Replace",
            "ImageList_SetBkColor", "ImageList_GetBkColor", "ImageList_SetImageCount", "ImageList_SetDragCursorImage",
            "CreateDIBitmap", "GradientFill", "GdiGradientFill", "MaskBlt", "TransparentBlt", "GdiTransparentBlt",
            "ExtFloodFill", "FloodFill"};
        return std::ranges::find(names, name) != std::end(names);
    }

    Va new_icon(Image image, std::optional<std::pair<Word, Word>> hotspot) {
        auto id = icon_handle();
        icons.emplace(id, std::move(image));
        if (hotspot) hotspots[id] = *hotspot;
        return id;
    }

    // An image-list entry drawn at (x, y) with optional size, source
    // offset, background and ILD_* style.
    void draw_entry(Target dst, const ImageList& list, int index, int x, int y, int cx, int cy, int ox, int oy,
                    Color background, Color foreground, Word style) {
        Image image = list.images.at(std::size_t(index));
        if (ox || oy) {
            Image part(std::max(1, image.width - ox), std::max(1, image.height - oy));
            for (int py = 0; py < part.height; ++py)
                for (int px = 0; px < part.width; ++px)
                    part.at(px, py) = px + ox < image.width && py + oy < image.height ? image.at(px + ox, py + oy) : transparent;
            image = std::move(part);
        }
        if (style & 0x10) { // ILD_MASK: black where opaque, white where transparent
            for (auto& color : image.colors) color = color == transparent ? white : 0;
        } else if (style & 6) { // ILD_BLEND25 or ILD_BLEND50 with the foreground colour
            const Color tint = foreground == 0xff000000 || foreground == 0xffffffff ? 0xd77800 : foreground;
            const unsigned share = style & 4 ? 128 : 64;
            for (auto& color : image.colors) {
                if (color == transparent) continue;
                Color mixed = 0;
                for (int shift : {0, 8, 16}) {
                    const unsigned a = (color >> shift) & 255, b = (tint >> shift) & 255;
                    mixed |= ((a * (256 - share) + b * share) >> 8) << shift;
                }
                color = mixed;
            }
        }
        const int width = cx ? cx : image.width, height = cy ? cy : image.height;
        if (background == 0xff000000) background = list.background; // CLR_DEFAULT
        if (!(style & 1) && background != 0xffffffff && (list.flags & 1)) // not ILD_TRANSPARENT
            for (auto& color : image.colors) if (color == transparent) color = background & 0xffffff;
        if (width != image.width || height != image.height) image = scale(image, width, height);
        draw(dst, x, y, width, height, &image);
    }

    void discard(Va id) {
        auto found = objects.find(id);
        if (found == objects.end()) return;
        release(found->second);
        objects.erase(found);
    }

    // Give back the guest memory of a DIB section.
    void release(Bitmap& bm, Call* c = nullptr) {
        if (bm.view) {
            const Va view = std::exchange(bm.view, 0);
            bm.bits = 0;
            if (c && system) system(*c, "UnmapViewOfFile", {view});
        } else if (bm.bits) bm.memory->unmap(std::exchange(bm.bits, 0), bm.size);
    }

    // The colours of an image list or icon source: a 32-bit bitmap whose
    // fourth bytes are in use carries straight alpha.
    static bool has_alpha(const Image& image) {
        return std::ranges::any_of(image.colors, [](Color c) { return c != transparent && c >> 24; });
    }
    Image translucent(Va bitmap) {
        auto image = snapshot(bitmap);
        const bool layered = object(bitmap).layout.depth == 32 &&
                             std::ranges::any_of(image.colors, [](Color c) { return c >> 24; });
        for (auto& color : image.colors) {
            const auto alpha = color >> 24;
            if (!layered || alpha == 255) color &= white;
            else if (!alpha) color = transparent;
        }
        return image;
    }

    Va extras(std::string_view name, Call& c, const Lookup& dc) {
        if (name == "ExtFloodFill" || name == "FloodFill") {
            // (dc, x, y, colour[, FLOODFILLBORDER 0 / FLOODFILLSURFACE 1])
            const Word type = name == "FloodFill" ? 0 : Word(c.arg(4));
            if (type > 1) throw Invalid{};
            auto dst = target(dc, c.arg(0));
            const auto start = device(dst, int(c.arg(1)), int(c.arg(2)));
            const Color key = Color(c.arg(3)) & 0xffffff;
            const auto bounds = dst.target_area();
            auto visible = [&](int x, int y) {
                if (!bounds.contains(x, y)) return false;
                return std::ranges::any_of(dst.clip, [&](Rect r) { return r.contains(x, y); });
            };
            if (!visible(start.x, start.y)) return 0;
            Rect box{bounds.right, bounds.bottom, bounds.left, bounds.top};
            for (auto r : dst.clip) {
                const auto part = cut(r, bounds);
                if (part.empty()) continue;
                box = {std::min(box.left, part.left), std::min(box.top, part.top),
                       std::max(box.right, part.right), std::max(box.bottom, part.bottom)};
            }
            const int w = box.right - box.left, h = box.bottom - box.top;
            std::vector<Color> pixels(std::size_t(w) * std::size_t(h));
            for (int y = 0; y < h; ++y)
                row_transfer(dst, {box.left, box.top + y, box.right, box.top + y + 1},
                             {&pixels[std::size_t(y) * std::size_t(w)], std::size_t(w)}, false);
            auto at = [&](int x, int y) -> Color& { return pixels[std::size_t(y - box.top) * std::size_t(w) + std::size_t(x - box.left)]; };
            auto inside = [&](Color color) { return type == 0 ? (color & 0xffffff) != key : (color & 0xffffff) == key; };
            if (!inside(at(start.x, start.y))) return 0;
            if (dst.hollow) return 1;
            std::vector<bool> seen(pixels.size());
            std::vector<Point> pending{start};
            seen[std::size_t(start.y - box.top) * std::size_t(w) + std::size_t(start.x - box.left)] = true;
            while (!pending.empty()) {
                const auto p = pending.back();
                pending.pop_back();
                if (const auto brush = dst.brush_at(p.x, p.y)) at(p.x, p.y) = *brush & 0xffffff;
                const Point next[]{{p.x + 1, p.y}, {p.x - 1, p.y}, {p.x, p.y + 1}, {p.x, p.y - 1}};
                for (auto q : next) {
                    if (q.x < box.left || q.y < box.top || q.x >= box.right || q.y >= box.bottom) continue;
                    const auto index = std::size_t(q.y - box.top) * std::size_t(w) + std::size_t(q.x - box.left);
                    if (seen[index] || !visible(q.x, q.y) || !inside(pixels[index])) continue;
                    seen[index] = true;
                    pending.push_back(q);
                }
            }
            for (int y = 0; y < h; ++y)
                row_transfer(dst, {box.left, box.top + y, box.right, box.top + y + 1},
                             {&pixels[std::size_t(y) * std::size_t(w)], std::size_t(w)}, true);
            return 1;
        }
        if (name == "CreateDIBitmap") {
            // (dc, header, CBM_INIT 4, bits, info, usage)
            if (!c.arg(1)) return 0;
            const auto h = dib::read_header(c.memory, c.arg(1));
            if ((h.size != 12 && h.size < 40) || h.compression == 4 || h.compression == 5 || h.width < 0 ||
                Word(c.arg(5)) > 2) return 0;
            const Va make[]{c.arg(0), Va(Word(h.width)), Va(Word(magnitude(h.height)))};
            Call create_call(c.memory, make);
            Va id = c.arg(0) ? allocate("CreateCompatibleBitmap", create_call, dc)
                  : h.width && h.height ? create(h.width, magnitude(h.height), 1) : default_bitmap(); // no DC: monochrome
            if ((Word(c.arg(2)) & 4) && !object(id).stock) {
                const Va args[]{c.arg(0), id, 0, Va(magnitude(h.height)), c.arg(3), c.arg(4), c.arg(5)};
                Call fill_call(c.memory, args);
                Va lines = 0;
                try { lines = set_bits(fill_call, dc); } catch (const Invalid&) {}
                if (!lines) { discard(id); return 0; }
            }
            return id;
        }
        if (name.ends_with("GradientFill")) {
            // (dc, TRIVERTEX[], count, mesh, count, mode): RECT_H 0, RECT_V 1, TRIANGLE 2
            const Word vertex_count = Word(c.arg(2)), mesh_count = Word(c.arg(4)), mode = Word(c.arg(5));
            if (!c.arg(1) || !c.arg(3) || !vertex_count || !mesh_count || mode > 2 || vertex_count > (1u << 24) ||
                mesh_count > (1u << 24)) throw Invalid{};
            if (!dc(c.arg(0)).valid()) throw Invalid{};
            struct Vertex { int x, y; std::uint16_t red, green, blue, alpha; };
            static_assert(sizeof(Vertex) == 16);
            std::vector<Vertex> vertices(vertex_count);
            c.memory.read(c.arg(1), vertices.data(), vertices.size() * sizeof(Vertex));
            // An index past the vertices fails before anything is drawn.
            const Word corners = mode < 2 ? 2 : 3;
            std::vector<Word> mesh(std::size_t(mesh_count) * corners);
            c.memory.read(c.arg(3), mesh.data(), mesh.size() * sizeof(Word));
            // So does a triangle that repeats only one of its vertices.
            if (std::ranges::any_of(mesh, [&](Word index) { return index >= vertex_count; })) return 0; // no error
            for (std::size_t i = 0; corners == 3 && i < mesh.size(); i += 3) {
                const int equal = (mesh[i] == mesh[i+1]) + (mesh[i+1] == mesh[i+2]) + (mesh[i] == mesh[i+2]);
                if (equal == 1) return 0;
            }
            auto vertex = [&](Word at, Word corner) -> const Vertex& { return vertices[mesh[std::size_t(at) * corners + corner]]; };
            auto channel = [](double value) { return Color(std::clamp(int(value / 256.0 + 0.5), 0, 255)); };
            auto rgb = [&](double r, double g, double b) { return channel(r) | channel(g) << 8 | channel(b) << 16; };
            auto dst = target(dc, c.arg(0));
            for (Word m = 0; m < mesh_count; ++m) {
                if (mode < 2) {
                    const auto &a = vertex(m, 0), &b = vertex(m, 1);
                    const int left = std::min(a.x, b.x), right = std::max(a.x, b.x);
                    const int top = std::min(a.y, b.y), bottom = std::max(a.y, b.y);
                    const int w = right - left, h = bottom - top;
                    if (!w || !h || !valid(w, h)) continue;
                    // Colours run from the upper-left vertex to the lower-right one.
                    const auto& first = (mode == 0 ? a.x <= b.x : a.y <= b.y) ? a : b;
                    const auto& last = &first == &a ? b : a;
                    auto box = rectangle(left, top, w, h);
                    if (!dst.mapping.rectangle(box)) throw Invalid{534};
                    const Axis across(box.left, box.right, 0, w, 0, w, dst.mapping.mirrored());
                    const Axis down(box.top, box.bottom, 0, h, 0, h);
                    const Rect region{across.to, down.to, across.to + across.count, down.to + down.count};
                    if (mode == 0) {
                        std::vector<Color> grad(static_cast<std::size_t>(w));
                        for (int x = 0; x < w; ++x) {
                            const double t = w > 1 ? double(x) / double(w - 1) : 0;
                            grad[std::size_t(x)] = rgb(first.red + (last.red - first.red) * t,
                                                       first.green + (last.green - first.green) * t,
                                                       first.blue + (last.blue - first.blue) * t);
                        }
                        paint(dst, region, false, [&](Rect line, std::span<Color> row) {
                            for (int i = line.left; i < line.right; ++i)
                                row[std::size_t(i - line.left)] = grad[std::size_t(across.merge(i).first)];
                        });
                    } else {
                        paint(dst, region, false, [&](Rect line, std::span<Color> row) {
                            const int sy = down.merge(line.top).first;
                            const double t = h > 1 ? double(sy) / double(h - 1) : 0;
                            std::ranges::fill(row, rgb(first.red + (last.red - first.red) * t,
                                                       first.green + (last.green - first.green) * t,
                                                       first.blue + (last.blue - first.blue) * t));
                        });
                    }
                    continue;
                }
                const auto &p = vertex(m, 0), &q = vertex(m, 1), &r = vertex(m, 2);
                const int left = std::min({p.x, q.x, r.x}), right = std::max({p.x, q.x, r.x}) + 1;
                const int top = std::min({p.y, q.y, r.y}), bottom = std::max({p.y, q.y, r.y}) + 1;
                const int w = right - left, h = bottom - top;
                const double area = double(q.x - p.x) * (r.y - p.y) - double(r.x - p.x) * (q.y - p.y);
                if (area == 0 || !valid(w, h)) continue;
                auto box = rectangle(left, top, w, h);
                if (!dst.mapping.rectangle(box)) throw Invalid{534};
                const Axis across(box.left, box.right, 0, w, 0, w, dst.mapping.mirrored());
                const Axis down(box.top, box.bottom, 0, h, 0, h);
                paint(dst, {across.to, down.to, across.to + across.count, down.to + down.count}, true,
                      [&](Rect line, std::span<Color> row) {
                    const double py = top + down.merge(line.top).first;
                    for (int i = line.left; i < line.right; ++i) {
                        const double px = left + across.merge(i).first;
                        const double u = ((q.x - px) * (r.y - py) - (r.x - px) * (q.y - py)) / area;
                        const double v = ((r.x - px) * (p.y - py) - (p.x - px) * (r.y - py)) / area;
                        const double wb = 1 - u - v;
                        if (u < -1e-9 || v < -1e-9 || wb < -1e-9) continue;
                        row[std::size_t(i - line.left)] = rgb(u * p.red + v * q.red + wb * r.red,
                                                              u * p.green + v * q.green + wb * r.green,
                                                              u * p.blue + v * q.blue + wb * r.blue);
                    }
                });
            }
            return 1;
        }
        if (name.ends_with("TransparentBlt")) {
            // (dst, x, y, w, h, src, x, y, w, h, transparent colour)
            auto dst = target(dc, c.arg(0));
            auto src = target(dc, c.arg(5));
            const int w = int(c.arg(3)), h = int(c.arg(4)), sw = int(c.arg(8)), sh = int(c.arg(9));
            if (w < 0 || h < 0 || !valid(sw, sh)) throw Invalid{};
            if (!w || !h) return 1;
            auto area = rectangle(int(c.arg(6)), int(c.arg(7)), sw, sh);
            if (!src.mapping.rectangle(area)) throw Invalid{534};
            if (area.left > area.right) std::swap(area.left, area.right);
            if (area.top > area.bottom) std::swap(area.top, area.bottom);
            const auto bounds = src.target_area();
            if (area.left < 0 || area.top < 0 || area.right > bounds.right || area.bottom > bounds.bottom) throw Invalid{};
            auto image = snapshot(src, area);
            const Color key = Color(c.arg(10)) & 0xffffff;
            for (auto& color : image.colors) if ((color & 0xffffff) == key) color = transparent; else color &= 0xffffff;
            draw(dst, int(c.arg(1)), int(c.arg(2)), w, h, &image);
            return 1;
        }
        if (name == "MaskBlt") {
            // (dst, x, y, w, h, src, sx, sy, mask, mx, my, MAKEROP4(fore, back))
            const Word rop = Word(c.arg(11));
            const Va fore = rop & 0xffffff, back = Va((rop >> 24) & 0xff) << 16;
            auto blit_with = [&](Va code) {
                const Va args[]{c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5), c.arg(6), c.arg(7), code};
                Call inner(c.memory, args);
                return blit("BitBlt", inner, dc);
            };
            if (!c.arg(8)) return blit_with(fore);
            auto& mask_bitmap = object(c.arg(8));
            if (mask_bitmap.layout.depth != 1) throw Invalid{};
            auto dst = target(dc, c.arg(0));
            const int w = int(c.arg(3)), h = int(c.arg(4)), mx = int(c.arg(9)), my = int(c.arg(10));
            if (!valid(w, h)) throw Invalid{};
            const auto at = device(dst, int(c.arg(1)), int(c.arg(2)));
            const auto region = rectangle(at.x, at.y, w, h);
            const auto clipped = cut(region, dst.target_area());
            if (clipped.empty()) return 1;
            auto original = snapshot(dst, clipped);
            auto restore = [&](Image& image) {
                for (int y = 0; y < image.height; ++y)
                    row_transfer(dst, {clipped.left, clipped.top + y, clipped.right, clipped.top + y + 1},
                                 {&image.at(0, y), std::size_t(image.width)}, true);
            };
            blit_with(back);
            auto background = snapshot(dst, clipped);
            restore(original);
            original.colors = {};
            blit_with(fore);
            auto foreground = snapshot(dst, clipped);
            const int mask_w = mask_bitmap.width(), mask_h = mask_bitmap.height();
            std::vector<Color> mask_row(static_cast<std::size_t>(mask_w));
            for (int y = 0; y < foreground.height; ++y) {
                const int py = my + (clipped.top - region.top) + y;
                const bool valid_y = py >= 0 && py < mask_h;
                if (valid_y) mask_bitmap.blend_row({0, py, mask_w, py + 1}, mask_row, false);
                for (int x = 0; x < foreground.width; ++x) {
                    const int px = mx + (clipped.left - region.left) + x;
                    const bool on = valid_y && px >= 0 && px < mask_w && (mask_row[std::size_t(px)] & white) != 0;
                    if (!on) foreground.at(x, y) = background.at(x, y);
                }
            }
            restore(foreground);
            return 1;
        }
        if (name == "GetBitmapBits" || name == "SetBitmapBits") {
            auto& bm = object(c.arg(0));
            const auto total = std::size_t(stride(bm.width(), bm.layout.depth, 16)) * std::size_t(bm.height());
            // A negative size reads everything, but SetBitmapBits negates it.
            const auto count = std::min<std::size_t>(name == "GetBitmapBits" ? std::size_t(Word(c.arg(1)))
                                                     : std::size_t(magnitude(int(c.arg(1)))), total);
            if (!c.arg(2)) return name == "GetBitmapBits" ? total : 0;
            return transfer_bits(c.memory, bm, c.arg(2), count, name == "SetBitmapBits");
        }
        if (name == "CreateBitmapIndirect") {
            // BITMAP { type, width, height, widthBytes, planes, bitsPixel, bits }
            if (!c.arg(0)) throw Invalid{};
            const auto at = c.arg(0);
            const Va args[]{Va(c.memory.read<Word>(at + 4)), Va(c.memory.read<Word>(at + 8)),
                            Va(c.memory.read<std::uint16_t>(at + 16)), Va(c.memory.read<std::uint16_t>(at + 18)),
                            c.memory.read<Va>(at + 24)};
            Call inner(c.memory, args);
            return allocate("CreateBitmap", inner, dc);
        }
        if (name == "GetDIBColorTable" || name == "SetDIBColorTable") {
            auto dst = target(dc, c.arg(0));
            if (!dst.bitmap) return 0;
            auto& bm = object(dst.bitmap);
            const Word start = Word(c.arg(1)), count = Word(c.arg(2));
            auto& table = bm.layout.table;
            if (!bm.bits || !c.arg(3) || start >= table.size()) return 0;
            const Word n = std::min<Word>(count, Word(table.size()) - start);
            for (Word i = 0; i < n; ++i) {
                if (name == "GetDIBColorTable") c.memory.write<Word>(c.arg(3) + 4 * i, dib::swapped(table[start + i] & white));
                else table[start + i] = dib::swapped(c.memory.read<Word>(c.arg(3) + 4 * i)) & white;
            }
            if (name == "SetDIBColorTable") bm.nearest.clear(); // the same indices now show the new colours
            return n;
        }
        if (name == "CreateIconFromResourceEx" || name == "CreateIconFromResource") {
            // (bits, size, icon, version[, cx, cy, flags]); cursor images
            // begin with the hotspot as two WORDs.
            const bool extended = name.ends_with("Ex");
            Va data = c.arg(0);
            Word size = Word(c.arg(1));
            const bool is_icon = c.arg(2) != 0;
            if (!data || size < 8) throw Invalid{};
            std::optional<std::pair<Word, Word>> hotspot;
            if (!is_icon) {
                hotspot = std::pair{Word(c.memory.read<std::uint16_t>(data)), Word(c.memory.read<std::uint16_t>(data + 2))};
                data += 4;
                size -= 4;
            }
            icon::Entry entry{};
            entry.bytes = size;
            if (c.memory.read<Word>(data) == 0x474e5089) { // PNG: IHDR width and height
                auto be = [&](Va at) {
                    Word v = 0;
                    for (int i = 0; i < 4; ++i) v = v << 8 | c.memory.read<Byte>(at + Va(i));
                    return v;
                };
                entry.width = int(be(data + 16));
                entry.height = int(be(data + 20));
                entry.depth = 32;
            } else {
                entry.width = c.memory.read<int>(data + 4);
                entry.height = c.memory.read<int>(data + 8) / 2;
                entry.depth = c.memory.read<std::uint16_t>(data + 14);
            }
            auto pixels = icon::decode(c.memory, data, size, entry, true); // a 32-bit image may omit its AND mask
            if (pixels.empty()) throw Invalid{13};
            Image image(entry.width, entry.height);
            image.colors = std::move(pixels);
            int w = extended ? int(c.arg(4)) : 0, h = extended ? int(c.arg(5)) : 0;
            const Word flags = extended ? Word(c.arg(6)) : 0;
            if (flags & 0x40) { if (!w) w = 32; if (!h) h = 32; } // LR_DEFAULTSIZE
            if ((w && w != image.width) || (h && h != image.height))
                image = scale(image, w ? w : image.width, h ? h : image.height);
            return new_icon(std::move(image), hotspot);
        }
        if (name == "CreateCursor" || name == "CreateIcon") {
            // CreateCursor(instance, hot x, hot y, w, h, AND, XOR) and
            // CreateIcon(instance, w, h, planes, bpp, AND, XOR). Planes are
            // WORD-aligned rows; AND 1 with XOR 0 is transparent.
            const bool cursor = name == "CreateCursor";
            const int w = int(c.arg(cursor ? 3 : 1)), h = int(c.arg(cursor ? 4 : 2));
            const int depth = cursor ? 1 : int(c.arg(4) & 0xff); // planes and depth are BYTEs
            if (!cursor && (c.arg(3) & 0xff) != 1) throw Invalid{};
            if (!valid(w, h) || !c.arg(5) || !c.arg(6)) throw Invalid{};
            auto and_plane = read_image(c.memory, c.arg(5), w, -h, 1, 16);
            auto xor_plane = read_image(c.memory, c.arg(6), w, -h, depth, 16);
            Image image(w, h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const bool clear = and_plane.at(x, y) == white;
                    const Color color = xor_plane.at(x, y) & white;
                    // AND 1 with XOR 1 inverts the screen; it is drawn black.
                    image.at(x, y) = clear ? (color ? 0 : transparent) : color;
                }
            return new_icon(std::move(image), cursor ? std::optional{std::pair{Word(c.arg(1)), Word(c.arg(2))}} : std::nullopt);
        }
        if (name == "CopyImage") {
            // (handle, IMAGE_BITMAP 0 / ICON 1 / CURSOR 2, cx, cy, flags)
            const Word type = Word(c.arg(1)), flags = Word(c.arg(4));
            const int w = int(c.arg(2)), h = int(c.arg(3));
            if (type == 0) {
                auto& bm = object(c.arg(0));
                auto image = snapshot(c.arg(0));
                const int width = w ? w : image.width, height = h ? h : image.height;
                if ((flags & 4) && width == image.width && height == image.height) return c.arg(0); // LR_COPYRETURNORG
                if (width != image.width || height != image.height) image = scale(image, width, height);
                Header info = bm.info;
                auto layout = bm.layout;
                info.width = layout.width = width;
                info.height = layout.height = height;
                const bool section = (flags & 0x2000) || bm.bits; // LR_CREATEDIBSECTION
                if (flags & 1) { // LR_MONOCHROME
                    layout = layout_of(width, height, 1);
                    info = {40, width, height, 1, 1};
                    if (section) info.colors = 2;
                }
                const auto id = create(info, std::move(layout), section ? &c.memory : nullptr);
                fill(id, image);
                if ((flags & 8) && !selected(c.arg(0)) && !object(c.arg(0)).stock) { // LR_COPYDELETEORG
                    release(object(c.arg(0)), &c);
                    objects.erase(c.arg(0));
                }
                return id;
            }
            if (type != 1 && type != 2) throw Invalid{};
            auto it = icons.find(c.arg(0));
            if (it == icons.end()) throw Invalid{1402};
            Image image = it->second;
            int width = w, height = h;
            if (flags & 0x40) { if (!width) width = 32; if (!height) height = 32; }
            if ((width && width != image.width) || (height && height != image.height))
                image = scale(image, width ? width : image.width, height ? height : image.height);
            std::optional<std::pair<Word, Word>> hotspot;
            if (auto spot = hotspots.find(c.arg(0)); spot != hotspots.end()) hotspot = spot->second;
            const auto id = new_icon(std::move(image), hotspot);
            if (flags & 8) { icons.erase(c.arg(0)); hotspots.erase(c.arg(0)); }
            return id;
        }
        if (name == "ImageList_DrawIndirect") {
            // IMAGELISTDRAWPARAMS: size, list, index, dc, x, y, cx, cy,
            // xBitmap, yBitmap, rgbBk, rgbFg, fStyle, ...
            const auto p = c.arg(0);
            if (!p) throw Invalid{};
            const Word size = c.memory.read<Word>(p);
            if (size != 72 && size != 88) throw Invalid{};
            auto it = lists.find(c.memory.read<Va>(p + 8));
            if (it == lists.end()) throw Invalid{6};
            const int index = c.memory.read<int>(p + 16);
            if (index < 0 || index >= int(it->second.images.size())) throw Invalid{};
            draw_entry(target(dc, c.memory.read<Va>(p + 24)), it->second, index, c.memory.read<int>(p + 32),
                       c.memory.read<int>(p + 36), c.memory.read<int>(p + 40), c.memory.read<int>(p + 44),
                       c.memory.read<int>(p + 48), c.memory.read<int>(p + 52), c.memory.read<Word>(p + 56),
                       c.memory.read<Word>(p + 60), c.memory.read<Word>(p + 64));
            return 1;
        }
        if (name == "ImageList_SetDragCursorImage")
            return drag.list != 0 && lists.contains(c.arg(0)) ? 1 : 0; // merging needs a drag in progress
        auto it = lists.find(c.arg(0));
        if (it == lists.end()) throw Invalid{6};
        auto& list = it->second;
        if (name == "ImageList_GetBkColor") return list.background;
        if (name == "ImageList_SetBkColor") return std::exchange(list.background, Color(c.arg(1)));
        if (list.system && name != "ImageList_DrawEx") throw Invalid{5};
        if (name == "ImageList_SetImageCount") {
            const Word count = Word(c.arg(1));
            room(list, count > list.images.size() ? Word(count - list.images.size()) : 0);
            retire(list);
            Image blank(list.width, list.height);
            std::ranges::fill(blank.colors, (list.flags & 1) ? transparent : 0);
            list.images.resize(count, blank);
            return 1;
        }
        const int index = int(c.arg(1));
        if (name == "ImageList_DrawEx") {
            if (index < 0 || index >= int(list.images.size())) throw Invalid{};
            draw_entry(target(dc, c.arg(2)), list, index, int(c.arg(3)), int(c.arg(4)), int(c.arg(5)), int(c.arg(6)),
                       0, 0, Word(c.arg(7)), Word(c.arg(8)), Word(c.arg(9)));
            return 1;
        }
        if (name == "ImageList_Replace") {
            if (index < 0 || index >= int(list.images.size())) throw Invalid{};
            auto image = translucent(c.arg(2));
            if (image.width < list.width || image.height < list.height) throw Invalid{};
            std::optional<Image> mask;
            if (c.arg(3) && (list.flags & 1)) mask = opaque(c.arg(3));
            Image item(list.width, list.height);
            for (int y = 0; y < list.height; ++y)
                for (int x = 0; x < list.width; ++x) {
                    const bool clear = mask && x < mask->width && y < mask->height && mask->at(x, y) != 0;
                    item.at(x, y) = clear ? transparent : image.at(x, y);
                }
            retire(list);
            list.images[std::size_t(index)] = std::move(item);
            return 1;
        }
        // ImageList_Copy(destination, index, source, index, ILCF_MOVE 0 / ILCF_SWAP 1)
        if (c.arg(2) != c.arg(0)) throw Invalid{};
        const int source = int(c.arg(3));
        if (index < 0 || source < 0 || index >= int(list.images.size()) || source >= int(list.images.size())) throw Invalid{};
        retire(list);
        if (Word(c.arg(4)) & 1) std::swap(list.images[std::size_t(index)], list.images[std::size_t(source)]);
        else list.images[std::size_t(index)] = list.images[std::size_t(source)];
        return 1;
    }

    Va images(std::string_view name, Call& c, const Lookup& dc) {
        if (name == "ImageList_Create") {
            int w = int(c.arg(0)), h = int(c.arg(1));
            if (!valid(w, h) || int(c.arg(3)) < 0 || int(c.arg(4)) < 0) throw Invalid{};
            auto id = list_handle();
            lists.emplace(id, ImageList{w, h, Word(c.arg(2)), {}, {}});
            return id;
        }
        if (name == "DrawIconEx") {
            auto it = icons.find(c.arg(3));
            if (it == icons.end() || (Word(c.arg(8)) & 3) != 3 || c.arg(7)) throw Invalid{};
            const auto& image = it->second;
            auto w = int(c.arg(4)), h = int(c.arg(5));
            draw(target(dc, c.arg(0)), int(c.arg(1)), int(c.arg(2)), w ? w : image.width,
                 h ? h : image.height, &image);
            return 1;
        }
        auto it = lists.find(c.arg(0));
        if (it == lists.end()) throw Invalid{6};
        auto& list = it->second;
        if (!name.starts_with("ImageList_Get") && name != "ImageList_Draw") {
            if (list.system) throw Invalid{5};
            if (drag.list == it->first) throw Invalid{};
        }
        if (name == "ImageList_Destroy") {
            retire(list);
            lists.erase(it);
            return 1;
        }
        if (name == "ImageList_GetIconSize") {
            if (!c.arg(1) || !c.arg(2)) throw Invalid{};
            c.memory.write(c.arg(1), list.width);
            c.memory.write(c.arg(2), list.height);
            return 1;
        }
        if (name == "ImageList_SetIconSize") {
            int w = int(c.arg(1)), h = int(c.arg(2));
            if (!valid(w, h)) throw Invalid{};
            retire(list);
            list.images.clear();
            list.width = w;
            list.height = h;
            return 1;
        }
        if (name == "ImageList_GetImageCount") return list.images.size();
        if (name == "ImageList_Add" || name == "ImageList_AddMasked")
            return add(list, c, name == "ImageList_AddMasked");
        const int index = int(c.arg(1));
        if (name == "ImageList_Remove" && index == -1) {
            retire(list);
            list.images.clear();
            return 1;
        }
        if (name == "ImageList_ReplaceIcon") {
            auto icon = icons.find(c.arg(2));
            if (icon == icons.end() || index < -1 || index >= int(list.images.size())) throw Invalid{};
            auto image = scale(icon->second, list.width, list.height);
            if (index == -1) {
                room(list, 1);
                list.images.push_back(std::move(image));
                return list.images.size() - 1;
            }
            retire(list);
            list.images[index] = std::move(image);
            return index;
        }
        if (index < 0 || index >= int(list.images.size())) throw Invalid{};
        const auto& image = list.images[index];
        if (name == "ImageList_GetImageInfo") return image_info(c, list, index);
        if (name == "ImageList_GetIcon") {
            auto id = icon_handle();
            icons.emplace(id, image);
            return id;
        }
        if (name == "ImageList_Remove") {
            retire(list);
            list.images.erase(list.images.begin() + index);
            return 1;
        }
        if (name == "ImageList_Draw") {
            draw(target(dc, c.arg(2)), int(c.arg(3)), int(c.arg(4)), list.width, list.height, &image);
            return 1;
        }
        throw std::logic_error("unrecognized image list operation");
    }
};

Bitmaps::Bitmaps(ResourceApi* api, handles::Table& handles, Selected selected)
    : impl_(std::make_unique<Impl>(api, handles, std::move(selected))) {}
Bitmaps::~Bitmaps() = default;

Va Bitmaps::shell_list(int side) {
    {
        std::lock_guard lock(impl_->image_mutex);
        if (const auto it=impl_->system_lists.find(side); it!=impl_->system_lists.end()) return it->second;
    }
    ImageList list{side,side,0x21,{},{},true};
    for (unsigned i=0;i<shell_images::count;++i)
        list.images.push_back(glyph_image(shell_images::Glyph(i),side));
    // The object lives in guest memory, so create it outside the lock.
    const auto value=impl_->allocate_list ? impl_->allocate_list(side) : impl_->list_handle();
    if (!value) return 0;
    std::lock_guard lock(impl_->image_mutex);
    const auto [it,added]=impl_->system_lists.emplace(side,value);
    if (added) impl_->lists.emplace(value,std::move(list));
    return it->second;
}

void Bitmaps::bind_shell_lists(std::function<Va(int)> allocate) { impl_->allocate_list=std::move(allocate); }

Va Bitmaps::shell_glyph(shell_images::Glyph glyph, int width, int height) {
    auto image=glyph_image(glyph,std::max(width,height));
    if (width!=height) image=scale(image,width,height);
    std::lock_guard lock(impl_->image_mutex);
    const auto id=impl_->icon_handle();
    impl_->icons.emplace(id,std::move(image));
    return id;
}

shell_images::Handles Bitmaps::shell_icon(shell_images::Glyph glyph, unsigned flags) {
    const auto id=shell_list((flags&1) ? 16 : 32);
    std::lock_guard lock(impl_->image_mutex);
    shell_images::Handles result{id,0};
    if (flags&0x100) {
        auto image=impl_->lists.at(id).images.at(glyph);
        decorate(image,flags);
        result.icon=impl_->icon_handle();
        impl_->icons.emplace(result.icon,std::move(image));
    }
    return result;
}

Va Bitmaps::toolbar_images(unsigned resource) {
    // HINST_COMMCTRL image slots are public. Use the same original shapes
    // as shell image lists, with a private lifetime for each toolbar.
    using namespace shell_images;
    constexpr Glyph standard[]{shortcut,document,text,shortcut,shortcut,recycle,document,
                               open_folder,drive,image,settings,information,application,text,printer};
    constexpr Glyph views[]{image,application,text,document,text,drive,settings,application,
                            open_folder,network,error,folder};
    constexpr Glyph history[]{shortcut,shortcut,folder,open_folder,network};
    std::span<const Glyph> slots;
    switch (resource) {
    case 0: case 1: slots=standard; break;
    case 4: case 5: slots=views; break;
    case 8: case 9: slots=history; break;
    default: return 0;
    }
    const int side=(resource&1) ? 24 : 16;
    ImageList list{side,side,0x21,{},{}};
    for (auto glyph : slots) list.images.push_back(glyph_image(glyph,side));
    std::lock_guard lock(impl_->image_mutex);
    auto id=impl_->list_handle();
    impl_->lists.emplace(id,std::move(list));
    return id;
}

Va Bitmaps::create_default() {
    return impl_->default_bitmap();
}

bool Bitmaps::destroy(Va id, Call* c) {
    auto found = impl_->objects.find(id);
    if (found == impl_->objects.end()) return false;
    if (found->second.stock) return true;
    impl_->release(found->second, c);
    impl_->objects.erase(id);
    return true;
}

void Bitmaps::collect_retired() {
    if (impl_->retired.empty()) return;
    std::erase_if(impl_->retired, [&](Va id) {
        if (impl_->selected(id)) return false;
        impl_->objects.erase(id);
        return true;
    });
}

Surface* Bitmaps::surface(Va id) {
    auto found = impl_->objects.find(id);
    return found == impl_->objects.end() ? nullptr : &found->second.surface();
}
std::optional<Rect> Bitmaps::area(Va id) const {
    auto found = impl_->objects.find(id);
    return found == impl_->objects.end() ? std::nullopt : std::optional<Rect>(found->second.area());
}
bool Bitmaps::backed(Va id) const {
    auto found = impl_->objects.find(id);
    return found != impl_->objects.end() && found->second.backed();
}
bool Bitmaps::contains(Va id) const { return impl_->objects.find(id) != impl_->objects.end(); }
bool Bitmaps::section(Va id) const {
    auto found = impl_->objects.find(id);
    return found != impl_->objects.end() && found->second.bits;
}
int Bitmaps::depth(Va id) const {
    auto found = impl_->objects.find(id);
    return found == impl_->objects.end() ? 32 : found->second.layout.depth;
}
void Bitmaps::bind(System system) { impl_->system = std::move(system); }

Color Bitmaps::representable(Va id, Color color) {
    return id ? impl_->object(id).representable(color) : color & white;
}
std::vector<Color> Bitmaps::color_table(Va id) {
    return id ? impl_->object(id).layout.table : std::vector<Color>{};
}

Va Bitmaps::get_object(Call& c) {
    auto& bm = impl_->object(c.arg(0));
    if (!c.arg(2)) return sizeof(Object);
    const int room = int(c.arg(1));
    if (room < int(sizeof(Object))) return 0;
    const auto& h = bm.info;
    Object object{0, bm.width(), bm.height(), stride(bm.width(), bm.layout.depth, bm.bits ? 32 : 16),
                  1, std::uint16_t(bm.layout.depth), 0, bm.bits};
    if (bm.bits && room >= int(sizeof(Section))) {
        Section out{object, h};
        if (bm.layout.depth == 16 || bm.layout.depth == 32) {
            out.info.compression = dib::bitfields;
            std::ranges::copy(bm.layout.masks, out.masks);
        }
        out.section = bm.section;
        out.offset = bm.offset;
        c.memory.write(c.arg(2), out);
        return sizeof(Section);
    }
    c.memory.write(c.arg(2), object);
    return sizeof(Object);
}

void Bitmaps::prepare(Va id, Rect area) { impl_->sync(id, area, false); }
void Bitmaps::publish(Va id, Rect area) { impl_->sync(id, area, true); }

std::optional<Rect> Bitmaps::shape(std::string_view name, Call& c, Target dst,
                                   DrawingState& state, const Stroke& stroke, const Path* path) {
    using shapes::Mask;
    try {
        const Mask mask(name, c, dst, state, stroke, path);
        const auto& pen = stroke.pen;
        auto* bm = dst.bitmap ? &impl_->object(dst.bitmap) : nullptr;
        dst.monochrome = bm && bm->layout.depth == 1 && !bm->bits;
        auto inked = dst;
        inked.pattern = stroke.pattern;
        inked.brush = pen.color;
        if (state.rop2 != 11) { // R2_NOP preserves every byte, including reserved DIB bytes.
            if (bm && bm->bits) {
                // A later span can be on a protected page. Check all writes
                // before changing either the surface or the guest DIB.
                mask.spans(dst.clip, [&](Rect line, std::span<const Mask::Pixel> span) {
                    (void)span;
                    bm->check_write(line);
                });
            }
            const Color colors[]{0, dst.brush, bm ? bm->pen(pen.color, dst.raw_ink, dst.raw_background) : pen.color, dst.background};
            // Repeat ROP2's four truth bits in each half of a ROP3 byte,
            // with either pen or brush supplying the source input.
            const auto op = Byte((state.rop2 - 1) * 0x11);
            std::vector<Color> row;
            mask.spans(dst.clip, [&](Rect line, std::span<const Mask::Pixel> span) {
                row.resize(span.size());
                if (state.rop2 != 13) {
                    if (bm) bm->blend_row(line, row, false);
                    else dst.surface->read(line, row);
                }
                for (std::size_t i = 0; i < row.size(); ++i) {
                    auto color = colors[span[i]];
                    if ((span[i] == 1 && dst.pattern) || (span[i] == 2 && stroke.pattern)) {
                        const auto brush = (span[i] == 1 ? dst : inked).brush_at(line.left + int(i), line.top);
                        if (!brush) continue;
                        color = *brush;
                    }
                    row[i] = raster(op, 0, color, row[i]);
                }
                if (bm) bm->blend_row(line, row, true);
                else dst.surface->write(line, row);
            });
        }
        if (mask.end) state.current = *mask.end;
        return state.rop2 == 11 ? Rect{} : mask.bounds;
    } catch (const shapes::Invalid& e) { c.error(e.error); }
    catch (const MemoryFault&) { c.error(998); }
    return std::nullopt;
}

std::optional<Pattern> Bitmaps::pattern(Va id) {
    auto it = impl_->objects.find(id);
    if (it == impl_->objects.end()) return std::nullopt;
    auto& bm = it->second;
    const auto area = bm.area();
    if (area.empty()) return std::nullopt;
    Pattern tile;
    tile.width = area.right;
    tile.height = area.bottom;
    tile.pixels.resize(std::size_t(tile.width) * tile.height);
    for (int y = 0; y < tile.height; ++y) {
        std::span<Color> row{&tile.pixels[std::size_t(y) * tile.width], std::size_t(tile.width)};
        bm.blend_row({0, y, tile.width, y + 1}, row, false);
        if (bm.layout.depth == 1 && !bm.bits) {
            tile.kind = Pattern::monochrome;
            for (auto& v : row) v = (v & white) != 0;
        }
    }
    return tile;
}

void Bitmaps::blend_row(Va id, Rect line, std::span<Color> row, bool store) {
    auto& bitmap = impl_->object(id);
    auto bounds = bitmap.area();
    if (line.empty() || line.left < 0 || line.top < 0 || line.right > bounds.right ||
        line.bottom > bounds.bottom || line.bottom - line.top != 1 ||
        std::size_t(line.right - line.left) != row.size())
        throw std::logic_error("invalid bitmap row transfer");
    bitmap.blend_row(line, row, store);
}

std::optional<offscreen::Size> Bitmaps::item_size(Va id, int index) const {
    std::lock_guard lock(impl_->image_mutex);
    auto list = impl_->lists.find(id);
    if (list == impl_->lists.end() || index < 0 || index >= int(list->second.images.size())) return {};
    return offscreen::Size{list->second.width, list->second.height};
}

void Bitmaps::draw_item(Va id, int index, Surface& surface, int x, int y) {
    auto size = item_size(id, index);
    if (!size) return;
    auto area = surface.area();
    std::lock_guard lock(impl_->image_mutex);
    const auto& image = impl_->lists.at(id).images[index];
    impl_->draw(Target{&surface, {&area, 1}}, x, y, size->width, size->height, &image);
}

bool Bitmaps::supports(std::string_view name) {
    constexpr std::string_view names[]{
        "CreateCompatibleBitmap", "CreateDiscardableBitmap", "SetDIBitsToDevice", "PlgBlt", "CreateBitmap", "CreateDIBSection", "GetDIBits", "SetDIBits",
        "GdiAlphaBlend", "AlphaBlend", "BitBlt", "StretchBlt", "PatBlt", "StretchDIBits", "LoadBitmapW", "LoadImageW", "GdiFlush",
        "LoadIconWithScaleDown", "LoadIconMetric", "ImageList_BeginDrag", "ImageList_GetDragImage",
        "ImageList_DragEnter", "ImageList_DragLeave", "ImageList_DragMove", "ImageList_DragShowNolock",
        "ImageList_EndDrag", "LoadIconW", "LoadCursorW", "GetIconInfo", "CreateIconIndirect", "CreateIconFromResource", "SetCursor", "GetCursor",
        "DestroyCursor", "ShowCursor", "GetCursorPos", "CopyIcon",
        "ImageList_Create", "ImageList_Add", "ImageList_AddMasked", "ImageList_GetImageCount",
        "ImageList_GetIconSize", "ImageList_SetIconSize", "ImageList_Draw", "ImageList_Remove",
        "ImageList_GetImageInfo", "ImageList_Destroy", "ImageList_GetIcon", "ImageList_ReplaceIcon", "DestroyIcon", "DrawIconEx"
    };
    return std::ranges::find(names, name) != std::end(names) || Impl::extra(name);
}

std::optional<Va> Bitmaps::dispatch(std::string_view name, Call& c, const Lookup& dc) {
    if (!supports(name)) return std::nullopt;
    std::unique_lock lock(impl_->image_mutex,std::defer_lock);
    if (name.starts_with("ImageList_") || name.starts_with("Load") || Impl::extra(name) ||
        name.find("Icon")!=name.npos || name.find("Cursor")!=name.npos) lock.lock();
    try {
        if (Impl::extra(name)) return impl_->extras(name, c, dc);
        if (name.starts_with("ImageList_") && name.find("Drag") != name.npos)
            return impl_->dragging(name, c, dc);
        if (name == "GdiFlush") return 1; // Draws publish DIB changes synchronously.
        if (name.starts_with("Load")) return impl_->load(name, c);
        if (name == "GetIconInfo" || name == "CopyIcon" || name == "CreateIconIndirect" ||
            name == "CreateIconFromResource" || name == "DestroyIcon" ||
            name.find("Cursor") != std::string_view::npos) return impl_->cursor(name, c);
        if (name.starts_with("Create")) return impl_->allocate(name, c, dc);
        if (name.ends_with("AlphaBlend")) return impl_->blend(c, dc);
        if (name == "PlgBlt") return impl_->parallelogram(c, dc);
        if (name.ends_with("Blt")) return impl_->blit(name, c, dc);
        if (name == "StretchDIBits") return impl_->stretch_dib(c, dc);
        if (name == "SetDIBitsToDevice") return impl_->set_device_bits(c, dc);
        if (name == "SetDIBits") return impl_->set_bits(c, dc);
        if (name == "GetDIBits") return impl_->get_bits(c, dc);
        return impl_->images(name, c, dc);
    } catch (const Invalid& error) {
        c.error(error.error);
        if (name == "ImageList_SetBkColor" || name == "ImageList_GetBkColor") return Va(0xffffffff); // CLR_NONE
        return name.starts_with("ImageList_Add") || name == "ImageList_ReplaceIcon" ? Va(-1) : 0;
    }
}

} // namespace transmute::win64::gdi
