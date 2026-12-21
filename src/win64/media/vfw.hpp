#pragma once

#include "win64/media/core.hpp"

// Messages to an installable compressor, for the parts that use one.
namespace transmute::win64::media::vfw {

constexpr Dword type_video = fourcc('v', 'i', 'd', 'c');
constexpr Long ok = 0, unsupported = -1, bad_format = -2, no_memory = -3, bad_flags = -5, bad_param = -6, bad_size = -7,
               bad_handle = -8, failure = -100;
constexpr Dword mode_compress = 1, mode_decompress = 2, mode_fast_decompress = 3, mode_query = 4, mode_fast_compress = 5, mode_draw = 8;

constexpr Dword driver_load = 1, driver_enable = 2, driver_open = 3, driver_close = 4, driver_disable = 5, driver_free = 6;
constexpr Dword icm_user = 0x4000, icm_low = 0x5000;
enum : Dword {
    icm_get_state = icm_low, icm_set_state, icm_get_info,
    icm_configure = icm_low + 10, icm_about,
    icm_get_default_quality = icm_low + 30, icm_get_quality, icm_set_quality,
    icm_compress_get_format = icm_user + 4, icm_compress_get_size, icm_compress_query, icm_compress_begin, icm_compress, icm_compress_end,
    icm_decompress_get_format, icm_decompress_query, icm_decompress_begin, icm_decompress, icm_decompress_end,
    icm_draw_begin = icm_user + 15, icm_draw = icm_user + 33,
    icm_decompress_set_palette = icm_user + 29, icm_decompress_get_palette, icm_draw_query,
    icm_default_key_rate = icm_user + 42,
    icm_decompress_ex_begin = icm_user + 60, icm_decompress_ex_query, icm_decompress_ex, icm_decompress_ex_end,
    icm_frames_info = icm_user + 70,
};

Va open(Context& x, Dword type, Dword handler, Dword mode);
Va locate(Context& x, Dword type, Dword handler, Va in, Va out, Dword mode);
Long close(Context& x, Va ic);
std::int64_t send(Context& x, Va ic, Dword message, Va first = 0, Va second = 0);
// The header, with its palette, of the bitmaps a decompressor makes best.
std::vector<Byte> decompressed_format(Context& x, Va ic, Va in);

// One frame each way, through the structures the driver takes.
Long decompress(Context& x, Va ic, Dword flags, Va in, Va data, Va out, Va bits);
struct Compression {
    Dword flags{};
    Va out{}, data{}, in{}, bits{}, chunk{}, result{};
    Long frame{};
    Dword size{}, quality{};
    Va previous{}, previous_bits{};
};
Long compress(Context& x, Va ic, const Compression& c);

} // namespace transmute::win64::media::vfw
