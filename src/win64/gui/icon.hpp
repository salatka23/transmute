#pragma once

#include "win64/gui/offscreen.hpp"
#include "win64/memory.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace transmute::win64::gdi::icon {

// RT_GROUP_ICON entries are packed 14-byte records. The trailing WORD
// references a distinct RT_ICON entry, not an offset in the group resource.
struct Entry {
    int width{}, height{};
    unsigned depth{}, bytes{}, id{};
};

inline std::optional<Entry> choose(Memory& memory, Va data, Va length, int width, int height,
                                   bool scale_down = false) {
    auto u16 = [&](Va at) { return memory.read<std::uint16_t>(at); };
    if (length < 6 || u16(data) || u16(data + 2) != 1) return {};
    auto count = u16(data + 4);
    if (!count || count > 1024 || 6 + 14u * count > length) return {};
    int best = std::numeric_limits<int>::max();
    Entry selected;
    for (unsigned i = 0; i < count; ++i) {
        const auto p = data + 6 + 14 * i;
        int w = memory.read<std::uint8_t>(p);
        int h = memory.read<std::uint8_t>(p + 1);
        w = w ? w : 256;
        h = h ? h : 256;
        const auto bits = u16(p + 6);
        if (!width && !height) { width = w; height = h; }
        // LoadIconWithScaleDown prefers any sufficiently large image over
        // upscaling one that happens to be nearer the requested dimensions.
        const int distance = std::abs(w - width) + std::abs(h - height) +
                             (scale_down && (w < width || h < height) ? 20000 : 0);
        if (distance < best || (distance == best && bits > selected.depth)) {
            best = distance;
            selected = {w, h, bits, memory.read<std::uint32_t>(p + 8), u16(p + 12)};
        }
    }
    return selected;
}

// A PNG RT_ICON has no doubled height or separate mask. Bound dimensions,
// check framing and CRCs, and keep only the image chunks before calling
// ImageIO. No metadata, color profile or path is needed for a guest icon.
inline std::vector<offscreen::Color> png(Memory& m, Va data, Va size, Entry entry) {
    if (size < 57 || size > (4u << 20)) return {};
    std::vector<std::uint8_t> bytes(size);
    m.read(data, bytes.data(), bytes.size());
    auto be = [&](std::size_t i) {
        return (unsigned(bytes[i]) << 24) | (bytes[i+1] << 16) | (bytes[i+2] << 8) | bytes[i+3];
    };
    if (be(0) != 0x89504e47 || be(4) != 0x0d0a1a0a || be(8) != 13 || be(12) != 0x49484452 ||
        be(16) != unsigned(entry.width) || be(20) != unsigned(entry.height)) return {};
    static constexpr auto table = [] {
        std::array<unsigned, 256> result{};
        for (auto i = 0u; i < result.size(); ++i) {
            auto value = i;
            for (int j = 0; j < 8; ++j) value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0);
            result[i] = value;
        }
        return result;
    }();
    std::size_t kept = 8;
    bool image{}, end{};
    for (std::size_t pos = 8; pos < size;) {
        if (size - pos < 12 || end) return {};
        const auto length = be(pos);
        if (length > size - pos - 12) return {};
        const auto type = be(pos + 4);
        const auto limit = pos + 8 + length;
        auto crc = ~0u;
        for (auto i = pos + 4; i < limit; ++i) crc = table[(crc ^ bytes[i]) & 255] ^ (crc >> 8);
        if (~crc != be(limit)) return {};
        if (type == 0x49484452 && pos != 8) return {}; // IHDR
        if (type == 0x49444154 && length) image = true; // IDAT
        if (type == 0x49454e44) { // IEND
            if (length || !image) return {};
            end = true;
        }
        if (!(type & 0x20000000) || type == 0x74524e53) { // critical chunks and tRNS
            std::memmove(bytes.data() + kept, bytes.data() + pos, length + 12);
            kept += length + 12;
        }
        pos = limit + 4;
    }
    if (!end) return {};
    bytes.resize(kept);
    offscreen::Surface surface(entry.width, entry.height, nullptr, 0, 0, true);
    std::vector<offscreen::Color> output(entry.width * entry.height);
    std::vector<std::uint8_t> rgba(output.size() * 4);
    if (!surface.load_bitmap(bytes, rgba)) return {};
    for (std::size_t i = 0; i < output.size(); ++i) {
        auto pixel = rgba.data() + i * 4;
        const unsigned a = pixel[3];
        if (!a) { output[i] = 0xffffffff; continue; }
        auto straight = [&](unsigned channel) { return std::min(255u, (channel * 255 + a / 2) / a); };
        output[i] = straight(pixel[0]) | (straight(pixel[1]) << 8) | (straight(pixel[2]) << 16) |
                    ((a == 255 ? 0u : a) << 24);
    }
    return output;
}

// Win32's bitmap icon encodes the XOR plane followed by a one-bit AND mask.
// The header's doubled height includes both planes. An alpha-bearing BGRA
// image takes precedence over its legacy mask. COLORREF's high byte is free
// for partial opacity; 0xffffffff is reserved for transparent pixels.
// CreateIconFromResource also accepts a 32-bit image whose AND mask is
// omitted (alpha_only): its alpha channel alone defines transparency.
inline std::vector<offscreen::Color> decode(Memory& m, Va data, Va size, Entry entry,
                                            bool alpha_only = false) {
    const auto w = entry.width, h = entry.height;
    if (size < 40 || entry.bytes != size || w < 1 || h < 1 || w > 256 || h > 256) return {};
    if (m.read<unsigned>(data) == 0x474e5089) return png(m, data, size, entry);
    if (m.read<unsigned>(data) != 40 ||
        m.read<int>(data + 4) != w || m.read<int>(data + 8) != h * 2 ||
        m.read<std::uint16_t>(data + 12) != 1 || m.read<unsigned>(data + 16) != 0) return {};
    const auto depth = m.read<std::uint16_t>(data + 14);
    if (depth != 1 && depth != 4 && depth != 8 && depth != 24 && depth != 32) return {};
    auto palette = m.read<unsigned>(data + 32);
    if (!palette && depth <= 8) palette = 1u << depth;
    if (palette > (depth <= 8 ? (1u << depth) : 256u)) return {};
    const auto pitch = (w * depth + 31) / 32 * 4;
    const auto mask_pitch = (w + 31) / 32 * 4;
    const auto color_start = 40 + palette * 4;
    const auto mask_start = color_start + pitch * h;
    const auto end = mask_start + mask_pitch * h;
    const bool masked = end <= size;
    if (!masked && !(alpha_only && depth == 32 && mask_start <= size)) return {};
    std::vector<std::uint8_t> bytes(end);
    m.read(data, bytes.data(), masked ? end : mask_start);
    bool alpha{};
    if (depth == 32)
        for (auto i = color_start + 3; i < mask_start; i += 4) alpha |= bytes[i] != 0;
    std::vector<offscreen::Color> output(w * h);
    for (int y = 0; y < h; ++y) {
        auto row = bytes.data() + color_start + (h - y - 1) * pitch;
        auto mask = bytes.data() + mask_start + (h - y - 1) * mask_pitch;
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* bgr;
            if (depth <= 8) {
                unsigned shift = 8 - depth - (x * depth) % 8;
                unsigned index = (row[(x * depth) / 8] >> shift) & ((1u << depth) - 1);
                if (index >= palette) return {};
                bgr = bytes.data() + 40 + 4 * index;
            } else bgr = row + x * (depth / 8);
            unsigned a = alpha ? bgr[3] : (mask[x / 8] & (0x80 >> (x % 8))) ? 0 : 255;
            auto color = bgr[2] | (bgr[1] << 8) | (bgr[0] << 16);
            output[y * w + x] = a ? (color | ((a == 255 ? 0u : a) << 24)) : 0xffffffff;
        }
    }
    return output;
}

} // namespace transmute::win64::gdi::icon
