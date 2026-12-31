#include "win64/host/darwin/crypto.hpp"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <Security/Security.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "win64/runtime/core_foundation.hpp"
#include "win64/runtime/security_framework.hpp"

namespace transmute::win64::crypto {

void wipe(Bytes& bytes) {
    std::fill_n(static_cast<volatile std::uint8_t*>(bytes.data()),bytes.size(),0);
    bytes.clear();
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // the guest asks for MD2, MD4 and MD5
struct Digest::State {
    union {
        CC_MD2_CTX md2;
        CC_MD4_CTX md4;
        CC_MD5_CTX md5;
        CC_SHA1_CTX sha1;
        CC_SHA256_CTX sha256;
        CC_SHA512_CTX sha512;
    };
};
namespace {
struct Function { Hash id; unsigned size, block; };
constexpr Function functions[]{
    {Hash::md2,16,16}, {Hash::md4,16,64}, {Hash::md5,16,64}, {Hash::sha1,20,64},
    {Hash::sha256,32,64}, {Hash::sha384,48,128}, {Hash::sha512,64,128}
};
const Function* find(Hash hash) {
    for (const auto& f : functions) if (f.id == hash) return &f;
    return nullptr;
}
}
unsigned hash_size(Hash hash) { const auto* f = find(hash); return f ? f->size : 0; }
unsigned hash_block_size(Hash hash) { const auto* f = find(hash); return f ? f->block : 0; }

Digest::Digest(Hash hash) : hash_(hash), state_(std::make_unique<State>()) {
    switch (hash) {
    case Hash::md2: CC_MD2_Init(&state_->md2); break;
    case Hash::md4: CC_MD4_Init(&state_->md4); break;
    case Hash::md5: CC_MD5_Init(&state_->md5); break;
    case Hash::sha1: CC_SHA1_Init(&state_->sha1); break;
    case Hash::sha256: CC_SHA256_Init(&state_->sha256); break;
    case Hash::sha384: CC_SHA384_Init(&state_->sha512); break;
    default: CC_SHA512_Init(&state_->sha512); break;
    }
}
Digest::Digest(Hash hash, View key) : Digest(hash) {
    const auto block = hash_block_size(hash);
    outer_ = key.size() > block ? digest_of(hash,{key}) : Bytes(key.begin(),key.end());
    outer_.resize(block);
    for (auto& b : outer_) b ^= 0x36;
    update(outer_);
    for (auto& b : outer_) b ^= 0x36^0x5c;
}
Digest::Digest(const Digest& other) : hash_(other.hash_), outer_(other.outer_), state_(std::make_unique<State>(*other.state_)) {}
Digest& Digest::operator=(const Digest& other) {
    if (this == &other) return *this;
    wipe(outer_);
    hash_ = other.hash_;
    outer_ = other.outer_;
    *state_ = *other.state_;
    return *this;
}
Digest::~Digest() {
    wipe(outer_);
    if (state_) std::fill_n(reinterpret_cast<volatile unsigned char*>(state_.get()),sizeof(State),0);
}
void Digest::update(View data) {
    while (!data.empty()) {
        const auto part = data.first(std::min<std::size_t>(data.size(),1u << 30));
        const auto n = static_cast<CC_LONG>(part.size());
        switch (hash_) {
        case Hash::md2: CC_MD2_Update(&state_->md2,part.data(),n); break;
        case Hash::md4: CC_MD4_Update(&state_->md4,part.data(),n); break;
        case Hash::md5: CC_MD5_Update(&state_->md5,part.data(),n); break;
        case Hash::sha1: CC_SHA1_Update(&state_->sha1,part.data(),n); break;
        case Hash::sha256: CC_SHA256_Update(&state_->sha256,part.data(),n); break;
        case Hash::sha384: CC_SHA384_Update(&state_->sha512,part.data(),n); break;
        default: CC_SHA512_Update(&state_->sha512,part.data(),n); break;
        }
        data = data.subspan(part.size());
    }
}
Bytes Digest::finish() {
    Bytes value(hash_size(hash_));
    switch (hash_) {
    case Hash::md2: CC_MD2_Final(value.data(),&state_->md2); break;
    case Hash::md4: CC_MD4_Final(value.data(),&state_->md4); break;
    case Hash::md5: CC_MD5_Final(value.data(),&state_->md5); break;
    case Hash::sha1: CC_SHA1_Final(value.data(),&state_->sha1); break;
    case Hash::sha256: CC_SHA256_Final(value.data(),&state_->sha256); break;
    case Hash::sha384: CC_SHA384_Final(value.data(),&state_->sha512); break;
    default: CC_SHA512_Final(value.data(),&state_->sha512); break;
    }
    return outer_.empty() ? value : digest_of(hash_,{outer_,value});
}
#pragma clang diagnostic pop

Bytes digest_of(Hash hash, std::initializer_list<View> parts) {
    Digest digest(hash);
    for (const auto part : parts) digest.update(part);
    return digest.finish();
}
Bytes hmac_of(Hash hash, View key, std::initializer_list<View> parts) {
    Digest digest(hash,key);
    for (const auto part : parts) digest.update(part);
    return digest.finish();
}
Bytes pbkdf2(Hash hash, View password, View salt, std::uint64_t rounds, std::size_t size) {
    Bytes out(size);
    const auto function = hash == Hash::sha1 ? kCCPRFHmacAlgSHA1 : hash == Hash::sha256 ? kCCPRFHmacAlgSHA256 :
                          hash == Hash::sha384 ? kCCPRFHmacAlgSHA384 : hash == Hash::sha512 ? kCCPRFHmacAlgSHA512 : 0;
    // CommonCrypto refuses an empty salt or password pointer.
    static constexpr std::uint8_t none = 0;
    if (function && rounds <= UINT32_MAX && size &&
        CCKeyDerivationPBKDF(kCCPBKDF2,reinterpret_cast<const char*>(password.empty() ? &none : password.data()),password.size(),
                             salt.empty() ? &none : salt.data(),salt.size(),function,static_cast<unsigned>(rounds),
                             out.data(),out.size()) == kCCSuccess) return out;
    const Digest keyed(hash,password);
    for (std::uint32_t at = 0, index = 1; at < size; ++index) {
        const std::uint8_t number[]{std::uint8_t(index >> 24),std::uint8_t(index >> 16),std::uint8_t(index >> 8),std::uint8_t(index)};
        auto digest = keyed;
        digest.update(salt);
        digest.update(number);
        auto value = digest.finish(), block = value;
        for (std::uint64_t i = 1; i < rounds; ++i) {
            digest = keyed;
            digest.update(value);
            value = digest.finish();
            for (std::size_t k = 0; k < block.size(); ++k) block[k] ^= value[k];
        }
        const auto n = std::min<std::size_t>(block.size(),size-at);
        std::copy_n(block.begin(),n,out.begin()+at);
        at += static_cast<std::uint32_t>(n);
    }
    return out;
}

// ---------------------------------------------------------------- ciphers
namespace {
// RC2 as RFC 2268 describes it. CommonCrypto has no effective key length.
constexpr std::uint8_t rc2_table[256]{
    0xd9,0x78,0xf9,0xc4,0x19,0xdd,0xb5,0xed,0x28,0xe9,0xfd,0x79,0x4a,0xa0,0xd8,0x9d,
    0xc6,0x7e,0x37,0x83,0x2b,0x76,0x53,0x8e,0x62,0x4c,0x64,0x88,0x44,0x8b,0xfb,0xa2,
    0x17,0x9a,0x59,0xf5,0x87,0xb3,0x4f,0x13,0x61,0x45,0x6d,0x8d,0x09,0x81,0x7d,0x32,
    0xbd,0x8f,0x40,0xeb,0x86,0xb7,0x7b,0x0b,0xf0,0x95,0x21,0x22,0x5c,0x6b,0x4e,0x82,
    0x54,0xd6,0x65,0x93,0xce,0x60,0xb2,0x1c,0x73,0x56,0xc0,0x14,0xa7,0x8c,0xf1,0xdc,
    0x12,0x75,0xca,0x1f,0x3b,0xbe,0xe4,0xd1,0x42,0x3d,0xd4,0x30,0xa3,0x3c,0xb6,0x26,
    0x6f,0xbf,0x0e,0xda,0x46,0x69,0x07,0x57,0x27,0xf2,0x1d,0x9b,0xbc,0x94,0x43,0x03,
    0xf8,0x11,0xc7,0xf6,0x90,0xef,0x3e,0xe7,0x06,0xc3,0xd5,0x2f,0xc8,0x66,0x1e,0xd7,
    0x08,0xe8,0xea,0xde,0x80,0x52,0xee,0xf7,0x84,0xaa,0x72,0xac,0x35,0x4d,0x6a,0x2a,
    0x96,0x1a,0xd2,0x71,0x5a,0x15,0x49,0x74,0x4b,0x9f,0xd0,0x5e,0x04,0x18,0xa4,0xec,
    0xc2,0xe0,0x41,0x6e,0x0f,0x51,0xcb,0xcc,0x24,0x91,0xaf,0x50,0xa1,0xf4,0x70,0x39,
    0x99,0x7c,0x3a,0x85,0x23,0xb8,0xb4,0x7a,0xfc,0x02,0x36,0x5b,0x25,0x55,0x97,0x31,
    0x2d,0x5d,0xfa,0x98,0xe3,0x8a,0x92,0xae,0x05,0xdf,0x29,0x10,0x67,0x6c,0xba,0xc9,
    0xd3,0x00,0xe6,0xcf,0xe1,0x9e,0xa8,0x2c,0x63,0x16,0x01,0x3f,0x58,0xe2,0x89,0xa9,
    0x0d,0x38,0x34,0x1b,0xab,0x33,0xff,0xb0,0xbb,0x48,0x0c,0x5f,0xb9,0xb1,0xcd,0x2e,
    0xc5,0xf3,0xdb,0x47,0xe5,0xa5,0x9c,0x77,0x0a,0xa6,0x20,0x68,0xfe,0x7f,0xc1,0xad
};
struct Rc2 {
    std::array<std::uint16_t,64> k{};
    Rc2(View key, unsigned bits) {
        std::array<std::uint8_t,128> l{};
        const auto size = std::min<std::size_t>(key.size(),128);
        std::copy_n(key.begin(),size,l.begin());
        for (auto i = size; i < 128; ++i) l[i] = rc2_table[std::uint8_t(l[i-1]+l[i-size])];
        const unsigned bytes = (bits+7)/8, mask = 0xff >> (8*bytes-bits);
        l[128-bytes] = rc2_table[l[128-bytes] & mask];
        for (int i = 127-static_cast<int>(bytes); i >= 0; --i) l[i] = rc2_table[l[i+1]^l[i+bytes]];
        for (unsigned i = 0; i < 64; ++i) k[i] = static_cast<std::uint16_t>(l[2*i]|l[2*i+1] << 8);
    }
    static std::uint16_t left(unsigned v, unsigned n) { v &= 0xffff; return static_cast<std::uint16_t>(v << n | v >> (16-n)); }
    void block(bool encrypt, const std::uint8_t* in, std::uint8_t* out) const {
        std::uint16_t r[4];
        for (int i = 0; i < 4; ++i) r[i] = static_cast<std::uint16_t>(in[2*i]|in[2*i+1] << 8);
        constexpr unsigned shift[]{1,2,3,5};
        if (encrypt) {
            unsigned j = 0;
            for (int round = 0; round < 16; ++round) {
                for (unsigned i = 0; i < 4; ++i)
                    r[i] = left(r[i]+k[j++]+(r[(i+3)&3]&r[(i+2)&3])+(~r[(i+3)&3]&r[(i+1)&3]),shift[i]);
                if (round == 4 || round == 10)
                    for (unsigned i = 0; i < 4; ++i) r[i] = static_cast<std::uint16_t>(r[i]+k[r[(i+3)&3]&63]);
            }
        } else {
            unsigned j = 64;
            for (int round = 15; round >= 0; --round) {
                if (round == 4 || round == 10)
                    for (unsigned i = 4; i--;) r[i] = static_cast<std::uint16_t>(r[i]-k[r[(i+3)&3]&63]);
                for (unsigned i = 4; i--;)
                    r[i] = static_cast<std::uint16_t>(left(r[i],16-shift[i])-k[--j]-(r[(i+3)&3]&r[(i+2)&3])-(~r[(i+3)&3]&r[(i+1)&3]));
            }
        }
        for (int i = 0; i < 4; ++i) { out[2*i] = static_cast<std::uint8_t>(r[i]); out[2*i+1] = static_cast<std::uint8_t>(r[i] >> 8); }
    }
};
}
unsigned block_size(Cipher cipher) { return cipher == Cipher::aes ? 16 : 8; }
struct BlockCipher::State {
    CCCryptorRef encryptor{}, decryptor{};
    std::unique_ptr<Rc2> rc2;
    std::array<std::uint8_t,16> whitening{}; // DESX: input and output masks
    bool whitened{};
    ~State() {
        if (encryptor) CCCryptorRelease(encryptor);
        if (decryptor) CCCryptorRelease(decryptor);
        if (rc2) std::fill_n(reinterpret_cast<volatile std::uint8_t*>(rc2.get()),sizeof(Rc2),0);
    }
};
BlockCipher::BlockCipher(Cipher cipher, View key, unsigned bits) : block_(block_size(cipher)) {
    auto state = std::make_unique<State>();
    if (cipher == Cipher::rc2) {
        if (key.empty() || key.size() > 128) return;
        state->rc2 = std::make_unique<Rc2>(key,std::clamp<unsigned>(bits ? bits : unsigned(key.size()*8),1,1024));
        state_ = std::move(state);
        return;
    }
    Bytes full(key.begin(),key.end());
    auto algorithm = kCCAlgorithmAES;
    if (cipher == Cipher::triple_des) {
        algorithm = kCCAlgorithm3DES;
        if (full.size() == 16) full.insert(full.end(),key.begin(),key.begin()+8); // two keys: K1, K2, K1
        if (full.size() != 24) return;
    } else if (cipher != Cipher::aes) {
        algorithm = kCCAlgorithmDES;
        if (full.size() != (cipher == Cipher::desx ? 24u : 8u)) return;
        if (cipher == Cipher::desx) {
            state->whitened = true;
            std::copy_n(full.begin()+8,16,state->whitening.begin());
            full.resize(8);
        }
    } else if (full.size() != 16 && full.size() != 24 && full.size() != 32) return;
    const auto ok = CCCryptorCreate(kCCEncrypt,algorithm,kCCOptionECBMode,full.data(),full.size(),nullptr,&state->encryptor) == kCCSuccess &&
                    CCCryptorCreate(kCCDecrypt,algorithm,kCCOptionECBMode,full.data(),full.size(),nullptr,&state->decryptor) == kCCSuccess;
    wipe(full);
    if (ok) state_ = std::move(state);
}
BlockCipher::~BlockCipher() = default;
void BlockCipher::run(bool encrypt, const std::uint8_t* in, std::uint8_t* out, std::size_t size) const {
    if (state_->rc2) {
        for (std::size_t at = 0; at < size; at += block_) state_->rc2->block(encrypt,in+at,out+at);
        return;
    }
    const auto* mask = state_->whitening.data();
    if (state_->whitened) for (std::size_t i = 0; i < size; ++i) out[i] = in[i]^mask[i%8+(encrypt ? 0 : 8)];
    std::size_t moved = 0;
    CCCryptorUpdate(encrypt ? state_->encryptor : state_->decryptor,state_->whitened ? out : in,size,out,size,&moved);
    if (state_->whitened) for (std::size_t i = 0; i < size; ++i) out[i] ^= mask[i%8+(encrypt ? 8 : 0)];
}

Rc4::Rc4(View key) {
    for (unsigned i = 0; i < 256; ++i) s_[i] = static_cast<std::uint8_t>(i);
    if (key.empty()) return;
    for (unsigned i = 0, j = 0; i < 256; ++i) {
        j = (j+s_[i]+key[i%key.size()]) & 255;
        std::swap(s_[i],s_[j]);
    }
}
void Rc4::run(std::span<std::uint8_t> data) {
    for (auto& b : data) {
        j_ = static_cast<std::uint8_t>(j_+s_[++i_]);
        std::swap(s_[i_],s_[j_]);
        b ^= s_[static_cast<std::uint8_t>(s_[i_]+s_[j_])];
    }
}

// ---------------------------------------------------------------- key pairs
namespace {
template <class T> struct Held { // a Core Foundation reference
    T value{};
    Held(T v) : value(v) {}
    Held(const Held&) = delete;
    ~Held() { if (value) CFRelease(value); }
    explicit operator bool() const { return value; }
};
CFDataRef data_of(View bytes) { return CFDataCreate(nullptr,bytes.data(),static_cast<CFIndex>(bytes.size())); }
Bytes bytes_of(CFDataRef data) {
    const auto* p = CFDataGetBytePtr(data);
    return Bytes(p,p+CFDataGetLength(data));
}
SecKeyRef make_key(CFStringRef type, bool is_private, View bytes) {
    const void* names[]{kSecAttrKeyType,kSecAttrKeyClass};
    const void* values[]{type,is_private ? kSecAttrKeyClassPrivate : kSecAttrKeyClassPublic};
    Held attributes(CFDictionaryCreate(nullptr,names,values,2,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks));
    Held data(data_of(bytes));
    return SecKeyCreateWithData(data.value,attributes.value,nullptr);
}
// The X9.63 form: 04 | X | Y [| K].
SecKeyRef ec_key(const EcKey& key, bool is_private) {
    if (is_private && key.d.empty()) return nullptr;
    Bytes bytes{4};
    bytes.insert(bytes.end(),key.x.begin(),key.x.end());
    bytes.insert(bytes.end(),key.y.begin(),key.y.end());
    if (is_private) bytes.insert(bytes.end(),key.d.begin(),key.d.end());
    const auto result = make_key(kSecAttrKeyTypeECSECPrimeRandom,is_private,bytes);
    wipe(bytes);
    return result;
}
void der_integer(Bytes& out, View value) {
    while (value.size() > 1 && !value[0]) value = value.subspan(1);
    const bool sign = value[0] & 0x80;
    out.push_back(2);
    out.push_back(static_cast<std::uint8_t>(value.size()+sign));
    if (sign) out.push_back(0);
    out.insert(out.end(),value.begin(),value.end());
}
}
unsigned ec_size(unsigned bits) { return (bits+7)/8; }
bool ec_generate(EcKey& key) {
    const int bits = static_cast<int>(key.bits);
    Held count(CFNumberCreate(nullptr,kCFNumberIntType,&bits));
    const void* names[]{kSecAttrKeyType,kSecAttrKeySizeInBits,kSecAttrIsPermanent};
    const void* values[]{kSecAttrKeyTypeECSECPrimeRandom,count.value,kCFBooleanFalse};
    Held attributes(CFDictionaryCreate(nullptr,names,values,3,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks));
    Held secret(SecKeyCreateRandomKey(attributes.value,nullptr));
    if (!secret) return false;
    Held data(SecKeyCopyExternalRepresentation(secret.value,nullptr));
    if (!data) return false;
    auto bytes = bytes_of(data.value);
    const auto n = ec_size(key.bits);
    if (bytes.size() != 1+3*n) return false;
    key.x.assign(bytes.begin()+1,bytes.begin()+1+n);
    key.y.assign(bytes.begin()+1+n,bytes.begin()+1+2*n);
    key.d.assign(bytes.begin()+1+2*n,bytes.end());
    wipe(bytes);
    return true;
}
bool ec_valid(const EcKey& key) { return bool(Held(ec_key(key,!key.d.empty()))); }
std::optional<Bytes> ec_sign(const EcKey& key, View hash) {
    Held secret(ec_key(key,true));
    Held value(data_of(hash));
    if (!secret) return std::nullopt;
    Held signature(SecKeyCreateSignature(secret.value,kSecKeyAlgorithmECDSASignatureDigestX962,value.value,nullptr));
    if (!signature) return std::nullopt;
    // SEQUENCE { INTEGER r, INTEGER s }
    const auto der = bytes_of(signature.value);
    const auto n = ec_size(key.bits);
    Bytes out(2*n);
    std::size_t at = der.size() > 1 && der[1] == 0x81 ? 3 : 2;
    for (int i = 0; i < 2; ++i) {
        if (at+2 > der.size() || der[at] != 2 || at+2+der[at+1] > der.size()) return std::nullopt;
        View number(der.data()+at+2,der[at+1]);
        at += 2+number.size();
        while (number.size() > n) number = number.subspan(1);
        std::copy(number.begin(),number.end(),out.begin()+static_cast<std::ptrdiff_t>((i+1)*n-number.size()));
    }
    return out;
}
bool ec_verify(const EcKey& key, View hash, View signature) {
    const auto n = ec_size(key.bits);
    if (signature.size() != 2*n) return false;
    Held open(ec_key(key,false));
    if (!open) return false;
    Bytes body, der{0x30};
    der_integer(body,signature.first(n));
    der_integer(body,signature.last(n));
    if (body.size() > 127) der.push_back(0x81);
    der.push_back(static_cast<std::uint8_t>(body.size()));
    der.insert(der.end(),body.begin(),body.end());
    Held value(data_of(hash));
    Held wrapped(data_of(der));
    return SecKeyVerifySignature(open.value,kSecKeyAlgorithmECDSASignatureDigestX962,value.value,wrapped.value,nullptr);
}
std::optional<Bytes> ec_agree(const EcKey& key, const EcKey& peer) {
    Held secret(ec_key(key,true));
    Held open(ec_key(peer,false));
    if (!secret || !open) return std::nullopt;
    Held parameters(CFDictionaryCreate(nullptr,nullptr,nullptr,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks));
    Held shared(SecKeyCopyKeyExchangeResult(secret.value,kSecKeyAlgorithmECDHKeyExchangeStandard,open.value,parameters.value,nullptr));
    if (!shared) return std::nullopt;
    return bytes_of(shared.value);
}
std::optional<Bytes> rsa_private(View der, View value) {
    Held key(make_key(kSecAttrKeyTypeRSA,true,der));
    if (!key) return std::nullopt;
    Held input(data_of(value));
    Held output(SecKeyCreateDecryptedData(key.value,kSecKeyAlgorithmRSAEncryptionRaw,input.value,nullptr));
    if (!output) return std::nullopt;
    return bytes_of(output.value);
}

} // namespace transmute::win64::crypto
