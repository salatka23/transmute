#pragma once

#include "win64/gui/bitmaps.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

namespace transmute::win64::controls {

using offscreen::Rect;
using offscreen::Size;
using Word = std::uint32_t;

inline Word dimensions(Size size) {
    return (Word(size.width) & 0xffff) | (Word(size.height) << 16);
}

inline Size extent(Va value) {
    return {int(value & 0xffff), int((value >> 16) & 0xffff)};
}

} // namespace transmute::win64::controls
