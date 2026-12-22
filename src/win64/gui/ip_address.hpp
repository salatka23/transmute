#pragma once

#include "win64/gui/control.hpp"

namespace transmute::win64::controls {

// SysIPAddress32: four edit controls for the fields of an IPv4 address.
// IPM_* and IPN_* reference: Microsoft Learn.
class IpAddress : public Control {
    std::array<Va, 4> fields_{};
    std::array<int, 4> low_{}, high_{255, 255, 255, 255};
    bool setting_{};

    int index(Va window) const {
        const auto at = std::ranges::find(fields_, window);
        return at == fields_.end() ? -1 : int(at - fields_.begin());
    }
    int value(Host& h, int i) const { // -1 for an empty field
        const auto text = h.text(fields_[i]);
        if (text.empty()) return -1;
        int result{};
        for (auto c : text) if (c >= u'0' && c <= u'9') result = std::min(result * 10 + (c - u'0'), 999);
        return result;
    }
    void put(Host& h, int i, int number) {
        const auto digits = number < 0 ? std::string{} : std::to_string(number);
        h.set_text(fields_[i], {std::u16string(digits.begin(), digits.end())});
    }
    void lay(Host& h) {
        const auto area = h.area();
        const auto base = h.on_screen(h.hwnd);
        for (int i = 0; i < 4; ++i) {
            if (!fields_[i]) continue;
            const int left = area.right * i / 4 + (i ? 3 : 0), right = area.right * (i + 1) / 4 - (i < 3 ? 3 : 0);
            h.place(fields_[i], {base.left + left, base.top, base.left + std::max(left, right), base.bottom});
        }
    }
    void enter(Host& h, int i, bool all = true) {
        if (i < 0 || i > 3) return;
        h.focus(fields_[i]);
        if (!h.gone() && all) h.send(fields_[i], 0xb1, 0, Va(-1));
    }
    std::u16string text(Host& h) const {
        std::string result;
        for (int i = 0; i < 4; ++i) result += (i ? "." : "") + std::to_string(std::max(0, value(h, i)));
        return {result.begin(), result.end()};
    }
    void set(Host& h, Word address) {
        setting_ = true;
        for (int i = 0; i < 4 && !h.gone(); ++i) put(h, i, int(address >> (24 - 8 * i) & 255));
        setting_ = false;
        if (!h.gone()) h.command(0x300);
    }
    // Keeps a field inside its range once the user leaves it.
    void limit(Host& h, int i) {
        const int number = value(h, i);
        if (number < 0) return;
        struct { int field, value; } change{i, std::clamp(number, low_[i], high_[i])};
        h.notify(-860, &change, sizeof change); // IPN_FIELDCHANGED
        if (h.gone()) return;
        change.value = std::clamp(change.value, low_[i], high_[i]);
        if (change.value != number) put(h, i, change.value);
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        switch (id) {
        case 1:
            for (int i = 0; i < 4; ++i) {
                fields_[i] = h.create(u"Edit", 0x50002001, 0, {}, Va(i)); // ES_NUMBER | ES_CENTER
                if (!fields_[i]) return Va(-1);
                h.send(fields_[i], 0xc5, 3);
                if (h.font_handle()) h.send(fields_[i], 0x30, h.font_handle());
            }
            lay(h);
            return 0;
        case 5: lay(h); h.invalidate(); return 0;
        case 7: enter(h, 0); return 0;
        case 0x0a: for (auto field : fields_) h.send(field, id, w, l); h.invalidate(); return 0;
        case 0x30: for (auto field : fields_) if (field) h.send(field, id, w, l); return {};
        case 0x0c: {
            std::array<int, 4> parts{-1, -1, -1, -1};
            const auto s = l ? h.c.wide(l, 256) : std::u16string{};
            std::size_t part = 0;
            for (auto c : s) {
                if (c == u'.') { if (++part == 4) break; }
                else if (c >= u'0' && c <= u'9') parts[part] = std::min(255, std::max(0, parts[part]) * 10 + (c - u'0'));
                else return 0;
            }
            for (int i = 0; i < 4 && !h.gone(); ++i) put(h, i, parts[i]);
            return 1;
        }
        case 0x0d: case 0x0e: {
            const auto s = text(h);
            if (id == 0x0e) return s.size();
            if (!w || !l) return 0;
            const auto n = std::min<std::size_t>(s.size(), std::size_t(w) - 1);
            m.write(l, s.data(), 2 * n);
            m.write(l + 2 * n, char16_t{});
            return n;
        }
        case 0x87: return 0x81;
        case 0x111: { // from a field
            const int i = index(l);
            if (i < 0) return {};
            const Word code = Word(w) >> 16 & 0xffff;
            if (code == 0x300 && !setting_) {
                h.command(0x300);
                if (!h.gone() && i < 3 && h.text(fields_[i]).size() == 3 && h.focused()) {
                    limit(h, i);
                    if (!h.gone()) enter(h, i + 1);
                }
            } else if (code == 0x200) { limit(h, i); if (!h.gone()) h.command(code); }
            else if (code == 0x100) h.command(code);
            return 0;
        }
        case 0x464: // IPM_CLEARADDRESS
            setting_ = true;
            for (int i = 0; i < 4 && !h.gone(); ++i) put(h, i, -1);
            setting_ = false;
            if (!h.gone()) h.command(0x300);
            return 1;
        case 0x465: set(h, Word(l)); return 1;
        case 0x466: {
            Word address{};
            int count{};
            for (int i = 0; i < 4; ++i) {
                const int number = value(h, i);
                count += number >= 0;
                address |= Word(std::max(0, number) & 255) << (24 - 8 * i);
            }
            if (l) m.write(l, address);
            return count;
        }
        case 0x467: { // IPM_SETRANGE
            const int from = l & 255, to = l >> 8 & 255;
            if (w > 3 || from > to) return 0;
            low_[w] = from;
            high_[w] = to;
            return 1;
        }
        case 0x468: {
            int field = int(w);
            if (w > 3) for (field = 0; field < 3 && value(h, field) >= 0;) ++field;
            enter(h, field);
            return 1;
        }
        case 0x469:
            for (int i = 0; i < 4; ++i) if (value(h, i) >= 0) return 0;
            return 1;
        default: return {};
        }
    }
    std::optional<Va> child_input(Host& h, Va child, Word id, Va w, Va) override {
        const int i = index(child);
        if (i < 0 || (id != 0x100 && id != 0x102)) return {};
        Word from{}, to{};
        const auto selection = Word(h.send(child, 0xb0));
        from = selection & 0xffff;
        to = selection >> 16;
        const auto length = h.text(child).size();
        if (id == 0x102 && (w == u'.' || w == u' ')) {
            if (length && from == to && i < 3) enter(h, i + 1);
            return 0;
        }
        if (id == 0x102 && w == 8 && from == to && !from && i) { enter(h, i - 1, false); h.send(fields_[i - 1], 0xb1, 3, 3); return 0; }
        if (id != 0x100) return {};
        if (w == 0x27 && to == length && i < 3) { enter(h, i + 1); return 0; }
        if (w == 0x25 && !from && i) { enter(h, i - 1); return 0; }
        return {};
    }
    void draw(Host& h) override {
        auto& canvas = h.canvas();
        const auto area = h.area();
        canvas.fill(area, h.enabled() ? 0xffffff : 0xf0f0f0);
        for (int i = 1; i < 4; ++i)
            canvas.text(std::array{area}, area.right * i / 4 - 1, 1, u".", 0, 0xffffff, false, h.font());
        canvas.present();
    }
};

} // namespace transmute::win64::controls
