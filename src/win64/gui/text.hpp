#pragma once

#include "win64/gui/bitmaps.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <vector>

namespace transmute::win64::gdi {

// TextOut, ExtTextOut and DrawText share CoreText shaping but have separate
// placement rules. The former use DC alignment; DrawText uses its rectangle.
struct Text {
    using Word = std::uint32_t;
    using Rect = offscreen::Rect;
    using Size = offscreen::Size;
    using Region = std::vector<Rect>;

    Target dst;
    Bitmaps& bitmaps;
    offscreen::Style style;
    bool opaque;
    Word align;
    int& current_x;
    int& current_y;

    static int add(int a, int b) { return int(Word(a) + Word(b)); }
    static int sub(int a, int b) { return int(Word(a) - Word(b)); }

    Region clipping(Rect box, bool clip) const {
        Region result;
        for (auto r : dst.clip) {
            if (clip) {
                r = {std::max(r.left, box.left), std::max(r.top, box.top),
                     std::min(r.right, box.right), std::min(r.bottom, box.bottom)};
            }
            if (!r.empty()) result.push_back(r);
        }
        return result;
    }

    void paint(const Region& clip, int x, int y, std::u16string_view text) {
        dst.surface->text(clip, x, y, text, dst.ink, dst.background, opaque, style);
    }

    void sync(const Region& clip, bool publish) {
        for (auto r : clip) {
            if (publish) bitmaps.publish(dst.bitmap, r);
            else bitmaps.prepare(dst.bitmap, r);
        }
    }

    Va output(Call& c, bool wide, bool extended) {
        Word flags = extended ? Word(c.arg(3)) : 0;
        Va rect = extended ? c.arg(4) : 0;
        Va ptr = c.arg(extended ? 5 : 3);
        Word count = Word(c.arg(extended ? 6 : 4));
        Va spacing = extended ? c.arg(7) : 0;
        if ((count && !ptr) || count > (extended ? 8192u : 65535u) || ((flags & 6) && !rect)) {
            c.error(87);
            return 0;
        }
        if (flags & 0x10) { c.error(50); return 0; } // ETO_GLYPH_INDEX
        Rect box{};
        if (flags & 6) {
            box = c.memory.read<Rect>(rect);
            if (!dst.mapping.rectangle(box)) { c.error(534); return 0; }
        }
        auto clip = clipping(box, flags & 4);
        std::u16string text;
        std::string bytes;
        if (wide) {
            text.resize(count);
            if (count) c.memory.read(ptr, text.data(), 2 * count);
        } else {
            bytes.resize(count);
            if (count) c.memory.read(ptr, bytes.data(), count);
            text = utf16(bytes);
        }

        // ETO_PDY carries X/Y pairs. An ANSI advance array is indexed by
        // encoded bytes, while a wide array is indexed by UTF-16 code units.
        std::vector<Size> steps;
        auto measured = dst.surface->measure(text, style);
        Size advance{measured.width, 0};
        if (spacing && count) {
            bool pairs = flags & 0x2000;
            std::vector<int> raw(count * (pairs ? 2 : 1));
            c.memory.read(spacing, raw.data(), raw.size() * sizeof(int));
            steps.resize(text.size());
            advance = {};
            std::size_t offset{};
            for (std::size_t pos = 0; pos < text.size(); ++pos) {
                auto lead = unsigned(text[pos]);
                bool pair = lead >= 0xd800 && lead < 0xdc00 && pos + 1 < text.size();
                unsigned n = wide ? (pair ? 2 : 1) : lead < 128 ? 1 : lead < 2048 ? 2 : pair ? 4 : 3;
                for (unsigned j = 0; j < n; ++j) {
                    steps[pos].width = add(steps[pos].width, raw.at(offset++));
                    if (pairs) steps[pos].height = add(steps[pos].height, raw.at(offset++));
                }
                advance.width = add(advance.width, steps[pos].width);
                advance.height = add(advance.height, steps[pos].height);
                if (pair) ++pos;
            }
        }
        Point start{align & 1 ? current_x : int(c.arg(1)), align & 1 ? current_y : int(c.arg(2))};
        if (!dst.mapping.device(start)) { c.error(534); return 0; }
        auto [x, y] = start;
        if ((align & 6) == 2) x = sub(x, advance.width);
        if ((align & 6) == 6) x = sub(x, advance.width / 2);
        if ((align & 0x18) == 8) y = sub(y, measured.height);
        if ((align & 0x18) == 0x18) y = sub(y, offscreen::metrics(style).ascent);
        sync(clip, false);
        if (flags & 2) // ETO_OPAQUE fills even when the string is empty.
            for (auto r : clipping(box, true)) dst.surface->fill(r, dst.background);
        if (steps.empty()) paint(clip, x, y, text);
        else {
            std::u16string_view view(text);
            for (std::size_t i = 0; i < text.size();) {
                bool pair = text[i] >= 0xd800 && text[i] < 0xdc00 && i + 1 < text.size();
                paint(clip, x, y, view.substr(i, pair ? 2 : 1));
                x = add(x, steps[i].width);
                y = add(y, steps[i].height);
                i += pair ? 2 : 1;
            }
        }
        sync(clip, true);
        if ((align & 1) && (align & 6) != 6) {
            current_x = align & 2 ? sub(current_x, advance.width) : add(current_x, advance.width);
            current_y = align & 2 ? sub(current_y, advance.height) : add(current_y, advance.height);
        }
        return 1;
    }

    struct Params { Word size; int tab, left, right; Word drawn; };
    static_assert(sizeof(Params) == 20);

    Va formatted(Call& c, bool extended) {
        auto ptr = c.arg(1);
        auto count = int(c.arg(2));
        auto flags = Word(c.arg(4));
        auto extra = extended ? c.arg(5) : 0;
        if (!ptr || !c.arg(3) || count < -1 || count > 65535) return 0;
        auto box = c.memory.read<Rect>(c.arg(3));
        Params params{};
        if (extra) {
            params = c.memory.read<Params>(extra);
            if (params.size != sizeof(Params)) return 0;
        }
        std::u16string raw;
        if (count == -1) raw = c.wide(ptr, 65536);
        else if (count) {
            raw.resize(count);
            c.memory.read(ptr, raw.data(), count * 2);
        }
        if (extra) {
            params.drawn = Word(raw.size());
            c.memory.write(extra, params);
        }
        const bool single = flags & 0x20, calculate = flags & 0x400;
        // DT_CALCRECT returns logical coordinates and does not draw.
        if (!calculate && !dst.mapping.rectangle(box)) { c.error(534); return 0; }
        std::u16string text;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            auto ch = raw[i];
            if (ch == '&' && !(flags & 0x800)) {
                if (i + 1 == raw.size() || raw[i + 1] != '&') continue;
                ++i;
            }
            if (ch == '\t' && (flags & 0x40)) {
                auto n = params.tab > 0 && params.tab <= 64 ? params.tab : 8;
                text.append(n - text.size() % n, u' ');
                continue;
            }
            if (ch == '\r' || ch == '\n') {
                if (ch == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
                ch = single ? u' ' : u'\n';
            }
            text.push_back(ch);
        }
        if (text.empty()) return 0;
        auto left = add(box.left, params.left), right = sub(box.right, params.right);
        const auto limit = sub(right, left);
        int height = dst.surface->measure(u"M", style).height;
        if (flags & 0x2000) height += offscreen::metrics(style).leading;
        std::vector<std::pair<std::u16string_view, int>> lines;
        int widest{};
        auto push = [&](std::u16string_view line) {
            auto w = line.empty() ? 0 : dst.surface->measure(line, style).width;
            lines.emplace_back(line, w);
            widest = std::max(widest, w);
        };
        std::u16string_view rest(text);
        while (!rest.empty()) {
            auto end = rest.find(u'\n');
            auto line = rest.substr(0, end);
            if (!single && (flags & 16) && limit > 0 && !line.empty()) {
                std::vector<int> advances(line.size());
                dst.surface->measure(line, style, advances);
                std::size_t start{}, space{};
                for (std::size_t i = 0; i < line.size(); ++i) {
                    if (line[i] == ' ') space = i;
                    int width = advances[i] - (start ? advances[start - 1] : 0);
                    if (width > limit && space > start) {
                        push(line.substr(start, space - start));
                        start = space + 1;
                    }
                }
                line.remove_prefix(start);
            }
            push(line);
            if (end == rest.npos) break;
            rest.remove_prefix(end + 1);
        }
        int total = int(lines.size()) * height;
        if (calculate) {
            box.right = add(add(left, widest), params.right);
            box.bottom = add(box.top, total);
            c.memory.write(c.arg(3), box);
            return total;
        }
        auto clip = clipping(box, !(flags & 0x100));
        sync(clip, false);
        int y = box.top;
        if (single && (flags & 4)) y = add(y, sub(sub(box.bottom, box.top), total) / 2);
        else if (single && (flags & 8)) y = sub(box.bottom, total);
        for (const auto& [line, width] : lines) {
            int x = left;
            if (flags & 1) x = add(x, sub(limit, width) / 2);
            else if (flags & 2) x = sub(right, width);
            paint(clip, x, y, line);
            y = add(y, height);
        }
        sync(clip, true);
        return total;
    }
};

} // namespace transmute::win64::gdi
