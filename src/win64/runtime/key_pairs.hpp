#pragma once

// Keys and paddings that CNG (cng.cpp) and CryptoAPI (capi_keys.cpp) share.
#include "win64/runtime/number.hpp"

namespace transmute::win64::crypto {

inline Bytes joined(std::initializer_list<View> parts) {
    Bytes out;
    for (const auto part : parts) out.insert(out.end(),part.begin(),part.end());
    return out;
}

struct RsaKey {
    Number e, n, p, q; // p and q are zero in a public key
    Number d, dp, dq, inverse_q; // follow from the primes
    unsigned size() const { return (n.bits()+7)/8; }
    bool is_private() const { return !p.zero(); }
    bool complete(); // compute the private exponents; false when the primes do not fit
};
RsaKey rsa_generate(unsigned bits, std::uint32_t exponent = 65537);
// The textbook operations on one block of the key's size.
Bytes rsa_public(const RsaKey& key, View block);
Bytes rsa_private(const RsaKey& key, View block);

// EMSA-PKCS1-v1_5; without a hash the value has no DigestInfo. Empty when
// the value does not fit.
Bytes pad_signature(View value, Hash hash, unsigned size);
Bytes pad_pss(View value, Hash hash, unsigned salt, unsigned bits);
bool check_pss(View block, View value, Hash hash, unsigned salt, unsigned bits);
Bytes pad_encryption(View message, unsigned size);
std::optional<Bytes> unpad_encryption(View block);
Bytes pad_oaep(View message, View label, Hash hash, unsigned size);
std::optional<Bytes> unpad_oaep(View block, View label, Hash hash);

// CryptoAPI blobs: PUBLICKEYBLOB (6) and PRIVATEKEYBLOB (7), little-endian.
constexpr unsigned rsa_sign_algorithm = 0x2400, rsa_exchange_algorithm = 0xa400, dss_algorithm = 0x2200;
Bytes rsa_blob(const RsaKey& key, bool with_private, unsigned algorithm);
std::optional<RsaKey> rsa_from_blob(View blob);

struct DhKey { unsigned size{}; Number p, g, y, x; }; // x is zero in a public key
// Well-known safe primes of 768 to 4096 bits, and a computed one otherwise.
Number dh_prime(unsigned bits);

struct DsaKey { unsigned size{}, group{}; Number p, q, g, y, x; Bytes seed; std::uint32_t count = ~0u; };
DsaKey dsa_generate(unsigned bits, unsigned group_bits);
Bytes dsa_blob(const DsaKey& key, bool with_private);
std::optional<DsaKey> dsa_from_blob(View blob);
Bytes dsa_sign(const DsaKey& key, View hash); // r | s
bool dsa_verify(const DsaKey& key, View hash, View signature);

// Chaining without padding. `iv` is updated to the last ciphertext block.
enum class Chain { ecb, cbc, cfb };
void run_chain(const BlockCipher& cipher, Chain chain, bool encrypt, Bytes& iv, std::span<std::uint8_t> data,
               unsigned feedback);

} // namespace transmute::win64::crypto
