#include "win64/gui/d2d_core.hpp"

#include "win64/gui/bitmaps.hpp"

#include <algorithm>

namespace transmute::win64::d2d {
namespace {

constexpr Guid wic_format(std::uint8_t last) { return {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, last}}; }
constexpr Guid wic_prgba{0x3cc4a650, 0xa527, 0x4d37, {0xa9, 0x16, 0x31, 0x42, 0xc7, 0xeb, 0xed, 0xba}};
constexpr Guid wic_rgb{0xd98c6b95, 0x3efe, 0x47d6, {0xbb, 0x25, 0xeb, 0x17, 0x48, 0xab, 0x0c, 0xf1}};
constexpr Guid wic_alpha{0xe6cd0116, 0xeeba, 0x4161, {0xaa, 0x85, 0x27, 0xdd, 0x9f, 0xb3, 0xa8, 0x95}};
constexpr Guid d3d11_device{0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
constexpr Guid dxgi_surface{0xcafcb56c, 0x6ac3, 0x4889, {0xbf, 0x47, 0x9e, 0x23, 0xbb, 0xd2, 0x60, 0xec}};
constexpr Guid d3d11_resource{0xdc8e63f3, 0xd12b, 0x4952, {0xb4, 0x7b, 0x5e, 0x45, 0x02, 0x6a, 0x86, 0x2d}};

bool acceptable(Format f) {
    switch (f.format) {
    case rgba8: case bgra8: return f.alpha == premultiplied || f.alpha == ignored;
    case bgrx8: return f.alpha == ignored;
    case a8: return f.alpha == premultiplied || f.alpha == straight;
    default: return false;
    }
}
Word pixel_bytes(Format f) { return f.format == a8 ? 1 : 4; }

Pair resolution(Pair dpi) {
    require(finite(dpi) && dpi.x >= 0 && dpi.y >= 0 && !dpi.x == !dpi.y);
    return dpi.x ? dpi : Pair{96, 96};
}

// Format of a WIC bitmap, or no format at all.
Format wic_pixels(Call& c, Engine& e, Va source) {
    Scratch id(e.vm, sizeof(Guid));
    require(Word(invoke(c, source, 4, {id.at})) < 0x80000000u, failed);
    const auto f = c.memory.read<Guid>(id.at);
    if (f == wic_format(0x10)) return {bgra8, premultiplied};
    if (f == wic_format(0x0e)) return {bgra8, ignored};
    if (f == wic_prgba) return {rgba8, premultiplied};
    if (f == wic_rgb) return {rgba8, ignored};
    if (f == wic_alpha) return {a8, premultiplied};
    throw Failure{pixel_format};
}
// What a caller asked for, completed by what is there.
Format agreed(Format wanted, Format there) {
    if (!wanted.format) wanted.format = there.format;
    if (!wanted.alpha) wanted.alpha = there.alpha;
    require(wanted.format == there.format && acceptable(wanted), pixel_format);
    return wanted;
}
UintPair wic_size(Call& c, Engine& e, Va source) {
    Scratch size(e.vm, 8);
    const auto code = Word(invoke(c, source, 3, {size.at, size.at + 4}));
    require(code < 0x80000000u, code);
    const auto s = c.memory.read<UintPair>(size.at);
    require(s.x <= Word(max_side) && s.y <= Word(max_side), too_large);
    return s;
}

} // namespace

// ---- Bitmap

Bitmap::Bitmap(Engine& e, Ref<Factory> f) : Resource(e, std::move(f), {BitmapTable}) {}
Bitmap::~Bitmap() {
    if (backing == Wic || backing == Surface) engine.dropped.push_back(handle);
    if (mapped) engine.vm.release(mapped);
    if (lock) engine.dropped.push_back(lock);
}

int Bitmap::face(const Guid& id) const {
    return id == unknown_id || id == resource_id ||
           id == Guid{0x65019f75, 0x8da2, 0x497c, {0xb3, 0x2c, 0xdf, 0xa3, 0x4e, 0x48, 0xed, 0xe6}} ||
           id == Guid{0xa2296057, 0xea42, 0x4099, {0x98, 0x3b, 0x53, 0x9f, 0xb6, 0x50, 0x54, 0x26}} ||
           id == Guid{0xa898a84c, 0x3873, 0x4588, {0xb0, 0x8b, 0xeb, 0xbf, 0x97, 0x8d, 0xf0, 0x41}} ? 0 : -1;
}

void Bitmap::import(std::span<const Word> from, std::span<Word> to) const {
    for (std::size_t i = 0; i < to.size(); ++i) {
        const auto v = from[i];
        to[i] = format.format == rgba8 ? v : (v & 0xff00ff00u) | (v & 255) << 16 | ((v >> 16) & 255);
    }
}
void Bitmap::export_row(std::span<const Word> from, std::span<Word> to) const {
    for (std::size_t i = 0; i < to.size(); ++i) {
        const auto v = from[i];
        to[i] = format.format == rgba8 ? v : (v & 0xff00ff00u) | (v & 255) << 16 | ((v >> 16) & 255);
    }
}

void Bitmap::read_guest(Call& c, Va from, std::size_t pitch, Rect to) {
    const auto n = std::size_t(to.right - to.left);
    std::vector<Word> line(n);
    std::vector<std::uint8_t> bytes(format.format == a8 ? n : 0);
    for (int y = to.top; y < to.bottom; ++y, from += pitch) {
        const auto out = pixels->row(y).subspan(std::size_t(to.left), n);
        if (format.format == a8) {
            c.memory.read(from, bytes.data(), n);
            for (std::size_t i = 0; i < n; ++i) out[i] = Word(bytes[i]) << 24;
        } else {
            c.memory.read(from, line.data(), n * 4);
            import(line, out);
        }
    }
}

Va Bitmap::call(Call& c, Table, Word slot) {
    const auto whole = Rect{0, 0, pixels->width, pixels->height};
    // The place for a copy and the part of the source, inside both.
    const auto copy = [&](const Pixels& source, std::optional<UintPair> at, std::optional<std::array<Word, 4>> part) {
        auto [left, top, right, bottom] = part.value_or(std::array<Word, 4>{0, 0, Word(source.width), Word(source.height)});
        const auto [x, y] = at.value_or(UintPair{});
        if (x >= Word(whole.right) || y >= Word(whole.bottom)) return;
        right = std::min(right, Word(source.width));
        bottom = std::min(bottom, Word(source.height));
        if (left >= right || top >= bottom) return;
        right = std::min(right, left + Word(whole.right) - x);
        bottom = std::min(bottom, top + Word(whole.bottom) - y);
        const Word w = right - left, h = bottom - top;
        const bool same = &source == pixels.get();
        if (same && y > top) {
            for (Word row = h; row-- > 0;) {
                const auto* src = source.data.data() + (std::size_t(top + row) * std::size_t(source.width) + left);
                auto* dst = pixels->row(int(y + row)).data() + x;
                std::memmove(dst, src, std::size_t(w) * sizeof(Word));
            }
        } else {
            for (Word row = 0; row < h; ++row) {
                const auto* src = source.data.data() + (std::size_t(top + row) * std::size_t(source.width) + left);
                auto* dst = pixels->row(int(y + row)).data() + x;
                if (same) std::memmove(dst, src, std::size_t(w) * sizeof(Word));
                else std::memcpy(dst, src, std::size_t(w) * sizeof(Word));
            }
        }
        if (backing != Memory) store(c, {int(x), int(y), int(x + right - left), int(y + bottom - top)});
    };
    switch (slot) {
    case 4: return record(c, size());
    case 5: return record(c, UintPair{Word(pixels->width), Word(pixels->height)});
    case 6: return record(c, format);
    case 7:
        put(c, 1, told ? told->x : dpi.x);
        put(c, 2, told ? told->y : dpi.y);
        return 0;
    case 8: case 9: {
        auto& source = slot == 8 ? engine.get<Bitmap>(c.arg(2)) : drawn(engine, c.arg(2));
        require(source.factory.get() == factory.get(), wrong_factory);
        require(source.domain == domain, wrong_domain);
        require(source.format.format == format.format, pixel_format);
        source.stale |= source.backing == Surface;
        stale |= backing == Surface;
        source.refresh(c);
        refresh(c);
        copy(*source.pixels, maybe<UintPair>(c, 1), maybe<std::array<Word, 4>>(c, 3));
        return 0;
    }
    case 10: {
        const auto part = maybe<std::array<Word, 4>>(c, 1).value_or(std::array<Word, 4>{0, 0, Word(whole.right), Word(whole.bottom)});
        const auto [left, top, right, bottom] = part;
        if (left >= right || top >= bottom) return 0;
        require(right <= Word(whole.right) && bottom <= Word(whole.bottom));
        require(c.arg(2) != 0, bad_pointer);
        stale |= backing == Surface;
        refresh(c);
        const Rect to{int(left), int(top), int(right), int(bottom)};
        read_guest(c, c.arg(2), Word(c.arg(3)), to);
        if (backing != Memory) store(c, to);
        return 0;
    }
    case 11: put(c, 1, Va{}); return 0;
    case 12: return options;
    case 13:
        put(c, 1, Va{});
        if (backing == Memory && home && home->dxgi) share(c);
        if (backing == Wic) return 0x80004005u;
        if (backing != Surface) return invalid_call;
        invoke(c, handle, 1);
        put(c, 1, handle);
        return 0;
    case 14: {
        struct Mapped { Word pitch; Va bits; };
        const auto n = pixel_bytes(format);
        const auto mode = Word(c.arg(1)); // 1 read, 2 write, 4 discard
        require(mode && mode <= 3 && options & cpu_read && (writable || mode == 1));
        require(!mapped, wrong_state);
        changing = mode & 2;
        stale |= backing == Surface;
        refresh(c);
        const Word pitch = (Word(pixels->width) * n + 3) & ~3u;
        mapped = engine.vm.allocate(std::max<std::size_t>(std::size_t(pitch) * std::size_t(pixels->height), 16));
        require(mapped != 0, no_memory);
        std::vector<Word> line(std::size_t(pixels->width));
        for (int y = 0; y < pixels->height; ++y) {
            const auto row = std::as_const(*pixels).row(y);
            if (n == 4) export_row(row, line);
            else for (std::size_t i = 0; i < line.size(); ++i) reinterpret_cast<std::uint8_t*>(line.data())[i] = std::uint8_t(row[i] >> 24);
            c.memory.write(mapped + std::size_t(y) * pitch, line.data(), line.size() * n);
        }
        put(c, 2, Mapped{pitch, mapped});
        return 0;
    }
    case 15:
        require(mapped != 0, wrong_state);
        if (std::exchange(changing, false)) {
            read_guest(c, mapped, (Word(pixels->width) * pixel_bytes(format) + 3) & ~3u, whole);
            if (backing != Memory) store(c, whole);
        }
        engine.vm.release(std::exchange(mapped, 0));
        return 0;
    default: return unimplemented;
    }
}

Ref<Bitmap> make_bitmap(Call& c, Engine& e, Ref<Factory> f, UintPair size, Va data, Word pitch, Format format, Pair dpi, Word options) {
    require(acceptable(format), pixel_format);
    require(size.x <= Word(max_side) && size.y <= Word(max_side), too_large);
    dpi = resolution(dpi);
    auto b = e.make<Bitmap>(std::move(f));
    b->format = format;
    b->dpi = dpi;
    b->options = options;
    b->pixels = std::make_shared<Pixels>(int(size.x), int(size.y));
    if (b->opaque()) std::ranges::fill(b->pixels->data, 0xff000000u);
    if (data) b->read_guest(c, data, pitch, {0, 0, int(size.x), int(size.y)});
    return b;
}

Ref<Bitmap> bitmap_from_wic(Call& c, Engine& e, Ref<Factory> f, Va source, std::optional<Format> wanted, Pair dpi, Word options) {
    require(source != 0, bad_pointer);
    const auto format = agreed(wanted.value_or(Format{}), wic_pixels(c, e, source));
    const auto size = wic_size(c, e, source);
    const auto pitch = (size.x * pixel_bytes(format) + 3) & ~3u;
    Scratch bits(e.vm, std::size_t(pitch) * size.y);
    const auto code = Word(invoke(c, source, 7, {0, pitch, pitch * size.y, bits.at}));
    require(code < 0x80000000u, code);
    return make_bitmap(c, e, std::move(f), size, bits.at, pitch, format, dpi, options);
}

Ref<Bitmap> bitmap_on_wic(Call& c, Engine& e, Ref<Factory> f, Va bitmap, Format wanted, Pair dpi) {
    require(bitmap != 0, bad_pointer);
    const auto there = wic_pixels(c, e, bitmap);
    require((!wanted.format || wanted.format == there.format) && (!wanted.alpha || wanted.alpha == there.alpha));
    const auto format = agreed(wanted, there);
    auto b = make_bitmap(c, e, std::move(f), wic_size(c, e, bitmap), 0, 0, format, dpi, can_target | no_draw);
    b->backing = Bitmap::Wic;
    b->handle = bitmap;
    invoke(c, bitmap, 1);
    return b;
}

Ref<Bitmap> bitmap_on_surface(Call& c, Engine& e, Ref<Factory> f, Va surface, Format wanted, Pair dpi, std::optional<Word> options) {
    require(surface != 0, bad_pointer);
    Scratch memory(e.vm, 64);
    auto code = Word(invoke(c, surface, 8, {memory.at}));
    require(code < 0x80000000u, code);
    struct Desc { UintPair size; Word format, count, quality; };
    const auto desc = c.memory.read<Desc>(memory.at);
    require(desc.count == 1, unsupported);
    if (!wanted.alpha && !options) wanted.alpha = premultiplied;
    const auto format = agreed(wanted, {desc.format, 0});
    // Only Direct3D 11 can be drawn into.
    Foreign resource(c, Foreign::query(c, e, surface, d3d11_resource, code));
    require(resource.get() != 0, code);
    struct Texture { Word width, height, mips, array, format, count, quality, usage, bind, cpu, misc; };
    c.memory.write(memory.at, Texture{});
    invoke(c, resource.get(), 10, {memory.at}); // ID3D11Texture2D::GetDesc
    const auto texture = c.memory.read<Texture>(memory.at);
    const Word natural = (texture.bind & 0x20 ? can_target : 0) | (texture.bind & 8 ? 0 : no_draw) |
                         (texture.cpu & 0x20000 ? cpu_read : 0) | (texture.misc & 0x200 ? gdi_shared : 0);
    if (!options) options = natural;
    // A program may ask for less than the texture can do.
    require(!(*options & ~natural & (can_target | cpu_read | gdi_shared)) && !(natural & ~*options & no_draw));
    // Any resolution will do here.
    auto b = make_bitmap(c, e, std::move(f), desc.size, 0, 0, format, dpi.x > 0 && dpi.y > 0 ? dpi : Pair{96, 96}, *options);
    b->told = dpi;
    b->backing = Bitmap::Surface;
    b->handle = surface;
    b->stale = true;
    b->writable = texture.cpu & 0x10000;
    invoke(c, surface, 1);
    return b;
}

namespace {
// The device and immediate context behind a surface.
struct Direct3D {
    Scratch memory;
    Foreign resource, device, context;
    static Va result(Call& c, Scratch& m, Va object, unsigned slot) {
        c.memory.write(m.at, Va{});
        invoke(c, object, slot, {m.at});
        const auto out = c.memory.read<Va>(m.at);
        require(out != 0, recreate);
        return out;
    }
    static Va query(Call& c, Engine& e, Va surface) {
        Word code{};
        const auto out = Foreign::query(c, e, surface, d3d11_resource, code);
        require(out != 0, code);
        return out;
    }
    Direct3D(Call& c, Engine& e, Va surface)
        : memory(e.vm, 64), resource(c, query(c, e, surface)), device(c, result(c, memory, resource.get(), 3)),
          context(c, result(c, memory, device.get(), 40)) {}
};
}

void Bitmap::share(Call& c) {
    Word code{};
    Foreign maker(c, Foreign::query(c, engine, home->dxgi, d3d11_device, code));
    require(maker.get() != 0, code);
    const bool empty = !pixels->width || !pixels->height; // still has a texture
    const auto w = empty ? 1 : Word(pixels->width), h = empty ? 1 : Word(pixels->height);
    const Word bind = options & cpu_read ? 0 : (options & can_target ? 0x20 : 0) | (options & no_draw ? 0 : 8);
    const std::array<Word, 11> desc{w, h, 1, 1, format.format, 1, 0, options & cpu_read ? 3u : 0, bind,
                                    options & cpu_read ? 0x20000u : 0, options & gdi_shared ? 0x200u : 0};
    Scratch memory(engine.vm, 64);
    c.memory.write(memory.at, desc);
    c.memory.write(memory.at + 48, Va{});
    code = Word(invoke(c, maker.get(), 5, {memory.at, 0, memory.at + 48}));
    require(code < 0x80000000u, code);
    Foreign texture(c, c.memory.read<Va>(memory.at + 48));
    const auto surface = Foreign::query(c, engine, texture.get(), dxgi_surface, code);
    require(surface != 0, code);
    handle = surface;
    backing = Surface;
    store(c, {0, 0, pixels->width, pixels->height});
}

std::pair<Va, Word> Bitmap::locked(Call& c) {
    Scratch memory(engine.vm, 32);
    if (!lock) {
        c.memory.write(memory.at, Va{});
        const auto code = Word(invoke(c, handle, 8, {0, 3, memory.at}));
        require(code < 0x80000000u, code);
        lock = c.memory.read<Va>(memory.at);
    }
    invoke(c, lock, 4, {memory.at});
    invoke(c, lock, 5, {memory.at + 8, memory.at + 16});
    return {c.memory.read<Va>(memory.at + 16), c.memory.read<Word>(memory.at)};
}

// A window DC starts left of and above the surface of the window.
static Rect on_surface(Rect r, gdi::Point origin) {
    return {r.left + origin.x, r.top + origin.y, r.right + origin.x, r.bottom + origin.y};
}

void Bitmap::load(Call& c) {
    stale = false;
    seen = engine.batch;
    if (backing == Dc) {
        const bool found = engine.gui.with_dc(handle, [&](const gdi::Target& dc, gdi::Bitmaps& bitmaps) {
            selected = dc.bitmap;
            const auto area = on_surface(this->area, dc.mapping.origin);
            const auto visible = cut(area, dc.target_area());
            for (int y = visible.top; y < visible.bottom; ++y) {
                const auto row = pixels->row(y - area.top).subspan(std::size_t(visible.left - area.left), std::size_t(visible.right - visible.left));
                const Rect line{visible.left, y, visible.right, y + 1};
                if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line, row, false);
                else dc.surface->read(line, row);
                if (opaque()) for (auto& p : row) p |= 0xff000000u;
            }
        });
        require(found, recreate);
    } else if (backing == Wic) {
        // The bitmap stays locked until the end of the batch.
        const auto [bits, pitch] = locked(c);
        read_guest(c, bits, pitch, {0, 0, pixels->width, pixels->height});
    } else if (backing == Surface) {
        Direct3D d(c, engine, handle);
        const std::array<Word, 11> desc{Word(pixels->width), Word(pixels->height), 1, 1, format.format, 1, 0, 3, 0, 0x20000, 0};
        Scratch memory(engine.vm, 64);
        c.memory.write(memory.at, desc);
        c.memory.write(memory.at + 48, Va{});
        const auto code = Word(invoke(c, d.device.get(), 5, {memory.at, 0, memory.at + 48}));
        require(code < 0x80000000u, code);
        Foreign copy(c, c.memory.read<Va>(memory.at + 48));
        invoke(c, d.context.get(), 47, {copy.get(), d.resource.get()});
        struct Mapped { Va bits; Word pitch, depth; };
        const auto mapped_code = Word(invoke(c, d.context.get(), 14, {copy.get(), 0, 1, 0, memory.at}));
        require(mapped_code < 0x80000000u, mapped_code);
        const auto m = c.memory.read<Mapped>(memory.at);
        read_guest(c, m.bits, m.pitch, {0, 0, pixels->width, pixels->height});
        invoke(c, d.context.get(), 15, {copy.get(), 0});
    }
}

void Bitmap::store(Call& c, Rect r) {
    r = cut(r, {0, 0, pixels->width, pixels->height});
    if (r.empty() && backing != Window) return;
    const auto n = std::size_t(r.right - r.left);
    if (backing == Dc) {
        const bool found = engine.gui.with_dc(handle, [&](const gdi::Target& dc, gdi::Bitmaps& bitmaps) {
            require(selected == dc.bitmap, recreate);
            // A GDI region limits publication, not the contents of the
            // pixels. It may change before EndDraw.
            const auto area = on_surface(this->area, dc.mapping.origin);
            const auto visible = cut({area.left + r.left, area.top + r.top, area.left + r.right, area.top + r.bottom}, dc.target_area());
            for (const auto part : dc.clip) {
                const auto to = cut(visible, part);
                for (int y = to.top; y < to.bottom; ++y) {
                    if (to.left >= to.right) break;
                    const auto row = pixels->row(y - area.top).subspan(std::size_t(to.left - area.left), std::size_t(to.right - to.left));
                    const Rect line{to.left, y, to.right, y + 1};
                    if (dc.bitmap) bitmaps.blend_row(dc.bitmap, line, row, true);
                    else dc.surface->write(line, row);
                }
            }
        });
        require(found, recreate);
    } else if (backing == Window) {
        auto width = Word(pixels->width), height = Word(pixels->height);
        engine.gui.present_window(handle, width, height, false, std::as_bytes(std::span(pixels->data)));
    } else if (backing == Wic) {
        const auto [bits, pitch] = locked(c);
        std::vector<Word> line(n);
        for (int y = r.top; y < r.bottom; ++y) {
            const auto row = std::as_const(*pixels).row(y).subspan(std::size_t(r.left), n);
            if (pixel_bytes(format) == 4) export_row(row, line);
            else for (std::size_t i = 0; i < n; ++i) reinterpret_cast<std::uint8_t*>(line.data())[i] = std::uint8_t(row[i] >> 24);
            c.memory.write(bits + std::size_t(y) * pitch + std::size_t(r.left) * pixel_bytes(format), line.data(), n * pixel_bytes(format));
        }
    } else if (backing == Surface) {
        Direct3D d(c, engine, handle);
        Scratch bits(engine.vm, n * 4 * std::size_t(r.bottom - r.top)), box(engine.vm, 24);
        c.memory.write(box.at, std::array<int, 6>{r.left, r.top, 0, r.right, r.bottom, 1});
        std::vector<Word> line(n);
        const auto bytes = pixel_bytes(format);
        for (int y = r.top; y < r.bottom; ++y) {
            const auto row = std::as_const(*pixels).row(y).subspan(std::size_t(r.left), n);
            if (bytes == 4) export_row(row, line);
            else for (std::size_t i = 0; i < n; ++i) reinterpret_cast<std::uint8_t*>(line.data())[i] = std::uint8_t(row[i] >> 24);
            c.memory.write(bits.at + std::size_t(y - r.top) * n * bytes, line.data(), n * bytes);
        }
        invoke(c, d.context.get(), 48, {d.resource.get(), 0, box.at, bits.at, n * bytes, 0});
    }
}

// ---- Gradients

int Stops::face(const Guid& id) const {
    return id == unknown_id || id == resource_id || id == guid(0x2cd906a7) ||
           id == Guid{0xae1572f4, 0x5dd0, 0x4777, {0x99, 0x8b, 0x92, 0x79, 0x47, 0x2a, 0xe6, 0x3b}} ? 0 : -1;
}

Va Stops::call(Call& c, Table, Word slot) {
    switch (slot) {
    case 4: return stops.size();
    case 5: case 8: {
        const auto count = std::min<std::size_t>(Word(c.arg(2)), stops.size());
        for (std::size_t i = 0; i < count; ++i) c.memory.write(c.arg(1) + i * sizeof(Stop), stops[i]);
        return 0;
    }
    case 6: return gamma;
    case 7: return extend;
    case 9: return gamma ? 2 : 1;  // D2D1_COLOR_SPACE_SCRGB or SRGB
    case 10: return 1;
    case 11: return precision;
    case 12: return mode;
    default: return unimplemented;
    }
}

void Stops::build() {
    auto sorted = stops;
    for (auto& s : sorted) s.at = std::clamp(s.at, 0.f, 1.f);
    std::ranges::stable_sort(sorted, {}, &Stop::at);
    // With D2D1_GAMMA_1_0 the light is interpolated, not the numbers.
    const auto light = [&](float v) { return !gamma ? v : v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); };
    const auto number = [&](float v) { return !gamma ? v : v <= .0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - .055f; };
    constexpr std::size_t steps = 4096;
    ramp.resize(steps + 1);
    std::size_t next{};
    for (std::size_t i = 0; i <= steps; ++i) {
        const float t = float(i) / steps;
        while (next < sorted.size() && sorted[next].at <= t) ++next;
        if (!next) { ramp[i] = premultiply(sorted.front().color); continue; }
        if (next == sorted.size()) { ramp[i] = premultiply(sorted.back().color); continue; }
        const auto &[ta, a] = sorted[next - 1];
        const auto &[tb, b] = sorted[next];
        const float k = (t - ta) / (tb - ta);
        const auto mix = [&](float x, float y) { return x + (y - x) * k; };
        if (mode == 0) {
            ramp[i] = premultiply({number(mix(light(a.r), light(b.r))), number(mix(light(a.g), light(b.g))), number(mix(light(a.b), light(b.b))), mix(a.a, b.a)});
        } else {
            const float alpha = mix(a.a, b.a);
            const auto channel = [&](float x, float y) { return alpha > 0 ? number(mix(light(x) * a.a, light(y) * b.a) / alpha) : 0; };
            ramp[i] = premultiply({channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), alpha});
        }
    }
}

Word Stops::at(double t) const {
    if (extend == 1) t -= std::floor(t);
    else if (extend == 2) { t = std::abs(std::fmod(t, 2)); if (t > 1) t = 2 - t; }
    return ramp[std::size_t(std::lround(std::clamp(t, 0., 1.) * double(ramp.size() - 1)))];
}

// ---- Brushes

namespace {

constexpr Guid texture_id = guid(0x2cd906aa), linear_id = guid(0x2cd906ab), radial_id = guid(0x2cd906ac);

struct Linear final : Shader {
    Ref<Stops> stops;
    Affine map;
    double x, y, dx, dy;           // the start, and the way over its squared length
    Word opacity;
    Linear(Ref<Stops> s, Affine m, Pair a, Pair b, Word o) : stops(std::move(s)), map(m), x(a.x), y(a.y), dx(b.x - a.x), dy(b.y - a.y), opacity(o) {
        const double n = dx * dx + dy * dy;
        if (n > 0) { dx /= n; dy /= n; }
    }
    void row(int px, int py, std::span<Word> out) const override {
        auto p = CGPointApplyAffineTransform(CGPointMake(px + .5, py + .5), map);
        double t = (p.x - x) * dx + (p.y - y) * dy;
        const double step = map.a * dx + map.b * dy;
        const bool none = !dx && !dy;
        for (auto& v : out) {
            v = stops->at(none ? 1 : t);
            if (opacity != 255) v = scaled(v, opacity);
            t += step;
        }
    }
};

struct Radial final : Shader {
    Ref<Stops> stops;
    Affine map;                    // to the unit circle
    double ox, oy;                 // where the gradient starts in it
    Word opacity;
    Radial(Ref<Stops> s, Affine m, double x, double y, Word o) : stops(std::move(s)), map(m), ox(x), oy(y), opacity(o) {}
    void row(int px, int py, std::span<Word> out) const override {
        const double rest = 1 - ox * ox - oy * oy;
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto p = CGPointApplyAffineTransform(CGPointMake(px + double(i) + .5, py + .5), map);
            // The circle is reached at origin + d / t.
            const double x = p.x - ox, y = p.y - oy, a = x * x + y * y, b = ox * x + oy * y;
            const double root = b * b + a * rest;
            const double t = !a ? 0 : root < 0 ? 1 : a / (-b + std::sqrt(root));
            out[i] = stops->at(std::isfinite(t) && t >= 0 ? t : 1);
            if (opacity != 255) out[i] = scaled(out[i], opacity);
        }
    }
};

struct TextureBrush final : Brush {
    Ref<Bitmap> bitmap;
    Word extend_x{}, extend_y{}, mode{1};
    TextureBrush(Engine& e, Ref<Factory> f, Va d, BrushProperties p) : Brush(e, std::move(f), TextureTable, d, p) {}
    int face(const Guid& id) const override {
        return implements(id) || id == texture_id || id == Guid{0x41343a53, 0xe41a, 0x49a2, {0x91, 0xcd, 0x21, 0x79, 0x3b, 0xbb, 0x62, 0xe5}} ? 0 : -1;
    }
    Va call(Call& c, Table, Word slot) override {
        if (common(c, slot)) return 0;
        const auto n = Word(c.arg(slot < 12 || slot == 16 ? 1 : 0));
        switch (slot) {
        case 8: if (n <= 2) extend_x = n; return 0;
        case 9: if (n <= 2) extend_y = n; return 0;
        case 10: if (n <= 1) mode = n; return 0;
        case 11: bitmap = Ref<Bitmap>(engine.maybe<Bitmap>(c.arg(1))); return 0;
        case 12: return extend_x;
        case 13: return extend_y;
        case 14: return mode != 0;
        case 15: return give(c, 1, bitmap);
        case 16: if (n <= 5) mode = n; return 0;
        case 17: return mode;
        default: return unimplemented;
        }
    }
protected:
    std::unique_ptr<Shader> shade(Call& c, const Affine& inverse, Word opacity) override {
        require(bool(bitmap));
        bitmap->refresh(c);
        auto t = std::make_unique<Texture>();
        t->source = bitmap->pixels;
        t->map = CGAffineTransformConcat(inverse, CGAffineTransformMakeScale(bitmap->dpi.x / 96, bitmap->dpi.y / 96));
        t->limit = {0, 0, bitmap->pixels->width, bitmap->pixels->height};
        t->extend_x = extend_x;
        t->extend_y = extend_y;
        t->smooth = mode != 0;
        t->opaque = bitmap->opaque();
        t->opacity = opacity;
        return t;
    }
};

// A part of an image, repeated.
struct ImageBrush final : Brush {
    struct Settings { Bounds part; Word extend_x, extend_y, mode; } set{};
    Ref<Bitmap> image;
    ImageBrush(Engine& e, Ref<Factory> f, Va d, BrushProperties p) : Brush(e, std::move(f), ImageBrushTable, d, p) {}
    int face(const Guid& id) const override {
        return implements(id) || id == Guid{0xfe9e984d, 0x3f95, 0x407c, {0xb5, 0xdb, 0xcb, 0x94, 0xd4, 0xe8, 0xf8, 0x7c}} ? 0 : -1;
    }
    Va call(Call& c, Table, Word slot) override {
        if (common(c, slot)) return 0;
        switch (slot) {
        case 8: image = Ref<Bitmap>(engine.maybe<Bitmap>(c.arg(1))); return 0;
        case 9: if (Word(c.arg(1)) <= 2) set.extend_x = Word(c.arg(1)); return 0;
        case 10: if (Word(c.arg(1)) <= 2) set.extend_y = Word(c.arg(1)); return 0;
        case 11: if (Word(c.arg(1)) <= 5) set.mode = Word(c.arg(1)); return 0;
        case 12: set.part = read<Bounds>(c, 1); return 0;
        case 13: return give(c, 1, image);
        case 14: return set.extend_x;
        case 15: return set.extend_y;
        case 16: return set.mode;
        case 17: put(c, 1, set.part); return 0;
        default: return unimplemented;
        }
    }
protected:
    std::unique_ptr<Shader> shade(Call& c, const Affine& inverse, Word opacity) override {
        require(bool(image) && finite(set.part));
        image->refresh(c);
        auto t = std::make_unique<Texture>();
        t->source = image->pixels;
        const double sx = image->dpi.x / 96, sy = image->dpi.y / 96;
        t->map = CGAffineTransformConcat(inverse, CGAffineTransformMakeScale(sx, sy));
        t->limit = cut({int(std::floor(set.part.left * sx)), int(std::floor(set.part.top * sy)), int(std::ceil(set.part.right * sx)),
                        int(std::ceil(set.part.bottom * sy))}, {0, 0, image->pixels->width, image->pixels->height});
        t->extend_x = set.extend_x;
        t->extend_y = set.extend_y;
        t->smooth = set.mode != 0;
        t->opaque = image->opaque();
        t->opacity = opacity;
        return t;
    }
};

struct GradientBrush final : Brush {
    bool radial;
    Pair a, b;                     // start and end, or center and origin offset
    float rx{}, ry{};
    Ref<Stops> stops;
    GradientBrush(Engine& e, Ref<Factory> f, Va d, BrushProperties p, bool r, Ref<Stops> s)
        : Brush(e, std::move(f), r ? RadialTable : LinearTable, d, p), radial(r), stops(std::move(s)) {}
    int face(const Guid& id) const override { return implements(id) || id == (radial ? radial_id : linear_id) ? 0 : -1; }
    Va call(Call& c, Table, Word slot) override {
        if (common(c, slot)) return 0;
        const auto at = [&](Pair& p) { p = std::bit_cast<Pair>(c.arg(1)); return Va{}; };
        if (slot == 8) return at(a);
        if (slot == 9) return at(b);
        if (!radial) switch (slot) {
        case 10: return record(c, a);
        case 11: return record(c, b);
        case 12: return give(c, 1, stops);
        default: return unimplemented;
        }
        switch (slot) {
        case 10: rx = c.fp<float>(1); return 0;
        case 11: ry = c.fp<float>(1); return 0;
        case 12: return record(c, a);
        case 13: return record(c, b);
        case 14: c.return_float(rx); return 0;
        case 15: c.return_float(ry); return 0;
        case 16: return give(c, 1, stops);
        default: return unimplemented;
        }
    }
protected:
    std::unique_ptr<Shader> shade(Call&, const Affine& inverse, Word opacity) override {
        require(finite(a) && finite(b));
        if (!radial) return std::make_unique<Linear>(stops, inverse, a, b, opacity);
        if (!rx || !ry) return solid(scaled(stops->at(1), opacity));
        const auto unit = CGAffineTransformMake(1 / rx, 0, 0, 1 / ry, -a.x / rx, -a.y / ry);
        return std::make_unique<Radial>(stops, CGAffineTransformConcat(inverse, unit), b.x / rx, b.y / ry, opacity);
    }
};

} // namespace

BrushProperties brush_properties(Call& c, unsigned i) {
    const auto p = maybe<BrushProperties>(c, i).value_or(BrushProperties{});
    require(std::isfinite(p.opacity) && p.transform.valid());
    return p;
}

bool Brush::common(Call& c, Word slot) {
    switch (slot) {
    case 4: if (const auto v = c.fp<float>(1); std::isfinite(v)) props.opacity = v; return true;
    case 5: {
        const auto m = read<Matrix>(c, 1);
        require(m.valid());
        props.transform = m;
        return true;
    }
    case 6: c.return_float(props.opacity); return true;
    case 7: put(c, 1, props.transform); return true;
    default: return false;
    }
}

std::unique_ptr<Shader> Brush::shader(Call& c, const Affine& world) {
    const auto whole = CGAffineTransformConcat(affine(props.transform), world);
    const auto opacity = Word(std::lround(std::clamp(props.opacity, 0.f, 1.f) * 255));
    if (!usable(whole) || !determinant(whole)) return solid(0);
    return shade(c, CGAffineTransformInvert(whole), opacity);
}

int Solid::face(const Guid& id) const { return implements(id) || id == guid(0x2cd906a9) ? 0 : -1; }
Va Solid::call(Call& c, Table, Word slot) {
    if (common(c, slot)) return 0;
    if (slot == 8) { ink = read<Color>(c, 1); return 0; }
    if (slot == 9) return record(c, ink);
    return unimplemented;
}
std::unique_ptr<Shader> Solid::shade(Call&, const Affine&, Word) {
    return solid(premultiply(ink, std::clamp(props.opacity, 0.f, 1.f)));
}

bool is_texture(const Brush& brush) { return brush.faces[0] == TextureTable; }

Word make_brush(Call& c, Engine& e, Ref<Factory> f, Va domain, Word slot, bool extended) {
    if (slot == 9) {               // CreateGradientStopCollection
        const unsigned out = extended ? 8 : 5;
        put(c, out, Va{});
        const auto count = Word(c.arg(2));
        require(count != 0);
        auto s = e.make<Stops>(std::move(f));
        s->stops = list<Stop>(c, 1, count);
        for (const auto& stop : s->stops) require(!std::isnan(stop.at));
        const auto extend = Word(c.arg(extended ? 6 : 4));
        require(extend <= 2);
        s->extend = extend;
        if (extended) {
            const auto before = Word(c.arg(3)), after = Word(c.arg(4)), precision = Word(c.arg(5)), mode = Word(c.arg(7));
            require((before == 1 || before == 2) && (after == 1 || after == 2) && precision >= 1 && precision <= 5 && mode <= 1);
            s->gamma = before == 2;
            s->precision = precision;
            s->mode = mode;
        } else {
            require(Word(c.arg(3)) <= 1);
            s->gamma = Word(c.arg(3));
            s->precision = 1;      // D2D1_BUFFER_PRECISION_8BPC_UNORM
        }
        s->build();
        return give(c, out, std::move(s));
    }
    put(c, 4, Va{});
    const auto common = brush_properties(c, slot == 7 ? 3 : 2);
    if (slot == 7) {               // CreateBitmapBrush
        auto b = e.make<TextureBrush>(std::move(f), domain, common);
        b->bitmap = Ref<Bitmap>(e.maybe<Bitmap>(c.arg(1)));
        if (const auto p = maybe<std::array<Word, 3>>(c, 2)) {
            require((*p)[0] <= 2 && (*p)[1] <= 2 && (*p)[2] <= (extended ? 5u : 1u));
            b->extend_x = (*p)[0];
            b->extend_y = (*p)[1];
            b->mode = (*p)[2];
        }
        return give(c, 4, std::move(b));
    }
    auto b = e.make<GradientBrush>(std::move(f), domain, common, slot == 11, Ref<Stops>(&e.get<Stops>(c.arg(3))));
    const auto p = read<std::array<float, 4>>(c, 1);
    b->a = {p[0], p[1]};
    b->b = {p[2], p[3]};
    if (slot == 11) {
        const auto r = c.memory.read<Pair>(c.arg(1) + 16);
        b->rx = r.x;
        b->ry = r.y;
    }
    return give(c, 4, std::move(b));
}


Word make_image_brush(Call& c, Engine& e, Ref<Factory> f, Va domain) {
    put(c, 4, Va{});
    auto b = e.make<ImageBrush>(std::move(f), domain, brush_properties(c, 3));
    b->set = read<ImageBrush::Settings>(c, 2);
    require(b->set.extend_x <= 2 && b->set.extend_y <= 2 && b->set.mode <= 5);
    b->image = Ref<Bitmap>(e.maybe<Bitmap>(c.arg(1)));
    return give(c, 4, std::move(b));
}

} // namespace transmute::win64::d2d
