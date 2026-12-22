#pragma once

#include "win64/gui/control.hpp"
#include "win64/gui/events.hpp"

namespace transmute::win64::controls {

// The hot key control (msctls_hotkey32): shows the last key combination
// the user pressed. HKM_* reference: Microsoft Learn.
class HotKey : public Control {
    enum : Word { shift = 1, control = 2, alt = 4, extended = 8 };
    Word key_{}, modifiers_{}, invalid_{}, substitute_{};

    static std::u16string name(Word key, Word modifiers) {
        std::u16string result;
        if (modifiers & control) result += u"Ctrl + ";
        if (modifiers & shift) result += u"Shift + ";
        if (modifiers & alt) result += u"Alt + ";
        if (key) {
            const Word scan = events::Keyboard::map(key, 0);
            auto text = events::Keyboard::key_name(scan << 16 | (modifiers & extended ? 1u << 24 : 0) | 1u << 25);
            result += text.empty() ? std::u16string(1, char16_t(key)) : text;
        }
        return result.empty() ? u"None" : result;
    }
    // HKCOMB_*: bit n stands for the modifier combination n in this order.
    static Word combination(Word modifiers) {
        constexpr Word order[]{0, shift, control, alt, shift | control, shift | alt, control | alt, shift | control | alt};
        for (Word i = 0; i < 8; ++i) if (order[i] == (modifiers & 7)) return 1u << i;
        return 0;
    }
    Word held(Host& h) const {
        return (h.held(0x10) ? shift : 0u) | (h.held(0x11) ? control : 0u) | (h.held(0x12) ? alt : 0u);
    }
    void press(Host& h, Word key, Va flags) {
        const auto old = key_ | modifiers_ << 8;
        const Word modifiers = held(h);
        if (key == 0x10 || key == 0x11 || key == 0x12) { // only modifiers so far
            key_ = 0;
            modifiers_ = modifiers;
        } else if (!modifiers && (key == 8 || key == 0x2e || key == 0x1b || key == 0x20)) {
            key_ = modifiers_ = 0;
        } else {
            key_ = key & 0xff;
            modifiers_ = (invalid_ & combination(modifiers) ? substitute_ & 7 : modifiers) |
                         (flags >> 24 & 1 ? Word(extended) : 0u);
        }
        h.invalidate();
        if (old != (key_ | modifiers_ << 8)) h.command(0x300); // EN_CHANGE
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        switch (id) {
        case 7: case 8: case 0x0a: h.invalidate(); return 0;
        case 0x87: return w == 9 || w == 13 || w == 27 ? 0 : 0x81; // DLGC_WANTCHARS | DLGC_WANTARROWS
        case 0x100: case 0x104: // WM_KEYDOWN, WM_SYSKEYDOWN
            if (w == 9 || w == 13) return {};
            press(h, Word(w), l);
            return 0;
        case 0x101: case 0x105:
            if (!key_ && modifiers_) { // released without another key
                modifiers_ = held(h);
                h.invalidate();
            }
            return 0;
        case 0x102: case 0x106: return 0;
        case 0x201: h.focus(h.hwnd); return 0;
        case 0x401: // HKM_SETHOTKEY
            key_ = w & 0xff;
            modifiers_ = w >> 8 & 0xff;
            h.invalidate();
            return 0;
        case 0x402: return key_ ? key_ | modifiers_ << 8 : 0;
        case 0x403: invalid_ = Word(w); substitute_ = Word(l); return 0;
        default: return {};
        }
    }
    void draw(Host& h) override {
        auto& canvas = h.canvas();
        const auto style = h.font();
        const auto text = name(key_, modifiers_);
        const Color paper = h.enabled() ? 0xffffff : 0xf0f0f0;
        canvas.fill(h.area(), paper);
        const auto size = canvas.measure(text, style);
        canvas.text(std::array{h.area()}, 2, 1, text, h.enabled() ? 0 : 0x808080, paper, false, style);
        if (h.focused()) canvas.fill({3 + size.width, 1, 4 + size.width, 1 + size.height}, 0);
        canvas.present();
    }
};

} // namespace transmute::win64::controls
