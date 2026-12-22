#pragma once

// Cryptographic primitives over CommonCrypto and Security.framework. Values
// are big-endian byte strings; nothing here knows about guest memory.
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace transmute::win64::crypto {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

void wipe(Bytes& bytes);

// Hash functions carry their CryptoAPI ALG_ID.
enum class Hash : unsigned {
    none = 0, md2 = 0x8001, md4 = 0x8002, md5 = 0x8003, sha1 = 0x8004,
    sha256 = 0x800c, sha384 = 0x800d, sha512 = 0x800e
};
unsigned hash_size(Hash hash);       // bytes of a value; 0 for an unknown function
unsigned hash_block_size(Hash hash); // bytes of an HMAC block

// A running hash or, with a key, a running HMAC. Copies are independent.
class Digest {
public:
    explicit Digest(Hash hash);
    Digest(Hash hash, View hmac_key);
    Digest(const Digest& other);
    Digest& operator=(const Digest& other);
    ~Digest();
    Hash hash() const { return hash_; }
    void update(View data);
    Bytes finish(); // the value; the digest is used up
private:
    struct State;
    Hash hash_;
    Bytes outer_; // the padded HMAC key for the second pass
    std::unique_ptr<State> state_;
};
Bytes digest_of(Hash hash, std::initializer_list<View> parts);
Bytes hmac_of(Hash hash, View key, std::initializer_list<View> parts);
Bytes pbkdf2(Hash hash, View password, View salt, std::uint64_t rounds, std::size_t size);

enum class Cipher { aes, des, desx, triple_des, rc2 };
unsigned block_size(Cipher cipher);
// A keyed block cipher without chaining. Data lengths are whole blocks.
class BlockCipher {
public:
    // `effective_bits` applies to RC2 only; 0 means all key bits.
    BlockCipher(Cipher cipher, View key, unsigned effective_bits = 0);
    ~BlockCipher();
    BlockCipher(const BlockCipher&) = delete;
    bool valid() const { return bool(state_); }
    unsigned block() const { return block_; }
    void run(bool encrypt, const std::uint8_t* in, std::uint8_t* out, std::size_t size) const;
private:
    struct State;
    unsigned block_;
    std::unique_ptr<State> state_;
};

// The RC4 stream; encryption and decryption are the same.
class Rc4 {
public:
    explicit Rc4(View key);
    void run(std::span<std::uint8_t> data);
private:
    std::uint8_t s_[256], i_{}, j_{};
};

// One of the NIST prime curves P-256, P-384 and P-521.
struct EcKey { unsigned bits{}; Bytes x, y, d; }; // d is empty in a public key
unsigned ec_size(unsigned bits);
bool ec_generate(EcKey& key); // from key.bits
bool ec_valid(const EcKey& key);
std::optional<Bytes> ec_sign(const EcKey& key, View hash);           // r | s
bool ec_verify(const EcKey& key, View hash, View signature);         // r | s
std::optional<Bytes> ec_agree(const EcKey& key, const EcKey& peer);  // the x coordinate

// The raw RSA private operation. `der` is a PKCS #1 RSAPrivateKey; nothing
// when the framework does not take the key.
std::optional<Bytes> rsa_private(View der, View value);

} // namespace transmute::win64::crypto
