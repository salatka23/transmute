#pragma once

#include "win64/abi/call.hpp"

#include <atomic>
#include <optional>

namespace transmute::win64 {

// The offline guest has no capture devices or authentication providers.
// Out-of-context queries must work even for console and background programs.
class DesktopServices {
public:
    static std::string_view owner(std::string_view name);
    std::optional<Va> dispatch(std::string_view name,Call& c);
private:
    std::atomic<unsigned> avi_users_{};
};

} // namespace transmute::win64
