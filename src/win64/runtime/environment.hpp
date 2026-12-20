#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// The Windows PEB, CRT and environment APIs all use one process-local set
// of guest values. Host environment entries are never used as defaults.
class Environment {
public:
    static constexpr std::size_t max_block_units = 4u << 20; // UTF-16 transport budget

    Environment(Memory& memory, VirtualMemory& vm);
    ~Environment();
    Environment(const Environment&) = delete;
    Environment& operator=(const Environment&) = delete;

    void initialize(Va parameters, std::span<const std::string> overrides = {});
    std::optional<std::u16string> get(std::u16string_view name) const;
    std::u16string expand_strings(std::u16string_view source) const;
    Va crt_array(bool wide) const;
    std::u16string snapshot() const;
    static std::u16string read_block(Memory& memory, Va address, bool wide);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
