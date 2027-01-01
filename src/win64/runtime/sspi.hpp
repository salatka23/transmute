#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// secur32/sspicli: the Security Support Provider Interface with the NTLM
// package (MS-NLMP, NTLMv2 with extended session security, key exchange,
// signing and sealing) and Negotiate over it, plus the LSA client calls
// programs probe. The local account database is the interactive user
// (TRANSMUTE\Transmute) with an empty password, so a client and server in
// the same prefix authenticate with default credentials and other
// accounts are refused. Kerberos and Schannel are not provided.
class SecurityPackages {
public:
    explicit SecurityPackages(VirtualMemory& vm);
    ~SecurityPackages();
    SecurityPackages(const SecurityPackages&) = delete;
    SecurityPackages& operator=(const SecurityPackages&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    VirtualMemory& vm_;
    const std::uint64_t logon_time_;
    std::mutex mutex_;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
