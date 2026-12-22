#pragma once

#include "win64/gui/pictures.hpp"

namespace transmute::win64::controls {

// The Static class: text, icons, bitmaps, metafiles, frames and lines.
class Static final : public Control {
    enum : Word {
        left, center, right, icon, black_rect, gray_rect, white_rect, black_frame, gray_frame, white_frame,
        simple = 0xb, no_wrap, owner_draw, bitmap, metafile, etched_horizontal, etched_vertical, etched_frame,
        notifies = 0x100, centered = 0x200, real_size = 0x800, sunken = 0x1000
    };
    Picture picture;
    bool owned{};  // loaded for the resource named by the title

    static Word kind(Host& h) { return h.style() & 0x1f; }
    static bool shows(Word kind, Word type) {
        return kind == icon ? type == Picture::icon || type == Picture::cursor :
               kind == bitmap ? type == Picture::bitmap : kind == metafile && type == Picture::metafile;
    }

    void release(Host& h) {
        if (std::exchange(owned, false) && picture.type == Picture::bitmap) h.service("DeleteObject", {picture.handle});
    }

    Va set(Host& h, Word type, Va handle, bool loaded = false) {
        if (!shows(kind(h), type)) return 0;
        const bool replaced = std::exchange(owned, false);
        const Va old = std::exchange(picture, Picture{handle, type}).handle;
        owned = loaded;
        if (replaced && old != handle && loaded) h.service("DeleteObject", {old});
        if (handle && !(h.style() & (centered | 0x40))) { // SS_CENTERIMAGE, SS_REALSIZECONTROL
            const auto size = picture.size(h);
            if (size.width > 0 && size.height > 0 && (size.width != h.area().right || size.height != h.area().bottom))
                h.resize(size.width, size.height);
        }
        if (!h.gone()) h.invalidate();
        if (!h.gone()) h.update();
        return old;
    }

    // The title of an SS_ICON or SS_BITMAP control names a resource.
    void load(Host& h, Va title) {
        const Word type = kind(h);
        if ((type != icon && type != bitmap) || !title) return;
        if (title > 0xffff) {
            const auto first = h.c.memory.read<char16_t>(title);
            if (!first) return;
            if (first == 0xffff) title = h.c.memory.read<char16_t>(title + 2);
        }
        if (type == bitmap) {
            if (const Va handle = h.service("LoadBitmapW", {h.instance(), title})) set(h, Picture::bitmap, handle, true);
            return;
        }
        Word found = Picture::icon;
        Va handle = h.service("LoadIconW", {h.instance(), title});
        if (!handle) {
            handle = h.service("LoadCursorW", {h.instance(), title});
            found = Picture::cursor;
        }
        if (handle) set(h, found, handle);
    }

    void content(Host& h, Va dc) {
        const auto area = h.area();
        const Word style = h.style(), type = kind(h);
        const Va text_color = h.service("GetTextColor", {dc});
        if (type >= black_rect && type <= white_frame) {
            h.parent(0x138, dc, h.hwnd);
            const Va brush = h.service("GetSysColorBrush", {type % 3 == 1 ? 21u : type % 3 == 2 ? 16u : 20u}); // 3DDKSHADOW, SHADOW, HIGHLIGHT
            if (type <= white_rect) return fill(h, dc, area, brush);
            Scratch page(h.c.memory, sizeof area);
            h.c.memory.write(page.address, area);
            h.service("FrameRect", {dc, page.address, brush});
            return;
        }
        ground(h, dc, area, 0x138); // WM_CTLCOLORSTATIC
        if (h.gone()) return;
        switch (type) {
        case icon: case bitmap: {
            if (!picture.handle) return;
            const auto size = picture.size(h);
            if (style & centered) picture.draw(h, dc, (area.right - size.width) / 2, (area.bottom - size.height) / 2, size);
            else picture.draw(h, dc, 0, 0, size, style & 0x40 ? std::optional(Extent{area.right, area.bottom}) : std::nullopt);
            return;
        }
        case metafile: {
            if (!picture.handle) return;
            Scratch page(h.c.memory, sizeof area);
            h.c.memory.write(page.address, area);
            h.service("PlayEnhMetaFile", {dc, picture.handle, page.address});
            return;
        }
        case etched_frame: {
            Scratch page(h.c.memory, sizeof area);
            h.c.memory.write(page.address, area);
            h.service("DrawEdge", {dc, page.address, 6, 15}); // EDGE_ETCHED, BF_RECT
            return;
        }
        case etched_horizontal: case etched_vertical: return;
        case owner_draw:
            draw_item(h, {5, Word(h.id()), 0, 1, h.enabled() ? 0u : 4u, 0, h.hwnd, dc, area, 0}); // ODT_STATIC, ODA_DRAWENTIRE, ODS_DISABLED
            return;
        default: break;
        }
        if (!h.enabled() && h.service("GetTextColor", {dc}) == text_color)
            h.service("SetTextColor", {dc, h.service("GetSysColor", {17})}); // COLOR_GRAYTEXT
        const auto text = h.text(h.hwnd);
        if (text.empty()) return;
        Word format = 0x40; // DT_EXPANDTABS
        if (type == simple) format = 0x20;
        else if (type == no_wrap) {}
        else format |= 0x10 | (type == center ? 1 : type == right ? 2 : 0); // DT_WORDBREAK
        if (style & centered) format = (format & ~0x10u) | 0x24;            // DT_SINGLELINE | DT_VCENTER
        if (style & 0x80) format |= 0x800;                                  // SS_NOPREFIX
        if (style & 0x2000) format |= 0x2000;                               // SS_EDITCONTROL
        if (const Word ellipsis = style & 0xc000)
            format = (format & ~0x10u) | 0x20 | (ellipsis == 0x4000 ? 0x8000 : ellipsis == 0x8000 ? 0x4000 : 0x40000);
        write(h, dc, text, area, format);
    }

public:
    // Etched lines and sunken controls have a thin edge of their own.
    static Word edges(Word style) {
        const Word type = style & 0x1f;
        return type == etched_horizontal || type == etched_vertical || (style & sunken) ? 0x20000 : 0; // WS_EX_STATICEDGE
    }

    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto notify = [&](Word code) { if (h.style() & notifies) h.command(code); };
        switch (id) {
        case 0x01: { // WM_CREATE
            const Word type = kind(h);
            if (type == etched_horizontal || type == etched_vertical)
                h.resize(type == etched_vertical ? 0 : h.area().right, type == etched_horizontal ? 0 : h.area().bottom);
            if (l && !h.gone()) load(h, h.c.memory.read<Va>(l + 56)); // CREATESTRUCT.lpszName
            return 0;
        }
        case 0x02: release(h); return {}; // WM_DESTROY
        case 0x0a: // WM_ENABLE
            notify(w ? 2 : 3); // STN_ENABLE, STN_DISABLE
            if (!h.gone()) h.invalidate();
            return 0;
        case 0x0c: h.invalidate(); return {}; // WM_SETTEXT
        case 0x84: return h.style() & notifies ? 1 : Va(-1);              // WM_NCHITTEST
        case 0x87: return 0x100;                                          // WM_GETDLGCODE
        case 0x201: case 0xa1: notify(0); return 0;                       // STN_CLICKED
        case 0x203: case 0xa3: notify(1); return 0;                       // STN_DBLCLK
        case 0x170: return set(h, Picture::icon, w);                      // STM_SETICON
        case 0x171: return shows(kind(h), Picture::icon) ? picture.handle : 0; // STM_GETICON
        case 0x172: return set(h, Word(w), l);                            // STM_SETIMAGE
        case 0x173: return picture.handle && picture.type == Word(w) ? picture.handle : 0; // STM_GETIMAGE
        case 0x318: content(h, w); return 0;                              // WM_PRINTCLIENT
        default: return {};
        }
    }

    void draw(Host& h) override {
        const auto area = h.area();
        const auto dc = h.open_dc(&area); // the DC has a clipping region, which programs may look at
        content(h, dc);
        h.close_dc(dc);
        if (!h.gone()) h.canvas().present();
    }
};

} // namespace transmute::win64::controls
