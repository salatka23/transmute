#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class VirtualMemory;

// Process-local system services with explicit module and thread identity.
// No guest handle is a native machine resource or a Darwin descriptor.
class SystemServices {
public:
    SystemServices(Files& files, VirtualMemory& vm);
    ~SystemServices();
    void request_stop();
    SystemServices(const SystemServices&) = delete;
    SystemServices& operator=(const SystemServices&) = delete;

    static std::string_view ordinal(std::string_view library, unsigned ordinal);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call, Va teb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
