#pragma once
#include "win64/abi/seh.hpp"

#include <map>
#include <mutex>
#include <string_view>

namespace transmute::win64 {

class Call;

// AMD64 dynamic unwind registration. Only guest addresses are recorded.
// A lookup returns a snapshot, so no registration lock spans guest callbacks.
class FunctionTables {
    struct Table {
        Va token, base, end, entries;
        std::uint32_t count, capacity, last;
    };
    mutable std::mutex mutex_;
    std::map<Va,Table> ranges_;
    Va next_{0xc0000};
public:
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& call);
    std::optional<SehModule> lookup(Va pc) const;
};

} // namespace transmute::win64
