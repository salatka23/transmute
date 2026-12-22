#pragma once

#include "win64/media/core.hpp"

// The interfaces of avifil32, for the parts that read AVI files.
namespace transmute::win64::media {

struct StreamInfo { // AVISTREAMINFO, up to the name
    Dword type{}, handler{}, flags{}, caps{};
    Word priority{}, language{};
    Dword scale{}, rate{}, start{}, length{}, initial_frames{}, buffer_size{}, quality{}, sample_size{};
    std::array<Long, 4> frame{};
    Dword edits{}, format_changes{};
};
static_assert(sizeof(StreamInfo) == 76);
struct StreamInfoW : StreamInfo { char16_t name[64]{}; };
static_assert(sizeof(StreamInfoW) == 204);

extern const Interface avi_file, avi_stream, avi_edit_stream, get_frame, avi_streaming, persist_file;

constexpr Dword avi_error(Dword n) { return 0x80044000 + n; }

// Opens a file as AVIFileOpen does; `out` receives an IAVIFile.
Dword open_avi_file(Context& x, const std::u16string& path, Dword mode, Ptr& out);

} // namespace transmute::win64::media
