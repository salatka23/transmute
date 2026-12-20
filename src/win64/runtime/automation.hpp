#pragma once

#include "win64/memory.hpp"
#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;
class VirtualMemory;

class Automation {
public:
    explicit Automation(VirtualMemory& vm);
    ~Automation();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
private:
    VirtualMemory& vm_;
    struct Arrays;
    std::unique_ptr<Arrays> arrays_;
    Va array_api(std::string_view name, Call& call);
};

} // namespace transmute::win64
