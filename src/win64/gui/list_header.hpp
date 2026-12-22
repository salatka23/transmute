#pragma once

#include "win64/gui/bitmaps.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <utility>
#include <vector>

namespace transmute::win64::lists {
using Word = std::uint32_t;
using Text = std::u16string;
using offscreen::Rect;

inline Text read_text(Call& c, Va source, bool wide) {
    if (!source) return {};
    return wide ? c.wide(source) : acp::decode(c.narrow(source));
}

inline unsigned copy_text(Call& c, Va dest, int capacity, const Text& text, bool wide) {
    if (!dest || capacity <= 0) return 0;
    if (wide) {
        auto n = std::min(text.size(), std::size_t(capacity - 1));
        if (n) c.memory.write(dest, text.data(), 2*n);
        c.memory.write(dest + 2*n, char16_t{});
        return unsigned(n);
    }
    const auto bytes = utf8(text);
    auto n = std::min(bytes.size(), std::size_t(capacity - 1));
    while (n && n < bytes.size() && (bytes[n] & 0xc0) == 0x80) --n;
    if (n) c.memory.write(dest, bytes.data(), n);
    c.memory.write(dest + n, std::uint8_t{});
    return unsigned(n);
}

// LVCOLUMN and HDITEM describe a single shared column. Storage is in logical
// order. The order array maps display positions to logical column indices.
struct Header {
    static constexpr int height = 20;
    static constexpr int column_limit = 4096;
    static constexpr int width_limit = 65535;
    struct Column {
        int width{80}, format{}, sub{}, image{-1}, minimum{}, normal{}, ideal{};
        Text text;
        Va data{}, bitmap{};
    };
    std::vector<Column> columns;
    std::vector<int> order;
    Va hwnd{}, images{};
    bool changed{}, unicode{true};

    int count() const { return int(columns.size()); }
    bool valid(int i) const { return i >= 0 && i < count(); }
    int position(int index) const {
        return int(std::find(order.begin(), order.end(), index) - order.begin());
    }
    Rect rect(int index) const {
        int x = 0;
        for (auto i : order) {
            if (i == index) return {x, 0, x + columns[i].width, height};
            x += columns[i].width;
        }
        return {};
    }
    int total() const {
        int width = 0;
        for (auto& col : columns) width += col.width;
        return width;
    }
    void draw(offscreen::Surface& canvas, Rect area, offscreen::Style style) const {
        canvas.fill(area, 0xf0f0f0);
        int x = 0;
        for (auto i : order) {
            if (x >= area.right) break;
            auto& col = columns[i];
            auto right = x + col.width;
            if (right > x) {
                Rect clip{x, 0, right-1, area.bottom};
                canvas.text(std::array{clip}, x+3, 2, col.text, 0, 0xf0f0f0, false, style);
                canvas.fill({right-1,0,right,area.bottom}, 0xbfbfbf);
            }
            x = right;
        }
        canvas.present();
    }
    bool ordering(Call& c, int length, Va buffer, bool set) {
        if (length != count() || !buffer) return false;
        if (!length) return true;
        if (!set) {
            c.memory.write(buffer, order.data(), order.size()*sizeof(int));
            return true;
        }
        std::vector<int> next(order.size());
        std::vector<bool> used(order.size());
        c.memory.read(buffer, next.data(), next.size()*sizeof(int));
        for (auto x : next) {
            if (!valid(x) || used[x]) return false;
            used[x] = true;
        }
        order.swap(next);
        changed = true;
        return true;
    }
    bool erase(int i) {
        if (!valid(i)) return false;
        std::erase(order, i);
        for (auto& item : order) if (item > i) --item;
        columns.erase(columns.begin()+i);
        changed = true;
        return true;
    }
    bool set_width(int index, int width) {
        if (!valid(index) || width < 0 || width > width_limit) return false;
        columns[index].width = std::max(width, columns[index].minimum);
        changed = true;
        return true;
    }

    // Only read or write fields selected by the mask; applications use
    // different SDK revisions and the trailing fields can be absent.
    Va item(Call& c, int i, Va p, bool list, bool wide, bool insert, bool get) {
        const auto failure = insert ? Va(-1) : 0;
        if (!p || i < 0 || (insert ? count() >= column_limit : !valid(i))) return failure;
        if (insert) i = std::min(i, count());
        auto col = insert ? Column{} : columns[i];
        const auto mask = c.memory.read<Word>(p);
        int display = insert ? i : position(i);
        auto field = [&](unsigned bit, unsigned offset, auto& value) {
            if (!(mask & bit)) return;
            if (get) c.memory.write(p + offset, value);
            else value = c.memory.read<std::remove_reference_t<decltype(value)>>(p + offset);
        };
        field(list ? 2 : 1, list ? 8 : 4, col.width);
        if (mask & (list ? 4 : 2)) {
            const auto buffer = c.memory.read<Va>(p + (list ? 16 : 8));
            if (get) copy_text(c, buffer, c.memory.read<int>(p + 24), col.text, wide);
            else if (buffer == Va(-1)) return failure;
            else col.text = read_text(c, buffer, wide);
        }
        if (list) {
            int format = col.format & 0x1e03;
            field(1, 4, format);
            if (!get && (mask & 1)) col.format = (col.format & ~0x1e03) | (format & 0x1e03);
            if (!get && (mask & 4)) col.format |= 0x4000; // HDF_STRING
            field(8, 28, col.sub);
            field(16, 32, col.image);
            field(32, 36, display);
            field(64, 40, col.minimum);
            field(128, 44, col.normal);
            field(256, 48, col.ideal);
        } else {
            field(4, 28, col.format);
            field(8, 32, col.data);
            field(16, 16, col.bitmap);
            field(32, 40, col.image);
            field(128, 44, display);
        }
        if (get) return 1;
        if (display < 0 || display >= count() + int(insert) ||
            col.width < 0 || col.width > width_limit || col.minimum < 0 || col.minimum > width_limit)
            return failure;
        col.width = std::max(col.minimum, col.width);
        if (insert) {
            columns.insert(columns.begin()+i, std::move(col));
            for (auto& x : order) if (x >= i) ++x;
        } else {
            columns[i] = std::move(col);
            std::erase(order, i);
        }
        order.insert(order.begin()+display, i);
        changed = true;
        return insert ? Va(i) : 1;
    }

    std::optional<Va> message(Call& c, Word id, Va first, Va second, Rect area) {
        const int i = int(first);
        switch (id) {
        case 0x1200: return count();
        case 0x1201: case 0x120a: return item(c,i,second,false,id==0x120a,true,false);
        case 0x1202: return erase(i);
        case 0x1203: case 0x120b: return item(c,i,second,false,id==0x120b,false,true);
        case 0x1204: case 0x120c: return item(c,i,second,false,id==0x120c,false,false);
        case 0x1205: { // HDM_LAYOUT
            struct WindowPos { Va hwnd, after; int x,y,width,height; Word flags,pad; };
            if (!second) return 0;
            auto bounds = c.memory.read<Va>(second);
            auto pos = c.memory.read<Va>(second+8);
            if (!bounds || !pos) return 0;
            auto r = c.memory.read<Rect>(bounds);
            if (r.right < r.left || std::int64_t(r.right)-r.left > 0x7fffffff ||
                r.top > 0x7fffffff-height) return 0;
            c.memory.write(pos, WindowPos{hwnd,0,r.left,r.top,r.right-r.left,height,0x14,0});
            r.top += height;
            c.memory.write(bounds, r);
            return 1;
        }
        case 0x1206: { // HDM_HITTEST
            if (!second) return Va(-1);
            auto x=c.memory.read<int>(second), y=c.memory.read<int>(second+4);
            Word flags=1;
            int index=-1, left=0;
            if (area.contains(x,y)) for (auto j : order) {
                left += columns[j].width;
                if (x < left) { index=j; flags=x>=left-3 ? 4 : 2; break; }
            }
            c.memory.write(second+8,flags);
            c.memory.write(second+12,index);
            return index;
        }
        case 0x1207:
            if (!valid(i) || !second) return 0;
            c.memory.write(second, rect(i));
            return 1;
        case 0x1208: changed=true; return std::exchange(images,second);
        case 0x1209: return images;
        case 0x120f: return valid(i) ? order[i] : -1;
        case 0x1211: case 0x1212: return ordering(c,i,second,id==0x1212);
        case 0x2005: return std::exchange(unicode,first!=0);
        case 0x2006: return unicode;
        default: return {};
        }
    }
};
} // namespace transmute::win64::lists
