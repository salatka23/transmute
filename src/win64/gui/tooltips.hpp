#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <vector>

namespace transmute::win64::controls {

struct Tooltips {
    using Word = std::uint32_t;
    using Rect = offscreen::Rect;
    struct Info {
        Word size{}, flags{};
        Va hwnd{}, id{};
        Rect area{};
        Va instance{}, text{}, data{}, reserved{};
    };
    static_assert(sizeof(Info) == 72);
    struct Tool {
        Info info;
        std::u16string text;
    };
    std::vector<Tool> tools;
    std::optional<std::size_t> current;
    bool enabled{true};
    int max_width{-1}, x{}, y{};
    Rect margin{2, 2, 2, 2};
    Word background{0xe1ffff}, ink{};
    std::array<int, 4> delays{0, 100, 5000, 500};
    std::u16string title;

    static bool read(Call& c, Va address, Info& info) {
        if (!address) return false;
        auto size = c.memory.read<Word>(address);
        if (size != 56 && size != 64 && size != 72) return false;
        c.memory.read(address, &info, size);
        return true;
    }

    static void copy(Call& c, Va dest, std::u16string_view text, unsigned limit = 80) {
        if (dest <= 65535 || dest == Va(-1) || !limit) return;
        auto count = std::min<std::size_t>(text.size(), limit - 1);
        if (count) c.memory.write(dest, text.data(), 2 * count);
        c.memory.write(dest + 2 * count, char16_t{});
    }

    static std::u16string label(Call& c, Va address) {
        if (address <= 65535 || address == Va(-1)) return {};
        return c.wide(address);
    }

    void draw(offscreen::Surface& surface, Rect area) const {
        surface.fill(area, background);
        if (enabled && current) {
            auto line = margin.top;
            if (!title.empty()) {
                surface.text(std::array{area}, margin.left, line, title, ink, background, false, {-13,700});
                line += 17;
            }
            surface.text(std::array{area}, margin.left, line, tools[*current].text, ink, background, false);
        }
        surface.present();
    }

    std::optional<Va> message(Call& c, Word id, Va first, Va second, offscreen::Surface& surface) {
        switch (id) {
        case 0x401: enabled = first != 0; if (!enabled) current.reset(); return 0;
        case 0x403: { // TTM_SETDELAYTIME
            const int ms = std::int16_t(second);
            if (!first) {
                int initial = ms < 0 ? 500 : ms;
                delays = {0, initial / 5, initial * 10, initial};
            } else if (first < delays.size()) {
                constexpr int defaults[]{0, 100, 5000, 500};
                delays[first] = ms < 0 ? defaults[first] : ms;
            }
            return 0;
        }
        case 0x40d: return tools.size();
        case 0x412: x = std::int16_t(second); y = std::int16_t(second >> 16); return 0;
        case 0x413: background = Word(first) & 0xffffff; return 0;
        case 0x414: ink = Word(first) & 0xffffff; return 0;
        case 0x415: return first < delays.size() ? delays[first] : 0;
        case 0x416: return background;
        case 0x417: return ink;
        case 0x418: return std::exchange(max_width, int(second));
        case 0x419: return max_width;
        case 0x41a:
            if (second) {
                auto r = c.memory.read<Rect>(second);
                auto cap = [](int v) { return std::clamp(v, 0, 8192); };
                margin = {cap(r.left), cap(r.top), cap(r.right), cap(r.bottom)};
            }
            return 0;
        case 0x41b: if (second) c.memory.write(second, margin); return 0;
        case 0x41c: current.reset(); return 0;
        case 0x41d: return 0;
        case 0x421: title = label(c, second); return 1;
        case 0x422: if (enabled && !tools.empty()) current = 0; return 0;
        case 0x43b:
            if (!current) return 0;
            if (!second) return 1;
            break;
        case 0x411: case 0x41e: case 0x432: case 0x433: case 0x434: case 0x435:
        case 0x436: case 0x438: case 0x439: case 0x43a: break;
        default: return {};
        }
        Info info;
        if (!read(c, second, info)) return 0;
        auto where = std::ranges::find_if(tools, [&](const Tool& item) {
            return item.info.hwnd == info.hwnd && item.info.id == info.id;
        });
        auto pos = std::size_t(where - tools.begin());
        if (id == 0x432) { // TTM_ADDTOOLW
            if (pos != tools.size() || tools.size() >= 65535) return 0;
            tools.push_back({info, label(c, info.text)});
            return 1;
        }
        if (id == 0x43a) pos = first;
        if (id == 0x43b) pos = *current;
        if (pos >= tools.size()) return 0;
        auto& item = tools[pos];
        switch (id) {
        case 0x411:
            if (first && enabled) current = pos;
            else if (current == pos) current.reset();
            return 0;
        case 0x41e: {
            auto size = surface.measure(item.text);
            int width = size.width + margin.left + margin.right;
            if (max_width > 0) width = std::min(width, max_width);
            return (Word(width) & 0xffff) | (Word(size.height + margin.top + margin.bottom) << 16);
        }
        case 0x433:
            if (current == pos) current.reset();
            else if (current && *current > pos) --*current;
            tools.erase(tools.begin() + pos);
            return 0;
        case 0x434: item.info.area = info.area; return 0;
        case 0x436: item = {info, label(c, info.text)}; return 0;
        case 0x438: copy(c, info.text, item.text, first ? Word(first) : 80); return 0;
        case 0x439:
            item.text = label(c, info.text);
            item.info.instance = info.instance;
            item.info.text = info.text;
            return 0;
        default: {
            auto result = item.info;
            result.size = info.size;
            result.text = info.text;
            if (item.info.text == Va(-1)) result.text = Va(-1);
            else copy(c, result.text, item.text);
            c.memory.write(second, &result, result.size);
            return 1;
        }
        }
    }
};

} // namespace transmute::win64::controls
