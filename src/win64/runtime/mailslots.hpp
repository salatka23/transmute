#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// Mailslots (Microsoft Learn, "Mailslots"): one reader, any number of
// writers, whole messages only. A slot is visible in its own process.
class Mailslots {
public:
    static constexpr Va first = 0x50000, limit = 0x58000;
    static bool owns(Va token) { return token >= first && token < limit; }
    Mailslots();
    ~Mailslots();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    void request_stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
