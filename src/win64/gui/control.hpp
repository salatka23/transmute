#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::controls {

using Word = std::uint32_t;
using Rect = offscreen::Rect;
using Color = offscreen::Color;

// What a control class implemented as a Control may ask of its window. The
// window can be destroyed by any call that reaches guest code: a control
// checks gone() afterwards.
class Host {
public:
    Host(Call& call, Va window) : c(call), hwnd(window) {}
    virtual ~Host() = default;

    Call& c;
    const Va hwnd;

    virtual bool gone() const = 0;
    virtual Va id() const = 0;                     // of a child window
    virtual Word style() const = 0;
    virtual Rect area() const = 0;                 // the client area
    virtual bool enabled() = 0;
    virtual bool focused() = 0;                    // this window or one inside it
    virtual Va instance() const = 0;
    virtual offscreen::Surface& canvas() = 0;
    virtual offscreen::Style font() = 0;
    virtual Va font_handle() = 0;
    virtual int line_height() = 0;                 // tmHeight of the font
    virtual bool held(Word key) = 0;               // keyboard state of the queue

    struct Colors { Color ink, paper, ground; };
    // Sends WM_CTLCOLOR* to the parent and returns what it chose.
    virtual Colors colors(Word message) = 0;
    // WM_NOTIFY. `record` is what follows NMHDR and is read back.
    virtual Va notify(int code, void* record = nullptr, std::size_t bytes = 0) = 0;
    virtual void command(Word code) = 0;           // WM_COMMAND
    virtual bool has_parent() = 0;                 // a parent or an owner
    virtual Va parent(Word message, Va w, Va l) = 0;
    virtual Va send(Va to, Word message, Va w = 0, Va l = 0) = 0;

    // `param` is for WM_CREATE. A window on the desktop is no child of this one.
    virtual Va create(std::u16string_view klass, Word style, Word extended, Rect at, Va id,
                      std::u16string_view title = {}, Va param = 0, bool on_desktop = false) = 0;
    virtual void place(Va window, Rect at) = 0;    // on the screen, whatever its parent
    virtual void popup(Va window, Rect at) = 0;    // place and show it above all windows
    virtual Rect screen() const = 0;
    virtual void resize(int width, int height) = 0; // the client area
    virtual void adopt(Va child) = 0;              // SetParent(child, this window)
    virtual void show(Va window, bool visible) = 0;
    virtual void destroy(Va window) = 0;
    virtual Rect on_screen(Va window) = 0;         // its client area
    virtual std::u16string text(Va window) = 0;
    virtual void set_text(Va window, std::u16string_view text) = 0;

    virtual void invalidate() = 0;
    virtual void update() = 0;                     // paint now
    virtual void focus(Va window) = 0;
    virtual void capture(bool on, Va window = 0) = 0; // this window by default
    virtual void timer(Va id, Word interval) = 0;  // 0 stops it
    virtual void cursor(Word id) = 0;

    // A DC for the client area, or a part of it, for owner and custom drawing.
    virtual Va open_dc(const Rect* part = nullptr) = 0;
    virtual void close_dc(Va dc) = 0;
    // A USER32, GDI32 or image list service, by name.
    virtual Va service(std::string_view name, std::initializer_list<Va> args) = 0;
    // The bytes of a resource or file; empty when there is none, with the
    // error set.
    virtual std::vector<std::uint8_t> resource(Va module, Va name, std::u16string_view type, bool wide) = 0;
    virtual std::vector<std::uint8_t> file(std::u16string_view path) = 0;
    // A new image list with one of the sets that comctl32 has for toolbars.
    virtual Va standard_images(Word set) = 0;
    // Writes data to guest memory that stays valid until the next call.
    virtual Va keep(const void* data, std::size_t bytes) = 0;
};

// One window of a built-in class. message() returns nothing for messages
// that DefWindowProc handles.
class Control {
public:
    virtual ~Control() = default;
    virtual std::optional<Va> message(Host& host, Word id, Va w, Va l) = 0;
    virtual void draw(Host& host) = 0;
    // Keyboard and mouse input, WM_GETDLGCODE and WM_MOUSEACTIVATE on their
    // way to a child window. A result keeps the message from it.
    virtual std::optional<Va> child_input(Host&, Va /*child*/, Word /*id*/, Va /*w*/, Va /*l*/) { return {}; }
    // The height of the window when the program asks for `requested`.
    virtual int height(int requested) { return requested; }
    // Its items are strings, which differ between the A and W messages.
    virtual bool strings() const { return false; }
};

// Window class atoms of the controls made by make_control.
enum : Word {
    static_atom = 0x82, toolbar_atom = 0x91, tabs_atom = 0x92, combo_atom = 0x85, combo_list_atom = 0x86,
    trackbar_atom = 0xa0, link_atom, hotkey_atom, animate_atom, address_atom, pager_atom,
    month_atom, date_atom
};
std::unique_ptr<Control> make_control(Word atom, Word style);
// Extended styles that a new window of the class adds to its own.
Word control_edges(Word atom, Word style);

inline int low_word(Va value) { return std::int16_t(value); }
inline int high_word(Va value) { return std::int16_t(value >> 16); }
inline bool contains(const Rect& r, Va point) { return r.contains(low_word(point), high_word(point)); }

// NMCUSTOMDRAW after its NMHDR.
struct CustomDraw {
    Word stage{}, pad{};
    Va dc{};
    Rect area{};
    Va item{};
    Word state{}, pad2{};
    Va param{};
};
static_assert(sizeof(CustomDraw) == 56);

inline void frame(offscreen::Surface& canvas, Rect r, Color color) {
    canvas.fill({r.left, r.top, r.right, r.top + 1}, color);
    canvas.fill({r.left, r.bottom - 1, r.right, r.bottom}, color);
    canvas.fill({r.left, r.top, r.left + 1, r.bottom}, color);
    canvas.fill({r.right - 1, r.top, r.right, r.bottom}, color);
}

} // namespace transmute::win64::controls
