#pragma once

// DirectWrite font objects and GDI interoperability: IDWriteGdiInterop,
// IDWriteFont, IDWriteFontFace, IDWriteFontFamily/IDWriteFontList,
// IDWriteFontCollection (the system collection), IDWriteLocalizedStrings,
// IDWriteRenderingParams and IDWriteBitmapRenderTarget. Written from the
// Microsoft Learn DirectWrite reference.
//
// Faces resolve to the same host faces GDI selects for a LOGFONT, so GDI and
// DirectWrite measurements agree. Font files and table payloads never cross
// into the guest: GetFiles reports no files and TryGetFontTable reports
// every table missing. Glyph runs are drawn from host glyph coverage into
// the render target's DIB section.

#include "win64/memory.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

namespace dwrite {

// Calls a gdi32/user32 export synchronously with integer arguments.
using GdiCall = std::function<Va(std::string_view name, std::span<const Va> args)>;
using RegisterService = std::function<Va(std::string_view)>;

class Interop {
public:
    Interop(Memory& memory, VirtualMemory& vm);
    ~Interop();
    Interop(const Interop&) = delete;
    Interop& operator=(const Interop&) = delete;

    void bind(RegisterService service);
    void bind_gdi(GdiCall gdi);
    static bool owns(std::string_view service);

    // IDWriteFactory methods that create objects owned here. Each returns
    // an HRESULT.
    std::uint32_t gdi_interop(Call& c);                 // GetGdiInterop
    std::uint32_t system_collection(Call& c);           // GetSystemFontCollection
    std::uint32_t rendering_params(Call& c, unsigned slot);
    Va method(std::string_view service, Call& c);
    Va live_objects() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dwrite
} // namespace transmute::win64
