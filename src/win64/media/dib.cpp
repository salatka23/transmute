#include "win64/media/dib.hpp"

#include <algorithm>
#include <bit>

namespace transmute::win64::media {
namespace {

// One channel of a 16 or 32 bit pixel format.
struct Channel {
    unsigned shift{}, bits{};
    explicit Channel(Dword mask) : shift(mask ? std::countr_zero(mask) : 0), bits(std::popcount(mask)) {}
    Dword get(Dword pixel) const {
        if (!bits) return 0;
        const auto v = pixel >> shift & ((1ull << bits) - 1);
        return bits >= 8 ? Dword(v >> (bits - 8)) : Dword(v * 255 / ((1u << bits) - 1));
    }
    Dword put(Dword value) const {
        if (!bits) return 0;
        return (bits >= 8 ? value << (bits - 8) : value >> (8 - bits)) << shift;
    }
};

std::array<Dword, 3> channel_masks(const Dib& d) {
    if (d.h.compression == bi_bitfields) return d.masks;
    if (d.h.bits == 16) return {0x7c00, 0x3e0, 0x1f};
    return {0xff0000, 0xff00, 0xff};
}

} // namespace

Dib Dib::read(const Memory& m, Va header, bool table) {
    Dib d;
    d.h = m.read<BitmapHeader>(header);
    const auto after = header + std::max<Dword>(d.h.size, 40);
    if (d.h.bits && d.h.bits <= 8) {
        if (!table) return d;
        d.colors = read_array<Dword>(m, after, d.palette_size());
        for (auto& c : d.colors) c &= 0xffffff;
    } else if (d.h.compression == bi_bitfields) {
        // Version 4 headers contain the masks, version 3 is followed by them.
        d.masks = m.read<std::array<Dword, 3>>(header + 40);
    }
    return d;
}

std::size_t Dib::header_bytes() const {
    const auto size = std::max<std::size_t>(h.size, 40);
    if (h.bits <= 8) return size + 4 * palette_size();
    return size + (h.compression == bi_bitfields && size == 40 ? 12 : 0);
}

bool Dib::plain() const {
    if (!sane(h)) return false;
    if (h.compression == bi_rgb) return h.bits == 1 || h.bits == 4 || h.bits == 8 || h.bits == 16 || h.bits == 24 || h.bits == 32;
    return h.compression == bi_bitfields && (h.bits == 16 || h.bits == 32) && masks[0] && masks[1] && masks[2] &&
           !(masks[0] & masks[1]) && !(masks[0] & masks[2]) && !(masks[1] & masks[2]);
}

Picture Picture::load(const Dib& d, std::span<const Byte> bits) {
    const auto height = Long(rows(d.h));
    const auto stride = row_bytes(d.h.width, d.h.bits);
    Picture p;
    p.width = d.h.width;
    p.height = height;
    const auto count = std::size_t(p.width) * height;
    if (d.h.bits <= 8) {
        p.indices.resize(count);
        p.palette = d.colors;
    } else {
        p.pixels.resize(count);
    }
    const auto masks = channel_masks(d);
    const Channel red(masks[0]), green(masks[1]), blue(masks[2]);
    const bool direct = d.h.bits == 32 && masks == std::array<Dword, 3>{0xff0000, 0xff00, 0xff};
    for (Long y = 0; y < height; ++y) {
        const auto offset = stride * std::size_t(d.h.height < 0 ? y : height - 1 - y);
        if (offset + stride > bits.size()) continue;
        const auto* row = bits.data() + offset;
        auto* out = p.pixels.data() + (p.pixels.empty() ? 0 : std::size_t(y) * p.width);
        auto* index = p.indices.data() + (p.indices.empty() ? 0 : std::size_t(y) * p.width);
        for (Long x = 0; x < p.width; ++x) {
            switch (d.h.bits) {
            case 1: index[x] = row[x / 8] >> (7 - x % 8) & 1; break;
            case 4: index[x] = x & 1 ? row[x / 2] & 15 : row[x / 2] >> 4; break;
            case 8: index[x] = row[x]; break;
            case 16: {
                const Dword v = row[2 * x] | row[2 * x + 1] << 8;
                out[x] = red.get(v) << 16 | green.get(v) << 8 | blue.get(v);
                break;
            }
            case 24: out[x] = row[3 * x] | row[3 * x + 1] << 8 | row[3 * x + 2] << 16; break;
            case 32: {
                Dword v;
                std::memcpy(&v, row + 4 * x, 4);
                out[x] = direct ? v : red.get(v) << 16 | green.get(v) << 8 | blue.get(v);
                break;
            }
            }
        }
    }
    return p;
}

Byte nearest_color(std::span<const Dword> palette, Dword color) {
    unsigned best = 0;
    int distance = INT32_MAX;
    for (unsigned i = 0; i < palette.size() && distance; ++i) {
        const int r = int(palette[i] >> 16 & 255) - int(color >> 16 & 255), g = int(palette[i] >> 8 & 255) - int(color >> 8 & 255),
                  b = int(palette[i] & 255) - int(color & 255);
        if (const int d = r * r + g * g + b * b; d < distance) { distance = d; best = i; }
    }
    return Byte(best);
}

void Picture::store(const Dib& d, std::span<Byte> bits, Area from, Area to) const {
    const auto height = Long(rows(d.h));
    const auto stride = row_bytes(d.h.width, d.h.bits);
    const auto masks = channel_masks(d);
    const Channel red(masks[0]), green(masks[1]), blue(masks[2]);
    if (from.width <= 0 || from.height <= 0 || to.width <= 0 || to.height <= 0) return;
    std::unordered_map<Dword, Byte> matches;
    const auto match = [&](Dword color) {
        color &= 0xffffff;
        const auto [it, added] = matches.try_emplace(color);
        if (added) it->second = nearest_color(d.colors, color);
        return it->second;
    };
    std::vector<Long> columns(to.width);
    for (Long x = 0; x < to.width; ++x) columns[x] = from.x + Long(std::int64_t(x) * from.width / to.width);
    for (Long y = std::max(0, -to.y); y < to.height && to.y + y < height; ++y) {
        const auto sy = from.y + Long(std::int64_t(y) * from.height / to.height);
        if (sy < 0 || sy >= this->height) continue;
        const auto line = to.y + y;
        const auto offset = stride * std::size_t(d.h.height < 0 ? line : height - 1 - line);
        if (offset + stride > bits.size()) continue;
        auto* row = bits.data() + offset;
        for (Long i = std::max(0, -to.x); i < to.width && to.x + i < d.h.width; ++i) {
            const auto x = to.x + i, sx = columns[i];
            if (sx < 0 || sx >= width) continue;
            const auto source = std::size_t(sy) * width + sx;
            if (d.h.bits <= 8) {
                const Byte v = indexed() ? indices[source] : match(pixels[source]);
                if (d.h.bits == 8) row[x] = v;
                else if (d.h.bits == 4) row[x / 2] = x & 1 ? (row[x / 2] & 0xf0) | (v & 15) : (row[x / 2] & 15) | v << 4;
                else row[x / 8] = (row[x / 8] & ~(0x80 >> x % 8)) | (v & 1 ? 0x80 >> x % 8 : 0);
                continue;
            }
            const auto c = at(sx, sy);
            if (d.h.bits == 24) {
                row[3 * x] = Byte(c);
                row[3 * x + 1] = Byte(c >> 8);
                row[3 * x + 2] = Byte(c >> 16);
                continue;
            }
            const auto v = red.put(c >> 16 & 255) | green.put(c >> 8 & 255) | blue.put(c & 255);
            std::memcpy(row + d.h.bits / 8 * x, &v, d.h.bits / 8);
        }
    }
}

} // namespace transmute::win64::media
