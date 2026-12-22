#pragma once

#include "win64/gui/message_acp.hpp"
#include "win64/gui/pictures.hpp"

#include <cstring>
#include <map>

namespace transmute::win64::controls {

// ToolbarWindow32. Two kinds of change are visible to programs: measure()
// computes the button size and top margin again, arrange() only places the
// buttons with the values there are.
class Toolbar final : public Control {
public:
    struct Button { // TBBUTTON
        int image, command;
        std::uint8_t state, style, reserved[6];
        Va data, text;
    };
    static_assert(sizeof(Button) == 32);

private:
    enum : Word { // TBSTYLE_*, CCS_*
        top = 1, no_move_y = 2, bottom = 3, no_resize = 4, no_parent_align = 8, vertical = 0x80,
        tooltips = 0x100, wrapable = 0x200, flat = 0x800, list_style = 0x1000, transparent = 0x8000
    };
    enum : Word { arrows = 1, mixed = 8 }; // TBSTYLE_EX_*
    enum : std::uint8_t { checked = 1, pressed = 2, enabled = 4, hidden = 8, indeterminate = 0x10, wrap = 0x20, marked = 0x80 };
    enum : std::uint8_t { separator = 1, check = 2, group = 4, dropdown = 8, autosize = 0x10, show_text = 0x40, whole_dropdown = 0x80 };
    enum : int {
        begin_drag = -701, end_drag = -702, drop_down = -710, hot_change = -713, deleting = -715, get_image = -717,
        tip_ansi = -718, tip_wide = -719
    };
    static constexpr int arrow_width = 15;

    struct Item {
        Button b{};
        std::u16string own; // of a string that the button brought itself
        int width{};        // TBIF_SIZE
        Rect place{};
    };
    struct Source { int count; Va module, id; }; // TB_ADDBITMAP
    std::vector<Item> items;
    std::vector<std::u16string> pool;
    std::vector<Source> sources;
    std::map<Word, Va> lists, hot_lists, disabled_lists; // by the high word of an image index
    Va made{};                                           // the list built from `sources`
    bool stale{};                                        // rebuild it before use
    Va tips{};
    Extent image{16, 16}, size{23, 22}, padding{7, 6};
    int margin{2}, indent{}, least{}, most{}, rows{1}, text_rows{1};
    int hot{-1}, down{-1};
    Word look{}, extended{}, text_format{}, mark_color{};
    std::array<Word, 2> mark{Word(-1), 0};
    bool unicode{}, anchored{}, sizing{}, tracking{};

    int count() const { return int(items.size()); }
    bool valid(int index) const { return index >= 0 && index < count(); }
    int find(int command) const {
        const auto at = std::ranges::find(items, command, [](const Item& i) { return i.b.command; });
        return at == items.end() ? -1 : int(at - items.begin());
    }
    static bool on(const std::map<Word, Va>& set, Word id) { return set.contains(id) && set.at(id); }

    const std::u16string& label(const Item& item) const {
        static const std::u16string none;
        if (item.b.text == Va(-1) || Word(item.b.text) == ~Word{}) return none;
        if (item.b.text > 0xffff) return item.own;
        return item.b.text < pool.size() ? pool[item.b.text] : none;
    }
    bool labelled(const Item& item) const {
        return text_rows && !(item.b.style & separator) && !label(item).empty() &&
               (!(look & list_style) || !(extended & mixed) || (item.b.style & show_text));
    }

    int text_width(Host& h, Va dc, const std::u16string& text) const {
        return write(h, dc, text, {0, 0, 32767, 0}, 0x420).right; // DT_CALCRECT | DT_SINGLELINE
    }

    int width(Host& h, Va dc, const Item& item) const {
        if (item.b.state & hidden) return 0;
        const int arrow = (item.b.style & dropdown) && (extended & arrows) ? arrow_width : 0;
        if (item.width) return item.width;
        if (item.b.style & separator) return item.b.image > 0 ? std::min(item.b.image, 8192) : 8;
        if (!(item.b.style & autosize)) return size.width + arrow;
        const int text = labelled(item) ? text_width(h, dc, label(item)) : 0;
        const int picture = item.b.image == -2 && text ? 0 : image.width; // I_IMAGENONE
        if (look & list_style) return picture + padding.width + 4 + (text ? text + (picture ? 4 : 0) : 0) + arrow;
        return std::max(picture + padding.width, text ? text + padding.width + 4 : 0) + arrow;
    }

    void measure(Host& h, bool keep_width = false) {
        const auto dc = h.open_dc();
        int longest{};
        bool any = items.empty() && !pool.empty();
        for (const auto& item : items)
            if (!(item.b.state & hidden) && labelled(item)) {
                any = true;
                longest = std::max(longest, text_width(h, dc, label(item)));
            }
        h.close_dc(dc);
        Extent next{image.width + padding.width, image.height + padding.height};
        if (any && text_rows) {
            const int line = h.line_height();
            if (look & list_style) {
                if (longest) next.width += longest + 8;
                next.height = std::max(image.height, line) + padding.height;
            } else {
                next.width = std::max(next.width, longest + padding.width);
                next.height += line + 1;
            }
        }
        if (most) next.width = std::min(next.width, most);
        next.width = std::max(next.width, least);
        if (keep_width) next.width = std::max(next.width, size.width);
        size = next;
        margin = look & flat ? 0 : 2;
        arrange(h);
    }

    // The width at which a wrapable toolbar starts a new row.
    int room(Host& h) const {
        if (look & (no_resize | vertical)) return h.area().right;
        const auto area = parent_area(h);
        return area ? area->right : h.area().right;
    }

    static std::optional<Rect> parent_area(Host& h) {
        const auto parent = h.service("GetParent", {h.hwnd});
        if (!parent) return {};
        Scratch page(h.c.memory, sizeof(Rect));
        if (!h.service("GetClientRect", {parent, page.address})) return {};
        return h.c.memory.read<Rect>(page.address);
    }

    void arrange(Host& h) {
        const auto dc = h.open_dc();
        std::vector<int> widths;
        for (const auto& item : items) widths.push_back(width(h, dc, item));
        h.close_dc(dc);
        if (look & wrapable) break_rows(widths, room(h));
        int x = indent, y = margin;
        rows = 1;
        for (std::size_t i = 0; i < items.size(); ++i) {
            auto& item = items[i];
            if (item.b.state & hidden) { item.place = {}; continue; }
            const bool last = (item.b.state & wrap) && i + 1 < items.size();
            if (last && (item.b.style & separator)) { // the space between two rows
                if (look & vertical) {
                    if (x > indent) {
                        y += size.height;
                        ++rows;
                    }
                    item.place = {0, y, widths[i], y + widths[i]}; // as wide as the widest row, below
                    y += widths[i];
                } else {
                    const int gap = widths[i] * 2 / 3;
                    item.place = {0, y, widths[i], y + size.height + gap};
                    y += size.height + gap;
                }
            } else {
                item.place = {x, y, x + widths[i], y + size.height};
                x += widths[i];
                if (!last) continue;
                y += size.height;
            }
            x = indent;
            ++rows;
        }
        if ((look & vertical) && (look & wrapable)) {
            const int wide = bounds().right;
            for (auto& item : items) if ((item.b.style & separator) && (item.b.state & wrap)) item.place.right = wide;
        }
        h.invalidate();
    }

    // Rows end at a separator if there is one in what fits, else at a button.
    void break_rows(const std::vector<int>& widths, int limit) {
        for (auto& item : items) item.b.state &= ~wrap;
        if (limit <= 0) return;
        if (look & vertical)
            for (auto& item : items) if (item.b.style & separator) item.b.state |= wrap;
        std::size_t begin = 0;
        while (begin < items.size()) {
            int x = indent, gap = -1, end = -1;
            bool fits = true;
            for (std::size_t i = begin; i < items.size(); ++i) {
                if (items[i].b.state & hidden) continue;
                if (items[i].b.state & wrap) { // a separator of a vertical toolbar
                    begin = i + 1;
                    x = indent;
                    end = -1;
                    continue;
                }
                if (x + widths[i] > limit && !(items[i].b.style & separator) && end >= 0) { fits = false; break; }
                x += widths[i];
                if ((items[i].b.style & separator) && i > begin) gap = int(i);
                end = int(i);
            }
            if (fits) return;
            if (gap >= 0) end = gap;
            items[std::size_t(end)].b.state |= wrap;
            begin = std::size_t(end) + 1;
        }
    }

    Rect bounds() const {
        Rect all{};
        for (const auto& item : items)
            if (!(item.b.state & hidden))
                all = {0, 0, std::max(all.right, item.place.right), std::max(all.bottom, item.place.bottom)};
        return all;
    }

    // CCS_*: a toolbar lies along an edge of its parent unless told otherwise.
    void fit(Host& h) {
        if (sizing) return;
        arrange(h);
        if (look & no_resize) return;
        const auto parent = parent_area(h);
        if (!parent) return;
        Scratch page(h.c.memory, sizeof(Rect));
        h.service("GetWindowRect", {h.hwnd, page.address});
        h.service("MapWindowPoints", {0, h.service("GetParent", {h.hwnd}), page.address, 2});
        const auto now = h.c.memory.read<Rect>(page.address);
        const auto area = h.area();
        const int frame_x = now.right - now.left - area.right, frame_y = now.bottom - now.top - area.bottom;
        const auto content = bounds();
        Extent outer{parent->right, std::max(content.bottom, margin + size.height) + 4 - margin + frame_y};
        if (look & vertical) outer = {std::max(area.right, size.width) + frame_x, parent->bottom};
        else if (look & no_parent_align) outer.width = area.right ? now.right - now.left : content.right + frame_x;
        int x = now.left, y = now.top;
        if (!(look & no_parent_align)) {
            const Word edge = look & 3;
            if (!(look & vertical)) x = 0;
            if (edge == top) y = 0;
            else if (edge == bottom) y = parent->bottom - outer.height;
        }
        if (x == now.left && y == now.top && outer.width == now.right - now.left && outer.height == now.bottom - now.top) return;
        sizing = true;
        h.service("SetWindowPos", {h.hwnd, 0, Va(std::int64_t(x)), Va(std::int64_t(y)), Va(outer.width), Va(outer.height), 0x14}); // NOZORDER | NOACTIVATE
        sizing = false;
    }

    // At least `wanted` rows, or at most.
    void set_rows(int wanted, bool larger) {
        std::vector<Item*> shown;
        for (auto& item : items) {
            item.b.state &= ~wrap;
            if (!(item.b.state & hidden)) shown.push_back(&item);
        }
        const int total = int(shown.size());
        if (total < 2) return;
        wanted = std::clamp(wanted, 1, total);
        auto needed = [&](int each) { return (total + each - 1) / each; };
        int each = total;
        if (larger) while (each > 1 && needed(each) < wanted) --each;
        else { each = 1; while (needed(each) > wanted) ++each; }
        for (int i = each - 1; i + 1 < total; i += each) shown[std::size_t(i)]->b.state |= wrap;
    }

    // Images

    static int standard_count(Va id) { return id < 4 ? 15 : id < 8 ? 12 : 5; }
    static Word standard_id(Va id) { return Word(id < 8 ? id & 5 : 8 | (id & 1)); } // two more names for each

    // Adds the pictures of one source to `list`, whose icons are `icon` large.
    void append(Host& h, Va list, Extent icon, const Source& source) {
        const int before = int(h.service("ImageList_GetImageCount", {list}));
        if (source.module == Va(-1)) { // HINST_COMMCTRL
            const auto images = h.standard_images(standard_id(source.id));
            if (!images) return;
            const int side = source.id & 1 ? 24 : 16;
            const int number = standard_count(source.id) * side / icon.width;
            for (int i = 0; i < std::min(number, standard_count(source.id)); ++i) {
                const auto picture = h.service("ImageList_GetIcon", {images, Va(i), 0});
                h.service("ImageList_ReplaceIcon", {list, Va(-1), picture});
                h.service("DestroyIcon", {picture});
            }
            h.service("ImageList_Destroy", {images});
            return;
        }
        const Va bitmap = source.module ? h.service("LoadBitmapW", {source.module, source.id}) : source.id;
        const auto extent = Picture{bitmap}.size(h);
        int number = extent.width / icon.width;
        const int wanted = source.count ? std::max(number, source.count) : 1;
        number = std::min(number, wanted);
        if (number > 0) {
            // A strip of whole icons with the colour of a button around it.
            const auto screen = h.service("GetDC", {0});
            const auto from = h.service("CreateCompatibleDC", {screen}), to = h.service("CreateCompatibleDC", {screen});
            const auto strip = h.service("CreateCompatibleBitmap", {screen, Va(number * icon.width), Va(icon.height)});
            h.service("ReleaseDC", {0, screen});
            const auto old_from = h.service("SelectObject", {from, bitmap}), old_to = h.service("SelectObject", {to, strip});
            constexpr Word key = 0xc0c0c0;
            const auto brush = h.service("CreateSolidBrush", {key});
            fill(h, to, {0, 0, number * icon.width, icon.height}, brush);
            h.service("DeleteObject", {brush});
            h.service("BitBlt", {to, 0, 0, Va(number * icon.width), Va(std::min(extent.height, icon.height)), from, 0, 0, 0xcc0020});
            h.service("SelectObject", {from, old_from});
            h.service("SelectObject", {to, old_to});
            h.service("DeleteDC", {from});
            h.service("DeleteDC", {to});
            h.service("ImageList_AddMasked", {list, strip, key});
            h.service("DeleteObject", {strip});
        }
        if (source.module && bitmap) h.service("DeleteObject", {bitmap});
        if (wanted > number) h.service("ImageList_SetImageCount", {list, Va(before + wanted)});
    }

    void rebuild(Host& h) {
        if (!std::exchange(stale, false) || (on(lists, 0) && lists[0] != made)) return; // the program has its own list
        const auto next = h.service("ImageList_Create", {Va(image.width), Va(image.height), 0x21, 0, 8}); // ILC_COLOR32 | ILC_MASK
        if (!next) return;
        for (const auto& source : sources) append(h, next, image, source);
        if (made) h.service("ImageList_Destroy", {made});
        made = lists[0] = next;
    }

    Va add_bitmap(Host& h, int number, Va module, Va id) {
        int index{};
        for (const auto& s : sources) {
            if (s.module == module && s.id == id) return Va(std::int64_t(index));
            index += s.count;
        }
        Source source{number, module, id};
        if (module == Va(-1)) {
            if (id > 12) return Va(-1);
            source.count = standard_count(id);
            const int side = id & 1 ? 24 : 16;
            if (image.width != side || image.height != side) {
                image = {side, side};
                stale = true;
                measure(h);
            }
        } else if (!id) return Va(-1);
        else if (module) {
            const auto bitmap = h.service("LoadBitmapW", {module, id});
            if (!bitmap) return Va(-1);
            h.service("DeleteObject", {bitmap});
        } else source.id = h.service("CopyImage", {id, 0, 0, 0, 0}); // the program may delete its own
        sources.push_back(source);
        if (on(lists, 0) && lists[0] != made) { // the program's list
            Scratch page(h.c.memory, 8);
            h.service("ImageList_GetIconSize", {lists[0], page.address, page.address + 4});
            append(h, lists[0], h.c.memory.read<Extent>(page.address), source);
        } else if (made && !stale) append(h, made, image, source);
        else {
            stale = true;
            rebuild(h);
        }
        h.invalidate();
        return Va(std::int64_t(index));
    }

    // Strings

    std::u16string string(Host& h, Va address, bool narrow) const {
        return narrow ? acp::decode(h.c.narrow(address)) : h.c.wide(address);
    }

    Va add_strings(Host& h, Va module, Va source, bool narrow) {
        const auto first = pool.size();
        if (source <= 0xffff) {
            if (!module) return Va(-1);
            Scratch page(h.c.memory, 2048);
            const auto length = Word(h.service("LoadStringW", {module, source, page.address, 1024}));
            if (!length) return Va(-1);
            auto text = h.c.wide(page.address);
            // The first character separates the strings. The last one ends the resource.
            const char16_t mark = text.front();
            text.pop_back();
            for (std::size_t at = 1;;) {
                const auto end = text.find(mark, at);
                if (at > text.size() || end == text.npos) break;
                pool.push_back(text.substr(at, end - at));
                at = end + 1;
            }
        } else
            while (pool.size() < 65535) {
                const auto text = string(h, source, narrow);
                if (text.empty()) break;
                source += narrow ? h.c.narrow(source).size() + 1 : 2 * (text.size() + 1);
                pool.push_back(text);
            }
        measure(h);
        return first;
    }

    static Va give(Host& h, const std::u16string& text, Va buffer, std::size_t capacity, bool narrow) {
        if (narrow) {
            const auto bytes = acp::encode(text);
            if (buffer && capacity) {
                const auto part = bytes.substr(0, capacity - 1);
                h.c.memory.write(buffer, part.c_str(), part.size() + 1);
            }
            return bytes.size();
        }
        if (buffer && capacity) {
            const auto part = text.substr(0, capacity - 1);
            h.c.memory.write(buffer, part.c_str(), 2 * (part.size() + 1));
        }
        return text.size();
    }

    // Buttons

    Item import(Host& h, Va address, bool narrow) const {
        Item item{h.c.memory.read<Button>(address), {}, 0, {}};
        if (item.b.text > 0xffff && item.b.text != Va(-1) && Word(item.b.text) != ~Word{}) item.own = string(h, item.b.text, narrow);
        if ((item.b.style & separator) && item.b.image <= 0) item.b.image = 8;
        return item;
    }

    Va insert(Host& h, int at, std::vector<Item> added) {
        if (added.size() > 65535 - items.size()) return 0;
        const bool full = !pool.empty() || std::ranges::any_of(added, [&](const Item& i) { return !label(i).empty(); });
        items.insert(items.begin() + at, added.begin(), added.end());
        if (hot >= at) hot += int(added.size());
        if (full) measure(h);
        else arrange(h);
        return 1;
    }

    // Everything of one group around a checked button is released.
    void release_group(int index) {
        auto member = [&](int i) { return valid(i) && (items[std::size_t(i)].b.style & group); };
        for (int step : {-1, 1})
            for (int i = index + step; member(i); i += step) items[std::size_t(i)].b.state &= ~checked;
    }

    void set_check(int index, bool value) {
        auto& b = items[std::size_t(index)].b;
        if (value) b.state |= checked;
        else b.state &= ~checked;
        if (value && (b.style & group)) release_group(index);
    }

    struct Info { // TBBUTTONINFO
        Word size, mask;
        int command, image;
        std::uint8_t state, style;
        std::uint16_t width;
        Word pad;
        Va data, text;
        int capacity, pad2;
    };
    static_assert(sizeof(Info) == 48);

    int target(int which, Word mask) const { return mask & 0x80000000 ? valid(which) ? which : -1 : find(which); } // TBIF_BYINDEX

    Va get_info(Host& h, int which, Va address, bool narrow) {
        auto info = h.c.memory.read<Info>(address);
        const int index = info.size == sizeof(Info) ? target(which, info.mask) : -1;
        if (index < 0) return Va(-1);
        const auto& item = items[std::size_t(index)];
        if (info.mask & 1) info.image = item.b.image;
        if ((info.mask & 2) && info.text) give(h, label(item), info.text, std::size_t(std::max(info.capacity, 0)), narrow);
        if (info.mask & 4) info.state = item.b.state;
        if (info.mask & 8) info.style = item.b.style;
        if (info.mask & 0x10) info.data = item.b.data;
        if (info.mask & 0x20) info.command = item.b.command;
        if (info.mask & 0x40) info.width = std::uint16_t(item.width ? item.width : item.place.right - item.place.left);
        h.c.memory.write(address, info);
        return Va(index);
    }

    Va set_info(Host& h, int which, Va address, bool narrow) {
        const auto info = h.c.memory.read<Info>(address);
        const int index = info.size == sizeof(Info) ? target(which, info.mask) : -1;
        if (index < 0) return 0;
        auto& item = items[std::size_t(index)];
        if (info.mask & 1) item.b.image = info.image;
        if (info.mask & 2) {
            item.b.text = info.text;
            item.own = info.text > 0xffff && info.text != Va(-1) ? string(h, info.text, narrow) : std::u16string{};
        }
        if (info.mask & 4) item.b.state = info.state;
        if (info.mask & 8) item.b.style = info.style;
        if (info.mask & 0x10) item.b.data = info.data;
        if (info.mask & 0x20) item.b.command = info.command;
        if (info.mask & 0x40) item.width = info.width;
        arrange(h);
        return 1;
    }

    // Input

    int hit(int x, int y) const { // negative on a separator or outside
        for (int i = 0; i < count(); ++i)
            if (items[std::size_t(i)].place.contains(x, y)) return items[std::size_t(i)].b.style & separator ? -std::max(i, 1) : i;
        return -std::max(count(), 1);
    }
    bool active(int index) const { return valid(index) && (items[std::size_t(index)].b.state & enabled); }
    bool usable(int index) const { return active(index) && !(items[std::size_t(index)].b.style & separator); }

    void set_hot(Host& h, int index, Word reason) {
        if (index == hot) return;
        struct { int from, to; Word flags; } change{}; // NMTBHOTITEM
        if (valid(hot)) change.from = items[std::size_t(hot)].b.command;
        else reason |= 0x10; // HICF_ENTERING
        if (valid(index)) change.to = items[std::size_t(index)].b.command;
        else reason |= 0x20; // HICF_LEAVING
        change.flags = reason;
        if (h.notify(hot_change, &change, sizeof change) || h.gone()) return;
        hot = active(index) ? index : -1;
        h.invalidate();
    }

    struct Report { int item, pad; Button button; int capacity, pad2; Va text; Rect area; }; // NMTOOLBAR
    static_assert(sizeof(Report) == 72);
    Va report(Host& h, int code, int index) {
        const auto& item = items[std::size_t(index)];
        Report r{item.b.command, 0, item.b, 0, 0, 0, item.place};
        return h.notify(code, &r, sizeof r);
    }

    Va mouse_report(Host& h, int code, int index, int x, int y) {
        struct { Va item, data; int x, y; Va hit; } r{Va(-1), 0, x, y, 0}; // NMMOUSE
        if (valid(index)) r = {Va(items[std::size_t(index)].b.command), items[std::size_t(index)].b.data, x, y, 0};
        return h.notify(code, &r, sizeof r);
    }

    bool drops(const Item& item, int x) const {
        if (item.b.style & whole_dropdown) return true;
        if (!(item.b.style & dropdown)) return false;
        return !(extended & arrows) || x >= item.place.right - arrow_width;
    }

    void open_menu(Host& h, int index) {
        items[std::size_t(index)].b.state |= pressed;
        h.invalidate();
        h.update();
        if (h.gone() || !valid(index)) return;
        const int command = items[std::size_t(index)].b.command;
        const auto answer = report(h, drop_down, index);
        if (h.gone()) return;
        index = find(command);
        if (index >= 0) items[std::size_t(index)].b.state &= ~pressed;
        h.invalidate();
        if (answer == 1 && index >= 0) click(h, index); // TBDDRET_NODEFAULT
    }

    void click(Host& h, int index) {
        auto& b = items[std::size_t(index)].b;
        if (b.style & check) set_check(index, (b.style & group) || !(b.state & checked));
        h.invalidate();
        h.parent(0x111, Word(b.command) & 0xffff, h.hwnd); // WM_COMMAND, BN_CLICKED
    }

    void press(Host& h, int x, int y) {
        const int index = hit(x, y);
        if (!usable(index)) return;
        if (drops(items[std::size_t(index)], x)) return open_menu(h, index);
        down = index;
        items[std::size_t(index)].b.state |= pressed;
        h.invalidate();
        h.capture(true);
        if (!h.gone() && valid(index)) report(h, begin_drag, index);
    }

    Va release(Host& h, int x, int y) {
        const int index = std::exchange(down, -1), over = hit(x, y);
        if (index >= 0) {
            if (valid(index)) items[std::size_t(index)].b.state &= ~pressed;
            h.invalidate();
            h.capture(false);
            if (h.gone()) return 0;
            if (valid(index)) report(h, end_drag, index);
            if (h.gone()) return 0;
            if (index == over && usable(index)) click(h, index);
            if (h.gone()) return 0;
        }
        mouse_report(h, -2, over, x, y); // NM_CLICK
        return 0;
    }

    void hover(Host& h, int x, int y) {
        const int index = hit(x, y);
        if (down >= 0) {
            if (!valid(down)) return;
            auto& state = items[std::size_t(down)].b.state;
            const auto next = std::uint8_t(index == down ? state | pressed : state & ~pressed);
            if (std::exchange(state, next) != next) h.invalidate();
            return;
        }
        if (!tracking) { // WM_MOUSELEAVE
            struct { Word size, flags; Va hwnd; Word time, pad; } track{24, 2, h.hwnd, 0, 0};
            Scratch page(h.c.memory, sizeof track);
            h.c.memory.write(page.address, track);
            tracking = h.service("TrackMouseEvent", {page.address});
        }
        if (usable(index)) set_hot(h, index, 1); // HICF_MOUSE
        else if (!anchored) set_hot(h, -1, 1);
    }

    std::optional<Va> key(Host& h, Va code) {
        const bool back = code == 0x25 || code == 0x26, forward = code == 0x27 || code == 0x28;
        if (back || forward) {
            int next = hot;
            for (int i = 0; i < count(); ++i) {
                next = next < 0 ? (forward ? 0 : count() - 1) : (next + (forward ? 1 : count() - 1)) % count();
                if (usable(next) && !(items[std::size_t(next)].b.state & hidden)) break;
            }
            if (usable(next)) set_hot(h, next, 2); // HICF_ARROWKEYS
            return 0;
        }
        if ((code == 0x0d || code == 0x20) && usable(hot)) {
            if (code == 0x20 || !(items[std::size_t(hot)].b.style & (dropdown | whole_dropdown))) click(h, hot);
            else open_menu(h, hot);
            return 0;
        }
        return {};
    }

    std::optional<int> accelerator(char16_t wanted) const {
        auto lower = [](char16_t ch) { return ch >= 'A' && ch <= 'Z' ? char16_t(ch + 32) : ch; };
        for (const auto& item : items) {
            const auto& text = label(item);
            for (std::size_t at = 0; (at = text.find(u'&', at)) != text.npos && at + 1 < text.size(); at += 2)
                if (text[at + 1] != '&' && lower(text[at + 1]) == lower(wanted)) return item.b.command;
        }
        return {};
    }

    // Drawing

    struct CustomDraw { // NMTBCUSTOMDRAW after NMHDR
        Word stage{}, pad{};
        Va dc{};
        Rect area{};
        Va item{};
        Word state{}, pad2{};
        Va data{}, dither{}, lines{}, pen{};
        Word text{}, mark{}, highlight_text{}, face{}, highlight{}, hot{};
        Rect text_area{};
        int mode{1}, highlight_mode{2}, gap{};
        Word pad3{};
    };
    static_assert(sizeof(CustomDraw) == 136);
    enum : Va { skip = 4, after_paint = 0x10, each_item = 0x20, no_edges = 0x10000, no_background = 0x400000 };

    void background(Host& h, Va dc) {
        if (look & transparent) {
            const auto parent = h.service("GetParent", {h.hwnd});
            if (parent) {
                const auto outer = h.on_screen(parent), own = h.on_screen(h.hwnd);
                Scratch page(h.c.memory, 8);
                h.service("OffsetWindowOrgEx", {dc, Va(std::int64_t(own.left - outer.left)), Va(std::int64_t(own.top - outer.top)), page.address});
                const auto done = h.parent(0x14, dc, 0); // WM_ERASEBKGND
                h.service("SetWindowOrgEx", {dc, Va(h.c.memory.read<Word>(page.address)), Va(h.c.memory.read<Word>(page.address + 4)), 0});
                if (done || h.gone()) return;
            }
        }
        fill(h, dc, h.area(), 16); // COLOR_BTNFACE + 1
    }

    static void frame(Host& h, Va dc, Rect r, Word inside, Word border) {
        for (const auto color : {border, inside}) {
            const auto brush = h.service("CreateSolidBrush", {color});
            fill(h, dc, r, brush);
            h.service("DeleteObject", {brush});
            r = {r.left + 1, r.top + 1, r.right - 1, r.bottom - 1};
        }
    }

    void draw_image(Host& h, Va dc, int index, int number, int x, int y) {
        const auto& b = items[std::size_t(index)].b;
        const Word set = Word(number) >> 16;
        const Va picture = Va(number & 0xffff);
        const bool able = b.state & enabled;
        Va from = on(lists, set) ? lists[set] : 0;
        if (index == hot && on(hot_lists, set)) from = hot_lists[set];
        const bool grey = !able && !on(disabled_lists, set);
        if (!able && !grey) from = disabled_lists[set];
        if (!from) return;
        const auto at = [](int v) { return Va(std::int64_t(v)); };
        if (grey) h.service("ImageList_DrawEx", {from, picture, dc, at(x), at(y), 0, 0, 0xffffffff, 0xf0f0f0, 5}); // ILD_BLEND50 | ILD_TRANSPARENT
        else h.service("ImageList_Draw", {from, picture, dc, at(x), at(y), 1});
    }

    void draw_button(Host& h, Va dc, int index, bool custom) {
        const auto item = items[std::size_t(index)];
        const auto& b = item.b;
        const Rect r = item.place;
        CustomDraw draw;
        draw.dc = dc;
        draw.area = r;
        draw.item = Va(b.command);
        draw.data = b.data;
        const bool able = b.state & enabled;
        draw.state = (b.state & pressed ? 1u : 0u) | (able ? 0u : 4u) | (b.state & checked ? 8u : 0u) |
                     (index == hot ? 0x40u : 0u) | (b.state & marked ? 0x80u : 0u) | (b.state & indeterminate ? 0x100u : 0u); // CDIS_*
        draw.text = Word(h.service("GetSysColor", {18})); // COLOR_BTNTEXT
        draw.highlight_text = Word(h.service("GetSysColor", {14}));
        draw.mark = draw.hot = Word(h.service("GetSysColor", {13}));
        draw.face = Word(h.service("GetSysColor", {15}));
        draw.highlight = Word(h.service("GetSysColor", {20}));
        draw.gap = 4;
        draw.text_area = {0, 0, r.right - r.left, r.bottom - r.top};
        Va answer{};
        if (custom) {
            draw.stage = 0x10001; // CDDS_ITEMPREPAINT
            answer = h.notify(-12, &draw, sizeof draw);
            if (h.gone() || (answer & skip)) return;
        }
        if (b.style & separator) {
            const bool across = (b.state & wrap) && !(look & vertical);
            const int x = (r.left + r.right) / 2, y = r.bottom - (r.bottom - r.top - size.height) / 2;
            if (look & vertical) fill(h, dc, {r.left + 2, (r.top + r.bottom) / 2, r.right - 2, (r.top + r.bottom) / 2 + 1}, 17);
            else if (across) fill(h, dc, {2, y, h.area().right - 2, y + 1}, 17); // COLOR_BTNSHADOW + 1
            else if (look & flat || r.right - r.left <= 16) fill(h, dc, {x, r.top + 2, x + 1, r.bottom - 2}, 17);
        } else {
            if (!(answer & no_background)) {
                if (b.state & (pressed | marked)) frame(h, dc, r, 0xf7e4cc, 0xd1a26a);
                else if (b.state & checked) frame(h, dc, r, 0xfff3e5, 0xe8c08f);
                else if (index == hot && able && !(answer & no_edges)) frame(h, dc, r, 0xfff3e5, 0xffd8a8);
            }
            int number = b.image;
            if (number == -1) { // I_IMAGECALLBACK
                struct { Word mask; int command; Va data; int image; Word pad; Va text; int capacity; Word pad2; }
                    ask{1, b.command, b.data, 0, 0, 0, 0, 0}; // TBNF_IMAGE
                static_assert(sizeof ask == 40);
                h.notify(get_image, &ask, sizeof ask);
                if (h.gone() || !valid(index)) return;
                number = ask.image;
                if (ask.mask & 0x10000000) items[std::size_t(index)].b.image = number; // TBNF_DI_SETITEM
            }
            const int arrow = (b.style & dropdown) && (extended & arrows) ? arrow_width : 0;
            const bool words = labelled(item), picture = number >= 0 && !lists.empty();
            Rect inner{r.left, r.top, r.right - arrow, r.bottom};
            const int line = words ? h.line_height() : 0;
            if (look & list_style) {
                int x = words ? inner.left + padding.width / 2 + 2 : (inner.left + inner.right - image.width) / 2;
                if (picture) draw_image(h, dc, index, number, x, (r.top + r.bottom - image.height) / 2);
                if (picture || number != -2) x += image.width + 4;
                inner.left = x;
            } else {
                const int used = image.height + (words ? line + 1 : 0);
                const int y = r.top + std::max(0, (r.bottom - r.top - used) / 2);
                if (picture) draw_image(h, dc, index, number, (inner.left + inner.right - image.width) / 2, y);
                if (words) inner.top = y + image.height + 1;
            }
            if (words) {
                const auto ink = h.service("SetTextColor", {dc, able ? draw.text : Word(h.service("GetSysColor", {17}))});
                const auto mode = h.service("SetBkMode", {dc, 1});
                write(h, dc, label(item), inner, look & list_style ? 0x8024 : 0x8021); // DT_END_ELLIPSIS | DT_SINGLELINE | DT_VCENTER or DT_CENTER
                h.service("SetBkMode", {dc, mode});
                h.service("SetTextColor", {dc, ink});
            }
            if (arrow || ((b.style & (dropdown | whole_dropdown)) && (look & list_style) && words)) {
                const int x = r.right - arrow_width / 2 - 3, y = (r.top + r.bottom) / 2 - 1;
                for (int i = 0; i < 3; ++i) fill(h, dc, {x + i, y + i, x + 5 - i, y + i + 1}, able ? 19 : 17);
            }
        }
        if (custom && (answer & after_paint) && !h.gone()) {
            draw.stage = 0x10002; // CDDS_ITEMPOSTPAINT
            h.notify(-12, &draw, sizeof draw);
        }
    }

    void content(Host& h, Va dc) {
        rebuild(h);
        CustomDraw draw;
        draw.stage = 1; // CDDS_PREPAINT
        draw.dc = dc;
        draw.area = h.area();
        background(h, dc);
        if (h.gone()) return;
        const auto answer = h.notify(-12, &draw, sizeof draw); // NM_CUSTOMDRAW
        if (h.gone()) return;
        if (!(answer & skip))
            for (int i = 0; i < count() && !h.gone(); ++i)
                if (!(items[std::size_t(i)].b.state & hidden)) draw_button(h, dc, i, answer & each_item);
        if (h.gone()) return;
        if (int(mark[0]) >= 0 && valid(int(mark[0]))) {
            const auto r = items[mark[0]].place;
            const int x = mark[1] & 1 ? r.right : r.left; // TBIMHT_AFTER
            frame(h, dc, {x - 1, r.top, x + 1, r.bottom}, mark_color, mark_color);
        }
        if (answer & after_paint) {
            draw.stage = 2;
            h.notify(-12, &draw, sizeof draw);
        }
    }

    // TB_SETSTYLE, or the program changed the window style.
    void restyle(Host& h, Word next) {
        const Word old = std::exchange(look, next);
        if ((old ^ next) & wrapable) {
            if (!(next & wrapable)) for (auto& item : items) item.b.state &= ~wrap;
            measure(h);
        } else arrange(h);
    }

    // Messages between a child of the toolbar, such as a combo box, and the
    // program go through the toolbar.
    std::optional<Va> tip_text(Host& h, Va record) {
        const int code = h.c.memory.read<int>(record + 16);
        if (code != -530 && code != -520) return {}; // TTN_GETDISPINFOW, A
        const int index = find(int(h.c.memory.read<Va>(record + 8)));
        if (index < 0) return {};
        // NMTTDISPINFO: the text is at 24, its buffer of 80 characters at 32.
        const std::size_t unit = unicode ? 2 : 1;
        Scratch page(h.c.memory, 512 * unit);
        struct { Va text; int capacity, item; Va data; } ask{page.address, 512, items[std::size_t(index)].b.command, items[std::size_t(index)].b.data};
        h.c.memory.write(page.address, Word{});
        h.notify(unicode ? tip_wide : tip_ansi, &ask, sizeof ask);
        if (h.gone()) return 0;
        auto text = ask.text > 0xffff ? string(h, ask.text, !unicode) : std::u16string{};
        if (text.empty()) {
            if (unicode || code != -530) return {};
            // The program expects the ANSI record: 80 characters at 32, then
            // the module, flags and data.
            Scratch narrow(h.c.memory, 136);
            std::array<std::uint8_t, 24> header;
            h.c.memory.read(record, header.data(), header.size());
            h.c.memory.write(narrow.address, header);
            h.c.memory.write(narrow.address + 16, -520);
            h.c.memory.write(narrow.address + 24, narrow.address + 32);
            h.c.memory.write(narrow.address + 32, std::array<std::uint8_t, 104>{});
            h.c.memory.write(narrow.address + 120, h.c.memory.read<Word>(record + 200));
            h.c.memory.write(narrow.address + 128, h.c.memory.read<Va>(record + 208));
            const auto result = h.parent(0x4e, h.c.memory.read<Va>(record + 8), narrow.address);
            if (h.gone()) return 0;
            const auto module = h.c.memory.read<Va>(narrow.address + 112), source = h.c.memory.read<Va>(narrow.address + 24);
            h.c.memory.write(record + 192, module);
            if (source <= 0xffff) { // a string resource
                h.c.memory.write(record + 24, source);
                return result;
            }
            text = string(h, source, true);
        }
        const auto copy = h.keep(text.c_str(), 2 * (text.size() + 1));
        h.c.memory.write(record + 24, copy);
        return 0;
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        const int index = int(w);
        auto dimensions = [](Extent e) { return Va(Word(e.width & 0xffff) | Word(e.height) << 16); };
        auto exchange = [&](std::map<Word, Va>& set) {
            const auto old = set.contains(Word(w)) ? set[Word(w)] : 0;
            set[Word(w)] = l;
            h.invalidate();
            return old;
        };
        // Messages that name a button by its command.
        if ((id >= 0x401 && id <= 0x406) || (id >= 0x409 && id <= 0x40e) || id == 0x411 || id == 0x412 || id == 0x42b || id == 0x42c) {
            const int at = find(index);
            if (at < 0) return id >= 0x409 && id != 0x411 && id != 0x42b ? Va(-1) : 0;
            auto& b = items[std::size_t(at)].b;
            constexpr std::uint8_t bits[]{enabled, checked, pressed, hidden, indeterminate, marked};
            switch (id) {
            case 0x411: { // TB_SETSTATE
                const auto changed = std::exchange(b.state, std::uint8_t(l)) ^ b.state;
                if (changed & hidden) measure(h);
                else if (changed & wrap) arrange(h);
                else if (changed) h.invalidate();
                return 1;
            }
            case 0x412: return b.state;
            case 0x42b: b.image = int(l & 0xffff); h.invalidate(); return 1; // TB_CHANGEBITMAP
            case 0x42c: return Va(std::int64_t(b.image));
            }
            const auto flag = bits[(id - 0x401) % 8];
            if (id >= 0x409) return (b.state & flag) != 0;
            const auto old = b.state;
            const bool value = l & 0xffff;
            if (id == 0x402) set_check(at, value);
            else if (value) b.state |= flag;
            else b.state &= ~flag;
            if (old != b.state) {
                if (flag == hidden) arrange(h);
                h.invalidate();
            }
            return 1;
        }
        switch (id) {
        case 0x81: { // WM_NCCREATE
            Word style = h.style();
            if (!(style & 3)) style |= top;
            if (style & flat) style |= transparent;
            h.service("SetWindowLongW", {h.hwnd, Va(-16), style});
            look = style;
            return {};
        }
        case 0x01: // WM_CREATE
            look = h.style();
            unicode = h.has_parent() && h.parent(0x55, h.hwnd, 3) == 2; // WM_NOTIFYFORMAT, NF_QUERY, NFR_UNICODE
            if (h.gone()) return 0;
            measure(h);
            if (look & tooltips) tips = h.create(u"tooltips_class32", 0x80000001, 0, {}, 0, {}, 0, true); // WS_POPUP | TTS_ALWAYSTIP
            if (tips) h.service("SetWindowLongPtrW", {tips, Va(-8), h.service("GetAncestor", {h.hwnd, 2})}); // its owner is the main window
            return {};
        case 0x82: // WM_NCDESTROY
            for (const auto& s : sources) if (!s.module) h.service("DeleteObject", {s.id});
            if (made) h.service("ImageList_Destroy", {std::exchange(made, 0)});
            return {};
        case 0x02: if (tips) h.destroy(std::exchange(tips, 0)); return {};
        case 0x05: fit(h); return {}; // WM_SIZE
        case 0x7d: if (int(w) == -16) restyle(h, h.style()); return {}; // WM_STYLECHANGED
        case 0x0a: h.invalidate(); return {};
        case 0x14: background(h, w); return 1;
        case 0x30: measure(h); return 1; // WM_SETFONT
        case 0x318: content(h, w); return 0; // WM_PRINTCLIENT
        case 0x87: return hot >= 0 ? 0x81 : 1;
        case 0x100: return key(h, w);
        case 0x200: hover(h, low_word(l), high_word(l)); return 0;
        case 0x201: case 0x203: press(h, low_word(l), high_word(l)); return 0;
        case 0x202: return release(h, low_word(l), high_word(l));
        case 0x205: { // WM_RBUTTONUP
            const int x = low_word(l), y = high_word(l);
            if (mouse_report(h, -5, hit(x, y), x, y) || h.gone()) return 0; // NM_RCLICK
            return {};
        }
        case 0x215: // WM_CAPTURECHANGED
            if (const int old = std::exchange(down, -1); valid(old)) {
                items[std::size_t(old)].b.state &= ~pressed;
                h.invalidate();
            }
            return 0;
        case 0x2a3: tracking = false; if (down < 0 && !anchored) set_hot(h, -1, 1); return 0; // WM_MOUSELEAVE
        case 0x4e: // WM_NOTIFY
            if (!l) return 0;
            if (const auto result = tip_text(h, l)) return result;
            return h.parent(id, h.c.memory.read<Va>(l + 8), l);
        case 0x111: case 0x2b: case 0x2c: case 0x2d: case 0x39: // WM_COMMAND, WM_DRAWITEM, WM_MEASUREITEM, WM_DELETEITEM, WM_COMPAREITEM
            return h.parent(id, w, l);
        case 0x413: { // TB_ADDBITMAP
            if (!l) return Va(-1);
            return add_bitmap(h, index, h.c.memory.read<Va>(l), h.c.memory.read<Va>(l + 8));
        }
        case 0x432: { // TB_LOADIMAGES
            if (l != Va(-1)) return 0;
            return add_bitmap(h, 0, l, w) == Va(-1) ? 0 : Va(standard_count(w));
        }
        case 0x414: case 0x444: { // TB_ADDBUTTONSA, W
            if (w > 65535 || (w && !l)) return 0;
            std::vector<Item> added;
            for (Va i = 0; i < w; ++i) added.push_back(import(h, l + i * sizeof(Button), id == 0x414));
            return insert(h, count(), std::move(added));
        }
        case 0x415: case 0x443: // TB_INSERTBUTTONA, W
            if (!l) return 0;
            return insert(h, index < 0 ? count() : std::min(index, count()), {import(h, l, id == 0x415)});
        case 0x416: { // TB_DELETEBUTTON
            if (!valid(index)) return 0;
            report(h, deleting, index);
            if (h.gone() || !valid(index)) return 0;
            items.erase(items.begin() + index);
            hot = down = -1;
            arrange(h);
            return 1;
        }
        case 0x417:
            if (!valid(index) || !l) return 0;
            h.c.memory.write(l, items[std::size_t(index)].b);
            return 1;
        case 0x418: return Va(count());
        case 0x419: return Va(std::int64_t(find(index)));
        case 0x41c: case 0x44d: return l ? add_strings(h, w, l, id == 0x41c) : Va(-1); // TB_ADDSTRINGA, W
        case 0x41d: case 0x433: { // TB_GETITEMRECT, TB_GETRECT
            const int at = id == 0x433 ? find(index) : valid(index) ? index : -1;
            if (at < 0 || !l || (items[std::size_t(at)].b.state & hidden)) return 0;
            h.c.memory.write(l, items[std::size_t(at)].place);
            return 1;
        }
        case 0x41e: return 0; // TB_BUTTONSTRUCTSIZE
        case 0x41f: { // TB_SETBUTTONSIZE
            size = {std::max(int(l & 0xffff), image.width + padding.width), std::max(int(l >> 16 & 0xffff), image.height + padding.height)};
            margin = look & flat ? 0 : 2;
            arrange(h);
            return 1;
        }
        case 0x420: { // TB_SETBITMAPSIZE; -1 leaves a side as it is
            const int width = low_word(l), height = high_word(l);
            const Extent next{width < 0 ? image.width : std::max(width, 1), height < 0 ? image.height : std::max(height, 1)};
            if (next.width == image.width && next.height == image.height) return 1;
            image = next;
            if (made && lists[0] == made) stale = true;
            measure(h);
            return 1;
        }
        case 0x421: fit(h); return 0; // TB_AUTOSIZE
        case 0x423: return tips;
        case 0x424: tips = w; return 0;
        case 0x427: { // TB_SETROWS
            set_rows(int(w & 0xffff), w >> 16 & 0xffff);
            arrange(h);
            const auto all = bounds();
            if (l) h.c.memory.write(l, all);
            if (!(look & no_resize)) h.resize(h.area().right, all.bottom + 4 - margin);
            return 0;
        }
        case 0x428: return Va(rows);
        case 0x429: return 0; // TB_GETBITMAPFLAGS
        case 0x42a: // TB_SETCMDID
            if (!valid(index)) return 0;
            items[std::size_t(index)].b.command = int(l);
            return 1;
        case 0x42d: case 0x44b: { // TB_GETBUTTONTEXTA, W
            const int at = find(index);
            if (at < 0 || label(items[std::size_t(at)]).empty()) return Va(-1);
            return give(h, label(items[std::size_t(at)]), l, 65536, id == 0x42d);
        }
        case 0x42f: indent = index; arrange(h); return 1; // TB_SETINDENT
        case 0x430: { // TB_SETIMAGELIST
            const auto old = lists.contains(Word(w)) ? lists[Word(w)] : 0;
            lists[Word(w)] = l;
            if (!w) {
                Extent next{1, 1};
                if (l) {
                    Scratch page(h.c.memory, 8);
                    if (h.service("ImageList_GetIconSize", {l, page.address, page.address + 4})) next = h.c.memory.read<Extent>(page.address);
                }
                if (next.width != image.width || next.height != image.height) {
                    image = next;
                    measure(h, true);
                }
            }
            h.invalidate();
            return old;
        }
        case 0x431: rebuild(h); return lists.contains(Word(w)) ? lists[Word(w)] : 0;
        case 0x434: return exchange(hot_lists);
        case 0x435: return hot_lists.contains(Word(w)) ? hot_lists[Word(w)] : 0;
        case 0x436: return exchange(disabled_lists);
        case 0x437: return disabled_lists.contains(Word(w)) ? disabled_lists[Word(w)] : 0;
        case 0x438: { // TB_SETSTYLE
            const Word next = Word(l);
            h.service("SetWindowLongW", {h.hwnd, Va(-16), (h.style() & 0xffff0000) | (next & 0xffff)});
            if (!h.gone()) restyle(h, next);
            return 0;
        }
        case 0x439: return look | (h.style() & 0x10000000); // WS_VISIBLE changes with the window
        case 0x43a: return dimensions(size);
        case 0x43b: // TB_SETBUTTONWIDTH
            least = low_word(l);
            most = high_word(l);
            measure(h);
            return 1;
        case 0x43c: text_rows = index; measure(h); return 1; // TB_SETMAXTEXTROWS
        case 0x43d: return Va(text_rows);
        case 0x43f: case 0x441: return l ? get_info(h, index, l, id == 0x441) : Va(-1); // TB_GETBUTTONINFOW, A
        case 0x440: case 0x442: return l ? set_info(h, index, l, id == 0x442) : 0;
        case 0x445: return l ? Va(std::int64_t(hit(h.c.memory.read<int>(l), h.c.memory.read<int>(l + 4)))) : Va(-1); // TB_HITTEST
        case 0x446: return std::exchange(text_format, (text_format & ~Word(w)) | (Word(l) & Word(w))); // TB_SETDRAWTEXTFLAGS
        case 0x447: return Va(std::int64_t(hot));
        case 0x448: case 0x45e: { // TB_SETHOTITEM, TB_SETHOTITEM2
            const int old = hot;
            if (index < count()) set_hot(h, std::max(index, -1), id == 0x45e ? Word(l) : 0);
            return Va(std::int64_t(old));
        }
        case 0x449: return std::exchange(anchored, w != 0);
        case 0x44a: return anchored;
        case 0x44e: case 0x45a: { // TB_MAPACCELERATORA, W
            const auto command = accelerator(char16_t(w));
            if (!command) return 0;
            if (l) h.c.memory.write(l, *command);
            return 1;
        }
        case 0x44f: if (l) h.c.memory.write(l, mark); return 1; // TB_GETINSERTMARK
        case 0x450: if (l) mark = h.c.memory.read<std::array<Word, 2>>(l); h.invalidate(); return 1;
        case 0x451: { // TB_INSERTMARKHITTEST
            const int x = low_word(w), y = high_word(w), at = hit(x, y);
            const std::array<Word, 2> found{Word(at < 0 ? -1 : at),
                at < 0 ? 2u : x > (items[std::size_t(at)].place.left + items[std::size_t(at)].place.right) / 2 ? 1u : 0u};
            if (l) h.c.memory.write(l, found);
            return at >= 0;
        }
        case 0x452: { // TB_MOVEBUTTON
            if (!valid(index)) return 0;
            const int to = std::clamp(int(l), 0, count() - 1);
            auto moved = items[std::size_t(index)];
            items.erase(items.begin() + index);
            items.insert(items.begin() + to, std::move(moved));
            hot = -1;
            arrange(h);
            return 1;
        }
        case 0x453: case 0x463: { // TB_GETMAXSIZE, TB_GETIDEALSIZE(height)
            if (!l) return 0;
            int total{};
            for (const auto& item : items) if (!(item.b.state & hidden)) total += item.place.right - item.place.left;
            const Extent all{total, size.height};
            if (id == 0x453) h.c.memory.write(l, all);
            else h.c.memory.write(l + (w ? 4 : 0), w ? all.height : all.width);
            return 1;
        }
        case 0x454: { // TB_SETEXTENDEDSTYLE
            const Word bits = w ? Word(w) : ~Word{}, old = extended;
            extended = (old & ~bits) | (Word(l) & bits);
            if ((old ^ extended) & mixed) measure(h);
            else arrange(h);
            return old;
        }
        case 0x455: return extended;
        case 0x456: return dimensions(padding);
        case 0x457: return dimensions(std::exchange(padding, Extent{low_word(l), high_word(l)}));
        case 0x458: h.invalidate(); return std::exchange(mark_color, Word(l));
        case 0x459: return mark_color;
        case 0x45b: case 0x45c: { // TB_GETSTRINGW, A
            const auto which = w >> 16 & 0xffff;
            if (which >= pool.size()) return Va(-1);
            return give(h, pool[which], l, w & 0xffff, id == 0x45c);
        }
        case 0x462: return Va(lists.size());
        case 0x467: { // TB_GETITEMDROPDOWNRECT
            if (!valid(index) || !l) return 0;
            auto r = items[std::size_t(index)].place;
            r.left = r.right - arrow_width;
            h.c.memory.write(l, r);
            return 1;
        }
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
