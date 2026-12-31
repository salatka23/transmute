#include "win64/runtime/digest.hpp"
#include "win64/host/darwin/crypto.hpp"

#include <CommonCrypto/CommonCryptor.h>
#include <Security/Security.h>

#include "win64/runtime/core_foundation.hpp"
#include "win64/runtime/security_framework.hpp"

namespace transmute::win64 {

std::vector<std::uint8_t> digest(unsigned alg_id, std::span<const std::uint8_t> data) {
    const auto hash = crypto::Hash(alg_id);
    return crypto::hash_size(hash) ? crypto::digest_of(hash,{data}) : std::vector<std::uint8_t>{};
}

bool verify_rsa(std::span<const std::uint8_t> public_key, unsigned hash_length,
                std::span<const std::uint8_t> hash, std::span<const std::uint8_t> signature) {
    SecKeyAlgorithm algorithm;
    switch (hash_length) {
    case 0: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15Raw; break;
    case 20: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA1; break;
    case 32: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256; break;
    case 48: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA384; break;
    case 64: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA512; break;
    default: return false;
    }
    const void* attribute_keys[]{kSecAttrKeyType,kSecAttrKeyClass};
    const void* attribute_values[]{kSecAttrKeyTypeRSA,kSecAttrKeyClassPublic};
    CFDictionaryRef attributes=CFDictionaryCreate(nullptr,attribute_keys,attribute_values,2,
        &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    CFDataRef data=CFDataCreate(nullptr,public_key.data(),static_cast<CFIndex>(public_key.size()));
    SecKeyRef key=attributes && data ? SecKeyCreateWithData(data,attributes,nullptr) : nullptr;
    if (data) CFRelease(data);
    if (attributes) CFRelease(attributes);
    if (!key) return false;
    CFDataRef value=CFDataCreate(nullptr,hash.data(),static_cast<CFIndex>(hash.size()));
    CFDataRef sig=CFDataCreate(nullptr,signature.data(),static_cast<CFIndex>(signature.size()));
    const bool ok=value && sig && SecKeyVerifySignature(key,algorithm,value,sig,nullptr);
    if (value) CFRelease(value);
    if (sig) CFRelease(sig);
    CFRelease(key);
    return ok;
}

std::vector<std::uint8_t> md4(std::span<const std::uint8_t> data) { return crypto::digest_of(crypto::Hash::md4,{data}); }
std::vector<std::uint8_t> hmac_md5(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
    return crypto::hmac_of(crypto::Hash::md5,key,{data});
}
std::vector<std::uint8_t> hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
    return crypto::hmac_of(crypto::Hash::sha256,key,{data});
}

std::optional<std::vector<std::uint8_t>> aes_cbc(bool encrypt, std::span<const std::uint8_t> key,
                                                 std::span<const std::uint8_t> iv,
                                                 std::span<const std::uint8_t> data) {
    if (iv.size()!=kCCBlockSizeAES128) return std::nullopt;
    std::vector<std::uint8_t> out(data.size()+kCCBlockSizeAES128);
    std::size_t moved=0;
    const auto status=CCCrypt(encrypt ? kCCEncrypt : kCCDecrypt,kCCAlgorithmAES,kCCOptionPKCS7Padding,
                              key.data(),key.size(),iv.data(),data.data(),data.size(),out.data(),out.size(),&moved);
    if (status!=kCCSuccess) return std::nullopt;
    out.resize(moved);
    return out;
}

} // namespace transmute::win64
