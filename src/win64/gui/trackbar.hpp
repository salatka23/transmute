#pragma once

#include "win64/gui/control.hpp"

namespace transmute::win64::controls {

// The trackbar (msctls_trackbar32), after the Microsoft Learn TBM_* and
// TBS_* reference. "Along" is the direction in which the thumb moves.
class Trackbar : public Control {
    enum : Word {
        auto_ticks = 1, vertical = 2, ticks_before = 4, ticks_both = 8, no_ticks = 0x10,
        selection = 0x20, fixed_length = 0x40, no_thumb = 0x80, tooltips = 0x100, down_is_left = 0x400
    };
    enum { line_up, line_down, page_up, page_down, thumb_position, thumb_track, top, bottom, end_track };
    static constexpr int default_length = 20;

    int low_{}, high_{100}, position_{}, first_{}, last_{}, line_{1}, page_{-1}, length_{default_length}, step_{1};
    bool automatic_length_{true};
    std::vector<int> ticks_;
    Rect thumb_{};             // where the thumb was last drawn
    bool dragging_{}, unicode_{};
    int grab_{};
    int paging_{-1};
    Word tip_side_{};
    std::array<Va, 2> buddies_{};
    Va tips_{};

    static bool upright(Host& h) { return h.style() & vertical; }
    static Rect turned(Rect r) { return {r.top, r.left, r.bottom, r.right}; }
    static int extent(Host& h) { return upright(h) ? h.area().bottom : h.area().right; }
    static int breadth(Host& h) { return upright(h) ? h.area().right : h.area().bottom; }
    int thickness() const { return std::max(3, length_ / 2) | 1; }
    int page() const { return page_ == -1 ? (high_ - low_) / 5 : page_; }

    // Everything below is laid out for a horizontal trackbar.
    int across(Host& h) const { // the near edge of the thumb
        const auto style = h.style();
        if (style & ticks_both) return std::max(0, (breadth(h) - length_) / 2);
        return style & ticks_before ? 10 : 2;
    }
    Rect channel(Host& h) const {
        const int middle = across(h) + length_ / 2, half = (h.style() & selection) ? 4 : 2;
        constexpr int margin = 8;
        return {margin, middle - half, std::max(margin, extent(h) - margin), middle + half};
    }
    int place(Host& h, int value) const {
        const auto track = channel(h);
        const int room = std::max(0, track.right - track.left - thickness());
        const auto span = std::int64_t(high_) - low_;
        const int offset = span > 0 ? int((std::int64_t(value) - low_) * room / span) : 0;
        return track.left + thickness() / 2 + offset;
    }
    int value_at(Host& h, int along) const {
        const auto track = channel(h);
        const int room = track.right - track.left - thickness();
        const auto span = std::int64_t(high_) - low_;
        if (room <= 0 || span <= 0) return low_;
        const auto offset = std::int64_t(along - track.left - thickness() / 2);
        return int(std::clamp<std::int64_t>(low_ + (offset * span + (offset < 0 ? -room : room) / 2) / room, low_, high_));
    }
    void lay_thumb(Host& h) {
        const int at = place(h, position_) - thickness() / 2, side = across(h);
        thumb_ = {at, side, at + thickness(), side + length_};
        if (upright(h)) thumb_ = turned(thumb_);
    }

    bool move(std::int64_t value) {
        const auto old = position_;
        position_ = int(std::max<std::int64_t>(std::min<std::int64_t>(value, high_), low_));
        return position_ != old;
    }
    void redraw(Host& h) { lay_thumb(h); h.invalidate(); h.update(); }
    void bounds(Host& h, int low, int high, bool draw) {
        const bool changed = low != low_ || high != high_;
        low_ = low;
        high_ = high;
        move(position_);
        first_ = std::max(first_, low_);
        last_ = std::min(last_, high_);
        if (changed && (h.style() & auto_ticks)) make_ticks();
        if (draw) redraw(h);
    }
    void make_ticks() {
        ticks_.clear();
        if (step_ <= 0) return;
        for (std::int64_t at = std::int64_t(low_) + step_; at < high_ && ticks_.size() < 100000; at += step_)
            ticks_.push_back(int(at));
    }
    void scroll(Host& h, Word code) {
        const Va value = code == thumb_position || code == thumb_track ? Va(std::uint16_t(position_)) << 16 : 0;
        h.parent(upright(h) ? 0x115 : 0x114, code | value, h.hwnd);
    }
    void step(Host& h, Word code) {
        std::int64_t to = position_;
        switch (code) {
        case line_up: to -= line_; break;
        case line_down: to += line_; break;
        case page_up: to -= std::max(1, page()); break;
        case page_down: to += std::max(1, page()); break;
        case top: to = low_; break;
        case bottom: to = high_; break;
        }
        if (move(to)) redraw(h);
        scroll(h, code);
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        const int value = int(l);
        switch (id) {
        case 1: // WM_CREATE
            if (h.style() & tooltips) tips_ = h.create(u"tooltips_class32", 0x80000001, 0, {}, 0);
            size(h);
            lay_thumb(h);
            return 0;
        case 2:
            if (tips_ && (h.style() & tooltips)) h.destroy(tips_);
            return 0;
        case 5: size(h); redraw(h); return 0;
        case 7: case 8: case 0x0a: h.invalidate(); return 0;
        case 0x87: return 1; // DLGC_WANTARROWS
        case 0x100: {
            const bool flipped = (h.style() & down_is_left) && upright(h);
            switch (w) {
            case 0x25: case 0x26: step(h, flipped && w == 0x26 ? line_down : line_up); return 0;
            case 0x27: case 0x28: step(h, flipped && w == 0x28 ? line_up : line_down); return 0;
            case 0x21: step(h, flipped ? page_down : page_up); return 0;
            case 0x22: step(h, flipped ? page_up : page_down); return 0;
            case 0x24: step(h, top); return 0;
            case 0x23: step(h, bottom); return 0;
            }
            return {};
        }
        case 0x101:
            if (w >= 0x21 && w <= 0x28) { scroll(h, end_track); return 0; }
            return {};
        case 0x20a: // WM_MOUSEWHEEL, away from the user is up
            step(h, high_word(w) > 0 ? line_up : line_down);
            if (!h.gone()) scroll(h, end_track);
            return 0;
        case 0x201: {
            h.focus(h.hwnd);
            if (h.gone()) return 0;
            const int along = upright(h) ? high_word(l) : low_word(l);
            h.capture(true);
            if (contains(thumb_, l)) {
                dragging_ = true;
                grab_ = along - place(h, position_);
            } else {
                paging_ = along < place(h, position_) ? page_up : page_down;
                step(h, Word(paging_));
            }
            return 0;
        }
        case 0x200:
            if (dragging_ && move(value_at(h, (upright(h) ? high_word(l) : low_word(l)) - grab_))) {
                redraw(h);
                scroll(h, thumb_track);
            }
            return 0;
        case 0x202: case 0x215: { // WM_LBUTTONUP, WM_CAPTURECHANGED
            const bool drag = std::exchange(dragging_, false), press = std::exchange(paging_, -1) >= 0;
            if (id == 0x202 && (drag || press)) h.capture(false);
            if (drag && !h.gone()) scroll(h, thumb_position);
            if ((drag || press) && !h.gone()) scroll(h, end_track);
            return 0;
        }
        case 0x400: return position_;
        case 0x401: return low_;
        case 0x402: return high_;
        case 0x403: return w < ticks_.size() ? Va(ticks_[w]) : Va(-1);
        case 0x404: // TBM_SETTIC
            if (value < low_ || value > high_) return 0;
            if (value > low_ && value < high_) ticks_.push_back(value); // the ends always have one
            h.invalidate();
            return 1;
        case 0x405: case 0x422: { // TBM_SETPOS, TBM_SETPOSNOTIFY
            const bool changed = value != position_; // also for one that is out of range
            move(value);
            if ((id == 0x422 || w) && changed) redraw(h);
            if (id == 0x422) scroll(h, thumb_position);
            return 0;
        }
        case 0x406: bounds(h, low_word(l), high_word(l), w); return 0;
        case 0x407: bounds(h, value, high_, w); return 0;
        case 0x408: bounds(h, low_, value, w); return 0;
        case 0x409: ticks_.clear(); if (w) redraw(h); return 0;
        case 0x40a: case 0x40b: case 0x40c: // TBM_SETSEL, SETSELSTART, SETSELEND
            if (!(h.style() & selection)) return 0;
            if (id != 0x40c) first_ = std::max(id == 0x40a ? low_word(l) : value, low_);
            if (id != 0x40b) last_ = std::min(id == 0x40a ? high_word(l) : value, high_);
            if (w) redraw(h);
            return 0;
        case 0x40e: return ticks_.empty() ? 0 : h.keep(ticks_.data(), ticks_.size() * sizeof(int));
        case 0x40f: return w < ticks_.size() ? Va(place(h, ticks_[w])) : Va(-1);
        case 0x410: return h.style() & no_ticks ? 0 : 2 + ticks_.size();
        case 0x411: return first_;
        case 0x412: return last_;
        case 0x413: first_ = low_; last_ = low_; if (w) redraw(h); return 0;
        case 0x414: step_ = int(w); make_ticks(); redraw(h); return 0;
        case 0x415: { const int old = page(); page_ = value; return old; }
        case 0x416: return page();
        case 0x417: return std::exchange(line_, value);
        case 0x418: return line_;
        case 0x419: if (l) m.write(l, thumb_); return 0;
        case 0x41a: if (l) m.write(l, channel(h)); return 0; // never turned
        case 0x41b:
            if (h.style() & fixed_length) { length_ = std::max(0, int(w)); automatic_length_ = false; redraw(h); }
            return 0;
        case 0x41c: return length_;
        case 0x41d: tips_ = w; return 0;
        case 0x41e: return tips_;
        case 0x41f: return std::exchange(tip_side_, Word(w));
        case 0x420: {
            const auto old = std::exchange(buddies_[w ? 0 : 1], l);
            align(h, w ? 0 : 1);
            h.invalidate();
            h.update();
            return old;
        }
        case 0x421: return buddies_[w ? 0 : 1];
        case 0x2005: return std::exchange(unicode_, w != 0);
        case 0x2006: return unicode_;
        default: return {};
        }
    }

    void draw(Host& h) override {
        const auto colors = h.colors(0x138); // WM_CTLCOLORSTATIC
        if (h.gone()) return;
        CustomDraw custom{1, 0, h.open_dc(), h.area()}; // CDDS_PREPAINT
        const auto reply = Word(h.notify(-12, &custom, sizeof custom));
        const bool items = reply & 0x20;                 // CDRF_NOTIFYITEMDRAW
        auto part = [&](Va item, Rect r, auto&& paint) {
            Word answer{};
            CustomDraw step{0x10001, 0, custom.dc, r, item};
            if (items && !h.gone()) answer = Word(h.notify(-12, &step, sizeof step));
            if (h.gone()) return;
            if (!(answer & 4)) paint();                  // CDRF_SKIPDEFAULT
            step.stage = 0x10002;
            if (answer & 0x10) h.notify(-12, &step, sizeof step);
        };
        if (!(reply & 4) && !h.gone()) {
            auto& canvas = h.canvas();
            const bool turn = upright(h);
            auto fill = [&](Rect r, Color color) { canvas.fill(turn ? turned(r) : r, color); };
            lay_thumb(h);
            canvas.fill(h.area(), colors.ground);
            const auto track = channel(h);
            part(1, h.area(), [&] {
                if (h.style() & no_ticks) return;
                auto tick = [&](int value, int length) {
                    const int x = place(h, value), side = across(h);
                    if (!(h.style() & ticks_before) || (h.style() & ticks_both))
                        fill({x, side + length_ + 2, x + 1, side + length_ + 2 + length}, 0x606060);
                    if (h.style() & (ticks_before | ticks_both)) fill({x, side - 2 - length, x + 1, side - 2}, 0x606060);
                };
                tick(low_, 4);
                tick(high_, 4);
                for (int value : ticks_) tick(value, 3);
            });
            if (h.gone()) return;
            part(3, turn ? turned(track) : track, [&] {
                fill(track, 0xa0a0a0);
                fill({track.left + 1, track.top + 1, track.right - 1, track.bottom - 1}, 0xe8e8e8);
                if ((h.style() & selection) && first_ < last_)
                    fill({place(h, first_), track.top + 1, place(h, last_), track.bottom - 1}, 0xd77800);
            });
            if (h.gone()) return;
            if (!(h.style() & no_thumb)) part(2, thumb_, [&] {
                canvas.fill(thumb_, h.enabled() ? 0xd77800 : 0xc0c0c0);
                frame(canvas, thumb_, h.focused() ? 0x000000 : 0x808080);
            });
        }
        if (h.gone()) return;
        custom.stage = 2; // CDDS_POSTPAINT
        if (reply & 0x10) h.notify(-12, &custom, sizeof custom);
        h.close_dc(custom.dc);
    }

private:
    void size(Host& h) {
        if (automatic_length_ && !(h.style() & fixed_length)) {
            const int room = breadth(h) - (h.style() & no_ticks ? 4 : h.style() & ticks_both ? 18 : 10);
            length_ = std::clamp(room, 7, default_length);
        }
    }
    void align(Host& h, int which) {
        const auto buddy = buddies_[which];
        if (!buddy) return;
        const auto size = h.on_screen(buddy), mine = h.on_screen(h.hwnd);
        const int width = size.right - size.left, height = size.bottom - size.top;
        const int x = upright(h) ? (mine.left + mine.right - width) / 2 : which ? mine.right : mine.left - width;
        const int y = !upright(h) ? (mine.top + mine.bottom - height) / 2 : which ? mine.bottom : mine.top - height;
        h.place(buddy, {x, y, x + width, y + height});
    }
};

} // namespace transmute::win64::controls
