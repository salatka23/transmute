#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;

// Only opaque handle numbers cross the guest ABI. Digest state remains in
// the host's CommonCrypto contexts, including on a reusable hash handle.
class Digests {
public:
    Digests();
    ~Digests();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace transmute::win64
