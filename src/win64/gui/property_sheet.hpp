#pragma once

#include "win64/gui/dialogs.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/gui/pictures.hpp"

#include <functional>
#include <string>
#include <vector>

namespace transmute::win64::sheets {

using controls::Host;
using controls::Extent;
using controls::Rect;
using Word = std::uint32_t;

// PROPSHEETPAGE. An HPROPSHEETPAGE is the address of a copy of it.
namespace page {
constexpr Va flags = 4, instance = 8, dialog = 16, icon = 24, title = 32, procedure = 40, param = 48,
             callback = 56, reference = 64, heading = 72, subheading = 80;
enum : Word { indirect = 1, use_title = 8, has_help = 0x20, use_reference = 0x40, use_callback = 0x80,
              premature = 0x400, hide_header = 0x800, use_heading = 0x1000, use_subheading = 0x2000 };
constexpr Word smallest = 72; // PROPSHEETPAGE_V1_SIZE
}

// What the window manager does for a sheet besides Host.
struct Site {
    std::function<std::u16string(Va module, Va id)> string;                       // LoadString
    std::function<std::pair<Va, Va>(Va module, Va name, bool ansi)> dialog;       // a dialog template and its size
    std::function<std::optional<bool>(Va page)> known;                            // whether an HPROPSHEETPAGE is ANSI
    std::function<Va(Va dialog)> first;                                           // its first tab stop
    std::function<void(Call&, Extent client)> settle;                             // gives the new sheet its size and position
    std::function<bool(Call&, Va message)> keys;                                  // IsDialogMessage
};

// A property sheet or wizard: a dialog with one child dialog per page. The
// window manager passes the messages of the sheet's window to message().
class Sheet {
public:
    enum : Word { proptitle = 1, use_icon = 2, use_icon_id = 4, pages_inline = 8, has_finish = 0x10, wizard_flag = 0x20,
                  start_by_name = 0x40, no_apply = 0x80, use_callback = 0x100, help = 0x200, modeless = 0x400,
                  context_help = 0x1000, aero = 0x4000, header = 0x80000, lite = 0x400000,
                  wizard97 = 0x1000000, no_context_help = 0x2000000 };
    // Dialog IDs that programs know: they move, hide and rename these controls.
    enum : Word { ok = 1, cancel = 2, help_button = 9, tab = 0x3020, apply_button = 0x3021, back = 0x3023, next = 0x3024,
                  finish = 0x3025, line = 0x3026 };

    Sheet(Site services, Word options, bool narrow) : site(std::move(services)), flags(options), ansi(narrow) {}

    std::optional<Va> result; // once the user has finished with the sheet
    bool wizard() const { return flags & (wizard_flag | wizard97 | aero | lite); }
    bool empty() const { return pages.empty(); }

    // The template that PSCB_PRECREATE shows to the program.
    static constexpr Va template_bytes = 1024;
    void frame(Memory& memory, Va at) const {
        Word style = 0x80c80000u | 0xc0; // WS_POPUP | WS_CAPTION | WS_SYSMENU, DS_MODALFRAME | DS_SETFONT
        if (wizard() ? (flags & context_help) != 0 : !(flags & no_context_help)) style |= 0x2000; // DS_CONTEXTHELP
        const struct { Word style, extended; std::uint16_t count; std::int16_t x, y, width, height; std::uint16_t menu, klass, title, points; }
            head{style, 0, 0, 0, 0, 200, 100, 0, 0, 0, 8};
        memory.write(at, &head, 26);
        constexpr char16_t face[] = u"MS Shell Dlg";
        memory.write(at + 26, face, sizeof face);
    }

    void build(Host& h, dialogs::Units units, Va icon) {
        this->units = units;
        auto add = [&](std::u16string_view klass, Word id, Word style, std::u16string_view title) {
            const auto child = h.create(klass, style | 0x54000000, 0, {}, id, title); // WS_CHILD | VISIBLE | CLIPSIBLINGS
            if (child) h.send(child, 0x30, h.font_handle());
        };
        auto button = [&](Word id, bool shown, std::u16string_view title, Word kind = 0) {
            add(u"Button", id, 0x10000 | kind, title); // WS_TABSTOP
            if (!shown) show(h, id, false);
        };
        if (wizard()) {
            add(u"Static", line, 0x10, {}); // SS_ETCHEDHORZ
            button(back, true, u"< &Back");
            button(next, true, u"&Next >", 1);
            button(finish, flags & has_finish, u"Finish");
        } else button(ok, true, u"OK", 1);
        button(cancel, true, u"Cancel");
        if (!wizard()) button(apply_button, !(flags & no_apply), u"&Apply");
        if (!wizard()) enable(h, apply_button, false);
        button(help_button, flags & help, u"Help");
        add(u"SysTabControl32", tab, 0x10000, {});
        if (wizard()) show(h, tab, false);
        h.send(h.hwnd, 0x401, wizard() ? next : ok); // DM_SETDEFID
        if (icon) h.send(h.hwnd, 0x80, 0, icon); // WM_SETICON
    }

    // Adds a page. `handle` may also be the program's own PROPSHEETPAGE.
    bool add(Host& h, Va handle, std::size_t at) {
        if (!handle) return false;
        Page entry{handle};
        if (auto narrow = site.known(handle)) entry.ansi = *narrow;
        else {
            if (h.c.memory.read<Word>(handle) < page::smallest) return false;
            entry.ansi = ansi;
            if (!measure(h, entry)) return false; // before the copy: its callback must not run for nothing
            handle = entry.handle = h.service(ansi ? "CreatePropertySheetPageA" : "CreatePropertySheetPageW", {handle});
            if (!handle) return false;
        }
        if (!measure(h, entry)) return false;
        at = std::min(at, pages.size());
        if ((word(h, handle, page::flags) & page::premature) && !create(h, entry)) return false;
        if (h.gone()) return false;
        pages.insert(pages.begin() + std::ptrdiff_t(at), entry);
        if (active >= int(at)) ++active;
        Scratch buffer(h.c.memory, sizeof(Item) + 2 * (entry.title.size() + 1));
        const auto text = buffer.address + sizeof(Item);
        h.c.memory.write(text, entry.title.c_str(), 2 * (entry.title.size() + 1));
        h.c.memory.write(buffer.address, Item{1, 0, 0, 0, text, 0, -1, 0});
        h.send(item(h, tab), 0x133e, at, buffer.address); // TCM_INSERTITEMW
        return true;
    }

    // Sizes the sheet for its largest page and puts everything in place.
    void arrange(Host& h) {
        Extent largest{units.x(60), units.y(40)};
        for (const auto& p : pages) {
            largest.width = std::max(largest.width, p.size.width);
            largest.height = std::max(largest.height, p.size.height + (banner(h, p) ? heading_height() : 0));
        }
        const int gap = units.x(4), row = units.y(14), wide = units.x(50);
        Extent client;
        Rect outline{};
        if (wizard()) {
            body = flags & (wizard97 | aero) ? Rect{0, 0, largest.width, largest.height} :
                                               Rect{gap, gap, gap + largest.width, gap + largest.height};
            client = {std::max(body.right + body.left, 5 * wide + 6 * gap), body.bottom + row + 4 * gap};
            put(h, line, {0, body.bottom + gap, client.width, body.bottom + gap + 2});
        } else {
            Scratch buffer(h.c.memory, sizeof(Rect));
            h.c.memory.write(buffer.address, Rect{0, 0, largest.width, largest.height});
            h.send(item(h, tab), 0x1328, 1, buffer.address); // TCM_ADJUSTRECT: display area to window
            outline = h.c.memory.read<Rect>(buffer.address);
            const Extent around{outline.right - outline.left, outline.bottom - outline.top};
            body = {gap - outline.left, gap - outline.top, gap - outline.left + largest.width, gap - outline.top + largest.height};
            client = {std::max(around.width + 2 * gap, 3 * wide + 4 * gap), around.height + row + 3 * gap};
            put(h, tab, {gap, gap, client.width - gap, gap + around.height});
        }
        if (std::exchange(settled, true)) h.resize(client.width, client.height);
        else site.settle(h.c, client);
        if (h.gone()) return;
        // The visible buttons end at the right edge; hidden ones would follow.
        const Word order[]{back, next, finish, ok, cancel, apply_button, help_button};
        int x = client.width - gap;
        for (auto id : order) if (visible(h, id)) x -= wide + (id == back ? 0 : gap);
        x += gap;
        for (const bool shown : {true, false})
            for (auto id : order) {
                if (!item(h, id) || visible(h, id) != shown) continue;
                // Finish takes the place of Next unless both are there.
                int left = x;
                if (!shown && (id == finish || id == next)) left = on_client(h, id == finish ? next : finish).left;
                else x += wide + (id == back ? 0 : gap);
                put(h, id, {left, client.height - gap - row, left + wide, client.height - gap});
            }
        for (const auto& p : pages) if (p.hwnd) place(h, p);
    }

    void start(Host& h, int index) {
        arrange(h);
        if (!h.gone() && !pages.empty()) select(h, std::clamp(index, 0, int(pages.size()) - 1), 1, false);
    }

    int find(Host& h, Word resource) const { // the page with this dialog template
        for (std::size_t i = 0; i < pages.size(); ++i)
            if (!(word(h, pages[i].handle, page::flags) & page::indirect) && resource &&
                h.c.memory.read<Va>(pages[i].handle + page::dialog) == resource) return int(i);
        return -1;
    }

    std::vector<Va> release() { // the pages, once the window is gone
        std::vector<Va> handles;
        for (const auto& p : std::exchange(pages, {})) handles.push_back(p.handle);
        return handles;
    }

    // Keys that work in the whole sheet, before IsDialogMessage.
    bool key(Host& h, Word id, Va code) {
        if (id != 0x100 || !h.held(0x11) || pages.empty()) return false; // WM_KEYDOWN, VK_CONTROL
        const int step = code == 0x22 || (code == 0x09 && !h.held(0x10)) ? 1 : // VK_NEXT, VK_TAB
                         code == 0x21 || code == 0x09 ? -1 : 0;                // VK_PRIOR
        if (!step) return false;
        const int count = int(pages.size());
        if (wizard()) press(h, step > 0 ? 1 : 0, true);
        else select(h, (active + step + count) % count, step, true);
        return true;
    }

    std::optional<Va> message(Host& h, Word id, Va w, Va l) {
        switch (id) {
        case 0x10: leave(h, true); return 0; // WM_CLOSE
        case 0x0f: return paint(h);
        case 0x111: return command(h, w, l); // WM_COMMAND
        case 0x4e: { // WM_NOTIFY
            if (!l || h.c.memory.read<Va>(l) != item(h, tab)) return {};
            const int code = h.c.memory.read<int>(l + 16);
            if (code == -552) // TCN_SELCHANGING
                return active >= 0 && notify(h, pages[std::size_t(active)], kill_active) ? 1 : 0;
            if (code == -551) select(h, int(h.send(item(h, tab), 0x130b)), 1, false); // TCN_SELCHANGE, TCM_GETCURSEL
            return 0;
        }
        case 0x465: // PSM_SETCURSEL(index, page)
            return select(h, index_of(l) >= 0 ? index_of(l) : int(w), 1, true);
        case 0x466: // PSM_REMOVEPAGE(index, page)
            remove(h, index_of(l) >= 0 ? index_of(l) : int(w));
            return 0;
        case 0x467: { // PSM_ADDPAGE
            const bool done = add(h, l, pages.size());
            if (done && !h.gone()) renew(h);
            return done;
        }
        case 0x477: { // PSM_INSERTPAGE(index or page before it, page)
            std::size_t at = w;
            if (w > 0xffff) {
                const int before = index_of(w);
                if (before < 0) return 0;
                at = std::size_t(before) + 1;
            }
            const bool done = add(h, l, at);
            if (done && !h.gone()) renew(h);
            return done;
        }
        case 0x468: case 0x46d: { // PSM_CHANGED, PSM_UNCHANGED
            bool any{};
            for (auto& p : pages) {
                if (p.hwnd == w) p.changed = id == 0x468;
                any |= p.changed;
            }
            if (!wizard()) enable(h, apply_button, any);
            return 0;
        }
        case 0x469: restart = std::max<Word>(restart, 2); return 0; // PSM_RESTARTWINDOWS
        case 0x46a: restart = 3; return 0;                         // PSM_REBOOTSYSTEM
        case 0x46b: // PSM_CANCELTOCLOSE
            enable(h, cancel, false);
            h.set_text(item(h, ok), u"Close");
            return 0;
        case 0x46c: // PSM_QUERYSIBLINGS
            for (std::size_t i = 0; i < pages.size(); ++i)
                if (const Va hwnd = pages[i].hwnd)
                    if (const auto answer = h.send(hwnd, id, w, l); answer || h.gone()) return answer;
            return 0;
        case 0x46e: return apply(h, false); // PSM_APPLY
        case 0x46f: case 0x478: caption(h, text(h, l, id == 0x46f), w & proptitle); return 0; // PSM_SETTITLEA, W
        case 0x470: wizard_buttons(h, Word(l ? l : w)); return 0; // PSM_SETWIZBUTTONS
        case 0x471: press(h, int(w), false); return 1;            // PSM_PRESSBUTTON
        case 0x472: return select(h, find(h, Word(l)), 1, true);  // PSM_SETCURSELID
        case 0x473: case 0x479: // PSM_SETFINISHTEXTA, W
            if (l) h.set_text(item(h, finish), text(h, l, id == 0x473));
            show(h, back, false);
            show(h, next, false);
            show(h, finish, true);
            enable(h, finish, true);
            h.send(h.hwnd, 0x401, finish);
            return 0;
        case 0x474: return item(h, tab);
        case 0x475: return keys(h, l); // PSM_ISDIALOGMESSAGE
        case 0x476: return active >= 0 && !result ? pages[std::size_t(active)].hwnd : 0; // PSM_GETCURRENTPAGEHWND
        case 0x47d: case 0x47e: case 0x47f: case 0x480: // PSM_SETHEADERTITLE, PSM_SETHEADERSUBTITLE
            if (w < pages.size()) {
                (id < 0x47f ? pages[w].heading : pages[w].subheading) = text(h, l, id & 1);
                h.invalidate();
            }
            return 0;
        case 0x481: // PSM_HWNDTOINDEX
            for (std::size_t i = 0; i < pages.size(); ++i) if (w && pages[i].hwnd == w) return i;
            return Va(-1);
        case 0x482: return w < pages.size() ? pages[w].hwnd : 0;    // PSM_INDEXTOHWND
        case 0x483: return Va(std::int64_t(index_of(l)));           // PSM_PAGETOINDEX
        case 0x484: return w < pages.size() ? pages[w].handle : 0;  // PSM_INDEXTOPAGE
        case 0x485: return Va(std::int64_t(find(h, Word(l))));      // PSM_IDTOINDEX
        case 0x486: { // PSM_INDEXTOID
            if (w >= pages.size() || (word(h, pages[w].handle, page::flags) & page::indirect)) return 0;
            const auto name = h.c.memory.read<Va>(pages[w].handle + page::dialog);
            return name <= 0xffff ? name : 0;
        }
        case 0x487: return result.value_or(0);                      // PSM_GETRESULT
        case 0x488: arrange(h); return 1;                           // PSM_RECALCPAGESIZES
        case 0x489: h.set_text(item(h, next), text(h, l, false)); return 0; // PSM_SETNEXTTEXTW
        case 0x48a: case 0x48b: // PSM_SHOWWIZBUTTONS, PSM_ENABLEWIZBUTTONS (state, which)
            for (const auto& [bit, button] : {std::pair<Word, Word>{1, back}, {2, next}, {4, finish}, {0x10, cancel}})
                if (l & bit) id == 0x48a ? show(h, button, w & bit) : enable(h, button, w & bit);
            return 0;
        case 0x48c: { // PSM_SETBUTTONTEXTW
            for (const auto& [bit, button] : {std::pair<Word, Word>{1, back}, {2, next}, {4, finish}, {0x10, cancel}})
                if (w == bit) h.set_text(item(h, button), text(h, l, false));
            return 0;
        }
        default: return {};
        }
    }

    // The title of the sheet. PSH_PROPTITLE makes "X Properties" of "X".
    void caption(Host& h, std::u16string title, bool properties) {
        if (properties) title += u" Properties";
        h.set_text(h.hwnd, title);
    }

private:
    // Notifications are sent as WM_NOTIFY and answered in DWLP_MSGRESULT.
    enum : int { set_active = -200, kill_active = -201, applying = -202, reset = -203, help_asked = -205, going_back = -206,
                 going_on = -207, finishing = -208, query_cancel = -209, translate_key = -212, initial_focus = -213 };
    struct Item { Word mask, state, state_mask, pad; Va text; int length, image; Va param; }; // TCITEMW
    static_assert(sizeof(Item) == 40);
    struct Page {
        Va handle{}, hwnd{};
        bool ansi{}, changed{};
        std::u16string title{}, heading{}, subheading{};
        Extent size{};
    };

    Site site;
    Word flags, restart{};
    bool ansi, moving{}, settled{};
    std::vector<Page> pages;
    int active{-1};
    dialogs::Units units;
    Rect body{}; // where the pages go

    static Word word(Host& h, Va page, Va offset) { return h.c.memory.read<Word>(page + offset); }
    std::u16string text(Host& h, Va address, bool narrow) const {
        return !address ? std::u16string{} : narrow ? acp::decode(h.c.narrow(address)) : h.c.wide(address);
    }
    // A string of the page, or the resource with this ID.
    std::u16string string(Host& h, const Page& p, Va offset) const {
        const auto value = h.c.memory.read<Va>(p.handle + offset);
        return value > 0xffff ? text(h, value, p.ansi) : value ? site.string(h.c.memory.read<Va>(p.handle + page::instance), value) :
                                                                 std::u16string{};
    }
    static Va item(Host& h, Word id) { return h.service("GetDlgItem", {h.hwnd, id}); }
    static bool visible(Host& h, Word id) {
        const auto hwnd = item(h, id);
        return hwnd && (h.service("GetWindowLongW", {hwnd, Va(-16)}) & 0x10000000);
    }
    static void show(Host& h, Word id, bool on) { if (const auto hwnd = item(h, id)) h.show(hwnd, on); }
    static void enable(Host& h, Word id, bool on) { if (const auto hwnd = item(h, id)) h.service("EnableWindow", {hwnd, on}); }
    static Rect on_client(Host& h, Word id) {
        auto r = h.on_screen(item(h, id));
        const auto base = h.on_screen(h.hwnd);
        return {r.left - base.left, r.top - base.top, r.right - base.left, r.bottom - base.top};
    }
    static void move(Host& h, Va hwnd, Rect r, Word extra) {
        auto at = [](int v) { return Va(std::int64_t(v)); };
        if (hwnd) h.service("SetWindowPos", {hwnd, 0, at(r.left), at(r.top), at(r.right - r.left), at(r.bottom - r.top), 0x10 | extra});
    }
    static void put(Host& h, Word id, Rect r) { move(h, item(h, id), r, 4); } // SWP_NOZORDER
    int index_of(Va handle) const {
        for (std::size_t i = 0; i < pages.size(); ++i) if (pages[i].handle == handle) return int(i);
        return -1;
    }

    // Wizard 97: a page may have a heading on a white band above it.
    int heading_height() const { return units.y(36); }
    bool banner(Host& h, const Page& p) const {
        return (flags & (wizard97 | aero)) && !(word(h, p.handle, page::flags) & page::hide_header) &&
               (!p.heading.empty() || !p.subheading.empty() || (flags & header));
    }

    std::pair<Va, Va> source(Host& h, const Page& p) const {
        const auto name = h.c.memory.read<Va>(p.handle + page::dialog);
        if (word(h, p.handle, page::flags) & page::indirect) return {name, 16u << 20};
        return site.dialog(h.c.memory.read<Va>(p.handle + page::instance), name, p.ansi);
    }

    // Reads the size and the texts of a page. False without a template.
    bool measure(Host& h, Page& p) const {
        try {
            const auto [address, length] = source(h, p);
            const auto parsed = dialogs::parse(h.c.memory, address, length);
            p.size = {parsed.units.x(parsed.frame.width), parsed.units.y(parsed.frame.height)};
            const Word options = word(h, p.handle, page::flags);
            p.title = options & page::use_title ? string(h, p, page::title) :
                      parsed.frame.title ? h.c.wide(parsed.frame.title) : std::u16string{};
            if (h.c.memory.read<Word>(p.handle) >= page::subheading + 8) {
                if (options & page::use_heading) p.heading = string(h, p, page::heading);
                if (options & page::use_subheading) p.subheading = string(h, p, page::subheading);
            }
            return true;
        } catch (const dialogs::Invalid& e) { h.c.error(e.code); return false; }
    }

    bool create(Host& h, Page& p) {
        const Word options = word(h, p.handle, page::flags);
        const auto read = [&](Va offset) { return h.c.memory.read<Va>(p.handle + offset); };
        if (options & page::use_callback)
            if (const auto callback = read(page::callback))
                if (!Word(h.c.callback(callback, std::array<Va, 3>{0, 2, p.handle}))) return false; // PSPCB_CREATE
        try {
            const auto [address, length] = source(h, p);
            const auto end = dialogs::parse(h.c.memory, address, length).end;
            std::vector<std::uint8_t> bytes(std::size_t(end - address));
            h.c.memory.read(address, bytes.data(), bytes.size());
            const bool extended = bytes[0] == 1 && bytes[2] == 0xff;
            const std::size_t style_at = extended ? 12 : 0, extended_at = extended ? 8 : 4;
            Word style, more;
            std::memcpy(&style, bytes.data() + style_at, 4);
            std::memcpy(&more, bytes.data() + extended_at, 4);
            // A child without a frame of its own, shown by the sheet.
            style = (style & ~0x98cf0080u) | 0x40000404; // WS_CHILD, DS_CONTROL | DS_3DLOOK
            more = (more & ~0x40501u) | 0x10000;         // WS_EX_CONTROLPARENT
            std::memcpy(bytes.data() + style_at, &style, 4);
            std::memcpy(bytes.data() + extended_at, &more, 4);
            Staging copy(h.c.memory, bytes.size());
            h.c.memory.write(copy.address, bytes.data(), bytes.size());
            p.hwnd = h.service(p.ansi ? "CreateDialogIndirectParamA" : "CreateDialogIndirectParamW",
                               {read(page::instance), copy.address, h.hwnd, read(page::procedure), p.handle});
        } catch (const dialogs::Invalid& e) { h.c.error(e.code); return false; }
        if (h.gone() || !p.hwnd) return false;
        place(h, p);
        return !h.gone();
    }

    void place(Host& h, const Page& p) const {
        Rect at = body;
        if (banner(h, p)) at.top += heading_height();
        move(h, p.hwnd, at, 0); // above the tab control
    }

    Va notify(Host& h, const Page& p, int code, Va param = 0) const {
        if (!p.hwnd) return 0;
        const struct { Va from, id; int code; Word pad; Va param; } record{h.hwnd, 0, code, 0, param}; // PSHNOTIFY
        Scratch buffer(h.c.memory, sizeof record);
        h.c.memory.write(buffer.address, record);
        return h.send(p.hwnd, 0x4e, 0, buffer.address);
    }

    // Makes a page the current one, unless the current one objects. A page
    // that declines or cannot be created makes way for the next one.
    bool select(Host& h, int index, int step, bool ask) {
        if (moving || index < 0 || index >= int(pages.size())) return false;
        if (ask && active >= 0 && notify(h, pages[std::size_t(active)], kill_active)) return false;
        if (h.gone()) return false;
        moving = true;
        const Va old = active >= 0 ? pages[std::size_t(active)].hwnd : 0;
        int chosen = -1;
        for (std::size_t tries = 2 * pages.size() + 1; tries && index >= 0 && index < int(pages.size()); --tries) {
            if (!pages[std::size_t(index)].hwnd) {
                Page made = pages[std::size_t(index)];
                const bool good = create(h, made);
                if (h.gone()) return false;
                index = index_of(made.handle); // creating it may have changed the list
                if (index < 0) break;
                if (!good) {
                    drop(h, index);
                    if (index >= int(pages.size())) index = int(pages.size()) - 1;
                    continue;
                }
                pages[std::size_t(index)].hwnd = made.hwnd;
            }
            const auto answer = notify(h, pages[std::size_t(index)], set_active);
            if (h.gone()) return false;
            if (answer == Va(-1) || Word(answer) == ~0u) { index += step; continue; }
            if (answer) {
                if (const int other = find(h, Word(answer)); other >= 0 && other != index) { index = other; continue; }
            }
            chosen = index;
            break;
        }
        moving = false;
        if (chosen < 0) return true;
        active = chosen;
        const auto page = pages[std::size_t(active)];
        h.send(item(h, tab), 0x130c, Va(active)); // TCM_SETCURSEL
        if (wizard() && !(flags & (wizard97 | aero)) && (word(h, page.handle, page::flags) & page::use_title)) h.set_text(h.hwnd, page.title);
        if (old != page.hwnd && old) h.show(old, false);
        h.show(page.hwnd, true);
        if (flags & help || word(h, page.handle, page::flags) & page::has_help) {
            show(h, help_button, true);
            enable(h, help_button, word(h, page.handle, page::flags) & page::has_help);
        }
        if (flags & (wizard97 | aero)) h.invalidate();
        // Moving through the tabs with the arrow keys keeps the focus there.
        if (!h.gone() && !(h.held(37) || h.held(39))) focus(h);
        return true;
    }

    // The page says which control gets the focus; otherwise its first one,
    // or a button of the sheet when it has none.
    void focus(Host& h) {
        if (active < 0) return;
        const auto page = pages[std::size_t(active)];
        const auto first = site.first(page.hwnd);
        auto target = notify(h, page, initial_focus, first);
        if (h.gone()) return;
        if (!target || !h.service("IsWindow", {target})) {
            const Word chosen = Word(h.send(h.hwnd, 0x400)) & 0xffff; // DM_GETDEFID
            target = first ? first : item(h, wizard() ? (visible(h, next) ? next : finish) : chosen ? chosen : ok);
        }
        if (target) h.service("SendMessageW", {h.hwnd, 0x28, target, 1}); // WM_NEXTDLGCTL
    }

    // Tabs and sizes after the list of pages changed.
    void renew(Host& h) {
        arrange(h);
        if (h.gone() || pages.empty()) return;
        if (active < 0) select(h, 0, 1, false);
        else h.send(item(h, tab), 0x130c, Va(active));
    }

    void drop(Host& h, int index) {
        const auto p = pages[std::size_t(index)];
        pages.erase(pages.begin() + index);
        if (active == index) active = -1;
        else if (active > index) --active;
        h.send(item(h, tab), 0x1308, Va(index)); // TCM_DELETEITEM
        if (p.hwnd) h.destroy(p.hwnd);
        h.service("DestroyPropertySheetPage", {p.handle});
    }

    void remove(Host& h, int index) {
        if (index < 0 || index >= int(pages.size())) return;
        const bool current = index == active;
        drop(h, index);
        if (current && !h.gone() && !pages.empty()) select(h, std::min(index, int(pages.size()) - 1), 1, false);
    }

    // OK and Apply. A page that refuses becomes the current one.
    bool apply(Host& h, bool closing) {
        if (active >= 0 && notify(h, pages[std::size_t(active)], kill_active)) return false;
        for (std::size_t i = 0; i < pages.size() && !h.gone(); ++i) {
            const auto answer = Word(notify(h, pages[i], applying, closing));
            if (answer == 1 || answer == 2) { // PSNRET_INVALID, PSNRET_INVALID_NOCHANGEPAGE
                if (answer == 1 && !h.gone()) select(h, int(i), 1, false);
                return false;
            }
        }
        if (h.gone()) return false;
        for (auto& p : pages) p.changed = false;
        if (closing) return true;
        enable(h, apply_button, false);
        if (active >= 0) {
            notify(h, pages[std::size_t(active)], set_active);
            if (!h.gone()) focus(h);
        }
        return true;
    }

    void leave(Host& h, bool closed) { // Cancel, or the close button
        if (active >= 0 && notify(h, pages[std::size_t(active)], query_cancel)) return;
        for (std::size_t i = 0; i < pages.size() && !h.gone(); ++i) notify(h, pages[i], reset, closed);
        result = restart;
    }

    // PSBTN_*. `user` is false for PSM_PRESSBUTTON, which ignores the state.
    void press(Host& h, int button, bool user) {
        constexpr Word ids[]{back, next, finish, ok, apply_button, cancel, help_button};
        if (button < 0 || button >= int(std::size(ids)) || h.gone()) return;
        if (user && !h.service("IsWindowEnabled", {item(h, ids[button])})) return;
        switch (button) {
        case 0: case 1: { // PSBTN_BACK, PSBTN_NEXT
            if (active < 0) return;
            const int step = button ? 1 : -1;
            const auto answer = notify(h, pages[std::size_t(active)], button ? going_on : going_back);
            if (h.gone() || answer == Va(-1) || Word(answer) == ~0u) return;
            const int other = answer ? find(h, Word(answer)) : -1;
            const auto from = active;
            if (select(h, other >= 0 ? other : active + step, step, true) && !h.gone() && active != from) {
                const Word used = button ? next : back, wanted = h.service("IsWindowEnabled", {item(h, used)}) ? used : button ? finish : next;
                if (visible(h, wanted)) h.send(h.hwnd, 0x401, wanted);
            }
            return;
        }
        case 2: { // PSBTN_FINISH
            const auto answer = active >= 0 ? notify(h, pages[std::size_t(active)], finishing) : 0;
            if (h.gone()) return;
            if (!answer) result = restart ? restart : 1;
            else if (h.service("IsWindow", {answer})) h.focus(answer);
            return;
        }
        case 3: if (apply(h, true)) result = restart ? restart : 1; return; // PSBTN_OK
        case 4: apply(h, false); return;                                    // PSBTN_APPLYNOW
        case 5: leave(h, false); return;                                    // PSBTN_CANCEL
        default: if (active >= 0) notify(h, pages[std::size_t(active)], help_asked); return;
        }
    }

    std::optional<Va> command(Host& h, Va w, Va l) {
        constexpr Word ids[]{back, next, finish, ok, apply_button, cancel, help_button};
        const Word id = Word(w & 0xffff), code = Word(w >> 16) & 0xffff;
        for (int i = 0; i < int(std::size(ids)); ++i)
            if (id == ids[i] && !code) {
                if (item(h, id)) press(h, i, true);
                else if (id == cancel) leave(h, false);
                return 0;
            }
        // The default button may belong to the page.
        if (active >= 0 && !code && !item(h, id))
            if (const Va hwnd = pages[std::size_t(active)].hwnd)
                return h.send(hwnd, 0x111, w, h.service("GetDlgItem", {hwnd, id}));
        return {};
    }

    void wizard_buttons(Host& h, Word state) { // PSWIZB_*
        const bool ends = state & 0xc, both = flags & has_finish;
        enable(h, back, state & 1);
        show(h, finish, ends || both);
        enable(h, finish, state & 4);
        show(h, next, !ends || both);
        enable(h, next, state & 2);
        const Word chosen = state & 2 ? next : state & 4 ? finish : 0;
        if (chosen) h.send(h.hwnd, 0x401, chosen);
    }

    // Ctrl+Tab and the like, then the program's own keys, then the dialog's.
    bool keys(Host& h, Va message) {
        if (!message) return false;
        struct Message { Va hwnd; Word id, pad; Va w, l; };
        const auto m = h.c.memory.read<Message>(message);
        if (m.id < 0x100 || m.id > 0x109) return site.keys(h.c, message);
        if (key(h, m.id, m.w)) return true;
        if (active >= 0 && notify(h, pages[std::size_t(active)], translate_key, message)) return true; // PSNRET_MESSAGEHANDLED
        return !h.gone() && site.keys(h.c, message);
    }

    std::optional<Va> paint(Host& h) { // the heading of a Wizard 97 page
        if (active < 0 || !banner(h, pages[std::size_t(active)])) return {};
        const auto page = pages[std::size_t(active)];
        Scratch buffer(h.c.memory, 80); // PAINTSTRUCT
        const auto dc = h.service("BeginPaint", {h.hwnd, buffer.address});
        if (!dc) return 0;
        const auto area = h.area();
        controls::fill(h, dc, area, 16); // COLOR_BTNFACE + 1
        const Rect band{0, 0, area.right, heading_height() - 2};
        controls::fill(h, dc, band, 6); // COLOR_WINDOW + 1
        h.service("SetBkMode", {dc, 1});
        const auto old = h.service("SelectObject", {dc, h.font_handle()});
        const int left = units.x(14), row = units.y(10);
        controls::write(h, dc, page.heading, {left, units.y(5), band.right - left, units.y(5) + row}, 0x20);
        controls::write(h, dc, page.subheading, {2 * left, units.y(5) + row, band.right - left, band.bottom}, 0x10);
        h.service("SelectObject", {dc, old});
        h.service("EndPaint", {h.hwnd, buffer.address});
        return 0;
    }

public:
    // Same as PSM_ISDIALOGMESSAGE, for the loop of a modal sheet.
    bool pretranslate(Host& h, Va message) { return keys(h, message); }
};

} // namespace transmute::win64::sheets
