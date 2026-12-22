#include "win64/gui/dib.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace transmute::win64::gdi::dib {

const std::array<Color, 20> system_colors{
    0x000000, 0x000080, 0x008000, 0x008080, 0x800000, 0x800080, 0x808000, 0xc0c0c0, 0xc0dcc0, 0xf0caa6,
    0xf0fbff, 0xa4a0a0, 0x808080, 0x0000ff, 0x00ff00, 0x00ffff, 0xff0000, 0xff00ff, 0xffff00, 0xffffff};

std::array<Word, 3> default_masks(int depth) {
    if (depth == 16) return {0x7c00, 0x3e0, 0x1f};
    if (depth >= 24) return {0xff0000, 0xff00, 0xff};
    return {};
}

std::vector<Color> default_table(int depth) {
    if (depth == 1) return {0, white};
    if (depth == 4) {
        std::vector<Color> table;
        for (int i = 0; i < 16; ++i) {
            const int at = i < 7 ? i : i == 7 ? 12 : i == 8 ? 7 : i + 4;
            table.push_back(system_colors[std::size_t(at)]);
        }
        return table;
    }
    if (depth != 8) return {};
    std::vector<Color> table;
    for (Word i = 0; i < 256; ++i)
        table.push_back(i < 10 ? system_colors[i] : i >= 246 ? system_colors[i - 236]
                               : (i & 7) << 5 | (i & 0x38) << 10 | (i & 0xc0) << 16);
    return table;
}

Header read_header(Memory& memory, Va info) {
    const auto size = memory.read<Word>(info);
    if (size != 12) return memory.read<Header>(info);
    Header h;
    h.size = 12;
    h.width = memory.read<std::uint16_t>(info + 4);
    h.height = memory.read<std::uint16_t>(info + 6);
    h.planes = memory.read<std::uint16_t>(info + 8);
    h.depth = memory.read<std::uint16_t>(info + 10);
    return h;
}

Va table_address(const Header& h, Va info) {
    return info + h.size + (h.size == 40 && h.compression == bitfields ? 12 : 0);
}

Word table_entries(const Header& h) {
    if (h.depth > 8) return 0;
    const Word all = 1u << h.depth;
    return h.colors && h.size != 12 ? std::min(h.colors, all) : all;
}

std::optional<Layout> parse(Memory& memory, Va info, const Use& use) {
    const auto h = read_header(memory, info);
    if (h.size != 12 && h.size < 40) return std::nullopt;
    Layout out;
    if (h.width <= 0 || !h.height || h.height == std::numeric_limits<int>::min()) return std::nullopt;
    out.width = h.width;
    out.top_down = h.height < 0;
    out.height = out.top_down ? -h.height : h.height;
    out.depth = h.depth;
    out.compression = h.compression;
    out.length = h.length;
    if (!h.planes && !(use.encoded && ((h.depth == 4 && h.compression == rle4) || (h.depth == 8 && h.compression == rle8))))
        return std::nullopt;
    if (use.usage > (use.indices && h.depth == 1 ? 2u : 1u)) return std::nullopt;
    switch (h.depth) {
    case 1: if (h.compression != rgb) return std::nullopt; break;
    case 4: if (h.compression != rgb && !(use.encoded && h.compression == rle4)) return std::nullopt; break;
    case 8: if (h.compression != rgb && !(use.encoded && h.compression == rle8)) return std::nullopt; break;
    case 24: if (h.compression != rgb) return std::nullopt; break;
    case 16: case 32: if (h.compression != rgb && h.compression != bitfields) return std::nullopt; break;
    default: return std::nullopt;
    }
    if (out.encoded() && (out.top_down || !h.length)) return std::nullopt;
    if (out.stride() > std::numeric_limits<int>::max() || out.size() > max_bytes) return std::nullopt;
    out.masks = default_masks(h.depth);
    if (h.compression == bitfields) {
        out.masks = memory.read<std::array<Word, 3>>(info + 40);
        if (!use.lax && (!out.masks[0] || !out.masks[1] || !out.masks[2])) return std::nullopt;
    }
    if (h.depth > 8) return out;
    const auto at = table_address(h, info);
    const auto count = table_entries(h);
    out.table.assign(std::size_t(1) << h.depth, 0);
    if (use.usage == 2) {
        out.table = default_table(1);
    } else if (use.usage == 1) {
        std::vector<std::uint16_t> indices(count);
        memory.read(at, indices.data(), count * 2);
        for (Word i = 0; i < count && !use.palette.empty(); ++i)
            out.table[i] = use.palette[indices[i] % use.palette.size()] & white;
    } else if (h.size == 12) {
        std::vector<Byte> triples(count * 3);
        memory.read(at, triples.data(), triples.size());
        for (Word i = 0; i < count; ++i)
            out.table[i] = triples[i*3+2] | Word(triples[i*3+1]) << 8 | Word(triples[i*3]) << 16;
    } else {
        std::vector<Word> quads(count);
        memory.read(at, quads.data(), count * 4);
        for (Word i = 0; i < count; ++i) out.table[i] = swapped(quads[i]) & white;
    }
    return out;
}

namespace {
struct Field {
    Word mask{};
    int shift{}, bits{};
    explicit Field(Word m) : mask(m) {
        if (!m) return;
        shift = std::countr_zero(m);
        bits = std::min(32 - shift - std::countl_zero(m), 32);
    }
    // Repeat the significant bits downwards to fill a byte.
    Word expand(Word pixel) const {
        if (!mask) return 0;
        const Word value = (pixel & mask) >> shift;
        if (bits >= 8) return value >> (bits - 8) & 255;
        Word out = value << (8 - bits);
        for (int n = bits; n < 8; n *= 2) out |= out >> n;
        return out & 255;
    }
    Word pack(Word byte) const {
        if (!mask) return 0;
        const Word value = bits >= 8 ? byte << (bits - 8) : byte >> (8 - bits);
        return value << shift & mask;
    }
};
}

void decode(const Layout& layout, const Byte* bytes, std::span<Color> row, int first) {
    const int depth = layout.depth;
    if (depth <= 8) {
        const unsigned mask = (1u << depth) - 1;
        for (std::size_t i = 0; i < row.size(); ++i) {
            const std::size_t bit = (std::size_t(first) + i) * std::size_t(depth);
            const unsigned index = (bytes[bit / 8] >> (8 - unsigned(depth) - bit % 8)) & mask;
            row[i] = index < layout.table.size() ? layout.table[index] : 0;
        }
    } else if (depth == 24) {
        const Byte* p = bytes + std::size_t(first) * 3;
        for (auto& color : row) {
            color = p[2] | Word(p[1]) << 8 | Word(p[0]) << 16;
            p += 3;
        }
    } else if (layout.native()) {
        std::memcpy(row.data(), bytes + std::size_t(first) * 4, row.size_bytes());
        for (auto& color : row) color = swapped(color);
    } else {
        const Field red(layout.masks[0]), green(layout.masks[1]), blue(layout.masks[2]);
        const std::size_t size = std::size_t(depth) / 8;
        const Byte* p = bytes + std::size_t(first) * size;
        for (auto& color : row) {
            Word pixel{};
            std::memcpy(&pixel, p, size);
            color = red.expand(pixel) | green.expand(pixel) << 8 | blue.expand(pixel) << 16;
            p += size;
        }
    }
}

Byte Nearest::operator()(std::span<const Color> table, Color color) {
    color &= white;
    if (auto it = known_.find(color); it != known_.end()) return it->second;
    Byte best = 0;
    int distance = std::numeric_limits<int>::max();
    for (std::size_t i = 0; i < table.size(); ++i) {
        int sum = 0;
        for (int shift : {0, 8, 16}) {
            const int delta = int((table[i] >> shift) & 255) - int((color >> shift) & 255);
            sum += delta * delta;
        }
        if (sum < distance) { distance = sum; best = Byte(i); }
    }
    if (known_.size() > 65536) known_.clear();
    known_.emplace(color, best);
    return best;
}

void encode(const Layout& layout, Byte* bytes, std::span<const Color> row, Nearest& nearest, int first) {
    const int depth = layout.depth;
    if (depth <= 8) {
        const unsigned mask = (1u << depth) - 1;
        Color last = ~0u;
        unsigned index = 0;
        for (std::size_t i = 0; i < row.size(); ++i) {
            const auto color = row[i] & white;
            if (color != last) { index = nearest(layout.table, color); last = color; }
            const std::size_t bit = (std::size_t(first) + i) * std::size_t(depth);
            const unsigned shift = 8 - unsigned(depth) - bit % 8;
            bytes[bit / 8] = Byte((bytes[bit / 8] & ~(mask << shift)) | (index & mask) << shift);
        }
    } else if (depth == 24) {
        Byte* p = bytes + std::size_t(first) * 3;
        for (auto color : row) {
            p[0] = Byte(color >> 16); p[1] = Byte(color >> 8); p[2] = Byte(color);
            p += 3;
        }
    } else if (layout.native()) {
        Byte* p = bytes + std::size_t(first) * 4;
        for (auto color : row) {
            color = swapped(color);
            std::memcpy(p, &color, 4);
            p += 4;
        }
    } else {
        const Field red(layout.masks[0]), green(layout.masks[1]), blue(layout.masks[2]);
        const std::size_t size = std::size_t(depth) / 8;
        Byte* p = bytes + std::size_t(first) * size;
        for (auto color : row) {
            const Word pixel = red.pack(color & 255) | green.pack(color >> 8 & 255) | blue.pack(color >> 16 & 255);
            std::memcpy(p, &pixel, size);
            p += size;
        }
    }
}

Color representable(const Layout& layout, Color color, Nearest& nearest) {
    if (layout.depth >= 24 && layout.compression != bitfields) return color & white;
    std::array<Byte, 4> pixel{};
    std::array<Color, 1> one{color};
    encode(layout, pixel.data(), one, nearest);
    decode(layout, pixel.data(), one);
    return one[0] & white;
}

void expand(const Layout& layout, std::span<const Byte> bytes,
            const std::function<void(int, int, Byte)>& pixel) {
    const bool nibbles = layout.compression == rle4;
    std::size_t at = 0;
    int x = 0, y = 0;
    auto put = [&](Byte index) {
        if (x < layout.width && y < layout.height) pixel(x, y, index);
        ++x;
    };
    while (at + 1 < bytes.size() && y < layout.height) {
        const Byte count = bytes[at], value = bytes[at + 1];
        at += 2;
        if (count) {
            for (int i = 0; i < count; ++i) put(!nibbles ? value : i % 2 ? value & 15 : value >> 4);
            continue;
        }
        if (value == 0) { x = 0; ++y; }
        else if (value == 1) return;
        else if (value == 2) {
            if (at + 1 >= bytes.size()) return;
            x += bytes[at];
            y += bytes[at + 1];
            at += 2;
        } else {
            const std::size_t length = nibbles ? (std::size_t(value) + 1) / 2 : value;
            for (int i = 0; i < value; ++i) {
                const std::size_t from = at + std::size_t(nibbles ? i / 2 : i);
                if (from >= bytes.size()) return;
                put(!nibbles ? bytes[from] : i % 2 ? bytes[from] & 15 : bytes[from] >> 4);
            }
            at += (length + 1) & ~std::size_t(1);
        }
    }
}

} // namespace transmute::win64::gdi::dib
