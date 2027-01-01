#pragma once

// COM side of the RichEdit control: IRichEditOle, the Text Object Model
// (ITextDocument and its ranges, selection, fonts and paragraphs) and the
// windowless ITextServices. Objects live in guest memory with vtables of
// service tokens; the native state is kept here, under the USER lock that
// every call into this file holds. Guest callbacks release that lock.
//
// Written from the Microsoft Learn descriptions of richole.h, tom.h and
// textserv.h.

#include "win64/gui/font.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/gui/richedit.hpp"
#include "win64/runtime/typelib.hpp"

#include <array>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::richedit {

using Guid = std::array<std::uint8_t, 16>;

// The type library behind the TOM IDispatch interfaces. TomType values are
// typeinfo indices.
enum TomType { tom_document, tom_range, tom_selection, tom_font, tom_para, tom_stories };
std::shared_ptr<typelib::Library> tom_library();
std::size_t tom_methods(TomType type);        // vtable entries, IUnknown included
Guid tom_iid(TomType type);

struct Hooks {
    // A vtable entry: the riched20.dll service token for a name.
    std::function<Va(std::string_view)> service;
    // Another Win32 service on behalf of the calling thread.
    std::function<Va(Call&, std::string_view, std::span<const Va>)> system;
    // A referenced ITypeInfo of tom_library().
    std::function<Va(Call&, unsigned type)> type_info;
    std::function<const gdi::Font*(Va font)> font;
    std::function<bool(int vk)> pressed;
    // Runs a synchronous draw on a device context's surface.
    std::function<bool(Va dc, const std::function<void(offscreen::Surface&, std::span<const offscreen::Rect> clip,
                                                      int left, int top)>&)> draw;
};

class Services {
public:
    Services();
    ~Services();
    Services(const Services&) = delete;
    Services& operator=(const Services&) = delete;
    void bind(Hooks hooks);

    // Vtable entries ("RichEdit.") and CreateTextServices.
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& c);

    // Runs a Win32 service with the USER lock released.
    Va system(Call& c, std::string_view name, std::initializer_list<Va> args);
    // EM_GETOLEINTERFACE: a referenced IRichEditOle for a control.
    Va ole_interface(Call& c, const std::shared_ptr<Control::Impl>& text);
    // Drops the control's own references when its window goes away.
    void detach(Call& c, Control::Impl& text);
    // Releases objects that neither the text nor its undo records use.
    void collect(Call& c, Control::Impl& text);
    // Calls a method of a guest COM object.
    Va method(Call& c, Va object, unsigned slot, std::initializer_list<Va> args = {});

    // The clipboard as text and RTF. `window` may be 0.
    bool copy(Call& c, Va window, std::u16string_view text, std::string_view rtf);
    struct Pasted { std::optional<std::string> rtf; std::optional<std::u16string> text; };
    Pasted paste(Call& c, Va window, unsigned format = 0);
    bool can_paste(Call& c, bool rich, unsigned format = 0);
    unsigned rtf_format(Call& c);

    // Paints `area` of a device context through an offscreen page whose
    // origin is the area's. A transparent page starts with the old pixels.
    void draw(Va dc, offscreen::Rect area, bool transparent, const std::function<void(offscreen::Surface&)>& paint);

private:
    struct Impl;
    Impl& ensure();
    Hooks hooks_;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::richedit
