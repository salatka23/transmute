#pragma once

#include "win64/gui/desktop.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/gui/scratch.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::user_services {

// USER32 services that few programs call but many import: broadcasts,
// window arrangement, frame and scroll bar geometry, shutdown reasons,
// gesture and DPI settings, coordinate and icon directory helpers, and
// the file lists of dialog boxes. `Gui` is the window manager.
//
// Services without a counterpart on this offscreen desktop fail with the
// error that Windows documents instead of reporting success.

using Word = std::uint32_t;
using offscreen::Rect;

struct State {
    Word double_click{500}, rotation{};
    bool swapped{};
    std::map<Word, Word> hosting;       // DPI_HOSTING_BEHAVIOR per thread
    std::set<Va> shell_hooks;           // windows that get "SHELLHOOK" messages
};

// What only some windows have.
struct Extra {
    std::optional<std::u16string> shutdown_reason;
    Word help_context{}, control_dpi{}, dialog_dpi{};
    bool flashed{}; // FlashWindow: the caption shows the other state
    std::vector<std::array<Word, 3>> gestures; // GESTURECONFIG: id, want, block
};

constexpr std::string_view names[]{
    "AnyPopup", "ArrangeIconicWindows", "BroadcastSystemMessage", "BroadcastSystemMessageA",
    "BroadcastSystemMessageW", "BroadcastSystemMessageExA", "BroadcastSystemMessageExW",
    "CalculatePopupWindowPosition", "CallMsgFilterA", "CallMsgFilterW", "CallMsgFilter",
    "CascadeWindows", "TileWindows", "CascadeChildWindows", "TileChildWindows", "CloseWindow",
    "CloseGestureInfoHandle", "GetGestureInfo", "GetGestureConfig", "SetGestureConfig",
    "DefRawInputProc", "RegisterShellHookWindow", "DeregisterShellHookWindow", "DisableProcessWindowsGhosting",
    "DlgDirListA", "DlgDirListW", "DlgDirListComboBoxA", "DlgDirListComboBoxW", "DlgDirSelectExA", "DlgDirSelectExW",
    "DlgDirSelectComboBoxExA", "DlgDirSelectComboBoxExW", "DrawCaption", "EnableMouseInPointer", "EndTask",
    "EnumDesktopWindows", "ExcludeUpdateRgn", "FlashWindow", "FlashWindowEx", "GetAltTabInfoA", "GetAltTabInfoW", "GetCurrentInputMessageSource",
    "GetDialogControlDpiChangeBehavior", "SetDialogControlDpiChangeBehavior", "GetDialogDpiChangeBehavior",
    "SetDialogDpiChangeBehavior", "GetDisplayAutoRotationPreferences", "SetDisplayAutoRotationPreferences",
    "GetDoubleClickTime", "SetDoubleClickTime", "GetKBCodePage", "GetKeyboardType", "GetMouseMovePointsEx",
    "GetScrollBarInfo", "GetTitleBarInfo", "GetSystemDpiForProcess", "GetThreadDpiHostingBehavior",
    "SetThreadDpiHostingBehavior", "GetWindowDpiHostingBehavior", "GetWindowContextHelpId",
    "SetWindowContextHelpId", "GetWindowModuleFileNameA", "GetWindowModuleFileNameW", "GetWindowModuleFileName",
    "InternalGetWindowIcon", "IsGUIThread", "IsImmersiveProcess", "IsMouseInPointerEnabled", "IsWindowArranged",
    "IsWow64Message", "LockWorkStation", "LogicalToPhysicalPoint", "PhysicalToLogicalPoint",
    "LogicalToPhysicalPointForPerMonitorDPI", "PhysicalToLogicalPointForPerMonitorDPI",
    "LookupIconIdFromDirectory", "LookupIconIdFromDirectoryEx", "MenuItemFromPoint", "OemKeyScan", "PaintDesktop",
    "PrintWindow", "RegisterPointerDeviceNotifications", "RegisterTouchHitTestingWindow", "SetDebugErrorLevel",
    "SetDisplayConfig", "SetLastErrorEx", "SetMessageQueue", "SetSystemCursor", "SetWindowsHookA",
    "SetWindowsHookW", "UnhookWindowsHook", "ShutdownBlockReasonCreate", "ShutdownBlockReasonDestroy",
    "ShutdownBlockReasonQuery", "SwapMouseButton", "SwitchToThisWindow", "UnloadKeyboardLayout",
    "UpdatePerUserSystemParameters", "UserHandleGrantAccess", "WINNLSEnableIME", "WINNLSGetEnableStatus",
    "WINNLSGetIMEHotkey", "WindowFromPhysicalPoint"};

inline bool supports(std::string_view name) { return std::ranges::find(names, name) != std::end(names); }

// The best image of a GRPICONDIR for a size and colour depth: the smallest
// one that is large enough, or else the largest.
inline Word icon_id(Call& c, Va directory, bool icon, int width, int height, bool monochrome) {
    const auto type = c.memory.read<std::uint16_t>(directory + 2), count = c.memory.read<std::uint16_t>(directory + 4);
    if (c.memory.read<std::uint16_t>(directory) || type != (icon ? 1 : 2)) return 0;
    Word best{};
    std::array<int, 3> score{};
    for (unsigned i = 0; i < count; ++i) {
        const auto entry = directory + 6 + 14 * i;
        int w, h;
        if (icon) {
            w = c.memory.read<std::uint8_t>(entry);
            h = c.memory.read<std::uint8_t>(entry + 1);
            if (!w) w = 256;
            if (!h) h = 256;
        } else { // a cursor's height counts the mask as well
            w = c.memory.read<std::uint16_t>(entry);
            h = c.memory.read<std::uint16_t>(entry + 2) / 2;
        }
        const int bits = c.memory.read<std::uint16_t>(entry + 6);
        const int over = std::max(w - width, h - height);
        const std::array<int, 3> mine{over < 0 ? 0 : 1, -std::abs(w - width) - std::abs(h - height),
                                      monochrome ? -bits : bits};
        if (!best || mine > score) {
            best = c.memory.read<std::uint16_t>(entry + 12);
            score = mine;
        }
    }
    return best;
}

template<class Gui>
struct Services {
    Gui& gui;
    Call& c;
    std::string_view name;
    using Hwnd = decltype(std::declval<Gui>().window(Va{}));

    Va fail(Word error, Va value = 0) { c.error(error); return value; }
    bool ansi() const { return name.ends_with('A'); }
    std::u16string text(Va address) {
        return !address ? std::u16string{} : ansi() ? acp::decode(c.narrow(address)) : c.wide(address);
    }
    Rect whole(const Hwnd& win) { return gui.window_rect(win); }
    static int width(Rect r) { return r.right - r.left; }
    static int height(Rect r) { return r.bottom - r.top; }
    int metric(int index) { return int(desktop::system_metric(index, gui.screen_bounds())); }

    Va broadcast() {
        // (flags, recipients*, message, w, l [, BSMINFO*])
        constexpr Word query = 1, ignore_task = 2, post = 0x10, notify = 0x100;
        const Word flags = Word(c.arg(0)), id = Word(c.arg(2));
        if (flags & ~0x7ffu) return fail(87);
        const Word wanted = c.arg(1) ? c.memory.read<Word>(c.arg(1)) : 0;
        if (wanted & ~0x1fu) return fail(87);
        if (!wanted || (wanted & 0x18)) { // BSM_ALLCOMPONENTS, BSM_ALLDESKTOPS or BSM_APPLICATIONS
            for (const auto& target : gui.broadcast_targets()) {
                if (!gui.window(target->hwnd)) continue;
                if ((flags & ignore_task) && target->thread_id == c.thread_id()) continue;
                if (flags & query) {
                    if (gui.send(c, target, id, c.arg(3), c.arg(4), ansi()) == 0x424d5144) { // BROADCAST_QUERY_DENY
                        if (c.arg(1)) c.memory.write(c.arg(1), Word(8));
                        return 0;
                    }
                } else if (flags & post) gui.post(c, target->hwnd, id, c.arg(3), c.arg(4), ansi());
                else if ((flags & notify) && target->thread_id != c.thread_id())
                    gui.transfer(c, target, id, c.arg(3), c.arg(4), ansi(), Gui::Transfer::notify, 0, 0, nullptr);
                else gui.send(c, target, id, c.arg(3), c.arg(4), ansi());
            }
        }
        if (c.arg(1)) c.memory.write(c.arg(1), Word(8)); // only applications listen here
        return 1;
    }

    // Place a popup of a size at an anchor, away from an excluded area.
    Va popup_position() {
        // (anchor POINT*, SIZE*, TPM flags, exclude RECT*, result RECT*)
        if (!c.arg(0) || !c.arg(1) || !c.arg(4)) return fail(87);
        const int x = c.memory.read<int>(c.arg(0)), y = c.memory.read<int>(c.arg(0) + 4);
        const int w = c.memory.read<int>(c.arg(1)), h = c.memory.read<int>(c.arg(1) + 4);
        const Word flags = Word(c.arg(2));
        const auto room = flags & 0x10000 ? desktop::work_area(gui.screen_bounds()) : gui.screen_bounds(); // TPM_WORKAREA
        int left = flags & 8 ? x - w : flags & 4 ? x - w / 2 : x;          // TPM_RIGHTALIGN, TPM_CENTERALIGN
        int top = flags & 0x20 ? y - h : flags & 0x10 ? y - h / 2 : y;     // TPM_BOTTOMALIGN, TPM_VCENTERALIGN
        auto fit = [&] {
            left = std::max(room.left, std::min(left, room.right - w));
            top = std::max(room.top, std::min(top, room.bottom - h));
        };
        fit();
        if (c.arg(3)) {
            const auto avoid = c.memory.read<Rect>(c.arg(3));
            auto overlaps = [&] {
                return left < avoid.right && avoid.left < left + w && top < avoid.bottom && avoid.top < top + h;
            };
            if (overlaps()) {
                const bool vertical = flags & 0x40; // TPM_VERTICAL: move vertically first
                for (int turn = 0; turn < 2 && overlaps(); ++turn) {
                    if (bool(turn) != vertical) top = avoid.bottom + h <= room.bottom ? avoid.bottom : avoid.top - h;
                    else left = avoid.right + w <= room.right ? avoid.right : avoid.left - w;
                    fit();
                }
            }
        }
        c.memory.write(c.arg(4), Rect{left, top, left + w, top + h});
        return 1;
    }

    // CascadeWindows and TileWindows(parent, how, rect, count, windows).
    Va arrange(bool cascade, bool all) {
        const Word how = Word(c.arg(1));
        Va parent = c.arg(0) == desktop::window ? 0 : c.arg(0);
        const auto owner = gui.window(parent);
        if (parent && !owner) return fail(1400);
        Rect room = owner ? owner->area : desktop::work_area(gui.screen_bounds());
        if (!all && c.arg(2)) room = c.memory.read<Rect>(c.arg(2));
        std::vector<Va> ids;
        if (!all && c.arg(4))
            for (Word i = 0; i < std::min<Word>(Word(c.arg(3)), 4096); ++i) ids.push_back(c.memory.read<Va>(c.arg(4) + 8 * i));
        else for (auto id : gui.order)
            if (gui.window(id)->parent == parent) ids.push_back(id);
        std::vector<Hwnd> targets;
        for (auto id : ids)
            if (auto w = gui.window(id); w && (w->style & 0x10000000) && !(w->style & 0x20000000) && !w->message_only &&
                w->parent == parent && (w->style & 0xc00000) == 0xc00000 &&
                !((how & 2) && (w->style & 0x08000000)))            // MDITILE_SKIPDISABLED
                targets.push_back(w);
        const int n = int(targets.size());
        int row = 0, column = 0, x = room.left, y = room.top;
        int columns = 1;
        while (columns * columns < n) ++columns;
        if (how & 1) while (columns > 1 && columns * columns > n) --columns; // MDITILE_HORIZONTAL: wide tiles
        for (int i = 0; i < n; ++i) {
            const auto& w = targets[std::size_t(cascade ? n - 1 - i : i)];
            if (!gui.window(w->hwnd)) continue;
            Rect r;
            if (cascade) {
                const int step = metric(4) + metric(8);             // SM_CYCAPTION + SM_CYDLGFRAME
                const int wide = width(room) * 3 / 4, high = height(room) * 3 / 4;
                if (x + wide > room.right) x = room.left;
                if (y + high > room.bottom) y = room.top;
                r = {x, y, x + wide, y + high};
                x += step;
                y += step;
            } else {
                // The last columns take one more row when the windows do not fill a square.
                const int base = n / columns, extra = n % columns;
                const int rows = base + (column >= columns - extra ? 1 : 0);
                const int wide = width(room) / columns, high = height(room) / rows;
                r = {room.left + wide * column, room.top + high * row, room.left + wide * (column + 1), room.top + high * (row + 1)};
                if (++row == rows) { row = 0; ++column; }
            }
            if (w->style & 0x01000000) gui.display(c, w, 9);
            const Word fixed = w->style & 0x00040000 ? 0 : 1;       // without WS_THICKFRAME the size stays
            gui.position(c, w, {w->hwnd, 0, r.left, r.top, width(r), height(r), (cascade ? 0x10u : 0x14u) | fixed});
        }
        return Va(n);
    }

    Va gestures(const Hwnd& win) {
        // (hwnd, reserved, [flags for Get,] count, configs, size)
        const bool set = name.starts_with("Set");
        if (set) {
            const Word count = Word(c.arg(2));
            if (Word(c.arg(1)) || !count || count > 256 || !c.arg(3) || Word(c.arg(4)) != 12) return fail(87);
            std::vector<std::array<Word, 3>> list(count);
            c.memory.read(c.arg(3), list.data(), 12 * count);
            for (const auto& item : list)
                if ((item[1] & item[2]) || (!item[0] && count != 1)) return fail(87); // want and block conflict
            if (!list[0][0]) gui.extra(win).gestures = list;
            else for (const auto& item : list) {
                auto& known = gui.extra(win).gestures;
                std::erase_if(known, [&](const auto& old) { return old[0] == item[0]; });
                known.push_back(item);
            }
            return 1;
        }
        const Word flags = Word(c.arg(2)), size = Word(c.arg(5));
        if (Word(c.arg(1)) || (flags & ~1u) || !c.arg(3) || !c.arg(4) || size != 12) return fail(87);
        const Word count = c.memory.read<Word>(c.arg(3));
        for (Word i = 0; i < count && i < 256; ++i) {
            auto item = c.memory.read<std::array<Word, 3>>(c.arg(4) + 12 * i);
            item[1] = item[0] == 4 ? 0x13u : item[0] ? 1u : 0u;    // GID_PAN with gutter and inertia; others all
            item[2] = item[0] == 4 ? 0xcu : 0u;                    // no single-finger panning by default
            for (auto at = win; at; at = flags & 1 ? gui.window(at->parent) : nullptr) {
                const auto& known = gui.extra(at).gestures;
                const auto it = std::ranges::find_if(known, [&](const auto& old) { return old[0] == item[0]; });
                if (it != known.end()) { item = *it; break; }
            }
            c.memory.write(c.arg(4) + 12 * i, item);
        }
        return 1;
    }

    Va caption(const Hwnd& win) {
        // (hwnd, dc, rect, DC_* flags): the title bar as DefWindowProc draws it.
        const Word flags = Word(c.arg(3));
        if (!c.arg(2)) return 0;
        auto r = c.memory.read<Rect>(c.arg(2));
        const bool on = flags & 1, button = flags & 0x10;           // DC_ACTIVE, DC_INBUTTON
        Scratch page(c.memory);
        c.memory.write(page.address, r);
        gui.nested("FillRect", c, {c.arg(1), page.address, desktop::brush_base + (button ? 15 : on ? 2 : 3)});
        r.left += 2;
        if (flags & 4) {                                           // DC_ICON
            const int side = metric(49);
            if (const auto icon = gui.window_icon(win, 0))
                gui.nested("DrawIconEx", c, {c.arg(1), Va(Word(r.left)), Va(Word(r.top + (height(r) - side) / 2)), icon,
                                             Va(Word(side)), Va(Word(side)), 0, 0, 3});
            r.left += side + 2;
        }
        if (flags & 8) {                                           // DC_TEXT
            const auto old_ink = gui.nested("SetTextColor", c, {c.arg(1), desktop::color(button ? 18 : on ? 9 : 19)});
            const auto old_mode = gui.nested("SetBkMode", c, {c.arg(1), 1});
            const auto title = win->title.substr(0, 512);
            c.memory.write(page.address, r);
            c.memory.write(page.address + 32, title.c_str(), 2 * title.size() + 2);
            // DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS
            gui.nested("DrawTextW", c, {c.arg(1), page.address + 32, title.size(), page.address, 0x8824});
            gui.nested("SetBkMode", c, {c.arg(1), old_mode});
            gui.nested("SetTextColor", c, {c.arg(1), old_ink});
        }
        return 1;
    }

    Va scroll_bar(const Hwnd& win) {
        // SCROLLBARINFO: size, rectangle, button length, thumb, reserved, six states
        struct Info { Word size; Rect bar; int button, thumb_top, thumb_bottom, reserved; Word state[6]; };
        static_assert(sizeof(Info) == 60);
        if (!c.arg(2) || c.memory.read<Word>(c.arg(2)) != sizeof(Info)) return fail(87);
        const auto object = std::int32_t(Word(c.arg(1)));
        if (object != -4 && object != -5 && object != -6) return fail(87);
        const auto client = gui.screen_rect(win);
        Info info{};
        info.size = sizeof(info);
        const int side = metric(2);
        std::size_t index = object == -5 ? 1 : 0;                  // OBJID_VSCROLL, OBJID_HSCROLL
        bool vertical = object == -5, present = true;
        if (object == -4) {                                        // OBJID_CLIENT: a scroll bar control
            if (win->control != 0x84) return fail(87);
            info.bar = whole(win);
            vertical = win->style & 1;
        } else {
            present = win->style & (vertical ? 0x200000u : 0x100000u);
            info.bar = vertical ? Rect{client.right, client.top, client.right + side, client.bottom}
                                : Rect{client.left, client.bottom, client.right, client.bottom + side};
        }
        const auto& scroll = win->scroll[index];
        const int length = vertical ? height(info.bar) : width(info.bar);
        info.button = std::min(side, length / 2);
        const int track = length - 2 * info.button;
        const std::int64_t range = std::int64_t(scroll.high) - scroll.low + 1;
        if (track > 0 && range > 0 && std::int64_t(scroll.page) < range) {
            const int thumb = std::clamp(scroll.page ? int(std::int64_t(track) * scroll.page / range) : side, std::min(8, track), track);
            const auto free = range - std::max<std::int64_t>(scroll.page, 1);
            const int at = free > 0 ? int((track - thumb) * std::int64_t(scroll.position - scroll.low) / free) : 0;
            info.thumb_top = info.button + at;
            info.thumb_bottom = info.thumb_top + thumb;
        }
        if (!present) info.state[0] = 0x8000;                       // STATE_SYSTEM_INVISIBLE
        else if (scroll.arrows == 3 || (object == -4 && (win->style & 0x08000000))) info.state[0] = 1;
        c.memory.write(c.arg(2), info);
        return 1;
    }

    // Whether the window looked active before. The caption is not drawn
    // here, so only this state changes; FLASHW_STOP (0) restores it.
    Va flash(const Hwnd& win, Word how) {
        auto& flashed = gui.extra(win).flashed;
        const bool active = gui.input_of(win).active == win->hwnd;
        const bool before = active != flashed;
        flashed = how && !flashed;
        return before;
    }

    Va title_bar(const Hwnd& win) {
        struct Info { Word size; Rect bar; Word state[6]; };
        static_assert(sizeof(Info) == 44);
        if (!c.arg(1) || c.memory.read<Word>(c.arg(1)) != sizeof(Info)) return fail(87);
        Info info{};
        info.size = sizeof(info);
        const auto edge = gui.border(win);
        const auto r = whole(win);
        constexpr Word focusable = 0x100000, invisible = 0x8000, unavailable = 1;
        info.state[0] = focusable;
        if ((win->style & 0xc00000) == 0xc00000)
            info.bar = {r.left + edge.left, r.top + edge.top, r.right - edge.right, r.top + edge.top + metric(win->extended & 0x80 ? 51 : 4)};
        else info.state[0] |= invisible;
        const bool buttons = (info.state[0] == focusable) && (win->style & 0x80000), either = win->style & 0x30000;
        info.state[1] = invisible;                                 // reserved
        info.state[2] = !buttons || !either ? invisible : win->style & 0x20000 ? 0 : unavailable; // minimize
        info.state[3] = !buttons || !either ? invisible : win->style & 0x10000 ? 0 : unavailable; // maximize
        info.state[4] = buttons && (win->extended & 0x400) ? 0 : invisible;                       // help
        info.state[5] = buttons ? 0 : invisible;                                                 // close
        c.memory.write(c.arg(1), info);
        return 1;
    }

    // DlgDirList: fill a list and show the directory in a static control.
    Va directory_list(bool combo) {
        // (dialog, path, list id, static id, DDL_* flags)
        const auto dialog = gui.window(c.arg(0));
        if (!dialog) return fail(1400);
        auto pattern = text(c.arg(1));
        const auto list = Word(c.arg(2)), label = Word(c.arg(3)), flags = Word(c.arg(4));
        // A path that names a directory lists it; the rest is a file pattern.
        std::u16string folder;
        if (const auto cut = pattern.find_last_of(u"\\/:"); cut != pattern.npos) {
            folder = pattern.substr(0, cut + 1);
            pattern.erase(0, cut + 1);
        }
        if (pattern.empty() || pattern == u"." || pattern == u"..") {
            folder += pattern;
            pattern = u"*.*";
        } else if (pattern.find_first_of(u"*?") == pattern.npos) {
            Scratch page(c.memory);
            const auto whole = folder + pattern;
            c.memory.write(page.address, whole.c_str(), 2 * whole.size() + 2);
            const auto kind = Word(gui.system(c, "kernel32.dll", "GetFileAttributesW", {page.address}));
            if (kind != ~0u && (kind & 0x10)) { folder = whole; pattern = u"*.*"; }
        }
        Scratch page(c.memory);
        if (!folder.empty()) {
            c.memory.write(page.address, folder.c_str(), 2 * folder.size() + 2);
            if (!Word(gui.system(c, "kernel32.dll", "SetCurrentDirectoryW", {page.address}))) return 0;
        }
        c.memory.write(page.address, pattern.c_str(), 2 * pattern.size() + 2);
        if (list) {
            const auto box = gui.control(dialog, int(list));
            if (!box) return fail(1421);
            gui.send(c, box, combo ? 0x14b : 0x184);                // CB_/LB_RESETCONTENT
            // The files by the pattern, then every directory and drive.
            const Word dir = combo ? 0x145 : 0x18d;                 // CB_DIR, LB_DIR
            if (!(flags & 0x8000)) gui.send(c, box, dir, flags & 0x27, page.address);
            Scratch all(c.memory);
            c.memory.write(all.address, u"*.*", 8);
            if (flags & 0x4010) gui.send(c, box, dir, (flags & 0x4010) | 0x8000, all.address);
        }
        if (label) {
            if (auto shown = gui.control(dialog, int(label))) {
                Scratch where(c.memory);
                gui.system(c, "kernel32.dll", "GetCurrentDirectoryW", {1024, where.address});
                auto directory = c.wide(where.address, 1024);
                for (auto& ch : directory) if (ch < 0x80) ch = char16_t(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
                c.memory.write(where.address, directory.c_str(), 2 * directory.size() + 2);
                gui.send(c, shown, 0xc, 0, where.address);
            }
        }
        // The caller's path keeps only the file pattern.
        if (c.arg(1)) {
            if (ansi()) { const auto bytes = acp::encode(pattern); c.memory.write(c.arg(1), bytes.c_str(), bytes.size() + 1); }
            else c.memory.write(c.arg(1), pattern.c_str(), 2 * pattern.size() + 2);
        }
        return 1;
    }

    Va directory_select(bool combo) {
        // (dialog, buffer, count, list id): "[dir]" gives "dir\", "[-c-]" gives "c:"
        const auto dialog = gui.window(c.arg(0));
        if (!dialog) return fail(1400);
        const auto box = gui.control(dialog, int(c.arg(3)));
        if (!box) return 0;
        const auto at = Word(gui.send(c, box, combo ? 0x147 : 0x188));
        if (at == ~0u) return 0;
        const auto size = Word(gui.send(c, box, combo ? 0x149 : 0x18a, at));
        if (size > 32767) return 0;
        Scratch page(c.memory, 2 * size + 2);
        gui.send(c, box, combo ? 0x148 : 0x189, at, page.address);
        auto item = c.wide(page.address, size + 1);
        bool special = false;
        if (item.size() > 2 && item.front() == '[' && item.back() == ']') {
            special = true;
            item = item.substr(1, item.size() - 2);
            if (item.size() == 3 && item[0] == '-' && item[2] == '-') item = {item[1], u':'};
            else item += u'\\';
        } else if (item.find(u'.') == item.npos) item += u'.';
        const int room = int(c.arg(2));
        if (c.arg(1) && room > 0) {
            if (ansi()) {
                const auto bytes = acp::encode(item).substr(0, std::size_t(room - 1));
                c.memory.write(c.arg(1), bytes.c_str(), bytes.size() + 1);
            } else {
                item.resize(std::min(item.size(), std::size_t(room - 1)));
                c.memory.write(c.arg(1), item.c_str(), 2 * item.size() + 2);
            }
        }
        return special;
    }

    Va module_name(const Hwnd& win) {
        return gui.system(c, "kernel32.dll", ansi() ? "GetModuleFileNameA" : "GetModuleFileNameW",
                          {win->instance, c.arg(1), Word(c.arg(2))});
    }

    Va print(const Hwnd& win) {
        // (hwnd, dc, flags): PW_CLIENTONLY 1; the window paints itself into the DC.
        if (Word(c.arg(2)) & ~3u) return fail(87);
        constexpr Va parts = 0x3e;                                  // every PRF_* but PRF_CHECKVISIBLE
        gui.send(c, win, 0x317, c.arg(1), Word(c.arg(2)) & 1 ? parts & ~Va(2) : parts);
        return 1;
    }

    Va shutdown_reason(const Hwnd& win) {
        if (win->thread_id != c.thread_id() && !name.ends_with("Query")) return fail(5);
        auto& reason = gui.extra(win).shutdown_reason;
        if (name.ends_with("Create")) {
            if (!c.arg(1)) return fail(87);
            reason = c.wide(c.arg(1)).substr(0, 255);
            return 1;
        }
        if (name.ends_with("Destroy")) { reason.reset(); return 1; }
        // (hwnd, buffer, count*)
        if (!c.arg(2)) return fail(87);
        if (!reason) { c.memory.write(c.arg(2), Word{0}); return 0; }
        const Word room = c.memory.read<Word>(c.arg(2)), need = Word(reason->size()) + 1;
        c.memory.write(c.arg(2), need);
        if (!c.arg(1)) return 1;
        if (room < need) return fail(122);
        c.memory.write(c.arg(1), reason->c_str(), 2 * need);
        return 1;
    }

    Va run() {
        auto& state = gui.user_state;
        // Without a window argument.
        if (name.starts_with("BroadcastSystemMessage")) return broadcast();
        if (name == "CalculatePopupWindowPosition") return popup_position();
        if (name == "CascadeWindows" || name == "TileWindows") return arrange(name == "CascadeWindows", false);
        if (name == "CascadeChildWindows" || name == "TileChildWindows") return arrange(name[0] == 'C', true);
        if (name == "AnyPopup") {
            for (auto id : gui.order)
                if (auto w = gui.window(id); !w->parent && w->owner && (w->style & 0x10000000)) return 1;
            return 0;
        }
        if (name.starts_with("CallMsgFilter")) {
            // The message filter hooks of this thread see the message first.
            if (!c.arg(0)) return 0;
            return Word(gui.filter_message(c, c.arg(0), Word(c.arg(1)))) != 0;
        }
        if (name == "GetGestureInfo" || name == "CloseGestureInfoHandle") return fail(6); // no gesture was reported
        if (name == "DefRawInputProc") return Word(c.arg(2)) == 24 ? 0 : Va(-1);
        if (name == "DisableProcessWindowsGhosting" || name == "SetDebugErrorLevel") return 0;
        if (name.starts_with("DlgDirList")) return directory_list(name.find("Combo") != name.npos);
        if (name.starts_with("DlgDirSelect")) return directory_select(name.find("Combo") != name.npos);
        if (name == "EnableMouseInPointer") return Word(c.arg(0)) ? fail(50) : fail(5); // the mouse stays a mouse
        if (name == "IsMouseInPointerEnabled" || name == "IsImmersiveProcess" || name == "IsWow64Message") return 0;
        if (name == "EnumDesktopWindows") return gui.enumerate(c, false, 0, c.arg(1), c.arg(2));
        if (name.starts_with("GetAltTabInfo")) return fail(1400);
        if (name == "GetCurrentInputMessageSource") {
            if (!c.arg(0)) return fail(87);
            c.memory.write(c.arg(0), Va{0});                        // IMDT_UNAVAILABLE, IMO_UNAVAILABLE
            return 1;
        }
        if (name == "GetDisplayAutoRotationPreferences") {
            if (!c.arg(0)) return fail(87);
            c.memory.write(c.arg(0), state.rotation);
            return 1;
        }
        if (name == "SetDisplayAutoRotationPreferences") { state.rotation = Word(c.arg(0)) & 15; return 1; }
        if (name == "GetDoubleClickTime") return state.double_click;
        if (name == "SetDoubleClickTime") {
            const Word time = Word(c.arg(0));
            state.double_click = !time ? 500 : std::min<Word>(time, 5000);
            return 1;
        }
        if (name == "GetKBCodePage") return 437;
        if (name == "GetKeyboardType") return Word(c.arg(0)) == 0 ? 4 : Word(c.arg(0)) == 2 ? 12 : 0; // enhanced
        if (name == "GetMouseMovePointsEx") return fail(Word(c.arg(0)) == 24 ? 1171 : 87, Word(-1)); // no history is kept
        if (name == "GetSystemDpiForProcess") return desktop::dpi;
        if (name == "GetThreadDpiHostingBehavior") return state.hosting[c.thread_id()];
        if (name == "SetThreadDpiHostingBehavior") {
            auto& mode = state.hosting[c.thread_id()];
            if (Word(c.arg(0)) > 1) return Word(-1);
            return std::exchange(mode, Word(c.arg(0)));
        }
        if (name == "IsGUIThread") return 1; // calling USER32 gave the thread its queue
        if (name == "SetMessageQueue" || name == "UpdatePerUserSystemParameters") return 1;
        if (name == "LockWorkStation" || name == "SetSystemCursor") return fail(5);
        if (name.starts_with("LookupIconIdFromDirectory")) {
            if (!c.arg(0)) return 0;
            const bool icon = Word(c.arg(1)), sized = name.ends_with("Ex");
            const Word flags = sized ? Word(c.arg(4)) : 0;
            int w = sized ? int(c.arg(2)) : 0, h = sized ? int(c.arg(3)) : 0;
            if (!w) w = metric(icon ? 11 : 13);
            if (!h) h = metric(icon ? 12 : 14);
            return icon_id(c, c.arg(0), icon, w, h, flags & 1);
        }
        if (name == "OemKeyScan") {
            // An OEM character's scan code, with the shift state above it.
            const auto key = Word(gui.nested("VkKeyScanW", c, {c.arg(0) & 0xff}));
            if ((key & 0xffff) == 0xffff) return Word(-1);
            return Word(gui.nested("MapVirtualKeyW", c, {key & 0xff, 0})) | (key & 0xff00) << 8;
        }
        if (name == "PaintDesktop") {
            Scratch page(c.memory);
            if (!Word(gui.nested("GetClipBox", c, {c.arg(0), page.address}))) return 0;
            return gui.nested("FillRect", c, {c.arg(0), page.address, desktop::brush_base + 1});
        }
        if (name == "SetDisplayConfig") return 50;                  // the virtual display has one fixed path
        if (name == "SetLastErrorEx") { c.error(Word(c.arg(0))); return 0; }
        if (name.starts_with("SetWindowsHook"))
            return gui.set_hook(c, int(c.arg(0)), c.arg(1), c.thread_id());
        if (name == "UnhookWindowsHook") return gui.unhook(c, std::int32_t(Word(c.arg(0))), c.arg(1));
        if (name == "SwapMouseButton") return std::exchange(state.swapped, Word(c.arg(0)) != 0);
        if (name == "UnloadKeyboardLayout") return c.arg(0) ? 1 : fail(87);
        if (name.starts_with("WINNLS")) return 0;                   // no input method editor
        if (name == "WindowFromPhysicalPoint") return gui.nested("WindowFromPoint", c, {c.arg(0)});
        if (name == "ExcludeUpdateRgn") {
            auto win = gui.window(c.arg(1));
            if (!win) return fail(1400);
            const auto region = gui.nested("CreateRectRgn", c, {0, 0, 0, 0});
            const auto kind = gui.nested("GetUpdateRgn", c, {c.arg(1), region, 0});
            const auto result = gui.nested("ExtSelectClipRgn", c, {c.arg(0), region, 4}); // RGN_DIFF
            gui.nested("DeleteObject", c, {region});
            return kind ? result : 0;
        }
        if (name == "FlashWindowEx") {
            struct Request { Word size, pad; Va hwnd; Word flags, count, timeout, tail; };
            static_assert(sizeof(Request) == 32);
            Request request;
            try { request = c.memory.read<Request>(c.arg(0)); }
            catch (const MemoryFault&) { return fail(998); }
            const auto win = gui.window(request.hwnd);
            if (request.size != sizeof(Request) || !win) return fail(87);
            return flash(win, request.flags & 7);
        }
        if (name == "UserHandleGrantAccess") return gui.window(c.arg(0)) ? 1 : fail(1400);

        // The first argument is a window.
        const auto win = gui.window(c.arg(0));
        if (name == "MenuItemFromPoint") {
            // (hwnd, menu, point): -1 outside every item
            const auto at = c.arg(2);
            Scratch page(c.memory);
            const int count = int(gui.nested("GetMenuItemCount", c, {c.arg(1)}));
            for (int i = 0; i < count; ++i)
                if (gui.nested("GetMenuItemRect", c, {c.arg(0), c.arg(1), Va(Word(i)), page.address}) &&
                    c.memory.read<Rect>(page.address).contains(int(at), int(at >> 32))) return Va(Word(i));
            return Word(-1);
        }
        if (name == "RegisterPointerDeviceNotifications" || name == "RegisterTouchHitTestingWindow")
            return win ? 1 : fail(1400);
        if (!win) return fail(1400);
        if (name == "ArrangeIconicWindows") {
            for (auto id : gui.order)
                if (auto w = gui.window(id); w->parent == win->hwnd && (w->style & 0x20000000)) return metric(39);
            return 0;
        }
        if (name == "FlashWindow") return flash(win, Word(c.arg(1)) ? 1 : 0);
        if (name == "CloseWindow") { gui.display(c, win, 6); return 1; }
        if (name.ends_with("GestureConfig")) return gestures(win);
        if (name == "RegisterShellHookWindow") { state.shell_hooks.insert(win->hwnd); return 1; }
        if (name == "DeregisterShellHookWindow") return state.shell_hooks.erase(win->hwnd) ? 1 : 0;
        if (name == "DrawCaption") return caption(win);
        if (name == "EndTask") { gui.post(c, win->hwnd, 0x10, 0, 0); return 1; }
        if (name == "GetScrollBarInfo") return scroll_bar(win);
        if (name == "GetTitleBarInfo") return title_bar(win);
        if (name == "GetDialogControlDpiChangeBehavior") return gui.extra(win).control_dpi;
        if (name == "GetDialogDpiChangeBehavior") return gui.extra(win).dialog_dpi;
        if (name == "SetDialogControlDpiChangeBehavior" || name == "SetDialogDpiChangeBehavior") {
            // (hwnd, mask, values)
            const Word mask = Word(c.arg(1)), values = Word(c.arg(2));
            const bool control = name.find("Control") != name.npos;
            if ((mask | values) & ~(control ? 3u : 7u)) return fail(87);
            auto& target = control ? gui.extra(win).control_dpi : gui.extra(win).dialog_dpi;
            target = (target & ~mask) | (values & mask);
            return 1;
        }
        if (name == "GetWindowDpiHostingBehavior" || name == "IsWindowArranged") return 0;
        if (name == "GetWindowContextHelpId") return gui.extra(win).help_context;
        if (name == "SetWindowContextHelpId") { gui.extra(win).help_context = Word(c.arg(1)); return 1; }
        if (name.starts_with("GetWindowModuleFileName")) return module_name(win);
        if (name == "InternalGetWindowIcon") {
            const Word kind = Word(c.arg(1));
            if (kind > 2) return fail(87);
            auto icon = gui.window_icon(win, kind);
            if (!icon) icon = gui.nested("LoadIconW", c, {0, 32512}); // IDI_APPLICATION
            return icon ? gui.nested("CopyIcon", c, {icon}) : 0;
        }
        if (name.find("LogicalPoint") != name.npos || name.find("PhysicalPoint") != name.npos)
            return c.arg(1) ? 1 : fail(87);                         // one scale for every window
        if (name == "PrintWindow") return print(win);
        if (name.starts_with("ShutdownBlockReason")) return shutdown_reason(win);
        if (name == "SwitchToThisWindow") { gui.activate(c, win); return 0; }
        return 0;
    }
};

} // namespace transmute::win64::user_services
