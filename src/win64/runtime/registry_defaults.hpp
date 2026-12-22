#pragma once

// Registry values that Windows setup writes and programs read without a
// fallback. They describe the guest: its version, processors, folders and
// environment, never the host.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

struct RegistryDefault {
    static constexpr std::uint32_t key_only = ~0u; // no value, just the key
    std::u16string path, name; // path starts at hklm or hkcu, as spelled
    std::uint32_t type;
    std::vector<std::uint8_t> data;
};
std::vector<RegistryDefault> registry_defaults();
// The zone the machine is in now, which every process looks up anew.
std::vector<RegistryDefault> local_zone_values();
inline constexpr std::u16string_view time_zones_key =
    u"hklm\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones";

} // namespace transmute::win64
