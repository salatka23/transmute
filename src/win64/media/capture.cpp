#include "win64/media/core.hpp"

// The capture window of avicap32. There is no capture driver: a program can
// create the window, and finds that nothing connects to it.
namespace transmute::win64::media {
namespace {

constexpr Dword user = 0x400, driver_error = 418; // IDS_CAP_DRIVER_ERROR

struct CaptureWindow {
    Va data{}, error{}; // of the program, and its error callback
    bool wide{};
};
struct CaptureWindows : State {
    std::map<Va, CaptureWindow> windows;
    bool registered{};
};

Va window_procedure(Context& x) {
    const auto window = x.arg(0), second = x.arg(3);
    const auto message = x.u32(1);
    auto& windows = x.core.state<CaptureWindows>().windows;
    if (message < user || message > user + 200) {
        if (message == 0x0082) windows.erase(window); // WM_NCDESTROY
        return x.user("DefWindowProcW", window, message, x.arg(2), second);
    }
    auto& w = windows[window];
    switch (message - user) {
    case 2: case 102: // SET_CALLBACK_ERROR
        w.error = second;
        w.wide = message - user == 102;
        return 1;
    case 8: return w.data; // GET_USER_DATA
    case 9: w.data = second; return 1;
    case 10: { // DRIVER_CONNECT
        if (!w.error) return 0;
        const std::u16string_view text = u"There is no capture driver.";
        const auto callback = w;
        const Scratch s(x, 2 * text.size() + 2);
        put_text(x.memory, s, text.size() + 1, text, callback.wide);
        x.guest(callback.error, std::array<Va, 3>{window, driver_error, s});
        return 0;
    }
    default: return 0; // everything else needs a driver
    }
}

template<bool Wide> Va capCreateCaptureWindow(Context& x) {
    constexpr std::u16string_view name = u"ClsCapWin";
    Scratch c(x, 72 + 32);
    x.memory.write(c + 72, name.data(), 2 * name.size() + 2);
    auto& registered = x.core.state<CaptureWindows>().registered;
    if (!registered) {
        x.memory.write<Dword>(c, 0x4000); // CS_GLOBALCLASS
        x.memory.write<Va>(c + 8, x.core.service("media", "CaptureWindow"));
        x.memory.write<Va>(c + 24, x.kernel("GetModuleHandleW", 0));
        x.memory.write<Va>(c + 40, x.user("LoadCursorW", 0, 32512));
        x.memory.write<Va>(c + 48, x.gdi("GetStockObject", 4)); // BLACK_BRUSH
        x.memory.write<Va>(c + 64, c + 72);
        registered = Word(x.user("RegisterClassW", c)) != 0;
    }
    const auto title = x.arg(0) ? x.text(x.arg(0), Wide) : std::u16string{};
    const Scratch text(x, 2 * title.size() + 2);
    put_text(x.memory, text, title.size() + 1, title, true);
    return x.user("CreateWindowExW", 0, c + 72, Va(text), x.u32(1), x.u32(2), x.u32(3), x.u32(4), x.u32(5), x.arg(6), x.u32(7),
                  x.kernel("GetModuleHandleW", 0), 0);
}

} // namespace

std::span<const Export> capture_exports() {
    static constexpr Export exports[] = {
        {"avicap32.dll", "capCreateCaptureWindowA", capCreateCaptureWindow<false>},
        {"avicap32.dll", "capCreateCaptureWindowW", capCreateCaptureWindow<true>},
        {"media", "CaptureWindow", window_procedure},
    };
    return exports;
}

} // namespace transmute::win64::media
