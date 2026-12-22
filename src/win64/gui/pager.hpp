#pragma once

#include "win64/gui/control.hpp"

namespace transmute::win64::controls {

// SysPager: scrolls a child window that is larger than the control with a
// button at each end. PGM_* and PGN_* reference: Microsoft Learn.
class Pager : public Control {
    enum : Word { horizontal = 1, auto_scroll = 2 };
    enum : Word { invisible = 0, normal = 1, grayed = 2, depressed = 4, hot = 8 };
    Va child_{};
    int position_{}, border_{}, button_{12}, size_{};
    Color color_{0xf0f0f0};
    bool forward_{};
    int pressed_{-1};

    static int along(Host& h) { return h.style() & horizontal ? h.area().right : h.area().bottom; }
    bool needed(Host& h) const { return child_ && size_ > along(h); }
    int view(Host& h) const { return std::max(0, along(h) - 2 * (needed(h) ? button_ : 0)); }
    int limit(Host& h) const { return needed(h) ? std::max(0, size_ - view(h)) : 0; }
    Word state(Host& h, int which) const {
        if (!needed(h)) return invisible;
        if (which ? position_ >= limit(h) : position_ <= 0) return grayed;
        return pressed_ == which ? depressed : normal;
    }
    Rect button(Host& h, int which) const {
        const auto area = h.area();
        if (h.style() & horizontal)
            return which ? Rect{area.right - button_, 0, area.right, area.bottom} : Rect{0, 0, button_, area.bottom};
        return which ? Rect{0, area.bottom - button_, area.right, area.bottom} : Rect{0, 0, area.right, button_};
    }

    void measure(Host& h) {
        if (!child_) return;
        const auto area = h.area(), child = h.on_screen(child_);
        const bool wide = h.style() & horizontal;
        struct { Word flag; int width, height; } request{wide ? 1u : 2u, wide ? 0 : area.right, wide ? area.bottom : 0};
        (wide ? request.width : request.height) = wide ? child.right - child.left : child.bottom - child.top;
        h.notify(-902, &request, sizeof request); // PGN_CALCSIZE
        if (!h.gone()) size_ = wide ? request.width : request.height;
    }
    void lay(Host& h) {
        if (!child_ || h.gone()) return;
        position_ = std::clamp(position_, 0, limit(h));
        const auto area = h.area(), base = h.on_screen(h.hwnd);
        const int start = (needed(h) ? button_ : border_) - position_;
        Rect at = h.style() & horizontal ? Rect{start, border_, start + std::max(size_, view(h)), area.bottom - border_} :
                                           Rect{border_, start, area.right - border_, start + std::max(size_, view(h))};
        h.place(child_, {base.left + at.left, base.top + at.top, base.left + at.right, base.top + at.bottom});
        if (!h.gone()) h.invalidate();
    }
    void scroll(Host& h, int which) {
        const bool wide = h.style() & horizontal;
        struct { std::uint16_t keys, pad; Rect parent; int direction, x, y, amount; } request{
            std::uint16_t((h.held(0x10) ? 1 : 0) | (h.held(0x11) ? 2 : 0) | (h.held(0x12) ? 4 : 0)), 0, h.area(),
            wide ? (which ? 8 : 4) : (which ? 2 : 1), wide ? position_ : 0, wide ? 0 : position_, view(h)};
        h.notify(-901, &request, sizeof request); // PGN_SCROLL
        if (h.gone()) return;
        move(h, position_ + (which ? request.amount : -request.amount));
    }
    void move(Host& h, int to) {
        to = std::clamp(to, 0, limit(h));
        if (std::exchange(position_, to) != to) lay(h);
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        switch (id) {
        case 5: measure(h); lay(h); return 0;
        case 0x111: case 0x4e: return h.parent(id, w, l); // a pager is transparent for its child
        case 0x201: {
            for (int i = 0; i < 2; ++i)
                if (needed(h) && contains(button(h, i), l)) {
                    pressed_ = i;
                    h.capture(true);
                    if (!h.gone() && state(h, i) != grayed) scroll(h, i);
                    if (!h.gone()) { h.timer(1, 200); h.invalidate(); }
                    return 0;
                }
            return {};
        }
        case 0x113:
            if (w != 1) return {};
            if (pressed_ >= 0 && state(h, pressed_) != grayed) scroll(h, pressed_);
            return 0;
        case 0x202: case 0x215:
            if (std::exchange(pressed_, -1) < 0) return {};
            h.timer(1, 0);
            if (id == 0x202) h.capture(false);
            if (!h.gone()) h.invalidate();
            return 0;
        case 0x1401: // PGM_SETCHILD
            child_ = l;
            position_ = 0;
            if (child_) { h.adopt(child_); if (!h.gone()) { measure(h); lay(h); } }
            return 0;
        case 0x1402: measure(h); lay(h); return 0;
        case 0x1403: forward_ = w != 0; return 0;
        case 0x1404: h.invalidate(); return std::exchange(color_, Color(l));
        case 0x1405: return color_;
        case 0x1406: { const int old = std::exchange(border_, std::max(0, int(l))); lay(h); return old; }
        case 0x1407: return border_;
        case 0x1408: move(h, int(l)); return 0;
        case 0x1409: return position_;
        case 0x140a: { const int old = std::exchange(button_, std::max(12, int(l))); lay(h); return old; }
        case 0x140b: return button_;
        case 0x140c: return state(h, l ? 1 : 0);
        default: return {};
        }
    }
    void draw(Host& h) override {
        auto& canvas = h.canvas();
        canvas.fill(h.area(), color_);
        for (int i = 0; i < 2; ++i) {
            const auto look = state(h, i);
            if (look == invisible) continue;
            const auto r = button(h, i);
            const Color ink = look == grayed ? 0xa0a0a0 : 0x202020;
            canvas.fill(r, look == depressed ? 0xd0d0d0 : 0xe8e8e8);
            const int x = (r.left + r.right) / 2, y = (r.top + r.bottom) / 2;
            for (int j = 0; j < 4; ++j) {
                const int at = i ? 1 - j : j - 2;
                if (h.style() & horizontal) canvas.fill({x + at, y - j, x + at + 1, y + j + 1}, ink);
                else canvas.fill({x - j, y + at, x + j + 1, y + at + 1}, ink);
            }
        }
        canvas.present();
    }
};

} // namespace transmute::win64::controls
