#pragma once

#include "win64/memory.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {
class Call;

// One-shot host digest by CryptoAPI hash ALG_ID (CALG_MD5, CALG_SHA1,
// CALG_SHA_256/384/512). Empty for any other algorithm.
std::vector<std::uint8_t> digest(unsigned alg_id, std::span<const std::uint8_t> data);
// RSASSA-PKCS1-v1_5 verification of a hash (hash_length 20/32/48/64 adds the
// DigestInfo; 0 verifies a raw, already encoded value) against a PKCS #1
// RSAPublicKey DER and a big-endian signature.
bool verify_rsa(std::span<const std::uint8_t> public_key, unsigned hash_length,
                std::span<const std::uint8_t> hash, std::span<const std::uint8_t> signature);
// MD4 and HMAC-MD5 for NTLM (MS-NLMP).
std::vector<std::uint8_t> md4(std::span<const std::uint8_t> data);
std::vector<std::uint8_t> hmac_md5(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data);
std::vector<std::uint8_t> hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data);
// AES-CBC with PKCS #7 padding; nothing on a bad key, IV or padding.
std::optional<std::vector<std::uint8_t>> aes_cbc(bool encrypt, std::span<const std::uint8_t> key,
                                                 std::span<const std::uint8_t> iv,
                                                 std::span<const std::uint8_t> data);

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
