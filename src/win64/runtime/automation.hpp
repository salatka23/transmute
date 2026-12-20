#pragma once

#include "win64/memory.hpp"
#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;
class VirtualMemory;

class Automation {
public:
    explicit Automation(VirtualMemory& vm) : vm_(vm) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
private:
    VirtualMemory& vm_;
};

} // namespace transmute::win64
