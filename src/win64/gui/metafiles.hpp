#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace transmute::win64::metafiles {

using Bytes = std::vector<std::uint8_t>;

struct Box { int left{}, top{}, right{}, bottom{}; };

// One device-independent bitmap transfer, the record kind produced by the
// raster recorder: EMR_STRETCHDIBITS in an EMF and META_STRETCHDIB or
// META_DIBSTRETCHBLT in a Windows metafile.
struct Blit {
    int x{}, y{}, width{}, height{};
    int source_x{}, source_y{}, source_width{}, source_height{};
    std::uint32_t usage{}, rop{0xcc0020};
    Bytes info, bits; // BITMAPINFO (header and colour table) and the pixel rows
};

struct Picture {
    Box bounds{0, 0, -1, -1};  // inclusive device pixels
    Box frame{};               // inclusive .01 mm
    int device_width{1920}, device_height{1080}; // reference device in pixels
    std::u16string description; // application and title, each terminated
    std::vector<Blit> blits;
};

// EMF and WMF byte streams. Builders produce complete files; parsers check
// the headers and record chains of any metafile, and collect transfers only
// when every drawing record is one this library can play.
Bytes build_emf(const Picture& picture);
Bytes build_wmf(const std::vector<Blit>& blits, int origin_x, int origin_y, int extent_x, int extent_y);
bool valid_emf(std::span<const std::uint8_t> bytes);
bool valid_wmf(std::span<const std::uint8_t> bytes);

struct EmfPlay {
    Box frame;            // .01 mm
    double pixels_per_mm_x{96 / 25.4}, pixels_per_mm_y{96 / 25.4};
    std::vector<Blit> blits;
};
std::optional<EmfPlay> emf_blits(std::span<const std::uint8_t> bytes);
// A single EMF record: true with any transfer it holds, false if unplayable.
bool emf_record(std::span<const std::uint8_t> record, std::optional<Blit>& blit);

struct WmfPlay {
    int origin_x{}, origin_y{}, extent_x{}, extent_y{};
    bool has_extent{};
    std::vector<Blit> blits;
};
std::optional<WmfPlay> wmf_blits(std::span<const std::uint8_t> bytes);

} // namespace transmute::win64::metafiles
