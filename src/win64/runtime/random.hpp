#pragma once
#include "win64/memory.hpp"

#include <mutex>
#include <map>
#include <set>
#include <string_view>

namespace transmute::win64 {

class Call;

// Only ephemeral verification contexts can be acquired. There are no
// persistent keys, user containers, or hardware devices in the guest.
class RandomProviders {
    std::mutex mutex_;
    struct Context { std::uint32_t type; unsigned references; };
    std::map<Va, Context> contexts_;
    Va next_{0x90000};
public:
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& call);
};

} // namespace transmute::win64
