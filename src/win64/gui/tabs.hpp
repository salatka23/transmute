#pragma once

#include "win64/gui/message_acp.hpp"
#include "win64/gui/pictures.hpp"

#include <cstring>

namespace transmute::win64::controls {

// SysTabControl32: tabs or buttons in one or more rows, on any side.
class Tabs final : public Control {
    enum : Word { // TCS_*
        bottom = 2, multiselect = 4, flat = 8, force_icon = 0x10, force_label = 0x20, vertical = 0x80, as_buttons = 0x100,
        multiline = 0x200, fixed = 0x400, ragged = 0x800, focus_on_down = 0x1000, owner_draw = 0x2000, tooltips = 0x4000,
        focus_never = 0x8000
    };
    enum : int { key_down = -550, changed = -551, changing = -552, focus_changed = -554 };
    enum : Word { pressed = 1, highlighted = 2 }; // TCIS_*

    struct Info { Word mask, state, state_mask, pad; Va text; int capacity, image; }; // TCITEM without lParam
    static_assert(sizeof(Info) == 32);
    struct Item {
        Word state{};
        int image{-1};
        std::u16string text;
        std::vector<std::uint8_t> data;
        Rect place{};       // before scrolling
        int row{};
    };
    std::vector<Item> items;
    int selected{-1}, focused{-1}, first{}, rows{1};
    int width{}, height{};  // TCM_SETITEMSIZE, 0 before it
    int least{-1};          // TCM_SETMINTABWIDTH
    int across{6}, along{3}; // padding
    std::size_t extra{8};
    Word extended{};
    Va list{}, tips{}, scroller{};
    bool unicode{true};

    static constexpr int border = 2;

    bool upright(Host& h) const { return h.style() & vertical; }
    int count() const { return int(items.size()); }
    bool valid(int index) const { return index >= 0 && index < count(); }

    struct Metrics { int height, average; };
    static Metrics metrics(Host& h, Va dc) {
        Scratch page(h.c.memory, 64); // TEXTMETRICW
        if (!h.service("GetTextMetricsW", {dc, page.address})) return {h.line_height(), 7};
        return {h.c.memory.read<int>(page.address), h.c.memory.read<int>(page.address + 20)};
    }

    Extent image_size(Host& h) const {
        if (!list) return {};
        Scratch page(h.c.memory, 8);
        return h.service("ImageList_GetIconSize", {list, page.address, page.address + 4}) ? h.c.memory.read<Extent>(page.address) : Extent{};
    }

    // Places the tabs. A change of the padding alone waits for the next call.
    void arrange(Host& h) {
        const Word style = h.style();
        const auto dc = h.open_dc();
        const auto font = metrics(h, dc);
        const auto image = image_size(h);
        const int minimum = least < 0 ? 6 * font.average + 2 * across : least;
        const int size = height ? height : std::max(font.height, image.height) + 2 * along - 1;
        const bool buttons = style & as_buttons;
        const auto area = h.area();
        const int room = upright(h) ? area.bottom : area.right;
        std::vector<int> widths;
        for (const auto& item : items) {
            if (style & fixed) {
                widths.push_back(std::max(width ? width : width_set ? 0 : 96, list ? image.width + 4 : 0));
                continue;
            }
            int w = item.text.empty() ? 0 : write(h, dc, item.text, {0, 0, 32767, 0}, 0x420).right; // DT_CALCRECT | DT_SINGLELINE
            if (list && item.image >= 0) w += image.width + across;
            widths.push_back(std::max(w + 2 * across, minimum));
        }
        h.close_dc(dc);
        const int gap = buttons ? 3 : 0, start = buttons ? 0 : border;
        int x = start, row = 0;
        std::vector<int> ends;
        for (int i = 0; i < count(); ++i) {
            auto& item = items[std::size_t(i)];
            if ((style & multiline) && x > start && x + widths[std::size_t(i)] > room - start) {
                ends.push_back(x - gap);
                x = start;
                ++row;
            }
            item.row = row;
            item.place = {x, 0, x + widths[std::size_t(i)], size};
            x += widths[std::size_t(i)] + gap;
        }
        ends.push_back(x - gap);
        rows = items.empty() ? 0 : row + 1;
        // Several rows fill the width, unless they are to be ragged.
        if (rows > 1 && !(style & (fixed | ragged)))
            for (int r = 0; r < rows; ++r) {
                const int spare = std::max(0, room - start - ends[std::size_t(r)]);
                const int members = int(std::ranges::count(items, r, &Item::row));
                int at = 0;
                for (auto& item : items)
                    if (item.row == r) {
                        item.place.left += spare * at / members;
                        item.place.right += spare * ++at / members;
                    }
            }
        // The row of the selected tab is next to the display area.
        const int current = valid(selected) && !buttons ? items[std::size_t(selected)].row : rows - 1;
        for (auto& item : items) {
            const int line = rows ? (item.row - current - 1 + 2 * rows) % rows : 0; // 0 is the outermost
            item.place.top = start + line * (size + gap);
            item.place.bottom = item.place.top + size;
            if (style & bottom) {
                const int limit = upright(h) ? area.right : area.bottom;
                item.place.top = limit - start - line * (size + gap) - size;
                item.place.bottom = item.place.top + size;
            }
            if (upright(h)) item.place = {item.place.top, item.place.left, item.place.bottom, item.place.right};
        }
        depth = size;
        scroll_bar(h, !(style & multiline) && x - gap > room);
    }
    int depth{};
    bool width_set{};

    // One row that does not fit gets two arrows that scroll by whole tabs.
    void scroll_bar(Host& h, bool needed) {
        if (!needed) {
            first = 0;
            if (scroller) h.destroy(std::exchange(scroller, 0));
            return;
        }
        const auto area = h.area();
        const auto base = h.on_screen(h.hwnd);
        const int side = std::max(depth, 16), y = h.style() & bottom ? area.bottom - side : 0;
        if (!scroller) scroller = h.create(u"msctls_updown32", 0x54000040, 0, {}, 1); // UDS_HORZ
        if (h.gone() || !scroller) return;
        h.place(scroller, {base.left + area.right - 2 * side, base.top + y, base.left + area.right, base.top + y + side});
        int last = count() - 1, used = 0;
        while (last > 0 && (used += items[std::size_t(last)].place.right - items[std::size_t(last)].place.left) < area.right - 2 * side) --last;
        last = std::min(last + 1, count() - 1);
        first = std::clamp(first, 0, last);
        h.send(scroller, 0x46f, 0, Va(last)); // UDM_SETRANGE32
        h.send(scroller, 0x471, 0, Va(first)); // UDM_SETPOS32
    }

    Rect rect(int index) const {
        auto r = items[std::size_t(index)].place;
        if (first > 0) {
            const int shift = items[std::size_t(first)].place.left - items[0].place.left;
            r.left -= shift;
            r.right -= shift;
        }
        return r;
    }

    int hit(int x, int y) const {
        for (int i = first; i < count(); ++i) if (rect(i).contains(x, y)) return i;
        return -1;
    }

    void reveal(Host& h, int index) { // scrolls a tab into view
        if (!scroller || !valid(index)) return;
        const int room = h.area().right - 2 * std::max(depth, 16);
        if (index < first) first = index;
        while (first < index && rect(index).right > room) ++first;
        h.send(scroller, 0x471, 0, Va(first));
    }

    enum : Word { created = 0x8000, destroyed = 0x8001, moved_focus = 0x8005, moved_selection = 0x8006 }; // EVENT_OBJECT_*
    static void announce(Host& h, Word event, int index) {
        h.service("NotifyWinEvent", {event, h.hwnd, 0xfffffffc, Va(index + 1)}); // OBJID_CLIENT
    }

    // Selecting a button from the program leaves the focus where it is.
    void select(Host& h, int index, bool with_focus = true) {
        if (valid(selected)) items[std::size_t(selected)].state &= ~Word(pressed);
        selected = index;
        if (with_focus) focused = index;
        if (valid(index)) items[std::size_t(index)].state |= pressed;
        if (rows > 1 && !(h.style() & as_buttons)) arrange(h);
        reveal(h, index);
        h.invalidate();
        announce(h, moved_selection, index);
    }

    // The user, or TCM_SETCURFOCUS, moves to another tab.
    void choose(Host& h, int index) {
        if (index == selected && index == focused) return;
        if (index >= 0 && h.notify(changing)) return;
        if (h.gone() || index >= count()) return;
        select(h, index);
        if (!h.gone()) h.notify(changed);
    }

    void read(Host& h, Va address, Item& item, bool narrow) {
        const auto info = h.c.memory.read<Info>(address);
        if (info.mask & 1) {
            item.text.clear();
            if (info.text && info.text != Va(-1)) item.text = narrow ? acp::decode(h.c.narrow(info.text)) : h.c.wide(info.text);
        }
        if (info.mask & 2) item.image = info.image;
        if (info.mask & 8) {
            item.data.resize(extra);
            if (extra) h.c.memory.read(address + 32, item.data.data(), extra);
        }
        if (info.mask & 16) item.state = (item.state & ~info.state_mask) | (info.state & info.state_mask);
    }

    Va write_back(Host& h, int index, Va address, bool narrow) {
        auto& memory = h.c.memory;
        auto info = memory.read<Info>(address);
        if (!valid(index)) {
            if (info.mask & 2) info.image = 0;
            if (info.mask & 16) info.state = 0;
            memory.write(address, info);
            if (info.mask & 8) memory.write(address + 32, Va{});
            return 0;
        }
        const auto& item = items[std::size_t(index)];
        if ((info.mask & 1) && info.text && info.capacity > 0) {
            if (narrow) {
                auto text = acp::encode(item.text);
                text.resize(std::min(text.size(), std::size_t(info.capacity - 1)));
                memory.write(info.text, text.c_str(), text.size() + 1);
            } else {
                const auto text = item.text.substr(0, std::size_t(info.capacity - 1));
                memory.write(info.text, text.c_str(), 2 * (text.size() + 1));
            }
        }
        if (info.mask & 2) info.image = item.image;
        if (info.mask & 16) info.state = item.state & info.state_mask;
        memory.write(address, info);
        if (info.mask & 8) {
            auto data = item.data;
            data.resize(extra);
            if (extra) memory.write(address + 32, data.data(), extra);
        }
        return 1;
    }

    // The area inside the frame and the tabs, or the reverse.
    void adjust(Host& h, bool larger, Va address) const {
        auto r = h.c.memory.read<Rect>(address);
        const Word style = h.style();
        const int gap = style & as_buttons ? 3 : 0;
        const int tabs = rows * (depth + gap) + (style & as_buttons ? gap : border) + 1, rim = border + 2;
        Rect inset{rim, rim, rim, rim};
        (upright(h) ? (style & bottom ? inset.right : inset.left) : (style & bottom ? inset.bottom : inset.top)) = tabs + 1;
        const int sign = larger ? -1 : 1;
        r = {r.left + sign * inset.left, r.top + sign * inset.top, r.right - sign * inset.right, r.bottom - sign * inset.bottom};
        h.c.memory.write(address, r);
    }

    static void edge(Host& h, Va dc, Rect r, Word kind, Word sides) {
        Scratch page(h.c.memory, sizeof r);
        h.c.memory.write(page.address, r);
        h.service("DrawEdge", {dc, page.address, kind, sides});
    }

    void draw_tab(Host& h, Va dc, int index, Extent image) {
        const Word style = h.style();
        const auto item = items[std::size_t(index)];
        const bool current = index == selected, buttons = style & as_buttons;
        Rect r = rect(index);
        const Va face = 16; // COLOR_BTNFACE + 1
        if (buttons) {
            const bool down = item.state & pressed;
            fill(h, dc, r, face);
            if (!(style & flat) || down) edge(h, dc, r, down ? 10 : 5, 15); // EDGE_SUNKEN, EDGE_RAISED
            r = {r.left + 2, r.top + 2, r.right - 2, r.bottom - 2};
        } else {
            // The current tab is larger and covers the edge of the display area.
            const int grow = current ? border : 0;
            constexpr Word left_side = 1, top_side = 2, right_side = 4, bottom_side = 8;
            Word sides = 15;
            if (upright(h)) {
                r.top -= grow;
                r.bottom += grow;
                if (style & bottom) { r.left -= grow; r.right += grow; sides &= ~left_side; }
                else { r.left -= grow; r.right += grow; sides &= ~right_side; }
            } else {
                r.left -= grow;
                r.right += grow;
                r.top -= grow;
                r.bottom += grow;
                sides &= style & bottom ? ~top_side : ~bottom_side;
            }
            fill(h, dc, r, face);
            edge(h, dc, r, 5, sides); // EDGE_RAISED
        }
        if (style & owner_draw) {
            Va data{};
            if (extra > 8) data = h.keep(item.data.data(), item.data.size());
            else std::memcpy(&data, item.data.data(), std::min<std::size_t>(item.data.size(), 4));
            draw_item(h, {101, Word(h.id()), Word(index), 1, current ? 1u : 0u, 0, h.hwnd, dc, r, data}); // ODT_TAB, ODA_DRAWENTIRE, ODS_SELECTED
            return;
        }
        const int text = item.text.empty() ? 0 : write(h, dc, item.text, {0, 0, 32767, 0}, 0x420).right;
        const bool shown = list && item.image >= 0 && image.width > 0;
        const int total = text + (shown ? image.width + (text ? across : 0) : 0);
        const bool left = style & (force_icon | force_label);
        int x = left ? r.left + across : r.left + std::max(2, (r.right - r.left - total) / 2);
        if (shown) {
            h.service("ImageList_Draw", {list, Va(item.image), dc, Va(std::int64_t(x)),
                                         Va(std::int64_t((r.top + r.bottom - image.height) / 2)), 1}); // ILD_TRANSPARENT
            x += image.width + across;
        }
        if (text) {
            const bool lit = item.state & highlighted;
            const auto mode = h.service("SetBkMode", {dc, lit ? 2u : 1u});
            const auto ink = h.service("SetTextColor", {dc, h.service("GetSysColor", {lit ? 14u : h.enabled() ? 18u : 17u})});
            const auto paper = h.service("SetBkColor", {dc, h.service("GetSysColor", {lit ? 13u : 15u})});
            write(h, dc, item.text, {x, r.top, std::max(x, r.right - 1), r.bottom}, 0x24); // DT_SINGLELINE | DT_VCENTER
            h.service("SetBkColor", {dc, paper});
            h.service("SetTextColor", {dc, ink});
            h.service("SetBkMode", {dc, mode});
        }
        if (index == focused && h.focused()) {
            Scratch page(h.c.memory, sizeof r);
            h.c.memory.write(page.address, Rect{r.left + 3, r.top + 3, r.right - 3, r.bottom - 3});
            h.service("DrawFocusRect", {dc, page.address});
        }
    }

    void content(Host& h, Va dc) {
        const auto area = h.area();
        fill(h, dc, area, 16);
        if (!(h.style() & as_buttons) && !items.empty()) {
            Rect body = area;
            const int used = rows * depth + border;
            (upright(h) ? (h.style() & bottom ? body.right : body.left) : (h.style() & bottom ? body.bottom : body.top)) +=
                h.style() & bottom ? -used : used;
            edge(h, dc, body, 5, 15);
        }
        const auto image = image_size(h);
        for (int i = first; i < count() && !h.gone(); ++i) if (i != selected) draw_tab(h, dc, i, image);
        if (selected >= first && valid(selected) && !h.gone()) draw_tab(h, dc, selected, image);
    }

    std::optional<Va> key(Host& h, Va code) {
        int target = focused;
        const bool buttons = h.style() & as_buttons;
        switch (code) {
        case 0x25: case 0x26: --target; break; // VK_LEFT, VK_UP
        case 0x27: case 0x28: ++target; break; // VK_RIGHT, VK_DOWN
        case 0x24: target = 0; break;          // VK_HOME
        case 0x23: target = count() - 1; break; // VK_END
        case 0x20: case 0x0d:                  // space and Enter press a button
            if (buttons && focused != selected) { choose(h, focused); return 0; }
            return {};
        default: return {};
        }
        if (!valid(target)) return 0;
        if (buttons) {
            focused = target;
            reveal(h, target);
            h.invalidate();
            announce(h, moved_focus, target);
            h.notify(focus_changed);
        } else choose(h, target);
        return 0;
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        const int index = int(w);
        switch (id) {
        case 0x81: // WM_NCCREATE
            h.service("SetWindowLongW", {h.hwnd, Va(-16), h.style() | 0x04000000 | (h.style() & vertical ? multiline : 0u)}); // WS_CLIPSIBLINGS
            return {};
        case 0x05: case 0x7d: arrange(h); h.invalidate(); return {}; // WM_SIZE, WM_STYLECHANGED
        case 0x07: case 0x08: case 0x0a: h.invalidate(); return {};  // focus, WM_ENABLE
        case 0x14: return 1;                                         // WM_ERASEBKGND
        case 0x30: arrange(h); h.invalidate(); return {};            // WM_SETFONT
        case 0x87: return 0x81;                                      // DLGC_WANTARROWS | DLGC_WANTCHARS
        case 0x318: content(h, w); return 0;                         // WM_PRINTCLIENT
        case 0x100: {
            const struct { std::uint16_t key, pad; Word flags; } info{std::uint16_t(w), 0, Word(l)}; // NMTCKEYDOWN, packed
            std::uint8_t packed[6];
            std::memcpy(packed, &info.key, 2);
            std::memcpy(packed + 2, &info.flags, 4);
            h.notify(key_down, packed, sizeof packed);
            return h.gone() ? std::optional<Va>(0) : key(h, w);
        }
        case 0x114: // WM_HSCROLL from the arrows
            if (scroller && ((w & 0xffff) == 4 || (w & 0xffff) == 8)) {
                if ((w & 0xffff) == 4) first = std::clamp(int(w >> 16 & 0xffff), 0, std::max(0, count() - 1));
                h.invalidate();
            }
            return 0;
        case 0x201: case 0x203: { // button down
            const int at = hit(low_word(l), high_word(l));
            const Word style = h.style();
            if (at < 0) return 0;
            const bool again = at == selected;
            if (!(style & focus_never) && ((style & focus_on_down) || again)) h.focus(h.hwnd);
            if (h.gone()) return 0;
            if ((style & as_buttons) && (style & multiselect) && (w & 8)) { // MK_CONTROL
                items[std::size_t(at)].state ^= pressed;
                h.invalidate();
            } else choose(h, at);
            return 0;
        }
        case 0x202: h.notify(-2); return 0;  // NM_CLICK
        case 0x205: h.notify(-5); return {}; // NM_RCLICK, then WM_CONTEXTMENU
        case 0x1302: return list;
        case 0x1303: { // TCM_SETIMAGELIST
            const auto old = std::exchange(list, l);
            arrange(h);
            h.invalidate();
            return old;
        }
        case 0x1304: return Va(count());
        case 0x1305: case 0x133c: return l ? write_back(h, index, l, id == 0x1305) : 0; // TCM_GETITEM
        case 0x1306: case 0x133d: // TCM_SETITEM
            if (!valid(index) || !l) return 0;
            read(h, l, items[std::size_t(index)], id == 0x1306);
            arrange(h);
            h.invalidate();
            return 1;
        case 0x1307: case 0x133e: { // TCM_INSERTITEM
            if (index < 0 || !l || count() >= 65535) return Va(-1);
            Item item;
            read(h, l, item, id == 0x1307);
            const int at = std::min(index, count());
            items.insert(items.begin() + at, std::move(item));
            if (selected < 0) selected = focused = at;
            else {
                if (selected >= at) ++selected;
                if (focused >= at) ++focused;
            }
            items[std::size_t(selected)].state |= pressed;
            arrange(h);
            h.invalidate();
            announce(h, created, at);
            return Va(at);
        }
        case 0x1308: // TCM_DELETEITEM
            if (!valid(index)) return 0;
            items.erase(items.begin() + index);
            for (auto* p : {&selected, &focused}) {
                if (*p == index) *p = -1;
                else if (*p > index) --*p;
            }
            arrange(h);
            h.invalidate();
            announce(h, destroyed, index);
            return 1;
        case 0x1309: // TCM_DELETEALLITEMS
            items.clear();
            selected = focused = -1;
            arrange(h);
            h.invalidate();
            return 1;
        case 0x130a: // TCM_GETITEMRECT
            if (!valid(index) || !l) return 0;
            h.c.memory.write(l, rect(index));
            return 1;
        case 0x130b: return Va(std::int64_t(selected));
        case 0x130c: { // TCM_SETCURSEL does not notify the parent
            if (index >= count()) return Va(-1);
            const int old = selected;
            const bool buttons = h.style() & as_buttons;
            if (index != selected || (!buttons && index != focused)) select(h, std::max(index, -1), !buttons || focused < 0);
            return Va(std::int64_t(old));
        }
        case 0x130d: { // TCM_HITTEST
            if (!l) return Va(-1);
            const int at = hit(h.c.memory.read<int>(l), h.c.memory.read<int>(l + 4));
            h.c.memory.write(l + 8, at < 0 ? 1u : 6u); // TCHT_NOWHERE, TCHT_ONITEM
            return Va(std::int64_t(at));
        }
        case 0x130e: // TCM_SETITEMEXTRA
            if (count() || index < 0 || index > 4096) return 0;
            extra = std::size_t(index);
            return 1;
        case 0x1328: // TCM_ADJUSTRECT
            if (!l) return Va(-1);
            adjust(h, w, l);
            return 0;
        case 0x1329: { // TCM_SETITEMSIZE
            const Word old = (Word(width_set ? width : 96) & 0xffff) | Word(height ? height : depth) << 16;
            const int next_width = int(l & 0xffff), next_height = int(l >> 16 & 0xffff);
            if (width_set && next_width == width && next_height == height) return old;
            width_set = true;
            width = next_width;
            height = next_height;
            arrange(h);
            h.invalidate();
            return old;
        }
        case 0x132a: { // TCM_REMOVEIMAGE
            if (!list || index < 0 || !h.service("ImageList_Remove", {list, Va(index)})) return 0;
            for (auto& item : items) {
                if (item.image == index) item.image = -1;
                else if (item.image > index) --item.image;
            }
            arrange(h);
            h.invalidate();
            return 0;
        }
        case 0x132b: // TCM_SETPADDING
            across = low_word(l);
            along = high_word(l);
            return 0;
        case 0x132c: return Va(rows);
        case 0x132d: return tips;
        case 0x132e: tips = w; return 0;
        case 0x132f: return Va(std::int64_t(focused));
        case 0x1330: // TCM_SETCURFOCUS
            if (index >= count()) return 0;
            if (h.style() & as_buttons) {
                if (index < 0 || index == focused) return 0;
                focused = index;
                h.invalidate();
                announce(h, moved_focus, index);
                h.notify(focus_changed);
            } else choose(h, std::max(index, -1));
            return 0;
        case 0x1331: { // TCM_SETMINTABWIDTH
            const int old = std::exchange(least, int(l));
            arrange(h);
            h.invalidate();
            return Va(std::int64_t(old < 0 ? 6 * 7 : old));
        }
        case 0x1332: // TCM_DESELECTALL
            for (int i = 0; i < count(); ++i) if (!w || i != focused) items[std::size_t(i)].state &= ~Word(pressed);
            if (!w) selected = -1;
            h.invalidate();
            return 0;
        case 0x1333: // TCM_HIGHLIGHTITEM
            if (!valid(index)) return 0;
            if (l & 0xffff) items[std::size_t(index)].state |= highlighted;
            else items[std::size_t(index)].state &= ~Word(highlighted);
            h.invalidate();
            return 1;
        case 0x1334: { // TCM_SETEXTENDEDSTYLE
            const Word mask = w ? Word(w) : ~Word{};
            return std::exchange(extended, (extended & ~mask) | (Word(l) & mask));
        }
        case 0x1335: return extended;
        case 0x2005: return std::exchange(unicode, w != 0); // CCM_SETUNICODEFORMAT
        case 0x2006: return unicode;
        default: return {};
        }
    }

    void draw(Host& h) override {
        const auto area = h.area();
        const auto dc = h.open_dc(&area);
        content(h, dc);
        h.close_dc(dc);
        if (!h.gone()) h.canvas().present();
    }
};

} // namespace transmute::win64::controls
