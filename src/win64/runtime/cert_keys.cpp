// The crypt32 functions that join certificates and keys: public keys to and
// from CryptoAPI and CNG, private keys through CERT_KEY_PROV_INFO, signing,
// and self-signed certificates. The keys stay with advapi32 and bcrypt.
#include "win64/host/darwin/random.hpp"
#include "win64/runtime/der.hpp"
#include "win64/runtime/key_pairs.hpp"
#include "win64/runtime/nt_util.hpp"

#include <cstdio>

namespace transmute::win64 {
namespace {
using namespace nt_service;
using crypto::RsaKey;
using crypto::Number;
using crypto::joined;
using der::View;
using service::Bytes;
constexpr std::string_view C = "crypt32.dll", A = "advapi32.dll", B = "bcrypt.dll";

constexpr Dword file_missing = 2, invalid_parameter = 87, more_data = 234;
constexpr Dword x509 = 1, bad_algorithm = 0x80090008, no_key = 0x8009000d, bad_public_key = 0x80090015,
    not_supported = 0x80090029, no_key_property = 0x8009200b, access_violation = 0xc0000005, invalid_argument = 0x80070057,
    out_of_memory = 0x8007000e;
constexpr Dword at_exchange = 1, at_signature = 2;
constexpr Dword property_provider = 2, property_context = 5;
constexpr std::string_view rsa_oid = "1.2.840.113549.1.1.1", dsa_oid = "1.2.840.10040.4.1", ec_oid = "1.2.840.10045.2.1";

struct Fail { Dword code; };
void check(bool condition, Dword code) { if (!condition) throw Fail{code}; }
// A nested call that failed has set the last error already.
struct Failed {};
Va must(Va result) { if (!result) throw Failed{}; return result; }

template <Va (*body)(Context&)> Va guarded(Context& x) {
    try { return body(x); }
    catch (const Fail& e) { return x.fail(e.code); }
    catch (const Failed&) { return 0; }
    catch (const der::Error& e) { return x.fail(e.code); }
    catch (const MemoryFault&) { return x.fail(access_violation); }
    catch (const std::bad_alloc&) { return x.fail(out_of_memory); }
}

using Scratch = decltype(CoreOps::scratch(std::declval<Context&>(),0));

Bytes read(Context& x, Va address, std::size_t size) {
    Bytes out(size);
    if (size) x.m.read(address,out.data(),size);
    return out;
}
// CRYPT_DATA_BLOB {DWORD cbData; BYTE* pbData}
Bytes blob(Context& x, Va at) { return read(x,x.m.read<Va>(at+8),x.m.read<Dword>(at)); }
std::string object_id(Context& x, Va algorithm) {
    const auto name = algorithm ? x.m.read<Va>(algorithm) : 0;
    return name ? x.c.narrow(name,256) : std::string{};
}
Va last_error(Context& x) { return x.c.error(); }

// The usual size protocol: no buffer asks for the size.
Va deliver(Context& x, View data, Va output, Va size) {
    check(size,invalid_parameter);
    const auto given = x.m.read<Dword>(size);
    x.m.write(size,Dword(data.size()));
    if (!output) return 1;
    check(given >= data.size(),more_data);
    if (!data.empty()) x.m.write(output,data.data(),data.size());
    return 1;
}
Va deliver(Context& x, service::Block& block, Va output, Va size) {
    check(size,invalid_parameter);
    const auto given = x.m.read<Dword>(size);
    x.m.write(size,Dword(block.size()));
    if (!output) return 1;
    check(given >= block.size(),more_data);
    block.write(x.m,output);
    return 1;
}

Bytes reversed(View data) { return {data.rbegin(),data.rend()}; }
Bytes der_number(const Number& value) { return der::tlv(der::integer,der::integer_content(reversed(value.bytes()),true)); }
Number number_of(const der::Node& node) { return Number::from(node.content); }
Bytes oid_element(std::string_view oid) { return der::tlv(der::oid,der::oid_content(oid)); }

struct PublicKey { std::string oid; Bytes parameters, key; };
service::Block key_info(const PublicKey& key, std::string_view oid) {
    // CERT_PUBLIC_KEY_INFO {{LPSTR; {DWORD; BYTE*}}; {DWORD; BYTE*; DWORD}}
    service::Block out(48);
    std::string name(oid.empty() ? key.oid : oid);
    out.link(0,out.append(name.c_str(),name.size()+1));
    out.put(8,Dword(key.parameters.size()));
    out.data(16,key.parameters);
    out.put(24,Dword(key.key.size()));
    out.data(32,key.key);
    return out;
}

Bytes exported_blob(Context& x, Va key, Dword type) {
    const auto size = CoreOps::scratch(x,8);
    must(CoreOps::invoke(x,A,"CryptExportKey",{key,0,type,0,0,size.address}));
    const auto length = x.m.read<Dword>(size.address);
    const auto buffer = CoreOps::scratch(x,length);
    must(CoreOps::invoke(x,A,"CryptExportKey",{key,0,type,0,buffer.address,size.address}));
    return read(x,buffer.address,x.m.read<Dword>(size.address));
}

// The public key of a provider's key pair, as SubjectPublicKeyInfo has it.
PublicKey public_key(Context& x, Va provider, Dword spec) {
    const auto handle = CoreOps::scratch(x,8);
    if (!CoreOps::invoke(x,A,"CryptGetUserKey",{provider,spec ? spec : at_exchange,handle.address}) && spec) throw Failed{};
    auto key = x.m.read<Va>(handle.address);
    if (!key) { must(CoreOps::invoke(x,A,"CryptGetUserKey",{provider,at_signature,handle.address})); key = x.m.read<Va>(handle.address); }
    Bytes data;
    try { data = exported_blob(x,key,6); }
    catch (...) { CoreOps::invoke(x,A,"CryptDestroyKey",{key}); throw; }
    CoreOps::invoke(x,A,"CryptDestroyKey",{key});
    if (const auto rsa = crypto::rsa_from_blob(data))
        return {std::string(rsa_oid),{5,0},der::tlv(der::sequence,joined({der_number(rsa->n),der_number(rsa->e)}))};
    if (const auto dsa = crypto::dsa_from_blob(data))
        return {std::string(dsa_oid),der::tlv(der::sequence,joined({der_number(dsa->p),der_number(dsa->q),der_number(dsa->g)})),
                der_number(dsa->y)};
    throw Fail{bad_algorithm};
}

// CryptExportPublicKeyInfo(provider, spec, encoding, info, size*) and
// CryptExportPublicKeyInfoEx(provider, spec, encoding, oid, flags, aux, info, size*)
Va export_key(Context& x) {
    const bool extended = x.name.ends_with("Ex");
    check(x.arg(0),invalid_parameter);
    check(x.arg32(2) & x509,file_missing);
    std::string oid;
    if (extended && x.arg(3) > 0xffff) oid = x.c.narrow(x.arg(3),256);
    auto info = key_info(public_key(x,x.arg(0),x.arg32(1)),oid);
    return extended ? deliver(x,info,x.arg(6),x.arg(7)) : deliver(x,info,x.arg(3),x.arg(4));
}

struct Curve { std::string_view oid; unsigned bits; Dword ecdsa_public, ecdh_public; };
constexpr Curve curves[]{ // BCRYPT_ECDSA_PUBLIC_*_MAGIC and BCRYPT_ECDH_PUBLIC_*_MAGIC
    {"1.2.840.10045.3.1.7",256,0x31534345,0x314b4345}, {"1.3.132.0.34",384,0x33534345,0x334b4345},
    {"1.3.132.0.35",521,0x35534345,0x354b4345},
};
constexpr Dword rsa_public_magic = 0x31415352;

// CryptExportPublicKeyInfoFromBCryptKeyHandle(key, encoding, oid, flags, aux, info, size*)
Va export_cng_key(Context& x) {
    check(x.arg32(1) & x509,file_missing);
    const auto name = CoreOps::scratch(x,64), size = CoreOps::scratch(x,8);
    const auto type = service::encoded(u"PUBLICBLOB",true);
    x.m.write(name.address,type.data(),type.size());
    auto run = [&](Va buffer, Va length) {
        const auto status = Dword(CoreOps::invoke(x,B,"BCryptExportKey",{x.arg(0),0,name.address,buffer,length,size.address,0}));
        check(!status,status);
    };
    run(0,0);
    const auto length = x.m.read<Dword>(size.address);
    const auto buffer = CoreOps::scratch(x,length);
    run(buffer.address,length);
    const auto data = read(x,buffer.address,length);
    auto field = [&](std::size_t at) { Dword v; std::memcpy(&v,data.data()+at,4); return v; };
    check(data.size() >= 8,bad_algorithm);
    PublicKey key;
    if (field(0) == rsa_public_magic && data.size() >= 24) {
        const auto e = field(8), n = field(12);
        check(24+std::size_t(e)+n <= data.size(),bad_algorithm);
        const View all(data);
        key = {std::string(rsa_oid),{5,0},der::tlv(der::sequence,joined({der_number(Number::from(all.subspan(24+e,n))),
                                                                         der_number(Number::from(all.subspan(24,e)))}))};
    } else {
        const Curve* curve{};
        for (const auto& item : curves) if (field(0) == item.ecdsa_public || field(0) == item.ecdh_public) curve = &item;
        check(curve,bad_algorithm);
        key = {std::string(ec_oid),oid_element(curve->oid),{4}};
        key.key.insert(key.key.end(),data.begin()+8,data.end());
    }
    std::string oid;
    if (x.arg(2) > 0xffff) oid = x.c.narrow(x.arg(2),256);
    auto info = key_info(key,oid);
    return deliver(x,info,x.arg(5),x.arg(6));
}

PublicKey read_key(Context& x, Va info) {
    PublicKey out{object_id(x,info),blob(x,info+8),blob(x,info+24)};
    // A signature algorithm of PKCS #1 names an RSA key as well.
    if (out.oid.starts_with("1.2.840.113549.1.1.")) out.oid = rsa_oid;
    return out;
}

RsaKey rsa_key(const PublicKey& key) {
    const auto node = der::read(key.key);
    check(node.tag == der::sequence,der::bad_tag);
    der::Cursor fields(node);
    RsaKey out;
    out.n = number_of(fields.next(der::integer));
    out.e = number_of(fields.next(der::integer));
    return out;
}

// CryptImportPublicKeyInfo(provider, encoding, info, key*) and
// CryptImportPublicKeyInfoEx(provider, encoding, info, algorithm, flags, aux, key*)
Va import_key(Context& x) {
    const bool extended = x.name.ends_with("Ex");
    const auto output = extended ? x.arg(6) : x.arg(3);
    check(x.arg32(1) & x509,file_missing);
    check(x.arg(0) && output,invalid_parameter);
    const auto key = read_key(x,x.arg(2));
    const auto algorithm = extended ? x.arg32(3) : 0;
    Bytes data;
    if (key.oid == rsa_oid) data = crypto::rsa_blob(rsa_key(key),false,algorithm ? algorithm : crypto::rsa_exchange_algorithm);
    else if (key.oid == dsa_oid) {
        crypto::DsaKey dsa;
        const auto node = der::read(key.parameters);
        der::Cursor fields(node);
        dsa.p = number_of(fields.next(der::integer));
        dsa.q = number_of(fields.next(der::integer));
        dsa.g = number_of(fields.next(der::integer));
        dsa.y = number_of(der::read(key.key));
        dsa.size = (dsa.p.bits()+7)/8;
        dsa.group = (dsa.q.bits()+7)/8;
        data = crypto::dsa_blob(dsa,false);
    } else throw Fail{file_missing}; // no import function is registered for it
    const auto buffer = CoreOps::scratch(x,data.size());
    x.m.write(buffer.address,data.data(),data.size());
    return CoreOps::invoke(x,A,"CryptImportKey",{x.arg(0),buffer.address,data.size(),0,0,output});
}

// CryptImportPublicKeyInfoEx2(encoding, info, flags, aux, key*)
Va import_cng_key(Context& x) {
    constexpr Dword encryption_key = 0x40000000; // CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG
    check(x.arg32(0) & x509,file_missing);
    check(x.arg(4),invalid_parameter);
    const auto key = read_key(x,x.arg(1));
    std::u16string algorithm = u"RSA";
    std::vector<Dword> header;
    Bytes body;
    if (key.oid == rsa_oid) {
        const auto rsa = rsa_key(key);
        const auto e = rsa.e.bytes(), n = rsa.n.bytes();
        header = {rsa_public_magic,rsa.n.bits(),Dword(e.size()),Dword(n.size()),0,0};
        body = joined({e,n});
    } else if (key.oid == ec_oid) {
        const auto parameters = der::read(key.parameters);
        const Curve* curve{};
        if (parameters.tag == der::oid)
            for (const auto& item : curves) if (der::oid_string(parameters.content) == item.oid) curve = &item;
        const auto size = curve ? crypto::ec_size(curve->bits) : 0;
        check(curve && key.key.size() == 1+2*size && key.key[0] == 4,bad_algorithm);
        const bool agreement = x.arg32(2) & encryption_key;
        algorithm = (agreement ? u"ECDH_P" : u"ECDSA_P")+service::widen(std::to_string(curve->bits));
        header = {agreement ? curve->ecdh_public : curve->ecdsa_public,size};
        body.assign(key.key.begin()+1,key.key.end());
    } else throw Fail{file_missing};
    service::Block text(16);
    const auto name = service::encoded(algorithm,true), type = service::encoded(u"PUBLICBLOB",true);
    const auto name_at = text.append(name.data(),name.size()), type_at = text.append(type.data(),type.size());
    const auto data_at = text.append(header.data(),header.size()*4);
    text.append(body.data(),body.size(),1);
    const auto size = text.size()-data_at;
    const auto memory = CoreOps::scratch(x,text.size());
    text.write(x.m,memory.address);
    auto run = [&](std::string_view service, std::initializer_list<Va> args) { return Dword(CoreOps::invoke(x,B,service,args)); };
    auto status = run("BCryptOpenAlgorithmProvider",{memory.address,memory.address+name_at,0,0});
    check(!status,status);
    const auto provider = x.m.read<Va>(memory.address);
    status = run("BCryptImportKeyPair",{provider,0,memory.address+type_at,x.arg(4),memory.address+data_at,size,0});
    run("BCryptCloseAlgorithmProvider",{provider,0});
    check(!status,status);
    return 1;
}

// ---------------------------------------------------------------- signatures
struct Signature { std::string_view oid; Dword hash; bool plain; }; // plain: a hash without a key
constexpr Signature signatures[]{
    {"1.2.840.113549.1.1.2",0x8001,false}, {"1.2.840.113549.1.1.3",0x8002,false}, {"1.2.840.113549.1.1.4",0x8003,false},
    {"1.2.840.113549.1.1.5",0x8004,false}, {"1.2.840.113549.1.1.11",0x800c,false}, {"1.2.840.113549.1.1.12",0x800d,false},
    {"1.2.840.113549.1.1.13",0x800e,false}, {"1.3.14.3.2.29",0x8004,false}, {"1.2.840.10040.4.3",0x8004,false},
    {"1.2.840.113549.2.2",0x8001,true}, {"1.2.840.113549.2.4",0x8002,true}, {"1.2.840.113549.2.5",0x8003,true},
    {"1.3.14.3.2.26",0x8004,true}, {"2.16.840.1.101.3.4.2.1",0x800c,true}, {"2.16.840.1.101.3.4.2.2",0x800d,true},
    {"2.16.840.1.101.3.4.2.3",0x800e,true},
};

// The signature in CryptSignHash's little-endian order, as for a plain hash.
// Without `wanted` only a buffer of the right size.
Bytes signature_of(Context& x, Va provider, Dword spec, std::string_view oid, const Bytes& data, bool wanted) {
    const Signature* found{};
    for (const auto& item : signatures) if (item.oid == oid) found = &item;
    check(found,bad_algorithm);
    if (found->plain) return reversed(crypto::digest_of(crypto::Hash(found->hash),{data}));
    check(provider,invalid_parameter);
    const auto memory = CoreOps::scratch(x,16+data.size());
    const auto size = memory.address+8, input = memory.address+16;
    if (!data.empty()) x.m.write(input,data.data(),data.size());
    must(CoreOps::invoke(x,A,"CryptCreateHash",{provider,found->hash,0,0,memory.address}));
    const auto hash = x.m.read<Va>(memory.address);
    struct Release { Context& x; Va hash; ~Release() { const auto error = x.c.error(); CoreOps::invoke(x,A,"CryptDestroyHash",{hash}); x.c.error(error); } } release{x,hash};
    must(CoreOps::invoke(x,A,"CryptHashData",{hash,input,data.size(),0}));
    const auto key = spec ? spec : at_signature;
    must(CoreOps::invoke(x,A,"CryptSignHashW",{hash,key,0,0,0,size}));
    const auto length = x.m.read<Dword>(size);
    if (!wanted) return Bytes(length);
    const auto output = CoreOps::scratch(x,length);
    must(CoreOps::invoke(x,A,"CryptSignHashW",{hash,key,0,0,output.address,size}));
    return read(x,output.address,x.m.read<Dword>(size));
}

// CryptSignCertificate(provider, spec, encoding, data, length, algorithm, aux, signature, size*)
Va sign(Context& x) {
    check(x.arg(8),invalid_parameter);
    const auto value = signature_of(x,x.arg(0),x.arg32(1),object_id(x,x.arg(5)),read(x,x.arg(3),x.arg32(4)),x.arg(7));
    return deliver(x,value,x.arg(7),x.arg(8));
}

Bytes algorithm_element(std::string_view oid, const Bytes& parameters) {
    // A DSA algorithm has no parameters; the others carry NULL by default.
    const Bytes none{5,0};
    return der::tlv(der::sequence,joined({oid_element(oid),!parameters.empty() ? View(parameters) :
                                                          oid == "1.2.840.10040.4.3" ? View() : View(none)}));
}
Bytes signed_content(const Bytes& data, std::string_view oid, const Bytes& parameters, const Bytes& signature) {
    return der::tlv(der::sequence,joined({data,algorithm_element(oid,parameters),
                                          der::tlv(der::bit_string,joined({Bytes{0},reversed(signature)}))}));
}

Bytes encoded_object(Context& x, Dword encoding, Va type, Va object) {
    const auto size = CoreOps::scratch(x,8);
    must(CoreOps::invoke(x,C,"CryptEncodeObjectEx",{encoding,type,object,0,0,0,size.address}));
    const auto length = x.m.read<Dword>(size.address);
    const auto buffer = CoreOps::scratch(x,length);
    must(CoreOps::invoke(x,C,"CryptEncodeObjectEx",{encoding,type,object,0,0,buffer.address,size.address}));
    return read(x,buffer.address,x.m.read<Dword>(size.address));
}

// CryptSignAndEncodeCertificate(provider, spec, encoding, type, object, algorithm, aux, output, size*)
Va sign_and_encode(Context& x) {
    const auto data = encoded_object(x,x.arg32(2),x.arg(3),x.arg(4));
    const auto oid = object_id(x,x.arg(5));
    const auto signature = signature_of(x,x.arg(0),x.arg32(1),oid,data,x.arg(7));
    return deliver(x,signed_content(data,oid,blob(x,x.arg(5)+8),signature),x.arg(7),x.arg(8));
}

// ------------------------------------------------------- keys of certificates
Va set_property(Context& x, Va certificate, Dword id, Va data) {
    return CoreOps::invoke(x,C,"CertSetCertificateContextProperty",{certificate,id,0,data});
}
Bytes get_property(Context& x, Va certificate, Dword id, std::optional<Scratch>& memory) {
    const auto size = CoreOps::scratch(x,8);
    if (!CoreOps::invoke(x,C,"CertGetCertificateContextProperty",{certificate,id,0,size.address})) return {};
    memory.emplace(CoreOps::scratch(x,x.m.read<Dword>(size.address)));
    if (!CoreOps::invoke(x,C,"CertGetCertificateContextProperty",{certificate,id,memory->address,size.address})) return {};
    return read(x,memory->address,x.m.read<Dword>(size.address));
}

// CryptAcquireCertificatePrivateKey(certificate, flags, window*, provider*, spec*, free*)
Va acquire_key(Context& x) {
    constexpr Dword cache = 1, use_info = 2, compare = 4, silent = 0x40, only_cng = 0x40000, provider_silent = 0x40;
    const auto certificate = x.arg(0), output = x.arg(3);
    const auto flags = x.arg32(1);
    check(output,invalid_parameter);
    auto finish = [&](Va provider, Dword spec, bool caller) {
        x.m.write(output,provider);
        if (x.arg(4)) x.m.write(x.arg(4),spec);
        if (x.arg(5)) x.m.write(x.arg(5),Dword(caller));
        x.c.error(0);
        return Va{1};
    };
    x.m.write(output,Va{});
    if (x.arg(5)) x.m.write(x.arg(5),Dword(0));
    std::optional<Scratch> memory;
    // CERT_KEY_CONTEXT {DWORD size; HCRYPTPROV; DWORD spec}
    if (const auto held = get_property(x,certificate,property_context,memory); held.size() >= 24)
        return finish(x.m.read<Va>(memory->address+8),x.m.read<Dword>(memory->address+16),false);
    const auto record = get_property(x,certificate,property_provider,memory);
    check(record.size() >= 48,no_key_property);
    check(!(flags & only_cng),not_supported);
    const auto info = memory->address;
    const auto container = x.m.read<Va>(info), provider_name = x.m.read<Va>(info+8), parameters = x.m.read<Va>(info+32);
    const auto type = x.m.read<Dword>(info+16), info_flags = x.m.read<Dword>(info+20), count = x.m.read<Dword>(info+24),
        spec = x.m.read<Dword>(info+40);
    const auto handle = CoreOps::scratch(x,16);
    // CERT_SET_KEY_CONTEXT_PROP_ID asks for caching; the rest is for the provider.
    const bool caching = flags & cache || (flags & use_info && info_flags & 1);
    must(CoreOps::invoke(x,A,"CryptAcquireContextW",{handle.address,container,provider_name,type,
                                                     (info_flags & ~1u) | (flags & silent ? provider_silent : 0)}));
    const auto provider = x.m.read<Va>(handle.address);
    auto drop = [&] {
        const auto error = last_error(x);
        CoreOps::invoke(x,A,"CryptReleaseContext",{provider,0});
        x.c.error(unsigned(error));
    };
    for (Dword i = 0; i < count; ++i) {
        const auto item = parameters+24*Va(i);
        if (!CoreOps::invoke(x,A,"CryptSetProvParam",{provider,x.m.read<Dword>(item),x.m.read<Va>(item+8),x.m.read<Dword>(item+20)})) {
            drop();
            return 0;
        }
    }
    if (flags & compare) {
        try {
            const auto subject = read_key(x,x.m.read<Va>(certificate+24)+96); // pCertInfo->SubjectPublicKeyInfo
            check(public_key(x,provider,spec).key == subject.key,bad_public_key);
        } catch (...) { drop(); throw; }
    }
    if (caching) {
        service::Block context(24);
        context.put(0,Dword(24));
        context.put(8,provider);
        context.put(16,spec);
        const auto data = CoreOps::scratch(x,24);
        context.write(x.m,data.address);
        if (!set_property(x,certificate,property_context,data.address)) { drop(); return 0; }
    }
    return finish(provider,spec,!caching);
}

Va now(Context& x) {
    const auto time = CoreOps::scratch(x,8);
    CoreOps::invoke(x,K,"GetSystemTimeAsFileTime",{time.address});
    return x.m.read<Va>(time.address);
}

std::u16string provider_text(Context& x, Va provider, Dword parameter) {
    const auto size = CoreOps::scratch(x,8);
    if (!CoreOps::invoke(x,A,"CryptGetProvParam",{provider,parameter,0,size.address,0})) return {};
    const auto text = CoreOps::scratch(x,x.m.read<Dword>(size.address));
    if (!CoreOps::invoke(x,A,"CryptGetProvParam",{provider,parameter,text.address,size.address,0})) return {};
    return service::widen(x.c.narrow(text.address,4096));
}

// CertCreateSelfSignCertificate(provider, subject, flags, key info, algorithm, start, end, extensions)
Va create_self_signed(Context& x) {
    constexpr Dword no_sign = 1, no_key_info = 2, new_key_set = 8, exists = 0x8009000f;
    const auto given = x.arg(0), subject = x.arg(1), info = x.arg(3), algorithm = x.arg(4);
    const auto flags = x.arg32(2);
    check(subject,invalid_argument);
    const auto name = blob(x,subject);

    std::u16string container, provider_name;
    Dword type = 1, provider_flags = 0, spec = at_signature;
    if (info) {
        if (const auto text = x.m.read<Va>(info)) container = x.c.wide(text);
        if (const auto text = x.m.read<Va>(info+8)) provider_name = x.c.wide(text);
        type = x.m.read<Dword>(info+16);
        provider_flags = x.m.read<Dword>(info+20) & ~1u;
        if (const auto value = x.m.read<Dword>(info+40)) spec = value;
    }
    auto provider = given;
    if (!provider) {
        if (container.empty()) {
            std::array<std::uint8_t,16> random;
            host::random_bytes(std::as_writable_bytes(std::span(random)));
            for (std::size_t i = 0; i < 16; ++i) {
                constexpr char16_t digits[] = u"0123456789abcdef";
                if (i == 4 || i == 6 || i == 8 || i == 10) container += u'-';
                container += digits[random[i] >> 4];
                container += digits[random[i] & 15];
            }
        }
        service::Block names(16);
        names.string(0,container);
        names.string(8,provider_name);
        const auto memory = CoreOps::scratch(x,names.size()+8);
        const auto handle = memory.address+names.size();
        names.write(x.m,memory.address);
        const auto where = x.m.read<Va>(memory.address), who = provider_name.empty() ? 0 : x.m.read<Va>(memory.address+8);
        if (!CoreOps::invoke(x,A,"CryptAcquireContextW",{handle,where,who,type,provider_flags | new_key_set})) {
            check(last_error(x) == exists,unsigned(last_error(x)));
            must(CoreOps::invoke(x,A,"CryptAcquireContextW",{handle,where,who,type,provider_flags}));
        }
        provider = x.m.read<Va>(handle);
    }
    struct Release {
        Context& x; Va provider;
        ~Release() {
            if (!provider) return;
            const auto error = x.c.error();
            CoreOps::invoke(x,A,"CryptReleaseContext",{provider,0});
            x.c.error(error);
        }
    } release{x,given ? 0 : provider};
    if (!given) {
        const auto key = CoreOps::scratch(x,8);
        if (!CoreOps::invoke(x,A,"CryptGetUserKey",{provider,spec,key.address})) {
            check(last_error(x) == no_key,unsigned(last_error(x)));
            must(CoreOps::invoke(x,A,"CryptGenKey",{provider,spec,0,key.address}));
        }
        CoreOps::invoke(x,A,"CryptDestroyKey",{x.m.read<Va>(key.address)});
    }

    const auto key = public_key(x,provider,spec);
    std::string oid = object_id(x,algorithm);
    const auto parameters = algorithm ? blob(x,algorithm+8) : Bytes{};
    if (oid.empty()) oid = key.oid == dsa_oid ? "1.2.840.10040.4.3" : "1.2.840.113549.1.1.5";

    // Without dates the certificate is valid for a year from now.
    auto moment = [&](Va time) {
        const auto file = CoreOps::scratch(x,8);
        must(CoreOps::invoke(x,K,"SystemTimeToFileTime",{time,file.address}));
        return x.m.read<std::uint64_t>(file.address);
    };
    const auto start = x.arg(5) ? moment(x.arg(5)) : std::uint64_t(now(x));
    const auto end = x.arg(6) ? moment(x.arg(6)) : start+365ull*24*3600*10'000'000;

    Bytes serial(16);
    host::random_bytes(std::as_writable_bytes(std::span(serial)));
    serial[0] = (serial[0] & 0x7f) | 0x40; // positive, and 16 bytes long
    Bytes extensions;
    if (const auto list = x.arg(7)) { // CERT_EXTENSIONS {DWORD count; CERT_EXTENSION*}
        const auto count = x.m.read<Dword>(list);
        for (Dword i = 0; i < count; ++i) { // CERT_EXTENSION {LPSTR; BOOL; blob}
            const auto item = x.m.read<Va>(list+8)+32*Va(i);
            const Bytes critical = x.m.read<Dword>(item+8) ? Bytes{1,1,0xff} : Bytes{};
            const auto one = der::tlv(der::sequence,joined({oid_element(object_id(x,item)),critical,
                                                            der::tlv(der::octet_string,blob(x,item+16))}));
            extensions.insert(extensions.end(),one.begin(),one.end());
        }
        if (count) extensions = der::tlv(der::context | der::constructed | 3,der::tlv(der::sequence,extensions));
    }
    const auto body = der::tlv(der::sequence,joined({
        der::tlv(der::context | der::constructed,der::encode_integer(2)), // version 3
        der::tlv(der::integer,serial), algorithm_element(oid,parameters), name,
        der::tlv(der::sequence,joined({der::time(start),der::time(end)})), name,
        der::tlv(der::sequence,joined({der::tlv(der::sequence,joined({oid_element(key.oid),key.parameters})),
                                       der::tlv(der::bit_string,joined({Bytes{0},key.key}))})),
        extensions}));
    const auto certificate = flags & no_sign ? body
        : signed_content(body,oid,parameters,signature_of(x,provider,spec,oid,body,true));
    const auto data = CoreOps::scratch(x,certificate.size());
    x.m.write(data.address,certificate.data(),certificate.size());
    const auto context = must(CoreOps::invoke(x,C,"CertCreateCertificateContext",{x509,data.address,certificate.size()}));

    if (!(flags & no_key_info)) {
        if (container.empty()) container = provider_text(x,provider,6); // PP_CONTAINER
        if (provider_name.empty()) provider_name = provider_text(x,provider,4); // PP_NAME
        if (!info) {
            const auto value = CoreOps::scratch(x,16);
            x.m.write(value.address+8,Dword(4));
            if (CoreOps::invoke(x,A,"CryptGetProvParam",{provider,16 /* PP_PROVTYPE */,value.address,value.address+8,0}))
                type = x.m.read<Dword>(value.address);
        }
        service::Block record(48);
        record.string(0,container);
        record.string(8,provider_name);
        record.put(16,type);
        record.put(20,provider_flags);
        record.put(40,spec);
        const auto memory = CoreOps::scratch(x,record.size());
        record.write(x.m,memory.address);
        set_property(x,context,property_provider,memory.address);
    }
    return context;
}

constexpr CoreOps::Entry entries[]{
    {C,"CryptExportPublicKeyInfo",guarded<export_key>}, {C,"CryptExportPublicKeyInfoEx",guarded<export_key>},
    {C,"CryptExportPublicKeyInfoFromBCryptKeyHandle",guarded<export_cng_key>},
    {C,"CryptImportPublicKeyInfo",guarded<import_key>}, {C,"CryptImportPublicKeyInfoEx",guarded<import_key>},
    {C,"CryptImportPublicKeyInfoEx2",guarded<import_cng_key>}, {C,"CryptSignCertificate",guarded<sign>},
    {C,"CryptSignAndEncodeCertificate",guarded<sign_and_encode>},
    {C,"CryptAcquireCertificatePrivateKey",guarded<acquire_key>},
    {C,"CertCreateSelfSignCertificate",guarded<create_self_signed>},
};
} // namespace

std::span<const CoreOps::Entry> CoreOps::cert_keys() { return entries; }

} // namespace transmute::win64
