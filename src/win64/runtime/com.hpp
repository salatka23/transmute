#pragma once

#include "win64/memory.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Gui;
class VirtualMemory;

class Com {
public:
    Com(VirtualMemory& vm, Gui& gui) : vm_(vm), gui_(gui) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread);
    void thread_exit(Va thread);

private:
    struct Apartment {
        unsigned type{}, depth{}, ole{};
    };
    VirtualMemory& vm_;
    Gui& gui_;
    std::mutex mutex_;
    std::map<Va,Apartment> apartments_;
    std::map<Va,Va> drops_;
    Va sta_{};
};

} // namespace transmute::win64
