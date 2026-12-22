#pragma once

#include "win64/gui/control.hpp"
#include "win64/gui/scratch.hpp"

namespace transmute::win64::controls {

// DRAWITEMSTRUCT, for WM_DRAWITEM.
struct DrawItem {
    Word type{}, id{}, item{}, action{}, state{}, pad{};
    Va hwnd{}, dc{};
    Rect area{};
    Va data{};
};
static_assert(sizeof(DrawItem) == 64);

struct Extent { int width{}, height{}; };

// A bitmap or icon that a program gave to a control. The program owns it.
struct Picture {
    enum : Word { bitmap = 0, icon = 1, cursor = 2, metafile = 3 }; // IMAGE_*
    Va handle{};
    Word type{};

    Extent size(Host& h) const {
        if (!handle || type == metafile) return {};
        Scratch page(h.c.memory, 64);
        const Va info = page.address, shape = page.address + 32;
        // BITMAP { type, width, height, ... }; ICONINFO { icon, x, y, mask, color }.
        auto measure = [&](Va object) {
            return h.service("GetObjectW", {object, 32, shape}) ?
                Extent{h.c.memory.read<int>(shape + 4), h.c.memory.read<int>(shape + 8)} : Extent{};
        };
        if (type == bitmap) return measure(handle);
        if (!h.service("GetIconInfo", {handle, info})) return {};
        const Va mask = h.c.memory.read<Va>(info + 16), color = h.c.memory.read<Va>(info + 24);
        auto result = measure(color ? color : mask);
        if (!color) result.height /= 2; // both masks, one above the other
        if (mask) h.service("DeleteObject", {mask});
        if (color) h.service("DeleteObject", {color});
        return result;
    }

    // `stretch` gives the picture another size than its own.
    void draw(Host& h, Va dc, int x, int y, Extent own, std::optional<Extent> stretch = {}) const {
        auto at = [](int v) { return Va(std::int64_t(v)); };
        const Extent to = stretch.value_or(own);
        if (type == icon || type == cursor) {
            h.service("DrawIconEx", {dc, at(x), at(y), handle, at(to.width), at(to.height), 0, 0, 3});
            return;
        }
        if (type != bitmap) return;
        const auto source = h.service("CreateCompatibleDC", {dc});
        const Va blended = premultiplied(h, source);
        const auto old = h.service("SelectObject", {source, blended ? blended : handle});
        if (blended)
            h.service("AlphaBlend", {dc, at(x), at(y), at(to.width), at(to.height), source, 0, 0, at(own.width), at(own.height),
                                     0x01ff0000}); // AC_SRC_OVER, 255, AC_SRC_ALPHA
        else
            h.service("StretchBlt", {dc, at(x), at(y), at(to.width), at(to.height), source, 0, 0, at(own.width), at(own.height),
                                     0x00cc0020});
        h.service("SelectObject", {source, old});
        h.service("DeleteDC", {source});
        if (blended) h.service("DeleteObject", {blended});
    }

private:
    // Version 6 of the controls blends a 32-bit DIB section that has alpha.
    // Its colours are plain; AlphaBlend wants them multiplied by the alpha.
    Va premultiplied(Host& h, Va dc) const {
        struct Bitmap { int type, width, height, stride; std::uint16_t planes, depth; Word pad; Va bits; };
        struct Header { Word size; int width, height; std::uint16_t planes, depth; Word rest[6]; };
        static_assert(sizeof(Bitmap) == 32 && sizeof(Header) == 40);
        Scratch page(h.c.memory, 64);
        if (!h.service("GetObjectW", {handle, 32, page.address})) return 0;
        const auto info = h.c.memory.read<Bitmap>(page.address);
        if (info.depth != 32 || !info.bits || info.height <= 0 || info.stride != info.width * 4 ||
            std::int64_t(info.height) * info.stride > 64 << 20) return 0;
        std::vector<Word> pixels(std::size_t(info.height) * std::size_t(info.width));
        h.c.memory.read(info.bits, pixels.data(), pixels.size() * 4);
        if (std::ranges::none_of(pixels, [](Word p) { return p >> 24; })) return 0;
        for (auto& p : pixels) {
            const Word alpha = p >> 24;
            auto part = [&](unsigned shift) { return ((p >> shift & 255) * alpha + 127) / 255 << shift; };
            p = alpha << 24 | part(16) | part(8) | part(0);
        }
        // The bits of a DIB section are in the order they have in memory,
        // whichever way up it is: the copy is a bottom-up one like most.
        h.c.memory.write(page.address, Header{40, info.width, info.height, 1, 32, {}});
        const Va copy = h.service("CreateDIBSection", {dc, page.address, 0, page.address + 48, 0, 0});
        if (copy) h.c.memory.write(h.c.memory.read<Va>(page.address + 48), pixels.data(), pixels.size() * 4);
        return copy;
    }
};

inline void fill(Host& h, Va dc, Rect area, Va brush) {
    Scratch page(h.c.memory, sizeof area);
    h.c.memory.write(page.address, area);
    h.service("FillRect", {dc, page.address, brush});
}

// Asks the parent for the colours of a control and fills the background.
inline void ground(Host& h, Va dc, Rect area, Word message) {
    h.service("SetBkColor", {dc, h.service("GetSysColor", {15})}); // COLOR_BTNFACE
    Va brush = h.parent(message, dc, h.hwnd);
    if (h.gone()) return;
    if (!brush) brush = 16; // COLOR_BTNFACE + 1
    fill(h, dc, area, brush);
}

// DrawText. With DT_CALCRECT (0x400) returns the rectangle the text needs.
inline Rect write(Host& h, Va dc, std::u16string_view text, Rect area, Word format) {
    const std::u16string copy(text);
    Scratch page(h.c.memory, sizeof area + 2 * (copy.size() + 1));
    h.c.memory.write(page.address, area);
    h.c.memory.write(page.address + sizeof area, copy.c_str(), 2 * (copy.size() + 1));
    h.service("DrawTextW", {dc, page.address + sizeof area, copy.size(), page.address, format});
    return h.c.memory.read<Rect>(page.address);
}

inline Va draw_item(Host& h, const DrawItem& item) {
    Scratch page(h.c.memory, sizeof item);
    h.c.memory.write(page.address, item);
    return h.parent(0x2b, item.id, page.address); // WM_DRAWITEM
}

} // namespace transmute::win64::controls
