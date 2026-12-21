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
enum class Layout { Bgr24, Bgr32, Bgra32, Gray8 };
struct Surface {
    unsigned width{},height{};
    Layout layout{Layout::Bgr24};
    double dpi_x{96},dpi_y{96};
    std::vector<std::uint8_t> bytes;
};
Decode decode_bmp(std::span<const std::uint8_t> data,Surface& output);
struct Jpeg {
    unsigned width{},height{},components{};
    double dpi_x{96},dpi_y{96};
    std::vector<std::uint8_t> bytes;
};
Decode validate_jpeg(std::span<const std::uint8_t> data,Jpeg& output);
Decode decode_jpeg(std::span<const std::uint8_t> data,Surface& output);
Decode decode_png(std::span<const std::uint8_t> data,Image& output);
enum class Encode { Success, Invalid, TooLarge, Failure };
Encode encode_png(const Image& image,double dpi_x,double dpi_y,std::vector<std::uint8_t>& output);
Encode encode_bmp(const Image& image,double dpi_x,double dpi_y,bool bgr32,std::vector<std::uint8_t>& output);
Encode encode_jpeg(const Image& image,double dpi_x,double dpi_y,bool gray,std::vector<std::uint8_t>& output);

} // namespace transmute::win64::imaging
