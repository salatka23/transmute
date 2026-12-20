#pragma once

#include "win64/graphics/metal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace transmute::win64::raster {

// Wire layout of the Win64 depth and raster state descriptions. Stencil
// operations are retained for GetDesc, but stencil attachments are unsupported.
struct Depth {
    std::uint32_t enabled, write, compare, stencil;
    std::uint8_t read_mask, write_mask;
    std::array<std::uint8_t, 2> pad;
    std::array<std::uint32_t, 4> front, back;
    bool operator==(const Depth&) const = default;
};

struct State {
    std::uint32_t fill, cull, counter_clockwise;
    std::int32_t bias;
    float clamp, slope;
    std::uint32_t depth_clip, scissor, multisample, antialias;
    bool operator==(const State&) const = default;
};

struct Rect { std::int32_t left, top, right, bottom; };
static_assert(sizeof(Depth) == 52 && sizeof(State) == 40 && sizeof(Rect) == 16);

inline metal::Raster translate(const State& state, std::optional<Rect> box,
                               std::int32_t width, std::int32_t height) {
    metal::Raster result;
    result.cull = state.cull == 1 ? metal::Cull::None : state.cull == 2 ? metal::Cull::Front : metal::Cull::Back;
    result.counter_clockwise = state.counter_clockwise;
    result.depth_clip = state.depth_clip;
    result.scissor = state.scissor;
    if (state.scissor && box) {
        // Intersect in signed coordinates first. Guest rectangles may extend
        // past any edge, and their unbounded width need not fit in int32.
        const auto x = std::clamp(box->left, 0, width), y = std::clamp(box->top, 0, height);
        result.x = x;
        result.y = y;
        result.width = std::clamp(box->right, x, width) - x;
        result.height = std::clamp(box->bottom, y, height) - y;
    }
    return result;
}

inline metal::Compare comparison(std::uint32_t code) {
    // D3D11_COMPARISON_FUNC is one-based. Inputs are checked at creation.
    constexpr metal::Compare functions[] = {
        metal::Compare::Never, metal::Compare::Less, metal::Compare::Equal, metal::Compare::LessEqual,
        metal::Compare::Greater, metal::Compare::NotEqual, metal::Compare::GreaterEqual, metal::Compare::Always
    };
    return functions[code - 1];
}

} // namespace transmute::win64::raster
