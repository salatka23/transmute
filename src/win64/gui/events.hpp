#pragma once

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64::events {
using Word = std::uint32_t;

struct Scroll {
    struct Info {
        Word size, mask;
        int low, high;
        Word page;
        int pos, track;
    };
    static_assert(sizeof(Info) == 28);
    int low{}, high{100}, position{};
    Word page{};
    bool used{};   // the program set a value
    Word arrows{}; // EnableScrollBar: ESB_DISABLE_LTUP 1, ESB_DISABLE_RTDN 2

    void normalize() {
        const auto range = std::int64_t(high) - low;
        if (range < 0 || range > std::numeric_limits<int>::max()) low = high = 0;
        page = std::min(page, Word(std::int64_t(high) - low + 1));
        const int limit = high - int(page ? page - 1 : 0);
        position = std::clamp(position, low, limit);
    }

    Va message(std::string_view name, Call& c) {
        if (name == "GetScrollPos") return Word(position);
        if (name == "SetScrollPos") {
            auto old = position;
            position = int(c.arg(2));
            normalize();
            return Word(old);
        }
        if (name == "GetScrollRange") {
            if (!c.arg(2) || !c.arg(3)) return 0;
            c.memory.write(c.arg(2), low);
            c.memory.write(c.arg(3), high);
            return 1;
        }
        if (name == "SetScrollRange") {
            auto a = int(c.arg(2)), b = int(c.arg(3));
            if (a > b || std::int64_t(b) - a > std::numeric_limits<int>::max()) return 0;
            low = a;
            high = b;
            normalize();
            return 1;
        }
        if (!c.arg(2)) return 0;
        auto size = c.memory.read<Word>(c.arg(2));
        if (size != 24 && size != sizeof(Info)) return 0;
        Info info{};
        c.memory.read(c.arg(2), &info, size);
        if (info.mask & ~0x1fu) return 0;
        if (name == "GetScrollInfo") {
            if (info.mask & 1) { info.low = low; info.high = high; }
            if (info.mask & 2) info.page = page;
            if (info.mask & 4) info.pos = position;
            if (info.mask & 16) info.track = position;
            c.memory.write(c.arg(2), &info, size);
            return 1;
        }
        if (info.mask & 1) { low = info.low; high = info.high; }
        if (info.mask & 2) page = info.page;
        if (info.mask & 4) position = info.pos;
        normalize();
        return Word(position);
    }
};

struct Caret {
    Va owner{}, bitmap{};
    int width{}, height{}, x{}, y{};
    Word hidden{1};

    Va message(std::string_view name, Call& c) {
        if (!owner) return 0;
        if (name == "DestroyCaret") { *this = {}; return 1; }
        if (name == "SetCaretPos") {
            x = int(c.arg(0));
            y = int(c.arg(1));
            return 1;
        }
        if (name == "GetCaretPos") {
            if (!c.arg(0)) return 0;
            c.memory.write(c.arg(0), std::array{x, y});
            return 1;
        }
        if (c.arg(0) && c.arg(0) != owner) return 0;
        if (name == "ShowCaret") {
            if (hidden) --hidden;
        } else if (hidden != std::numeric_limits<Word>::max()) ++hidden;
        return 1;
    }
};

// Keyboard state follows messages removed from this queue. Never read or
// alter the host keyboard, even when the guest is running in the background.
struct Keyboard {
    using State = std::array<std::uint8_t, 256>;
    State keys{};
    static constexpr Va us = 0x04090409;

    // US set-1 scan codes. A prefixed scan distinguishes the navigation
    // cluster from the corresponding key on the numeric keypad.
    struct Mapping { Word scan, key; };
    static constexpr Word basic[]{
        0, 0x1b, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xbd, 0xbb, 8, 9,
        'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xdb, 0xdd, 13, 0xa2, 'A', 'S',
        'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xba, 0xde, 0xc0, 0xa0, 0xdc, 'Z', 'X', 'C', 'V',
        'B', 'N', 'M', 0xbc, 0xbe, 0xbf, 0xa1, 0x6a, 0xa4, 32, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
        0x75, 0x76, 0x77, 0x78, 0x79, 0x13, 0x91, 0x67, 0x68, 0x69, 0x6d, 0x64, 0x65, 0x66, 0x6b, 0x61,
        0x62, 0x63, 0x60, 0x6e, 0, 0, 0xe2, 0x7a, 0x7b
    };
    static constexpr Mapping extended[]{
        {0xe01c, 13}, {0xe01d, 0xa3}, {0xe035, 0x6f}, {0xe037, 0x2c}, {0xe038, 0xa5},
        {0xe045, 0x90}, {0xe047, 0x24}, {0xe048, 0x26}, {0xe049, 0x21}, {0xe04b, 0x25},
        {0xe04d, 0x27}, {0xe04f, 0x23}, {0xe050, 0x28}, {0xe051, 0x22}, {0xe052, 0x2d},
        {0xe053, 0x2e}, {0xe05b, 0x5b}, {0xe05c, 0x5c}, {0xe05d, 0x5d}
    };

    static std::optional<char16_t> character(Word key, const State& state) {
        const bool shift = state[0x10] & 128, control = state[0x11] & 128;
        if (key >= 'A' && key <= 'Z') {
            if (control) return char16_t(key - 'A' + 1);
            return char16_t(key + (shift != bool(state[0x14] & 1) ? 0 : 'a' - 'A'));
        }
        if (control) {
            if (key == 0xdb) return 27;
            if (key == 0xdc) return 28;
            if (key == 0xdd) return 29;
            if (key == 13) return 10;
            if (key == 8) return 127;
            if (key != 32) return {};
        }
        if (key == 8 || key == 9 || key == 13 || key == 27 || key == 32) return char16_t(key);
        if (key >= '0' && key <= '9') return shift ? u")!@#$%^&*("[key - '0'] : char16_t(key);
        if (key >= 0x60 && key <= 0x69) return char16_t(key - 0x60 + '0');
        if (key >= 0x6a && key <= 0x6f) return u"*+,-./"[key - 0x6a];
        if (key >= 0xba && key <= 0xc0)
            return (shift ? u":+<_>?~" : u";=,-./`")[key - 0xba];
        if (key >= 0xdb && key <= 0xde)
            return (shift ? u"{|}\"" : u"[\\]'")[key - 0xdb];
        if (key == 0xe2) return shift ? u'|' : u'\\';
        return {};
    }

    static Word map(Word code, Word type) {
        if (type == 2) {
            if (code >= 'A' && code <= 'Z') return code;
            return character(code, {}).value_or(0);
        }
        if (type == 1 || type == 3) {
            Word key = code < std::size(basic) ? basic[code] : 0;
            for (auto entry : extended) if (entry.scan == code) key = entry.key;
            if (type == 1 && key >= 0xa0 && key <= 0xa5) return 0x10 + (key - 0xa0) / 2;
            return key;
        }
        if (type != 0 && type != 4) return 0;
        if (code >= 0x10 && code <= 0x12) code = 0xa0 + (code - 0x10) * 2;
        if (!code) return 0;
        for (Word i = 1; i < std::size(basic); ++i) if (basic[i] == code) return i;
        for (auto entry : extended) if (entry.key == code)
            return type == 4 ? entry.scan : entry.scan & 255;
        return 0;
    }

    // VkKeyScan: the virtual key in the low byte, shift state above
    // (1 Shift, 2 Ctrl, 4 Alt); 0xffff when no key produces the character.
    static Va scan_character(char16_t ch) {
        constexpr std::uint8_t states[]{0, 1, 2, 3};
        for (auto state : states) {
            State keys{};
            if (state & 1) keys[0x10] = 128;
            if (state & 2) keys[0x11] = 128;
            for (Word key = 1; key < 0xff; ++key) {
                if (key >= 0x60 && key <= 0x6f) continue; // the keypad duplicates main keys
                if (character(key, keys) == ch) return key | Word(state) << 8;
            }
        }
        return 0xffff;
    }

    // GetKeyNameText: the lParam scan code (bits 16-23), extended flag
    // (bit 24) and "do not care" flag (bit 25) for left and right keys.
    static std::u16string key_name(Word bits) {
        const Word scan = (bits >> 16) & 0xff;
        const bool extended_key = bits & (1u << 24), any_side = bits & (1u << 25);
        if (extended_key) {
            switch (scan) {
            case 0x1c: return u"Num Enter";
            case 0x1d: return any_side ? u"Ctrl" : u"Right Ctrl";
            case 0x35: return u"Num /";
            case 0x37: return u"Prnt Scrn";
            case 0x38: return any_side ? u"Alt" : u"Right Alt";
            case 0x45: return u"Num Lock";
            case 0x47: return u"Home";
            case 0x48: return u"Up";
            case 0x49: return u"Page Up";
            case 0x4b: return u"Left";
            case 0x4d: return u"Right";
            case 0x4f: return u"End";
            case 0x50: return u"Down";
            case 0x51: return u"Page Down";
            case 0x52: return u"Insert";
            case 0x53: return u"Delete";
            case 0x5b: return u"Left Windows";
            case 0x5c: return u"Right Windows";
            case 0x5d: return u"Application";
            default: return {};
            }
        }
        switch (scan) {
        case 0x01: return u"Esc";
        case 0x0e: return u"Backspace";
        case 0x0f: return u"Tab";
        case 0x1c: return u"Enter";
        case 0x1d: return u"Ctrl";
        case 0x2a: return u"Shift";
        case 0x36: return any_side ? u"Shift" : u"Right Shift";
        case 0x37: return u"Num *";
        case 0x38: return u"Alt";
        case 0x39: return u"Space";
        case 0x3a: return u"Caps Lock";
        case 0x45: return u"Pause";
        case 0x46: return u"Scroll Lock";
        case 0x47: return u"Num 7";
        case 0x48: return u"Num 8";
        case 0x49: return u"Num 9";
        case 0x4a: return u"Num -";
        case 0x4b: return u"Num 4";
        case 0x4c: return u"Num 5";
        case 0x4d: return u"Num 6";
        case 0x4e: return u"Num +";
        case 0x4f: return u"Num 1";
        case 0x50: return u"Num 2";
        case 0x51: return u"Num 3";
        case 0x52: return u"Num 0";
        case 0x53: return u"Num Del";
        default: break;
        }
        const Word key = scan < std::size(basic) ? basic[scan] : 0;
        if (key >= 0x70 && key <= 0x7b) {
            std::u16string name = u"F";
            if (key - 0x70 + 1 >= 10) name += u'1';
            name += char16_t(u'0' + (key - 0x70 + 1) % 10);
            return name;
        }
        if (auto ch = character(key, {})) {
            auto value = *ch;
            if (value >= u'a' && value <= u'z') value -= 32;
            return std::u16string(1, value);
        }
        return {};
    }

    static Va layout(std::string_view name, Call& c) {
        if (name == "GetKeyboardLayout") return us;
        if (name.starts_with("VkKeyScan")) {
            const auto ch = name.ends_with('A') ? char16_t(c.arg(0) & 0xff) : char16_t(c.arg(0));
            return name.ends_with('A') && ch >= 0x80 ? 0xffff : scan_character(ch);
        }
        if (name.starts_with("GetKeyNameText")) {
            const auto text = key_name(Word(c.arg(0)));
            const int size = int(c.arg(2));
            if (size <= 0 || !c.arg(1)) return 0;
            const auto length = std::min<std::size_t>(text.size(), std::size_t(size - 1));
            if (name.ends_with('W')) {
                c.memory.write(c.arg(1), text.data(), length * 2);
                c.memory.write<char16_t>(c.arg(1) + length * 2, 0);
            } else {
                for (std::size_t i = 0; i < length; ++i) c.memory.write<char>(c.arg(1) + i, char(text[i]));
                c.memory.write<char>(c.arg(1) + length, 0);
            }
            if (text.empty()) c.error(0);
            return length;
        }
        if (name == "GetKeyboardLayoutNameA") {
            if (!c.arg(0)) return 0;
            c.memory.write(c.arg(0), "00000409", 9);
            return 1;
        }
        if (name.starts_with("LoadKeyboardLayout")) {
            // Only the US English layout (KLID 00000409) is installed.
            std::u16string id;
            if (name.ends_with('W')) id = c.wide(c.arg(0), 16);
            else for (char ch : c.narrow(c.arg(0), 16)) id += char16_t(ch);
            Word value = 0;
            if (id.size() != 8) { c.error(87); return 0; }
            for (auto ch : id) {
                const int digit = ch >= u'0' && ch <= u'9' ? ch - u'0' : ch >= u'a' && ch <= u'f' ? ch - u'a' + 10 :
                                  ch >= u'A' && ch <= u'F' ? ch - u'A' + 10 : -1;
                if (digit < 0) { c.error(87); return 0; }
                value = value << 4 | Word(digit);
            }
            if (value != 0x409) { c.error(2); return 0; }
            return us;
        }
        if (name == "ActivateKeyboardLayout") {
            // HKL_PREV (0), HKL_NEXT (1) and the US layout itself all select
            // the single layout; the previous layout is returned.
            if (c.arg(0) > 1 && c.arg(0) != us && Word(c.arg(0)) != 0x0409) { c.error(87); return 0; }
            return us;
        }
        if (name == "GetKeyboardLayoutList") {
            if (int(c.arg(0)) < 0 || (c.arg(0) && !c.arg(1))) return 0;
            if (c.arg(0)) c.memory.write(c.arg(1), us);
            return 1;
        }
        if (name == "GetKeyboardLayoutNameW") {
            if (!c.arg(0)) return 0;
            c.memory.write(c.arg(0), u"00000409", 18);
            return 1;
        }
        if (name.starts_with("MapVirtualKey")) return map(Word(c.arg(0)), Word(c.arg(1)));
        if (!c.arg(2) || !c.arg(3) || (c.arg(1) & 0x8000) ||
            (name.starts_with("ToUnicode") && int(c.arg(4)) <= 0)) return 0;
        auto ch = character(Word(c.arg(0)), c.memory.read<State>(c.arg(2)));
        if (!ch) return 0;
        c.memory.write(c.arg(3), *ch);
        return 1;
    }

    void consume(Word id, Va code) {
        if (code >= keys.size()) return;
        auto& state = keys[code];
        if (id == 0x100 || id == 0x104) {
            if (!(state & 128) && (code == 20 || code == 144 || code == 145)) state ^= 1;
            state |= 128;
        } else if (id == 0x101 || id == 0x105) state &= 1;
        if (code >= 0xa0 && code <= 0xa5)
            keys[0x10 + (code - 0xa0) / 2] = (keys[code] | keys[code ^ 1]) & 128;
    }

    Va query(std::string_view name, Call& c) const {
        if (name == "GetKeyboardState") {
            if (!c.arg(0)) return 0;
            c.memory.write(c.arg(0), keys);
            return 1;
        }
        const auto code = Word(c.arg(0));
        if (code >= keys.size()) return 0;
        auto state = keys[code];
        return ((state & 128) << 8) | (state & 1);
    }
};

struct Timers {
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::milliseconds;
    using Key = std::pair<Va, Va>;
    // A timer belongs to one thread: the owner of its window, or the
    // thread that set a thread timer (null window). Only that thread's
    // message retrieval generates its WM_TIMER.
    struct Timer {
        Clock::time_point due;
        Millis interval;
        Va callback;
        Word thread{};
    };
    std::map<Key, Timer> pending;
    Va next{1};

    Va set(Va hwnd, Va id, Word interval, Va callback, Word thread = 0) {
        // A thread timer id is replaced only by the thread that owns it.
        if (!hwnd) {
            auto existing = pending.find({0, id});
            if (existing == pending.end() || existing->second.thread != thread) {
                while (pending.contains({0, next})) ++next;
                id = next++;
            }
        }
        // Timers are USER objects: a process holds at most 10000.
        if (pending.size() >= 10000 && !pending.contains({hwnd, id})) return 0;
        auto delay = Millis(std::clamp(interval, 10u, 0x7fffffffu));
        pending[{hwnd, id}] = {Clock::now() + delay, delay, callback, thread};
        return id ? id : 1;
    }

    bool kill(Va hwnd, Va id, Word thread) {
        auto it = pending.find({hwnd, id});
        if (it == pending.end() || (!hwnd && it->second.thread != thread)) return false;
        pending.erase(it);
        return true;
    }

    void remove(Va hwnd) {
        std::erase_if(pending, [=](const auto& timer) { return timer.first.first == hwnd; });
    }
};

} // namespace transmute::win64::events
