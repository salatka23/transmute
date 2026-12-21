#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class VirtualMemory;

// crypt32: certificate stores and contexts, the X.509/PKCS #7 structure
// codec, CMS messages, CryptQueryObject and certificate chains. The guest
// has no Windows certificate database: system stores open empty, so nothing
// is trusted and chains end at an untrusted root. Callers such as OpenSSL
// based programs rely on their own trust configuration.
class CertStores {
public:
    CertStores(VirtualMemory& vm, Files& files);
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
