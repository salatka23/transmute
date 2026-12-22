#include "win64/gui/richedit_control.hpp"

namespace transmute::win64::richedit {

Control::Control(std::uint32_t atom, std::uint32_t style, std::u16string_view title)
    : impl_(std::make_shared<Impl>(atom, style, title)) {}
Control::~Control() {
    // COM objects can outlive the window. They answer CO_E_RELEASED.
    impl_->detached = true;
    impl_->enter = nullptr;
}
void Control::bind(Enter enter) { impl_->enter = std::move(enter); }

std::optional<Va> Control::message(Host& host, std::uint32_t id, Va w, Va l) {
    return impl_->message(host, id, w, l);
}

void Control::paint(Host& host) { if (!impl_->frozen) impl_->paint(host); }
bool Control::dirty() const { return impl_->needs_paint && !impl_->frozen; }

std::uint32_t library_classes(std::string_view library) {
    if (library == "riched20.dll") return 0x10000;
    if (library == "msftedit.dll") return 0x20000 | 0x10000;
    if (library == "riched32.dll") return 0x40000 | 0x10000;
    return 0;
}

bool supports(std::string_view name) {
    return name == "ShutdownTextServices" || name == "REExtendedRegisterClass" ||
           name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc";
}

std::string_view owner(std::string_view name) {
    return name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc" || name == "REExtendedRegisterClass"
               ? "riched20.dll" : "riched20.dll";
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (name == "ShutdownTextServices") return 0;
    if (name == "REExtendedRegisterClass") return 0;
    if (name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc") return 0;
    return {};
}

} // namespace transmute::win64::richedit
