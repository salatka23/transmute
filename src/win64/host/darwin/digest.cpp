#include "win64/runtime/digest.hpp"
#include "win64/abi/call.hpp"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <Security/Security.h>

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <vector>

namespace transmute::win64 {
namespace {
constexpr unsigned invalid_handle=0xc0000008, invalid_parameter=0xc000000d, no_memory=0xc0000017;
constexpr unsigned too_small=0xc0000023, unsupported=0xc00000bb, not_found=0xc0000225;
constexpr unsigned object_size=512, reusable_flag=0x20, hmac_flag=8;
struct Algorithm {
    unsigned length, flags;
    std::u16string name;
};

// CommonCrypto's contexts can be copied to reset a reusable digest without
// retaining a guest pointer or a cleartext copy of the input key. The digest
// length identifies the function: MD5 16, SHA-1 20, SHA-256 32, SHA-384 48,
// SHA-512 64 bytes.
struct Context {
    CC_MD5_CTX md5{};
    CC_SHA1_CTX sha1{};
    CC_SHA256_CTX sha256{};
    CC_SHA512_CTX sha512{};
    CCHmacContext hmac{};
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // MD5 is a guest request
struct Hash {
    Algorithm algorithm;
    Context original, state;
    bool finished{};

    explicit Hash(const Algorithm& a) : algorithm(a) {}
    ~Hash() {
        for (auto* p : {&original,&state})
            std::fill_n(reinterpret_cast<volatile unsigned char*>(p),sizeof(*p),0);
    }
    CCHmacAlgorithm hmac_algorithm() const {
        switch (algorithm.length) {
        case 16: return kCCHmacAlgMD5;
        case 20: return kCCHmacAlgSHA1;
        case 32: return kCCHmacAlgSHA256;
        case 48: return kCCHmacAlgSHA384;
        default: return kCCHmacAlgSHA512;
        }
    }
    void initialize(const void* key, std::size_t length) {
        if (algorithm.flags&hmac_flag) CCHmacInit(&original.hmac,hmac_algorithm(),key,length);
        else if (algorithm.length==16) CC_MD5_Init(&original.md5);
        else if (algorithm.length==20) CC_SHA1_Init(&original.sha1);
        else if (algorithm.length==32) CC_SHA256_Init(&original.sha256);
        else if (algorithm.length==48) CC_SHA384_Init(&original.sha512);
        else CC_SHA512_Init(&original.sha512);
        state=original;
    }
    void update(const void* data,unsigned bytes) {
        if (algorithm.flags&hmac_flag) CCHmacUpdate(&state.hmac,data,bytes);
        else if (algorithm.length==16) CC_MD5_Update(&state.md5,data,bytes);
        else if (algorithm.length==20) CC_SHA1_Update(&state.sha1,data,bytes);
        else if (algorithm.length==32) CC_SHA256_Update(&state.sha256,data,bytes);
        else if (algorithm.length==48) CC_SHA384_Update(&state.sha512,data,bytes);
        else CC_SHA512_Update(&state.sha512,data,bytes);
    }
    void finish(unsigned char* digest) {
        if (algorithm.flags&hmac_flag) CCHmacFinal(&state.hmac,digest);
        else if (algorithm.length==16) CC_MD5_Final(digest,&state.md5);
        else if (algorithm.length==20) CC_SHA1_Final(digest,&state.sha1);
        else if (algorithm.length==32) CC_SHA256_Final(digest,&state.sha256);
        else if (algorithm.length==48) CC_SHA384_Final(digest,&state.sha512);
        else CC_SHA512_Final(digest,&state.sha512);
        if (algorithm.flags&reusable_flag) state=original;
        else finished=true;
    }
};
#pragma clang diagnostic pop

unsigned block_length(unsigned digest) { return digest>=48 ? 128 : 64; }

// CryptoAPI ALG_ID values of the hash class.
unsigned capi_length(unsigned alg) {
    switch (alg) {
    case 0x8003: return 16; // CALG_MD5
    case 0x8004: return 20; // CALG_SHA1
    case 0x800c: return 32; // CALG_SHA_256
    case 0x800d: return 48; // CALG_SHA_384
    case 0x800e: return 64; // CALG_SHA_512
    default: return 0;
    }
}
}

// DER for PKCS#1 RSAPublicKey { modulus INTEGER, publicExponent INTEGER },
// the form SecKeyCreateWithData takes for an RSA public key.
using Bytes = std::vector<unsigned char>;
void der_length(Bytes& out, std::size_t n) {
    if (n < 0x80) { out.push_back(static_cast<unsigned char>(n)); return; }
    Bytes digits;
    for (; n; n >>= 8) digits.insert(digits.begin(), static_cast<unsigned char>(n));
    out.push_back(static_cast<unsigned char>(0x80 | digits.size()));
    out.insert(out.end(), digits.begin(), digits.end());
}
void der_integer(Bytes& out, Bytes big_endian) {
    while (big_endian.size() > 1 && !big_endian[0] && !(big_endian[1] & 0x80)) big_endian.erase(big_endian.begin());
    if (big_endian.empty()) big_endian.push_back(0);
    if (big_endian[0] & 0x80) big_endian.insert(big_endian.begin(), 0);
    out.push_back(2);
    der_length(out, big_endian.size());
    out.insert(out.end(), big_endian.begin(), big_endian.end());
}

// A CryptoAPI RSA public key from a PUBLICKEYBLOB.
struct PublicKey {
    unsigned algorithm, bits;
    SecKeyRef key;
    PublicKey(unsigned a, unsigned b, SecKeyRef k) : algorithm(a), bits(b), key(k) {}
    PublicKey(const PublicKey&) = delete;
    ~PublicKey() { if (key) CFRelease(key); }
};

struct Digests::Impl {
    std::mutex mutex;
    Va next=0x80000;
    std::map<Va,PublicKey> keys;
    std::map<Va,Algorithm> algorithms;
    std::map<Va,Hash> hashes;
    std::map<Va,unsigned> capi_algorithms;
    std::map<Va,std::array<unsigned char,64>> capi_values;

    // CryptoAPI hashes share the CommonCrypto state. BOOL results with
    // the documented NTE_* or Win32 last-error values.
    Va capi(std::string_view name,Call& c) {
        std::lock_guard lock(mutex);
        auto& m=c.memory;
        auto dword=[&](unsigned arg){return static_cast<unsigned>(c.arg(arg));};
        auto fail=[&](unsigned code) -> Va { c.error(code); return 0; };
        constexpr unsigned bad_algid=0x80090008u, bad_hash=0x80090002u, bad_flags=0x80090009u,
                           bad_type=0x8009000au, bad_hash_state=0x8009000cu, more_data=234;
        constexpr unsigned bad_key=0x80090003u, bad_version=0x80090007u, bad_signature=0x80090006u;
        if (name=="CryptImportKey") {
            // (provider, blob, length, unwrapping key, flags, key*): RSA
            // PUBLICKEYBLOB only. BLOBHEADER {type 6, version 2, reserved,
            // ALG_ID}, RSAPUBKEY {"RSA1", bit length, exponent}, then the
            // little-endian modulus.
            if (!c.arg(0)) return fail(6);
            if (!c.arg(1) || !c.arg(5)) return fail(87);
            const auto length=dword(2);
            if (length<20) return fail(bad_type);
            const auto type=m.read<unsigned char>(c.arg(1)), version=m.read<unsigned char>(c.arg(1)+1);
            const auto alg=m.read<unsigned>(c.arg(1)+4);
            if (type!=6) return fail(bad_type);
            if (version!=2 && version!=3) return fail(bad_version);
            if (m.read<unsigned>(c.arg(1)+8)!=0x31415352u || (alg!=0xa400 && alg!=0x2400)) return fail(bad_type);
            const auto bits=m.read<unsigned>(c.arg(1)+12), exponent=m.read<unsigned>(c.arg(1)+16);
            if (!bits || bits>16384 || bits%8 || length<20+bits/8) return fail(bad_key);
            Bytes modulus(bits/8);
            m.read(c.arg(1)+20,modulus.data(),modulus.size());
            std::reverse(modulus.begin(),modulus.end());
            Bytes body, exponent_bytes{static_cast<unsigned char>(exponent>>24),static_cast<unsigned char>(exponent>>16),
                                       static_cast<unsigned char>(exponent>>8),static_cast<unsigned char>(exponent)};
            der_integer(body,modulus);
            der_integer(body,exponent_bytes);
            Bytes der{0x30};
            der_length(der,body.size());
            der.insert(der.end(),body.begin(),body.end());
            const void* attribute_keys[]{kSecAttrKeyType,kSecAttrKeyClass};
            const void* attribute_values[]{kSecAttrKeyTypeRSA,kSecAttrKeyClassPublic};
            CFDictionaryRef attributes=CFDictionaryCreate(nullptr,attribute_keys,attribute_values,2,
                &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
            CFDataRef data=CFDataCreate(nullptr,der.data(),static_cast<CFIndex>(der.size()));
            SecKeyRef key=attributes && data ? SecKeyCreateWithData(data,attributes,nullptr) : nullptr;
            if (data) CFRelease(data);
            if (attributes) CFRelease(attributes);
            if (!key) return fail(bad_key);
            if (next>=0x90000) { CFRelease(key); return fail(8); }
            m.write(c.arg(5),next);
            keys.try_emplace(next++,alg,bits,key);
            return 1;
        }
        if (name=="CryptDestroyKey") {
            if (!keys.erase(c.arg(0))) return fail(bad_key);
            return 1;
        }
        if (name=="CryptGetKeyParam") {
            // (key, param, data, length*, flags): KP_ALGID 7, KP_BLOCKLEN 8, KP_KEYLEN 9.
            const auto key=keys.find(c.arg(0));
            if (key==keys.end()) return fail(bad_key);
            if (!c.arg(3)) return fail(87);
            unsigned value;
            switch (dword(1)) {
            case 7: value=key->second.algorithm; break;
            case 8: case 9: value=key->second.bits; break;
            default: return fail(bad_type);
            }
            const auto available=m.read<unsigned>(c.arg(3));
            m.write(c.arg(3),4u);
            if (!c.arg(2)) return 1;
            if (available<4) return fail(more_data);
            m.write(c.arg(2),value);
            return 1;
        }
        if (name=="CryptVerifySignatureW" || name=="CryptVerifySignatureA") {
            // (hash, signature, length, key, description, flags). The
            // CryptoAPI signature is little-endian; PKCS #1 v1.5 padding with
            // the hash's DigestInfo unless CRYPT_NOHASHOID.
            auto hash=hashes.find(c.arg(0));
            if (hash==hashes.end() || !capi_algorithms.contains(c.arg(0))) return fail(bad_hash);
            const auto key=keys.find(c.arg(3));
            if (key==keys.end()) return fail(bad_key);
            if (dword(5)&~9u) return fail(bad_flags);
            if (!c.arg(1)) return fail(87);
            auto& state=hash->second;
            const auto size=state.algorithm.length;
            auto& value=capi_values[hash->first];
            if (!state.finished) state.finish(value.data());
            Bytes signature(dword(2));
            if (!signature.empty()) m.read(c.arg(1),signature.data(),signature.size());
            std::reverse(signature.begin(),signature.end());
            SecKeyAlgorithm algorithm;
            if (dword(5)&1) algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15Raw;
            else switch (size) {
            case 20: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA1; break;
            case 32: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256; break;
            case 48: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA384; break;
            case 64: algorithm=kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA512; break;
            default: return fail(bad_algid); // MD5 DigestInfo is not offered by Security.framework
            }
            CFDataRef digest=CFDataCreate(nullptr,value.data(),size);
            CFDataRef sig=CFDataCreate(nullptr,signature.data(),static_cast<CFIndex>(signature.size()));
            const bool ok=digest && sig && SecKeyVerifySignature(key->second.key,algorithm,digest,sig,nullptr);
            if (digest) CFRelease(digest);
            if (sig) CFRelease(sig);
            return ok ? 1 : fail(bad_signature);
        }
        if (name=="CryptCreateHash") {
            if (!c.arg(0)) return fail(6);
            if (!c.arg(4)) return fail(87);
            if (dword(3)) return fail(bad_flags);
            const auto length=capi_length(dword(1));
            if (!length || c.arg(2)) return fail(bad_algid); // keyed (MAC) hashes need a key object
            if (next>=0x90000) return fail(8);
            m.write(c.arg(4),next);
            auto it=hashes.try_emplace(next++,Algorithm{length,0,{}}).first;
            it->second.initialize(nullptr,0);
            capi_algorithms[it->first]=dword(1);
            return 1;
        }
        auto hash=hashes.find(c.arg(0));
        if (hash==hashes.end() || !capi_algorithms.contains(c.arg(0))) return fail(bad_hash);
        auto& state=hash->second;
        if (name=="CryptDestroyHash") {
            capi_algorithms.erase(hash->first);
            hashes.erase(hash);
            return 1;
        }
        if (name=="CryptDuplicateHash") {
            if (c.arg(1) || dword(2)) return fail(87);
            if (!c.arg(3)) return fail(87);
            if (next>=0x90000) return fail(8);
            m.write(c.arg(3),next);
            hashes.try_emplace(next,state);
            capi_algorithms[next]=capi_algorithms[hash->first];
            ++next;
            return 1;
        }
        if (name=="CryptHashData") {
            if (dword(3)&~1u) return fail(bad_flags);
            if (state.finished) return fail(bad_hash_state);
            std::array<unsigned char,16384> data;
            const auto bytes=dword(2);
            for (unsigned i=0;i<bytes;) {
                const auto n=std::min<unsigned>(bytes-i,data.size());
                m.read(c.arg(1)+i,data.data(),n);
                state.update(data.data(),n);
                i+=n;
            }
            return 1;
        }
        // CryptGetHashParam(hash, param, data, length*, flags)
        if (dword(4)) return fail(bad_flags);
        if (!c.arg(3)) return fail(87);
        const auto param=dword(1);
        std::array<unsigned char,64> value{};
        unsigned size=4;
        if (param==1) { const unsigned alg=capi_algorithms[hash->first]; std::memcpy(value.data(),&alg,4); }
        else if (param==4) std::memcpy(value.data(),&state.algorithm.length,4);
        else if (param==2) size=state.algorithm.length;
        else return fail(bad_type);
        const auto available=m.read<unsigned>(c.arg(3));
        m.write(c.arg(3),size);
        if (!c.arg(2)) return 1;
        if (available<size) return fail(more_data);
        if (param==2) {
            // Reading the value completes the hash; later reads repeat it.
            if (!state.finished) {
                state.finish(value.data());
                std::memcpy(capi_values[hash->first].data(),value.data(),size);
            } else std::memcpy(value.data(),capi_values[hash->first].data(),size);
        }
        m.write(c.arg(2),value.data(),size);
        return 1;
    }

    unsigned invoke(std::string_view name,Call& c) {
        std::lock_guard lock(mutex);
        auto& m=c.memory;
        auto dword=[&](unsigned arg){return static_cast<unsigned>(c.arg(arg));};
        auto h=c.arg(0);
        if (name=="BCryptOpenAlgorithmProvider") {
            if (!h || !c.arg(1) || (dword(3)&~(hmac_flag|reusable_flag))) return invalid_parameter;
            if (c.arg(2) && c.wide(c.arg(2))!=u"Microsoft Primitive Provider") return not_found;
            auto alg=c.wide(c.arg(1));
            const unsigned length=alg==u"MD5" ? 16 : alg==u"SHA1" ? 20 : alg==u"SHA256" ? 32 :
                                  alg==u"SHA384" ? 48 : alg==u"SHA512" ? 64 : 0;
            if (!length) return not_found;
            if (next>=0x90000) return no_memory;
            m.write(h,next);
            algorithms.emplace(next++,Algorithm{length,dword(3),std::move(alg)});
            return 0;
        }
        if (name=="BCryptCloseAlgorithmProvider") {
            if (dword(1)) return invalid_parameter;
            return algorithms.erase(h) ? 0 : invalid_handle;
        }
        if (name=="BCryptDestroyHash") return hashes.erase(h) ? 0 : invalid_handle;
        auto provider=algorithms.find(h);
        auto hash=hashes.find(h);
        if (name=="BCryptGetProperty") {
            if (provider==algorithms.end() && hash==hashes.end()) return invalid_handle;
            if (!c.arg(1) || !c.arg(4) || dword(5)) return invalid_parameter;
            const auto& alg=provider==algorithms.end() ? hash->second.algorithm : provider->second;
            auto prop=c.wide(c.arg(1));
            unsigned value=0, size=4;
            const void* src=&value;
            if (prop==u"ObjectLength") value=object_size;
            else if (prop==u"HashDigestLength") value=alg.length;
            else if (prop==u"HashBlockLength") value=block_length(alg.length);
            else if (prop==u"AlgorithmName") { src=alg.name.c_str(); size=(alg.name.size()+1)*2; }
            else return unsupported;
            m.write(c.arg(4),size);
            if (!c.arg(2)) return 0;
            if (dword(3)<size) return too_small;
            m.write(c.arg(2),src,size);
            return 0;
        }
        if (name=="BCryptCreateHash") {
            if (provider==algorithms.end()) return invalid_handle;
            if (!c.arg(1) || (dword(6)&~reusable_flag) || (dword(5) && !c.arg(4))) return invalid_parameter;
            if (c.arg(2) && dword(3)<object_size) return too_small;
            auto alg=provider->second;
            if (!(alg.flags&hmac_flag) && dword(5)) return invalid_parameter;
            if (dword(5)>(1u<<20) || next>=0x90000) return no_memory;
            alg.flags|=dword(6);
            std::vector<std::uint8_t> key(dword(5));
            if (!key.empty()) m.read(c.arg(4),key.data(),key.size());
            m.write(c.arg(1),next);
            auto it=hashes.try_emplace(next++,alg).first;
            it->second.initialize(key.data(),key.size());
            std::fill_n(static_cast<volatile std::uint8_t*>(key.data()),key.size(),0);
            return 0;
        }
        if (hash==hashes.end()) return invalid_handle;
        auto& state=hash->second;
        if (state.finished || dword(3) || (!c.arg(1) && dword(2))) return invalid_parameter;
        if (name=="BCryptHashData") {
            std::array<unsigned char,16384> data;
            const auto bytes=dword(2);
            for (unsigned i=0;i<bytes;) {
                const auto n=std::min<unsigned>(bytes-i,data.size());
                m.read(c.arg(1)+i,data.data(),n);
                state.update(data.data(),n);
                i+=n;
            }
        } else {
            if (dword(2)!=state.algorithm.length) return invalid_parameter;
            std::array<unsigned char,64> digest;
            state.finish(digest.data());
            m.write(c.arg(1),digest.data(),state.algorithm.length);
        }
        return 0;
    }
};

std::vector<std::uint8_t> digest(unsigned alg_id, std::span<const std::uint8_t> data) {
    const auto length=capi_length(alg_id);
    if (!length) return {};
    Hash hash(Algorithm{length,0,{}});
    hash.initialize(nullptr,0);
    for (std::size_t at=0; at<data.size();) {
        const auto n=static_cast<unsigned>(std::min<std::size_t>(data.size()-at,1u<<30));
        hash.update(data.data()+at,n);
        at+=n;
    }
    std::vector<std::uint8_t> value(64);
    hash.finish(value.data());
    value.resize(length);
    return value;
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

std::vector<std::uint8_t> md4(std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> out(CC_MD4_DIGEST_LENGTH);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_MD4(data.data(),static_cast<CC_LONG>(data.size()),out.data());
#pragma clang diagnostic pop
    return out;
}

std::vector<std::uint8_t> hmac_md5(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> out(CC_MD5_DIGEST_LENGTH);
    CCHmac(kCCHmacAlgMD5,key.data(),key.size(),data.data(),data.size(),out.data());
    return out;
}

std::vector<std::uint8_t> hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> out(CC_SHA256_DIGEST_LENGTH);
    CCHmac(kCCHmacAlgSHA256,key.data(),key.size(),data.data(),data.size(),out.data());
    return out;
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

Digests::Digests() : impl_(std::make_unique<Impl>()) {}
Digests::~Digests()=default;
bool Digests::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "BCryptOpenAlgorithmProvider","BCryptCloseAlgorithmProvider","BCryptGetProperty",
        "BCryptCreateHash","BCryptHashData","BCryptFinishHash","BCryptDestroyHash",
        "CryptCreateHash","CryptHashData","CryptGetHashParam","CryptDestroyHash","CryptDuplicateHash",
        "CryptImportKey","CryptDestroyKey","CryptGetKeyParam","CryptVerifySignatureW","CryptVerifySignatureA",
        "CryptGenKey","CryptExportKey","CryptSignHashA","CryptSignHashW","BCryptDestroyKey","BCryptVerifySignature"
    };
    return std::ranges::find(api,name)!=std::end(api);
}
std::optional<Va> Digests::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    // Only imported RSA public keys exist: there is no key generation,
    // private key or CNG key object.
    if (name=="CryptGenKey") { call.error(0x80090008u); return 0; }                     // NTE_BAD_ALGID
    if (name=="CryptExportKey") { call.error(0x80090003u); return 0; }                  // NTE_BAD_KEY
    if (name.starts_with("CryptSignHash")) { call.error(0x8009000du); return 0; }       // NTE_NO_KEY
    if (name=="BCryptDestroyKey" || name=="BCryptVerifySignature") return 0xc0000008u;  // STATUS_INVALID_HANDLE
    if (name.starts_with("Crypt")) {
        try { return impl_->capi(name,call); }
        catch (const MemoryFault&) { call.error(998); return 0; }
    }
    try { return impl_->invoke(name,call); }
    catch (const MemoryFault&) { return invalid_parameter; }
}
} // namespace transmute::win64
