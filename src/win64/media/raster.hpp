#pragma once

#include "win64/media/mf.hpp"

// Uncompressed pictures of the video subtypes, converted between formats,
// sizes and orientations.
namespace transmute::win64::media {

// Where a picture lies in memory. `stride` is negative for pictures that are
// stored bottom row first; `top` is then the offset of the last row.
struct Plane {
    Guid subtype{};
    Dword width{}, height{}; // of the whole picture; chroma planes follow its last row
    std::ptrdiff_t stride{}, top{};
    std::vector<Byte> palette{}; // B G R and an unused byte for each value of RGB8
};
struct Box { Dword x{}, y{}, width{}, height{}; };
// How YCbCr values encode colors.
struct Colors {
    bool hd{};   // BT.709 instead of BT.601
    bool full{}; // 0 to 255 instead of 16 to 235
};

bool convertible(const Guid& subtype, bool target = false);
// The layout a media type describes. `bottom_up` is for RGB types that do not say.
std::optional<Plane> plane_of(const mf::Items& type, bool bottom_up);
Colors colors_of(const mf::Items& type);
// The part of the picture that is shown.
Box shown_part(const mf::Items& type);
// Fails when either buffer is too small.
bool convert_picture(const Plane& from, Box part, Colors from_colors, std::span<const Byte> in, const Plane& to, Box place, Colors to_colors,
                     std::span<Byte> out);

} // namespace transmute::win64::media
