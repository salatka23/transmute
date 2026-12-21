#include "win64/runtime/fallback_services.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <set>

namespace transmute::win64::fallback_services {
namespace {

using Name = std::string_view;
struct Export { Name library, name; };

constexpr Export exports[] = {
    {"kernel32.dll","AttachConsole"}, {"kernel32.dll","FlushFileBuffers"},
    {"user32.dll","RegisterRawInputDevices"}, {"user32.dll","GetRegisteredRawInputDevices"},
    {"user32.dll","GetRawInputDeviceList"}, {"user32.dll","GetRawInputData"},
    {"user32.dll","GetRawInputDeviceInfoA"}, {"user32.dll","GetRawInputDeviceInfoW"}, {"user32.dll","GetRawInputBuffer"},
    {"shell32.dll","SetCurrentProcessExplicitAppUserModelID"},
    {"shell32.dll","SHGetPropertyStoreForWindow"},
    {"user32.dll","RegisterTouchWindow"}, {"user32.dll","UnregisterTouchWindow"}, {"user32.dll","IsTouchWindow"},
    {"user32.dll","GetTouchInputInfo"}, {"user32.dll","CloseTouchInputHandle"},
    {"crypt32.dll","CertOpenSystemStoreA"}, {"crypt32.dll","CertOpenSystemStoreW"},
    {"crypt32.dll","CertEnumCertificatesInStore"}, {"crypt32.dll","CertCloseStore"},
    {"gdi32.dll","AddFontResourceExW"}, {"gdi32.dll","RemoveFontResourceExW"},
    {"imm32.dll","ImmAssociateContext"}, {"imm32.dll","ImmAssociateContextEx"},
    {"kernel32.dll","PowerCreateRequest"}, {"kernel32.dll","PowerSetRequest"}, {"kernel32.dll","PowerClearRequest"},
};

constexpr unsigned error_invalid_handle = 6, error_not_supported = 50, error_invalid_parameter = 87;

// Opened system certificate stores. The prefix carries no certificates, so
// every store is empty; handles stay valid until CertCloseStore.
struct Stores {
    std::mutex lock;
    std::set<Va> open;
    Va next = 0x5c000010;
};
Stores& stores() { static Stores s; return s; }

} // namespace

bool exported(Name library, Name name) {
    return std::any_of(std::begin(exports),std::end(exports),
        [&](const Export& e) { return e.library==library && e.name==name; });
}

std::optional<Va> dispatch(Name library, Name name, Call& c) {
    if (!exported(library,name)) return std::nullopt;
    if (name=="AttachConsole") {
        // The offscreen runner gives a GUI process no parent console.
        c.error(error_invalid_handle);
        return 0;
    }
    // Raw input: registration succeeds, but an offscreen session has no
    // HID devices, so no WM_INPUT is generated and no device is listed.
    if (name=="RegisterRawInputDevices") {
        const auto count=std::uint32_t(c.arg(1)), size=std::uint32_t(c.arg(2));
        if (!c.arg(0) || !count || size!=16) { c.error(error_invalid_parameter); return 0; }
        return 1;
    }
    if (name=="GetRegisteredRawInputDevices" || name=="GetRawInputDeviceList") {
        if (!c.arg(1)) { c.error(error_invalid_parameter); return ~std::uint32_t{0}; }
        c.memory.write<std::uint32_t>(c.arg(1),0);
        return 0;
    }
    if (name.starts_with("GetRawInput")) { c.error(error_invalid_handle); return ~std::uint32_t{0}; }
    // Touch: windows may register, but there is no digitizer, so no
    // WM_TOUCH and no touch input handle ever exists.
    if (name=="RegisterTouchWindow" || name=="UnregisterTouchWindow") {
        if (!c.arg(0)) { c.error(1400); return 0; } // ERROR_INVALID_WINDOW_HANDLE
        return 1;
    }
    if (name=="IsTouchWindow") return 0;
    if (name=="GetTouchInputInfo" || name=="CloseTouchInputHandle") { c.error(error_invalid_handle); return 0; }
    if (name=="SHGetPropertyStoreForWindow") {
        // No shell taskbar: windows expose no property store.
        if (c.arg(2)) c.memory.write<Va>(c.arg(2),0);
        return 0x80004002; // E_NOINTERFACE
    }
    if (name=="SetCurrentProcessExplicitAppUserModelID")
        return c.arg(0) ? 0 : 0x80070057; // S_OK; the taskbar identity is not shown offscreen
    if (name.starts_with("Power")) {
        // An offscreen session has no display or system power state to hold.
        c.error(error_not_supported);
        return name=="PowerCreateRequest" ? ~Va{0} : 0;
    }
    if (name.starts_with("CertOpenSystemStore")) {
        if (!c.arg(1)) { c.error(error_invalid_parameter); return 0; }
        auto& s=stores();
        std::lock_guard guard(s.lock);
        const Va handle=s.next;
        s.next+=0x10;
        s.open.insert(handle);
        return handle;
    }
    if (name=="CertEnumCertificatesInStore") {
        auto& s=stores();
        std::lock_guard guard(s.lock);
        if (!s.open.contains(c.arg(0))) { c.error(error_invalid_handle); return 0; }
        c.error(0x80092004); // CRYPT_E_NOT_FOUND: the store holds no certificates
        return 0;
    }
    if (name=="CertCloseStore") {
        auto& s=stores();
        std::lock_guard guard(s.lock);
        if (c.arg(0) && !s.open.erase(c.arg(0))) { c.error(error_invalid_handle); return 0; }
        return 1;
    }
    if (name=="AddFontResourceExW" || name=="RemoveFontResourceExW") {
        // GDI here draws with its built-in faces and cannot load font
        // files, so no font is added (AddFontResourceEx returns 0).
        if (!c.arg(0) || (std::uint32_t(c.arg(1)) & ~0x30u)) { c.error(error_invalid_parameter); return 0; }
        c.error(2); // ERROR_FILE_NOT_FOUND
        return 0;
    }
    if (name=="ImmAssociateContext") {
        // No IME is installed offscreen: windows start with no input context,
        // so the previous association reported is always NULL.
        if (!c.arg(0)) { c.error(1400); return 0; }
        return 0;
    }
    if (name=="ImmAssociateContextEx") return c.arg(0) ? 1 : 0;
    if (name=="FlushFileBuffers") {
        // Guest writes reach the host file before WriteFile returns.
        if (!c.arg(0) || c.arg(0)==~Va{0}) { c.error(error_invalid_handle); return 0; }
        return 1;
    }
    return std::nullopt;
}

} // namespace transmute::win64::fallback_services
