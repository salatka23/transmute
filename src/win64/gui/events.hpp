#pragma once

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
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

    static Va layout(std::string_view name, Call& c) {
        if (name == "GetKeyboardLayout") return us;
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
    struct Timer {
        Clock::time_point due;
        Millis interval;
        Va callback;
    };
    std::map<Key, Timer> pending;
    Va next{1};

    Va set(Va hwnd, Va id, Word interval, Va callback) {
        if (!hwnd && !pending.contains({0, id})) {
            while (pending.contains({0, next})) ++next;
            id = next++;
        }
        auto delay = Millis(std::clamp(interval, 10u, 0x7fffffffu));
        pending[{hwnd, id}] = {Clock::now() + delay, delay, callback};
        return id ? id : 1;
    }

    void remove(Va hwnd) {
        std::erase_if(pending, [=](const auto& timer) { return timer.first.first == hwnd; });
    }
};

} // namespace transmute::win64::events
