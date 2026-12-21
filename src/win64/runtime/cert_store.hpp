#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// crypt32 certificate stores. The guest has no Windows certificate
// database: system stores open and enumerate as empty, memory and
// collection stores hold no certificates either. Callers such as OpenSSL
// based programs then rely on their own trust configuration.
class CertStores {
public:
    explicit CertStores(VirtualMemory& vm);
    ~CertStores();
    CertStores(const CertStores&) = delete;
    CertStores& operator=(const CertStores&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
