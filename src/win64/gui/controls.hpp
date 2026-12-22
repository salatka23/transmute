#pragma once

#include "win64/gui/bitmaps.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

namespace transmute::win64::controls {

using offscreen::Rect;
using offscreen::Size;
using Word = std::uint32_t;

inline Word dimensions(Size size) {
    return (Word(size.width) & 0xffff) | (Word(size.height) << 16);
}

inline Size extent(Va value) {
    return {int(value & 0xffff), int((value >> 16) & 0xffff)};
}

struct Tabs {
    struct Info {
        Word mask, state, state_mask, pad;
        Va text;
        int capacity, image;
        Va data;
    };
    static_assert(sizeof(Info) == 40);

    struct Item {
        Word state{};
        int image{-1};
        Va data{};
        std::u16string text;
    };
    std::vector<Item> items;
    int selected{-1}, focus{-1};
    Size size{96, 24};
    Word extended{};
    Va list{}, tips{};
    // The last message changed what the control draws. Queries must not
    // repaint: a program that paints the control itself sends them between
    // BeginPaint and EndPaint, and would never stop painting.
    bool dirty{};

    Rect rect(int index) const {
        return {size.width * index, 0, size.width * (index + 1), size.height};
    }

    std::optional<Va> message(Call& c, Word id, Va first, Va second) {
        const auto index = int(first);
        const auto count = int(items.size());
        const bool valid = index >= 0 && index < count;
        switch (id) {
        case 0x1302: return list;
        case 0x1303: dirty = true; return std::exchange(list, second);
        case 0x1304: return count;
        case 0x1308: // TCM_DELETEITEM
            if (!valid) return 0;
            dirty = true;
            items.erase(items.begin() + index);
            if (selected == index) selected = -1;
            else if (selected > index) --selected;
            if (focus == index) focus = -1;
            else if (focus > index) --focus;
            return 1;
        case 0x1309:
            dirty = !items.empty();
            items.clear();
            selected = focus = -1;
            return 1;
        case 0x130a:
            if (!valid || !second) return 0;
            c.memory.write(second, rect(index));
            return 1;
        case 0x130b: return selected;
        case 0x130c: { // TCM_SETCURSEL does not notify the parent.
            if (!valid && index != -1) return Va(-1);
            focus = index;
            dirty = selected != index;
            return std::exchange(selected, index);
        }
        case 0x130d: { // TCM_HITTEST
            if (!second) return Va(-1);
            auto x = c.memory.read<int>(second), y = c.memory.read<int>(second + 4);
            bool inside = x >= 0 && y >= 0 && y < size.height && x / size.width < count;
            c.memory.write(second + 8, inside ? 4u : 1u);
            return inside ? x / size.width : Va(-1);
        }
        case 0x1328: { // TCM_ADJUSTRECT
            if (!second) return 0;
            auto r = c.memory.read<Rect>(second);
            auto delta = first ? -2u : 2u;
            r.left = int(Word(r.left) + delta);
            r.top = int(Word(r.top) + delta + (first ? -Word(size.height) : Word(size.height)));
            r.right = int(Word(r.right) - delta);
            r.bottom = int(Word(r.bottom) - delta);
            c.memory.write(second, r);
            return 0;
        }
        case 0x1329: {
            auto next = extent(second);
            if (next.width > 8192 || next.height > 8192) return 0;
            auto old = size;
            if (next.width) size.width = next.width;
            if (next.height) size.height = next.height;
            dirty = dimensions(old) != dimensions(size);
            return dimensions(old);
        }
        case 0x132c: return count ? 1 : 0;
        case 0x132d: return tips;
        case 0x132e: tips = first; return 0;
        case 0x132f: return focus;
        case 0x1330: if (valid) focus = index; return 0;
        case 0x1333:
            if (!valid) return 0;
            if (second) items[index].state |= 2;
            else items[index].state &= ~2u;
            return 1;
        case 0x1334: {
            const Word mask = first ? Word(first) : ~Word{};
            return std::exchange(extended, (extended & ~mask) | (Word(second) & mask));
        }
        case 0x1335: return extended;
        case 0x133c: { // TCM_GETITEMW
            if (!valid || !second) return 0;
            auto info = c.memory.read<Info>(second);
            const auto& item = items[index];
            if (info.mask & 1 && info.text && info.capacity > 0) {
                auto length = std::min(item.text.size(), std::size_t(info.capacity - 1));
                if (length) c.memory.write(info.text, item.text.data(), length * 2);
                c.memory.write(info.text + length * 2, char16_t{});
            }
            if (info.mask & 2) info.image = item.image;
            if (info.mask & 8) info.data = item.data;
            if (info.mask & 16) info.state = item.state & info.state_mask;
            c.memory.write(second, info);
            return 1;
        }
        case 0x133d: case 0x133e: { // TCM_SETITEMW / TCM_INSERTITEMW
            const bool insert = id == 0x133e;
            if (!second || (insert ? index < 0 || count == 65535 : !valid)) return insert ? Va(-1) : 0;
            const auto info = c.memory.read<Info>(second);
            auto item = insert ? Item{} : items[index];
            if (info.mask & 1) item.text = info.text && info.text != Va(-1) ? c.wide(info.text) : std::u16string{};
            if (info.mask & 2) item.image = info.image;
            if (info.mask & 8) item.data = info.data;
            if (info.mask & 16) item.state = (item.state & ~info.state_mask) | (info.state & info.state_mask);
            dirty = true;
            if (!insert) { items[index] = std::move(item); return 1; }
            const auto at = std::min(index, count);
            items.insert(items.begin() + at, std::move(item));
            if (!count) focus = selected = 0;
            else {
                if (selected >= at) ++selected;
                if (focus >= at) ++focus;
            }
            return at;
        }
        default: return std::nullopt;
        }
    }

    void draw(offscreen::Surface& surface, Rect area, gdi::Bitmaps& images) const {
        surface.fill(area, 0xf0f0f0);
        for (int i = 0; i < int(items.size()); ++i) {
            auto r = rect(i);
            if (r.left >= area.right) break;
            auto color = i == selected ? 0xffffffu : 0xe7e7e7u;
            surface.fill({r.left + 1, 1, r.right - 1, r.bottom}, color);
            const auto& item = items[i];
            int x = r.left + 4;
            if (auto icon = images.item_size(list, item.image)) {
                images.draw_item(list, item.image, surface, x, (r.bottom - icon->height) / 2);
                x += icon->width + 4;
            }
            surface.text(std::array{r}, x, 3, item.text, 0, color, false);
        }
        surface.present();
    }
};

struct Toolbar {
    struct Button {
        int image, command;
        std::uint8_t state, style, reserved[6];
        Va data, text;
    };
    static_assert(sizeof(Button) == 32);
    std::vector<Button> buttons;
    Va list{}, hot{}, disabled{}, tips{}, owned_list{};
    Word style{}, extended{};
    Size size{24, 22}, image_size{16, 16}, padding{7, 6};
    int hot_item{-1};
    bool dirty{}; // see Tabs::dirty

    int find(int command) const {
        auto at = std::ranges::find(buttons, command, &Button::command);
        return at == buttons.end() ? -1 : int(at - buttons.begin());
    }

    int width(const Button& button) const {
        if (button.state & 8) return 0;
        if (!(button.style & 1)) return size.width;
        return button.image > 0 && button.image <= 8192 ? button.image : 8;
    }

    Rect rect(int index) const {
        int left = 0;
        for (int i = 0; i < index; ++i) left += width(buttons[i]);
        return {left, 0, left + width(buttons[index]), size.height};
    }

    std::optional<Va> message(Call& c, Word id, Va first, Va second) {
        const auto index = int(first);
        const auto count = int(buttons.size());
        const bool valid = index >= 0 && index < count;
        if ((id >= 0x401 && id <= 0x406) || (id >= 0x409 && id <= 0x40e) ||
            id == 0x411 || id == 0x412 || id == 0x42c) {
            const auto at = find(index);
            if (at < 0) return id == 0x412 || id == 0x42c ? Va(-1) : 0;
            auto& button = buttons[at];
            if (id == 0x411) {
                dirty = std::exchange(button.state, std::uint8_t(second)) != button.state;
                return 1;
            }
            if (id == 0x412) return button.state;
            if (id == 0x42c) return button.image;
            constexpr Word bits[]{4,1,2,8,16,128};
            const auto flag = bits[(id - 0x401) % 8];
            if (id >= 0x409) return (button.state & flag) != 0;
            const auto old = button.state;
            if (second & 0xffff) button.state |= flag;
            else button.state &= ~flag;
            dirty = old != button.state;
            return 1;
        }
        switch (id) {
        case 0x414: case 0x444: { // TB_ADDBUTTONSA/W
            if (first > 65535 - buttons.size() || (first && !second)) return 0;
            std::vector<Button> incoming(first);
            if (first) c.memory.read(second, incoming.data(), first * sizeof(Button));
            buttons.insert(buttons.end(), incoming.begin(), incoming.end());
            dirty = true;
            return 1;
        }
        case 0x415: case 0x443: // TB_INSERTBUTTONA/W
            if (!second || index < 0 || count == 65535) return 0;
            buttons.insert(buttons.begin() + std::min(index, count), c.memory.read<Button>(second));
            dirty = true;
            return 1;
        case 0x416:
            if (!valid) return 0;
            buttons.erase(buttons.begin() + index);
            dirty = true;
            return 1;
        case 0x417:
            if (!valid || !second) return 0;
            c.memory.write(second, buttons[index]);
            return 1;
        case 0x418: return count;
        case 0x419: return find(index);
        case 0x41d: case 0x433: {
            auto at = id == 0x433 ? find(index) : valid ? index : -1;
            if (at < 0 || !second || !width(buttons[at])) return 0;
            c.memory.write(second, rect(at));
            return 1;
        }
        case 0x41e: return first == sizeof(Button);
        case 0x41f: case 0x420: {
            auto next = extent(second);
            if (!next.width || next.width > 8192 || !next.height || next.height > 8192) return 0;
            dirty = true;
            if (id == 0x41f) size = next;
            else image_size = next;
            return 1;
        }
        case 0x423: return tips;
        case 0x424: tips = first; return 0;
        case 0x428: return 1;
        case 0x430: dirty = true; return std::exchange(list, second);
        case 0x431: return list;
        case 0x434: dirty = true; return std::exchange(hot, second);
        case 0x435: return hot;
        case 0x436: dirty = true; return std::exchange(disabled, second);
        case 0x437: return disabled;
        case 0x438: dirty = style != Word(second); style = Word(second); return 0;
        case 0x439: return style;
        case 0x43a: return dimensions(size);
        case 0x447: return hot_item;
        case 0x448:
            dirty = hot_item != (valid ? index : -1);
            return std::exchange(hot_item, valid ? index : -1);
        case 0x453: {
            if (!second) return 0;
            int total{};
            for (const auto& button : buttons) total += width(button);
            c.memory.write(second, Size{total, size.height});
            return 1;
        }
        case 0x454: dirty = extended != Word(second); return std::exchange(extended, Word(second));
        case 0x455: return extended;
        case 0x456: return dimensions(padding);
        case 0x457: dirty = true; return dimensions(std::exchange(padding, extent(second)));
        default: return std::nullopt;
        }
    }

    void draw(offscreen::Surface& surface, Rect area, gdi::Bitmaps& images) const {
        surface.fill(area, 0xf0f0f0);
        int x{};
        for (int i = 0; i < int(buttons.size()) && x < area.right; ++i) {
            const auto& button = buttons[i];
            const auto w = width(button);
            if (!w) continue;
            if (button.style & 1) {
                surface.fill({x + w / 2, 2, x + w / 2 + 1, size.height - 2}, 0xaaaaaa);
            } else {
                if (button.state & 3) surface.fill({x, 0, x + w, size.height}, 0xe9c99d);
                Va source = !(button.state & 4) && disabled ? disabled : hot_item == i && hot ? hot : list;
                if (auto icon = images.item_size(source, button.image))
                    images.draw_item(source, button.image, surface,
                                     x + (w - icon->width) / 2, (size.height - icon->height) / 2);
            }
            x += w;
        }
        surface.present();
    }
};

} // namespace transmute::win64::controls
