// Small desktop services that GUI toolkits import directly, from the
// Microsoft Learn reference: per-monitor DPI queries of SHCORE, pointer
// input queries, and shell calls about features that are not present.
//
// There is one monitor at the system DPI, no touch or pen digitizer (so no
// pointer ID is ever valid) and no notification area.
#include "win64/runtime/service_util.hpp"

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr std::string_view U = "user32.dll", C = "shcore.dll", S = "shell32.dll", K = "kernel32.dll";
constexpr unsigned invalid_parameter = 87;
constexpr Va e_invalidarg = 0x80070057, e_accessdenied = 0x80070005, e_fail = 0x80004005;

} // namespace

std::span<const CoreOps::Entry> CoreOps::desktop() {
    static constexpr Handler no_pointer = [](Context& x) -> Va { return x.fail(invalid_parameter); };
    static constexpr auto system_dpi = [](Context& x) { return Dword(invoke(x,U,"GetDpiForSystem",{})); };
    static constexpr Entry entries[]{
        {C,"GetDpiForMonitor",[](Context& x) -> Va {
            // (monitor, MONITOR_DPI_TYPE, x, y)
            if (x.arg32(1) > 2 || !x.arg(2) || !x.arg(3)) return e_invalidarg;
            const auto info = scratch(x,64);
            x.m.write<Dword>(info.address,40);
            if (!Dword(invoke(x,U,"GetMonitorInfoW",{x.arg(0),info.address}))) return e_invalidarg;
            const auto dpi = system_dpi(x);
            x.m.write<Dword>(x.arg(2),dpi);
            x.m.write<Dword>(x.arg(3),dpi);
            return 0;
        }},
        {C,"GetScaleFactorForMonitor",[](Context& x) -> Va {
            if (!x.arg(1)) return e_invalidarg;
            x.m.write<Dword>(x.arg(1),system_dpi(x)*100/96);
            return 0;
        }},
        {C,"GetScaleFactorForDevice",[](Context& x) -> Va { return system_dpi(x)*100/96; }},
        {C,"SetProcessDpiAwareness",[](Context& x) -> Va {
            const auto value = x.arg32(0);
            if (value > 2) return e_invalidarg;
            const auto error = x.c.error();
            const auto set = Dword(invoke(x,U,"SetProcessDpiAwarenessContext",{~Va(value)})); // -1, -2, -3
            x.c.error(error);
            return set ? 0 : e_accessdenied;
        }},
        {C,"GetProcessDpiAwareness",[](Context& x) -> Va {
            if (!x.arg(1)) return e_invalidarg;
            if (x.arg(0) && x.arg(0) != ~Va{0}) {
                const auto id = Dword(invoke(x,K,"GetProcessId",{x.arg(0)}));
                if (!id) return 0x80070006; // E_HANDLE
                if (id != Dword(invoke(x,K,"GetCurrentProcessId",{}))) return e_accessdenied;
            }
            const auto context = invoke(x,U,"GetThreadDpiAwarenessContext",{});
            x.m.write<Dword>(x.arg(1),Dword(invoke(x,U,"GetAwarenessFromDpiAwarenessContext",{context})));
            return 0;
        }},

        {U,"EnableNonClientDpiScaling",[](Context& x) -> Va {
            // The frame is drawn at the monitor's DPI already.
            return Dword(invoke(x,U,"IsWindow",{x.arg(0)})) ? 1 : x.fail(1400);
        }},
        {U,"ChangeWindowMessageFilter",[](Context& x) -> Va {
            // Every guest process runs at the same integrity level.
            const auto action = x.arg32(1);
            return action == 1 || action == 2 ? 1 : x.fail(invalid_parameter);
        }},
        {U,"HiliteMenuItem",[](Context& x) -> Va {
            // (window, menu, item, flags)
            constexpr Dword by_position = 0x400, hilite = 0x80;
            const auto info = scratch(x,80);
            x.m.write<Dword>(info.address,80);
            x.m.write<Dword>(info.address+4,1); // MIIM_STATE
            const Va position = (x.arg32(3) & by_position) != 0;
            if (!Dword(invoke(x,U,"GetMenuItemInfoW",{x.arg(1),x.arg32(2),position,info.address}))) return 0;
            const auto state = x.m.read<Dword>(info.address+12);
            x.m.write<Dword>(info.address+12,(state & ~hilite) | (x.arg32(3) & hilite));
            return Dword(invoke(x,U,"SetMenuItemInfoW",{x.arg(1),x.arg32(2),position,info.address}));
        }},
        {U,"GetPointerType",no_pointer},{U,"GetPointerInfo",no_pointer},{U,"GetPointerInfoHistory",no_pointer},
        {U,"GetPointerFrameInfo",no_pointer},{U,"GetPointerFrameInfoHistory",no_pointer},
        {U,"GetPointerTouchInfo",no_pointer},{U,"GetPointerTouchInfoHistory",no_pointer},
        {U,"GetPointerFrameTouchInfo",no_pointer},{U,"GetPointerFrameTouchInfoHistory",no_pointer},
        {U,"GetPointerPenInfo",no_pointer},{U,"GetPointerPenInfoHistory",no_pointer},
        {U,"GetPointerFramePenInfo",no_pointer},{U,"GetPointerFramePenInfoHistory",no_pointer},
        {U,"GetPointerCursorId",no_pointer},{U,"SkipPointerFrameMessages",no_pointer},
        {U,"GetPointerDeviceRects",no_pointer},{U,"GetPointerDevice",no_pointer},
        {U,"GetPointerDeviceProperties",no_pointer},{U,"GetPointerDeviceCursors",no_pointer},
        {U,"GetPointerDevices",[](Context& x) -> Va {
            if (!x.arg(0)) return x.fail(invalid_parameter);
            x.m.write<Dword>(x.arg(0),0);
            return 1;
        }},

        {S,"Shell_NotifyIconGetRect",[](Context&) -> Va { return e_fail; }},
        {S,"SHAssocEnumHandlers",[](Context& x) -> Va {
            if (!x.arg(2)) return e_invalidarg;
            x.m.write<Va>(x.arg(2),0);
            return 0x80070483; // ERROR_NO_ASSOCIATION: no program registers a handler
        }},
        {"setupapi.dll","SetupDiOpenDeviceInterfaceW",[](Context& x) -> Va {
            return x.fail(0xe0000225); // ERROR_NO_SUCH_DEVICE_INTERFACE
        }},
    };
    return entries;
}

} // namespace transmute::win64
