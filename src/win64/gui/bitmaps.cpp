#include "win64/gui/bitmaps.hpp"
#include "win64/gui/gdi_shapes.hpp"
#include "win64/gui/icon.hpp"
#include "win64/runtime/resources.hpp"

#include <algorithm>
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
using offscreen::Color;
using offscreen::Rect;
using offscreen::Surface;
constexpr Color transparent = 0xffffffff, white = 0xffffff;
constexpr int max_pixels = 16 * 1024 * 1024;
constexpr Va dib_begin = 0x61000000000, dib_end = 0x62000000000;

struct Header {
    Word size{40};
    int width{}, height{};
    std::uint16_t planes{1}, depth{};
    Word compression{}, length{};
    int xres{}, yres{};
    Word colors{}, important{};
};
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
static_assert(sizeof(Header) == 40 && sizeof(Object) == 32 && sizeof(Section) == 104);

struct Invalid { unsigned error{87}; };

bool valid(int width, int height) {
    return width > 0 && width <= 8192 && height > 0 && height <= 8192 && width * height <= max_pixels;
}

int magnitude(int n) {
    if (n < -8192 || n > 8192) throw Invalid{};
    return n < 0 ? -n : n;
}

int stride(int width, int depth, int alignment = 32) {
    return (width * depth + alignment - 1) / alignment * (alignment / 8);
}

// With the header's guest address, BITMAPV4HEADER and BITMAPV5HEADER are
// accepted too, as is a 32 bpp BI_BITFIELDS layout whose masks are the
// BI_RGB ones (SDL builds cursors that way). The masks follow the first
// 40 bytes in every header version.
void check(const Header& info, bool palette = false, Memory* memory = nullptr, Va at = 0) {
    const auto d = info.depth;
    const bool extended = memory && (info.size == 108 || info.size == 124);
    bool bitfields = false;
    if (memory && info.compression == 3 && d == 32) {
        const auto masks = memory->read<std::array<Word,3>>(at + 40);
        bitfields = masks == std::array<Word,3>{0xff0000, 0xff00, 0xff};
    }
    // Run lengths always go from the bottom row to the top.
    const bool runs = memory && palette && info.height > 0 &&
                      ((info.compression == 1 && d == 8) || (info.compression == 2 && d == 4));
    if ((info.size != 40 && !extended) || !valid(info.width, magnitude(info.height)) || info.planes != 1 ||
        (info.compression && !bitfields && !runs) || !(d == 24 || d == 32 || (palette && (d == 1 || d == 4 || d == 8))))
        throw Invalid{};
}

Rect cut(Rect a, Rect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top),
            std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

struct Image {
    int width, height;
    std::vector<Color> colors;
    Image(int w, int h) : width(w), height(h), colors(std::size_t(w) * h) {}
    Color& at(int x, int y) { return colors[y * width + x]; }
    Color at(int x, int y) const { return colors[y * width + x]; }
};

Image scale(const Image& image, int width, int height) {
    if (!valid(width, height)) throw Invalid{};
    Image result(width, height);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            result.at(x, y) = image.at(x * image.width / width, y * image.height / height);
    return result;
}

void decode(std::span<Color> row, const Byte* p, int depth, bool alpha = false) {
    if (depth == 1) {
        for (unsigned x = 0; x < row.size(); ++x)
            row[x] = p[x / 8] & (0x80 >> (x % 8)) ? white : 0;
    } else {
        for (auto& color : row) {
            color = (p[0] << 16) | (p[1] << 8) | p[2];
            if (alpha && depth == 32) color |= Word(p[3]) << 24;
            p += depth / 8;
        }
    }
}

void encode(Byte* p, std::span<const Color> row, int depth) {
    for (auto color : row) {
        p[0] = color >> 16;
        p[1] = color >> 8;
        p[2] = color;
        if (depth == 32) p[3] = Byte(color >> 24);
        p += depth / 8;
    }
}

Image read_image(Memory& memory, Va bits, int width, int height, int depth,
                 int alignment = 32, bool alpha = false) {
    if (!valid(width, magnitude(height)) || !bits || (depth != 1 && depth != 24 && depth != 32))
        throw Invalid{};
    Image image(width, magnitude(height));
    const auto pitch = stride(width, depth, alignment);
    std::vector<Byte> row(pitch);
    for (int i = 0; i < image.height; ++i) {
        memory.read(bits + i * pitch, row.data(), pitch);
        const auto y = height < 0 ? i : image.height - i - 1;
        decode({&image.at(0, y), std::size_t(width)}, row.data(), depth, alpha);
    }
    return image;
}

// A BITMAPINFO colour table (DIB_RGB_COLORS) as COLORREF values.
std::vector<Color> color_table(Memory& memory, Va info_at, const Header& h) {
    std::vector<Color> table;
    if (h.depth > 8) return table;
    const Word count = h.colors ? std::min<Word>(h.colors, 1u << h.depth) : 1u << h.depth;
    for (Word i = 0; i < count; ++i) {
        const auto quad = memory.read<Word>(info_at + h.size + 4 * i);
        table.push_back(((quad >> 16) & 255) | (quad & 0xff00) | ((quad & 255) << 16));
    }
    return table;
}

void decode_indexed(std::span<Color> row, const Byte* p, int depth, const std::vector<Color>& table) {
    const unsigned mask = (1u << depth) - 1;
    for (unsigned x = 0; x < row.size(); ++x) {
        const unsigned index = depth == 8 ? p[x] : (p[x * depth / 8] >> (8 - depth - (x * depth) % 8)) & mask;
        row[x] = index < table.size() ? table[index] : 0;
    }
}

// The colours a DIB of 1, 4 or 8 bpp gets when its bitmap has none of its
// own: black and white, the sixteen VGA colours, or a 6x6x6 cube and grays.
std::vector<Color> standard_colors(int depth) {
    if (depth == 1) return {0, white};
    if (depth == 4) return {0, 0x80, 0x8000, 0x8080, 0x800000, 0x800080, 0x808000, 0x808080,
                            0xc0c0c0, 0xff, 0xff00, 0xffff, 0xff0000, 0xff00ff, 0xffff00, 0xffffff};
    std::vector<Color> table;
    for (Color b = 0; b < 6; ++b)
        for (Color g = 0; g < 6; ++g)
            for (Color r = 0; r < 6; ++r) table.push_back((b * 51) << 16 | (g * 51) << 8 | r * 51);
    for (Color i = 1; i <= 40; ++i) table.push_back((i * 6) * 0x10101);
    return table;
}

Byte closest(std::span<const Color> table, Color color) {
    Byte best = 0;
    long distance = std::numeric_limits<long>::max();
    for (std::size_t i = 0; i < table.size(); ++i) {
        long d = 0;
        for (int shift : {0, 8, 16}) {
            const long delta = long((table[i] >> shift) & 255) - long((color >> shift) & 255);
            d += delta * delta;
        }
        if (d < distance) { distance = d; best = Byte(i); }
    }
    return best;
}

// BI_RLE8 and BI_RLE4: pairs of a count and a value; a count of zero starts
// an escape: end of line, end of bitmap, a move, or pixels as they are.
Image read_runs(Memory& memory, const Header& h, const std::vector<Color>& table, Va bits) {
    std::vector<Byte> data(std::min<Word>(h.length, 64 << 20));
    memory.read(bits, data.data(), data.size());
    Image image(h.width, h.height);
    int x = 0, y = h.height - 1;
    const auto put = [&](unsigned index) {
        if (x < h.width && y >= 0) image.at(x, y) = index < table.size() ? table[index] : 0;
        ++x;
    };
    const auto pixel = [&](Byte value, int i) { put(h.depth == 8 ? value : i & 1 ? value & 15 : value >> 4); };
    for (std::size_t at = 0; at + 1 < data.size();) {
        const int count = data[at], value = data[at + 1];
        at += 2;
        if (count) { for (int i = 0; i < count; ++i) pixel(Byte(value), i); continue; }
        if (value == 0) { x = 0; --y; }
        else if (value == 1) break;
        else if (value == 2) {
            if (at + 1 >= data.size()) break;
            x += data[at], y -= data[at + 1];
            at += 2;
        } else {
            const std::size_t bytes = h.depth == 8 ? std::size_t(value) : (std::size_t(value) + 1) / 2;
            if (at + bytes > data.size()) break;
            for (int i = 0; i < value; ++i) pixel(data[at + std::size_t(h.depth == 8 ? i : i / 2)], i);
            at += (bytes + 1) & ~std::size_t{1};
        }
    }
    return image;
}

// Any 1, 4, 8, 24 or 32 bpp DIB, colour table included.
Image read_dib(Memory& memory, Va info_at, Va bits) {
    const auto h = memory.read<Header>(info_at);
    check(h, true, &memory, info_at);
    if (h.depth > 8) return read_image(memory, bits, h.width, h.height, h.depth);
    const auto table = color_table(memory, info_at, h);
    if (h.compression) return read_runs(memory, h, table, bits);
    Image image(h.width, magnitude(h.height));
    const auto pitch = stride(h.width, h.depth);
    std::vector<Byte> row(std::size_t(pitch), 0);
    for (int i = 0; i < image.height; ++i) {
        memory.read(bits + Va(i) * Va(pitch), row.data(), row.size());
        const auto y = h.height < 0 ? i : image.height - i - 1;
        decode_indexed({&image.at(0, y), std::size_t(h.width)}, row.data(), h.depth, table);
    }
    return image;
}

struct Bitmap {
    Header info;
    Surface surface;
    bool stock{};
    Memory* memory{};
    Va bits{}, size{};

    explicit Bitmap(Header h) : info(h), surface(h.width, magnitude(h.height), nullptr, 0, 0, true) {
        surface.fill(surface.area(), 0);
    }

    void map(Memory& m) {
        info.length = stride(info.width, info.depth) * magnitude(info.height);
        size = (info.length + page_size - 1) & ~(page_size - 1);
        for (Va at = dib_begin; at <= dib_end - size;) {
            const auto hole = m.region(at);
            if (!hole.allocation_base && hole.end - at >= size) {
                m.map(at, size, Read | Write);
                memory = &m;
                bits = at;
                return;
            }
            at = hole.end;
        }
        throw Invalid{8};
    }

    // The usual GDI surface is opaque. Preserve the fourth byte for
    // per-pixel alpha operations, in the guest DIB or a private DDB plane.
    std::vector<Byte> alpha;
    // A 1, 4 or 8 bpp DIB section's colour table, as COLORREF values.
    std::vector<Color> palette;
    std::map<Color, Byte> nearest_cache;

    Byte nearest(Color color) {
        color &= 0xffffff;
        if (auto it = nearest_cache.find(color); it != nearest_cache.end()) return it->second;
        const Byte best = closest(palette, color);
        if (nearest_cache.size() > 4096) nearest_cache.clear();
        nearest_cache.emplace(color, best);
        return best;
    }

    // Paletted rows are converted whole: pixels below a byte share bytes.
    void sync_paletted(Rect r, bool store) {
        const int width = info.width, depth = info.depth, pitch = stride(width, depth);
        const unsigned mask = (1u << depth) - 1;
        std::vector<Color> colors(std::size_t(width), 0);
        std::vector<Byte> row(std::size_t(pitch), 0);
        for (int y = r.top; y < r.bottom; ++y) {
            const auto at = bits + Va(info.height < 0 ? y : info.height - y - 1) * Va(pitch);
            const Rect line{0, y, width, y + 1};
            if (store) {
                surface.read(line, colors);
                std::ranges::fill(row, Byte{});
                for (int x = 0; x < width; ++x) {
                    const unsigned index = nearest(colors[std::size_t(x)]);
                    if (depth == 8) row[std::size_t(x)] = Byte(index);
                    else row[std::size_t(x * depth / 8)] |= Byte(index << (8 - depth - (x * depth) % 8));
                }
                memory->write(at, row.data(), row.size());
            } else {
                memory->read(at, row.data(), row.size());
                for (int x = 0; x < width; ++x) {
                    const unsigned index = depth == 8 ? row[std::size_t(x)]
                        : (row[std::size_t(x * depth / 8)] >> (8 - depth - (x * depth) % 8)) & mask;
                    colors[std::size_t(x)] = index < palette.size() ? palette[index] : 0;
                }
                surface.write(line, colors);
            }
        }
    }

    Va address(int x, int y) const {
        const auto row = info.height < 0 ? y : info.height - y - 1;
        return bits + row * stride(info.width, info.depth) + x * (info.depth / 8);
    }

    void blend_row(Rect line, std::span<Color> row, bool store) {
        if (info.depth != 32) {
            if (store) { surface.write(line, row); sync(line, true); }
            else { sync(line, false); surface.read(line, row); }
            return;
        }
        if (bits) {
            const auto at = address(line.left, line.top);
            auto swap = [](Color value) {
                return (value & 0xff00ff00u) | ((value & 255) << 16) | ((value >> 16) & 255);
            };
            if (store) {
                surface.write(line, row);
                std::vector<Color> bgr(row.size());
                std::ranges::transform(row, bgr.begin(), swap);
                memory->write(at, bgr.data(), row.size_bytes());
            } else {
                memory->read(at, row.data(), row.size_bytes());
                std::ranges::transform(row, row.begin(), swap);
            }
            return;
        }
        const int first = line.top * info.width + line.left;
        if (store) {
            surface.write(line, row);
            if (alpha.empty()) alpha.resize(info.width * magnitude(info.height));
            for (std::size_t i = 0; i < row.size(); ++i) alpha[first+i] = Byte(row[i] >> 24);
        } else {
            surface.read(line, row);
            if (!alpha.empty())
                for (std::size_t i = 0; i < row.size(); ++i) row[i] |= Word(alpha[first+i]) << 24;
        }
    }

    void sync(Rect requested, bool store) {
        if (bits && !palette.empty()) {
            const auto r = cut(requested, surface.area());
            if (!r.empty()) sync_paletted(r, store);
            return;
        }
        if (!bits && (!store || alpha.empty())) return;
        auto r = cut(requested, surface.area());
        if (r.empty()) return;
        if (!bits) {
            for (int y = r.top; y < r.bottom; ++y)
                std::fill_n(alpha.begin() + y * info.width + r.left, r.right - r.left, Byte{});
            return;
        }
        const auto width = r.right - r.left, bytes = info.depth / 8;
        std::vector<Color> colors(width);
        std::vector<Byte> row(width * bytes);
        for (int y = r.top; y < r.bottom; ++y) {
            const auto at = address(r.left, y);
            const Rect line{r.left, y, r.right, y + 1};
            if (store) {
                surface.read(line, colors);
                encode(row.data(), colors, info.depth);
                memory->write(at, row.data(), row.size());
            } else {
                memory->read(at, row.data(), row.size());
                decode(colors, row.data(), info.depth);
                surface.write(line, colors);
            }
        }
    }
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
    if (!valid(magnitude(width), magnitude(height))) throw Invalid{};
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
// Evaluate all channels in parallel. In particular 0xcc selects source and
// 0xf0 selects the current brush, irrespective of old destination contents.
Color raster(Byte rop, Color pattern, Color source, Color destination) {
    if (rop == 0xcc) return source;
    if (rop == 0xf0) return pattern;
    Color result{};
    for (int i = 0; i < 8; ++i)
        if (rop & (1 << i)) result |= (i & 4 ? pattern : ~pattern) &
                                      (i & 2 ? source : ~source) &
                                      (i & 1 ? destination : ~destination);
    return result & white;
}
} // namespace

struct Bitmaps::Impl {
    ResourceApi* resources;
    handles::Table& table;
    Selected selected;
    std::vector<Va> retired;
    handles::Map<Bitmap> objects{table};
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

    static Target target(const Lookup& dc, Va id) {
        auto result = dc(id);
        if (!result.surface) throw Invalid{6};
        return result;
    }

    Va create(Header info, const Image* image = nullptr, Memory* memory = nullptr) {
        if (!valid(info.width, magnitude(info.height))) throw Invalid{};
        const auto id = bitmap_handle();
        auto& bm = objects.try_emplace(id, info).first->second;
        try {
            if (memory) bm.map(*memory);
            if (image) {
                bm.surface.write(bm.surface.area(), image->colors);
                bm.sync(bm.surface.area(), true);
            }
        } catch (...) {
            if (bm.bits) bm.memory->unmap(bm.bits, bm.size);
            objects.erase(id);
            throw;
        }
        return id;
    }

    Va allocate(std::string_view name, Call& c, const Lookup& dc) {
        if (name == "CreateBitmap") {
            int w = int(c.arg(0)), h = int(c.arg(1));
            const Word depth = Word(c.arg(3));
            if (Word(c.arg(2)) != 1 || (depth != 1 && depth != 24 && depth != 32)) throw Invalid{};
            if (!w || !h) return create({40, 1, 1, 1, 1});
            Header info{40, w, h, 1, std::uint16_t(depth)};
            if (!valid(w, h)) throw Invalid{};
            if (!c.arg(4)) return create(info);
            auto input = read_image(c.memory, c.arg(4), w, -h, depth, 16, true);
            if (depth != 32) return create(info, &input);
            auto id = create(info);
            for (int y = 0; y < h; ++y)
                object(id).blend_row({0, y, w, y+1}, {&input.at(0, y), std::size_t(w)}, true);
            return id;
        }
        if (name == "CreateCompatibleBitmap") {
            auto src = target(dc, c.arg(0));
            int w = int(c.arg(1)), h = int(c.arg(2));
            if (!w || !h) return create({40, 1, 1, 1, 1});
            if (!valid(w, h)) throw Invalid{};
            Header info{40, w, h, 1, 32};
            bool section{};
            if (src.bitmap) {
                auto& bm = object(src.bitmap);
                info.depth = bm.info.depth;
                section = bm.bits != 0;
            }
            return create(info, nullptr, section ? &c.memory : nullptr);
        }
        if (!c.arg(3)) throw Invalid{};
        c.memory.write(c.arg(3), Va{});
        if (!c.arg(1) || c.arg(2) || c.arg(4) || Word(c.arg(5))) throw Invalid{};
        if (c.arg(0)) target(dc, c.arg(0));
        auto h = c.memory.read<Header>(c.arg(1));
        check(h, true, &c.memory, c.arg(1));
        auto table = color_table(c.memory, c.arg(1), h);
        h.size = 40;     // the section keeps the equivalent BITMAPINFOHEADER
        h.compression = 0;
        auto id = create(h, nullptr, &c.memory);
        auto& section = object(id);
        if (!table.empty()) {
            section.palette = std::move(table);
            section.sync(section.surface.area(), false);
        }
        c.memory.write(c.arg(3), section.bits);
        return id;
    }

    void sync(Va id, Rect area, bool store) {
        if (id) object(id).sync(area, store);
    }

    Image snapshot(Surface& surface, Va bitmap, Rect r) {
        const auto area = surface.area();
        if (r.empty() || r.left < 0 || r.top < 0 || r.right > area.right || r.bottom > area.bottom)
            throw Invalid{};
        sync(bitmap, r, false);
        Image image(r.right - r.left, r.bottom - r.top);
        surface.read(r, image.colors);
        return image;
    }

    Image snapshot(Va bitmap) {
        auto& bm = object(bitmap);
        return snapshot(bm.surface, bitmap, bm.surface.area());
    }

    void draw(Target dst, int x, int y, int width, int height, const Image* image, Byte rop = 0xcc) {
        const auto start = device(dst, x, y);
        x = start.x;
        y = start.y;
        auto region = cut(rectangle(x, y, width, height), dst.surface->area());
        if (region.empty() || (dst.hollow && (rop & 15) != (rop >> 4))) return;
        for (const auto& clip : dst.clip) {
            const auto r = cut(clip, region);
            if (r.empty()) continue;
            sync(dst.bitmap, r, false);
            std::vector<Color> row(r.right - r.left);
            for (int j = r.top; j < r.bottom; ++j) {
                Rect line{r.left, j, r.right, j + 1};
                dst.surface->read(line, row);
                const auto sy = image ? (height < 0 ? y - j - 1 : j - y) * image->height / magnitude(height) : 0;
                for (int i = r.left; i < r.right; ++i) {
                    const auto sx = image ? (width < 0 ? x - i - 1 : i - x) * image->width / magnitude(width) : 0;
                    auto src = image ? image->at(sx, sy) : 0;
                    auto& pixel = row[i - r.left];
                    if (src == transparent) continue;
                    if (const auto alpha = src >> 24) {
                        Color mixed{};
                        for (unsigned shift : {0, 8, 16}) {
                            auto s = (src >> shift) & 255, d = (pixel >> shift) & 255;
                            mixed |= ((s * alpha + d * (255 - alpha) + 127) / 255) << shift;
                        }
                        src = mixed;
                    }
                    const auto brush = dst.brush_at(i, j);
                    if (!brush) continue;
                    pixel = raster(rop, *brush, src, pixel);
                }
                dst.surface->write(line, row);
            }
            sync(dst.bitmap, r, true);
        }
    }

    Va blend(Call& c, const Lookup& dc) {
        const auto dst = target(dc, c.arg(0)), src = target(dc, c.arg(5));
        const auto [x, y] = device(dst, int(c.arg(1)), int(c.arg(2)));
        const int w = int(c.arg(3)), h = int(c.arg(4));
        const int sw = int(c.arg(8)), sh = int(c.arg(9));
        const auto function = Word(c.arg(10));
        const bool pixel_alpha = function & 0x01000000u;
        const auto opacity = (function >> 16) & 255;
        if ((function & ~0x01ff0000u) || !valid(w, h) || !valid(sw, sh) ||
            (pixel_alpha && (!src.bitmap || object(src.bitmap).info.depth != 32))) throw Invalid{};
        const auto origin = device(src, int(c.arg(6)), int(c.arg(7)));
        const auto from = rectangle(origin.x, origin.y, sw, sh);
        const auto to = rectangle(x, y, w, h);
        if (from.left < 0 || from.top < 0 || from.right > src.surface->area().right ||
            from.bottom > src.surface->area().bottom ||
            (src.surface == dst.surface && !cut(from, to).empty())) throw Invalid{};
        if (!opacity) return 1;

        // AC_SRC_OVER receives premultiplied BGRA, not the straight-alpha
        // colors used by image lists. Apply global opacity exactly once and
        // round only after combining the two source-over contributions.
        auto over = [=](Color s, Color d) {
            unsigned alpha = pixel_alpha ? s >> 24 : 255;
            const auto background = 255 * 255 - opacity * alpha;
            Color result{};
            for (unsigned shift : {0, 8, 16, 24}) {
                auto source = shift == 24 ? alpha : (s >> shift) & 255;
                auto dest = (d >> shift) & 255;
                const auto sum = source * opacity * 255 + dest * background;
                result |= std::min(255u, (sum + 32512) / 65025) << shift;
            }
            return result;
        };
        const auto area = cut(to, dst.surface->area());
        std::vector<Color> source(sw);
        int loaded = -1;
        for (auto part : dst.clip) {
            const auto clipped = cut(part, area);
            if (clipped.empty()) continue;
            std::vector<Color> output(clipped.right - clipped.left);
            for (int j = clipped.top; j < clipped.bottom; ++j) {
                const int sy = from.top + (j-y) * sh / h;
                if (sy != loaded) {
                    const Rect line{from.left, sy, from.right, sy+1};
                    if (src.bitmap) object(src.bitmap).blend_row(line, source, false);
                    else src.surface->read(line, source);
                    loaded = sy;
                }
                const Rect line{clipped.left, j, clipped.right, j+1};
                if (dst.bitmap) object(dst.bitmap).blend_row(line, output, false);
                else dst.surface->read(line, output);
                for (int i = clipped.left; i < clipped.right; ++i) {
                    auto& pixel = output[i - clipped.left];
                    pixel = over(source[(i-x) * sw / w], pixel);
                }
                if (dst.bitmap) object(dst.bitmap).blend_row(line, output, true);
                else dst.surface->write(line, output);
            }
        }
        return 1;
    }

    Va blit(std::string_view name, Call& c, const Lookup& dc) {
        auto dst = target(dc, c.arg(0));
        int x = int(c.arg(1)), y = int(c.arg(2)), w = int(c.arg(3)), h = int(c.arg(4));
        bool pattern = name == "PatBlt", stretch = name == "StretchBlt";
        const Byte rop = Byte(c.arg(pattern ? 5 : stretch ? 10 : 8) >> 16);
        // ROPs independent of source accept a null source DC.
        if (!((rop ^ (rop >> 2)) & 0x33)) {
            draw(dst, x, y, w, h, nullptr, rop);
            return 1;
        }
        if (pattern) throw Invalid{};
        auto src = target(dc, c.arg(5));
        const int sw = stretch ? int(c.arg(8)) : w, sh = stretch ? int(c.arg(9)) : h;
        const auto origin = device(src, int(c.arg(6)), int(c.arg(7)));
        auto area = rectangle(origin.x, origin.y, sw, sh);
        // Snapshot before drawing, including when source and target overlap.
        auto image = snapshot(*src.surface, src.bitmap, area);
        if (src.bitmap && object(src.bitmap).info.depth == 1)
            for (auto& color : image.colors) color = color ? dst.background : dst.ink;
        if (sw < 0 || sh < 0) {
            rectangle(x, y, w, h);
            if (sw < 0) { x += w; w = -w; }
            if (sh < 0) { y += h; h = -h; }
        }
        draw(dst, x, y, w, h, &image, rop);
        return 1;
    }

    Va dibits(std::string_view name, Call& c, const Lookup& dc) {
        auto dst = target(dc, c.arg(0));
        if (name == "StretchDIBits") {
            if (Word(c.arg(11)) || !c.arg(10)) throw Invalid{};
            const auto info = c.memory.read<Header>(c.arg(10));
            check(info, true, &c.memory, c.arg(10));
            const auto sw = int(c.arg(7)), sh = int(c.arg(8));
            auto src = rectangle(int(c.arg(5)), int(c.arg(6)), sw, sh);
            if (sw < 0 || sh < 0 || src.left < 0 || src.top < 0 ||
                src.right > info.width || src.bottom > magnitude(info.height)) throw Invalid{};
            const int top = info.height < 0 ? src.top : info.height - src.bottom;
            auto all = read_dib(c.memory, c.arg(10), c.arg(9));
            Image image(sw, sh);
            for (int row = 0; row < sh; ++row)
                std::copy_n(&all.at(src.left, top + row), sw, &image.at(0, row));
            draw(dst, int(c.arg(1)), int(c.arg(2)), int(c.arg(3)), int(c.arg(4)),
                 &image, Byte(c.arg(12) >> 16));
            return sh;
        }
        auto& bm = object(c.arg(1));
        if (!c.arg(5) || Word(c.arg(6))) throw Invalid{};
        const auto info = c.memory.read<Header>(c.arg(5));
        const auto area = bm.surface.area();
        const bool get = name == "GetDIBits";
        if (get && !c.arg(4)) {
            if (info.size < 40) throw Invalid{};
            auto output = bm.info;
            output.height = area.bottom;
            output.length = stride(output.width, output.depth) * output.height;
            c.memory.write(c.arg(5), output);
            return 1;
        }
        check(info, true, &c.memory, c.arg(5));
        if (get && info.depth <= 8 && info.compression) throw Invalid{50}; // run lengths are only read
        std::vector<Color> table;
        std::map<Color, Byte> indices;
        if (get && info.depth <= 8) {
            // The bitmap's own colours at the same depth, else fixed ones.
            const bool own = bm.info.depth == info.depth && !bm.palette.empty();
            table = own ? bm.palette : standard_colors(info.depth);
            for (std::size_t i = 0; i < table.size(); ++i)
                c.memory.write<Word>(c.arg(5) + info.size + 4 * i,
                                     (table[i] & 255) << 16 | (table[i] & 0xff00) | ((table[i] >> 16) & 255));
        } else table = color_table(c.memory, c.arg(5), info);
        const Word start = Word(c.arg(2));
        if (!c.arg(4) || start >= Word(area.bottom) || info.width != area.right ||
            magnitude(info.height) != area.bottom) throw Invalid{};
        const int count = int(std::min(Word(c.arg(3)), Word(area.bottom) - start));
        if (!count) return 0;
        if (!get && info.compression && info.depth <= 8) {
            if (start || count != area.bottom) throw Invalid{50}; // a part of a run-length image
            auto all = read_runs(c.memory, info, table, c.arg(4));
            for (int y = 0; y < area.bottom; ++y)
                bm.blend_row({0, y, area.right, y + 1}, {&all.at(0, y), std::size_t(area.right)}, true);
            return count;
        }
        const int pitch = stride(info.width, info.depth);
        std::vector<Byte> data(pitch);
        std::vector<Color> colors(info.width);
        for (int i = 0; i < count; ++i) {
            int y = info.height < 0 ? int(start) + i : area.bottom - int(start) - i - 1;
            Rect line{0, y, area.right, y + 1};
            if (get) {
                bm.blend_row(line, colors, false);
                if (info.depth <= 8) {
                    std::ranges::fill(data, Byte{});
                    for (int x = 0; x < info.width; ++x) {
                        const auto [known, fresh] = indices.try_emplace(colors[std::size_t(x)] & 0xffffff);
                        if (fresh) known->second = closest(table, known->first);
                        data[std::size_t(x * info.depth / 8)] |= Byte(known->second << (8 - info.depth - (x * info.depth) % 8));
                    }
                } else encode(data.data(), colors, info.depth);
                c.memory.write(c.arg(4) + i * pitch, data.data(), data.size());
            } else {
                c.memory.read(c.arg(4) + i * pitch, data.data(), data.size());
                if (info.depth <= 8) decode_indexed(colors, data.data(), info.depth, table);
                else decode(colors, data.data(), info.depth, true);
                bm.blend_row(line, colors, true);
            }
        }
        return count;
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
        if (length < sizeof(Header)) throw Invalid{13};
        auto h = c.memory.read<Header>(data);
        check(h, true);
        Word colors = h.colors;
        if (h.depth <= 8 && !colors) colors = 1u << h.depth;
        if (colors > (h.depth <= 8 ? (1u << h.depth) : 256u)) throw Invalid{13};
        const Word header = sizeof(Header) + colors * 4;
        const Word size = stride(h.width, h.depth) * magnitude(h.height);
        if (length < header + size || (h.length && h.length != size)) throw Invalid{13};

        // An RT_BITMAP stores just the DIB. Prepend the 14-byte BMP file
        // header locally so ImageIO can decode our bounded in-memory bytes.
        Word total = 14 + header + size, offset = 14 + header;
        std::vector<Byte> file(total);
        file[0] = 'B';
        file[1] = 'M';
        std::memcpy(file.data() + 2, &total, sizeof(total));
        std::memcpy(file.data() + 10, &offset, sizeof(offset));
        c.memory.read(data, file.data() + 14, header + size);
        Surface decoded(h.width, magnitude(h.height), nullptr, 0, 0, true);
        if (!decoded.load_bitmap(file)) throw Invalid{13};
        return snapshot(decoded, 0, decoded.area());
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
        bool scaled{};
        int w = image.width, h = image.height;
        if (extended) {
            if (int(c.arg(3))) w = int(c.arg(3));
            if (int(c.arg(4))) h = int(c.arg(4));
            scaled = w != image.width || h != image.height;
            if (scaled) image = scale(image, w, h);
        }
        const auto handle = create({40, w, h, 1, 32}, &image, flags & 0x2000 ? &c.memory : nullptr);
        if (!scaled) load_alpha(c, object(handle));
        return handle;
    }

    // A decoded picture has lost the fourth byte of 32-bit pixels, which is
    // where toolbar pictures keep their alpha channel.
    void load_alpha(Call& c, Bitmap& bitmap) {
        const auto [data, length] = find(c, c.arg(0), c.arg(1), 2);
        const auto h = c.memory.read<Header>(data);
        if (h.depth != 32) return;
        const auto pitch = h.width * 4;
        std::vector<Byte> row(pitch);
        std::vector<Color> colors(h.width);
        for (int i = 0; i < magnitude(h.height); ++i) {
            c.memory.read(data + sizeof(Header) + h.colors * 4 + Va(i) * pitch, row.data(), row.size());
            decode(colors, row.data(), 32, true);
            const int y = h.height < 0 ? i : magnitude(h.height) - i - 1;
            bitmap.blend_row({0, y, h.width, y + 1}, colors, true);
        }
    }

    static void room(const ImageList& list, unsigned count) {
        if (list.images.size() + count > std::size_t(max_pixels / (list.width * list.height)))
            throw Invalid{8};
    }

    Va add(ImageList& list, Call& c, bool masked) {
        auto image = snapshot(c.arg(1));
        // What is left at the end of the strip is no picture.
        if (image.width < list.width || image.height != list.height) throw Invalid{};
        const int count = image.width / list.width;
        room(list, count);
        Color key = masked ? Color(c.arg(2)) : transparent;
        if (key == 0xff000000) key = image.at(0, 0);
        std::optional<Image> mask;
        if (!masked && c.arg(2) && (list.flags & 1)) {
            mask = snapshot(c.arg(2));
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
            if (!info.mask || object(info.mask).info.depth != 1) throw Invalid{};
            auto mask = snapshot(info.mask);
            Image image = info.color ? snapshot(info.color) : Image(mask.width, mask.height / 2);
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
            for (std::size_t i = 0; i < color.colors.size(); ++i) {
                if (color.colors[i] == transparent) {
                    color.colors[i] = 0;
                    mask.colors[i] = white;
                }
            }
            try {
                info.mask = create({40, w, h, 1, 1}, &mask);
                info.color = create({40, w, h, 1, 32}, &color);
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
            auto bitmap = create({40, list.width, list.height, 1, 32}, &color);
            object(bitmap).stock = true;
            Va alpha{};
            if (list.flags & 1) {
                alpha = create({40, list.width, list.height, 1, 1}, &mask);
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
            "ExtFloodFill", "FloodFill", "SetDIBitsToDevice"};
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
        if (found->second.bits) found->second.memory->unmap(found->second.bits, found->second.size);
        objects.erase(found);
    }

    Va extras(std::string_view name, Call& c, const Lookup& dc) {
        if (name == "ExtFloodFill" || name == "FloodFill") {
            // (dc, x, y, colour[, FLOODFILLBORDER 0 / FLOODFILLSURFACE 1])
            const Word type = name == "FloodFill" ? 0 : Word(c.arg(4));
            if (type > 1) throw Invalid{};
            auto dst = target(dc, c.arg(0));
            const auto start = device(dst, int(c.arg(1)), int(c.arg(2)));
            const Color key = Color(c.arg(3)) & 0xffffff;
            const auto bounds = dst.surface->area();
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
            sync(dst.bitmap, box, false);
            const int w = box.right - box.left, h = box.bottom - box.top;
            std::vector<Color> pixels(std::size_t(w) * std::size_t(h));
            dst.surface->read(box, pixels);
            auto at = [&](int x, int y) -> Color& { return pixels[std::size_t(y - box.top) * std::size_t(w) + std::size_t(x - box.left)]; };
            auto inside = [&](Color color) { return type == 0 ? (color & 0xffffff) != key : (color & 0xffffff) == key; };
            if (!inside(at(start.x, start.y))) return 0;
            std::vector<bool> seen(pixels.size());
            std::vector<Point> pending{start}, filled;
            seen[std::size_t(start.y - box.top) * std::size_t(w) + std::size_t(start.x - box.left)] = true;
            while (!pending.empty()) {
                const auto p = pending.back();
                pending.pop_back();
                filled.push_back(p);
                const Point next[]{{p.x + 1, p.y}, {p.x - 1, p.y}, {p.x, p.y + 1}, {p.x, p.y - 1}};
                for (auto q : next) {
                    if (q.x < box.left || q.y < box.top || q.x >= box.right || q.y >= box.bottom) continue;
                    const auto index = std::size_t(q.y - box.top) * std::size_t(w) + std::size_t(q.x - box.left);
                    if (seen[index] || !visible(q.x, q.y) || !inside(pixels[index])) continue;
                    seen[index] = true;
                    pending.push_back(q);
                }
            }
            if (dst.hollow) return 1;
            for (auto p : filled)
                if (const auto brush = dst.brush_at(p.x, p.y)) at(p.x, p.y) = *brush & 0xffffff;
            dst.surface->write(box, pixels);
            sync(dst.bitmap, box, true);
            return 1;
        }
        if (name == "SetDIBitsToDevice") {
            // (dc, x, y, w, h, source x, source y, first scan, scans, bits, info, usage).
            // The bits hold only the given scans; source y counts from the
            // DIB's lower-left corner when it is bottom-up.
            if (!c.arg(9) || !c.arg(10) || Word(c.arg(11))) throw Invalid{};
            auto dst = target(dc, c.arg(0));
            auto header = c.memory.read<Header>(c.arg(10));
            check(header, true, &c.memory, c.arg(10));
            const int width = int(c.arg(3)), height = int(c.arg(4)), sx = int(c.arg(5)), sy = int(c.arg(6));
            const int first = int(Word(c.arg(7)));
            const int total = magnitude(header.height);
            const int scans = std::min(int(Word(c.arg(8))), total - std::min(first, total));
            if (!valid(width, height) || scans <= 0) return 0;
            const bool bottom_up = header.height > 0;
            const auto table = color_table(c.memory, c.arg(10), header);
            const int pitch = stride(header.width, header.depth);
            std::vector<Byte> row(std::size_t(pitch), 0);
            std::vector<Color> colors(std::size_t(header.width), 0);
            Image image(width, height);
            std::ranges::fill(image.colors, transparent);
            for (int k = 0; k < scans; ++k) {
                const int scan = first + k; // counted from the bottom (bottom-up) or the top
                const int offset = scan - sy;
                if (offset < 0 || offset >= height) continue;
                const int y = bottom_up ? height - 1 - offset : offset;
                c.memory.read(c.arg(9) + Va(k) * Va(pitch), row.data(), row.size());
                if (header.depth <= 8) decode_indexed(colors, row.data(), header.depth, table);
                else decode(colors, row.data(), header.depth);
                for (int x = 0; x < width; ++x)
                    if (sx + x >= 0 && sx + x < header.width) image.at(x, y) = colors[std::size_t(sx + x)] & 0xffffff;
            }
            draw(dst, int(c.arg(1)), int(c.arg(2)), width, height, &image);
            return Va(scans);
        }
        if (name == "CreateDIBitmap") {
            // (dc, header, CBM_INIT 4, bits, info, usage)
            if (!c.arg(1)) throw Invalid{};
            const auto h = c.memory.read<Header>(c.arg(1));
            if (h.size < 40) throw Invalid{};
            const Va make[]{c.arg(0), Va(Word(h.width)), Va(Word(magnitude(h.height)))};
            Call create_call(c.memory, make);
            Va id = c.arg(0) ? allocate("CreateCompatibleBitmap", create_call, dc)
                             : create({40, h.width, magnitude(h.height), 1, 1}); // no DC: monochrome
            if (Word(c.arg(2)) & 4) {
                if (!c.arg(3) || !c.arg(4) || Word(c.arg(5))) { discard(id); throw Invalid{}; }
                const auto image = read_dib(c.memory, c.arg(4), c.arg(3));
                auto& bm = object(id);
                if (image.width != bm.info.width || image.height != magnitude(bm.info.height)) {
                    discard(id);
                    throw Invalid{};
                }
                auto colors = image.colors;
                if (bm.info.depth == 1)
                    for (auto& color : colors) {
                        unsigned sum = (color & 255) + ((color >> 8) & 255) + ((color >> 16) & 255);
                        color = sum >= 384 ? white : 0;
                    }
                bm.surface.write(bm.surface.area(), colors);
                bm.sync(bm.surface.area(), true);
            }
            return id;
        }
        if (name.ends_with("GradientFill")) {
            // (dc, TRIVERTEX[], count, mesh, count, mode): RECT_H 0, RECT_V 1, TRIANGLE 2
            const Word vertex_count = Word(c.arg(2)), mesh_count = Word(c.arg(4)), mode = Word(c.arg(5));
            if (!c.arg(1) || !c.arg(3) || mode > 2 || vertex_count > 65536 || mesh_count > 65536) throw Invalid{};
            struct Vertex { int x, y; std::uint16_t red, green, blue, alpha; };
            static_assert(sizeof(Vertex) == 16);
            std::vector<Vertex> vertices(vertex_count);
            for (Word i = 0; i < vertex_count; ++i) vertices[i] = c.memory.read<Vertex>(c.arg(1) + 16 * i);
            auto vertex = [&](Word index) -> const Vertex& {
                if (index >= vertex_count) throw Invalid{};
                return vertices[index];
            };
            auto channel = [](double value) { return Color(std::clamp(int(value / 256.0 + 0.5), 0, 255)); };
            auto rgb = [&](double r, double g, double b) { return channel(r) | channel(g) << 8 | channel(b) << 16; };
            auto dst = target(dc, c.arg(0));
            for (Word m = 0; m < mesh_count; ++m) {
                if (mode < 2) {
                    const auto& a = vertex(c.memory.read<Word>(c.arg(3) + 8 * m));
                    const auto& b = vertex(c.memory.read<Word>(c.arg(3) + 8 * m + 4));
                    const int left = std::min(a.x, b.x), right = std::max(a.x, b.x);
                    const int top = std::min(a.y, b.y), bottom = std::max(a.y, b.y);
                    if (left == right || top == bottom || !valid(right - left, bottom - top)) continue;
                    // Colours run from the upper-left vertex to the lower-right one.
                    const auto& first = (mode == 0 ? a.x <= b.x : a.y <= b.y) ? a : b;
                    const auto& last = &first == &a ? b : a;
                    Image image(right - left, bottom - top);
                    const int span = mode == 0 ? right - left : bottom - top;
                    for (int y = 0; y < image.height; ++y)
                        for (int x = 0; x < image.width; ++x) {
                            const double t = span > 1 ? double(mode == 0 ? x : y) / double(span - 1) : 0;
                            image.at(x, y) = rgb(first.red + (last.red - first.red) * t,
                                                 first.green + (last.green - first.green) * t,
                                                 first.blue + (last.blue - first.blue) * t);
                        }
                    draw(dst, left, top, image.width, image.height, &image);
                    continue;
                }
                const auto& p = vertex(c.memory.read<Word>(c.arg(3) + 12 * m));
                const auto& q = vertex(c.memory.read<Word>(c.arg(3) + 12 * m + 4));
                const auto& r = vertex(c.memory.read<Word>(c.arg(3) + 12 * m + 8));
                const int left = std::min({p.x, q.x, r.x}), right = std::max({p.x, q.x, r.x}) + 1;
                const int top = std::min({p.y, q.y, r.y}), bottom = std::max({p.y, q.y, r.y}) + 1;
                const double area = double(q.x - p.x) * (r.y - p.y) - double(r.x - p.x) * (q.y - p.y);
                if (area == 0 || !valid(right - left, bottom - top)) continue;
                Image image(right - left, bottom - top);
                for (int y = 0; y < image.height; ++y)
                    for (int x = 0; x < image.width; ++x) {
                        const double px = left + x, py = top + y;
                        const double u = ((q.x - px) * (r.y - py) - (r.x - px) * (q.y - py)) / area;
                        const double v = ((r.x - px) * (p.y - py) - (p.x - px) * (r.y - py)) / area;
                        const double w = 1 - u - v;
                        if (u < -1e-9 || v < -1e-9 || w < -1e-9) { image.at(x, y) = transparent; continue; }
                        image.at(x, y) = rgb(u * p.red + v * q.red + w * r.red, u * p.green + v * q.green + w * r.green,
                                             u * p.blue + v * q.blue + w * r.blue);
                    }
                draw(dst, left, top, image.width, image.height, &image);
            }
            return 1;
        }
        if (name.ends_with("TransparentBlt")) {
            // (dst, x, y, w, h, src, x, y, w, h, transparent colour)
            auto dst = target(dc, c.arg(0));
            auto src = target(dc, c.arg(5));
            const int w = int(c.arg(3)), h = int(c.arg(4)), sw = int(c.arg(8)), sh = int(c.arg(9));
            if (!valid(w, h) || !valid(sw, sh)) throw Invalid{};
            const auto origin = device(src, int(c.arg(6)), int(c.arg(7)));
            const auto area = rectangle(origin.x, origin.y, sw, sh);
            const auto bounds = src.surface->area();
            if (area.left < 0 || area.top < 0 || area.right > bounds.right || area.bottom > bounds.bottom) throw Invalid{};
            auto image = snapshot(*src.surface, src.bitmap, area);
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
            if (mask_bitmap.info.depth != 1) throw Invalid{};
            auto dst = target(dc, c.arg(0));
            const int w = int(c.arg(3)), h = int(c.arg(4)), mx = int(c.arg(9)), my = int(c.arg(10));
            if (!valid(w, h)) throw Invalid{};
            const auto at = device(dst, int(c.arg(1)), int(c.arg(2)));
            const auto region = rectangle(at.x, at.y, w, h);
            const auto clipped = cut(region, dst.surface->area());
            if (clipped.empty()) return 1;
            auto original = snapshot(*dst.surface, dst.bitmap, clipped);
            auto restore = [&](const Image& image) {
                Image copy = image;
                for (auto& color : copy.colors) color &= 0xffffff;
                dst.surface->write(clipped, copy.colors);
                sync(dst.bitmap, clipped, true);
            };
            blit_with(back);
            auto background = snapshot(*dst.surface, dst.bitmap, clipped);
            restore(original);
            blit_with(fore);
            auto foreground = snapshot(*dst.surface, dst.bitmap, clipped);
            auto mask = snapshot(c.arg(8));
            Image result(clipped.right - clipped.left, clipped.bottom - clipped.top);
            for (int y = 0; y < result.height; ++y)
                for (int x = 0; x < result.width; ++x) {
                    const int px = mx + (clipped.left - region.left) + x, py = my + (clipped.top - region.top) + y;
                    const bool on = px >= 0 && py >= 0 && px < mask.width && py < mask.height && mask.at(px, py) != 0;
                    result.at(x, y) = (on ? foreground : background).at(x, y);
                }
            restore(result);
            return 1;
        }
        if (name == "GetBitmapBits" || name == "SetBitmapBits") {
            // Device rows are top-down and WORD aligned at the bitmap depth.
            auto& bm = object(c.arg(0));
            const int w = bm.info.width, h = magnitude(bm.info.height), depth = bm.info.depth;
            const auto pitch = stride(w, depth, 16);
            const auto total = std::size_t(pitch) * std::size_t(h);
            const auto count = std::min<std::size_t>(Word(c.arg(1)), total);
            if (!c.arg(2)) return name == "GetBitmapBits" ? total : 0;
            std::vector<Byte> bytes(total, 0);
            std::vector<Color> row(static_cast<std::size_t>(w), Color{});
            if (name == "GetBitmapBits") {
                for (int y = 0; y < h; ++y) {
                    bm.blend_row({0, y, w, y + 1}, row, false);
                    if (depth == 1) {
                        for (int x = 0; x < w; ++x)
                            if ((row[std::size_t(x)] & 0xffffff) == white) bytes[std::size_t(y) * pitch + std::size_t(x / 8)] |= Byte(0x80 >> (x % 8));
                    } else encode(bytes.data() + std::size_t(y) * pitch, row, depth);
                }
                c.memory.write(c.arg(2), bytes.data(), count);
                return count;
            }
            c.memory.read(c.arg(2), bytes.data(), count);
            for (int y = 0; y < h && std::size_t(y + 1) * pitch <= count; ++y) {
                decode(row, bytes.data() + std::size_t(y) * pitch, depth, true);
                bm.blend_row({0, y, w, y + 1}, row, true);
            }
            return count;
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
            if (bm.palette.empty() || !c.arg(3) || start >= bm.palette.size()) return 0;
            const Word n = std::min<Word>(count, Word(bm.palette.size()) - start);
            for (Word i = 0; i < n; ++i) {
                if (name == "GetDIBColorTable") {
                    const auto color = bm.palette[start + i];
                    c.memory.write<Word>(c.arg(3) + 4 * i, ((color >> 16) & 255) | (color & 0xff00) | ((color & 255) << 16));
                } else {
                    const auto quad = c.memory.read<Word>(c.arg(3) + 4 * i);
                    bm.palette[start + i] = ((quad >> 16) & 255) | (quad & 0xff00) | ((quad & 255) << 16);
                }
            }
            if (name == "SetDIBColorTable") {
                bm.nearest_cache.clear();
                bm.sync(bm.surface.area(), false); // the same indices now show the new colours
            }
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
                    const Color color = xor_plane.at(x, y) & 0xffffff;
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
                info.width = width;
                info.height = bm.info.height < 0 ? -height : height;
                const bool section = (flags & 0x2000) || bm.bits; // LR_CREATEDIBSECTION
                const bool keep_palette = section && !bm.palette.empty();
                if (!keep_palette && info.depth != 1 && info.depth < 24) info.depth = 32;
                auto palette = keep_palette ? bm.palette : std::vector<Color>{};
                if (section && info.depth == 1 && palette.empty()) palette = {0, white}; // from a monochrome bitmap
                auto id = create(info, nullptr, section ? &c.memory : nullptr);
                auto& copy = object(id);
                copy.palette = std::move(palette);
                copy.surface.write(copy.surface.area(), image.colors);
                copy.sync(copy.surface.area(), true);
                if ((flags & 8) && !selected(c.arg(0)) && !object(c.arg(0)).stock) { // LR_COPYDELETEORG
                    auto& original = object(c.arg(0));
                    if (original.bits) original.memory->unmap(original.bits, original.size);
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
            auto image = snapshot(c.arg(2));
            if (image.width < list.width || image.height < list.height) throw Invalid{};
            std::optional<Image> mask;
            if (c.arg(3) && (list.flags & 1)) mask = snapshot(c.arg(3));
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
    auto id = impl_->create({40, 1, 1, 1, 1});
    impl_->object(id).stock = true;
    return id;
}

bool Bitmaps::destroy(Va id, bool release_default) {
    auto found = impl_->objects.find(id);
    if (found == impl_->objects.end()) return false;
    auto& bm = found->second;
    if (bm.stock != release_default) return false;
    if (bm.bits) bm.memory->unmap(bm.bits, bm.size);
    impl_->objects.erase(found);
    return true;
}

Surface* Bitmaps::surface(Va id) {
    auto found = impl_->objects.find(id);
    return found == impl_->objects.end() ? nullptr : &found->second.surface;
}

Va Bitmaps::get_object(Call& c) {
    auto& bm = impl_->object(c.arg(0));
    if (!c.arg(2)) return sizeof(Object);
    if (int(c.arg(1)) < int(sizeof(Object))) return 0;
    const auto& h = bm.info;
    Object object{0, h.width, magnitude(h.height), stride(h.width, h.depth, bm.bits ? 32 : 16),
                  1, h.depth, 0, bm.bits};
    if (bm.bits && int(c.arg(1)) >= int(sizeof(Section))) {
        c.memory.write(c.arg(2), Section{object, h});
        return sizeof(Section);
    }
    c.memory.write(c.arg(2), object);
    return sizeof(Object);
}

void Bitmaps::prepare(Va id, Rect area) { impl_->sync(id, area, false); }
void Bitmaps::publish(Va id, Rect area) { impl_->sync(id, area, true); }

std::optional<Rect> Bitmaps::shape(std::string_view name, Call& c, Target dst,
                                   DrawingState& state, Pen pen) {
    using shapes::Mask;
    try {
        const Mask mask(name, c, dst, state, pen);
        auto* bm = dst.bitmap ? &impl_->object(dst.bitmap) : nullptr;
        if (state.rop2 != 11) { // R2_NOP preserves every byte, including reserved DIB bytes.
            if (bm && bm->bits) {
                // A later span can be on a protected page. Check all writes
                // before changing either the surface or the guest DIB.
                mask.spans(dst.clip, [&](Rect line, std::span<const Mask::Pixel> span) {
                    bm->memory->check_write(bm->address(line.left, line.top), span.size() * (bm->info.depth / 8));
                });
            }
            const Color colors[]{0, dst.brush, pen.color, dst.background};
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
                    if (span[i] == 1 && dst.pattern) {
                        const auto brush = dst.brush_at(line.left + int(i), line.top);
                        if (!brush) continue;
                        color = *brush;
                    }
                    row[i] = raster(op, 0, color, row[i]);
                }
                if (bm && bm->bits) bm->blend_row(line, row, true);
                else {
                    dst.surface->write(line, row);
                    if (bm) bm->sync(line, true);
                }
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
    const auto area = bm.surface.area();
    if (area.empty()) return std::nullopt;
    Pattern tile;
    tile.width = area.right;
    tile.height = area.bottom;
    tile.pixels.resize(std::size_t(tile.width) * tile.height);
    for (int y = 0; y < tile.height; ++y) {
        std::span<Color> row{&tile.pixels[std::size_t(y) * tile.width], std::size_t(tile.width)};
        bm.blend_row({0, y, tile.width, y + 1}, row, false);
        for (auto& v : row) {
            v &= 0xffffff;
            if (bm.info.depth == 1) v = v ? Pattern::background : Pattern::foreground;
        }
    }
    return tile;
}

void Bitmaps::blend_row(Va id, Rect line, std::span<Color> row, bool store) {
    auto& bitmap = impl_->object(id);
    auto bounds = bitmap.surface.area();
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
        "CreateCompatibleBitmap", "CreateBitmap", "CreateDIBSection", "GetDIBits", "SetDIBits",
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
        if (name.ends_with("Blt")) return impl_->blit(name, c, dc);
        if (name.ends_with("DIBits")) return impl_->dibits(name, c, dc);
        return impl_->images(name, c, dc);
    } catch (const Invalid& error) {
        c.error(error.error);
        if (name == "ImageList_SetBkColor" || name == "ImageList_GetBkColor") return Va(0xffffffff); // CLR_NONE
        return name.starts_with("ImageList_Add") || name == "ImageList_ReplaceIcon" ? Va(-1) : 0;
    }
}

} // namespace transmute::win64::gdi
