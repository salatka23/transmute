#pragma once

#include "win64/memory.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;

// AVRT, the scheduling DLL that games use, and libraries without an
// implementation of their own.
class Devices {
public:
    // Libraries every supported Windows installation provides that the
    // runtime binds; unimplemented imports trap at first use.
    static bool system_library(std::string_view library);
    static bool exported(std::string_view library, std::string_view name);
    static bool owns(std::string_view library);

    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call);

private:
    std::mutex mutex_;
    std::map<Va,unsigned> tasks_;  // AVRT task handles
};

} // namespace transmute::win64
