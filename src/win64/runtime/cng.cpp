// Cryptography API: Next Generation, bcrypt.dll. Handles are opaque numbers;
// key material stays in the host.
#include "win64/host/darwin/random.hpp"
#include "win64/runtime/key_pairs.hpp"
#include "win64/runtime/nt_util.hpp"

#include <array>
#include <map>
#include <mutex>
#include <variant>

namespace transmute::win64 {
namespace {
using namespace nt_service;
using namespace crypto;
using Name = std::u16string_view;
constexpr std::string_view B = "bcrypt.dll";
constexpr Dword unsupported = 0xc00000bb, missing = 0xc0000225, bad_size = 0xc0000206, bad_signature = 0xc000a000,
    bad_tag = 0xc000a002, failed = 0xc0000001, bad_data = 0x80090005; // NTE_BAD_DATA

enum class Kind { hash = 2, cipher = 1, encryption = 3, agreement = 4, signature = 5, random = 6, derivation = 7 };
enum class Type { hash, block, stream, cmac, rsa, dh, dsa, ecdh, ecdsa, random, pbkdf2, hkdf, counter_kdf, capi_kdf };
struct Lengths { unsigned minimum, maximum, step; }; // of a key, in bits
struct Info {
    Name name;
    Kind kind;
    Type type;
    unsigned id{};       // CALG value of a hash, Cipher of a block cipher, bits of a curve
    Lengths lengths{};
};
constexpr Info known[]{
    {u"AES",Kind::cipher,Type::block,unsigned(Cipher::aes),{128,256,64}},
    {u"3DES",Kind::cipher,Type::block,unsigned(Cipher::triple_des),{192,192,0}},
    {u"3DES_112",Kind::cipher,Type::block,unsigned(Cipher::triple_des),{128,128,0}},
    {u"DES",Kind::cipher,Type::block,unsigned(Cipher::des),{64,64,0}},
    {u"DESX",Kind::cipher,Type::block,unsigned(Cipher::desx),{192,192,0}},
    {u"RC2",Kind::cipher,Type::block,unsigned(Cipher::rc2),{16,128,8}},
    {u"RC4",Kind::cipher,Type::stream,0,{8,512,8}},
    {u"MD2",Kind::hash,Type::hash,0x8001}, {u"MD4",Kind::hash,Type::hash,0x8002}, {u"MD5",Kind::hash,Type::hash,0x8003},
    {u"SHA1",Kind::hash,Type::hash,0x8004}, {u"SHA256",Kind::hash,Type::hash,0x800c}, {u"SHA384",Kind::hash,Type::hash,0x800d},
    {u"SHA512",Kind::hash,Type::hash,0x800e}, {u"AES-CMAC",Kind::hash,Type::cmac,0,{128,256,64}},
    {u"RSA",Kind::encryption,Type::rsa,0,{512,16384,64}}, {u"RSA_SIGN",Kind::signature,Type::rsa,0,{512,16384,64}},
    {u"DH",Kind::agreement,Type::dh,0,{512,4096,64}}, {u"DSA",Kind::signature,Type::dsa,0,{512,3072,64}},
    {u"ECDH_P256",Kind::agreement,Type::ecdh,256,{256,256,0}}, {u"ECDH_P384",Kind::agreement,Type::ecdh,384,{384,384,0}},
    {u"ECDH_P521",Kind::agreement,Type::ecdh,521,{521,521,0}}, {u"ECDH",Kind::agreement,Type::ecdh,0,{256,521,0}},
    {u"ECDSA_P256",Kind::signature,Type::ecdsa,256,{256,256,0}}, {u"ECDSA_P384",Kind::signature,Type::ecdsa,384,{384,384,0}},
    {u"ECDSA_P521",Kind::signature,Type::ecdsa,521,{521,521,0}}, {u"ECDSA",Kind::signature,Type::ecdsa,0,{256,521,0}},
    {u"RNG",Kind::random,Type::random}, {u"FIPS186DSARNG",Kind::random,Type::random},
    {u"PBKDF2",Kind::derivation,Type::pbkdf2,0,{0,16384,8}}, {u"HKDF",Kind::derivation,Type::hkdf,0,{0,16384,8}},
    {u"SP800_108_CTR_HMAC",Kind::derivation,Type::counter_kdf,0,{0,16384,8}},
    {u"CAPI_KDF",Kind::derivation,Type::capi_kdf,0,{0,16384,8}},
};
const Info* find_info(Name name) {
    for (const auto& info : known) if (service::same(info.name,name)) return &info;
    return nullptr;
}
// A hash function a caller names for a padding or a derivation.
Hash named_hash(Context& x, Va name) {
    const auto* info = find_info(x.c.wide(name));
    if (!info || info->type != Type::hash) throw Status{unsupported};
    return Hash(info->id);
}

constexpr Name cbc = u"ChainingModeCBC", ecb = u"ChainingModeECB", cfb = u"ChainingModeCFB", ccm = u"ChainingModeCCM",
    gcm = u"ChainingModeGCM", no_chain = u"ChainingModeN/A";

struct Algorithm {
    const Info* info{};
    bool hmac{}, reusable{}, fixed{};
    Name chain = cbc;
    unsigned feedback = 1, effective{}, curve{};
};
// RFC 4493 over the CBC chain of the block cipher.
struct Cmac {
    std::shared_ptr<BlockCipher> cipher;
    Bytes chain = Bytes(16), pending;
    void update(View data) {
        for (const auto byte : data) {
            if (pending.size() == 16) step();
            pending.push_back(byte);
        }
    }
    void step() {
        run_chain(*cipher,Chain::cbc,true,chain,pending,1);
        pending.clear();
    }
    Bytes finish() {
        Bytes sub(16);
        cipher->run(true,sub.data(),sub.data(),16);
        const bool full = pending.size() == 16;
        for (int i = full ? 1 : 2; i--;) {
            const bool top = sub[0] & 0x80;
            for (int k = 0; k < 16; ++k) sub[k] = std::uint8_t(sub[k] << 1 | (k < 15 ? sub[k+1] >> 7 : 0));
            if (top) sub[15] ^= 0x87;
        }
        if (!full) { pending.push_back(0x80); pending.resize(16); }
        for (int k = 0; k < 16; ++k) pending[k] ^= sub[k];
        step();
        return chain;
    }
};
struct Hasher {
    Algorithm algorithm;
    std::variant<Digest,Cmac> original, state;
    bool finished{};
    std::mutex mutex;
    void update(View data) { std::visit([&](auto& s) { s.update(data); },state); }
    Bytes finish() {
        auto value = std::visit([](auto& s) { return s.finish(); },state);
        if (algorithm.reusable) state = original;
        else finished = true;
        return value;
    }
    unsigned size() const { return algorithm.info->type == Type::cmac ? 16 : hash_size(Hash(algorithm.info->id)); }
};
// GCM and CCM between the calls of one chained operation.
struct Chained { Bytes mac, counter, rest; std::uint64_t aad{}, data{}; };
struct Key {
    Algorithm algorithm;
    bool ready = true;
    unsigned bits{};
    std::mutex mutex;
    // Symmetric keys.
    Bytes secret, iv;
    std::shared_ptr<BlockCipher> cipher;
    std::unique_ptr<Rc4> stream;
    std::map<Va,Chained> chained;
    // Key pairs.
    RsaKey rsa;
    EcKey ec;
    DhKey dh;
    DsaKey dsa;
    // HKDF.
    Hash hash = Hash::none;
    bool extracted{};
    ~Key() { wipe(secret); wipe(ec.d); }
    bool is_private() const {
        switch (algorithm.info->type) {
        case Type::rsa: return rsa.is_private();
        case Type::dh: return !dh.x.zero();
        case Type::dsa: return !dsa.x.zero();
        default: return !ec.d.empty();
        }
    }
};
struct Secret { Bytes value; ~Secret() { wipe(value); } };

struct State {
    std::mutex mutex;
    std::map<Va,std::variant<std::shared_ptr<Algorithm>,std::shared_ptr<Hasher>,std::shared_ptr<Key>,std::shared_ptr<Secret>>> objects;
    Va next = 0x20000000;

    template <class T> Va add(std::shared_ptr<T> object) {
        std::lock_guard lock(mutex);
        next += 16;
        objects.emplace(next,std::move(object));
        return next;
    }
    template <class T> std::shared_ptr<T> find(Va handle) {
        std::lock_guard lock(mutex);
        const auto it = objects.find(handle);
        if (it == objects.end()) return nullptr;
        const auto* held = std::get_if<std::shared_ptr<T>>(&it->second);
        return held ? *held : nullptr;
    }
    template <class T> bool remove(Va handle) {
        std::shared_ptr<T> object; // destroyed outside the lock
        std::lock_guard lock(mutex);
        const auto it = objects.find(handle);
        if (it == objects.end() || !std::holds_alternative<std::shared_ptr<T>>(it->second)) return false;
        object = std::get<std::shared_ptr<T>>(it->second);
        objects.erase(it);
        return true;
    }
};
State& objects(Context& x) { return *CoreOps::with_state<State>(x,"cng",[](State& s) { return &s; }); }

// The pseudo handles BCRYPT_xxx_ALG_HANDLE: 0x10*index+1.
struct Pseudo { Name name; bool hmac; Name chain; };
constexpr Pseudo pseudo[]{
    {u"MD2",false,{}}, {u"MD4",false,{}}, {u"MD5",false,{}}, {u"SHA1",false,{}}, {u"SHA256",false,{}}, {u"SHA384",false,{}},
    {u"SHA512",false,{}}, {u"RC4",false,{}}, {u"RNG",false,{}}, {u"MD5",true,{}}, {u"SHA1",true,{}}, {u"SHA256",true,{}},
    {u"SHA384",true,{}}, {u"SHA512",true,{}}, {u"RSA",false,{}}, {u"ECDSA",false,{}}, {u"AES-CMAC",false,{}}, {{},false,{}},
    {u"MD2",true,{}}, {u"MD4",true,{}}, {u"3DES",false,cbc}, {u"3DES",false,ecb}, {u"3DES",false,cfb},
    {u"3DES_112",false,cbc}, {u"3DES_112",false,ecb}, {u"3DES_112",false,cfb}, {u"AES",false,cbc}, {u"AES",false,ecb},
    {u"AES",false,cfb}, {u"AES",false,ccm}, {u"AES",false,gcm}, {u"DES",false,cbc}, {u"DES",false,ecb}, {u"DES",false,cfb},
    {u"DESX",false,cbc}, {u"DESX",false,ecb}, {u"DESX",false,cfb}, {u"RC2",false,cbc}, {u"RC2",false,ecb}, {u"RC2",false,cfb},
    {u"DH",false,{}}, {u"ECDH",false,{}}, {u"ECDH_P256",false,{}}, {u"ECDH_P384",false,{}}, {u"ECDH_P521",false,{}},
    {u"DSA",false,{}}, {u"ECDSA_P256",false,{}}, {u"ECDSA_P384",false,{}}, {u"ECDSA_P521",false,{}}, {u"RSA_SIGN",false,{}},
    {u"CAPI_KDF",false,{}}, {u"PBKDF2",false,{}}, {u"SP800_108_CTR_HMAC",false,{}}, {{},false,{}}, {{},false,{}}, {{},false,{}},
    {{},false,{}}, {u"HKDF",false,{}}
};
std::shared_ptr<Algorithm> algorithm(Context& x, Va handle) {
    if (auto found = objects(x).find<Algorithm>(handle)) return found;
    if ((handle & 15) != 1 || handle/16 >= std::size(pseudo) || pseudo[handle/16].name.empty()) return nullptr;
    const auto& entry = pseudo[handle/16];
    auto result = std::make_shared<Algorithm>();
    result->info = find_info(entry.name);
    result->hmac = entry.hmac;
    result->fixed = true;
    result->curve = result->info->id;
    if (!entry.chain.empty()) result->chain = entry.chain;
    return result;
}
std::shared_ptr<Key> key_of(Context& x, Va handle) {
    auto key = objects(x).find<Key>(handle);
    if (!key || !key->ready) throw Status{nt::invalid_handle};
    return key;
}
bool is_pair(const Key& key) { return key.algorithm.info->type >= Type::rsa && key.algorithm.info->type <= Type::ecdsa; }

Bytes input(Context& x, Va address, std::size_t size) {
    if (!address && size) throw Status{nt::invalid_parameter};
    if (size > (1u << 30)) throw Status{no_memory};
    Bytes data(size);
    if (size) x.m.read(address,data.data(),size);
    return data;
}
// The usual output triple: (buffer, its size, needed size*).
Dword output(Context& x, Va buffer, Dword size, Va needed, View value) {
    put(x,needed,Dword(value.size()));
    if (!buffer) return 0;
    if (size < value.size()) return too_small;
    if (!value.empty()) x.m.write(buffer,value.data(),value.size());
    return 0;
}
template <class Body> Va run(Context& x, Body body) {
    const auto last = x.c.error();
    Dword status{};
    try { status = Dword(body()); }
    catch (const Status& e) { status = e.value; }
    catch (const MemoryFault&) { status = nt::invalid_parameter; }
    catch (const std::bad_alloc&) { status = no_memory; }
    x.c.error(last);
    return status;
}
Bytes words(std::initializer_list<Dword> values) {
    Bytes out;
    for (const auto v : values) for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(v >> 8*i));
    return out;
}
Bytes text_bytes(Name text) { return service::encoded(text,true); }

// ---------------------------------------------------------------- providers
Va open_provider(Context& x) { // (algorithm**, name, implementation, flags)
    return run(x,[&]() -> Va {
        const auto flags = x.arg32(3);
        if (!x.arg(0) || !x.arg(1) || flags & ~0x29u) return nt::invalid_parameter; // PROV_DISPATCH, HMAC, HASH_REUSABLE
        if (x.arg(2) && x.c.wide(x.arg(2)) != u"Microsoft Primitive Provider") return missing;
        const auto* info = find_info(x.c.wide(x.arg(1)));
        if (!info) return missing;
        if (flags & 8 && info->type != Type::hash) return nt::invalid_parameter;
        auto object = std::make_shared<Algorithm>();
        object->info = info;
        object->hmac = flags & 8;
        object->reusable = flags & 0x20;
        object->curve = info->id;
        x.m.write(x.arg(0),objects(x).add(std::move(object)));
        return 0;
    });
}
Va close_provider(Context& x) {
    return run(x,[&]() -> Va {
        if (x.arg32(1)) return nt::invalid_parameter;
        return objects(x).remove<Algorithm>(x.arg(0)) ? 0 : nt::invalid_handle;
    });
}
void add_algorithms(std::vector<const Info*>& out, Dword operations) {
    for (const auto& info : known) {
        constexpr Dword bits[]{0,1,2,4,8,0x10,0x20,0x40};
        auto use = bits[unsigned(info.kind)];
        if (info.type == Type::rsa && info.kind == Kind::encryption) use |= 0x10;
        if (!operations || use & operations) out.push_back(&info);
    }
}
Va free_block(Context& x) { if (x.arg(0)) service::local_free(x,x.arg(0)); return 0; }
Va enum_algorithms(Context& x) { // (operations, count*, list**, flags)
    return run(x,[&]() -> Va {
        if (!x.arg(1) || !x.arg(2) || x.arg32(3) || x.arg32(0) & ~0x7fu) return nt::invalid_parameter;
        std::vector<const Info*> found;
        add_algorithms(found,x.arg32(0));
        service::Block block(found.size()*16); // BCRYPT_ALGORITHM_IDENTIFIER {name, class, flags}
        for (std::size_t i = 0; i < found.size(); ++i) {
            block.put(i*16+8,Dword(found[i]->kind));
            block.string(i*16,found[i]->name);
        }
        const auto base = block.local(x);
        if (!base) return no_memory;
        x.m.write(x.arg(2),base);
        x.m.write(x.arg(1),Dword(found.size()));
        return 0;
    });
}
Va enum_providers(Context& x) { // (algorithm, count*, list**, flags)
    return run(x,[&]() -> Va {
        if (!x.arg(0) || !x.arg(1) || !x.arg(2) || x.arg32(3)) return nt::invalid_parameter;
        if (!find_info(x.c.wide(x.arg(0)))) return missing;
        service::Block block(8);
        block.string(0,u"Microsoft Primitive Provider");
        const auto base = block.local(x);
        if (!base) return no_memory;
        x.m.write(x.arg(2),base);
        x.m.write(x.arg(1),Dword(1));
        return 0;
    });
}
Va fips_mode(Context& x) { // (enabled*)
    return run(x,[&]() -> Va {
        if (!x.arg(0)) return nt::invalid_parameter;
        x.m.write(x.arg(0),std::uint8_t(0));
        return 0;
    });
}
// The TLS cipher suites of the default configuration, in its order.
Va enum_context_functions(Context& x) { // (table, context, interface, size*, buffer**)
    return run(x,[&]() -> Va {
        if ((x.arg32(0) != 1 && x.arg32(0) != 2) || !x.arg(1) || !x.arg(2) || !x.arg(3) || !x.arg(4)) return nt::invalid_parameter;
        if (!service::same(x.c.wide(x.arg(1)),u"SSL") || (x.arg32(2) != 0x10002 && x.arg32(2) != 0x10003)) return missing;
        constexpr Name suites[]{
            u"TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384",u"TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256",
            u"TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384",u"TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256",
            u"TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA384",u"TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256",
            u"TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384",u"TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256",
            u"TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA",u"TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA",
            u"TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA",u"TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA",
            u"TLS_RSA_WITH_AES_256_GCM_SHA384",u"TLS_RSA_WITH_AES_128_GCM_SHA256",
            u"TLS_RSA_WITH_AES_256_CBC_SHA",u"TLS_RSA_WITH_AES_128_CBC_SHA"
        };
        service::Block block(16); // CRYPT_CONTEXT_FUNCTIONS {count, names**}
        block.put(0,Dword(std::size(suites)));
        const auto list = block.reserve(std::size(suites)*8);
        block.link(8,list);
        for (std::size_t i = 0; i < std::size(suites); ++i) block.string(list+i*8,suites[i]);
        const auto base = block.local(x);
        if (!base) return no_memory;
        x.m.write(x.arg(4),base);
        x.m.write(x.arg(3),Dword(block.size()));
        return 0;
    });
}
void fill_random(Memory& memory, Va address, Va size) {
    if (size > ~address) throw Status{nt::invalid_parameter};
    memory.check_write(address,size);
    std::array<std::byte,4096> part;
    for (Va at = 0; at < size;) {
        const auto n = std::min<Va>(part.size(),size-at);
        host::random_bytes(std::span(part).first(n));
        memory.write(address+at,part.data(),n);
        at += n;
    }
}
Va process_random(Context& x) { // ProcessPrng(buffer, SIZE_T size)
    if (!x.arg(1)) return 1;
    if (!run(x,[&]() -> Va {
        if (!x.arg(0)) return nt::invalid_parameter;
        fill_random(x.m,x.arg(0),x.arg(1));
        return 0;
    })) return 1;
    return x.fail(87);
}
Va random_bytes(Context& x) { // (algorithm, buffer, size, flags)
    return run(x,[&]() -> Va {
        const auto flags = x.arg32(3);
        const auto provider = x.arg(0) ? algorithm(x,x.arg(0)) : nullptr;
        if (x.arg(0) ? !provider || provider->info->type != Type::random : false) return nt::invalid_handle;
        if (flags & ~3u || (!x.arg(0) && !(flags & 2)) || !x.arg(1)) return x.arg(0) || flags & 2 ? nt::invalid_parameter : nt::invalid_handle;
        fill_random(x.m,x.arg(1),x.arg32(2));
        return 0;
    });
}

// ---------------------------------------------------------------- properties
Bytes chain_text(Name chain) {
    auto bytes = text_bytes(chain);
    bytes.resize(64);
    return bytes;
}
Bytes dh_parameters(const DhKey& key) {
    return joined({words({12+2*key.size,0x4d504844,key.size}),key.p.bytes(key.size),key.g.bytes(key.size)});
}
Bytes property(Context& x, const Algorithm& a, Hasher* hash, Key* key, Name name) {
    const auto& info = *a.info;
    const auto type = info.type;
    const bool block = type == Type::block, hashing = type == Type::hash || type == Type::cmac;
    if (name == u"AlgorithmName") return text_bytes(info.name);
    if (name == u"PrimitiveType") return words({Dword(info.kind)});
    if ((name == u"ObjectLength" && info.kind != Kind::random) || (name == u"KeyObjectLength" && info.kind == Kind::cipher)) return words({hashing || info.kind == Kind::cipher ? 1024u : 512u});
    if (name == u"HashDigestLength" && hashing) return words({type == Type::cmac ? 16 : hash_size(Hash(info.id))});
    if (name == u"HashBlockLength" && hashing) return words({type == Type::cmac ? 16 : hash_block_size(Hash(info.id))});
    if (name == u"BlockLength") {
        if (block) return words({block_size(Cipher(info.id))});
        if (type == Type::stream) return words({1});
        if (type == Type::rsa && key) return words({key->rsa.size()});
    }
    if (name == u"BlockSizeList" && block) return words({block_size(Cipher(info.id))});
    if (name == u"ChainingMode" && (block || type == Type::stream)) return chain_text(block ? a.chain : no_chain);
    if (name == u"MessageBlockLength" && block) return words({a.chain == cfb ? a.feedback : block_size(Cipher(info.id))});
    if (name == u"EffectiveKeyLength" && block) return words({a.effective ? a.effective : key ? key->bits : info.lengths.maximum});
    if (name == u"KeyLengths" && !key && info.kind != Kind::random && type != Type::hash)
        return words({info.lengths.minimum,info.lengths.maximum,info.lengths.step});
    if ((name == u"KeyLength" || name == u"KeyStrength") && key) return words({key->bits});
    if (name == u"AuthTagLength" && block && !key) {
        if (a.chain == gcm) return words({12,16,1});
        if (a.chain == ccm) return words({4,16,2});
    }
    if (name == u"PaddingSchemes" && type == Type::rsa) return words({info.kind == Kind::signature ? 0xbu : 0xfu});
    if (name == u"SignatureLength" && key) {
        if (type == Type::rsa) return words({key->rsa.size()});
        if (type == Type::dsa) return words({2*key->dsa.group});
        if (type == Type::ecdsa) return words({2*ec_size(key->bits)});
    }
    if (name == u"ECCCurveName" && (type == Type::ecdh || type == Type::ecdsa)) {
        const auto bits = key ? key->bits : a.curve;
        if (bits) return text_bytes(bits == 256 ? u"secp256r1" : bits == 384 ? u"secp384r1" : u"secp521r1");
    }
    if (name == u"DHParameters" && type == Type::dh && key) return dh_parameters(key->dh);
    if (name == u"IV" && block && key) return key->iv;
    if (name == u"IsKeyedHash" && hashing) return {std::uint8_t(a.hmac || type == Type::cmac),0,0,0};
    if (name == u"IsReusableHash" && hashing) return {std::uint8_t(a.reusable),0,0,0};
    static_cast<void>(x);
    static_cast<void>(hash);
    throw Status{unsupported};
}
Va get_property(Context& x) { // (object, name, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const auto handle = x.arg(0);
        const auto provider = algorithm(x,handle);
        const auto hash = provider ? nullptr : objects(x).find<Hasher>(handle);
        const auto key = provider || hash ? nullptr : objects(x).find<Key>(handle);
        if (!provider && !hash && !key) return nt::invalid_handle;
        if (!x.arg(1) || !x.arg(4) || x.arg32(5)) return nt::invalid_parameter;
        const auto name = x.c.wide(x.arg(1));
        if (name == u"ProviderHandle") return unsupported;
        if (key && !key->ready && name != u"KeyStrength" && name != u"KeyLength") return nt::invalid_handle;
        const auto& a = provider ? *provider : hash ? hash->algorithm : key->algorithm;
        return output(x,x.arg(2),x.arg32(3),x.arg(4),property(x,a,hash.get(),key.get(),name));
    });
}
unsigned curve_bits(Name name) {
    if (service::same(name,u"secp256r1") || service::same(name,u"nistP256")) return 256;
    if (service::same(name,u"secp384r1") || service::same(name,u"nistP384")) return 384;
    if (service::same(name,u"secp521r1") || service::same(name,u"nistP521")) return 521;
    throw Status{unsupported};
}
bool allowed(const Info& info, unsigned bits) {
    const auto [low,high,step] = info.lengths;
    return bits >= low && bits <= high && (!step || !((bits-low)%step));
}
Va set_property(Context& x) { // (object, name, input, size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        const auto key = provider ? nullptr : objects(x).find<Key>(x.arg(0));
        if (!provider && !key) return nt::invalid_handle;
        if (!x.arg(1) || x.arg32(4)) return nt::invalid_parameter;
        const auto name = x.c.wide(x.arg(1));
        auto& a = provider ? *provider : key->algorithm;
        const auto type = a.info->type;
        if (a.fixed && provider) return nt::denied;
        const auto dword = [&] {
            if (x.arg32(3) < 4 || !x.arg(2)) throw Status{nt::invalid_parameter};
            return x.m.read<Dword>(x.arg(2));
        };
        const auto lock = key ? std::unique_lock(key->mutex) : std::unique_lock<std::mutex>();
        if (name == u"ChainingMode" && type == Type::block) {
            if (!x.arg(2)) return nt::invalid_parameter;
            const auto wanted = x.c.wide(x.arg(2),64);
            for (const auto mode : {cbc,ecb,cfb,ccm,gcm})
                if (mode == wanted) {
                    if ((mode == ccm || mode == gcm) && Cipher(a.info->id) != Cipher::aes) return unsupported;
                    a.chain = mode;
                    return 0;
                }
            return unsupported;
        }
        if (name == u"ChainingMode" && type == Type::stream && x.arg(2)) return x.c.wide(x.arg(2),64) == no_chain ? 0 : unsupported;
        if (name == u"MessageBlockLength" && type == Type::block) {
            const auto value = dword();
            if (value != 1 && value != block_size(Cipher(a.info->id))) return unsupported;
            a.feedback = value;
            return 0;
        }
        if (name == u"EffectiveKeyLength" && type == Type::block && Cipher(a.info->id) == Cipher::rc2) {
            const auto value = dword();
            if (value < 16 || value > 1024) return nt::invalid_parameter;
            a.effective = value;
            if (key) key->cipher = std::make_shared<BlockCipher>(Cipher::rc2,key->secret,value);
            return 0;
        }
        if (name == u"IV" && key && type == Type::block) {
            if (x.arg32(3) != key->iv.size()) return nt::invalid_parameter;
            key->iv = input(x,x.arg(2),x.arg32(3));
            return 0;
        }
        if (name == u"KeyLength" && key) {
            const auto value = dword();
            if (key->ready) return value == key->bits ? 0 : nt::invalid_handle;
            if (!allowed(*a.info,value)) return nt::invalid_parameter;
            key->bits = value;
            return 0;
        }
        if (name == u"ECCCurveName" && (type == Type::ecdh || type == Type::ecdsa) && (provider || !key->ready)) {
            if (!x.arg(2)) return nt::invalid_parameter;
            a.curve = curve_bits(x.c.wide(x.arg(2)));
            if (key) key->bits = a.curve;
            return 0;
        }
        if (name == u"DHParameters" && type == Type::dh && key) {
            if (key->ready) return nt::invalid_handle;
            const auto data = input(x,x.arg(2),x.arg32(3));
            if (data.size() < 12) return nt::invalid_parameter;
            const auto size = x.m.read<Dword>(x.arg(2)+8);
            if (x.m.read<Dword>(x.arg(2)+4) != 0x4d504844 || size*8 != key->bits || data.size() < 12+2*size) return nt::invalid_parameter;
            key->dh.p = Number::from(View(data).subspan(12,size));
            key->dh.g = Number::from(View(data).subspan(12+size,size));
            return key->dh.p.odd() ? 0 : nt::invalid_parameter;
        }
        if (type == Type::hkdf && key) {
            if (name == u"HkdfHashAlgorithm") { key->hash = named_hash(x,x.arg(2)); return 0; }
            const bool extract = name == u"HkdfSaltAndFinalize";
            if (extract || name == u"HkdfPrkAndFinalize") {
                if (key->hash == Hash::none) return nt::invalid_parameter;
                if (extract) key->secret = hmac_of(key->hash,input(x,x.arg(2),x.arg32(3)),{key->secret});
                key->extracted = true;
                return 0;
            }
        }
        return unsupported;
    });
}

// ---------------------------------------------------------------- hashes
std::shared_ptr<Hasher> make_hash(const Algorithm& a, View secret) {
    const auto make = [&]() -> std::variant<Digest,Cmac> {
        if (a.info->type == Type::cmac) {
            Cmac mac{std::make_shared<BlockCipher>(Cipher::aes,secret),Bytes(16),{}};
            if (!mac.cipher->valid()) throw Status{nt::invalid_parameter};
            return mac;
        }
        if (a.info->type != Type::hash) throw Status{unsupported};
        return a.hmac ? Digest(Hash(a.info->id),secret) : Digest(Hash(a.info->id));
    }();
    return std::shared_ptr<Hasher>(new Hasher{a,make,make,false,{}});
}
Va create_hash(Context& x) { // (algorithm, hash*, object, object size, secret, secret size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (!x.arg(1) || x.arg32(6) & ~0x20u) return nt::invalid_parameter;
        const bool keyed = provider->hmac || provider->info->type == Type::cmac;
        if (!keyed && x.arg32(5)) return nt::invalid_parameter;
        if (x.arg(2) && x.arg32(3) < 512) return too_small;
        auto secret = input(x,x.arg(4),x.arg32(5));
        auto hash = make_hash(*provider,secret);
        wipe(secret);
        hash->algorithm.reusable |= bool(x.arg32(6));
        x.m.write(x.arg(1),objects(x).add(std::move(hash)));
        return 0;
    });
}
void hash_input(Context& x, Hasher& hash, Va address, Dword size, Dword chunk) {
    if (!address && size) throw Status{nt::invalid_parameter};
    const auto capacity = std::min(size,chunk);
    if (!capacity) return;
    auto part = std::make_unique_for_overwrite<std::uint8_t[]>(capacity);
    for (Dword at = 0; at < size;) {
        const auto n = std::min(capacity,size-at);
        x.m.read(address+at,part.get(),n);
        hash.update(View(part.get(),n));
        at += n;
    }
}
Va hash_data(Context& x) { // (hash, input, size, flags)
    return run(x,[&]() -> Va {
        const auto hash = objects(x).find<Hasher>(x.arg(0));
        if (!hash) return nt::invalid_handle;
        std::lock_guard lock(hash->mutex);
        if (hash->finished) return nt::invalid_handle;
        if (x.arg32(3)) return nt::invalid_parameter;
        // Keep the update boundary if a later guest read faults.
        hash_input(x,*hash,x.arg(1),x.arg32(2),1u << 20);
        return 0;
    });
}
Va finish_hash(Context& x) { // (hash, output, size, flags)
    return run(x,[&]() -> Va {
        const auto hash = objects(x).find<Hasher>(x.arg(0));
        if (!hash) return nt::invalid_handle;
        std::lock_guard lock(hash->mutex);
        if (hash->finished) return nt::invalid_handle;
        if (x.arg32(3) || !x.arg(1) || x.arg32(2) != hash->size()) return nt::invalid_parameter;
        x.m.check_write(x.arg(1),hash->size());
        const auto value = hash->finish();
        x.m.write(x.arg(1),value.data(),value.size());
        return 0;
    });
}
Va destroy_hash(Context& x) {
    return run(x,[&]() -> Va { return objects(x).remove<Hasher>(x.arg(0)) ? 0 : nt::invalid_parameter; });
}
Va duplicate_hash(Context& x) { // (hash, copy*, object, size, flags)
    return run(x,[&]() -> Va {
        const auto hash = objects(x).find<Hasher>(x.arg(0));
        if (!hash) return nt::invalid_handle;
        if (!x.arg(1) || x.arg32(4)) return nt::invalid_parameter;
        std::lock_guard lock(hash->mutex);
        std::shared_ptr<Hasher> copy(new Hasher{hash->algorithm,hash->original,hash->state,hash->finished,{}});
        x.m.write(x.arg(1),objects(x).add(std::move(copy)));
        return 0;
    });
}
Va hash_once(Context& x) { // (algorithm, secret, size, input, size, output, size)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (!x.arg(5)) return nt::invalid_parameter;
        auto secret = input(x,x.arg(1),x.arg32(2));
        const auto hash = make_hash(*provider,secret);
        wipe(secret);
        if (x.arg32(6) != hash->size()) return nt::invalid_parameter;
        if (!x.arg(3) && x.arg32(4)) return nt::invalid_parameter;
        if (x.arg32(4) > (1u << 30)) return no_memory;
        hash_input(x,*hash,x.arg(3),x.arg32(4),65536);
        const auto value = hash->finish();
        x.m.write(x.arg(5),value.data(),value.size());
        return 0;
    });
}

// ---------------------------------------------------------------- symmetric keys
std::shared_ptr<Key> make_symmetric(const Algorithm& a, Bytes secret) {
    const auto& info = *a.info;
    if (info.kind != Kind::cipher && info.kind != Kind::derivation) throw Status{unsupported};
    // A longer secret supplies its first bytes.
    if (info.kind == Kind::cipher && secret.size()*8 > info.lengths.maximum) secret.resize(info.lengths.maximum/8);
    if (!allowed(info,unsigned(secret.size()*8))) throw Status{nt::invalid_parameter};
    auto key = std::make_shared<Key>();
    key->algorithm = a;
    key->algorithm.fixed = false;
    key->bits = unsigned(secret.size()*8);
    key->secret = std::move(secret);
    if (info.type == Type::block) {
        key->cipher = std::make_shared<BlockCipher>(Cipher(info.id),key->secret,a.effective);
        if (!key->cipher->valid()) throw Status{nt::invalid_parameter};
        key->iv.resize(key->cipher->block());
    } else if (info.type == Type::stream) key->stream = std::make_unique<Rc4>(key->secret);
    return key;
}
Va generate_symmetric(Context& x) { // (algorithm, key*, object, object size, secret, secret size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (!x.arg(1) || x.arg32(6)) return nt::invalid_parameter;
        if (x.arg(2) && x.arg32(3) < 512) return too_small;
        x.m.write(x.arg(1),objects(x).add(make_symmetric(*provider,input(x,x.arg(4),x.arg32(5)))));
        return 0;
    });
}
Va duplicate_key(Context& x) { // (key, copy*, object, size, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0));
        if (!x.arg(1) || x.arg32(4)) return nt::invalid_parameter;
        std::lock_guard lock(key->mutex);
        auto copy = std::make_shared<Key>();
        copy->algorithm = key->algorithm;
        copy->bits = key->bits;
        copy->secret = key->secret;
        copy->iv = key->iv;
        copy->cipher = key->cipher;
        if (key->stream) copy->stream = std::make_unique<Rc4>(*key->stream);
        copy->rsa = key->rsa;
        copy->ec = key->ec;
        copy->dh = key->dh;
        copy->dsa = key->dsa;
        copy->hash = key->hash;
        copy->extracted = key->extracted;
        x.m.write(x.arg(1),objects(x).add(std::move(copy)));
        return 0;
    });
}
Va destroy_key(Context& x) {
    return run(x,[&]() -> Va { return objects(x).remove<Key>(x.arg(0)) ? 0 : nt::invalid_handle; });
}

// The product in GF(2^128) that GCM uses, four bits at a time.
class Ghash {
public:
    explicit Ghash(View h) {
        std::uint64_t high = 0, low = 0;
        for (int i = 0; i < 8; ++i) { high = high << 8 | h[i]; low = low << 8 | h[8+i]; }
        table_[8] = {high,low};
        for (int i = 4; i; i /= 2) {
            const std::uint64_t carry = (low & 1)*0xe100000000000000ull;
            low = low >> 1 | high << 63;
            high = high >> 1 ^ carry;
            table_[i] = {high,low};
        }
        for (int i = 2; i < 16; i *= 2)
            for (int j = 1; j < i; ++j) table_[i+j] = {table_[i].first^table_[j].first,table_[i].second^table_[j].second};
    }
    void update(Bytes& y, View data) const { // the last block is padded with zeros
        for (std::size_t at = 0; at < data.size(); at += 16) {
            for (std::size_t i = 0; i < 16 && at+i < data.size(); ++i) y[i] ^= data[at+i];
            std::uint64_t high = 0, low = 0;
            for (int i = 31; i >= 0; --i) {
                const unsigned nibble = i & 1 ? y[i/2] & 15 : y[i/2] >> 4;
                if (i != 31) {
                    const auto out = low & 15;
                    low = low >> 4 | high << 60;
                    high = high >> 4 ^ reduction_[out] << 48;
                }
                high ^= table_[nibble].first;
                low ^= table_[nibble].second;
            }
            for (int i = 0; i < 8; ++i) { y[i] = std::uint8_t(high >> (56-8*i)); y[8+i] = std::uint8_t(low >> (56-8*i)); }
        }
    }
private:
    static constexpr std::uint64_t reduction_[16]{0,0x1c20,0x3840,0x2460,0x7080,0x6ca0,0x48c0,0x54e0,
                                                  0xe100,0xfd20,0xd940,0xc560,0x9180,0x8da0,0xa9c0,0xb5e0};
    std::pair<std::uint64_t,std::uint64_t> table_[16]{};
};
void increment(Bytes& counter, unsigned bytes) {
    for (unsigned i = 16; i-- > 16-bytes;) if (++counter[i]) break;
}
void counter_mode(const BlockCipher& cipher, Bytes& counter, unsigned width, std::span<std::uint8_t> data) {
    Bytes stream(std::min<std::size_t>((data.size()+15)/16*16,4096));
    for (std::size_t at = 0; at < data.size();) {
        const auto n = std::min(stream.size(),data.size()-at);
        for (std::size_t i = 0; i < (n+15)/16*16; i += 16) {
            std::copy(counter.begin(),counter.end(),stream.begin()+std::ptrdiff_t(i));
            increment(counter,width);
        }
        cipher.run(true,stream.data(),stream.data(),(n+15)/16*16);
        for (std::size_t i = 0; i < n; ++i) data[at+i] ^= stream[i];
        at += n;
    }
}
// BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO: one call, or a part of a chain
// whose state belongs to the caller's MAC context buffer.
Dword authenticated(Context& x, Key& key, bool encrypt, Va info, Bytes& data) {
    if (!info) return nt::invalid_parameter;
    auto& m = x.m;
    if (m.read<Dword>(info) != 88 || m.read<Dword>(info+4) != 1) return nt::invalid_parameter;
    const auto nonce = input(x,m.read<Va>(info+8),m.read<Dword>(info+16));
    const auto aad = input(x,m.read<Va>(info+24),m.read<Dword>(info+32));
    const auto tag_address = m.read<Va>(info+40), mac = m.read<Va>(info+56);
    const auto tag_size = m.read<Dword>(info+48), flags = m.read<Dword>(info+80);
    const bool chaining = flags & 1, more = chaining && flags & 2, galois = key.algorithm.chain == gcm;
    if (flags & ~3u || (chaining && (!mac || m.read<Dword>(info+64) < 16))) return nt::invalid_parameter;
    if (!more && (!tag_address || tag_size > 16 || tag_size < (galois ? 12u : 4u) || (!galois && tag_size & 1))) return nt::invalid_parameter;
    if (galois ? nonce.size() != 12 : nonce.size() < 7 || nonce.size() > 13) return nt::invalid_parameter;
    const auto& cipher = *key.cipher;

    Bytes tag(16), first(16);
    if (galois) {
        Bytes h(16);
        cipher.run(true,h.data(),h.data(),16);
        const Ghash hash(h);
        std::copy(nonce.begin(),nonce.end(),first.begin());
        first[15] = 1;
        Chained state{Bytes(16),first,{},0,0};
        increment(state.counter,4);
        if (chaining) if (const auto it = key.chained.find(mac); it != key.chained.end()) state = it->second;
        hash.update(state.mac,aad);
        state.aad += aad.size();
        if (more && data.size()%16) return bad_size;
        if (encrypt) counter_mode(cipher,state.counter,4,data);
        hash.update(state.mac,data);
        if (!encrypt) counter_mode(cipher,state.counter,4,data);
        state.data += data.size();
        if (more) { key.chained[mac] = state; return 0; }
        if (chaining) key.chained.erase(mac);
        Bytes lengths(16);
        for (int i = 0; i < 8; ++i) {
            lengths[7-i] = std::uint8_t(state.aad*8 >> 8*i);
            lengths[15-i] = std::uint8_t(state.data*8 >> 8*i);
        }
        hash.update(state.mac,lengths);
        cipher.run(true,first.data(),first.data(),16);
        for (int i = 0; i < 16; ++i) tag[i] = state.mac[i]^first[i];
    } else {
        if (chaining) return unsupported; // the length of the whole message comes first in CCM
        const unsigned width = 15-unsigned(nonce.size());
        if (width < 8 && data.size() >> 8*width) return nt::invalid_parameter;
        first[0] = std::uint8_t(width-1);
        std::copy(nonce.begin(),nonce.end(),first.begin()+1);
        auto counter = first;
        increment(counter,width);
        if (!encrypt) counter_mode(cipher,counter,width,data);
        auto start = first;
        start[0] = std::uint8_t((aad.empty() ? 0 : 0x40)|(tag_size-2)/2 << 3|(width-1));
        for (unsigned i = 0; i < width && i < 8; ++i) start[15-i] = std::uint8_t(data.size() >> 8*i);
        Bytes text = start;
        if (!aad.empty()) {
            if (aad.size() >= 0xff00) for (const unsigned b : {0xffu,0xfeu,unsigned(aad.size() >> 24) & 255,unsigned(aad.size() >> 16) & 255}) text.push_back(std::uint8_t(b));
            text.push_back(std::uint8_t(aad.size() >> 8));
            text.push_back(std::uint8_t(aad.size()));
            text.insert(text.end(),aad.begin(),aad.end());
            text.resize((text.size()+15)/16*16);
        }
        text.insert(text.end(),data.begin(),data.end());
        text.resize((text.size()+15)/16*16);
        run_chain(cipher,Chain::cbc,true,tag,text,1);
        wipe(text);
        if (encrypt) counter_mode(cipher,counter,width,data);
        cipher.run(true,first.data(),first.data(),16);
        for (int i = 0; i < 16; ++i) tag[i] ^= first[i];
    }
    if (encrypt) { m.write(tag_address,tag.data(),tag_size); return 0; }
    const auto expected = input(x,tag_address,tag_size);
    std::uint8_t difference = 0;
    for (Dword i = 0; i < tag_size; ++i) difference |= expected[i]^tag[i];
    return difference ? bad_tag : 0;
}
struct OaepInfo { Hash hash; Bytes label; };
OaepInfo oaep_info(Context& x, Va info) { // {algorithm name, label, label size}
    if (!info) throw Status{nt::invalid_parameter};
    const auto name = x.m.read<Va>(info);
    return {name ? named_hash(x,name) : Hash::sha1,input(x,x.m.read<Va>(info+8),x.m.read<Dword>(info+16))};
}
Dword rsa_crypt(Context& x, Key& key, bool encrypt) {
    const auto data = input(x,x.arg(1),x.arg32(2));
    const auto size = key.rsa.size(), room = x.arg32(7), flags = x.arg32(9);
    const auto info = x.arg(3), out = x.arg(6), needed = x.arg(8);
    if (flags != 1 && flags != 2 && flags != 4) return nt::invalid_parameter;
    if (encrypt) {
        put(x,needed,Dword(size));
        if (!out) return 0;
        if (room < size) return too_small;
        Bytes block;
        if (flags == 1) { if (data.size() == size && Number::from(data) < key.rsa.n) block = data; }
        else if (flags == 2) block = pad_encryption(data,size);
        else { const auto oaep = oaep_info(x,info); block = pad_oaep(data,oaep.label,oaep.hash,size); }
        if (block.empty()) return nt::invalid_parameter;
        return output(x,out,room,needed,rsa_public(key.rsa,block));
    }
    if (!key.rsa.is_private() || data.size() != size || Number::from(data) >= key.rsa.n) return nt::invalid_parameter;
    std::optional<OaepInfo> oaep;
    if (flags == 4) oaep = oaep_info(x,info);
    std::optional<Bytes> value = rsa_private(key.rsa,data);
    if (flags == 2) value = unpad_encryption(*value);
    if (flags == 4) value = unpad_oaep(*value,oaep->label,oaep->hash);
    if (!value) return nt::invalid_parameter;
    const auto status = output(x,out,room,needed,*value);
    wipe(*value);
    return status;
}
Va crypt(Context& x) { // (key, input, size, padding info, iv, iv size, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const bool encrypt = x.name == "BCryptEncrypt";
        const auto key = key_of(x,x.arg(0));
        std::lock_guard lock(key->mutex);
        const auto type = key->algorithm.info->type;
        if (!x.arg(8)) return nt::invalid_parameter;
        if (type == Type::rsa && key->algorithm.info->kind == Kind::encryption) return rsa_crypt(x,*key,encrypt);
        if (type != Type::block && type != Type::stream) return unsupported;
        const auto size = x.arg32(2), room = x.arg32(7), flags = x.arg32(9);
        const auto out = x.arg(6), needed = x.arg(8), iv_address = x.arg(4);
        if (flags & ~1u) return nt::invalid_parameter;
        const bool padding = flags;
        if (type == Type::stream) {
            x.m.write(needed,size);
            if (!out) return 0;
            if (room < size) return too_small;
            auto data = input(x,x.arg(1),size);
            key->stream->run(data);
            return output(x,out,room,needed,data);
        }
        const auto chain = key->algorithm.chain;
        const auto block = key->cipher->block();
        if (chain == gcm || chain == ccm) {
            if (padding) return room < (size/16+1)*16 ? too_small : nt::invalid_parameter;
            x.m.write(needed,size);
            if (!out && x.arg(1)) return 0; // with neither buffer, the call authenticates empty text
            if (out && room < size) return too_small;
            auto data = input(x,x.arg(1),size);
            const auto status = authenticated(x,*key,encrypt,x.arg(3),data);
            if (status) return status;
            return output(x,out,room,needed,data);
        }
        if (x.arg(3)) return nt::invalid_parameter;
        if (iv_address && (chain == ecb || x.arg32(5) != block)) { x.m.write(needed,size); return nt::invalid_parameter; }
        const auto unit = chain == cfb ? key->algorithm.feedback : block;
        const auto total = encrypt && padding ? (size/block+1)*block : size;
        if (encrypt ? !padding && size%unit : padding ? !size || size%block : size%unit) { x.m.write(needed,size); return bad_size; }
        x.m.write(needed,total);
        if (!out) return 0;
        // Only the last block tells the size of padded text.
        if (room < (encrypt || !padding ? total : total-block)) return too_small;
        auto data = input(x,x.arg(1),size);
        auto iv = iv_address ? input(x,iv_address,block) : key->iv;
        if (encrypt) data.resize(total,std::uint8_t(total-size));
        run_chain(*key->cipher,chain == ecb ? Chain::ecb : chain == cbc ? Chain::cbc : Chain::cfb,encrypt,iv,data,unit);
        if (!encrypt && padding) {
            const unsigned count = data.back();
            if (!count || count > block || std::any_of(data.end()-count,data.end(),[&](auto b) { return b != count; })) return failed;
            data.resize(data.size()-count);
        }
        const auto status = output(x,out,room,needed,data);
        if (status) return status;
        // A call without an initial value continues from the last one.
        if (iv_address) x.m.write(iv_address,iv.data(),block);
        if (chain != ecb) key->iv = iv;
        return 0;
    });
}
// RFC 3394 key wrapping with its default initial value.
Bytes wrap(const BlockCipher& cipher, View key) {
    Bytes a(8,0xa6), r(key.begin(),key.end());
    const auto n = r.size()/8;
    for (std::uint32_t t = 1, j = 0; j < 6; ++j)
        for (std::size_t i = 0; i < n; ++i, ++t) {
            auto b = joined({a,View(r).subspan(i*8,8)});
            cipher.run(true,b.data(),b.data(),16);
            std::copy_n(b.begin(),8,a.begin());
            std::copy_n(b.begin()+8,8,r.begin()+std::ptrdiff_t(i*8));
            for (int k = 0; k < 4; ++k) a[7-k] ^= std::uint8_t(t >> 8*k);
        }
    return joined({a,r});
}
std::optional<Bytes> unwrap(const BlockCipher& cipher, View data) {
    if (data.size() < 24 || data.size()%8) return std::nullopt;
    Bytes a(data.begin(),data.begin()+8), r(data.begin()+8,data.end());
    const auto n = r.size()/8;
    for (std::uint32_t t = std::uint32_t(6*n), j = 0; j < 6; ++j)
        for (std::size_t i = n; i--; --t) {
            for (int k = 0; k < 4; ++k) a[7-k] ^= std::uint8_t(t >> 8*k);
            auto b = joined({a,View(r).subspan(i*8,8)});
            cipher.run(false,b.data(),b.data(),16);
            std::copy_n(b.begin(),8,a.begin());
            std::copy_n(b.begin()+8,8,r.begin()+std::ptrdiff_t(i*8));
        }
    if (a != Bytes(8,0xa6)) return std::nullopt;
    return r;
}
constexpr Dword key_data_magic = 0x4d42444b; // "KDBM"
Va import_key(Context& x) { // (algorithm, wrapping key, type, key*, object, object size, input, size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (!x.arg(2) || !x.arg(3) || !x.arg(6)) return nt::invalid_parameter;
        const auto type = x.c.wide(x.arg(2));
        const auto data = input(x,x.arg(6),x.arg32(7));
        Bytes secret;
        if (type == u"KeyDataBlob" || type == u"OpaqueKeyBlob") {
            if (data.size() < 12) return nt::invalid_parameter;
            const auto size = x.m.read<Dword>(x.arg(6)+8);
            if (x.m.read<Dword>(x.arg(6)) != key_data_magic || x.m.read<Dword>(x.arg(6)+4) != 1 || size > data.size()-12) return nt::invalid_parameter;
            secret.assign(data.begin()+12,data.begin()+12+size);
        } else if (type == u"Rfc3565KeyWrapBlob") {
            const auto wrapping = key_of(x,x.arg(1));
            if (!wrapping->cipher || wrapping->cipher->block() != 16) return nt::invalid_parameter;
            auto value = unwrap(*wrapping->cipher,data);
            if (!value) return nt::invalid_parameter;
            secret = std::move(*value);
        } else return unsupported;
        x.m.write(x.arg(3),objects(x).add(make_symmetric(*provider,std::move(secret))));
        return 0;
    });
}

// ---------------------------------------------------------------- key pairs
constexpr Dword ec_magic(bool signing, unsigned bits, bool with_private) { // "ECKn" and "ECSn"
    const Dword digit = (bits == 256 ? 1 : bits == 384 ? 3 : 5)+with_private;
    return 0x30004345+(signing ? 0x530000 : 0x4b0000)+(digit << 24);
}
Va generate_pair(Context& x) { // (algorithm, key*, bits, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        const auto& info = *provider->info;
        if (!x.arg(1) || x.arg32(3)) return nt::invalid_parameter;
        if (info.type < Type::rsa || info.type > Type::ecdsa) return unsupported;
        auto bits = x.arg32(2);
        const bool curve = info.type == Type::ecdh || info.type == Type::ecdsa;
        if (curve && !bits) bits = provider->curve;
        if (curve ? provider->curve && bits != provider->curve : !allowed(info,bits)) return nt::invalid_parameter;
        auto key = std::make_shared<Key>();
        key->algorithm = *provider;
        key->algorithm.fixed = false;
        key->bits = bits;
        key->ready = false;
        x.m.write(x.arg(1),objects(x).add(std::move(key)));
        return 0;
    });
}
Va finalize_pair(Context& x) { // (key, flags)
    return run(x,[&]() -> Va {
        const auto key = objects(x).find<Key>(x.arg(0));
        if (!key) return nt::invalid_handle;
        std::lock_guard lock(key->mutex);
        if (key->ready) return nt::invalid_handle;
        if (x.arg32(1)) return nt::invalid_parameter;
        const auto bits = key->bits;
        switch (key->algorithm.info->type) {
        case Type::rsa: key->rsa = rsa_generate(bits); break;
        case Type::dsa: key->dsa = dsa_generate(bits,bits > 1024 ? 256 : 160); break;
        case Type::dh: {
            auto& dh = key->dh;
            dh.size = bits/8;
            if (dh.p.zero()) {
                if (bits <= 1024 || bits == 1536 || bits == 2048 || bits == 3072 || bits == 4096) {
                    dh.p = dh_prime(bits);
                    dh.g = 2;
                } else { // a subgroup of prime order in a random field
                    const auto group = dsa_generate(bits,256);
                    dh.p = group.p;
                    dh.g = group.g;
                }
            }
            dh.x = Number::random_below(dh.p-Number(2))+Number(1);
            dh.y = power(dh.g,dh.x,dh.p);
            break;
        }
        default:
            if (bits != 256 && bits != 384 && bits != 521) return nt::invalid_parameter;
            key->ec.bits = bits;
            if (!ec_generate(key->ec)) return failed;
        }
        key->ready = true;
        return 0;
    });
}
Bytes rsa_export(const RsaKey& key, Name type) {
    const bool full = type == u"RSAFULLPRIVATEBLOB", with_private = full || type == u"RSAPRIVATEBLOB";
    const auto e = key.e.bytes(), n = key.n.bytes();
    const auto p = Dword((key.p.bits()+7)/8), q = Dword((key.q.bits()+7)/8);
    auto out = joined({words({full ? 0x33415352u : with_private ? 0x32415352u : 0x31415352u,key.n.bits(),Dword(e.size()),Dword(n.size()),
                              with_private ? p : 0,with_private ? q : 0}),e,n});
    if (with_private) out = joined({out,key.p.bytes(p),key.q.bytes(q)});
    if (full) out = joined({out,key.dp.bytes(p),key.dq.bytes(q),key.inverse_q.bytes(p),key.d.bytes(n.size())});
    return out;
}
Va export_key(Context& x) { // (key, wrapping key, type, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0));
        if (!x.arg(2) || !x.arg(5) || x.arg32(6)) return nt::invalid_parameter;
        auto type = x.c.wide(x.arg(2));
        const auto send = [&](View value) { return output(x,x.arg(3),x.arg32(4),x.arg(5),value); };
        if (!is_pair(*key)) {
            if (type == u"Rfc3565KeyWrapBlob") {
                const auto wrapping = key_of(x,x.arg(1));
                if (!wrapping->cipher || wrapping->cipher->block() != 16) return nt::invalid_parameter;
                return send(wrap(*wrapping->cipher,key->secret));
            }
            if (type != u"KeyDataBlob" && type != u"OpaqueKeyBlob") return unsupported;
            return send(joined({words({key_data_magic,1,Dword(key->secret.size())}),key->secret}));
        }
        const auto kind = key->algorithm.info->type;
        const bool with_private = type.find(u"PRIVATE") != type.npos;
        if (type == u"PUBLICBLOB") type = kind == Type::rsa ? u"RSAPUBLICBLOB" : kind == Type::dh ? u"DHPUBLICBLOB" : kind == Type::dsa ? u"DSAPUBLICBLOB" : u"ECCPUBLICBLOB";
        if (type == u"PRIVATEBLOB") type = kind == Type::rsa ? u"RSAPRIVATEBLOB" : kind == Type::dh ? u"DHPRIVATEBLOB" : kind == Type::dsa ? u"DSAPRIVATEBLOB" : u"ECCPRIVATEBLOB";
        const auto check = [&] { if (with_private && !key->is_private()) throw Status{nt::invalid_parameter}; };
        if (kind == Type::rsa && (type == u"RSAPUBLICBLOB" || type == u"RSAPRIVATEBLOB" || type == u"RSAFULLPRIVATEBLOB")) { check(); return send(rsa_export(key->rsa,type)); }
        if (kind == Type::rsa && (type == u"CAPIPUBLICBLOB" || type == u"CAPIPRIVATEBLOB")) {
            check();
            return send(rsa_blob(key->rsa,with_private,key->algorithm.info->kind == Kind::signature ? rsa_sign_algorithm : rsa_exchange_algorithm));
        }
        if ((kind == Type::ecdh || kind == Type::ecdsa) && (type == u"ECCPUBLICBLOB" || type == u"ECCPRIVATEBLOB")) {
            check();
            const auto header = words({ec_magic(kind == Type::ecdsa,key->bits,with_private),ec_size(key->bits)});
            return send(joined({header,key->ec.x,key->ec.y,with_private ? View(key->ec.d) : View()}));
        }
        if (kind == Type::dh && (type == u"DHPUBLICBLOB" || type == u"DHPRIVATEBLOB")) {
            check();
            const auto n = key->dh.size;
            return send(joined({words({with_private ? 0x56504844u : 0x42504844u,n}),key->dh.p.bytes(n),key->dh.g.bytes(n),key->dh.y.bytes(n),
                                with_private ? key->dh.x.bytes(n) : Bytes{}}));
        }
        if (kind == Type::dsa && (type == u"DSAPUBLICBLOB" || type == u"DSAPRIVATEBLOB")) {
            check();
            const auto& dsa = key->dsa;
            const auto n = dsa.size;
            auto seed = dsa.count == ~0u ? Bytes(dsa.group,0xff) : dsa.seed;
            seed.resize(dsa.group);
            const Bytes count{std::uint8_t(dsa.count >> 24),std::uint8_t(dsa.count >> 16),std::uint8_t(dsa.count >> 8),std::uint8_t(dsa.count)};
            const auto header = dsa.group == 20 ?
                joined({words({with_private ? 0x56505344u : 0x42505344u,n}),count,seed,dsa.q.bytes(20)}) :
                joined({words({with_private ? 0x32565044u : 0x32425044u,n,1,1,dsa.group,dsa.group}),count,seed,dsa.q.bytes(dsa.group)});
            return send(joined({header,dsa.p.bytes(n),dsa.g.bytes(n),dsa.y.bytes(n),with_private ? dsa.x.bytes(dsa.group) : Bytes{}}));
        }
        if (kind == Type::dsa && dsa_blob(key->dsa,false).size() && (type == u"V2CAPIDSAPUBLICBLOB" || type == u"V2CAPIDSAPRIVATEBLOB")) {
            check();
            if (key->dsa.group != 20) return unsupported;
            return send(dsa_blob(key->dsa,with_private));
        }
        return unsupported;
    });
}
// Fixed-size big-endian fields of a blob.
struct Fields {
    View data;
    View take(std::size_t n) {
        if (n > data.size()) throw Status{nt::invalid_parameter};
        const auto part = data.first(n);
        data = data.subspan(n);
        return part;
    }
    Dword dword() { const auto b = take(4); return Dword(b[0]|b[1] << 8|b[2] << 16)|Dword(b[3]) << 24; }
    Number number(std::size_t n) { return Number::from(take(n)); }
    Bytes bytes(std::size_t n) { const auto b = take(n); return Bytes(b.begin(),b.end()); }
    void end() const { if (!data.empty()) throw Status{nt::invalid_parameter}; }
};
void import_rsa(Key& key, Fields in, bool capi) {
    if (capi) {
        auto value = rsa_from_blob(in.data);
        if (!value) throw Status{nt::invalid_parameter};
        key.rsa = std::move(*value);
    } else {
        const auto magic = in.dword(), bits = in.dword(), e = in.dword(), n = in.dword(), p = in.dword(), q = in.dword();
        if (magic < 0x31415352 || magic > 0x33415352 || (magic-0x31415352) & 0xffffff || !bits || bits > 16384 || n != (bits+7)/8)
            throw Status{nt::invalid_parameter};
        if (!e || e > n || in.data.size() < std::uint64_t(e)+n) throw Status{bad_data};
        key.rsa.e = in.number(e);
        key.rsa.n = in.number(n);
        if (magic != 0x31415352) {
            key.rsa.p = in.number(p);
            key.rsa.q = in.number(q);
            if (!key.rsa.complete()) throw Status{nt::invalid_parameter};
        }
        if (!key.rsa.n.odd() || !key.rsa.e.odd()) throw Status{nt::invalid_parameter};
    }
    key.bits = key.rsa.n.bits();
}
void import_ec(Key& key, Fields in, const Algorithm& a, bool with_private) {
    const auto magic = in.dword(), size = in.dword();
    unsigned bits = 0;
    for (const auto candidate : {256u,384u,521u})
        if (magic == ec_magic(a.info->type == Type::ecdsa,candidate,with_private)) bits = candidate;
    // A key of the provider's named curve: "ECDP" and "ECDV", "ECKP" and "ECKV".
    if (magic == ((a.info->type == Type::ecdsa ? 0x444345u : 0x4b4345u)|(with_private ? 0x56u : 0x50u) << 24)) bits = a.curve;
    if (!bits || (a.curve && bits != a.curve) || size != ec_size(bits)) throw Status{nt::invalid_parameter};
    key.ec.bits = key.bits = bits;
    key.ec.x = in.bytes(size);
    key.ec.y = in.bytes(size);
    if (with_private) key.ec.d = in.bytes(size);
    in.end();
    if (!ec_valid(key.ec)) throw Status{nt::invalid_parameter};
}
void import_dsa(Key& key, Fields in, Name type, bool with_private) {
    if (type.starts_with(u"V2CAPI")) {
        auto value = dsa_from_blob(in.data);
        if (!value) throw Status{nt::invalid_parameter};
        key.dsa = std::move(*value);
    } else {
        auto& dsa = key.dsa;
        const auto magic = in.dword(), size = in.dword();
        if (size < 64 || size > 384) throw Status{nt::invalid_parameter};
        dsa.size = size;
        dsa.group = 20;
        if (magic == (with_private ? 0x32565044u : 0x32425044u)) {
            in.take(8);
            if (const auto seed = in.dword(); (dsa.group = in.dword()) != seed || dsa.group > 32) throw Status{nt::invalid_parameter};
        } else if (magic != (with_private ? 0x56505344u : 0x42505344u)) throw Status{nt::invalid_parameter};
        const auto count = in.take(4);
        dsa.count = Dword(count[3]|count[2] << 8|count[1] << 16)|Dword(count[0]) << 24;
        dsa.seed = in.bytes(dsa.group);
        dsa.q = in.number(dsa.group);
        dsa.p = in.number(size);
        dsa.g = in.number(size);
        dsa.y = in.number(size);
        if (with_private) dsa.x = in.number(dsa.group);
        in.end();
        if (!dsa.p.odd() || !dsa.q.odd()) throw Status{nt::invalid_parameter};
    }
    key.bits = key.dsa.size*8;
}
Va import_pair(Context& x) { // (algorithm, wrapping key, type, key*, input, size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (!x.arg(2) || !x.arg(3) || !x.arg(4) || x.arg32(6) & ~8u) return nt::invalid_parameter;
        auto type = x.c.wide(x.arg(2));
        const auto data = input(x,x.arg(4),x.arg32(5));
        const auto kind = provider->info->type;
        auto key = std::make_shared<Key>();
        key->algorithm = *provider;
        key->algorithm.fixed = false;
        const Fields in{data};
        const auto starts = [&](Dword magic) { return data.size() >= 4 && Fields{data}.dword() == magic; };
        bool with_private = type.find(u"PRIVATE") != type.npos;
        const bool open = type == u"PUBLICBLOB" || type == u"PRIVATEBLOB";
        if (kind == Type::rsa && (open || type == u"RSAPUBLICBLOB" || type == u"RSAPRIVATEBLOB" || type == u"RSAFULLPRIVATEBLOB")) {
            if (with_private ? !starts(0x32415352) && !starts(0x33415352) : !starts(0x31415352)) return nt::invalid_parameter;
            import_rsa(*key,in,false);
        } else if (kind == Type::rsa && (type == u"CAPIPUBLICBLOB" || type == u"CAPIPRIVATEBLOB")) import_rsa(*key,in,true);
        else if ((kind == Type::ecdh || kind == Type::ecdsa) && (open || type == u"ECCPUBLICBLOB" || type == u"ECCPRIVATEBLOB"))
            import_ec(*key,in,*provider,with_private);
        else if (kind == Type::dsa && (open || type == u"DSAPUBLICBLOB" || type == u"DSAPRIVATEBLOB" || type.starts_with(u"V2CAPIDSA")))
            import_dsa(*key,in,type,with_private);
        else if (kind == Type::dh && (open || type == u"DHPUBLICBLOB" || type == u"DHPRIVATEBLOB")) {
            auto fields = in;
            auto& dh = key->dh;
            const auto magic = fields.dword();
            dh.size = fields.dword();
            if (magic != (with_private ? 0x56504844u : 0x42504844u) || dh.size < 64 || dh.size > 512) return nt::invalid_parameter;
            dh.p = fields.number(dh.size);
            dh.g = fields.number(dh.size);
            dh.y = fields.number(dh.size);
            if (with_private) dh.x = fields.number(dh.size);
            fields.end();
            if (!dh.p.odd()) return nt::invalid_parameter;
            key->bits = dh.size*8;
        } else return unsupported;
        x.m.write(x.arg(3),objects(x).add(std::move(key)));
        return 0;
    });
}

// ---------------------------------------------------------------- signatures
struct Padding { Hash hash = Hash::none; unsigned salt{}; };
Padding padding_info(Context& x, Va info, Dword flags, std::size_t size) {
    if (!info || (flags != 2 && flags != 8)) throw Status{nt::invalid_parameter};
    Padding result;
    const auto name = x.m.read<Va>(info);
    if (name) result.hash = named_hash(x,name);
    if (flags == 8 && !name) throw Status{nt::invalid_parameter};
    if (flags == 8) result.salt = x.m.read<Dword>(info+8);
    if (name && size != hash_size(result.hash)) throw Status{nt::invalid_parameter};
    return result;
}
Va sign_hash(Context& x) { // (key, padding info, hash, size, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0));
        const auto type = key->algorithm.info->type;
        const auto flags = x.arg32(7);
        if (type != Type::rsa && type != Type::dsa && type != Type::ecdsa) return unsupported;
        if (!x.arg(6)) return nt::invalid_parameter;
        const auto size = type == Type::rsa ? key->rsa.size() : type == Type::dsa ? 2*key->dsa.group : 2*ec_size(key->bits);
        if (!x.arg(4)) { x.m.write(x.arg(6),Dword(size)); return 0; }
        if (type != Type::rsa && (flags || x.arg(1))) return nt::invalid_parameter;
        const auto hash = input(x,x.arg(2),x.arg32(3));
        const auto padding = type == Type::rsa ? padding_info(x,x.arg(1),flags,hash.size()) : Padding{};
        x.m.write(x.arg(6),Dword(size));
        if (x.arg32(5) < size) return too_small;
        if (!key->is_private()) return nt::invalid_parameter;
        Bytes value;
        if (type == Type::rsa) {
            const auto block = flags == 2 ? pad_signature(hash,padding.hash,size) : pad_pss(hash,padding.hash,padding.salt,key->rsa.n.bits());
            if (block.empty()) return nt::invalid_parameter;
            value = rsa_private(key->rsa,block);
        } else if (type == Type::dsa) value = dsa_sign(key->dsa,hash);
        else {
            auto signature = ec_sign(key->ec,hash);
            if (!signature) return nt::invalid_parameter;
            value = std::move(*signature);
        }
        return output(x,x.arg(4),x.arg32(5),x.arg(6),value);
    });
}
Va verify_signature(Context& x) { // (key, padding info, hash, size, signature, size, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0));
        const auto type = key->algorithm.info->type;
        const auto flags = x.arg32(6);
        if (type != Type::rsa && type != Type::dsa && type != Type::ecdsa) return unsupported;
        if (!x.arg(2) || !x.arg32(3) || !x.arg(4) || !x.arg32(5)) return nt::invalid_parameter;
        const auto hash = input(x,x.arg(2),x.arg32(3)), signature = input(x,x.arg(4),x.arg32(5));
        bool ok = false;
        if (type == Type::rsa) {
            const auto padding = padding_info(x,x.arg(1),flags,hash.size());
            const auto size = key->rsa.size();
            if (signature.size() != size || Number::from(signature) >= key->rsa.n) return bad_signature;
            const auto block = rsa_public(key->rsa,signature);
            ok = flags == 2 ? block == pad_signature(hash,padding.hash,size) : check_pss(block,hash,padding.hash,padding.salt,key->rsa.n.bits());
        } else if (type == Type::dsa) ok = dsa_verify(key->dsa,hash,signature);
        else ok = ec_verify(key->ec,hash,signature);
        return ok ? 0 : bad_signature;
    });
}

// ---------------------------------------------------------------- agreement and derivation
Va agree(Context& x) { // (private key, public key, secret*, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0)), peer = key_of(x,x.arg(1));
        if (!x.arg(2) || x.arg32(3)) return nt::invalid_parameter;
        const auto type = key->algorithm.info->type;
        if (type != Type::dh && type != Type::ecdh) return unsupported;
        if (peer->algorithm.info->type != type || peer->bits != key->bits || !key->is_private()) return nt::invalid_parameter;
        auto secret = std::make_shared<Secret>();
        if (type == Type::dh) {
            if (peer->dh.p != key->dh.p || peer->dh.g != key->dh.g || peer->dh.y < Number(2) || peer->dh.y >= key->dh.p-Number(1))
                return nt::invalid_parameter;
            secret->value = power(peer->dh.y,key->dh.x,key->dh.p).bytes(key->dh.size);
        } else {
            auto value = ec_agree(key->ec,peer->ec);
            if (!value) return nt::invalid_parameter;
            secret->value = std::move(*value);
        }
        x.m.write(x.arg(2),objects(x).add(std::move(secret)));
        return 0;
    });
}
Va destroy_secret(Context& x) {
    return run(x,[&]() -> Va { return objects(x).remove<Secret>(x.arg(0)) ? 0 : nt::invalid_handle; });
}
// BCryptBufferDesc {version, count, BCryptBuffer {size, type, data}*}
struct Parameters {
    std::map<Dword,Bytes> values; // repeated types follow one another
    std::optional<Hash> hash;
    explicit Parameters(Context& x, Va list) {
        if (!list) return;
        const auto count = x.m.read<Dword>(list+4);
        const auto items = x.m.read<Va>(list+8);
        if (count > 256) throw Status{nt::invalid_parameter};
        for (Dword i = 0; i < count; ++i) {
            const auto size = x.m.read<Dword>(items+i*16), type = x.m.read<Dword>(items+i*16+4);
            const auto data = x.m.read<Va>(items+i*16+8);
            if (type == 0) { hash = named_hash(x,data); continue; }
            const auto bytes = input(x,data,size);
            auto& value = values[type];
            value.insert(value.end(),bytes.begin(),bytes.end());
        }
    }
    View operator[](Dword type) const { const auto it = values.find(type); return it == values.end() ? View() : View(it->second); }
    std::uint64_t number(Dword type, std::uint64_t otherwise) const {
        const auto it = values.find(type);
        if (it == values.end()) return otherwise;
        std::uint64_t value = 0;
        for (std::size_t i = std::min<std::size_t>(it->second.size(),8); i--;) value = value << 8 | it->second[i];
        return value;
    }
};
Bytes hkdf_expand(Hash hash, View key, View info, std::size_t size) {
    Bytes out, block;
    for (std::uint8_t i = 1; out.size() < size; ++i) {
        const std::uint8_t number[]{i};
        block = hmac_of(hash,key,{block,info,number});
        out.insert(out.end(),block.begin(),block.end());
        if (i == 255) break;
    }
    if (out.size() < size) throw Status{nt::invalid_parameter};
    out.resize(size);
    return out;
}
// The P_hash expansion of RFC 2246 and RFC 5246.
Bytes tls_expand(Hash hash, View secret, View seed, std::size_t size) {
    Bytes out, a(seed.begin(),seed.end());
    while (out.size() < size) {
        a = hmac_of(hash,secret,{a});
        const auto block = hmac_of(hash,secret,{a,seed});
        out.insert(out.end(),block.begin(),block.end());
    }
    out.resize(size);
    return out;
}
Va derive_key(Context& x) { // (secret, function, parameters, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const auto secret = objects(x).find<Secret>(x.arg(0));
        if (!secret) return nt::invalid_handle;
        if (!x.arg(1) || !x.arg(5)) return nt::invalid_parameter;
        const auto function = x.c.wide(x.arg(1));
        const Parameters p(x,x.arg(2));
        const View z = secret->value;
        const auto hash = p.hash.value_or(Hash::sha1);
        Bytes value;
        if (function == u"TRUNCATE") value.assign(z.rbegin(),z.rend());
        else if (function == u"HASH") value = digest_of(hash,{p[1],z,p[2]});
        else if (function == u"HMAC") value = hmac_of(hash,x.arg32(6) & 1 ? z : p[3],{p[1],z,p[2]});
        else if (function == u"TLS_PRF") {
            if (p[4].empty() || p[5].size() != 64) return nt::invalid_parameter;
            const auto seed = joined({p[4],p[5]});
            if (p.number(6,0x301) >= 0x303) value = tls_expand(p.hash.value_or(Hash::sha256),z,seed,48);
            else {
                const auto half = (z.size()+1)/2;
                value = tls_expand(Hash::md5,z.first(half),seed,48);
                const auto other = tls_expand(Hash::sha1,z.last(half),seed,48);
                for (int i = 0; i < 48; ++i) value[i] ^= other[i];
            }
        } else if (function == u"SP800_56A_CONCAT") {
            const std::uint8_t counter[]{0,0,0,1};
            value = digest_of(p.hash.value_or(Hash::sha256),{counter,z,p[7],p[8],p[9],p[10],p[11]});
        } else if (function == u"HKDF") {
            const auto key = hmac_of(hash,p[0x13],{z});
            value = hkdf_expand(hash,key,p[0x14],x.arg(3) ? x.arg32(4) : hash_size(hash));
        } else return unsupported;
        // A shorter buffer takes the first bytes.
        if (x.arg(3) && x.arg32(4) < value.size()) value.resize(x.arg32(4));
        return output(x,x.arg(3),x.arg32(4),x.arg(5),value);
    });
}
// The derivation of CryptDeriveKey: one hash, or two over padded copies.
Bytes capi_derive(Hash hash, View value, std::size_t size, bool extend) {
    Bytes out(value.begin(),value.end());
    if (extend || size > out.size()) {
        Bytes inner(64,0x36), outer(64,0x5c);
        for (std::size_t i = 0; i < std::min<std::size_t>(value.size(),64); ++i) { inner[i] ^= value[i]; outer[i] ^= value[i]; }
        out = joined({digest_of(hash,{inner}),digest_of(hash,{outer})});
    }
    out.resize(size);
    return out;
}
Va derive_capi(Context& x) { // (hash, target algorithm, output, size, flags)
    return run(x,[&]() -> Va {
        const auto hash = objects(x).find<Hasher>(x.arg(0));
        if (!hash || hash->algorithm.info->type != Type::hash) return nt::invalid_handle;
        std::lock_guard lock(hash->mutex);
        const auto size = x.arg32(3);
        if (hash->finished) return nt::invalid_handle;
        if (!x.arg(2) || !size || size > 2*hash->size() || x.arg32(4)) return nt::invalid_parameter;
        const auto target = x.arg(1) ? algorithm(x,x.arg(1)) : nullptr;
        if (x.arg(1) && !target) return nt::invalid_handle;
        const auto value = hash->finish();
        const auto out = capi_derive(Hash(hash->algorithm.info->id),value,size,target && hash->size() < 32 && (target->info->name == u"AES" || target->info->name == u"3DES"));
        x.m.write(x.arg(2),out.data(),out.size());
        return 0;
    });
}
Va derive_pbkdf2(Context& x) { // (HMAC algorithm, password, size, salt, size, rounds, output, size, flags)
    return run(x,[&]() -> Va {
        const auto provider = algorithm(x,x.arg(0));
        if (!provider) return nt::invalid_handle;
        if (provider->info->type != Type::hash || !provider->hmac || !x.arg(5) || !x.arg(6) || !x.arg32(7) || x.arg32(8)) return nt::invalid_parameter;
        auto password = input(x,x.arg(1),x.arg32(2));
        const auto value = pbkdf2(Hash(provider->info->id),password,input(x,x.arg(3),x.arg32(4)),x.arg(5),x.arg32(7));
        wipe(password);
        x.m.write(x.arg(6),value.data(),value.size());
        return 0;
    });
}
Va key_derivation(Context& x) { // (key, parameters, output, size, result*, flags)
    return run(x,[&]() -> Va {
        const auto key = key_of(x,x.arg(0));
        const auto type = key->algorithm.info->type;
        if (key->algorithm.info->kind != Kind::derivation) return unsupported;
        const auto size = x.arg32(3);
        if (!x.arg(2) || !size || !x.arg(4) || x.arg32(5)) return nt::invalid_parameter;
        const Parameters p(x,x.arg(1));
        const auto hash = p.hash.value_or(key->hash);
        if (hash == Hash::none) return nt::invalid_parameter;
        Bytes value;
        if (type == Type::pbkdf2) value = pbkdf2(hash,key->secret,p[15],p.number(16,10000),size);
        else if (type == Type::hkdf) {
            if (!key->extracted) return nt::invalid_parameter;
            value = hkdf_expand(hash,key->secret,p[0x14],size);
        } else if (type == Type::capi_kdf) {
            if (size > 2*hash_size(hash)) return nt::invalid_parameter;
            value = capi_derive(hash,digest_of(hash,{key->secret}),size,false);
        } else { // SP 800-108 in counter mode: number | label | 0 | context | bits
            const auto bits = size*8;
            const std::uint8_t zero[]{0}, length[]{std::uint8_t(bits >> 24),std::uint8_t(bits >> 16),std::uint8_t(bits >> 8),std::uint8_t(bits)};
            const Bytes fixed = p[17].empty() ? joined({p[13],zero,p[14],length}) : Bytes(p[17].begin(),p[17].end());
            for (Dword i = 1; value.size() < size; ++i) {
                const std::uint8_t number[]{std::uint8_t(i >> 24),std::uint8_t(i >> 16),std::uint8_t(i >> 8),std::uint8_t(i)};
                const auto block = hmac_of(hash,key->secret,{number,fixed});
                value.insert(value.end(),block.begin(),block.end());
            }
            value.resize(size);
        }
        return output(x,x.arg(2),size,x.arg(4),value);
    });
}

constexpr CoreOps::Entry entries[]{
    {B,"BCryptOpenAlgorithmProvider",open_provider}, {B,"BCryptCloseAlgorithmProvider",close_provider},
    {B,"BCryptEnumAlgorithms",enum_algorithms}, {B,"BCryptEnumProviders",enum_providers}, {B,"BCryptFreeBuffer",free_block},
    {B,"BCryptGetFipsAlgorithmMode",fips_mode}, {B,"BCryptEnumContextFunctions",enum_context_functions},
    {"bcryptprimitives.dll","ProcessPrng",process_random}, {B,"BCryptGenRandom",random_bytes}, {B,"BCryptGetProperty",get_property}, {B,"BCryptSetProperty",set_property},
    {B,"BCryptCreateHash",create_hash}, {B,"BCryptHashData",hash_data}, {B,"BCryptFinishHash",finish_hash},
    {B,"BCryptDestroyHash",destroy_hash}, {B,"BCryptDuplicateHash",duplicate_hash}, {B,"BCryptHash",hash_once},
    {B,"BCryptGenerateSymmetricKey",generate_symmetric}, {B,"BCryptDuplicateKey",duplicate_key}, {B,"BCryptDestroyKey",destroy_key},
    {B,"BCryptEncrypt",crypt}, {B,"BCryptDecrypt",crypt}, {B,"BCryptImportKey",import_key}, {B,"BCryptExportKey",export_key},
    {B,"BCryptGenerateKeyPair",generate_pair}, {B,"BCryptFinalizeKeyPair",finalize_pair}, {B,"BCryptImportKeyPair",import_pair},
    {B,"BCryptSignHash",sign_hash}, {B,"BCryptVerifySignature",verify_signature}, {B,"BCryptSecretAgreement",agree},
    {B,"BCryptDestroySecret",destroy_secret}, {B,"BCryptDeriveKey",derive_key}, {B,"BCryptDeriveKeyCapi",derive_capi},
    {B,"BCryptDeriveKeyPBKDF2",derive_pbkdf2}, {B,"BCryptKeyDerivation",key_derivation},
};
} // namespace

std::span<const CoreOps::Entry> CoreOps::cng() { return entries; }

} // namespace transmute::win64
