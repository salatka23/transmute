#include "win64/runtime/digest.hpp"
#include "win64/abi/call.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>

#include <algorithm>
#include <array>
#include <map>
#include <mutex>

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

struct Digests::Impl {
    std::mutex mutex;
    Va next=0x80000;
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

Digests::Digests() : impl_(std::make_unique<Impl>()) {}
Digests::~Digests()=default;
bool Digests::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "BCryptOpenAlgorithmProvider","BCryptCloseAlgorithmProvider","BCryptGetProperty",
        "BCryptCreateHash","BCryptHashData","BCryptFinishHash","BCryptDestroyHash",
        "CryptCreateHash","CryptHashData","CryptGetHashParam","CryptDestroyHash","CryptDuplicateHash"
    };
    return std::ranges::find(api,name)!=std::end(api);
}
std::optional<Va> Digests::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    if (name.starts_with("Crypt")) {
        try { return impl_->capi(name,call); }
        catch (const MemoryFault&) { call.error(998); return 0; }
    }
    try { return impl_->invoke(name,call); }
    catch (const MemoryFault&) { return invalid_parameter; }
}
} // namespace transmute::win64
