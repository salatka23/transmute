#include "win64/media/guest_file.hpp"

#include <algorithm>

namespace transmute::win64::media {
namespace {
constexpr std::size_t piece = 1 << 20;
}

bool GuestFile::open(Context& x, const std::u16string& path, Dword access, Dword share, Dword disposition) {
    Scratch name(x, 2 * path.size() + 2);
    x.memory.write(name, path.c_str(), 2 * path.size() + 2);
    handle_ = x.kernel("CreateFileW", name, access, share, 0, disposition, 0x80, 0);
    if (handle_ != ~Va{}) return true;
    handle_ = 0;
    error_ = x.call.error();
    return false;
}

std::uint64_t GuestFile::size(Context& x) const {
    Scratch cell(x, 8);
    return Dword(x.kernel("GetFileSizeEx", handle_, cell)) ? x.memory.read<std::uint64_t>(cell) : 0;
}

// Several threads may use the file at once, so that each call says where, and
// none counts on the position.
static void place(Context& x, Va overlapped, std::uint64_t at) { x.memory.write(overlapped, std::array<Va, 4>{0, 0, at, 0}); }

std::size_t GuestFile::read_at(Context& x, std::uint64_t at, std::span<Byte> out) const {
    if (out.empty()) return 0;
    Scratch buffer(x, std::min(out.size(), piece) + 48);
    const Va count = buffer, overlapped = buffer + 16, data = buffer + 48;
    std::size_t done = 0;
    while (done < out.size()) {
        const auto want = std::min(out.size() - done, piece);
        place(x, overlapped, at + done);
        if (!Dword(x.kernel("ReadFile", handle_, data, want, count, overlapped))) break;
        const auto got = std::min<std::size_t>(x.memory.read<Dword>(count), want);
        if (!got) break;
        x.memory.read(data, out.data() + done, got);
        done += got;
    }
    return done;
}

bool GuestFile::write_at(Context& x, std::uint64_t at, std::span<const Byte> in) const {
    if (in.empty()) return true;
    Scratch buffer(x, std::min(in.size(), piece) + 48);
    const Va count = buffer, overlapped = buffer + 16, data = buffer + 48;
    for (std::size_t done = 0; done < in.size();) {
        const auto want = std::min(in.size() - done, piece);
        x.memory.write(data, in.data() + done, want);
        place(x, overlapped, at + done);
        if (!Dword(x.kernel("WriteFile", handle_, data, want, count, overlapped)) || x.memory.read<Dword>(count) != want) return false;
        done += want;
    }
    return true;
}

} // namespace transmute::win64::media
