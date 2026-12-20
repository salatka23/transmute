#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace alchemy {

// The one OS version Alchemy's virtual arm64 Mac reports: macOS 14.0 (Darwin
// 23.0.0), the SDK profile Blender 4.5 is built against. Every interface that
// answers a version uses these values: sysctl kern.osrelease /
// kern.osproductversion / kern.osversion / kern.version, uname, NSProcessInfo
// operatingSystemVersion(String) and isOperatingSystemAtLeastVersion:,
// __isPlatformVersionAtLeast and _availability_version_check (the @available
// and __builtin_available checks). Guests that gate features on @available
// (Blender's Metal backend) see a consistent answer. It is a compatibility
// profile, not a claim of macOS 14 API completeness.
inline constexpr std::int64_t macos_major = 14;
inline constexpr std::int64_t macos_minor = 0;
inline constexpr std::int64_t macos_patch = 0;
inline constexpr std::string_view macos_product_version = "14.0";
inline constexpr std::string_view macos_version_string = "Alchemy macOS 14.0.0 compatibility profile";
inline constexpr std::string_view darwin_release = "23.0.0";
inline constexpr std::string_view darwin_build = "23A344";
inline constexpr std::string_view darwin_kernel_version = "Darwin Kernel Version 23.0.0: Alchemy compatibility profile";
// The guest's SystemVersion.plist and _CFCopySystemVersionDictionary share
// these fields. No host OS information is used to populate them.
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 5> system_version_fields{{
    {"ProductName", "macOS"}, {"ProductVersion", macos_product_version},
    {"ProductUserVisibleVersion", macos_product_version}, {"ProductBuildVersion", darwin_build},
    {"ProductCopyright", "Alchemy compatibility profile"}}};
// struct utsname order, shared by uname(3) and /usr/bin/uname.
inline constexpr std::array<std::string_view, 5> darwin_utsname{
    "Darwin", "alchemy", darwin_release, darwin_kernel_version, "arm64"};
// dyld_build_version_t encoding (major << 16 | minor << 8 | patch).
inline constexpr std::uint32_t macos_packed_version =
    static_cast<std::uint32_t>(macos_major << 16 | macos_minor << 8 | macos_patch);

// Optional override via ALCHEMY_MACOS_VERSION=major[.minor[.patch]] for guests
// that gate features on point releases (e.g., @available(macOS 14.1, *)).
// Cached in an atomic so hot __availability_version_check calls (~1M/render)
// never hit the CRT environment lock (_dupenv_s / getenv).
namespace detail {
inline std::atomic<std::uint32_t>& macos_version_cache() noexcept {
    static std::atomic<std::uint32_t> cached{0};
    return cached;
}
inline std::uint32_t read_macos_packed_version_uncached() {
    std::string raw_storage;
#ifdef _MSC_VER
    {
        char* buf = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&buf, &len, "ALCHEMY_MACOS_VERSION") == 0 && buf) {
            raw_storage = buf;
            std::free(buf);
        }
    }
    const char* raw = raw_storage.c_str();
#else
    const char* raw = std::getenv("ALCHEMY_MACOS_VERSION");
#endif
    if (!raw || !*raw) return macos_packed_version;
    std::int64_t parts[3] = {0, 0, 0};
    const char* p = raw;
    for (int i = 0; i < 3 && *p; ++i) {
        char* end = nullptr;
        const long long v = std::strtoll(p, &end, 10);
        if (end == p || v < 0 || v > 255) return macos_packed_version;
        parts[i] = static_cast<std::int64_t>(v);
        if (*end == '.') p = end + 1;
        else if (*end == '\0') break;
        else return macos_packed_version;
    }
    return static_cast<std::uint32_t>((parts[0] << 16) | (parts[1] << 8) | parts[2]);
}
} // namespace detail

inline void invalidate_macos_version_cache() noexcept {
    detail::macos_version_cache().store(0, std::memory_order_relaxed);
}

inline std::uint32_t effective_macos_packed_version() {
    auto& cache = detail::macos_version_cache();
    std::uint32_t packed = cache.load(std::memory_order_relaxed);
    if (packed) return packed;
    packed = detail::read_macos_packed_version_uncached();
    cache.store(packed, std::memory_order_relaxed);
    return packed;
}

inline std::tuple<std::int64_t, std::int64_t, std::int64_t> effective_macos_version() {
    const auto packed = effective_macos_packed_version();
    return {static_cast<std::int64_t>((packed >> 16) & 0xffU),
            static_cast<std::int64_t>((packed >> 8) & 0xffU),
            static_cast<std::int64_t>(packed & 0xffU)};
}

inline std::string effective_macos_product_version() {
    const auto [maj, min, pat] = effective_macos_version();
    if (pat != 0) return std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
    return std::to_string(maj) + "." + std::to_string(min);
}

} // namespace alchemy
