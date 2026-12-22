#pragma once

#include "win64/gui/buttons.hpp"
#include "win64/gui/pictures.hpp"

namespace transmute::win64::buttons {

using controls::Host;
using controls::Picture;
using controls::Rect;
using controls::Extent;

// What a button shows besides its state: text, a picture or an image list,
// and the parts version 6 of the common controls adds.
struct Face {
    struct Images { Va list{}; Rect margin{}; Word align{}, pad{}; }; // BUTTON_IMAGELIST
    static_assert(sizeof(Images) == 32);
    struct Split { Word mask{}, pad{}; Va glyph{}; Word style{}; int width{}, height{}, pad2{}; }; // BUTTON_SPLITINFO
    static_assert(sizeof(Split) == 32);

    Picture picture;
    Images images;
    Rect margin{};
    Split split{0, 0, 0x36, 2, 0, 0}; // the arrow of Marlett; BCSS_STRETCH
    std::u16string note;
    bool noted{}; // an empty note is not the same as none
    bool dropped{};

    static bool is_split(Word style) { return kind(style) == 12 || kind(style) == 13; }
    static bool is_link(Word style) { return kind(style) >= 14; }
    // The width of the drop-down part: set by the program, or enough for the glyph.
    int split_width(Host& h) const {
        if (split.width > 0) return split.width;
        if (!(split.style & 8)) return int(h.service("GetSystemMetrics", {72})); // BCSS_IMAGE, SM_CYMENUCHECK
        const int border = 2 * int(h.service("GetSystemMetrics", {45})); // SM_CXEDGE
        return border + (split.glyph ? list_size(h, split.glyph).width : 0);
    }
    static bool pushes(Word style) { return !maximum(style) || (style & 0x1000); }

    // BCM_* messages and those that only change the looks.
    std::optional<Va> message(Host& h, Word id, Va w, Va l) {
        auto& memory = h.c.memory;
        const Word style = h.style();
        switch (id) {
        case 0x0a: case 0x0c: h.invalidate(); return {}; // WM_ENABLE, WM_SETTEXT
        case 0xf6: return picture.handle && picture.type == Word(w) ? picture.handle : 0; // BM_GETIMAGE
        case 0xf7: { // BM_SETIMAGE(type, handle)
            if (w > 1) return 0;
            const auto old = std::exchange(picture, Picture{l, Word(w)}).handle;
            h.invalidate();
            return old;
        }
        case 0x1601: { // BCM_GETIDEALSIZE
            if (!l) return 0;
            const auto wanted = memory.read<Extent>(l);
            memory.write(l, ideal(h, wanted.width));
            return 1;
        }
        case 0x1602: // BCM_SETIMAGELIST
            if (!l) return 0;
            images = memory.read<Images>(l);
            h.invalidate();
            return 1;
        case 0x1603: // BCM_GETIMAGELIST
            if (!l) return 0;
            memory.write(l, images);
            return 1;
        case 0x1604: // BCM_SETTEXTMARGIN
            if (!l) return 0;
            margin = memory.read<Rect>(l);
            h.invalidate();
            return 1;
        case 0x1605: // BCM_GETTEXTMARGIN
            if (!l) return 0;
            memory.write(l, margin);
            return 1;
        case 0x1606: // BCM_SETDROPDOWNSTATE
            dropped = Word(w) != 0;
            h.invalidate();
            return 1;
        case 0x1607: { // BCM_SETSPLITINFO
            if (!l) return 0;
            const auto info = memory.read<Split>(l);
            if (info.mask & 4) split.style = info.style; // BCSIF_STYLE
            if (info.mask & 3) { // BCSIF_GLYPH before BCSIF_IMAGE; the size follows the new one
                split.glyph = info.glyph;
                if (!(info.mask & 4)) split.style = info.mask & 1 ? split.style & ~8u : split.style | 8;
                split.width = split.height = 0;
            }
            if (info.mask & 8) { // BCSIF_SIZE
                split.width = std::max(info.width, 0);
                split.height = info.height;
            }
            h.invalidate();
            return 1;
        }
        case 0x1608: { // BCM_GETSPLITINFO
            if (!l) return 0;
            auto info = memory.read<Split>(l);
            if (info.mask & 3) info.glyph = split.glyph;
            if (info.mask & 4) info.style = split.style;
            if (info.mask & 8) { info.width = split_width(h); info.height = split.height; }
            memory.write(l, info);
            return 1;
        }
        case 0x1609: // BCM_SETNOTE
            if (!is_link(style)) { h.c.error(50); return 0; }
            note = l ? h.c.wide(l, 4096) : std::u16string{};
            noted = true;
            h.c.error(0);
            h.invalidate();
            return 1;
        case 0x160a: { // BCM_GETNOTE(characters in and out, buffer)
            if (!is_link(style)) { h.c.error(50); return 0; } // ERROR_NOT_SUPPORTED
            if (!w || !l || !noted) { h.c.error(87); return 0; }
            const Word room = memory.read<Word>(w);
            const auto n = room ? std::min<std::size_t>(note.size(), room - 1) : 0;
            if (room) {
                if (n) memory.write(l, note.data(), 2 * n);
                memory.write<char16_t>(l + 2 * n, 0);
            }
            if (room <= note.size()) {
                memory.write(w, Word(note.size() + 1));
                h.c.error(122); // ERROR_INSUFFICIENT_BUFFER
                return 0;
            }
            h.c.error(0);
            return 1;
        }
        case 0x160b: // BCM_GETNOTELENGTH
            if (!is_link(style)) { h.c.error(50); return 0; }
            return note.size();
        case 0x160c: return 1; // BCM_SETSHIELD: there is no elevation to show
        default: return {};
        }
    }

    // `dc` belongs to this window, or to WM_PRINTCLIENT.
    void paint(Host& h, const State& state, Va dc, bool own) {
        const auto area = h.area();
        const Word style = h.style(), type = kind(style);
        const bool enabled = h.enabled(), push = pushes(style);
        if (type == 11) { // BS_OWNERDRAW
            h.parent(0x135, dc, h.hwnd); // WM_CTLCOLORBTN
            if (h.gone()) return;
            controls::draw_item(h, {4, Word(h.id()), 0, 1, (state.pushed ? 1u : 0u) | (enabled ? 0u : 4u) | (h.focused() ? 16u : 0u), 0,
                                    h.hwnd, dc, area, 0}); // ODT_BUTTON, ODA_DRAWENTIRE, ODS_*
            return;
        }
        // NM_CUSTOMDRAW of version 6.
        controls::CustomDraw custom{};
        custom.dc = dc;
        custom.area = area;
        custom.state = (state.pushed ? 1u : 0u) | (enabled ? 0u : 4u) | (h.focused() ? 16u : 0u);
        auto tell = [&](Word stage) {
            if (type == group) return Va(0);
            custom.stage = stage;
            auto record = custom;
            return h.notify(-12, &record, sizeof record);
        };
        const auto before = tell(3); // CDDS_PREERASE
        if (h.gone() || (before & 4)) return; // CDRF_SKIPDEFAULT
        const Va plain = h.service("GetTextColor", {dc});
        controls::ground(h, dc, area, push && type != group ? 0x135 : 0x138); // WM_CTLCOLORBTN, WM_CTLCOLORSTATIC
        if (h.gone()) return;
        const auto text = h.text(h.hwnd);
        const int line = h.line_height();
        if (type == group) {
            Rect frame{0, text.empty() ? 0 : line / 2, area.right, area.bottom};
            edge(h, dc, frame, 6); // EDGE_ETCHED
        } else if (own) state.draw(h.canvas(), area, style, enabled);
        else {
            Rect box = push ? area : Rect{2, area.bottom / 2 - 6, 15, area.bottom / 2 + 7};
            const Word look = push ? 16u : is_radio(style) ? 4u : maximum(style) == 2 ? 8u : 0u;
            Scratch page(h.c.memory, sizeof box);
            h.c.memory.write(page.address, box);
            h.service("DrawFrameControl", {dc, page.address, 4, look | (state.check ? 0x400u : 0u) | (state.pushed ? 0x200u : 0u) |
                                                                   (enabled ? 0u : 0x100u)});
        }
        if (before & 0x40) tell(4); // CDRF_NOTIFYPOSTERASE, CDDS_POSTERASE
        if (h.gone()) return;
        const auto painting = tell(1); // CDDS_PREPAINT
        if (h.gone()) return;
        if (!(painting & 4)) {
            if (!enabled && h.service("GetTextColor", {dc}) == plain)
                h.service("SetTextColor", {dc, h.service("GetSysColor", {17})}); // COLOR_GRAYTEXT
            content(h, state, dc, text, line);
        }
        if (!h.gone() && ((before | painting) & 0x10)) tell(2); // CDRF_NOTIFYPOSTPAINT, CDDS_POSTPAINT
    }

private:
    static void edge(Host& h, Va dc, Rect r, Word look) {
        Scratch page(h.c.memory, sizeof r);
        h.c.memory.write(page.address, r);
        h.service("DrawEdge", {dc, page.address, look, 15});
    }

    static Extent list_size(Host& h, Va list) {
        Scratch page(h.c.memory, 8);
        if (!h.service("ImageList_GetIconSize", {list, page.address, page.address + 4})) return {};
        return h.c.memory.read<Extent>(page.address);
    }

    Extent picture_size(Host& h) const {
        if (!images.list || images.list == Va(-1)) return picture.size(h); // BCCL_NOGLYPH
        return list_size(h, images.list);
    }

    // BUTTON_IMAGELIST_ALIGN_LEFT, RIGHT, TOP, BOTTOM or CENTER. A single picture
    // stands above or below text centred across but not along.
    Word placement(Word style, bool list) const {
        if (list) return images.align;
        const Word along = style & 0xc00;
        return (style & 0x300) != 0x300 ? 0 : along == 0x400 ? 2 : along == 0x800 ? 3 : 0;
    }

    static Word text_format(Word style) {
        return (style & 0x2000 ? 0x10u : 0x20u) | 0x40u; // BS_MULTILINE: DT_WORDBREAK, else DT_SINGLELINE; DT_EXPANDTABS
    }

    void content(Host& h, const State& state, Va dc, const std::u16string& text, int line) {
        const Word style = h.style();
        const auto area = h.area();
        if (kind(style) == group) {
            if (text.empty()) return;
            const auto size = controls::write(h, dc, text, {0, 0, area.right, line}, 0x420);
            const int width = size.right, room = area.right - 16;
            const int x = (style & 0x300) == 0x300 ? 8 + std::max(0, room - width) / 2 :
                          (style & 0x300) == 0x200 ? 8 + std::max(0, room - width) : 8;
            controls::ground(h, dc, {x - 1, 0, std::min(x + width + 1, area.right - 7), line}, 0x138);
            if (!h.gone()) controls::write(h, dc, text, {x, 0, area.right - 8, line}, 0x20);
            return;
        }
        const bool push = pushes(style);
        Rect r = area;
        if (push) r = {3, 3, area.right - 3, area.bottom - 3};
        else if (style & 0x20) r.right -= 17; // BS_LEFTTEXT
        else r.left = 19;
        if (is_split(style) && push) {
            const int part = split_width(h);
            r.right -= part;
            const int x = area.right - part / 2 - 3, y = area.bottom / 2 - 1;
            const Va ink = h.service("GetSysColorBrush", {h.enabled() ? 18u : 17u});
            for (int i = 0; i < 3; ++i) controls::fill(h, dc, {x - 2 + i, y + i, x + 3 - i, y + i + 1}, ink);
        }
        r = {r.left + margin.left, r.top + margin.top, r.right - margin.right, r.bottom - margin.bottom};
        // BS_ICON and BS_BITMAP show the picture alone; otherwise it goes with the text.
        const auto image = picture_size(h);
        const bool list = images.list && images.list != Va(-1);
        const bool alone = image.width > 0 && !list && (style & 0xc0);
        const bool words = !text.empty() && !alone;
        const Word align = placement(style, list);
        const Rect room = list ? images.margin : Rect{};
        const int wide = image.width ? image.width + room.left + room.right : 0;
        const int high = image.width ? image.height + room.top + room.bottom : 0;
        const bool beside = align < 2, over = align == 4;
        Rect size{};
        const Word format = text_format(style);
        if (words) size = controls::write(h, dc, text, {0, 0, std::max(1, r.right - r.left - (beside ? wide : 0)), 0}, format | 0x400);
        const int width = over ? std::max(wide, size.right) : beside ? wide + size.right : std::max(wide, size.right);
        const int height = beside || over ? std::max(high, size.bottom) : high + size.bottom;
        const Word across = style & 0x300, along = style & 0xc00;
        int x = across == 0x100 ? r.left : across == 0x200 ? r.right - width :
                across == 0x300 || (push && !is_link(style)) ? (r.left + r.right - width) / 2 : r.left;
        int y = along == 0x400 ? r.top : along == 0x800 ? r.bottom - height : (r.top + r.bottom - height) / 2;
        if (is_link(style)) { x = r.left + 7; y = note.empty() ? y : r.top + 7; }
        else if (width > r.right - r.left) x = r.left;
        if (state.pushed && push) { ++x; ++y; }
        if (image.width) {
            const int left = beside ? x + (align == 1 ? size.right : 0) : x + (width - wide) / 2;
            const int top = beside || over ? y + (height - high) / 2 : align == 2 ? y : y + size.bottom;
            if (list) {
                const int count = int(h.service("ImageList_GetImageCount", {images.list}));
                // One image for all states, or PBS_NORMAL, HOT, PRESSED, DISABLED, DEFAULTED.
                const int index = count < 2 ? 0 : !h.enabled() ? 3 : state.pushed ? 2 : 0;
                h.service("ImageList_Draw", {images.list, Va(index < count ? index : 0), dc, Va(std::int64_t(left + room.left)),
                                             Va(std::int64_t(top + room.top)), 1}); // ILD_TRANSPARENT
            } else picture.draw(h, dc, left, top, image);
        }
        if (!words) return;
        const int left = beside && align == 0 ? x + wide : beside ? x : x + (width - size.right) / 2;
        const int top = beside || over ? y + (height - size.bottom) / 2 : align == 2 ? y + high : y;
        const auto mode = h.service("SetBkMode", {dc, 1}); // TRANSPARENT over the face
        controls::write(h, dc, text, {left, top, std::max(left + size.right, std::min(r.right, left + size.right)), top + size.bottom},
                        format | (across == 0x300 || (!across && push && !is_link(style)) ? 1u : across == 0x200 ? 2u : 0u));
        if (is_link(style) && !note.empty())
            controls::write(h, dc, note, {left, top + size.bottom + 2, r.right, r.bottom}, 0x10);
        h.service("SetBkMode", {dc, mode});
    }

    // The size that shows everything. With a width, text may use more lines;
    // a command link stays within it.
    Extent ideal(Host& h, int wanted) {
        const Word style = h.style(), type = kind(style);
        const auto text = h.text(h.hwnd);
        const auto image = picture_size(h);
        const bool list = images.list && images.list != Va(-1);
        const bool push = pushes(style), link = is_link(style);
        const auto area = h.area();
        if (!link && ((text.empty() && !image.width) || maximum(style) == 2 || type == group || type == 10 || type == 11))
            return {area.right, area.bottom};
        const Word align = placement(style, list);
        const int wide = image.width + (list ? images.margin.left + images.margin.right : 0);
        const int high = image.height + (list ? images.margin.top + images.margin.bottom : 0);
        Extent extra{margin.left + margin.right, margin.top + margin.bottom};
        if (link) { extra.width += 20; extra.height += 20; }
        else if (push) { extra.width += h.line_height() + 4; extra.height += 8; }
        else extra.width += 20;
        if (is_split(style)) extra.width += 2 * split_width(h) + 2;

        const int room = wanted - extra.width - (align < 2 ? wide : 0);
        const bool wrap = room > 0;
        const Word format = 0x400 | (wrap ? 0x50u : text_format(style)); // DT_CALCRECT, DT_WORDBREAK | DT_EXPANDTABS
        const auto dc = h.open_dc();
        Extent result{0, link && text.empty() ? h.line_height() : 0};
        if (!text.empty()) {
            const auto r = controls::write(h, dc, text, {0, 0, wrap ? room : 32767, 0}, format);
            result = {r.right, r.bottom};
        }
        if (link && !note.empty()) {
            const auto r = controls::write(h, dc, note, {0, 0, wrap ? room : 32767, 0}, wrap ? 0x410 : 0x420);
            result = {std::max(result.width, r.right), result.height + r.bottom + 2};
        }
        h.close_dc(dc);
        if (image.width > 0) result = align < 2 ? Extent{result.width + wide, std::max(result.height, high)} :
                                  align == 4 ? Extent{std::max(result.width, wide), std::max(result.height, high)} :
                                               Extent{std::max(result.width, wide), result.height + high};
        result.width += extra.width;
        result.height += extra.height;
        if (link) result.width = std::min(result.width, std::max(wanted, 0));
        else if (!push) result.height = std::max(result.height, 15);
        return result;
    }
};

} // namespace transmute::win64::buttons
