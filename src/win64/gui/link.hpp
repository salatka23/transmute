#pragma once

#include "win64/gui/control.hpp"

namespace transmute::win64::controls {

// SysLink: text in which <a href="..." id="..."> marks links, after the
// Microsoft Learn LM_*, LWS_* and LITEM reference.
class Link : public Control {
    enum : Word { transparent = 1, ignore_return = 2, right = 0x20 };
    enum : Word { by_index = 1, by_state = 2, by_id = 4, by_url = 8 };
    enum : Word { focused = 1, enabled = 2, visited = 4, hot = 8, default_colors = 0x10 };

    struct Item {
        Word mask;
        int index;
        Word state, state_mask;
        char16_t id[48], url[2084];
    };
    static_assert(sizeof(Item) == 4280);
    struct Hit { std::int32_t x, y; Item item; };

    struct Part {
        std::u16string text, id, url;
        int link{-1};
        Word state{enabled};
    };
    struct Run { std::size_t part; std::u16string_view text; Rect area; };

    std::u16string source_;
    std::vector<Part> parts_;
    std::vector<Part*> links_;
    std::vector<Run> runs_;
    int current_{}, pressed_{-1};

    static char16_t lower(char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; }
    static bool same(std::u16string_view a, std::u16string_view b) {
        return std::ranges::equal(a, b, {}, lower, lower);
    }
    static bool blank(char16_t c) { return c == u' ' || c == u'\t' || c == u'\r' || c == u'\n'; }

    // The attributes of "<a ...>" starting at `at`, which moves behind the
    // tag. Anything else stays plain text.
    static std::optional<Part> tag(std::u16string_view s, std::size_t& at) {
        auto i = at;
        if (s.size() - i < 3 || s[i] != u'<' || lower(s[i + 1]) != u'a' || (!blank(s[i + 2]) && s[i + 2] != u'>')) return {};
        i += 2;
        Part part;
        while (true) {
            while (i < s.size() && blank(s[i])) ++i;
            if (i >= s.size()) return {};
            if (s[i] == u'>') { at = i + 1; return part; }
            const auto start = i;
            while (i < s.size() && s[i] != u'=' && s[i] != u'>' && !blank(s[i])) ++i;
            const auto name = s.substr(start, i - start);
            while (i < s.size() && blank(s[i])) ++i;
            if (i >= s.size()) return {};
            if (s[i] != u'=') { if (name.empty()) return {}; continue; }
            ++i;
            while (i < s.size() && blank(s[i])) ++i;
            if (i >= s.size()) return {};
            std::u16string_view value;
            if (s[i] == u'"' || s[i] == u'\'') {
                const auto end = s.find(s[i], i + 1);
                if (end == s.npos) return {};
                value = s.substr(i + 1, end - i - 1);
                i = end + 1;
            } else {
                const auto from = i;
                while (i < s.size() && s[i] != u'>' && !blank(s[i])) ++i;
                value = s.substr(from, i - from);
            }
            if (same(name, u"href")) part.url = value.substr(0, 2083);
            else if (same(name, u"id")) part.id = value.substr(0, 47);
        }
    }

    void parse(std::u16string_view s) {
        source_ = s;
        s = source_;
        runs_.clear();
        links_.clear();
        parts_.clear();
        std::u16string plain;
        auto flush = [&] {
            if (!plain.empty()) parts_.push_back({std::exchange(plain, {}), {}, {}});
        };
        int count = 0;
        for (std::size_t i = 0; i < s.size();) {
            auto after = i;
            if (auto part = tag(s, after)) {
                auto end = after;
                while (end < s.size() && !(s.size() - end >= 4 && s[end] == u'<' && s[end + 1] == u'/' &&
                                           lower(s[end + 2]) == u'a' && s[end + 3] == u'>')) ++end;
                if (end < s.size()) {
                    flush();
                    part->text = s.substr(after, end - after);
                    part->link = count++;
                    parts_.push_back(std::move(*part));
                    i = end + 4;
                    continue;
                }
            }
            plain += s[i++];
        }
        flush();
        for (auto& part : parts_) if (part.link >= 0) links_.push_back(&part);
        current_ = 0;
    }

    // Breaks the text into lines at spaces; returns the size it needs.
    offscreen::Size lay(Host& h, int width) {
        runs_.clear();
        auto style = h.font();
        auto& canvas = h.canvas();
        const int height = std::max(1, canvas.measure(u"Mg", style).height);
        int x = 0, y = 0, widest = 0;
        for (std::size_t p = 0; p < parts_.size(); ++p) {
            const std::u16string_view text = parts_[p].text;
            for (std::size_t i = 0; i < text.size();) {
                if (text[i] == u'\r') { ++i; continue; }
                if (text[i] == u'\n') { x = 0; y += height; ++i; continue; }
                auto end = i;
                while (end < text.size() && blank(text[end]) && text[end] != u'\n') ++end;
                while (end < text.size() && !blank(text[end])) ++end;
                auto word = text.substr(i, end - i);
                int wide = canvas.measure(word, style).width;
                if (x && width > 0 && x + wide > width) {
                    x = 0;
                    y += height;
                    while (!word.empty() && blank(word.front())) word.remove_prefix(1);
                    wide = canvas.measure(word, style).width;
                }
                if (!word.empty()) {
                    auto* last = runs_.empty() ? nullptr : &runs_.back();
                    if (last && last->part == p && last->area.top == y && last->text.data() + last->text.size() == word.data()) {
                        last->text = {last->text.data(), last->text.size() + word.size()};
                        last->area.right = x + wide;
                    } else runs_.push_back({p, word, {x, y, x + wide, y + height}});
                }
                x += wide;
                widest = std::max(widest, x);
                i = end;
            }
        }
        if (h.style() & right)
            for (std::size_t i = 0; i < runs_.size();) {
                auto end = i;
                while (end < runs_.size() && runs_[end].area.top == runs_[i].area.top) ++end;
                const int shift = h.area().right - runs_[end - 1].area.right;
                for (; i < end; ++i) { runs_[i].area.left += shift; runs_[i].area.right += shift; }
            }
        return {widest, y + height};
    }

    int link_at(Host& h, int x, int y) {
        lay(h, h.area().right);
        for (const auto& run : runs_)
            if (parts_[run.part].link >= 0 && run.area.contains(x, y)) return parts_[run.part].link;
        return -1;
    }

    int find(const Item& item) const {
        if (item.mask & by_index) return item.index >= 0 && std::size_t(item.index) < links_.size() ? item.index : -1;
        for (std::size_t i = 0; i < links_.size(); ++i) {
            if ((item.mask & by_id) && same(links_[i]->id, field(item.id))) return int(i);
            if (!(item.mask & by_id) && (item.mask & by_url) && same(links_[i]->url, field(item.url))) return int(i);
        }
        return -1;
    }
    template<std::size_t N> static std::u16string_view field(const char16_t (&text)[N]) {
        return {text, std::size_t(std::find(text, text + N, u'\0') - text)};
    }
    template<std::size_t N> static void store(char16_t (&out)[N], const std::u16string& text) {
        const auto n = std::min(N - 1, text.size());
        std::copy_n(text.data(), n, out);
        out[n] = 0;
    }

    void fire(Host& h, int index, int code) {
        if (index < 0 || std::size_t(index) >= links_.size() || !(links_[index]->state & enabled)) return;
        auto item = std::make_unique<Item>();
        item->mask = by_index | by_state | by_id | by_url;
        item->index = index;
        item->state = links_[index]->state;
        store(item->id, links_[index]->id);
        store(item->url, links_[index]->url);
        h.notify(code, item.get(), sizeof(Item));
    }
    bool step(Host& h, bool back) {
        const int next = current_ + (back ? -1 : 1);
        if (next < 0 || std::size_t(next) >= links_.size()) return false;
        current_ = next;
        h.invalidate();
        return true;
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        switch (id) {
        case 1: parse(h.text(h.hwnd)); return 0;
        case 5: h.invalidate(); return 0;
        case 0x0c: parse(l ? h.c.wide(l, 1 << 18) : std::u16string{}); h.invalidate(); return {};
        case 7: case 8: case 0x0a: h.invalidate(); return 0;
        case 0x87: {
            Word result = 0x100; // DLGC_STATIC
            if (!(h.style() & ignore_return)) result |= w == 13 ? 4 : 0;
            if (w == 9 && links_.size() > 1) {
                const int next = current_ + (h.held(0x10) ? -1 : 1);
                if (next >= 0 && std::size_t(next) < links_.size()) result |= 2; // DLGC_WANTTAB
            }
            return result;
        }
        case 0x100:
            if (w == 13 && !(h.style() & ignore_return)) { fire(h, current_, -4); return 0; } // NM_RETURN
            if (w == 32) { fire(h, current_, -2); return 0; }
            if (w == 9) { step(h, h.held(0x10)); return 0; }
            return {};
        case 0x20: { // WM_SETCURSOR over a link
            if (low_word(l) != 1) return {};
            h.cursor(32649);
            return 1;
        }
        case 0x201:
            pressed_ = link_at(h, low_word(l), high_word(l));
            if (pressed_ >= 0) {
                current_ = pressed_;
                h.focus(h.hwnd);
                if (!h.gone()) { h.capture(true); h.invalidate(); }
            }
            return 0;
        case 0x202: {
            const int pressed = std::exchange(pressed_, -1);
            if (pressed < 0) return 0;
            h.capture(false);
            if (!h.gone() && link_at(h, low_word(l), high_word(l)) == pressed) fire(h, pressed, -2); // NM_CLICK
            return 0;
        }
        case 0x700: { // LM_HITTEST
            if (!l) return 0;
            auto hit = std::make_unique<Hit>();
            m.read(l, hit.get(), sizeof(Hit));
            const int index = link_at(h, hit->x, hit->y);
            if (index < 0) return 0;
            hit->item.mask = by_index | by_id;
            hit->item.index = index;
            store(hit->item.id, links_[index]->id);
            m.write(l, hit.get(), sizeof(Hit));
            return 1;
        }
        case 0x701: { // LM_GETIDEALHEIGHT, LM_GETIDEALSIZE
            const auto size = lay(h, w ? int(w) : h.area().right);
            if (l) m.write(l, std::array{size.width, size.height});
            return size.height;
        }
        case 0x702: case 0x703: { // LM_SETITEM, LM_GETITEM
            if (!l) return 0;
            auto item = std::make_unique<Item>();
            m.read(l, item.get(), sizeof(Item));
            if (!(item->mask & by_index)) return 0;
            const int index = find(*item);
            if (index < 0) return 0;
            auto& link = *links_[index];
            if (id == 0x703) {
                if (item->mask & by_state) item->state = link.state & item->state_mask;
                if (item->mask & by_id) store(item->id, link.id);
                if (item->mask & by_url) store(item->url, link.url);
                m.write(l, item.get(), sizeof(Item));
                return 1;
            }
            if (item->mask & by_state) {
                link.state = (link.state & ~item->state_mask) | (item->state & item->state_mask);
                if (item->state & item->state_mask & focused) current_ = index;
            }
            if (item->mask & by_id) link.id = field(item->id);
            if (item->mask & by_url) link.url = field(item->url);
            h.invalidate();
            return 1;
        }
        default: return {};
        }
    }

    void draw(Host& h) override {
        const auto colors = h.colors(0x138);
        if (h.gone()) return;
        auto& canvas = h.canvas();
        const auto area = h.area();
        canvas.fill(area, colors.ground);
        lay(h, area.right);
        for (const auto& run : runs_) {
            const auto& part = parts_[run.part];
            auto style = h.font();
            const bool link = part.link >= 0;
            const bool live = h.enabled() && (part.state & enabled);
            style.underline |= link;
            const Color ink = !live ? 0x808080 : !link || (part.state & default_colors) ? colors.ink :
                              part.state & visited ? 0x800080 : 0xcc6600;
            canvas.text(std::array{area}, run.area.left, run.area.top, run.text, ink, colors.paper, false, style);
            if (link && part.link == current_ && h.focused()) frame(canvas, run.area, 0x808080);
        }
        canvas.present();
        CustomDraw custom{1, 0, h.open_dc(), area};
        h.notify(-12, &custom, sizeof custom);
        if (!h.gone()) h.close_dc(custom.dc);
    }
};

} // namespace transmute::win64::controls
