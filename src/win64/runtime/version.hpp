#pragma once

#include "win64/loader/pe.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class Files;

// Read-only VERSIONINFO access. The executable's data is captured during
// loading. Every other name goes through the guest's confined file service.
class VersionApi {
public:
    explicit VersionApi(Files& files) : files_(files) {}
    void set_image(std::u16string_view name, const Memory& memory, Va base, PeDirectory resources);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call) const;

private:
    Files& files_;
    std::u16string image_name_;
    std::vector<std::uint8_t> image_version_;
    unsigned image_error_{1812};
};

} // namespace transmute::win64
