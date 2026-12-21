#pragma once

#include "win64/memory.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Process-local DirectWrite COM objects. The guest sees only its own heap
// pointers and service tokens. CoreText objects never enter guest memory.
class DirectWrite {
public:
    using RegisterService = std::function<Va(std::string_view)>;
    DirectWrite(Memory& memory, VirtualMemory& vm);
    ~DirectWrite();
    DirectWrite(const DirectWrite&) = delete;
    DirectWrite& operator=(const DirectWrite&) = delete;

    void bind(RegisterService service);
    // gdi32 access for IDWriteGdiInterop and bitmap render targets.
    void bind_gdi(std::function<Va(std::string_view, std::span<const Va>)> gdi);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    Va live_objects() const;

    // Top-down 8-bit coverage for a compositor. x/y locate the raster
    // relative to the layout origin in physical pixels at the given scale.
    // Baseline is the first baseline and advance is the last line's width.
    struct Mask {
        int x{}, y{}, width{}, height{};
        float baseline{}, advance{}, layout_width{}, layout_height{};
        std::vector<std::uint8_t> coverage;
    };
    std::optional<Mask> rasterize(Va layout, float scale = 1) const;
    std::optional<Mask> rasterize_text(Va format, std::u16string_view text, float width,
                                        float height, float scale = 1) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
