#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace transmute::win64::imaging {

// The platform decoder accepts bounded memory buffers only. No path, URL,
// host provider or native graphics pointer crosses the guest ABI.
inline constexpr std::size_t encoded_limit=32u<<20;
inline constexpr std::size_t pixel_limit=64u<<20;
inline constexpr unsigned dimension_limit=8192;

struct Image {
    unsigned width{},height{};
    std::vector<std::uint8_t> bgra;
};
enum class Decode { Success, Unknown, Malformed, TooLarge, Unsupported };
Decode decode_png(std::span<const std::uint8_t> data,Image& output);
enum class Encode { Success, Invalid, TooLarge, Failure };
Encode encode_png(const Image& image,double dpi_x,double dpi_y,std::vector<std::uint8_t>& output);

} // namespace transmute::win64::imaging
