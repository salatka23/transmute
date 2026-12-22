#pragma once

#include "win64/gui/control.hpp"
#include "win64/gui/scratch.hpp"

#include <limits>
#include <utility>

namespace transmute::win64::controls {

// ComboBox. Its items belong to a list box window of the class ComboLBox and
// the text the user types to an Edit window; CB_* item messages go to the
// list. Messages, styles and notifications: Microsoft Learn.
class ComboBox : public Control {
    enum : Word { edit_id = 1001, list_id = 1000 };
    enum : Word { // CBN_*
        sel_change = 1, double_click, set_focus, kill_focus, edit_change, edit_update,
        drop_down, close_up, sel_end_ok, sel_end_cancel
    };
    static constexpr int button_width = 17, most = std::numeric_limits<int>::max();

    Va edit_{}, list_{};
    Word style_{};
    int field_{18};         // height of the selection field (CB_GETITEMHEIGHT -1)
    int drop_height_{};     // the window with its list, as the program sized it
    int drop_width_{};      // CB_SETDROPPEDWIDTH
    int min_visible_{30};   // CB_SETMINVISIBLE
    int opened_{-1};        // the selection when the list was dropped
    bool dropped_{}, focused_{}, extended_ui_{}, resizing_{}, syncing_{};
    std::u16string cue_;

    bool simple() const { return (style_ & 3) == 1; }
    bool editable() const { return (style_ & 3) != 3; }
    bool owner_draw() const { return style_ & 0x30; }
    int total() const { return field_ + 6; }

    Rect button(int width) const {
        return simple() ? Rect{} : Rect{std::max(0, width - button_width - 2), 2, std::max(0, width - 2), field_ + 4};
    }
    Rect item(int width) const { return {3, 3, std::max(3, width - (simple() ? 3 : button_width + 3)), 3 + field_}; }

    Word list_style() const {
        Word result = 0x44008001 | (strings() ? 0x40 : 0) | (style_ & 0x30) | (style_ & 0x200000); // LBS_NOTIFY, LBS_COMBOBOX
        if (style_ & 0x100) result |= 2;       // CBS_SORT
        if (style_ & 0x400) result |= 0x100;   // CBS_NOINTEGRALHEIGHT
        if (style_ & 0x800) result |= 0x1000;  // CBS_DISABLENOSCROLL
        return result | (simple() ? 0x10000000 : 0x800000); // WS_VISIBLE, WS_BORDER
    }
    Word edit_style() const {
        Word result = 0x50000100;              // WS_CHILD | WS_VISIBLE | ES_NOHIDESEL
        if (style_ & 0x40) result |= 0x80;     // CBS_AUTOHSCROLL
        if (style_ & 0x2000) result |= 8;      // CBS_UPPERCASE
        if (style_ & 0x4000) result |= 0x10;   // CBS_LOWERCASE
        if (style_ & 0x80) result |= 0x400;    // CBS_OEMCONVERT
        return result;
    }

    // The list box message with the same meaning and arguments.
    static Word list_message(Word id) {
        switch (id) {
        case 0x143: return 0x180; // ADDSTRING
        case 0x144: return 0x182; // DELETESTRING
        case 0x145: return 0x18d; // DIR
        case 0x146: return 0x18b; // GETCOUNT
        case 0x147: return 0x188; // GETCURSEL
        case 0x148: return 0x189; // GETLBTEXT
        case 0x149: return 0x18a; // GETLBTEXTLEN
        case 0x14a: return 0x181; // INSERTSTRING
        case 0x14c: return 0x18f; // FINDSTRING
        case 0x150: return 0x199; // GETITEMDATA
        case 0x151: return 0x19a; // SETITEMDATA
        case 0x153: return 0x1a0; // SETITEMHEIGHT
        case 0x154: return 0x1a1; // GETITEMHEIGHT
        case 0x158: return 0x1a2; // FINDSTRINGEXACT
        case 0x159: return 0x1a5; // SETLOCALE
        case 0x15a: return 0x1a6; // GETLOCALE
        case 0x15b: return 0x18e; // GETTOPINDEX
        case 0x15c: return 0x197; // SETTOPINDEX
        case 0x15d: return 0x193; // GETHORIZONTALEXTENT
        case 0x15e: return 0x194; // SETHORIZONTALEXTENT
        case 0x161: return 0x1a8; // INITSTORAGE
        default: return 0;
        }
    }

    int selection(Host& h) const { return int(h.send(list_, 0x188)); }
    void repaint(Host& h) {
        if (h.gone()) return;
        h.invalidate();
        h.update();
    }
    std::u16string label(Host& h, int i) const {
        if (i < 0 || !strings()) return {};
        const auto length = h.send(list_, 0x18a, Va(i));
        if (length > 1 << 20) return {};
        Scratch page(h.c.memory, 2 * (length + 1));
        const auto copied = h.send(list_, 0x189, Va(i), page.address);
        return copied <= length ? h.c.wide(page.address, length + 1) : std::u16string{};
    }
    // Shows the selected item in the selection field.
    void show_selection(Host& h) {
        if (h.gone()) return;
        if (!editable()) { repaint(h); return; }
        const auto text = label(h, selection(h));
        syncing_ = true;
        h.set_text(edit_, text);
        if (!h.gone()) h.send(edit_, 0xb1, 0, most);
        syncing_ = false;
    }
    void select(Host& h, int i) {
        if (h.send(list_, 0x186, Va(i)) != Va(-1) && i >= 0) h.send(list_, 0x197, Va(i));
    }
    // The user chose another item. The edit window still has the old text
    // while the parent hears of it.
    void chosen(Host& h) {
        h.command(sel_change);
        show_selection(h);
    }

    void lay(Host& h) {
        const auto area = h.area(), base = h.on_screen(h.hwnd), at = item(area.right);
        const auto place = [&](Va window, Rect r) {
            if (window) h.place(window, {base.left + r.left, base.top + r.top, base.left + r.right, base.top + r.bottom});
        };
        place(edit_, at);
        if (simple() && !h.gone()) place(list_, {0, total(), area.right, std::max(total(), area.bottom)});
    }
    // A closed combo box is as tall as its selection field.
    void fit(Host& h) {
        if (!simple()) {
            resizing_ = true;
            h.resize(h.area().right, total());
            resizing_ = false;
        }
        if (!h.gone()) lay(h);
        if (!h.gone()) h.invalidate();
    }
    void field(Host& h, int height) {
        drop_height_ += height - field_;
        field_ = height;
        fit(h);
    }

    void open(Host& h) {
        if (dropped_ || simple()) return;
        h.command(drop_down);
        if (h.gone() || dropped_) return;
        opened_ = selection(h);
        if (editable() && opened_ < 0) { // the item the user has typed
            const auto text = h.text(edit_);
            if (!text.empty()) {
                Scratch page(h.c.memory, 2 * (text.size() + 1));
                h.c.memory.write(page.address, text.c_str(), 2 * (text.size() + 1));
                opened_ = int(h.send(list_, 0x18f, Va(-1), page.address));
                if (opened_ >= 0) select(h, opened_);
            }
        }
        const int count = int(h.send(list_, 0x18b)), room = drop_height_ - total();
        const auto row = [&](int i) { return std::max(1, int(h.send(list_, 0x1a1, Va(i)))); };
        const bool variable = style_ & 0x20;
        int rows = 0, height = 0;
        const int limit = std::min(count, room >= row(0) ? most : min_visible_);
        while (rows < limit) {
            const int next = variable ? row(rows) : row(0);
            if (room >= row(0) && height + next > room) break;
            height += next;
            ++rows;
        }
        if ((style_ & 0x400) && room > 0) height = room; // CBS_NOINTEGRALHEIGHT
        if (!count) height = std::max(1, std::min(room, row(0)));
        const auto base = h.on_screen(h.hwnd), screen = h.screen();
        const int width = std::max(drop_width_, base.right - base.left);
        int top = base.bottom;
        if (top + height > screen.bottom && base.top - height >= screen.top) top = base.top - height;
        dropped_ = true;
        h.popup(list_, {base.left, top, base.left + width, top + height});
        if (h.gone()) return;
        if (opened_ >= 0) h.send(list_, 0x197, Va(std::max(0, opened_ >= rows ? opened_ - rows + 1 : 0)));
        h.capture(true, list_);
        repaint(h);
    }
    void close(Host& h, bool accept) {
        if (!dropped_) return;
        dropped_ = false;
        const int now = selection(h);
        if (!accept && now != opened_) select(h, opened_);
        h.command(accept ? sel_end_ok : sel_end_cancel);
        if (h.gone()) return;
        h.capture(false, list_);
        h.show(list_, false);
        if (h.gone()) return;
        h.command(close_up);
        if (h.gone()) return;
        if (accept && now != opened_) chosen(h);
        else repaint(h);
    }

    void gain(Host& h) {
        if (std::exchange(focused_, true)) return;
        if (edit_) h.send(edit_, 0xb1, 0, most);
        else repaint(h);
        if (!h.gone()) h.command(set_focus);
    }
    void lose(Host& h) {
        if (!std::exchange(focused_, false)) return;
        h.send(h.hwnd, 0x202, 0, Va(-1));
        if (dropped_) close(h, false);
        else if (!h.gone()) h.command(sel_end_cancel);
        if (h.gone()) return;
        if (edit_) h.send(edit_, 0xb1);
        else repaint(h);
        if (!h.gone()) h.command(kill_focus);
    }

    static bool navigates(Va key) { return key == 0x26 || key == 0x28 || key == 0x21 || key == 0x22; }
    // Keys that belong to the list, wherever the focus is.
    bool key(Host& h, Word id, Va w, Va l) {
        const bool alt = id == 0x104 && (l & 0x20000000);
        if ((w == 0x73 && !alt && !extended_ui_) || (alt && (w == 0x26 || w == 0x28))) { // F4, Alt+Up, Alt+Down
            if (dropped_) close(h, true);
            else open(h);
            return !simple();
        }
        if (id != 0x100) return false;
        if (dropped_ && (w == 13 || w == 27)) { close(h, w == 13); return true; }
        if (extended_ui_ && !dropped_ && !simple() && w == 0x28) { open(h); return true; }
        if (!navigates(w) && (editable() || (w != 0x23 && w != 0x24 && w != 0x25 && w != 0x27))) return false;
        h.send(list_, id, w, l);
        return true;
    }
    bool wants(Host& h, Va message) const { // WM_GETDLGCODE for a message
        if (!dropped_ || !message || h.c.memory.read<Word>(message + 8) != 0x100) return false;
        const auto w = h.c.memory.read<Va>(message + 16);
        return w == 13 || w == 27;
    }

public:
    explicit ComboBox(Word style) : style_(style) {}

    bool strings() const override { return !owner_draw() || (style_ & 0x200); }
    int height(int requested) override {
        if (simple()) return requested;
        if (!drop_height_) drop_height_ = requested;
        return total();
    }

    std::optional<Va> child_input(Host& h, Va child, Word id, Va w, Va l) override {
        if (child == edit_) {
            if ((id == 0x100 || id == 0x104) && key(h, id, w, l)) return 0;
            if (id == 0x102 && dropped_ && (w == 13 || w == 27)) return 0;
            if (id == 0x87 && wants(h, l)) return 0x8d;
            if (id == 0x20a) return message(h, id, w, l);
            return {};
        }
        if (child != list_ || !dropped_) return {};
        const auto at = Word(h.send(list_, 0x1a9, 0, l)); // LB_ITEMFROMPOINT
        const bool inside = !(at >> 16) && at != 0xffff;
        switch (id) {
        case 0x200:
            if (inside && int(at) != selection(h)) h.send(list_, 0x186, at);
            return 0;
        case 0x201: case 0x203:
            if (inside) h.send(list_, 0x186, at);
            else close(h, false);
            return 0;
        case 0x202:
            if (inside) { h.send(list_, 0x186, at); close(h, true); }
            return 0;
        case 0x21: return 3; // WM_MOUSEACTIVATE: MA_NOACTIVATE
        default: return {};
        }
    }

    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        switch (id) {
        case 1: {
            field_ = h.line_height() + 2;
            if (owner_draw()) {
                struct Measure { Word type, id, index, width, height, pad; Va data; };
                Scratch page(m, sizeof(Measure));
                m.write(page.address, Measure{3, Word(h.id()), ~0u, Word(h.area().right), Word(field_), 0, 0});
                h.parent(0x2c, h.id(), page.address);
                if (h.gone()) return Va(-1);
                field_ = std::clamp(int(m.read<Measure>(page.address).height), 1, 0x7fff);
            }
            if (simple()) drop_height_ = h.area().bottom;
            const auto area = h.area();
            if (editable()) {
                edit_ = h.create(u"Edit", edit_style(), 0, item(area.right), edit_id, h.text(h.hwnd));
                if (!edit_) return Va(-1);
            }
            list_ = simple() ? h.create(u"ComboLBox", list_style(), 0x200, {0, total(), area.right, std::max(total(), area.bottom)},
                                        list_id, {}, h.hwnd)
                             : h.create(u"ComboLBox", list_style(), 0x80, {0, 0, area.right, 0}, list_id, {}, h.hwnd, true);
            if (!list_) return Va(-1);
            fit(h);
            return 0;
        }
        case 0x82: // WM_NCDESTROY: a drop-down list is a child of the desktop
            if (list_) h.destroy(std::exchange(list_, 0));
            return {};
        case 5:
            if (resizing_ || !list_) return 0;
            if (!simple() && h.area().bottom != total()) {
                if (h.area().bottom > total()) drop_height_ = h.area().bottom;
                field_ = std::max(field_, owner_draw() ? 1 : h.line_height() + 2);
                fit(h);
            } else {
                if (simple()) drop_height_ = h.area().bottom;
                lay(h);
            }
            return 0;
        case 7:
            if (edit_) h.focus(edit_);
            else gain(h);
            return 0;
        case 8: if (!edit_) lose(h); return 0;
        case 0x0a:
            if (edit_) h.send(edit_, id, w, l);
            h.send(list_, id, w, l);
            h.invalidate();
            return {};
        case 0x0c:
            return edit_ ? h.send(edit_, id, w, l) : Va(-1);
        case 0x0d: case 0x0e: {
            if (edit_) return h.send(edit_, id, w, l);
            if (!list_) return {};
            const auto text = label(h, selection(h));
            if (id == 0x0e) return text.size();
            if (!w || !l) return 0;
            const auto n = std::min<std::size_t>(text.size(), std::size_t(w) - 1);
            m.write(l, text.data(), 2 * n);
            m.write(l + 2 * n, char16_t{});
            return n;
        }
        case 0x19: case 0x132: case 0x133: case 0x134: case 0x135: case 0x136: case 0x137: case 0x138:
            if (!h.has_parent()) return {};
            return h.parent(id, w, l); // from the edit window or the list
        case 0x30:
            if (edit_) h.send(edit_, id, w, l);
            if (list_) h.send(list_, id, w, l);
            if (!h.gone() && !owner_draw()) field(h, h.line_height() + 2);
            return 0;
        case 0x87: return wants(h, l) ? 0x85 : 0x81; // DLGC_WANTMESSAGE, WANTCHARS | WANTARROWS
        case 0x100: case 0x104:
            if (key(h, id, w, l)) return 0;
            if (edit_ && id == 0x100) return h.send(edit_, id, w, l);
            return id == 0x100 ? std::optional<Va>(0) : std::nullopt;
        case 0x102: // the list searches for an item with this first character
            if (dropped_ && (w == 13 || w == 27)) return 0;
            return h.send(edit_ ? edit_ : list_, id, w, l);
        case 0x201: case 0x203: {
            if (simple()) return 0;
            if (edit_ && !contains(button(h.area().right), l)) return 1;
            h.focus(edit_ ? edit_ : h.hwnd);
            if (h.gone()) return 1;
            if (dropped_) close(h, false);
            else open(h);
            return 1;
        }
        case 0x202: return 1;
        case 0x20a: { // WM_MOUSEWHEEL
            const int notches = high_word(w) / 120;
            if (!notches) return 0;
            if (dropped_) {
                const int top = int(h.send(list_, 0x18e)) - 3 * notches;
                h.send(list_, 0x197, Va(std::clamp(top, 0, std::max(0, int(h.send(list_, 0x18b)) - 1))));
            } else h.send(list_, 0x100, notches > 0 ? 0x26 : 0x28);
            return 0;
        }
        case 0x111: {
            const Word code = Word(w) >> 16 & 0xffff;
            if (list_ && l == list_) {
                if (code == 1) {
                    if (!dropped_) h.command(sel_end_ok);
                    if (!h.gone()) chosen(h);
                } else if (code == 2) h.command(double_click);
                else if (code == 4 && edit_) h.focus(edit_);
            } else if (edit_ && l == edit_) {
                if (code == 0x100) gain(h);
                else if (code == 0x200) lose(h);
                else if (code == 0x400 && !syncing_) h.command(edit_update);
                else if (code == 0x300 && !syncing_) {
                    h.send(list_, 0x186, Va(-1));
                    h.command(edit_change);
                }
            }
            return 0;
        }
        case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: // WM_CUT ... WM_UNDO
            return edit_ ? h.send(edit_, id, w, l) : 0;
        case 0x140: return edit_ ? h.send(edit_, 0xb0, w, l) : Va(-1); // CB_GETEDITSEL
        case 0x141: if (edit_) h.send(edit_, 0xc5, w); return 1;       // CB_LIMITTEXT
        case 0x142:
            if (!edit_) return Va(-1);
            h.send(edit_, 0xb1, Va(low_word(l)), Va(high_word(l)));
            return 1;
        case 0x14b: // CB_RESETCONTENT
            h.send(list_, 0x184);
            if (!h.gone()) show_selection(h);
            return 0;
        case 0x144: { // CB_DELETESTRING
            const bool current = int(w) == selection(h);
            const auto result = h.send(list_, 0x182, w);
            if (current && !edit_) repaint(h);
            return result;
        }
        case 0x14d: { // CB_SELECTSTRING
            const auto found = h.send(list_, 0x18c, w, l);
            if (int(found) >= 0) show_selection(h);
            return found;
        }
        case 0x14e: { // CB_SETCURSEL
            const auto result = h.send(list_, 0x186, w);
            if (int(result) >= 0) h.send(list_, 0x197, w);
            else if (int(w) != -1) h.send(list_, 0x186, Va(-1));
            show_selection(h);
            return result;
        }
        case 0x14f: // CB_SHOWDROPDOWN
            if (w) open(h);
            else close(h, false);
            return 1;
        case 0x152: { // CB_GETDROPPEDCONTROLRECT
            if (!l) return 0;
            auto r = h.on_screen(h.hwnd);
            r.right = std::max(r.right, r.left + drop_width_);
            r.bottom = r.top + (simple() ? r.bottom - r.top : drop_height_);
            m.write(l, r);
            return 1;
        }
        case 0x153: case 0x154:
            if (int(w) >= 0) return h.send(list_, list_message(id), w, l);
            if (id == 0x154) return field_;
            if (int(w) != -1 || (l & 0xffff) < 1 || (l & 0xffff) > 255) return Va(-1);
            field(h, int(l & 0xffff));
            return 0;
        case 0x155: // CB_SETEXTENDEDUI
            if (w > 1) return Va(-1);
            extended_ui_ = w;
            return 0;
        case 0x156: return extended_ui_;
        case 0x157: return simple() || dropped_;
        case 0x15f: return std::max(drop_width_, h.area().right);
        case 0x160:
            if (simple()) return Va(-1);
            if (int(w) > 0) drop_width_ = int(w);
            return std::max(drop_width_, h.area().right);
        case 0x164: { // CB_GETCOMBOBOXINFO
            struct Info { Word size; Rect item, button; Word state; Va combo, edit, list; };
            static_assert(sizeof(Info) == 64);
            if (!l || m.read<Word>(l) != sizeof(Info)) return 0;
            const int width = h.area().right;
            m.write(l, Info{sizeof(Info), item(width), button(width), simple() ? 0x8000u : dropped_ ? 8u : 0u,
                            h.hwnd, edit_ ? edit_ : h.hwnd, list_});
            return 1;
        }
        case 0x1701: min_visible_ = std::max(1, int(w)); return 1;
        case 0x1702: return min_visible_;
        case 0x1703:
            cue_ = l ? h.c.wide(l, 4096) : std::u16string{};
            h.invalidate();
            return 1;
        case 0x1704: {
            if (!l || !w) return 0;
            const auto n = std::min<std::size_t>(cue_.size(), std::size_t(w) - 1);
            m.write(l, cue_.data(), 2 * n);
            m.write(l + 2 * n, char16_t{});
            return n == cue_.size();
        }
        default:
            if (const auto other = list_message(id)) return h.send(list_, other, w, l);
            return {};
        }
    }

    void draw(Host& h) override {
        auto& canvas = h.canvas();
        const auto area = h.area();
        const auto field = item(area.right);
        const int current = edit_ ? -1 : selection(h);
        const auto text = edit_ ? std::u16string{} : label(h, current);
        if (h.gone()) return;
        const auto colors = h.colors(h.enabled() ? 0x133 : 0x138); // WM_CTLCOLOREDIT, WM_CTLCOLORSTATIC
        if (h.gone()) return;
        canvas.fill({0, 0, area.right, std::min(area.bottom, total())}, colors.ground);
        frame(canvas, {0, 0, area.right, std::min(area.bottom, total())}, 0x7a7a7a);
        if (!simple()) {
            const auto b = button(area.right);
            canvas.fill(b, 0xe7e7e7);
            const int x = (b.left + b.right) / 2, y = (b.top + b.bottom) / 2 - 2;
            for (int i = 0; i < 4; ++i) canvas.fill({x - 3 + i, y + i, x + 4 - i, y + i + 1}, h.enabled() ? 0x303030 : 0xa0a0a0);
        }
        const bool active = focused_ && !dropped_ && !edit_;
        if (!edit_ && owner_draw()) {
            struct Draw { Word type, id, index, action, state, pad; Va window, dc; Rect area; Va data; };
            Scratch page(h.c.memory, sizeof(Draw));
            Draw record{3, Word(h.id()), Word(current), 1, 0x1000u | (active ? 0x11u : 0) | (h.enabled() ? 0 : 4u), 0,
                        h.hwnd, 0, field, current < 0 ? 0 : h.send(list_, 0x199, Va(current))}; // ODS_COMBOBOXEDIT, SELECTED | FOCUS
            if (h.gone()) return;
            record.dc = h.open_dc(&field);
            h.c.memory.write(page.address, record);
            h.parent(0x2b, h.id(), page.address);
            h.close_dc(record.dc);
            if (h.gone()) return;
        } else if (!edit_) {
            const bool hint = current < 0 && !cue_.empty();
            if (active) canvas.fill(field, 0xd77800);
            canvas.text(std::array{field}, field.left + 1, field.top + std::max(0, (field_ - h.line_height()) / 2),
                        hint ? cue_ : text, active ? 0xffffff : hint || !h.enabled() ? 0x6d6d6d : colors.ink,
                        colors.paper, false, h.font());
        }
        canvas.present();
    }
};

} // namespace transmute::win64::controls
