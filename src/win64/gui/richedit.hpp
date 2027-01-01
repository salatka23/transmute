#pragma once

// The RichEdit window classes: RichEdit (riched32.dll, version 1.0),
// RichEdit20W and RichEdit20A (riched20.dll) and RICHEDIT50W
// (msftedit.dll). The control keeps its own document and paints onto the
// window's offscreen surface. USER32 supplies a Host for each message.

#include "win64/abi/call.hpp"
#include "win64/gui/font.hpp"
#include "win64/gui/offscreen.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64::richedit {

// Class atoms in the system class table and the "controls" bit that makes
// each family visible once its DLL is loaded.
struct ClassInfo { std::uint32_t atom; std::u16string_view name; std::uint32_t bit; };
inline constexpr ClassInfo classes[]{
    {0x9c, u"RichEdit20W", 0x10000}, {0x9d, u"RichEdit20A", 0x10000},
    {0x9e, u"RICHEDIT50W", 0x20000}, {0x9f, u"RichEdit", 0x40000}};
inline bool atom(std::uint32_t value) { return value >= 0x9c && value <= 0x9f; }
// The class bits registered by loading one of the three DLLs (0 for others).
std::uint32_t library_classes(std::string_view library);
// riched20/msftedit/riched32 exports and the DLLs that own them.
bool supports(std::string_view name);
std::string_view owner(std::string_view name);
std::optional<Va> dispatch(std::string_view name, Call& c);

class Services;

struct Host {
    Call& call;
    Va hwnd{}, id{};
    std::uint32_t& style;
    offscreen::Surface& canvas;
    offscreen::Rect area;
    bool focused{};
    // SendMessage to the parent window (0 without a parent).
    std::function<Va(std::uint32_t message, Va w, Va l)> parent{};
    // Guest memory that stays valid until the message returns.
    std::function<Va(Va bytes)> scratch{};
    std::function<const gdi::Font*(Va font)> font{};
    std::function<void()> focus{};
    std::function<void(bool)> capture{};
    // GetKeyState(vk) < 0.
    std::function<bool(int vk)> pressed{};
    // Scroll bar range and position (bar 0 horizontal, 1 vertical).
    std::function<void(int bar, int low, int high, unsigned page, int position)> scrollbar{};
    // COM objects, the clipboard and other Win32 services.
    Services* services{};
    // A windowless control (ITextServices) reports to its ITextHost instead
    // of a parent window: the notification code and its data.
    std::function<Va(std::uint32_t code, Va data)> text_notify{};
    std::function<void()> view_changed{};
    std::function<void(int dx, int dy)> scrolled{};
    bool transparent{};                       // paint over the existing pixels
    Va parent_hwnd{};                         // the parent or owner window
    bool client_edge{};                       // WS_EX_CLIENTEDGE
};

class Control {
public:
    // `atom` selects the version: 0x9f is RichEdit 1.0.
    Control(std::uint32_t atom, std::uint32_t style, std::u16string_view title);
    ~Control();
    Control(const Control&) = delete;
    Control& operator=(const Control&) = delete;

    // The result, or nothing to let DefWindowProc handle the message.
    std::optional<Va> message(Host& host, std::uint32_t id, Va w, Va l);
    void paint(Host& host);
    bool dirty() const;

    // COM methods arrive outside a window message; `enter` runs a visitor
    // with the Host of the control's window.
    using Visitor = std::function<void(Host&)>;
    using Enter = std::function<void(Call&, const Visitor&)>;
    void bind(Enter enter);

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

} // namespace transmute::win64::richedit
