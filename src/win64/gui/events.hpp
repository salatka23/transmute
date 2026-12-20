#pragma once

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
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
    std::array<std::uint8_t, 256> keys{};

    void consume(Word id, Va code) {
        if (code >= keys.size()) return;
        auto& state = keys[code];
        if (id == 0x100 || id == 0x104) {
            if (!(state & 128) && (code == 20 || code == 144 || code == 145)) state ^= 1;
            state |= 128;
        } else if (id == 0x101 || id == 0x105) state &= 1;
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
