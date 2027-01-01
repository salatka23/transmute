// CryptoAPI, the Crypt* functions of advapi32.dll and cryptsp.dll with the
// Microsoft software providers. Handles point to guest memory, as programs
// expect; key material stays in the host. Key containers live in the guest
// registry, sealed with CryptProtectData.
#include "win64/host/darwin/random.hpp"
#include "win64/runtime/key_pairs.hpp"
#include "win64/runtime/nt_util.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <variant>

namespace transmute::win64 {
namespace {
using namespace nt_service;
using namespace crypto;
using service::same;
constexpr std::string_view A = "advapi32.dll";

constexpr Dword invalid_parameter = 87, more_data = 234, no_more_items = 259;
constexpr Dword bad_key = 0x80090003, bad_length = 0x80090004, bad_data = 0x80090005,
    bad_signature = 0x80090006, bad_version = 0x80090007, bad_algorithm = 0x80090008, bad_flags = 0x80090009,
    bad_type = 0x8009000a, bad_key_state = 0x8009000b, bad_hash_state = 0x8009000c, no_key = 0x8009000d,
    container_exists = 0x8009000f, bad_provider_type = 0x80090014, no_container = 0x80090016,
    type_undefined = 0x80090017, unknown_provider = 0x80090019, type_mismatch = 0x8009001b;

struct Fail { Dword code; };
template <class Body> Va run(Context& x, Body body) {
    try { return body(); }
    catch (const Fail& e) { return x.fail(e.code); }
    catch (const MemoryFault&) { return x.fail(invalid_parameter); }
    catch (const std::bad_alloc&) { return x.fail(8); }
}
void check(bool condition, Dword code) { if (!condition) throw Fail{code}; }

// ---------------------------------------------------------------- providers
enum : unsigned { base = 1, strong = 2, enhanced = 4, aes = 8, schannel = 16, dss = 32, dss_dh = 64, dss_dh_enhanced = 128, dh_schannel = 256 };
constexpr unsigned rsa_family = base|strong|enhanced|aes|schannel, dh_family = dss_dh|dss_dh_enhanced|dh_schannel,
    dss_family = dss|dh_family, weak = base|dss_dh, full = strong|enhanced|aes|schannel|dss_dh_enhanced|dh_schannel;
struct ProviderInfo { unsigned id, type; std::u16string_view name; };
constexpr ProviderInfo provider_table[]{
    {base,1,u"Microsoft Base Cryptographic Provider v1.0"},
    {strong,1,u"Microsoft Strong Cryptographic Provider"},
    {enhanced,1,u"Microsoft Enhanced Cryptographic Provider v1.0"},
    {aes,24,u"Microsoft Enhanced RSA and AES Cryptographic Provider"},
    {schannel,12,u"Microsoft RSA SChannel Cryptographic Provider"},
    {dss,3,u"Microsoft Base DSS Cryptographic Provider"},
    {dss_dh,13,u"Microsoft Base DSS and Diffie-Hellman Cryptographic Provider"},
    {dss_dh_enhanced,13,u"Microsoft Enhanced DSS and Diffie-Hellman Cryptographic Provider"},
    {dh_schannel,18,u"Microsoft DH SChannel Cryptographic Provider"},
};

enum : unsigned {
    calg_mac = 0x8005, calg_ssl3_shamd5 = 0x8008, calg_hmac = 0x8009, calg_des = 0x6601, calg_rc2 = 0x6602,
    calg_3des = 0x6603, calg_3des_112 = 0x6609, calg_aes128 = 0x660e, calg_aes192 = 0x660f, calg_aes256 = 0x6610,
    calg_rc4 = 0x6801, calg_dh_sf = 0xaa01, calg_dh_ephemeral = 0xaa02, calg_agreed = 0xaa03, calg_tls1_master = 0x4c06,
    calg_master_hash = 0x4c02
};
constexpr unsigned rsa_sign = rsa_sign_algorithm, rsa_exchange = rsa_exchange_algorithm, dss_sign = dss_algorithm;

struct AlgorithmInfo { unsigned id, providers, standard, minimum, maximum; std::string_view name, long_name; };
constexpr AlgorithmInfo algorithm_table[]{
    {calg_rc2,weak,40,40,56,"RC2","RSA Data Security's RC2"},
    {calg_rc2,full,128,40,128,"RC2","RSA Data Security's RC2"},
    {calg_rc4,weak,40,40,56,"RC4","RSA Data Security's RC4"},
    {calg_rc4,full,128,40,128,"RC4","RSA Data Security's RC4"},
    {calg_des,weak|full,56,56,56,"DES","Data Encryption Standard (DES)"},
    {calg_3des_112,full|dss_dh,112,112,112,"3DES TWO KEY","Two Key Triple DES"},
    {calg_3des,full|dss_dh,168,168,168,"3DES","Three Key Triple DES"},
    {0x8001,rsa_family,128,128,128,"MD2","Message Digest 2 (MD2)"},
    {0x8002,rsa_family,128,128,128,"MD4","Message Digest 4 (MD4)"},
    {0x8003,rsa_family|dss_family,128,128,128,"MD5","Message Digest 5 (MD5)"},
    {0x8004,rsa_family|dss_family,160,160,160,"SHA-1","Secure Hash Algorithm (SHA-1)"},
    {0x800c,aes,256,256,256,"SHA-256","Secure Hash Algorithm (SHA-256)"},
    {0x800d,aes,384,384,384,"SHA-384","Secure Hash Algorithm (SHA-384)"},
    {0x800e,aes,512,512,512,"SHA-512","Secure Hash Algorithm (SHA-512)"},
    {calg_ssl3_shamd5,rsa_family,288,288,288,"SSL3 SHAMD5","SSL3 SHAMD5"},
    {calg_mac,rsa_family|dh_family,0,0,0,"MAC","Message Authentication Code"},
    {calg_hmac,rsa_family|dh_family,0,0,0,"HMAC","Hugo's MAC (HMAC)"},
    {rsa_sign,base,512,384,16384,"RSA_SIGN","RSA Signature"},
    {rsa_sign,rsa_family & ~base,1024,384,16384,"RSA_SIGN","RSA Signature"},
    {rsa_exchange,base,512,384,16384,"RSA_KEYX","RSA Key Exchange"},
    {rsa_exchange,rsa_family & ~base,1024,384,16384,"RSA_KEYX","RSA Key Exchange"},
    {dss_sign,dss_family,1024,512,1024,"DSA_SIGN","Digital Signature Algorithm"},
    {calg_dh_sf,dss_dh,512,512,1024,"DH_SF","Diffie-Hellman Store and Forward"},
    {calg_dh_sf,dss_dh_enhanced|dh_schannel,1024,512,4096,"DH_SF","Diffie-Hellman Store and Forward"},
    {calg_dh_ephemeral,dss_dh,512,512,1024,"DH_EPHEM","Diffie-Hellman Ephemeral"},
    {calg_dh_ephemeral,dss_dh_enhanced|dh_schannel,1024,512,4096,"DH_EPHEM","Diffie-Hellman Ephemeral"},
    {calg_aes128,aes|schannel,128,128,128,"AES 128","Advanced Encryption Standard (AES) 128-bit"},
    {calg_aes192,aes,192,192,192,"AES 192","Advanced Encryption Standard (AES) 192-bit"},
    {calg_aes256,aes|schannel,256,256,256,"AES 256","Advanced Encryption Standard (AES) 256-bit"},
};
const AlgorithmInfo* find_algorithm(unsigned provider, unsigned id) {
    for (const auto& a : algorithm_table) if (a.id == id && a.providers & provider) return &a;
    return nullptr;
}
const AlgorithmInfo& algorithm(unsigned provider, unsigned id) {
    const auto* found = find_algorithm(provider,id);
    check(found,bad_algorithm);
    return *found;
}

// ---------------------------------------------------------------- objects
enum : Dword { permit_encrypt = 1, permit_decrypt = 2, permit_export = 4, permit_read = 8, permit_write = 16, permit_mac = 32,
               permit_standard = permit_encrypt|permit_decrypt|permit_read|permit_write|permit_mac };
enum : Dword { mode_cbc = 1, mode_ecb = 2, mode_ofb = 3, mode_cfb = 4 };

// A public or private key of a container; handles share it.
struct Pair {
    unsigned algorithm{};
    bool exportable{};
    std::variant<RsaKey,DsaKey,DhKey> key;
    bool is_private() const {
        if (const auto* rsa = std::get_if<RsaKey>(&key)) return rsa->is_private();
        if (const auto* d = std::get_if<DsaKey>(&key)) return !d->x.zero();
        return !std::get<DhKey>(key).x.zero();
    }
    unsigned bits() const {
        if (const auto* rsa = std::get_if<RsaKey>(&key)) return rsa->n.bits();
        if (const auto* d = std::get_if<DsaKey>(&key)) return d->size*8;
        return std::get<DhKey>(key).size*8;
    }
    unsigned bytes() const { return (bits()+7)/8; }
    unsigned specification() const { return algorithm == rsa_exchange || (algorithm & 0xfe00) == 0xaa00 ? 1 : 2; }
};
struct Provider {
    const ProviderInfo* info{};
    std::u16string container;
    bool temporary{}, machine{};
    unsigned references = 1;
    std::map<unsigned,std::shared_ptr<Pair>> pairs; // of a temporary context
    std::size_t next_algorithm{}, next_container{};
};
struct Key {
    Va provider{};
    std::shared_ptr<Pair> pair; // empty for a session key
    unsigned algorithm{};
    Dword permissions = permit_standard;
    // Session keys.
    Bytes secret, salt, iv;
    Dword mode = mode_cbc, feedback = 8, effective{};
    bool oversized{};           // longer than the provider encrypts with
    Bytes chain;                // the running chaining value
    std::shared_ptr<BlockCipher> cipher;
    std::optional<Rc4> stream;
    std::map<Dword,Bytes> parameters; // of a TLS master key
    ~Key() { wipe(secret); }
    void reset() { chain = iv; stream.reset(); }
    void rebuild() { cipher.reset(); reset(); }
};
struct HashObject {
    Va provider{};
    unsigned algorithm{};
    bool finished{};
    Bytes value;
    std::optional<Digest> digest;
    Bytes secret, outer;                 // an HMAC's key and second prefix
    std::shared_ptr<BlockCipher> cipher; // of a MAC
    Bytes chain, pending;
    unsigned size() const {
        if (algorithm == calg_mac) return cipher->block();
        if (algorithm == calg_ssl3_shamd5) return 36;
        if (digest) return hash_size(digest->hash());
        return unsigned(value.size());
    }
};

struct State {
    std::recursive_mutex mutex;
    std::map<Va,std::variant<std::unique_ptr<Provider>,std::unique_ptr<Key>,std::unique_ptr<HashObject>>> objects;
    std::deque<Va> unused; // released slots; the oldest is used first

    template <class T> Va add(Context& x, std::unique_ptr<T> object) {
        if (unused.size() < 64) {
            constexpr Va count = 256;
            const auto block = CoreOps::invoke(x,K,"LocalAlloc",{0x40,count*16});
            check(block,8);
            for (Va i = 0; i < count; ++i) unused.push_back(block+i*16);
        }
        const auto handle = unused.front();
        unused.pop_front();
        x.m.write<Va>(handle,handle);
        objects.emplace(handle,std::move(object));
        return handle;
    }
    template <class T> T& get(Va handle) {
        const auto it = objects.find(handle);
        check(it != objects.end(),invalid_parameter);
        auto* held = std::get_if<std::unique_ptr<T>>(&it->second);
        check(held,invalid_parameter);
        return **held;
    }
    template <class T> void remove(Va handle) {
        get<T>(handle);
        objects.erase(handle);
        unused.push_back(handle);
    }
    unsigned kind(Va provider) { return get<Provider>(provider).info->id; }
};
State& state(Context& x) { return *CoreOps::with_state<State>(x,"capi",[](State& s) { return &s; }); }
// Run `body` with the state locked.
template <class Body> Va locked(Context& x, Body body) {
    return run(x,[&]() -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        return body(s);
    });
}

Bytes read(Context& x, Va address, std::size_t size) {
    check(address || !size,invalid_parameter);
    check(size <= (1u << 30),8);
    Bytes out(size);
    if (size) x.m.read(address,out.data(),size);
    return out;
}
// (buffer, size*): a null buffer asks for the size.
Va output(Context& x, Va buffer, Va size, View value) {
    check(size,invalid_parameter);
    const auto room = x.m.read<Dword>(size);
    x.m.write(size,Dword(value.size()));
    if (!buffer) return 1;
    check(room >= value.size(),more_data);
    if (!value.empty()) x.m.write(buffer,value.data(),value.size());
    return 1;
}
Bytes dwords(std::initializer_list<Dword> values) {
    Bytes out;
    for (const auto v : values) for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(v >> 8*i));
    return out;
}
Dword dword_at(View data, std::size_t at) {
    check(data.size() >= at+4,bad_data);
    return data[at] | data[at+1] << 8 | data[at+2] << 16 | Dword(data[at+3]) << 24;
}
Bytes reversed(View data) { return {data.rbegin(),data.rend()}; }
Bytes random(std::size_t size) {
    Bytes out(size);
    host::random_bytes(std::as_writable_bytes(std::span(out)));
    return out;
}

// ---------------------------------------------------------------- the registry
constexpr Va current_user = 0xffffffff80000001, local_machine = 0xffffffff80000002;
constexpr std::u16string_view defaults = u"Software\\Microsoft\\Cryptography\\Defaults\\";

// Guest copies of a few strings for one call.
struct Strings {
    decltype(CoreOps::scratch(std::declval<Context&>(),0)) memory;
    std::vector<Va> at;
    Strings(Context& x, std::initializer_list<std::u16string_view> texts, Va extra = 0)
        : memory(CoreOps::scratch(x,[&] { Va n = extra+16; for (const auto t : texts) n += t.size()*2+2; return n; }())) {
        auto next = memory.address+((extra+15) & ~Va(15));
        for (const auto t : texts) {
            const auto bytes = service::encoded(t,true);
            x.m.write(next,bytes.data(),bytes.size());
            at.push_back(next);
            next += bytes.size();
        }
    }
};
std::optional<Bytes> registry_value(Context& x, Va root, std::u16string_view path, std::u16string_view name) {
    constexpr Dword capacity = 65536;
    const Strings s(x,{path,name},capacity+16);
    x.m.write<Dword>(s.memory.address,capacity);
    if (Dword(CoreOps::invoke(x,A,"RegGetValueW",{root,s.at[0],s.at[1],0xffff,0,s.memory.address+16,s.memory.address}))) return std::nullopt;
    return read(x,s.memory.address+16,x.m.read<Dword>(s.memory.address));
}
std::optional<std::u16string> registry_text(Context& x, Va root, std::u16string_view path, std::u16string_view name) {
    const auto bytes = registry_value(x,root,path,name);
    if (!bytes) return std::nullopt;
    std::u16string text(bytes->size()/2,0);
    std::memcpy(text.data(),bytes->data(),text.size()*2);
    while (!text.empty() && !text.back()) text.pop_back();
    return text;
}
Dword set_registry_value(Context& x, Va root, std::u16string_view path, std::u16string_view name, Dword type, View value) {
    const Strings s(x,{path,name},value.size());
    if (!value.empty()) x.m.write(s.memory.address,value.data(),value.size());
    return Dword(CoreOps::invoke(x,A,"RegSetKeyValueW",{root,s.at[0],s.at[1],type,s.memory.address,value.size()}));
}
std::vector<std::u16string> registry_keys(Context& x, Va root, std::u16string_view path) {
    std::vector<std::u16string> out;
    const Strings s(x,{path},2048);
    const auto handle = s.memory.address, name = handle+16;
    if (Dword(CoreOps::invoke(x,A,"RegOpenKeyExW",{root,s.at[0],0,0x20019,handle}))) return out;
    const auto key = x.m.read<Va>(handle);
    for (Va i = 0;; ++i) {
        x.m.write<Dword>(handle+8,1000);
        if (Dword(CoreOps::invoke(x,A,"RegEnumKeyExW",{key,i,name,handle+8,0,0,0,0}))) break;
        out.push_back(x.c.wide(name));
    }
    CoreOps::invoke(x,A,"RegCloseKey",{key});
    return out;
}
std::u16string type_key(Dword type) {
    std::u16string digits(3,u'0');
    for (int i = 3; i--; type /= 10) digits[std::size_t(i)] = char16_t(u'0'+type%10);
    return u"Type "+digits;
}
std::optional<std::u16string> default_provider(Context& x, Dword type, bool machine) {
    if (!machine)
        if (auto name = registry_text(x,current_user,u"Software\\Microsoft\\Cryptography\\Provider "+type_key(type),u"Name")) return name;
    return registry_text(x,local_machine,std::u16string(defaults)+u"Provider Types\\"+type_key(type),u"Name");
}

// CryptProtectData or CryptUnprotectData.
std::optional<Bytes> seal(Context& x, std::string_view api, View data, bool machine) {
    const auto memory = CoreOps::scratch(x,64+data.size());
    const auto in = memory.address, out = in+16, bytes = in+64;
    if (!data.empty()) x.m.write(bytes,data.data(),data.size());
    x.m.write(in,std::array<Va,4>{data.size(),bytes,0,0});
    if (!Dword(CoreOps::invoke(x,"crypt32.dll",api,{in,0,0,0,0,machine ? Va(5) : Va(1),out}))) return std::nullopt;
    const auto block = x.m.read<Va>(out+8);
    auto result = read(x,block,x.m.read<Dword>(out));
    service::local_free(x,block);
    return result;
}

// ---------------------------------------------------------------- key containers
std::u16string containers_key(const ProviderInfo& info) {
    return std::u16string(u"Software\\Transmute\\Key Containers\\")+(info.id & dss_family ? u"DSS" : u"RSA");
}
std::u16string container_key(const Provider& p) {
    auto out = containers_key(*p.info)+u'\\';
    for (const auto c : p.container) {
        if (c == u'\\') out += u"%5c";
        else if (c == u'%') out += u"%25";
        else out += c;
    }
    return out;
}
std::u16string container_name(std::u16string_view key) {
    std::u16string out;
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key.substr(i,3) == u"%5c") { out += u'\\'; i += 2; }
        else if (key.substr(i,3) == u"%25") { out += u'%'; i += 2; }
        else out += key[i];
    }
    return out;
}
Va container_root(const Provider& p) { return p.machine ? local_machine : current_user; }
bool container_present(Context& x, const Provider& p) { return registry_value(x,container_root(p),container_key(p),u"").has_value(); }
constexpr std::u16string_view slot_name(unsigned specification) { return specification == 1 ? u"Exchange" : u"Signature"; }

Bytes dh_blob(const DhKey& key, bool with_private, unsigned algorithm) {
    auto out = joined({dwords({(with_private ? 7u : 6u) | 0x200u,algorithm,with_private ? 0x32484400u : 0x31484400u,key.size*8})});
    if (with_private) return joined({out,key.p.little(key.size),key.g.little(key.size),key.x.little(key.size)});
    return joined({out,key.y.little(key.size)});
}
Bytes pair_blob(const Pair& pair, bool with_private) {
    if (const auto* rsa = std::get_if<RsaKey>(&pair.key)) return rsa_blob(*rsa,with_private,pair.algorithm);
    if (const auto* key = std::get_if<DsaKey>(&pair.key)) return dsa_blob(*key,with_private);
    return dh_blob(std::get<DhKey>(pair.key),with_private,pair.algorithm);
}
std::shared_ptr<Pair> pair_from_blob(View blob) {
    auto pair = std::make_shared<Pair>();
    pair->algorithm = dword_at(blob,4);
    if (pair->algorithm == rsa_sign || pair->algorithm == rsa_exchange) {
        auto bytes = Bytes(blob.begin(),blob.end());
        // The private exponent may be cut off; it follows from the primes.
        if (blob[0] == 7) {
            const auto size = (dword_at(blob,12)+7)/8, half = (size+1)/2;
            if (size <= 2048 && blob.size() >= 20+size+5*half && blob.size() < 20+2*size+5*half) bytes.resize(20+2*size+5*half);
        }
        auto key = rsa_from_blob(bytes);
        check(key.has_value(),bad_data);
        pair->key = std::move(*key);
    } else if (pair->algorithm == dss_sign) {
        auto key = dsa_from_blob(blob);
        check(key.has_value(),bad_data);
        pair->key = std::move(*key);
    } else if (pair->algorithm == calg_dh_sf || pair->algorithm == calg_dh_ephemeral) {
        const bool with_private = blob[0] == 7;
        DhKey key;
        check(dword_at(blob,8) == (with_private ? 0x32484400u : 0x31484400u),bad_data);
        key.size = (dword_at(blob,12)+7)/8;
        check(key.size && key.size <= 2048 && blob.size() >= 16+std::size_t(key.size)*(with_private ? 3 : 1),bad_data);
        const auto field = [&](unsigned i) { return Number::from(reversed(blob.subspan(16+std::size_t(i)*key.size,key.size))); };
        if (with_private) {
            key.p = field(0);
            key.g = field(1);
            key.x = field(2);
            check(key.p.odd(),bad_data);
            key.y = power(key.g,key.x,key.p);
        } else {
            key.y = field(0);
        }
        pair->key = std::move(key);
    } else {
        throw Fail{bad_algorithm};
    }
    return pair;
}
std::shared_ptr<Pair> stored_pair(Context& x, Provider& p, unsigned specification) {
    if (p.temporary) {
        const auto it = p.pairs.find(specification);
        return it == p.pairs.end() ? nullptr : it->second;
    }
    const auto sealed = registry_value(x,container_root(p),container_key(p),slot_name(specification));
    if (!sealed) return nullptr;
    auto plain = seal(x,"CryptUnprotectData",*sealed,p.machine);
    check(plain && plain->size() > 4,0x8009001a); // NTE_KEYSET_ENTRY_BAD
    auto pair = pair_from_blob(View(*plain).subspan(4));
    pair->exportable = (*plain)[0] & 1;
    wipe(*plain);
    return pair;
}
void store_pair(Context& x, Provider& p, const std::shared_ptr<Pair>& pair) {
    if (p.temporary) { p.pairs[pair->specification()] = pair; return; }
    auto blob = pair_blob(*pair,true);
    auto plain = joined({dwords({pair->exportable}),blob});
    const auto sealed = seal(x,"CryptProtectData",plain,p.machine);
    wipe(blob);
    wipe(plain);
    check(sealed && !set_registry_value(x,container_root(p),container_key(p),slot_name(pair->specification()),3,*sealed),0x80090020);
}

Va acquire(Context& x) { // (provider*, container, provider name, type, flags)
    return locked(x,[&](State& s) -> Va {
        constexpr Dword verify = 0xf0000000, create = 8, erase = 0x10, machine = 0x20, silent = 0x40, optional = 0x80;
        const bool wide = x.wide();
        const auto type = x.arg32(3), flags = x.arg32(4);
        check(type && type < 1000,bad_provider_type);
        auto name = service::text(x,x.arg(2),wide);
        const bool named = !name.empty();
        if (!named) {
            const auto standard = default_provider(x,type,false);
            check(standard.has_value(),type_undefined);
            name = *standard;
        }
        const ProviderInfo* info{};
        for (const auto& p : provider_table) if (same(p.name,name)) info = &p;
        check(info,named ? unknown_provider : Dword(0x8009001e)); // NTE_PROV_DLL_NOT_FOUND
        check(info->type == type,type_mismatch);
        check(x.arg(0),invalid_parameter);
        x.m.write<Va>(x.arg(0),0);
        check(!(flags & ~(verify|create|erase|machine|silent|optional)) && (!(flags & verify) || (flags & verify) == verify),bad_flags);

        auto p = std::make_unique<Provider>();
        p->info = info;
        p->temporary = flags & verify;
        p->machine = flags & machine;
        p->container = service::text(x,x.arg(1),wide);
        if (p->temporary) {
            check(p->container.empty() && !(flags & erase),bad_flags);
        } else {
            check(p->container.size() <= 260,no_container);
            if (p->container.empty()) {
                const auto memory = CoreOps::scratch(x,1024);
                x.m.write<Dword>(memory.address,256);
                check(Dword(CoreOps::invoke(x,A,"GetUserNameW",{memory.address+16,memory.address})),no_container);
                p->container = x.c.wide(memory.address+16);
            }
            const bool present = container_present(x,*p);
            if (flags & erase) {
                check(present,no_container);
                const Strings path(x,{container_key(*p)});
                check(!Dword(CoreOps::invoke(x,A,"RegDeleteTreeW",{container_root(*p),path.at[0]})),no_container);
                CoreOps::invoke(x,A,"RegDeleteKeyW",{container_root(*p),path.at[0]});
                x.c.error(0);
                return 1;
            }
            if (flags & create) {
                check(!present,container_exists);
                check(!set_registry_value(x,container_root(*p),container_key(*p),u"",1,service::encoded(p->container,true)),0x80090020);
            } else {
                check(present,no_container);
            }
        }
        x.m.write<Va>(x.arg(0),s.add(x,std::move(p)));
        x.c.error(0);
        return 1;
    });
}
Va release(Context& x) { // (provider, flags)
    return locked(x,[&](State& s) -> Va {
        const auto handle = x.arg(0);
        auto& p = s.get<Provider>(handle);
        if (!--p.references) {
            // Keys and hashes end with their provider.
            std::vector<Va> owned;
            for (const auto& [at,object] : s.objects) {
                const auto* key = std::get_if<std::unique_ptr<Key>>(&object);
                const auto* hash = std::get_if<std::unique_ptr<HashObject>>(&object);
                if ((key && (*key)->provider == handle) || (hash && (*hash)->provider == handle)) owned.push_back(at);
            }
            owned.push_back(handle);
            for (const auto at : owned) { s.objects.erase(at); s.unused.push_back(at); }
        }
        check(!x.arg32(1),bad_flags); // reported, but the provider is released
        return 1;
    });
}
Va add_reference(Context& x) { // (provider, reserved, flags)
    return locked(x,[&](State& s) -> Va {
        auto& p = s.get<Provider>(x.arg(0));
        check(!x.arg(1),invalid_parameter);
        check(!x.arg32(2),bad_flags);
        ++p.references;
        return 1;
    });
}
Va gen_random(Context& x) { // (provider, size, buffer)
    return run(x,[&]() -> Va {
        {
            auto& s = state(x);
            std::lock_guard lock(s.mutex);
            s.get<Provider>(x.arg(0));
        }
        const auto size = x.arg32(1);
        check(x.arg(2) || !size,invalid_parameter);
        x.m.check_write(x.arg(2),size);
        for (Dword done = 0; done < size;) {
            const auto part = random(std::min<Dword>(size-done,1u << 20));
            x.m.write(x.arg(2)+done,part.data(),part.size());
            done += Dword(part.size());
        }
        return 1;
    });
}

// The file name of the container: the MD5 value of its name as four numbers,
// and the identity of the machine.
std::string unique_name(Context& x, const Provider& p) {
    auto name = service::narrow(p.container);
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c = char(c+32);
    name.push_back(0);
    const auto value = digest_of(Hash::md5,{View(reinterpret_cast<const std::uint8_t*>(name.data()),name.size())});
    std::string out;
    for (std::size_t i = 0; i < 16; ++i) {
        const auto byte = value[(i & ~3u)+3-(i & 3)];
        out += "0123456789abcdef"[byte >> 4];
        out += "0123456789abcdef"[byte & 15];
    }
    const auto guid = registry_text(x,local_machine,u"Software\\Microsoft\\Cryptography",u"MachineGuid");
    return out+"_"+service::narrow(guid.value_or(u""));
}
Bytes text_value(std::string_view text) {
    Bytes out(text.begin(),text.end());
    out.push_back(0);
    return out;
}
Va get_provider_parameter(Context& x) { // (provider, parameter, data, size*, flags)
    return locked(x,[&](State& s) -> Va {
        auto& p = s.get<Provider>(x.arg(0));
        const auto parameter = x.arg32(1), flags = x.arg32(4);
        const auto kind = p.info->id;
        check(x.arg(3),invalid_parameter);
        const auto out = [&](const Bytes& value) { return output(x,x.arg(2),x.arg(3),value); };
        switch (parameter) {
        case 1: case 22: { // PP_ENUMALGS, PP_ENUMALGS_EX
            const auto size = parameter == 1 ? 32u : 88u;
            if (flags & 1) p.next_algorithm = 0;
            while (p.next_algorithm < std::size(algorithm_table) && !(algorithm_table[p.next_algorithm].providers & kind)) ++p.next_algorithm;
            check(p.next_algorithm < std::size(algorithm_table),no_more_items);
            const auto& a = algorithm_table[p.next_algorithm];
            service::Block value(size);
            value.put<Dword>(0,a.id);
            value.put<Dword>(4,a.standard);
            if (parameter == 1) {
                value.put<Dword>(8,Dword(a.name.size()+1));
                value.fixed(12,service::widen(a.name),20,false);
            } else {
                value.put<Dword>(8,a.minimum);
                value.put<Dword>(12,a.maximum);
                value.put<Dword>(20,Dword(a.name.size()+1));
                value.fixed(24,service::widen(a.name),20,false);
                value.put<Dword>(44,Dword(a.long_name.size()+1));
                value.fixed(48,service::widen(a.long_name),40,false);
            }
            const auto room = x.m.read<Dword>(x.arg(3));
            x.m.write(x.arg(3),size);
            if (!x.arg(2)) return 1;
            check(room >= size,more_data);
            value.write(x.m,x.arg(2));
            ++p.next_algorithm;
            return 1;
        }
        case 2: { // PP_ENUMCONTAINERS; the size stays as the caller gave it
            if (flags & 1) p.next_container = 0;
            if (!x.arg(2)) { x.m.write<Dword>(x.arg(3),261); return 1; }
            const auto keys = registry_keys(x,container_root(p),containers_key(*p.info));
            check(p.next_container < keys.size(),no_more_items);
            const auto name = text_value(service::narrow(container_name(keys[p.next_container])));
            if (x.m.read<Dword>(x.arg(3)) < name.size()) { x.m.write(x.arg(3),Dword(name.size())); throw Fail{more_data}; }
            x.m.write(x.arg(2),name.data(),name.size());
            ++p.next_container;
            return 1;
        }
        case 3: return out(dwords({2}));                               // PP_IMPTYPE: software
        case 4: return out(text_value(service::narrow(p.info->name))); // PP_NAME
        case 5: return out(dwords({0x200}));                           // PP_VERSION
        case 6: return out(text_value(service::narrow(p.container)));  // PP_CONTAINER
        case 8: { // PP_KEYSET_SEC_DESCR; the flags select its parts
            std::u16string sddl;
            if (flags & 1) sddl += u"O:BA";
            if (flags & 2) sddl += u"G:BA";
            if (flags & 4) sddl += u"D:P(A;;FA;;;SY)(A;;FA;;;BA)";
            const Strings text(x,{sddl},16);
            check(Dword(CoreOps::invoke(x,A,"ConvertStringSecurityDescriptorToSecurityDescriptorW",
                                        {text.at[0],1,text.memory.address,text.memory.address+8})),x.c.error());
            const auto descriptor = x.m.read<Va>(text.memory.address);
            const auto value = read(x,descriptor,x.m.read<Dword>(text.memory.address+8));
            service::local_free(x,descriptor);
            out(value);
            if (!x.arg(2)) x.c.error(122);
            return 1;
        }
        case 16: return out(dwords({p.info->type}));             // PP_PROVTYPE
        case 17: return out(dwords({1}));                        // PP_KEYSTORAGE: CRYPT_SEC_DESCR
        case 19: return out(dwords({kind & weak ? 40u : 128u})); // PP_SYM_KEYSIZE
        case 20: return out(dwords({kind & weak ? 40u : 128u})); // PP_SESSION_KEYSIZE
        case 27: return out(dwords({p.machine ? 0x20u : 0u}));   // PP_KEYSET_TYPE
        case 34: case 35: return out(dwords({kind & dss_family ? 64u : 8u})); // PP_SIG_KEYSIZE_INC, PP_KEYX_KEYSIZE_INC
        case 36: return out(text_value(p.temporary ? std::string() : unique_name(x,p))); // PP_UNIQUE_CONTAINER
        case 39: return out(dwords({kind == dss ? 2u : 3u}));    // PP_KEYSPEC
        default: throw Fail{bad_type};
        }
    });
}
Va set_provider_parameter(Context& x) { // (provider, parameter, data, flags)
    return locked(x,[&](State& s) -> Va {
        const auto parameter = x.arg32(1);
        if (parameter == 1 && !x.arg(0)) return 1; // PP_CLIENT_HWND, for prompts that never appear
        s.get<Provider>(x.arg(0));
        check(parameter == 1,bad_type);
        return 1;
    });
}

// Enumerations and defaults come from the registry, where installers look too.
Va listed_name(Context& x, const std::u16string& name, Va type, Dword number, Va buffer, Va size) {
    const auto value = service::encoded(name,x.wide());
    check(size && type,invalid_parameter);
    x.m.write(type,number);
    return output(x,buffer,size,value);
}
Va enum_providers(Context& x) { // (index, reserved, flags, type*, name, size*)
    return run(x,[&]() -> Va {
        check(!x.arg(1),invalid_parameter);
        check(!x.arg32(2),bad_flags);
        const auto root = std::u16string(defaults)+u"Provider";
        const auto names = registry_keys(x,local_machine,root);
        check(x.arg32(0) < names.size(),no_more_items);
        const auto& name = names[x.arg32(0)];
        const auto type = registry_value(x,local_machine,root+u'\\'+name,u"Type");
        return listed_name(x,name,x.arg(3),type ? dword_at(*type,0) : 0,x.arg(4),x.arg(5));
    });
}
Va enum_provider_types(Context& x) { // (index, reserved, flags, type*, name, size*)
    return run(x,[&]() -> Va {
        check(!x.arg(1),invalid_parameter);
        check(!x.arg32(2),bad_flags);
        const auto root = std::u16string(defaults)+u"Provider Types";
        const auto names = registry_keys(x,local_machine,root);
        check(x.arg32(0) < names.size(),no_more_items);
        const auto& name = names[x.arg32(0)];
        Dword type = 0;
        for (const auto c : name) if (c >= u'0' && c <= u'9') type = type*10+(c-u'0');
        const auto text = registry_text(x,local_machine,root+u'\\'+name,u"TypeName");
        return listed_name(x,text.value_or(u""),x.arg(3),type,x.arg(4),x.arg(5));
    });
}
Va get_default_provider(Context& x) { // (type, reserved, flags, name, size*)
    return run(x,[&]() -> Va {
        const auto type = x.arg32(0), flags = x.arg32(2);
        check(!x.arg(1),invalid_parameter);
        check(flags == 1 || flags == 2,bad_flags);
        check(type && type < 1000,bad_provider_type);
        const auto name = default_provider(x,type,flags == 1);
        check(name.has_value(),type_undefined);
        return output(x,x.arg(3),x.arg(4),service::encoded(*name,x.wide()));
    });
}
Va set_default_provider(Context& x, std::u16string name, Dword type, Dword flags) {
    check(type && type < 1000,bad_provider_type);
    check((flags & 3) == 1 || (flags & 3) == 2,bad_flags);
    check(!(flags & ~7u),bad_flags);
    const bool machine = flags & 1;
    const auto root = machine ? local_machine : current_user;
    const auto path = machine ? std::u16string(defaults)+u"Provider Types\\"+type_key(type)
                              : u"Software\\Microsoft\\Cryptography\\Provider "+type_key(type);
    Dword status{};
    if (flags & 4) { // CRYPT_DELETE_DEFAULT
        const Strings text(x,{path,u"Name"});
        status = Dword(CoreOps::invoke(x,A,"RegDeleteKeyValueW",{root,text.at[0],text.at[1]}));
        if (status == 2) status = 0;
    } else {
        check(!name.empty(),invalid_parameter);
        check(registry_value(x,local_machine,std::u16string(defaults)+u"Provider\\"+name,u"Type").has_value(),unknown_provider);
        status = set_registry_value(x,root,path,u"Name",1,service::encoded(name,true));
    }
    check(!status,status);
    return 1;
}
Va set_provider(Context& x) { // (name, type)
    return run(x,[&] { return set_default_provider(x,service::text(x,x.arg(0),x.wide()),x.arg32(1),2); });
}
Va set_provider_ex(Context& x) { // (name, type, reserved, flags)
    return run(x,[&]() -> Va {
        check(!x.arg(2),invalid_parameter);
        return set_default_provider(x,service::text(x,x.arg(0),x.wide()),x.arg32(1),x.arg32(3));
    });
}

// ---------------------------------------------------------------- session keys
struct CipherInfo { Cipher cipher; unsigned block, bytes; }; // bytes is 0 for a variable length
std::optional<CipherInfo> cipher_info(unsigned algorithm) {
    switch (algorithm) {
    case calg_rc2: return CipherInfo{Cipher::rc2,8,0};
    case calg_des: return CipherInfo{Cipher::des,8,8};
    case calg_3des_112: return CipherInfo{Cipher::triple_des,8,16};
    case calg_3des: return CipherInfo{Cipher::triple_des,8,24};
    case calg_aes128: return CipherInfo{Cipher::aes,16,16};
    case calg_aes192: return CipherInfo{Cipher::aes,16,24};
    case calg_aes256: return CipherInfo{Cipher::aes,16,32};
    default: return std::nullopt;
    }
}
bool salted(unsigned algorithm) { return algorithm == calg_rc2 || algorithm == calg_rc4; }
constexpr unsigned salt_size = 11;

void set_parity(Bytes& key) {
    for (auto& byte : key) {
        unsigned ones = 0;
        for (int i = 1; i < 8; ++i) ones += byte >> i & 1;
        byte = std::uint8_t((byte & 0xfe) | !(ones & 1));
    }
}
// Bytes of a new key from the bit length a caller asked for; 0 is the default.
unsigned key_bytes(const AlgorithmInfo& a, unsigned bits) {
    if (!bits) bits = a.standard;
    if (const auto info = cipher_info(a.id); info && info->bytes) {
        check(bits == a.standard || bits == info->bytes*8,bad_flags);
        return info->bytes;
    }
    check(bits >= a.minimum && bits <= a.maximum && !(bits & 7),bad_flags);
    return bits/8;
}
std::unique_ptr<Key> session_key(State& s, Va provider, unsigned algorithm, Bytes secret, Dword flags) {
    auto key = std::make_unique<Key>();
    key->provider = provider;
    key->algorithm = algorithm;
    if (flags & 1) key->permissions |= permit_export;
    if (algorithm == calg_des || algorithm == calg_3des || algorithm == calg_3des_112) set_parity(secret);
    if (algorithm == calg_rc2) key->effective = s.kind(provider) & weak ? 40 : unsigned(secret.size()*8);
    // A 40-bit key carries a zero salt unless the caller says otherwise.
    if (salted(algorithm) && secret.size() == 5 && !(flags & 0x10)) key->salt.resize(salt_size);
    if (const auto info = cipher_info(algorithm)) key->iv.resize(info->block);
    key->secret = std::move(secret);
    key->reset();
    return key;
}
const BlockCipher& block_cipher(Key& key) {
    if (!key.cipher) {
        const auto info = cipher_info(key.algorithm);
        check(info.has_value(),bad_key);
        key.cipher = std::make_shared<BlockCipher>(info->cipher,joined({key.secret,key.salt}),key.effective);
        check(key.cipher->valid(),bad_key);
    }
    return *key.cipher;
}

// Hash state shared by CryptHashData and the hashing of CryptEncrypt.
void hash_step(HashObject& hash) {
    run_chain(*hash.cipher,Chain::cbc,true,hash.chain,hash.pending,1);
    hash.pending.clear();
}
void hash_update(HashObject& hash, View data) {
    check(!hash.finished,bad_hash_state);
    if (hash.algorithm == calg_mac) {
        for (const auto byte : data) {
            hash.pending.push_back(byte);
            if (hash.pending.size() == hash.cipher->block()) hash_step(hash);
        }
        return;
    }
    check(hash.algorithm != calg_ssl3_shamd5,bad_algorithm);
    check(hash.digest.has_value(),bad_hash_state);
    hash.digest->update(data);
}
const Bytes& hash_value(HashObject& hash) {
    if (hash.finished) return hash.value;
    if (hash.algorithm == calg_mac) {
        const auto rest = hash.cipher->block()-hash.pending.size();
        hash.pending.resize(hash.cipher->block(),std::uint8_t(rest)); // padded as CryptEncrypt does
        hash_step(hash);
        hash.value = hash.chain;
    } else {
        check(hash.digest.has_value(),bad_hash_state);
        const auto kind = hash.digest->hash();
        hash.value = hash.digest->finish();
        if (hash.algorithm == calg_hmac) hash.value = digest_of(kind,{hash.outer,hash.value});
    }
    hash.finished = true;
    return hash.value;
}

// Encrypt or decrypt with a session key, in place.
void run_session(Key& key, bool encrypt, bool final, Bytes& data) {
    if (key.algorithm == calg_rc4) {
        if (!key.stream) key.stream.emplace(joined({key.secret,key.salt}));
        key.stream->run(data);
        if (final) key.reset();
        return;
    }
    check(!(encrypt && key.oversized),bad_key);
    const auto& cipher = block_cipher(key);
    check(key.mode != mode_ofb,bad_algorithm);
    const auto block = cipher.block();
    if (encrypt && final) data.resize(data.size()+block-data.size()%block,std::uint8_t(block-data.size()%block));
    check(data.size()%block == 0 && (encrypt || !final || !data.empty()),encrypt ? bad_data : bad_length);
    run_chain(cipher,key.mode == mode_ecb ? Chain::ecb : key.mode == mode_cfb ? Chain::cfb : Chain::cbc,encrypt,key.chain,data,
              std::max<unsigned>(key.feedback/8,1));
    if (!final) return;
    key.reset();
    if (encrypt) return;
    const auto count = data.back();
    check(count && count <= block && std::all_of(data.end()-count,data.end(),[&](auto b) { return b == count; }),bad_data);
    data.resize(data.size()-count);
}
constexpr View no_label{};
Bytes rsa_encrypt(const RsaKey& key, View data, bool oaep) {
    const auto padded = oaep ? pad_oaep(data,no_label,Hash::sha1,key.size()) : pad_encryption(data,key.size());
    check(!padded.empty(),bad_length);
    return reversed(rsa_public(key,padded));
}
Bytes rsa_decrypt(const RsaKey& key, View data, bool oaep) {
    check(key.is_private(),no_key);
    check(data.size() == key.size(),bad_data);
    const auto block = reversed(data);
    check(Number::from(block) < key.n,bad_data);
    const auto padded = rsa_private(key,block);
    auto plain = oaep ? unpad_oaep(padded,no_label,Hash::sha1) : unpad_encryption(padded);
    check(plain.has_value(),bad_data);
    return std::move(*plain);
}
const RsaKey& exchange_key(const Key& key) {
    check(key.pair && key.algorithm == rsa_exchange,bad_key);
    return std::get<RsaKey>(key.pair->key);
}

Va encrypt(Context& x) { // (key, hash, final, flags, data, size*, room)
    return locked(x,[&](State& s) -> Va {
        auto& key = s.get<Key>(x.arg(0));
        auto* hash = x.arg(1) ? &s.get<HashObject>(x.arg(1)) : nullptr;
        const bool final = x.arg32(2);
        const auto flags = x.arg32(3);
        const auto address = x.arg(4), size_address = x.arg(5);
        check(size_address,invalid_parameter);
        const auto size = x.m.read<Dword>(size_address);
        std::size_t total = size;
        if (key.pair) {
            const auto& rsa = exchange_key(key);
            check(!(flags & ~0x40u),bad_flags);
            check(final,bad_flags);
            total = rsa.size();
            check(!address || std::size_t(size)+(flags & 0x40 ? 42 : 11) <= total,bad_length);
        } else {
            check(!flags,bad_flags);
            if (const auto info = cipher_info(key.algorithm)) {
                check(!key.oversized,bad_key);
                check(key.mode != mode_ofb,bad_algorithm);
                check(final || size%info->block == 0,bad_length);
                if (final) total = (size/info->block+1)*std::size_t(info->block);
            } else {
                check(key.algorithm == calg_rc4,bad_key);
            }
        }
        if (!address) { x.m.write(size_address,Dword(total)); return 1; }
        if (x.arg32(6) < total) { x.m.write(size_address,Dword(total)); throw Fail{more_data}; }
        auto data = read(x,address,size);
        if (hash) hash_update(*hash,data);
        if (key.pair) data = rsa_encrypt(exchange_key(key),data,flags & 0x40);
        else run_session(key,true,final,data);
        if (!data.empty()) x.m.write(address,data.data(),data.size());
        x.m.write(size_address,Dword(data.size()));
        return 1;
    });
}
Va decrypt(Context& x) { // (key, hash, final, flags, data, size*)
    return locked(x,[&](State& s) -> Va {
        auto& key = s.get<Key>(x.arg(0));
        auto* hash = x.arg(1) ? &s.get<HashObject>(x.arg(1)) : nullptr;
        const bool final = x.arg32(2);
        const auto flags = x.arg32(3);
        check(x.arg(4) && x.arg(5),invalid_parameter);
        const auto size = x.m.read<Dword>(x.arg(5));
        check(size || !final,bad_length);
        check(!(flags & ~(key.pair ? 0x40u : 0u)),bad_flags);
        auto data = read(x,x.arg(4),size);
        if (key.pair) data = rsa_decrypt(exchange_key(key),data,flags & 0x40);
        else run_session(key,false,final,data);
        if (hash) hash_update(*hash,data);
        if (!data.empty()) x.m.write(x.arg(4),data.data(),data.size());
        x.m.write(x.arg(5),Dword(data.size()));
        return 1;
    });
}

// ---------------------------------------------------------------- key creation
std::unique_ptr<Key> pair_key(Va provider, std::shared_ptr<Pair> pair) {
    auto key = std::make_unique<Key>();
    key->provider = provider;
    key->algorithm = pair->algorithm;
    if (pair->exportable) key->permissions |= permit_export;
    key->pair = std::move(pair);
    return key;
}
Va generate_key(Context& x) { // (provider, algorithm, flags, key*)
    return run(x,[&]() -> Va {
        auto& s = state(x);
        const auto flags = x.arg32(2), bits = flags >> 16;
        auto id = x.arg32(1);
        std::unique_lock lock(s.mutex);
        const auto kind = s.kind(x.arg(0));
        check(x.arg(3),invalid_parameter);
        if (id == 1) id = kind & dss_family ? unsigned(calg_dh_sf) : rsa_exchange;
        if (id == 2) id = kind & dss_family ? dss_sign : rsa_sign;
        const auto& a = algorithm(kind,id);
        if (salted(id) || cipher_info(id)) {
            const auto size = key_bytes(a,bits);
            auto key = session_key(s,x.arg(0),id,random(size),flags);
            if (salted(id) && flags & 4 && kind != enhanced) key->salt = random(salt_size); // CRYPT_CREATE_SALT
            else if (flags & 4) key->salt.clear();
            x.m.write<Va>(x.arg(3),s.add(x,std::move(key)));
            return 1;
        }
        check((id & 0xe000) == 0xa000 || (id & 0xe000) == 0x2000,bad_algorithm);
        const auto size = bits ? bits : a.standard;
        check(size >= a.minimum && size <= a.maximum,bad_flags);
        const bool rsa = id == rsa_sign || id == rsa_exchange, diffie = id == calg_dh_sf || id == calg_dh_ephemeral;
        check(size%(rsa ? 8 : 64) == 0,rsa || diffie ? bad_flags : Dword(nt::invalid_parameter));
        // A long computation must not stop other threads.
        lock.unlock();
        auto pair = std::make_shared<Pair>();
        pair->algorithm = id;
        pair->exportable = flags & 1;
        if (rsa) {
            pair->key = rsa_generate(size);
        } else if (id == dss_sign) {
            pair->key = dsa_generate(size,160);
        } else {
            DhKey key;
            key.size = size/8;
            if (!(flags & 0x40)) { // CRYPT_PREGEN leaves the parameters to the caller
                key.p = dh_prime(size);
                key.g = 2;
                key.x = Number::random_below(key.p);
                key.y = power(key.g,key.x,key.p);
            }
            pair->key = std::move(key);
        }
        lock.lock();
        auto& p = s.get<Provider>(x.arg(0));
        if (pair->is_private() && id != calg_dh_ephemeral) store_pair(x,p,pair);
        x.m.write<Va>(x.arg(3),s.add(x,pair_key(x.arg(0),std::move(pair))));
        return 1;
    });
}
Va derive_key(Context& x) { // (provider, algorithm, hash, flags, key*)
    return locked(x,[&](State& s) -> Va {
        const auto kind = s.kind(x.arg(0));
        auto& hash = s.get<HashObject>(x.arg(2));
        const auto id = x.arg32(1), flags = x.arg32(3);
        check(x.arg(4),invalid_parameter);
        const auto& a = algorithm(kind,id);
        check(salted(id) || cipher_info(id),bad_algorithm);
        const auto size = key_bytes(a,flags >> 16);
        auto value = hash_value(hash);
        const bool sha2 = hash.algorithm >= 0x800c && hash.algorithm <= 0x800e;
        const auto info = cipher_info(id);
        const bool extended = !sha2 && (id == calg_3des || (info && info->cipher == Cipher::aes));
        if (extended || size > value.size()) {
            const auto function = Hash(hash.algorithm);
            check(hash_size(function),bad_length);
            Bytes inner(64,0x36), outer(64,0x5c);
            for (std::size_t i = 0; i < std::min<std::size_t>(value.size(),64); ++i) { inner[i] ^= value[i]; outer[i] ^= value[i]; }
            value = joined({digest_of(function,{inner}),digest_of(function,{outer})});
        }
        check(size <= value.size(),bad_length);
        auto key = session_key(s,x.arg(0),id,Bytes(value.begin(),value.begin()+size),flags);
        if (salted(id) && flags & 4) { // CRYPT_CREATE_SALT: the bytes of the hash after the key
            key->salt.clear();
            if (kind != enhanced)
                for (std::size_t i = size; i < value.size() && key->salt.size() < salt_size; ++i) key->salt.push_back(value[i]);
            key->rebuild();
        }
        x.m.write<Va>(x.arg(4),s.add(x,std::move(key)));
        return 1;
    });
}
Va destroy_key(Context& x) {
    return locked(x,[&](State& s) -> Va { s.remove<Key>(x.arg(0)); return 1; });
}
Va duplicate_key(Context& x) { // (key, reserved, flags, key*)
    return locked(x,[&](State& s) -> Va {
        const auto& key = s.get<Key>(x.arg(0));
        check(!x.arg(1) && x.arg(3),invalid_parameter);
        check(!x.arg32(2),bad_flags);
        x.m.write<Va>(x.arg(3),s.add(x,std::make_unique<Key>(key)));
        return 1;
    });
}
Va get_user_key(Context& x) { // (provider, specification, key*)
    return locked(x,[&](State& s) -> Va {
        auto& p = s.get<Provider>(x.arg(0));
        check(x.arg(2),invalid_parameter);
        check(x.arg32(1) == 1 || x.arg32(1) == 2,no_key);
        auto pair = stored_pair(x,p,x.arg32(1));
        check(pair != nullptr,no_key);
        x.m.write<Va>(x.arg(2),s.add(x,pair_key(x.arg(0),std::move(pair))));
        return 1;
    });
}

// ---------------------------------------------------------------- key blobs
// The shared secret of two Diffie-Hellman keys becomes a session key of the
// algorithm that KP_ALGID names, by the rule of CryptDeriveKey over SHA-1.
Bytes agreed_secret(View shared, std::size_t size) {
    const auto value = digest_of(Hash::sha1,{shared});
    Bytes inner(64,0x36), outer(64,0x5c);
    for (std::size_t i = 0; i < value.size(); ++i) { inner[i] ^= value[i]; outer[i] ^= value[i]; }
    auto out = joined({digest_of(Hash::sha1,{inner}),digest_of(Hash::sha1,{outer})});
    out.resize(size);
    return out;
}
Va import_key(Context& x) { // (provider, blob, size, key, flags, key*)
    return locked(x,[&](State& s) -> Va {
        auto& p = s.get<Provider>(x.arg(0));
        const auto kind = p.info->id;
        const auto flags = x.arg32(4);
        check(x.arg(1) && x.arg(5),invalid_parameter);
        auto* wrapping = x.arg(3) ? &s.get<Key>(x.arg(3)) : nullptr;
        auto blob = read(x,x.arg(1),x.arg32(2));
        check(blob.size() >= 12,bad_data);
        check(blob[1] == 2,bad_version);
        const auto id = dword_at(blob,4);
        const auto finish = [&](std::unique_ptr<Key> key) -> Va {
            x.m.write<Va>(x.arg(5),s.add(x,std::move(key)));
            return 1;
        };
        const auto session = [&](Bytes secret, bool limited) {
            if (id == calg_tls1_master && kind & (schannel|dh_schannel)) {
                auto key = std::make_unique<Key>();
                key->provider = x.arg(0);
                key->algorithm = id;
                key->secret = std::move(secret);
                return key;
            }
            const auto& a = algorithm(kind,id);
            const auto info = cipher_info(id);
            check(info || id == calg_rc4,bad_type);
            const bool any = id == calg_rc2 && flags & 0x100; // CRYPT_IPSEC_HMAC_KEY
            if (info && info->bytes) check(secret.size() == info->bytes,bad_data);
            else check(!secret.empty() && (!limited || any || secret.size()*8 <= a.maximum),bad_data);
            if (!any && secret.size() > 64) secret.resize(64);
            const bool oversized = !info || info->bytes ? false : secret.size()*8 > a.maximum;
            auto key = session_key(s,x.arg(0),id,std::move(secret),flags);
            key->oversized = oversized;
            return key;
        };
        switch (blob[0]) {
        case 6: case 7: { // PUBLICKEYBLOB, PRIVATEKEYBLOB
            const bool diffie = id == calg_dh_sf || id == calg_dh_ephemeral;
            check(!diffie || kind & dh_family,bad_algorithm);
            algorithm(kind,id);
            if (blob[0] == 6 && diffie) {
                check(wrapping && wrapping->pair && std::holds_alternative<DhKey>(wrapping->pair->key),bad_key);
                const auto& own = std::get<DhKey>(wrapping->pair->key);
                const auto peer = pair_from_blob(blob);
                const auto& y = std::get<DhKey>(peer->key).y;
                check(!own.x.zero() && Number(1) < y && y < own.p,bad_data);
                auto key = std::make_unique<Key>();
                key->provider = x.arg(0);
                key->algorithm = calg_agreed;
                if (flags & 1) key->permissions |= permit_export;
                key->secret = power(y,own.x,own.p).bytes(own.size);
                return finish(std::move(key));
            }
            if (blob[0] == 7 && wrapping) { // encrypted behind the header
                check(!wrapping->pair,bad_key);
                Bytes body(blob.begin()+8,blob.end());
                run_session(*wrapping,false,true,body);
                blob = joined({View(blob).first(8),body});
            }
            auto pair = pair_from_blob(blob);
            check(pair->bits() <= algorithm(kind,id).maximum,bad_data);
            pair->exportable = blob[0] == 6 ? false : flags & 1;
            if (blob[0] == 7) store_pair(x,p,pair);
            wipe(blob);
            return finish(pair_key(x.arg(0),std::move(pair)));
        }
        case 1: { // SIMPLEBLOB
            const View body = View(blob).subspan(12);
            if (!wrapping || wrapping->pair) {
                std::shared_ptr<Pair> pair = wrapping ? wrapping->pair : stored_pair(x,p,1);
                check(pair != nullptr,no_key);
                check(pair->algorithm == rsa_exchange,bad_key);
                check(dword_at(blob,8) == rsa_exchange,bad_algorithm);
                const auto& rsa = std::get<RsaKey>(pair->key);
                check(body.size() >= rsa.size(),bad_data);
                return finish(session(rsa_decrypt(rsa,body.first(rsa.size()),flags & 0x40),false));
            }
            check(dword_at(blob,8) == wrapping->algorithm,bad_algorithm);
            Bytes secret(body.begin(),body.end());
            run_session(*wrapping,false,true,secret);
            return finish(session(std::move(secret),true));
        }
        case 8: { // PLAINTEXTKEYBLOB
            const auto size = dword_at(blob,8);
            check(blob.size()-12 >= size,bad_data);
            return finish(session(Bytes(blob.begin()+12,blob.begin()+12+size),true));
        }
        default: throw Fail{bad_type};
        }
    });
}
Va export_key(Context& x) { // (key, wrapping key, type, flags, data, size*)
    return locked(x,[&](State& s) -> Va {
        auto& key = s.get<Key>(x.arg(0));
        auto* wrapping = x.arg(1) ? &s.get<Key>(x.arg(1)) : nullptr;
        const auto type = x.arg32(2), flags = x.arg32(3);
        check(x.arg(5),invalid_parameter);
        const auto exportable = [&] { check(key.pair ? key.pair->exportable : key.permissions & permit_export,bad_key_state); };
        Bytes blob;
        switch (type) {
        case 6:
            check(key.pair != nullptr,bad_key);
            check(!wrapping,invalid_parameter);
            blob = pair_blob(*key.pair,false);
            break;
        case 7:
            check(key.pair && key.pair->is_private(),bad_key);
            exportable();
            blob = pair_blob(*key.pair,true);
            if (wrapping) {
                check(!wrapping->pair,bad_key);
                Bytes body(blob.begin()+8,blob.end());
                run_session(*wrapping,true,true,body);
                blob = joined({View(blob).first(8),body});
            }
            break;
        case 1: {
            check(!key.pair,bad_key);
            check(wrapping,invalid_parameter);
            exportable();
            Bytes body;
            if (wrapping->pair) {
                body = rsa_encrypt(exchange_key(*wrapping),key.secret,flags & 0x40);
            } else {
                body = key.secret;
                run_session(*wrapping,true,true,body);
            }
            blob = joined({dwords({0x201,key.algorithm,wrapping->algorithm}),body});
            break;
        }
        case 8:
            check(!key.pair,bad_key);
            check(!wrapping,invalid_parameter);
            exportable();
            blob = joined({dwords({0x208,key.algorithm,Dword(key.secret.size())}),key.secret});
            break;
        default: throw Fail{bad_type};
        }
        const auto result = output(x,x.arg(4),x.arg(5),blob);
        wipe(blob);
        return result;
    });
}

// ---------------------------------------------------------------- key parameters
Va get_key_parameter(Context& x) { // (key, parameter, data, size*, flags)
    return locked(x,[&](State& s) -> Va {
        auto& key = s.get<Key>(x.arg(0));
        const auto out = [&](const Bytes& value) { return output(x,x.arg(2),x.arg(3),value); };
        const auto number = [&](Dword value) { return out(dwords({value})); };
        const auto info = cipher_info(key.algorithm);
        const auto session = [&] { check(!key.pair,bad_key); };
        const auto component = [&](auto pick) {
            check(key.pair && !std::holds_alternative<RsaKey>(key.pair->key),bad_type);
            return std::visit([&](const auto& k) -> Va {
                if constexpr (requires { k.g; }) return out(pick(k));
                else return 0;
            },key.pair->key);
        };
        switch (x.arg32(1)) {
        case 1: session(); return out(key.iv);                        // KP_IV
        case 2: session(); return out(key.salt);                      // KP_SALT
        case 3: session(); return number(1);                          // KP_PADDING: PKCS5
        case 4: session(); return number(info ? key.mode : 0);        // KP_MODE
        case 5: session(); return number(info ? key.feedback : 0);    // KP_MODE_BITS
        case 6: return number(key.permissions);                       // KP_PERMISSIONS
        case 7: return number(key.algorithm);                         // KP_ALGID
        case 8: return number(key.pair ? key.pair->bits() : info ? info->block*8 : 0); // KP_BLOCKLEN
        case 9: return number(key.pair ? key.pair->bits() : Dword(key.secret.size()*8)); // KP_KEYLEN
        case 11: return component([](const auto& k) { return k.p.little(k.size); }); // KP_P
        case 12: return component([](const auto& k) { return k.g.little(k.size); }); // KP_G
        case 13: { // KP_Q
            const auto* dsa = key.pair ? std::get_if<DsaKey>(&key.pair->key) : nullptr;
            check(dsa,bad_type);
            return out(dsa->q.little(dsa->group));
        }
        case 19: // KP_EFFECTIVE_KEYLEN
            session();
            return number(key.algorithm == calg_rc2 ? key.effective : Dword(key.secret.size()*8));
        default: throw Fail{bad_type};
        }
    });
}
Va set_key_parameter(Context& x) { // (key, parameter, data, flags)
    return locked(x,[&](State& s) -> Va {
        auto& key = s.get<Key>(x.arg(0));
        const auto kind = s.kind(key.provider);
        const auto parameter = x.arg32(1);
        const auto address = x.arg(2);
        const auto number = [&] { check(address,invalid_parameter); return x.m.read<Dword>(address); };
        const auto blob = [&] { check(address,invalid_parameter); return read(x,x.m.read<Va>(address+8),x.m.read<Dword>(address)); };
        const auto info = cipher_info(key.algorithm);
        auto* diffie = key.pair ? std::get_if<DhKey>(&key.pair->key) : nullptr;
        if (parameter == 6) { // KP_PERMISSIONS; the right to export cannot be added
            const auto value = number();
            check(!(value & permit_export) || key.permissions & permit_export,bad_data);
            return 1;
        }
        if (diffie) {
            switch (parameter) {
            case 11: case 12: { // KP_P, KP_G
                const auto value = Number::from(reversed(blob()));
                check(!value.zero() && value.bits() <= diffie->size*8,bad_data);
                check(parameter == 12 || value.odd(),bad_data);
                (parameter == 11 ? diffie->p : diffie->g) = value;
                return 1;
            }
            case 14: // KP_X: choose the secret
                check(!address,invalid_parameter);
                check(!diffie->p.zero() && !diffie->g.zero(),bad_key_state);
                diffie->x = Number::random_below(diffie->p);
                diffie->y = power(diffie->g,diffie->x,diffie->p);
                if (key.algorithm != calg_dh_ephemeral) store_pair(x,s.get<Provider>(key.provider),key.pair);
                return 1;
            default: throw Fail{bad_type};
            }
        }
        check(!key.pair,bad_type);
        switch (parameter) {
        case 1: // KP_IV
            check(address,invalid_parameter);
            check(info.has_value(),bad_type);
            key.iv = read(x,address,info->block);
            key.reset();
            return 1;
        case 2: // KP_SALT; the enhanced providers keep no salt
            check(salted(key.algorithm),bad_type);
            if (kind & (base|strong|dss_dh)) key.salt = read(x,address,salt_size);
            else key.salt.clear();
            key.rebuild();
            return 1;
        case 10: { // KP_SALT_EX
            check(salted(key.algorithm),bad_type);
            check(address && x.m.read<Dword>(address) <= 24,bad_data);
            key.salt = blob();
            key.rebuild();
            return 1;
        }
        case 3: check(number() == 1,bad_data); return 1; // KP_PADDING: PKCS5 only
        case 4: { // KP_MODE
            const auto value = number();
            check(info.has_value(),bad_type);
            check(value == mode_cbc || value == mode_ecb || value == mode_cfb || (value == mode_ofb && kind & rsa_family),bad_data);
            key.mode = value;
            key.reset();
            return 1;
        }
        case 5: { // KP_MODE_BITS
            const auto value = number();
            check(info.has_value(),bad_type);
            check(value == 8 || value == info->block*8,bad_data);
            key.feedback = value;
            return 1;
        }
        case 7: { // KP_ALGID turns an agreed secret into a session key
            const auto id = number();
            check(key.algorithm == calg_agreed,bad_type);
            const auto& a = algorithm(kind,id & 0xffff);
            check(salted(a.id) || cipher_info(a.id),bad_algorithm);
            auto next = session_key(s,key.provider,a.id,agreed_secret(key.secret,key_bytes(a,0)),key.permissions & permit_export ? 1 : 0);
            wipe(key.secret);
            key = *next;
            return 1;
        }
        case 19: { // KP_EFFECTIVE_KEYLEN
            const auto value = number();
            check(key.algorithm == calg_rc2,bad_type);
            check(value && value <= 1024 && (value <= 56 || !(kind & weak)),bad_data);
            key.effective = value;
            key.rebuild();
            return 1;
        }
        case 21: case 22: // KP_CLIENT_RANDOM, KP_SERVER_RANDOM
            check(key.algorithm == calg_tls1_master,bad_type);
            key.parameters[parameter] = blob();
            return 1;
        default: throw Fail{bad_type};
        }
    });
}

// ---------------------------------------------------------------- hashes
Va create_hash(Context& x) { // (provider, algorithm, key, flags, hash*)
    return locked(x,[&](State& s) -> Va {
        const auto kind = s.kind(x.arg(0));
        const auto id = x.arg32(1);
        check(x.arg(4),invalid_parameter);
        check(!x.arg32(3),bad_flags);
        // Current Windows no longer derives TLS keys through this interface.
        check(id != calg_master_hash,invalid_parameter);
        check((id & 0xe000) == 0x8000,bad_algorithm);
        algorithm(kind,id);
        auto hash = std::make_unique<HashObject>();
        hash->provider = x.arg(0);
        hash->algorithm = id;
        if (id == calg_mac || id == calg_hmac) {
            check(x.arg(2),bad_key);
            auto& key = s.get<Key>(x.arg(2));
            check(!key.pair,bad_key);
            if (id == calg_mac) {
                check(cipher_info(key.algorithm).has_value(),bad_key);
                block_cipher(key);
                hash->cipher = key.cipher;
                hash->chain.resize(hash->cipher->block());
            } else {
                hash->secret = key.secret;
            }
        } else if (id != calg_ssl3_shamd5) {
            hash->digest.emplace(Hash(id));
        }
        x.m.write<Va>(x.arg(4),s.add(x,std::move(hash)));
        return 1;
    });
}
Va destroy_hash(Context& x) {
    return locked(x,[&](State& s) -> Va { s.remove<HashObject>(x.arg(0)); return 1; });
}
Va duplicate_hash(Context& x) { // (hash, reserved, flags, hash*)
    return locked(x,[&](State& s) -> Va {
        const auto& hash = s.get<HashObject>(x.arg(0));
        check(!x.arg(1) && x.arg(3),invalid_parameter);
        check(!x.arg32(2),bad_flags);
        x.m.write<Va>(x.arg(3),s.add(x,std::make_unique<HashObject>(hash)));
        return 1;
    });
}
Va hash_data(Context& x) { // (hash, data, size, flags)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        check(!(x.arg32(3) & ~1u),bad_flags); // CRYPT_USERDATA
        check(!hash.finished,bad_hash_state);
        const auto size = x.arg32(2);
        check(x.arg(1) || !size,invalid_parameter);
        if (!size) hash_update(hash,{});
        else {
            const auto capacity = std::min<Dword>(size,1u << 20);
            auto part = std::make_unique_for_overwrite<std::uint8_t[]>(capacity);
            for (Dword at = 0; at < size;) {
                const auto n = std::min(capacity,size-at);
                x.m.read(x.arg(1)+at,part.get(),n);
                hash_update(hash,View(part.get(),n));
                at += n;
            }
        }
        return 1;
    });
}
Va hash_session_key(Context& x) { // (hash, key, flags)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        const auto& key = s.get<Key>(x.arg(1));
        check(!(x.arg32(2) & ~1u),bad_flags);
        check(!key.pair,bad_key);
        hash_update(hash,x.arg32(2) & 1 ? reversed(key.secret) : key.secret); // CRYPT_LITTLE_ENDIAN
        return 1;
    });
}
Va get_hash_parameter(Context& x) { // (hash, parameter, data, size*, flags)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        check(x.arg(3),invalid_parameter);
        check(!x.arg32(4),bad_flags);
        switch (x.arg32(1)) {
        case 1: return output(x,x.arg(2),x.arg(3),dwords({hash.algorithm}));
        case 2: {
            const auto size = hash.size();
            if (!x.arg(2) || x.m.read<Dword>(x.arg(3)) < size) return output(x,x.arg(2),x.arg(3),Bytes(size));
            return output(x,x.arg(2),x.arg(3),hash_value(hash));
        }
        case 4: return output(x,x.arg(2),x.arg(3),dwords({hash.size()}));
        default: throw Fail{bad_type};
        }
    });
}
Va set_hash_parameter(Context& x) { // (hash, parameter, data, flags)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        const auto address = x.arg(2);
        check(address,invalid_parameter);
        switch (x.arg32(1)) {
        case 2: // HP_HASHVAL
            check(!hash.finished,bad_hash_state);
            hash.value = read(x,address,hash.size());
            hash.finished = true;
            return 1;
        case 5: { // HP_HMAC_INFO {algorithm, inner, size, outer, size}
            check(hash.algorithm == calg_hmac,bad_type);
            const auto function = Hash(x.m.read<Dword>(address));
            check(hash_size(function) && find_algorithm(s.kind(hash.provider),unsigned(function)),bad_algorithm);
            const auto block = hash_block_size(function);
            auto inner = read(x,x.m.read<Va>(address+8),x.m.read<Va>(address+8) ? x.m.read<Dword>(address+16) : 0);
            auto outer = read(x,x.m.read<Va>(address+24),x.m.read<Va>(address+24) ? x.m.read<Dword>(address+32) : 0);
            if (inner.empty()) inner.assign(block,0x36);
            if (outer.empty()) outer.assign(block,0x5c);
            const auto key = hash.secret.size() > block ? digest_of(function,{hash.secret}) : hash.secret;
            if (inner.size() < key.size()) inner.resize(key.size());
            if (outer.size() < key.size()) outer.resize(key.size());
            for (std::size_t i = 0; i < key.size(); ++i) { inner[i] ^= key[i]; outer[i] ^= key[i]; }
            hash.digest.emplace(function);
            hash.digest->update(inner);
            hash.outer = std::move(outer);
            return 1;
        }
        default: throw Fail{bad_type};
        }
    });
}

// ---------------------------------------------------------------- signatures
Hash signed_function(const HashObject& hash) { return hash_size(Hash(hash.algorithm)) ? Hash(hash.algorithm) : Hash::none; }
void hash_description(Context& x, HashObject& hash, Va description) {
    if (!description || hash.finished) return;
    auto bytes = service::encoded(service::text(x,description,x.wide()),true);
    bytes.resize(bytes.size()-2);
    hash_update(hash,bytes);
}
Va sign_hash(Context& x) { // (hash, key specification, description, flags, signature, size*)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        auto& p = s.get<Provider>(hash.provider);
        check(x.arg(5),invalid_parameter);
        check(!(x.arg32(3) & ~1u),bad_flags); // CRYPT_NOHASHOID
        check(x.arg32(1) == 1 || x.arg32(1) == 2,bad_algorithm);
        const auto pair = stored_pair(x,p,x.arg32(1));
        check(pair != nullptr,no_key);
        const auto* rsa = std::get_if<RsaKey>(&pair->key);
        const auto* dsa = std::get_if<DsaKey>(&pair->key);
        check(rsa || dsa,bad_key);
        const auto size = rsa ? rsa->size() : 40;
        const auto room = x.m.read<Dword>(x.arg(5));
        x.m.write(x.arg(5),Dword(size));
        if (!x.arg(4)) return 1;
        check(room >= size,more_data);
        hash_description(x,hash,x.arg(2));
        const auto& value = hash_value(hash);
        Bytes signature;
        if (rsa) {
            const auto padded = pad_signature(value,x.arg32(3) & 1 ? Hash::none : signed_function(hash),size);
            check(!padded.empty(),bad_length);
            signature = reversed(rsa_private(*rsa,padded));
        } else {
            const auto both = dsa_sign(*dsa,value);
            signature = joined({reversed(View(both).first(20)),reversed(View(both).subspan(20))});
        }
        x.m.write(x.arg(4),signature.data(),signature.size());
        return 1;
    });
}
Va verify_signature(Context& x) { // (hash, signature, size, key, description, flags)
    return locked(x,[&](State& s) -> Va {
        auto& hash = s.get<HashObject>(x.arg(0));
        const auto& key = s.get<Key>(x.arg(3));
        check(x.arg(1),invalid_parameter);
        check(!(x.arg32(5) & ~1u),bad_flags);
        check(key.pair != nullptr,bad_key);
        const auto* rsa = std::get_if<RsaKey>(&key.pair->key);
        const auto* dsa = std::get_if<DsaKey>(&key.pair->key);
        check(rsa || dsa,bad_key);
        const auto size = rsa ? rsa->size() : 40;
        check(x.arg32(2) == size,bad_signature);
        const auto signature = read(x,x.arg(1),size);
        hash_description(x,hash,x.arg(4));
        const auto& value = hash_value(hash);
        if (dsa) {
            check(dsa_verify(*dsa,value,joined({reversed(View(signature).first(20)),reversed(View(signature).subspan(20))})),bad_signature);
            return 1;
        }
        const auto block = reversed(signature);
        check(Number::from(block) < rsa->n,bad_signature);
        // The providers take a signature with or without the hash's identifier.
        const auto opened = rsa_public(*rsa,block);
        check(opened == pad_signature(value,signed_function(hash),size) || opened == pad_signature(value,Hash::none,size),bad_signature);
        return 1;
    });
}

constexpr CoreOps::Entry entries[]{
    {A,"CryptAcquireContextA",acquire}, {A,"CryptAcquireContextW",acquire}, {A,"CryptReleaseContext",release},
    {A,"CryptContextAddRef",add_reference}, {A,"CryptGenRandom",gen_random}, {A,"CryptGetProvParam",get_provider_parameter},
    {A,"CryptSetProvParam",set_provider_parameter}, {A,"CryptEnumProvidersA",enum_providers}, {A,"CryptEnumProvidersW",enum_providers},
    {A,"CryptEnumProviderTypesA",enum_provider_types}, {A,"CryptEnumProviderTypesW",enum_provider_types},
    {A,"CryptGetDefaultProviderA",get_default_provider}, {A,"CryptGetDefaultProviderW",get_default_provider},
    {A,"CryptSetProviderA",set_provider}, {A,"CryptSetProviderW",set_provider}, {A,"CryptSetProviderExA",set_provider_ex},
    {A,"CryptSetProviderExW",set_provider_ex}, {A,"CryptGenKey",generate_key}, {A,"CryptDeriveKey",derive_key},
    {A,"CryptDestroyKey",destroy_key}, {A,"CryptDuplicateKey",duplicate_key}, {A,"CryptGetUserKey",get_user_key},
    {A,"CryptImportKey",import_key}, {A,"CryptExportKey",export_key}, {A,"CryptGetKeyParam",get_key_parameter},
    {A,"CryptSetKeyParam",set_key_parameter}, {A,"CryptEncrypt",encrypt}, {A,"CryptDecrypt",decrypt},
    {A,"CryptCreateHash",create_hash}, {A,"CryptDestroyHash",destroy_hash}, {A,"CryptDuplicateHash",duplicate_hash},
    {A,"CryptHashData",hash_data}, {A,"CryptHashSessionKey",hash_session_key}, {A,"CryptGetHashParam",get_hash_parameter},
    {A,"CryptSetHashParam",set_hash_parameter}, {A,"CryptSignHashA",sign_hash}, {A,"CryptSignHashW",sign_hash},
    {A,"CryptVerifySignatureA",verify_signature}, {A,"CryptVerifySignatureW",verify_signature},
};
} // namespace

std::span<const CoreOps::Entry> CoreOps::capi() { return entries; }

} // namespace transmute::win64
