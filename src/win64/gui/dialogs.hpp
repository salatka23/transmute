#pragma once

#include "win64/gui/font.hpp"
#include "win64/runtime/resources.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace transmute::win64::dialogs {
using Word = std::uint32_t;
using Short = std::uint16_t;
using Rect = offscreen::Rect;

struct Invalid { Word code{13}; };

// Each dialog carries its own horizontal and vertical units. Windows uses
// quarter-character widths and eighth-character heights, rounded to pixels.
struct Units {
    int width{7}, height{15};

    static int scale(int n, int factor, int divisor) {
        auto product = std::int64_t(n) * factor;
        auto value = (product + (product < 0 ? -divisor / 2 : divisor / 2)) / divisor;
        return std::in_range<int>(value) ? int(value) : -1;
    }
    int x(int n) const { return scale(n, width, 4); }
    int y(int n) const { return scale(n, height, 8); }
    Rect pixels(Rect r) const { return {x(r.left), y(r.top), x(r.right), y(r.bottom)}; }
};

struct State {
    Units units;
    Va own_font{};
    Word default_id{};
    Va saved_focus{}; // the control that had the focus when the dialog became inactive
    bool modal{};
    std::optional<Va> result;
};

struct Control {
    Word style{}, extended{}, id{};
    int x{}, y{}, width{}, height{};
    Va klass{}, title{}, data{};
};
struct Template {
    Control frame;
    Va menu{};
    std::optional<gdi::Font> font;
    Units units;
    std::vector<Control> items;
    Va end{}; // the first byte after the template
};

struct Reader {
    const Memory& memory;
    Va cursor, end;

    void advance(Va bytes) {
        if (cursor > end || bytes > end - cursor) throw Invalid{};
        cursor += bytes;
    }

    template<class T> T get() {
        auto p = cursor;
        advance(sizeof(T));
        return memory.read<T>(p);
    }

    Va field(bool ordinal) {
        auto start = cursor;
        auto first = get<Short>();
        if (!first) return 0;
        if (ordinal && first == 0xffff) return get<Short>();
        while (get<Short>()) if (cursor - start >= 65534) throw Invalid{};
        return start;
    }

    void dimensions(Control& item) {
        item.x = get<std::int16_t>();
        item.y = get<std::int16_t>();
        item.width = get<std::int16_t>();
        item.height = get<std::int16_t>();
        if (item.width < 0 || item.height < 0) throw Invalid{};
    }
};

inline std::pair<Va, Va> resource(Call& c, ResourceApi* resources, Va module, Va name, bool ansi) {
    if (!resources) throw Invalid{1812};
    auto api = [&](std::string_view operation, std::initializer_list<Va> args) {
        Call request(c.memory, args);
        auto value = resources->dispatch(operation, request).value();
        if (!value) throw Invalid{request.error() ? request.error() : 1812};
        return value;
    };
    auto token = api(ansi ? "FindResourceA" : "FindResourceW", {module, name, 5});
    auto size = api("SizeofResource", {module, token});
    auto loaded = api("LoadResource", {module, token});
    return {api("LockResource", {loaded}), size};
}

// Fully validate before creating any native view or invoking a dialog
// procedure. Pointers into a resource are guest VAs, copied during creation.
inline Template parse(const Memory& memory, Va address, Va length) {
    if (!address || (address & 3) || length < 18 || length > (16u << 20) ||
        address > std::numeric_limits<Va>::max() - length) throw Invalid{};
    Reader r{memory, address, address + length};
    Template result;
    auto& frame = result.frame;
    const bool extended = memory.read<Word>(address) == 0xffff0001;
    if (extended) {
        r.advance(8); // signature, version and help ID
        frame.extended = r.get<Word>();
        frame.style = r.get<Word>();
    } else {
        frame.style = r.get<Word>();
        frame.extended = r.get<Word>();
    }
    auto count = r.get<Short>();
    if (count > 2048) throw Invalid{};
    r.dimensions(frame);
    result.menu = r.field(true);
    frame.klass = r.field(true);
    if (!frame.klass) frame.klass = 0x8002; // The system dialog class.
    frame.title = r.field(false);
    if (frame.style & 0x40) { // DS_SETFONT
        auto& font = result.font.emplace();
        auto points = r.get<Short>();
        if (points > 1024 && points != 0x7fff) throw Invalid{};
        if (points && points != 0x7fff) font.attr.height = -Units::scale(points, 96, 72);
        if (extended) {
            font.attr.weight = r.get<Short>();
            font.attr.italic = r.get<std::uint8_t>();
            font.attr.charset = r.get<std::uint8_t>();
        }
        auto family = r.field(false);
        if (family) {
            std::u16string name;
            while (auto ch = memory.read<char16_t>(family + 2 * name.size())) {
                if (name.size() >= 31) break;
                name.push_back(ch);
            }
            gdi::set_family<char16_t>(font, name);
        }
        const auto m = offscreen::metrics(gdi::style(font));
        result.units = {std::max(1, m.average), std::max(1, m.ascent + m.descent)};
    }
    result.items.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        r.advance((-r.cursor) & 3);
        auto& item = result.items.emplace_back();
        if (extended) {
            r.advance(4); // help ID
            item.extended = r.get<Word>();
            item.style = r.get<Word>();
        } else {
            item.style = r.get<Word>();
            item.extended = r.get<Word>();
        }
        r.dimensions(item);
        item.id = extended ? r.get<Word>() : r.get<Short>();
        item.klass = r.field(true);
        // A resource ordinal stays where it is: the window procedure finds
        // the marker 0xffff and the ordinal at CREATESTRUCT.lpszName.
        const auto at = r.cursor;
        item.title = r.field(true);
        if (item.title && item.title <= 0xffff) item.title = at;
        else if (!item.title && memory.read<Short>(at) == 0xffff) item.title = at;
        if (!item.klass) throw Invalid{};
        auto bytes = r.get<Short>();
        if (bytes) {
            // Standard items count the size WORD itself. Extended items
            // count only the initialization bytes following the WORD.
            if (!extended && bytes < 2) throw Invalid{};
            item.data = r.cursor;
            r.advance(extended ? bytes : bytes - 2);
        }
    }
    result.end = r.cursor;
    return result;
}

inline std::optional<Word> integer(std::u16string_view text, bool sign) {
    auto pos = text.find_first_not_of(u" \t\r\n");
    if (pos == text.npos) return {};
    const bool negative = sign && text[pos]==u'-';
    if (negative || text[pos]==u'+') ++pos;
    if (pos==text.size() || text[pos]<u'0' || text[pos]>u'9') return {};
    const Word limit = !sign ? UINT32_MAX : negative ? 0x80000000u : 0x7fffffffu;
    Word value{};
    // Stop at the first nondecimal character. Check before multiplying so
    // neither a long digit string nor INT_MIN invokes signed overflow.
    for (; pos<text.size() && text[pos]>=u'0' && text[pos]<=u'9'; ++pos) {
        const Word digit=text[pos]-u'0';
        if (value>(limit-digit)/10) return {};
        value=value*10+digit;
    }
    return negative ? 0u-value : value;
}

} // namespace transmute::win64::dialogs
