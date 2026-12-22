#pragma once

// Device state toggles that no other GDI module owns: the rasterizer, batch
// limit, mapper flags and bounds rectangles. Written from the Microsoft
// Learn function descriptions.

#include "win64/abi/call.hpp"
#include "win64/gui/font.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace transmute::win64::gdi::text_info {

struct Host {
    std::function<bool(Va dc)> known;
    std::function<Va(std::string_view, Call&, std::vector<Va>)> call; // nested GDI export
};

inline bool supports(std::string_view name) {
    constexpr std::string_view names[]{
        "GetRasterizerCaps", "SetMapperFlags", "GetAspectRatioFilterEx", "GdiSetBatchLimit", "GdiGetBatchLimit",
        "GetBoundsRect", "SetBoundsRect", "CreateFontIndirectExW", "CreateFontIndirectExA"};
    return std::ranges::find(names, name) != std::end(names);
}

inline Va dispatch(std::string_view name, Call& c, Host& host) {
    auto fail = [&](unsigned code, Va value = 0) -> Va { c.error(code); return value; };
    try {
        if (name == "GetRasterizerCaps") {
            // RASTERIZER_STATUS { short nSize, wFlags, nLanguageID }: TT_AVAILABLE | TT_ENABLED.
            if (!c.arg(0)) return fail(87);
            const std::int16_t status[3]{6, 3, 0};
            const auto bytes = std::min<Va>(6, std::uint32_t(c.arg(1)));
            c.memory.write(c.arg(0), status, bytes);
            return 1;
        }
        if (name == "GdiSetBatchLimit" || name == "GdiGetBatchLimit") {
            // Drawing is never batched; the limit is remembered only.
            static std::uint32_t limit = 20;
            if (name == "GdiGetBatchLimit") return limit;
            const auto previous = limit;
            limit = std::uint32_t(c.arg(0)) ? std::uint32_t(c.arg(0)) : 20;
            return previous;
        }
        if (name == "CreateFontIndirectExW" || name == "CreateFontIndirectExA") {
            // ENUMLOGFONTEXDV begins with the ENUMLOGFONTEX, whose first
            // member is the LOGFONT. Design axes are not supported.
            if (!c.arg(0)) return 0;
            return host.call(name == "CreateFontIndirectExW" ? "CreateFontIndirectW" : "CreateFontIndirectA",
                             c, {c.arg(0)});
        }
        if (!host.known(c.arg(0))) return fail(6);
        if (name == "SetMapperFlags") return 0;
        if (name == "GetAspectRatioFilterEx") {
            if (!c.arg(1)) return fail(87);
            const std::int32_t size[2]{0, 0};
            c.memory.write(c.arg(1), size);
            return 1;
        }
        if (name == "GetBoundsRect") {
            if (!c.arg(1)) return fail(87);
            const std::int32_t empty[4]{};
            c.memory.write(c.arg(1), empty);
            return 1; // DCB_RESET
        }
        if (name == "SetBoundsRect") return 1 | 2; // DCB_RESET | DCB_ACCUMULATE: previous state
    } catch (const MemoryFault&) { return fail(998); }
    return fail(87);
}

} // namespace transmute::win64::gdi::text_info
