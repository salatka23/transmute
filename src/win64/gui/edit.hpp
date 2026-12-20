#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

// EDIT positions are UTF-16 code-unit offsets. The active end may precede
// the anchor, even though EM_GETSEL always reports the ordered interval.
struct Edit {
    struct State {
        std::u16string text;
        std::size_t anchor{}, caret{};
        bool modified{};
    } state;
    std::optional<State> previous;
    std::size_t limit{32767};
    bool readonly{}, multiline{};

    std::size_t start() const { return std::min(state.anchor, state.caret); }
    std::size_t end() const { return std::max(state.anchor, state.caret); }

    void reset(std::u16string text) {
        state = {std::move(text)};
        previous.reset();
    }

    void select(int from, int to) {
        auto bounded = [&](int n) {
            return n < 0 ? state.text.size() : std::min(std::size_t(n), state.text.size());
        };
        if (from == -1) state.anchor = state.caret;
        else {
            state.anchor = bounded(from);
            state.caret = bounded(to);
        }
    }

    bool undo() {
        if (readonly || !previous) return false;
        std::swap(state, *previous);
        return true;
    }

    bool replace(std::u16string_view text, bool undoable) {
        if (readonly) return false;
        auto at = start();
        auto count = end() - at;
        auto retained = state.text.size() - count;
        auto room = limit - std::min(limit, retained);
        if (text.size() > room) {
            text = text.substr(0, room);
            if (!text.empty() && high(text.back())) text.remove_suffix(1);
        }
        if (!count && text.empty()) return false;
        if (undoable) previous = state;
        else previous.reset();
        state.text.replace(at, count, text);
        state.anchor = state.caret = at + text.size();
        state.modified = true;
        return true;
    }

    bool character(char16_t ch) {
        if (readonly) return false;
        if (ch == u'\b') {
            if (start() == end()) state.anchor = before(start());
            return replace({}, true);
        }
        if (ch == u'\r') return multiline && replace(u"\r\n", true);
        if (ch < 32 && !(ch == u'\t' && multiline)) return false;
        return replace(std::u16string_view(&ch, 1), true);
    }

    std::size_t before(std::size_t n) const {
        if (!n) return 0;
        return n > 1 && pair(n - 2) ? n - 2 : n - 1;
    }

    std::size_t after(std::size_t n) const {
        if (n >= state.text.size()) return state.text.size();
        return pair(n) ? n + 2 : n + 1;
    }

    std::size_t lines() const {
        return 1 + std::count(state.text.begin(), state.text.end(), u'\n');
    }

private:
    static bool high(char16_t ch) { return ch >= 0xd800 && ch <= 0xdbff; }

    bool pair(std::size_t index) const {
        if (index + 1 >= state.text.size()) return false;
        const auto a = state.text[index], b = state.text[index + 1];
        return (a == u'\r' && b == u'\n') || (high(a) && b >= 0xdc00 && b <= 0xdfff);
    }
};

} // namespace transmute::win64
