#pragma once

#include "win64/media/core.hpp"

namespace transmute::win64::media {

// A file of the guest, reached through its own kernel32 so that paths,
// sharing and handles behave as for the program's own files.
class GuestFile {
    Va handle_{};
    Dword error_{};
public:
    GuestFile() = default;
    GuestFile(const GuestFile&) = delete;
    GuestFile& operator=(const GuestFile&) = delete;

    static constexpr Dword read = 0x80000000, write = 0x40000000;
    static constexpr Dword create_always = 2, open_existing = 3, open_always = 4;
    // False with error() set.
    bool open(Context& x, const std::u16string& path, Dword access, Dword share, Dword disposition);
    void close(Context& x) { if (const auto h = std::exchange(handle_, 0)) x.close(h); }
    explicit operator bool() const { return handle_ != 0; }
    Dword error() const { return error_; }
    std::uint64_t size(Context& x) const;
    // Less than asked for at the end of the file.
    std::size_t read_at(Context& x, std::uint64_t at, std::span<Byte> out) const;
    bool write_at(Context& x, std::uint64_t at, std::span<const Byte> data) const;
    std::vector<Byte> bytes(Context& x, std::uint64_t at, std::size_t count) const {
        std::vector<Byte> out(count);
        out.resize(read_at(x, at, out));
        return out;
    }
};

} // namespace transmute::win64::media
