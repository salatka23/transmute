#include "win64/runtime/cert_store.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/crypt32.hpp"
#include "win64/runtime/digest.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>

// crypt32 objects. Certificate stores live in the process: memory,
// collection, message and serialized stores hold what the guest adds, and
// system stores open empty because the prefix has no certificate database.
// Nothing is trusted: chains end at an untrusted root.
namespace transmute::win64 {
namespace {

using namespace crypt;
using Text = std::string_view;
constexpr Dword invalid_handle = 6, invalid_parameter = 87, more_data = 234, invalid_data = 13,
                not_implemented = 120, file_missing = 2;
constexpr Va first_store = 0x1a0000, store_limit = 0x1b0000, first_message = 0x1b0000, message_limit = 0x1c0000;

constexpr Dword prop_key_prov_info = 2, prop_sha1 = 3, prop_md5 = 4, prop_key_context = 5, prop_key_spec = 6,
                prop_friendly_name = 11, prop_signature_hash = 15, prop_access_state = 14, prop_key_identifier = 20,
                prop_subject_key_md5 = 25, prop_cert = 32;

constexpr std::array names{
    "CertOpenStore","CertOpenSystemStoreW","CertOpenSystemStoreA","CertDuplicateStore","CertCloseStore",
    "CertAddStoreToCollection","CertRemoveStoreFromCollection","CertControlStore","CertEnumCertificatesInStore",
    "CertEnumCRLsInStore","CertEnumCTLsInStore","CertFindCertificateInStore","CertFreeCertificateContext",
    "CertFreeCRLContext","CertFreeCTLContext","CertGetEnhancedKeyUsage","CertGetNameStringA","CertGetNameStringW",
    "CertAddEncodedCertificateToStore","CertAddCertificateContextToStore","CertAddCertificateLinkToStore",
    "CertCreateCertificateContext","CertDuplicateCertificateContext","CertDeleteCertificateFromStore",
    "CertGetCertificateContextProperty","CertSetCertificateContextProperty",
    "CertEnumCertificateContextProperties","CertSerializeCertificateStoreElement",
    "CertGetIssuerCertificateFromStore","CertGetSubjectCertificateFromStore","CertVerifyTimeValidity",
    "CertCompareCertificate","CertCompareCertificateName","CertCompareIntegerBlob","CertComparePublicKeyInfo",
    "CertNameToStrA","CertNameToStrW","CertRDNValueToStrA","CertRDNValueToStrW","CertFindExtension",
    "CertFindAttribute","CertFindRDNAttr","CertGetIntendedKeyUsage","CertGetPublicKeyLength",
    "CryptHashCertificate","CryptHashPublicKeyInfo","CryptHashToBeSigned","CertGetCertificateChain",
    "CertFreeCertificateChain","CertDuplicateCertificateChain","CertVerifyCertificateChainPolicy",
    "CertCreateCertificateChainEngine","CertFreeCertificateChainEngine","CryptEncodeObjectEx",
    "CryptEncodeObject","CryptDecodeObjectEx","CryptDecodeObject","CryptMsgOpenToDecode",
    "CryptMsgOpenToEncode","CryptMsgUpdate","CryptMsgGetParam","CryptMsgClose","CryptMsgDuplicate",
    "CryptMsgControl","CryptGetMessageSignerCount","CryptQueryObject","CryptMemAlloc","CryptMemFree",
    "CryptMemRealloc","CryptBinaryToStringA","CryptBinaryToStringW","CryptStringToBinaryA",
    "CryptStringToBinaryW","CertOIDToAlgId","CertAlgIdToOID","CryptFindOIDInfo","CryptFormatObject",
    "I_CryptAllocTls","I_CryptGetTls","I_CryptSetTls","I_CryptDetachTls","I_CryptFreeTls",
    "I_CryptInstallOssGlobal","CertStrToNameA","CertStrToNameW",
    "CryptProtectData","CryptUnprotectData","CryptVerifyCertificateSignature","CryptVerifyCertificateSignatureEx",
    "CryptHashCertificate2","CertEnumSystemStore","CertGetStoreProperty","CertSetStoreProperty","CertSaveStore",
    "CertAddSerializedElementToStore","CertGetValidUsages","CertSetEnhancedKeyUsage",
    "CertAddEnhancedKeyUsageIdentifier","CertRemoveEnhancedKeyUsageIdentifier","CertIsRDNAttrsInCertificateName",
    "CertVerifySubjectCertificateContext","CryptEnumOIDInfo","CryptInitOIDFunctionSet",
    "CryptInstallOIDFunctionAddress","CryptGetOIDFunctionAddress","CryptGetDefaultOIDFunctionAddress",
    "CryptFreeOIDFunctionAddress","CryptGetDefaultOIDDllList","CryptRegisterOIDFunction",
    "CryptUnregisterOIDFunction","CryptRegisterDefaultOIDFunction","CryptUnregisterDefaultOIDFunction",
    "CryptRegisterOIDInfo","CryptUnregisterOIDInfo","CryptSIPAddProvider","CryptSIPRemoveProvider","CryptSIPLoad",
    "CryptSIPRetrieveSubjectGuid","CertCreateSelfSignCertificate","CryptAcquireCertificatePrivateKey",
    "PFXImportCertStore","CryptSignMessage","CryptEncryptMessage","CryptSignCertificate",
    "CryptSignAndEncodeCertificate","CryptHashMessage","CryptVerifyMessageSignature",
    "CryptVerifyDetachedMessageSignature","CryptVerifyMessageHash","CryptVerifyDetachedMessageHash",
    "CryptMsgGetAndVerifySigner","CertCreateCRLContext","CertAddEncodedCRLToStore","CertAddCRLContextToStore","CertDeleteCRLFromStore",
    "CertDuplicateCRLContext","CertGetCRLContextProperty","CertSetCRLContextProperty",
    "CertEnumCRLContextProperties","CertFindCRLInStore","CertGetCRLFromStore","CertFindCertificateInCRL",
    "CertIsValidCRLForCertificate","CertVerifyCRLRevocation","CertVerifyRevocation","CertCreateCTLContext",
    "CertAddEncodedCTLToStore","CertDuplicateCTLContext","CertEnumCTLContextProperties",
    "CertGetCTLContextProperty","CertRegisterSystemStore","CertUnregisterSystemStore",
    "CryptImportPublicKeyInfo","CryptImportPublicKeyInfoEx","CryptImportPublicKeyInfoEx2",
    "CryptExportPublicKeyInfoEx",
};

struct Context {
    Bytes encoded;
    Certificate parsed;
    Va store{};
    unsigned references{1};
    std::uint64_t order{};
    std::map<Dword, Bytes> properties;
    bool stored{};
};

struct Store {
    Dword provider{};
    std::vector<Va> certificates;
    std::vector<std::pair<Va, Dword>> children; // collection members and their add flags
    unsigned references{1};
    std::map<Dword, Bytes> properties;
    bool hidden{}; // the store of standalone contexts: always empty
    std::vector<Va> crls, ctls;
};

struct CtlContext {
    Bytes encoded;
    Va store{}, message{};
    unsigned references{1};
    std::map<Dword, Bytes> properties;
};

struct CrlContext {
    Crl parsed;
    Va store{};
    unsigned references{1};
    std::map<Dword, Bytes> properties;
};

struct Message {
    bool encoding{};
    Dword type{}, version{};
    Bytes input, content, data;
    bool decoded{}, octets{true};
    std::string inner_type{"1.2.840.113549.1.7.1"};
    std::vector<Bytes> certificates, crls;
    std::vector<Signer> signers;
    unsigned references{1};
};

struct Chain {
    std::vector<Va> contexts;
    unsigned references{1};
};

Va type_key(const Call& c, Va value, std::string& oid) {
    if (value <= 0xffff) return value;
    oid = c.narrow(value, 256);
    return 0;
}

std::uint16_t read16(View v, std::size_t at) { return std::uint16_t(v[at] | v[at + 1] << 8); }
Dword read32(View v, std::size_t at) { return Dword(v[at] | v[at + 1] << 8 | v[at + 2] << 16 | Dword(v[at + 3]) << 24); }

// The PKCS #7 SignedData of a PE image's WIN_CERTIFICATE (revision 2.0,
// WIN_CERT_TYPE_PKCS_SIGNED_DATA) in its security directory.
std::optional<Bytes> embedded_signature(View file) {
    if (file.size() < 0x40 || file[0] != 'M' || file[1] != 'Z') return std::nullopt;
    const auto pe = read32(file, 0x3c);
    if (pe > file.size() - 24 || read32(file, pe) != 0x4550) return std::nullopt;
    const auto optional = pe + 24;
    if (optional + 2 > file.size()) return std::nullopt;
    const auto magic = read16(file, optional);
    const std::size_t directories = optional + (magic == 0x20b ? 112 : magic == 0x10b ? 96 : 0);
    if (directories == optional || directories + 5 * 8 > file.size()) return std::nullopt;
    const auto offset = read32(file, directories + 4 * 8), size = read32(file, directories + 4 * 8 + 4);
    if (!size || offset > file.size() || size > file.size() - offset || size < 8) return std::nullopt;
    const auto length = read32(file, offset);
    if (length < 8 || length > size || read16(file, offset + 6) != 2) return std::nullopt;
    return Bytes(file.begin() + offset + 8, file.begin() + offset + length);
}

std::string base64(View data, bool wrap, const char* newline) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out, line;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const Dword chunk = Dword(data[i]) << 16 | (i + 1 < data.size() ? data[i + 1] << 8 : 0) |
                            (i + 2 < data.size() ? data[i + 2] : 0);
        line += alphabet[chunk >> 18 & 63];
        line += alphabet[chunk >> 12 & 63];
        line += i + 1 < data.size() ? alphabet[chunk >> 6 & 63] : '=';
        line += i + 2 < data.size() ? alphabet[chunk & 63] : '=';
        if (wrap && line.size() == 64) { out += line + newline; line.clear(); }
    }
    if (!line.empty()) out += line + (wrap ? newline : "");
    return out;
}

// Decodes base64 text, ignoring whitespace. Nothing on invalid input.
std::optional<Bytes> unbase64(std::string_view text) {
    Bytes out;
    Dword chunk = 0;
    unsigned bits = 0, padding = 0;
    for (char ch : text) {
        int value;
        if (ch >= 'A' && ch <= 'Z') value = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') value = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') value = ch - '0' + 52;
        else if (ch == '+') value = 62;
        else if (ch == '/') value = 63;
        else if (ch == '=') { ++padding; continue; }
        else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        else return std::nullopt;
        if (padding) return std::nullopt;
        chunk = chunk << 6 | Dword(value);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back(std::uint8_t(chunk >> bits)); }
    }
    if (padding > 2) return std::nullopt;
    return out;
}

// Text between a "-----BEGIN x-----" line and its "-----END x-----".
std::optional<Bytes> unarmor(std::string_view text) {
    const auto begin = text.find("-----BEGIN");
    if (begin == text.npos) return std::nullopt;
    const auto body = text.find("-----", begin + 10);
    if (body == text.npos) return std::nullopt;
    const auto end = text.find("-----END", body + 5);
    if (end == text.npos) return std::nullopt;
    return unbase64(text.substr(body + 5, end - body - 5));
}

std::optional<Bytes> unhex(std::string_view text) {
    Bytes out;
    int high = -1;
    for (char ch : text) {
        int value;
        if (ch >= '0' && ch <= '9') value = ch - '0';
        else if (ch >= 'a' && ch <= 'f') value = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') value = ch - 'A' + 10;
        else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') { if (high >= 0) return std::nullopt; continue; }
        else return std::nullopt;
        if (high < 0) high = value;
        else { out.push_back(std::uint8_t(high << 4 | value)); high = -1; }
    }
    if (high >= 0) return std::nullopt;
    return out;
}

const std::pair<const char*, Dword> algorithms[]{
    {"1.2.840.113549.1.1.1", 0xa400}, {"1.2.840.113549.1.1.2", 0x8001}, {"1.2.840.113549.1.1.4", 0x8003},
    {"1.2.840.113549.1.1.5", 0x8004}, {"1.2.840.113549.1.1.11", 0x800c}, {"1.2.840.113549.1.1.12", 0x800d},
    {"1.2.840.113549.1.1.13", 0x800e}, {"1.2.840.113549.2.2", 0x8001}, {"1.2.840.113549.2.5", 0x8003},
    {"1.3.14.3.2.26", 0x8004}, {"1.3.14.3.2.29", 0x8004}, {"2.16.840.1.101.3.4.2.1", 0x800c},
    {"2.16.840.1.101.3.4.2.2", 0x800d}, {"2.16.840.1.101.3.4.2.3", 0x800e}, {"1.2.840.113549.3.4", 0x6801},
    {"1.2.840.113549.3.7", 0x6603}, {"1.3.14.3.2.7", 0x6601}, {"1.2.840.113549.3.2", 0x6602},
    {"1.2.840.10040.4.1", 0x2200}, {"1.2.840.10040.4.3", 0x8004}, {"1.2.840.10045.2.1", 0x2203},
};
// The preferred OID for an ALG_ID (CertAlgIdToOID).
// CRYPT_OID_INFO entries: hash (1), public key (3), signature (4) and
// enhanced key usage (7) groups.
// The CNG names follow the documented CRYPT_OID_INFO fields: the hash or
// key algorithm, and for signatures the key algorithm as the extra name.
struct OidInfo { const char* oid; const char16_t* name; Dword group, algorithm; const char16_t *cng, *cng_extra; };
const OidInfo oid_infos[]{
    {"1.2.840.113549.2.5", u"md5", 1, 0x8003, u"MD5", u""}, {"1.3.14.3.2.26", u"sha1", 1, 0x8004, u"SHA1", u""},
    {"2.16.840.1.101.3.4.2.1", u"sha256", 1, 0x800c, u"SHA256", u""},
    {"2.16.840.1.101.3.4.2.2", u"sha384", 1, 0x800d, u"SHA384", u""},
    {"2.16.840.1.101.3.4.2.3", u"sha512", 1, 0x800e, u"SHA512", u""},
    {"1.2.840.113549.1.1.1", u"RSA", 3, 0xa400, u"RSA", u""},
    {"1.2.840.10040.4.1", u"DSA", 3, 0x2200, u"DSA", u""},
    {"1.2.840.10045.2.1", u"ECC", 3, 0xfffffffeu, u"CryptOIDInfoECCParameters", u""},
    {"1.2.840.113549.1.1.4", u"md5RSA", 4, 0x8003, u"MD5", u"RSA"},
    {"1.2.840.113549.1.1.5", u"sha1RSA", 4, 0x8004, u"SHA1", u"RSA"},
    {"1.2.840.113549.1.1.11", u"sha256RSA", 4, 0x800c, u"SHA256", u"RSA"},
    {"1.2.840.113549.1.1.12", u"sha384RSA", 4, 0x800d, u"SHA384", u"RSA"},
    {"1.2.840.113549.1.1.13", u"sha512RSA", 4, 0x800e, u"SHA512", u"RSA"},
    {"1.3.6.1.5.5.7.3.1", u"Server Authentication", 7, 0, u"", u""},
    {"1.3.6.1.5.5.7.3.2", u"Client Authentication", 7, 0, u"", u""},
    {"1.3.6.1.5.5.7.3.3", u"Code Signing", 7, 0, u"", u""},
    {"1.3.6.1.5.5.7.3.4", u"Secure Email", 7, 0, u"", u""},
    {"1.3.6.1.5.5.7.3.8", u"Time Stamping", 7, 0, u"", u""},
};

const std::pair<Dword, const char*> algorithm_oids[]{
    {0xa400, "1.2.840.113549.1.1.1"}, {0x2400, "1.2.840.113549.1.1.1"}, {0x8001, "1.2.840.113549.2.2"},
    {0x8003, "1.2.840.113549.2.5"}, {0x8004, "1.3.14.3.2.26"}, {0x800c, "2.16.840.1.101.3.4.2.1"},
    {0x800d, "2.16.840.1.101.3.4.2.2"}, {0x800e, "2.16.840.1.101.3.4.2.3"}, {0x6801, "1.2.840.113549.3.4"},
    {0x6603, "1.2.840.113549.3.7"}, {0x6601, "1.3.14.3.2.7"}, {0x6602, "1.2.840.113549.3.2"},
    {0x2200, "1.2.840.10040.4.1"},
};

} // namespace

struct CertStores::Impl {
    VirtualMemory& vm;
    Files& files;
    std::mutex mutex;
    std::map<Va, Store> stores;
    std::map<Va, Context> contexts;
    std::map<Va, CrlContext> crl_contexts;
    std::map<Va, CtlContext> ctl_contexts;
    std::map<Va, Message> messages;
    std::map<Va, Chain> chains;
    std::map<std::string, Va> strings; // static guest strings for OID lookups
    Va next{first_store}, next_message{first_message};
    // I_Crypt*Tls slots: per-thread values by slot index.
    std::map<Dword, std::map<unsigned, Va>> tls;
    Dword next_tls{1}, oss_globals{9};
    // OID function sets and the addresses installed into them.
    std::map<std::string, Va> function_sets;
    std::map<std::pair<Va, std::string>, Va> functions;
    Bytes protect_key;
    std::uint64_t order{};

    Impl(VirtualMemory& memory, Files& filesystem) : vm(memory), files(filesystem) {}

    // ---- allocation and output conventions

    Va local(Call& c, std::size_t size, Va para = 0) {
        if (para) {
            const auto allocate = c.memory.read<Va>(para + 8);
            if (allocate) {
                const std::array<Va, 1> args{size};
                return c.callback(allocate, args);
            }
        }
        const std::array<Va, 2> args{0x40, std::max<Va>(size, 1)}; // LMEM_ZEROINIT
        Call proxy(c.memory, args);
        return vm.dispatch("LocalAlloc", proxy).value_or(0);
    }

    // The documented size protocol: a null buffer reports the size, a short
    // one reports it with ERROR_MORE_DATA.
    bool deliver(Call& c, View data, Va buffer, Va size) {
        if (!size) throw Failure{invalid_parameter};
        const auto available = c.memory.read<Dword>(size);
        c.memory.write<Dword>(size, Dword(data.size()));
        if (!buffer) return true;
        if (available < data.size()) throw Failure{more_data};
        if (!data.empty()) c.memory.write(buffer, data.data(), data.size());
        return true;
    }

    bool deliver(Call& c, const Layout& layout, Va buffer, Va size) {
        if (!size) throw Failure{invalid_parameter};
        const auto available = c.memory.read<Dword>(size);
        c.memory.write<Dword>(size, Dword(layout.size()));
        if (!buffer) return true;
        if (available < layout.size()) throw Failure{more_data};
        const auto data = layout.resolve(buffer);
        c.memory.write(buffer, data.data(), data.size());
        return true;
    }

    std::size_t deliver_text(Call& c, const std::u16string& text, Va buffer, Dword capacity, bool wide) {
        // Returns the characters including the terminator. Truncates to fit.
        if (wide) {
            if (!buffer || !capacity) return text.size() + 1;
            const auto n = std::min<std::size_t>(text.size(), capacity - 1);
            c.memory.write(buffer, text.data(), n * 2);
            c.memory.write<char16_t>(buffer + n * 2, 0);
            return n + 1;
        }
        const auto narrow = crypt::utf8(text);
        if (!buffer || !capacity) return narrow.size() + 1;
        const auto n = std::min<std::size_t>(narrow.size(), capacity - 1);
        c.memory.write(buffer, narrow.data(), n);
        c.memory.write<char>(buffer + n, 0);
        return n + 1;
    }

    Va guest_string(const std::string& text) {
        auto& address = strings[text];
        if (!address) {
            address = vm.allocate(text.size() + 1, true);
            if (!address) throw Failure{out_of_memory};
        }
        return address;
    }

    // ---- stores and contexts

    Va open_store(Dword provider) {
        if (stores.size() >= store_limit - first_store) throw Failure{8};
        while (stores.contains(next)) next = next + 1 == store_limit ? first_store : next + 1;
        const auto handle = next;
        next = next + 1 == store_limit ? first_store : next + 1;
        stores.emplace(handle, Store{provider, {}, {}, 1, {}, false, {}, {}});
        return handle;
    }

    // CertCreateCertificateContext's contexts share one store that never
    // holds anything: adding to it yields a new standalone context.
    Va hidden{};
    Va hidden_store() {
        if (!hidden) {
            hidden = open_store(2);
            stores.at(hidden).hidden = true;
        }
        return hidden;
    }

    Store& store(Va handle) {
        const auto it = stores.find(handle);
        if (it == stores.end()) throw Failure{invalid_handle};
        return it->second;
    }

    Context& context(Va address) {
        const auto it = contexts.find(address);
        if (it == contexts.end()) throw Failure{invalid_parameter};
        return it->second;
    }

    // CERT_CONTEXT {DWORD dwCertEncodingType; BYTE* pbCertEncoded; DWORD
    // cbCertEncoded; CERT_INFO* pCertInfo; HCERTSTORE hCertStore} in one
    // guest block with the CERT_INFO and a copy of the encoding.
    Va make_context(Call& c, const Certificate& cert, Va owner) {
        Layout out(40);
        out.u32(0, x509_encoding);
        out.u32(16, Dword(cert.encoded.size()));
        out.link(8, out.put(cert.encoded));
        const auto info = out.take(208);
        put_cert_info(out, info, cert);
        out.link(24, info);
        out.u64(32, owner);
        const auto address = vm.allocate(out.size(), true);
        if (!address) throw Failure{out_of_memory};
        const auto data = out.resolve(address);
        c.memory.write(address, data.data(), data.size());
        contexts.emplace(address, Context{cert.encoded, cert, owner, 1, ++order, {}, false});
        return address;
    }

    void release(Va address) {
        const auto it = contexts.find(address);
        if (it == contexts.end()) return;
        if (--it->second.references) return;
        contexts.erase(it);
        vm.release(address);
    }

    // ---- CRL contexts: CRL_CONTEXT (40 bytes), CRL_INFO and the encoding.

    Va make_crl(Call& c, const Crl& crl, Va owner) {
        Layout out(40);
        out.u32(0, x509_encoding);
        out.u32(16, Dword(crl.encoded.size()));
        out.link(8, out.put(crl.encoded));
        const auto info = out.take(96);
        put_crl_info(out, info, crl);
        out.link(24, info);
        out.u64(32, owner);
        const auto address = vm.allocate(out.size(), true);
        if (!address) throw Failure{out_of_memory};
        const auto data = out.resolve(address);
        c.memory.write(address, data.data(), data.size());
        crl_contexts.emplace(address, CrlContext{crl, owner, 1, {}});
        return address;
    }

    CrlContext& crl_context(Va address) {
        const auto it = crl_contexts.find(address);
        if (it == crl_contexts.end()) throw Failure{invalid_arg};
        return it->second;
    }

    void release_crl(Va address) {
        const auto it = crl_contexts.find(address);
        if (it == crl_contexts.end() || --it->second.references) return;
        crl_contexts.erase(it);
        vm.release(address);
    }

    std::vector<Va> crl_members(Va handle, unsigned depth = 0) {
        auto& s = store(handle);
        std::vector<Va> list = s.crls;
        if (depth < 8)
            for (auto [child, flags] : s.children)
                if (stores.contains(child)) for (auto item : crl_members(child, depth + 1)) list.push_back(item);
        return list;
    }

    // CRLs from one issuer are the same list in successive versions.
    Va add_crl(Call& c, Va handle, const Crl& crl, Dword disposition, const CrlContext* source) {
        auto* target = &store(handle);
        if (target->hidden) {
            const auto created = make_crl(c, crl, handle);
            if (source) crl_contexts.at(created).properties = source->properties;
            return created;
        }
        if (target->provider == 11) {
            const auto member = std::ranges::find_if(target->children, [&](auto& child) { return child.second & 1; });
            if (member == target->children.end()) throw Failure{0x80070005u};
            handle = member->first;
            target = &store(handle);
        }
        constexpr Dword add_new = 1, use_existing = 2, always = 4, replace_inherit = 5, newer = 6, newer_inherit = 7;
        if (disposition < add_new || disposition > newer_inherit) throw Failure{invalid_arg};
        Va existing = 0;
        for (auto item : target->crls) if (crl_contexts.at(item).parsed.issuer == crl.issuer) { existing = item; break; }
        if (existing && disposition != always) {
            auto& old = crl_contexts.at(existing);
            if (disposition == add_new) throw Failure{exists};
            if (disposition == use_existing) { ++old.references; return existing; }
            if ((disposition == newer || disposition == newer_inherit) && old.parsed.this_update >= crl.this_update)
                throw Failure{exists};
            auto inherited = old.properties;
            std::erase(target->crls, existing);
            release_crl(existing);
            const auto created = make_crl(c, crl, handle);
            if (disposition == replace_inherit || disposition == newer_inherit) crl_contexts.at(created).properties = inherited;
            ++crl_contexts.at(created).references;
            target->crls.push_back(created);
            return created;
        }
        const auto created = make_crl(c, crl, handle);
        if (source) crl_contexts.at(created).properties = source->properties;
        ++crl_contexts.at(created).references;
        target->crls.push_back(created);
        return created;
    }

    Va crl_api(Call& c, Text name);

    // ---- CTL contexts: a signed message whose content is a
    // CertificateTrustList. CTL_CONTEXT (64 bytes) holds the message handle
    // and CTL_INFO (128 bytes) without the trusted subjects' attributes.

    Va make_ctl(Call& c, View encoded, Va owner) {
        const auto handle = open_message(0);
        auto& msg = messages.at(handle);
        msg.input.assign(encoded.begin(), encoded.end());
        try {
            decode_message(msg);
            if (msg.type != 2 || msg.inner_type != "1.3.6.1.4.1.311.10.1") throw Failure{0x8009200au}; // CRYPT_E_UNEXPECTED_MSG_TYPE
        } catch (...) { messages.erase(handle); throw; }
        Bytes content = msg.content;
        if (msg.octets) content = der::tlv(der::octet_string, content); // never a CTL; kept for the length
        Layout out(64);
        out.u32(0, x509_encoding | pkcs7_encoding);
        out.u32(16, Dword(encoded.size()));
        out.link(8, out.put(encoded));
        const auto info = out.take(128);
        out.link(24, info);
        out.u64(32, owner);
        out.u64(40, handle);
        out.u32(56, Dword(content.size()));
        out.link(48, out.put(content));
        try {
            const auto list = der::read(content);
            der::Cursor fields(list);
            if (auto version = fields.optional(der::integer)) out.u32(info, Dword(der::small_integer(version->content)));
            const auto usage = der::children(fields.next(der::sequence));
            const auto items = out.array(info + 8, info + 16, usage.size(), 8);
            for (std::size_t i = 0; i < usage.size(); ++i) out.str(items + 8 * i, der::oid_string(usage[i].content));
            if (auto id = fields.optional(der::octet_string)) out.blob(info + 24, id->content);
            if (auto number = fields.optional(der::integer)) out.blob(info + 40, der::integer_little(number->content));
            out.u64(info + 56, der::filetime(fields.next()));
            if (const auto* next = fields.peek(); next && (next->tag == der::utc_time || next->tag == der::generalized_time))
                out.u64(info + 64, der::filetime(fields.next()));
            const auto algorithm = der::children(fields.next(der::sequence));
            out.str(info + 72, der::oid_string(algorithm.at(0).content));
            if (algorithm.size() > 1) out.blob(info + 80, algorithm[1].whole);
            if (auto subjects = fields.optional(der::sequence)) {
                const auto list_items = der::children(*subjects);
                const auto entries = out.array(info + 96, info + 104, list_items.size(), 32);
                for (std::size_t i = 0; i < list_items.size(); ++i)
                    out.blob(entries + 32 * i, der::children(list_items[i]).at(0).content);
            }
        } catch (const der::Error&) {} catch (const std::out_of_range&) {}
        const auto address = vm.allocate(out.size(), true);
        if (!address) { messages.erase(handle); throw Failure{out_of_memory}; }
        const auto data = out.resolve(address);
        c.memory.write(address, data.data(), data.size());
        ctl_contexts.emplace(address, CtlContext{Bytes(encoded.begin(), encoded.end()), owner, handle, 1, {}});
        return address;
    }

    CtlContext& ctl_context(Va address) {
        const auto it = ctl_contexts.find(address);
        if (it == ctl_contexts.end()) throw Failure{invalid_arg};
        return it->second;
    }

    void release_ctl(Va address) {
        const auto it = ctl_contexts.find(address);
        if (it == ctl_contexts.end() || --it->second.references) return;
        messages.erase(it->second.message);
        ctl_contexts.erase(it);
        vm.release(address);
    }

    Va add_ctl(Call& c, Va handle, View encoded, Dword disposition) {
        auto& target = store(handle);
        if (target.hidden) return make_ctl(c, encoded, handle);
        constexpr Dword add_new = 1, use_existing = 2, newer_inherit = 7;
        if (disposition < add_new || disposition > newer_inherit) throw Failure{invalid_arg};
        for (auto item : target.ctls)
            if (std::ranges::equal(ctl_contexts.at(item).encoded, encoded)) {
                if (disposition == add_new) throw Failure{exists};
                if (disposition == use_existing) { ++ctl_contexts.at(item).references; return item; }
            }
        const auto created = make_ctl(c, encoded, handle);
        ++ctl_contexts.at(created).references;
        store(handle).ctls.push_back(created);
        return created;
    }

    Bytes hash(const Context& context, Dword algorithm) const {
        return digest(algorithm, context.encoded);
    }

    // Members of a store in enumeration order, through collections.
    std::vector<Va> members(Va handle, unsigned depth = 0) {
        auto& s = store(handle);
        std::vector<Va> list = s.certificates;
        if (depth < 8)
            for (auto [child, flags] : s.children)
                if (stores.contains(child)) for (auto item : members(child, depth + 1)) list.push_back(item);
        return list;
    }

    Va add_to_store(Call& c, Va handle, const Certificate& cert, Dword disposition, const Context* source) {
        auto* target = &store(handle);
        if (target->hidden) {
            const auto created = make_context(c, cert, handle);
            if (source) contexts.at(created).properties = source->properties;
            return created;
        }
        // A collection adds to its first member that enables additions.
        if (target->provider == 11) {
            const auto member = std::ranges::find_if(target->children, [&](auto& child) { return child.second & 1; });
            if (member == target->children.end()) throw Failure{0x80070005u}; // E_ACCESSDENIED
            handle = member->first;
            target = &store(handle);
        }
        const auto sha1 = digest(0x8004, cert.encoded);
        Va existing = 0;
        for (auto item : target->certificates)
            if (digest(0x8004, contexts.at(item).encoded) == sha1) { existing = item; break; }
        constexpr Dword add_new = 1, use_existing = 2, always = 4, replace_inherit = 5, newer = 6,
                        newer_inherit = 7;
        if (disposition < add_new || disposition > newer_inherit) throw Failure{invalid_arg};
        if (existing) {
            auto& old = contexts.at(existing);
            if (disposition == add_new) throw Failure{exists};
            if (disposition == use_existing || ((disposition == newer || disposition == newer_inherit) &&
                                                old.parsed.not_before >= cert.not_before)) {
                if (source) for (const auto& [id, value] : source->properties) old.properties.try_emplace(id, value);
                if (disposition == newer || disposition == newer_inherit) throw Failure{exists};
                ++old.references;
                return existing;
            }
            if (disposition != always) {
                auto inherited = old.properties;
                std::erase(target->certificates, existing);
                old.stored = false;
                release(existing);
                const auto created = make_context(c, cert, handle);
                auto& fresh = contexts.at(created);
                if (disposition == replace_inherit || disposition == newer_inherit) fresh.properties = inherited;
                if (source) for (const auto& [id, value] : source->properties) fresh.properties[id] = value;
                fresh.stored = true;
                ++fresh.references;
                target->certificates.push_back(created);
                return created;
            }
        }
        const auto created = make_context(c, cert, handle);
        auto& fresh = contexts.at(created);
        if (source) fresh.properties = source->properties;
        fresh.stored = true;
        ++fresh.references; // one for the store, one for the caller
        target->certificates.push_back(created);
        return created;
    }

    void close_store(Va handle) {
        auto it = stores.find(handle);
        if (it == stores.end() || it->second.hidden) return;
        if (--it->second.references) return;
        for (auto item : it->second.certificates) {
            if (auto found = contexts.find(item); found != contexts.end()) found->second.stored = false;
            release(item);
        }
        for (auto item : it->second.crls) release_crl(item);
        for (auto item : it->second.ctls) release_ctl(item);
        stores.erase(it);
    }

    Bytes property(const Context& item, Dword id) {
        if (auto it = item.properties.find(id); it != item.properties.end()) return it->second;
        switch (id) {
        case prop_sha1: return digest(0x8004, item.encoded);
        case prop_md5: return digest(0x8003, item.encoded);
        case prop_subject_key_md5: return digest(0x8003, item.parsed.key);
        case prop_signature_hash: {
            // The hash the issuer signed: the TBSCertificate under the
            // signature algorithm's digest.
            if (!item.parsed.is_signed) throw Failure{not_found};
            Dword algorithm = 0;
            for (auto [oid, id] : algorithms)
                if (item.parsed.outer_algorithm.oid == oid) algorithm = id;
            const auto value = digest(algorithm, item.parsed.to_be_signed);
            if (value.empty()) throw Failure{not_found};
            return value;
        }
        case prop_key_identifier: {
            for (const auto& extension : item.parsed.extensions)
                if (extension.oid == "2.5.29.14") {
                    const auto node = der::read(extension.value);
                    return Bytes(node.content.begin(), node.content.end());
                }
            return digest(0x8004, item.parsed.key);
        }
        default: throw Failure{not_found};
        }
    }

    // CRYPT_KEY_PROV_INFO is kept as a record: type, flags, key spec,
    // container, provider and {param, flags, data} triples, each string or
    // byte run prefixed by its length.
    static void put32(Bytes& out, Dword v) {
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&v), reinterpret_cast<const std::uint8_t*>(&v) + 4);
    }
    static void put_run(Bytes& out, View run) { put32(out, Dword(run.size())); out.insert(out.end(), run.begin(), run.end()); }
    static View as_bytes(const std::u16string& text) {
        return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size() * 2};
    }

    static Bytes flatten_key_prov_info(const In& info) {
        Bytes raw;
        put32(raw, info.u32(16));
        put32(raw, info.u32(20));
        put32(raw, info.u32(40));
        put_run(raw, as_bytes(info.wide(info.ptr(0))));
        put_run(raw, as_bytes(info.wide(info.ptr(8))));
        const auto count = info.u32(24);
        put32(raw, count);
        for (Dword i = 0; i < count; ++i) {
            const In param = info.at(info.ptr(32) + 24 * Va(i));
            put32(raw, param.u32(0));
            put32(raw, param.u32(20));
            put_run(raw, param.bytes(param.ptr(8), param.u32(16)));
        }
        return raw;
    }

    static Layout key_prov_info(View raw) {
        std::size_t at = 0;
        auto u32 = [&] { const auto v = read32(raw, at); at += 4; return v; };
        auto run = [&] { const auto n = u32(); View v = raw.subspan(at, n); at += n; return v; };
        auto text = [](View v) {
            std::u16string t(v.size() / 2, u'\0');
            std::memcpy(t.data(), v.data(), t.size() * 2);
            return t;
        };
        Layout out(48);
        out.u32(16, u32());
        out.u32(20, u32());
        out.u32(40, u32());
        const auto container = text(run()), provider = text(run());
        if (!container.empty()) out.wstr(0, container);
        if (!provider.empty()) out.wstr(8, provider);
        const auto count = u32();
        const auto params = out.array(24, 32, count, 24);
        for (Dword i = 0; i < count; ++i) {
            const auto item = params + 24 * i;
            out.u32(item, u32());
            out.u32(item + 20, u32());
            // CRYPT_KEY_PROV_PARAM {dwParam, pbData, cbData, dwFlags}
            const auto bytes = run();
            out.u32(item + 16, Dword(bytes.size()));
            if (!bytes.empty()) out.link(item + 8, out.put(bytes));
        }
        return out;
    }

    // ---- name helpers

    std::u16string simple_name(const Certificate& cert, bool issuer) {
        const auto name = parse_name(issuer ? cert.issuer : cert.subject);
        for (const char* wanted : {"2.5.4.3", "2.5.4.11", "2.5.4.10", "1.2.840.113549.1.9.1"})
            for (const auto& rdn : name)
                for (const auto& attribute : rdn)
                    if (attribute.oid == wanted) return value_text(value_type(attribute.tag), attribute.value);
        if (const auto email = alt_name(cert, issuer, 2)) return *email;
        return {};
    }

    std::optional<std::u16string> alt_name(const Certificate& cert, bool issuer, Dword choice) {
        for (const auto& extension : cert.extensions) {
            if (extension.oid != (issuer ? "2.5.29.18" : "2.5.29.17")) continue;
            for (const auto& entry : der::children(der::read(extension.value).content))
                if ((entry.tag & 0x1f) + 1 == choice && (entry.tag & der::context))
                    return std::u16string(entry.content.begin(), entry.content.end());
        }
        return std::nullopt;
    }

    std::u16string attribute(View encoded, const std::string& oid) {
        for (const auto& rdn : parse_name(encoded))
            for (const auto& item : rdn)
                if (item.oid == oid) return value_text(value_type(item.tag), item.value);
        return {};
    }

    // ---- messages

    Message& message(Va handle) {
        const auto it = messages.find(handle);
        if (it == messages.end()) throw Failure{invalid_handle};
        return it->second;
    }

    void decode_signed(Message& m, const der::Node& node) {
        der::Cursor fields(node);
        m.version = Dword(der::small_integer(fields.next(der::integer).content));
        fields.next(der::set);
        const auto& inner = fields.next(der::sequence);
        der::Cursor content(inner);
        m.inner_type = der::oid_string(content.next(der::oid).content);
        if (auto value = content.optional(der::context | der::constructed)) {
            const auto item = der::read(value->content);
            m.octets = item.tag == der::octet_string;
            if (m.octets) m.content.assign(item.content.begin(), item.content.end());
            else m.content.assign(item.whole.begin(), item.whole.end());
        }
        if (auto list = fields.optional(der::context | der::constructed))
            for (const auto& item : der::children(*list)) m.certificates.emplace_back(item.whole.begin(), item.whole.end());
        if (auto list = fields.optional(der::context | der::constructed | 1))
            for (const auto& item : der::children(*list)) m.crls.emplace_back(item.whole.begin(), item.whole.end());
        for (const auto& item : der::children(fields.next(der::set))) m.signers.push_back(parse_signer(item));
    }

    void decode_message(Message& m) {
        const auto node = der::read(m.input);
        constexpr Dword data = 1, signed_data = 2;
        if (node.tag == der::sequence) {
            const auto items = der::children(node);
            if (!items.empty() && items[0].tag == der::oid) {
                const auto kind = der::oid_string(items[0].content);
                const auto type = kind == "1.2.840.113549.1.7.1" ? data : kind == "1.2.840.113549.1.7.2" ? signed_data :
                                  kind == "1.2.840.113549.1.7.3" ? 3u : kind == "1.2.840.113549.1.7.5" ? 5u : 0u;
                if (!type) throw Failure{invalid_msg_type};
                if (m.type && m.type != type) throw Failure{invalid_msg_type};
                m.type = type;
                if (items.size() < 2 || items[1].tag != (der::context | der::constructed)) throw der::Error{der::corrupt};
                const auto body = der::read(items[1].content);
                if (type == data) {
                    if (body.tag != der::octet_string) throw der::Error{der::bad_tag};
                    m.content.assign(body.content.begin(), body.content.end());
                } else if (type == signed_data) {
                    if (body.tag != der::sequence) throw der::Error{der::bad_tag};
                    decode_signed(m, body);
                } else throw Failure{invalid_msg_type};
                m.decoded = true;
                return;
            }
            if (m.type == signed_data) { decode_signed(m, node); m.decoded = true; return; }
            throw der::Error{der::bad_tag};
        }
        if (node.tag == der::octet_string && m.type == data) {
            m.content.assign(node.content.begin(), node.content.end());
            m.decoded = true;
            return;
        }
        throw der::Error{der::bad_tag};
    }

    Bytes encoded_data_message(const Message& m, bool bare) {
        const auto octets = der::tlv(der::octet_string, m.data);
        if (bare) return octets;
        return der::tlv(der::sequence, der::join({View(der::tlv(der::oid, der::oid_content("1.2.840.113549.1.7.1"))),
                                                  View(der::tlv(der::context | der::constructed, octets))}));
    }

    // Opens a store holding a decoded message's certificates.
    Va message_store(Call& c, const Message& m) {
        const auto handle = open_store(1);
        for (const auto& encoded : m.certificates) {
            try {
                const auto cert = parse_certificate(encoded);
                release(add_to_store(c, handle, cert, 4, nullptr));
            } catch (const der::Error&) {}
        }
        return handle;
    }

    Va open_message(Dword type) {
        if (messages.size() >= message_limit - first_message) throw Failure{8};
        while (messages.contains(next_message)) next_message = next_message + 1 == message_limit ? first_message : next_message + 1;
        const auto handle = next_message;
        next_message = next_message + 1 == message_limit ? first_message : next_message + 1;
        messages.emplace(handle, Message{});
        messages.at(handle).type = type;
        return handle;
    }

    // ---- chains

    Va build_chain(Call& c, Va leaf, Va additional, Va time) {
        std::vector<Va> elements{leaf};
        ++context(leaf).references;
        std::vector<Va> pool;
        if (additional && stores.contains(additional)) pool = members(additional);
        if (const auto owner = context(leaf).store; stores.contains(owner))
            for (auto item : members(owner)) pool.push_back(item);
        bool partial = false;
        while (elements.size() < 16) {
            const auto& current = context(elements.back()).parsed;
            if (current.issuer == current.subject) break;
            Va issuer = 0;
            for (auto item : pool)
                if (context(item).parsed.subject == current.issuer && std::ranges::find(elements, item) == elements.end()) {
                    issuer = item;
                    break;
                }
            if (!issuer) { partial = true; break; }
            ++context(issuer).references;
            elements.push_back(issuer);
        }
        const auto now = time ? c.memory.read<std::uint64_t>(time) : current_filetime();
        // CERT_CHAIN_CONTEXT (72) -> one CERT_SIMPLE_CHAIN (40) -> elements (56).
        Layout out(72);
        out.u32(0, 72);
        out.u32(12, 1);
        const auto chain_list = out.take(8);
        out.link(16, chain_list);
        const auto simple = out.take(40);
        out.link(chain_list, simple);
        out.u32(simple, 40);
        out.u32(simple + 12, Dword(elements.size()));
        const auto element_list = out.take(8 * elements.size());
        out.link(simple + 16, element_list);
        Dword errors = 0, info = 0;
        for (std::size_t i = 0; i < elements.size(); ++i) {
            const auto& cert = context(elements[i]).parsed;
            Dword error = 0, status = 0;
            if (now < cert.not_before || now > cert.not_after) error |= 0x1; // CERT_TRUST_IS_NOT_TIME_VALID
            if (cert.issuer == cert.subject) {
                status |= 0x8 | 0x1;                                        // IS_SELF_SIGNED, HAS_EXACT_MATCH_ISSUER
                error |= 0x20;                                              // IS_UNTRUSTED_ROOT
            } else if (i + 1 < elements.size()) status |= 0x1;
            if (partial && i + 1 == elements.size()) error |= 0x10000;     // IS_PARTIAL_CHAIN
            const auto element = out.take(56);
            out.link(element_list + 8 * i, element);
            out.u32(element, 56);
            out.u64(element + 8, elements[i]);
            out.u32(element + 16, error);
            out.u32(element + 20, status);
            errors |= error;
            info |= i == 0 ? status : 0;
        }
        out.u32(simple + 4, errors);
        out.u32(simple + 8, info);
        out.u32(4, errors);
        out.u32(8, info);
        const auto address = vm.allocate(out.size(), true);
        if (!address) throw Failure{out_of_memory};
        const auto data = out.resolve(address);
        c.memory.write(address, data.data(), data.size());
        chains.emplace(address, Chain{elements, 1});
        return address;
    }

    static std::uint64_t current_filetime() {
        using Tick = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
        return 116444736000000000ULL +
               std::chrono::duration_cast<Tick>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // ---- CryptQueryObject

    Va query(Call& c) {
        constexpr Dword object_file = 1, object_blob = 2;
        constexpr Dword flag_cert = 1 << 1, flag_signed = 1 << 8, flag_unsigned = 1 << 9, flag_embedded = 1 << 10;
        const auto kind = Dword(c.arg(0)), expected = Dword(c.arg(2)), formats = Dword(c.arg(3));
        Bytes bytes;
        if (kind == object_file) {
            try {
                auto file = files.open(c.wide(c.arg(1)), 0x80000000u, 1, 3);
                const auto size = file->size();
                if (size > (64u << 20)) throw Failure{no_match};
                bytes.resize(size);
                for (std::size_t at = 0; at < bytes.size();) {
                    const auto n = file->read(bytes.data() + at, bytes.size() - at);
                    if (!n) break;
                    at += n;
                }
            } catch (const FileError& e) { throw Failure{e.code}; }
        } else if (kind == object_blob) {
            bytes = In{c.memory, c.arg(1)}.blob(0);
        } else throw Failure{invalid_arg};
        Dword format = 1;
        auto tries = [&](View data) -> std::optional<std::pair<Dword, Va>> {
            // Returns (content type, message or context).
            if (expected & flag_embedded)
                if (auto signature = embedded_signature(data)) {
                    const auto handle = open_message(0);
                    auto& m = messages.at(handle);
                    m.input = *signature;
                    try { decode_message(m); } catch (...) { messages.erase(handle); throw; }
                    if (m.type == 2) return std::pair{10u, handle};
                    messages.erase(handle);
                }
            if (expected & flag_cert) {
                try { return std::pair{1u, make_context(c, parse_certificate(data), 0)}; }
                catch (const der::Error&) {}
            }
            if (expected & (flag_signed | flag_unsigned)) {
                const auto handle = open_message(0);
                auto& m = messages.at(handle);
                m.input.assign(data.begin(), data.end());
                try {
                    decode_message(m);
                    if (m.type == 2 && (expected & flag_signed)) return std::pair{8u, handle};
                    if (m.type == 1 && (expected & flag_unsigned)) return std::pair{9u, handle};
                } catch (const der::Error&) {} catch (const Failure&) {}
                messages.erase(handle);
            }
            return std::nullopt;
        };
        std::optional<std::pair<Dword, Va>> found;
        if (formats & 2) found = tries(bytes);
        if (!found && (formats & 4)) {
            const std::string text(bytes.begin(), bytes.end());
            auto decoded = unarmor(text);
            if (!decoded) decoded = unbase64(text);
            if (decoded && !decoded->empty() && (found = tries(*decoded))) format = 2;
        }
        if (!found) throw Failure{no_match};
        const auto [content, object] = *found;
        if (c.arg(5)) c.memory.write<Dword>(c.arg(5), x509_encoding | pkcs7_encoding);
        if (c.arg(6)) c.memory.write<Dword>(c.arg(6), content);
        if (c.arg(7)) c.memory.write<Dword>(c.arg(7), format);
        if (content == 1) {
            const auto handle = open_store(2);
            auto& item = context(object);
            const auto stored = add_to_store(c, handle, item.parsed, 4, &item);
            release(object);
            if (c.arg(8)) c.memory.write<Va>(c.arg(8), handle);
            else close_store(handle);
            if (c.arg(10)) c.memory.write<Va>(c.arg(10), stored);
            else release(stored);
            if (c.arg(9)) c.memory.write<Va>(c.arg(9), 0);
            return 1;
        }
        const auto& m = messages.at(object);
        if (c.arg(8)) c.memory.write<Va>(c.arg(8), message_store(c, m));
        if (c.arg(9)) c.memory.write<Va>(c.arg(9), object);
        else messages.erase(object);
        if (c.arg(10)) c.memory.write<Va>(c.arg(10), 0);
        return 1;
    }

    // ---- file contents

    Bytes read_file(const std::u16string& path) {
        try {
            auto file = files.open(path, 0x80000000u, 1, 3);
            Bytes bytes(std::min<std::uint64_t>(file->size(), 64u << 20));
            std::size_t at = 0;
            while (at < bytes.size()) {
                const auto n = file->read(bytes.data() + at, bytes.size() - at);
                if (!n) break;
                at += n;
            }
            bytes.resize(at);
            return bytes;
        } catch (const FileError& e) { throw Failure{e.code}; }
    }

    void write_file(const std::u16string& path, View data) {
        try {
            auto file = files.open(path, 0x40000000u, 0, 2); // CREATE_ALWAYS
            if (!data.empty()) file->write(data.data(), data.size());
        } catch (const FileError& e) { throw Failure{e.code}; }
    }

    // ---- serialized stores: "CERT" after a zero DWORD, then elements
    // {property id, encoding, length, bytes}; a certificate element (32)
    // follows its properties, and an all-zero element ends the store.

    static constexpr Dword serialized_magic = 0x54524543;

    static void put_element(Bytes& out, Dword id, View value) {
        const Dword header[3]{id, 1, Dword(value.size())};
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(header),
                   reinterpret_cast<const std::uint8_t*>(header) + 12);
        out.insert(out.end(), value.begin(), value.end());
    }

    Bytes serialize_element(const Context& item) {
        Bytes out;
        for (const auto& [id, value] : item.properties) put_element(out, id, value);
        put_element(out, prop_cert, item.encoded);
        return out;
    }

    // Reads elements, adding each certificate with its properties.
    // Returns the contexts added (with a caller reference each).
    std::vector<Va> load_elements(Call& c, Va handle, View data, Dword disposition, bool single) {
        std::vector<Va> added;
        std::map<Dword, Bytes> properties;
        std::size_t at = 0;
        while (at + 12 <= data.size()) {
            const auto id = read32(data, at), length = read32(data, at + 8);
            at += 12;
            if (!id && !length) break;
            if (length > data.size() - at) throw Failure{invalid_data};
            const View value = data.subspan(at, length);
            at += length;
            if (id == prop_cert) {
                const auto cert = parse_certificate(value);
                Context source{Bytes(value.begin(), value.end()), cert, 0, 1, 0, properties, false};
                Va item;
                if (handle) item = add_to_store(c, handle, cert, disposition, &source);
                else {
                    item = make_context(c, cert, 0);
                    contexts.at(item).properties = properties;
                }
                added.push_back(item);
                properties.clear();
                if (single) break;
            } else if (id == 33 || id == 34) { // CRL and CTL elements are not kept
                properties.clear();
            } else properties[id] = Bytes(value.begin(), value.end());
        }
        return added;
    }

    void load_serialized(Call& c, Va handle, View data) {
        if (data.size() < 8 || read32(data, 0) || read32(data, 4) != serialized_magic) throw Failure{invalid_data};
        for (auto item : load_elements(c, handle, data.subspan(8), 4, false)) release(item);
    }

    // Fills a store from a file's bytes: serialized, PKCS #7 or one certificate.
    void load_any(Call& c, Va handle, View data) {
        if (data.size() >= 8 && !read32(data, 0) && read32(data, 4) == serialized_magic) return load_serialized(c, handle, data);
        Message temporary;
        temporary.input.assign(data.begin(), data.end());
        try {
            decode_message(temporary);
            for (const auto& encoded : temporary.certificates)
                try { release(add_to_store(c, handle, parse_certificate(encoded), 4, nullptr)); } catch (const der::Error&) {}
            return;
        } catch (const der::Error&) {} catch (const Failure&) {}
        release(add_to_store(c, handle, parse_certificate(data), 4, nullptr));
    }

    // A degenerate SignedData carrying certificates (CertSaveStore PKCS #7).
    static Bytes certificates_message(const std::vector<Bytes>& certificates) {
        const auto data_info = der::tlv(der::sequence, der::tlv(der::oid, der::oid_content("1.2.840.113549.1.7.1")));
        std::vector<Bytes> fields{der::encode_integer(1), der::tlv(der::set, Bytes{}), data_info};
        if (!certificates.empty()) fields.push_back(der::tlv(der::context | der::constructed, der::join(certificates)));
        fields.push_back(der::tlv(der::set, Bytes{}));
        const auto body = der::tlv(der::sequence, der::join(fields));
        return der::tlv(der::sequence, der::join({View(der::tlv(der::oid, der::oid_content("1.2.840.113549.1.7.2"))),
                                                  View(der::tlv(der::context | der::constructed, body))}));
    }

    // ---- signatures

    static Dword hash_for(const std::string& oid) {
        for (auto [key, id] : algorithms)
            if (oid == key && (id & 0xe000) == 0x8000) return id;
        return 0;
    }

    // RSA public key (PKCS #1 RSAPublicKey) from SubjectPublicKeyInfo bits.
    static bool verify_with_key(const std::string& key_algorithm, View key, Dword hash_algorithm, View data,
                                View signature) {
        if (key_algorithm != "1.2.840.113549.1.1.1") throw Failure{0x80090008u}; // NTE_BAD_ALGID
        const auto value = digest(hash_algorithm, data);
        if (value.empty()) throw Failure{0x80090008u};
        return verify_rsa(key, unsigned(value.size()), value, signature);
    }

    // Signed blobs: SEQUENCE { toBeSigned, AlgorithmIdentifier, BIT STRING }.
    void verify_signed_blob(View encoded, const std::string& key_algorithm, View key) {
        const auto node = der::read(encoded);
        if (node.tag != der::sequence) throw der::Error{der::bad_tag};
        der::Cursor fields(node);
        const auto& tbs = fields.next();
        const auto algorithm = der::oid_string(der::children(fields.next(der::sequence)).at(0).content);
        const auto& bits = fields.next(der::bit_string);
        if (bits.content.empty()) throw der::Error{der::corrupt};
        const auto hash = hash_for(algorithm);
        if (!hash) throw Failure{0x80090008u};
        if (!verify_with_key(key_algorithm, key, hash, tbs.whole, bits.content.subspan(1)))
            throw Failure{0x80090006u}; // NTE_BAD_SIGNATURE
    }

    // The digest a CMS signer covers: its authenticated attributes (as a
    // SET) when present, after checking their messageDigest; else the
    // content octets.
    bool verify_signer(const Message& msg, const Signer& signer, const Certificate& cert) {
        const auto hash = hash_for(signer.hash.oid);
        if (!hash) throw Failure{0x80090008u};
        View content = msg.content;
        der::Node inner;
        if (!msg.octets && !msg.content.empty()) { inner = der::read(msg.content); content = inner.content; }
        if (signer.authenticated.empty())
            return verify_with_key(cert.key_algorithm.oid, cert.key, hash, content, signer.encrypted);
        const auto expected = digest(hash, content);
        bool digest_ok = false;
        for (const auto& attribute : signer.authenticated)
            if (attribute.oid == "1.2.840.113549.1.9.4" && !attribute.values.empty()) {
                const auto node = der::read(attribute.values[0]);
                digest_ok = node.tag == der::octet_string && Bytes(node.content.begin(), node.content.end()) == expected;
            }
        if (!digest_ok) return false;
        return verify_with_key(cert.key_algorithm.oid, cert.key, hash, signer.authenticated_der, signer.encrypted);
    }

    // The message certificate a signer names by issuer and serial or key id.
    std::optional<Certificate> signer_certificate(const Message& msg, const Signer& signer, const std::vector<Va>& extra) {
        auto match = [&](const Certificate& cert) {
            if (!signer.key_id.empty()) {
                for (const auto& extension : cert.extensions)
                    if (extension.oid == "2.5.29.14") {
                        const auto node = der::read(extension.value);
                        if (Bytes(node.content.begin(), node.content.end()) == signer.key_id) return true;
                    }
                return false;
            }
            return cert.issuer == signer.issuer && compare_integer(cert.serial, signer.serial);
        };
        for (const auto& encoded : msg.certificates) {
            try {
                auto cert = parse_certificate(encoded);
                if (match(cert)) return cert;
            } catch (const der::Error&) {}
        }
        for (auto item : extra) if (match(context(item).parsed)) return context(item).parsed;
        return std::nullopt;
    }

    // ---- DPAPI. Blobs are this runtime's own format: magic, salt, IV,
    // description, AES-256-CBC ciphertext and an HMAC-SHA256 tag over all of
    // it. Keys derive from a random prefix secret and the optional entropy.

    static constexpr std::array<std::uint8_t, 4> protect_magic{'T', 'M', 'D', 'P'};

    const Bytes& protect_secret() {
        if (!protect_key.empty()) return protect_key;
        const std::u16string directory = u"C:\\ProgramData\\Microsoft\\Protect", path = directory + u"\\transmute.key";
        try { protect_key = read_file(path); } catch (const Failure&) {}
        if (protect_key.size() != 32) {
            protect_key.resize(32);
            arc4random_buf(protect_key.data(), protect_key.size());
            try { files.make_directory(u"C:\\ProgramData\\Microsoft"); } catch (const FileError&) {}
            try { files.make_directory(directory); } catch (const FileError&) {}
            try { write_file(path, protect_key); } catch (const Failure&) {}
        }
        return protect_key;
    }

    std::pair<Bytes, Bytes> protect_keys(View salt, View entropy) {
        const auto& secret = protect_secret();
        auto derive = [&](char label) {
            Bytes input{std::uint8_t(label)};
            input.insert(input.end(), salt.begin(), salt.end());
            input.insert(input.end(), entropy.begin(), entropy.end());
            return hmac_sha256(secret, input);
        };
        return {derive('E'), derive('M')};
    }

    Bytes protect(View plain, const std::u16string& description, View entropy) {
        Bytes salt(16), iv(16);
        arc4random_buf(salt.data(), salt.size());
        arc4random_buf(iv.data(), iv.size());
        const auto [encryption, authentication] = protect_keys(salt, entropy);
        const auto cipher = aes_cbc(true, encryption, iv, plain);
        if (!cipher) throw Failure{invalid_data};
        Bytes out(protect_magic.begin(), protect_magic.end());
        out.insert(out.end(), salt.begin(), salt.end());
        out.insert(out.end(), iv.begin(), iv.end());
        const Dword length = Dword(description.size() * 2);
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&length), reinterpret_cast<const std::uint8_t*>(&length) + 4);
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(description.data()),
                   reinterpret_cast<const std::uint8_t*>(description.data()) + length);
        out.insert(out.end(), cipher->begin(), cipher->end());
        const auto tag = hmac_sha256(authentication, out);
        out.insert(out.end(), tag.begin(), tag.end());
        return out;
    }

    std::pair<Bytes, std::u16string> unprotect(View blob, View entropy) {
        constexpr std::size_t header = 4 + 16 + 16 + 4, tag_size = 32;
        if (blob.size() < header + tag_size || !std::equal(protect_magic.begin(), protect_magic.end(), blob.begin()))
            throw Failure{invalid_data};
        const auto salt = blob.subspan(4, 16), iv = blob.subspan(20, 16);
        const auto length = read32(blob, 36);
        if (length > blob.size() - header - tag_size) throw Failure{invalid_data};
        const auto [encryption, authentication] = protect_keys(salt, entropy);
        const auto body = blob.first(blob.size() - tag_size);
        const auto tag = hmac_sha256(authentication, body);
        if (!std::equal(tag.begin(), tag.end(), blob.end() - tag_size)) throw Failure{invalid_data};
        std::u16string description(length / 2, u'\0');
        std::memcpy(description.data(), blob.data() + header, length);
        const auto plain = aes_cbc(false, encryption, iv, body.subspan(header + length));
        if (!plain) throw Failure{invalid_data};
        return {*plain, description};
    }

    // ---- enhanced key usage: the property (9) holds the encoded list.

    static constexpr Dword prop_enhkey_usage = 9;

    static std::vector<std::string> usage_list(View encoded) {
        std::vector<std::string> list;
        for (const auto& item : der::children(der::read(encoded))) list.push_back(der::oid_string(item.content));
        return list;
    }
    static Bytes usage_encoding(const std::vector<std::string>& list) {
        std::vector<Bytes> items;
        for (const auto& oid : list) items.push_back(der::tlv(der::oid, der::oid_content(oid)));
        return der::tlv(der::sequence, der::join(items));
    }
    // Nothing means every usage is allowed.
    std::optional<std::vector<std::string>> usages(const Context& item, Dword flags) {
        constexpr Dword extension_only = 2, property_only = 4;
        if (!(flags & extension_only))
            if (auto it = item.properties.find(prop_enhkey_usage); it != item.properties.end()) return usage_list(it->second);
        if (!(flags & property_only))
            for (const auto& extension : item.parsed.extensions)
                if (extension.oid == "2.5.29.37") return usage_list(extension.value);
        return std::nullopt;
    }

    Va more(Call& c, Text name);

    // ---- dispatch

    Va dispatch(Text name, Call& c) {
        auto& m = c.memory;
        auto dword = [&](unsigned i) { return Dword(c.arg(i)); };

        if (name == "CryptMemAlloc") {
            return vm.allocate(std::max<Va>(dword(0), 1), false);
        }
        if (name == "CryptMemFree") { if (c.arg(0)) vm.release(c.arg(0)); return 0; }
        if (name == "CryptMemRealloc") return vm.resize(c.arg(0), dword(1));

        if (name == "CertOpenStore") {
            // (provider, encoding, crypt provider, flags, parameter)
            constexpr Dword delete_flag = 0x10;
            Dword provider = 0;
            if (c.arg(0) > 0xffff) {
                auto text = c.narrow(c.arg(0), 64);
                for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 32;
                provider = text == "MEMORY" ? 2 : text == "SYSTEM" ? 10 : text == "COLLECTION" ? 11 :
                           text == "PKCS7" ? 5 : text == "SERIALIZED" ? 6 : text == "FILE" ? 3 :
                           text == "FILENAME" ? 8 : text == "PHYSICAL" ? 14 : 0;
            } else provider = dword(0);
            if (!provider || provider > 17) throw Failure{file_missing};
            if (dword(3) & delete_flag) {
                if (provider == 2 || provider == 11) throw Failure{not_implemented};
                return 0; // deleting a system store that does not exist succeeds
            }
            const auto handle = open_store(provider);
            if (provider == 1 && c.arg(4)) { // CERT_STORE_PROV_MSG
                const auto& source = message(c.arg(4));
                for (const auto& encoded : source.certificates)
                    try { release(add_to_store(c, handle, parse_certificate(encoded), 4, nullptr)); } catch (const der::Error&) {}
            } else if (provider == 5 && c.arg(4)) { // CERT_STORE_PROV_PKCS7
                Message temporary;
                temporary.input = In{m, c.arg(4)}.blob(0);
                try { decode_message(temporary); }
                catch (...) { close_store(handle); throw; }
                for (const auto& encoded : temporary.certificates)
                    try { release(add_to_store(c, handle, parse_certificate(encoded), 4, nullptr)); } catch (const der::Error&) {}
            } else if (provider == 6 && c.arg(4)) { // CERT_STORE_PROV_SERIALIZED
                try { load_serialized(c, handle, In{m, c.arg(4)}.blob(0)); }
                catch (...) { close_store(handle); throw; }
            } else if ((provider == 7 || provider == 8) && c.arg(4)) { // CERT_STORE_PROV_FILENAME_A/W
                constexpr Dword open_existing = 0x4000, create_new = 0x2000;
                const auto path = provider == 8 ? c.wide(c.arg(4)) : crypt::utf16(c.narrow(c.arg(4)));
                try {
                    Bytes data;
                    bool found = true;
                    try { data = read_file(path); } catch (const Failure& f) {
                        if (f.code != 2 && f.code != 3) throw;
                        found = false;
                    }
                    if (!found && (dword(3) & open_existing)) throw Failure{2};
                    if (found && (dword(3) & create_new)) throw Failure{80};
                    if (!data.empty()) load_any(c, handle, data);
                } catch (...) { close_store(handle); throw; }
            }
            return handle;
        }
        if (name.starts_with("CertOpenSystemStore")) return open_store(10);
        if (name == "CertDuplicateStore") { ++store(c.arg(0)).references; return c.arg(0); }
        if (name == "CertCloseStore") {
            if (!c.arg(0)) return 1;
            if (store(c.arg(0)).hidden) throw Failure{0x8000ffffu}; // E_UNEXPECTED
            close_store(c.arg(0));
            return 1;
        }
        if (name == "CertControlStore") { store(c.arg(0)); return 1; }
        if (name == "CertAddStoreToCollection") {
            auto& collection = store(c.arg(0));
            store(c.arg(1));
            if (collection.provider != 11) throw Failure{invalid_arg};
            ++store(c.arg(1)).references;
            collection.children.emplace_back(c.arg(1), dword(2));
            return 1;
        }
        if (name == "CertRemoveStoreFromCollection") {
            auto& collection = store(c.arg(0));
            const auto before = collection.children.size();
            std::erase_if(collection.children, [&](auto& item) { return item.first == c.arg(1); });
            if (before != collection.children.size()) close_store(c.arg(1));
            return 0;
        }
        if (name == "CertCreateCTLContext") {
            if (!(dword(0) & (x509_encoding | pkcs7_encoding))) throw Failure{invalid_arg};
            if (!c.arg(1)) throw Failure{invalid_arg};
            return make_ctl(c, In{m, 0}.bytes(c.arg(1), dword(2)), hidden_store());
        }
        if (name == "CertAddEncodedCTLToStore") {
            // (store, encoding, data, length, disposition, context*)
            if (!c.arg(0)) throw Failure{invalid_arg};
            const auto added = add_ctl(c, c.arg(0), In{m, 0}.bytes(c.arg(2), dword(3)), dword(4));
            if (c.arg(5)) m.write<Va>(c.arg(5), added);
            else release_ctl(added);
            return 1;
        }
        if (name == "CertEnumCTLsInStore") {
            const auto& list = store(c.arg(0)).ctls;
            std::size_t start = 0;
            if (c.arg(1)) {
                const auto at = std::ranges::find(list, c.arg(1));
                start = at == list.end() ? list.size() : std::size_t(at - list.begin()) + 1;
                release_ctl(c.arg(1));
            }
            if (start >= list.size()) throw Failure{not_found};
            ++ctl_contexts.at(list[start]).references;
            return list[start];
        }
        if (name == "CertDuplicateCTLContext") {
            if (!c.arg(0)) return 0;
            ++ctl_context(c.arg(0)).references;
            return c.arg(0);
        }
        if (name == "CertFreeCTLContext") { if (c.arg(0)) release_ctl(c.arg(0)); return 1; }
        if (name == "CertGetCTLContextProperty") {
            auto& item = ctl_context(c.arg(0));
            const auto id = dword(1);
            if (const auto it = item.properties.find(id); it != item.properties.end()) return deliver(c, it->second, c.arg(2), c.arg(3));
            if (id == prop_sha1 || id == prop_md5) return deliver(c, digest(id == prop_sha1 ? 0x8004 : 0x8003, item.encoded), c.arg(2), c.arg(3));
            throw Failure{not_found};
        }
        if (name == "CertEnumCTLContextProperties") {
            auto& item = ctl_context(c.arg(0));
            const auto it = item.properties.upper_bound(dword(1));
            return it == item.properties.end() ? 0 : it->first;
        }
        if (const auto result = crl_api(c, name); result != ~Va{}) return result;

        if (name == "CertCreateCertificateContext") {
            if (!(dword(0) & x509_encoding)) throw Failure{invalid_arg};
            const auto cert = parse_certificate(In{m, 0}.bytes(c.arg(1), dword(2)));
            return make_context(c, cert, hidden_store());
        }
        if (name == "CertAddEncodedCertificateToStore") {
            // (store, encoding, data, length, disposition, context*)
            if (!(dword(1) & x509_encoding)) throw Failure{invalid_arg};
            store(c.arg(0));
            const auto cert = parse_certificate(In{m, 0}.bytes(c.arg(2), dword(3)));
            const auto added = add_to_store(c, c.arg(0), cert, dword(4), nullptr);
            if (c.arg(5)) m.write<Va>(c.arg(5), added);
            else release(added);
            return 1;
        }
        if (name == "CertAddCertificateContextToStore" || name == "CertAddCertificateLinkToStore") {
            auto& source = context(c.arg(1));
            Va added;
            if (!c.arg(0)) { ++source.references; added = c.arg(1); }
            else added = add_to_store(c, c.arg(0), source.parsed, dword(2), &source);
            if (c.arg(3)) m.write<Va>(c.arg(3), added);
            else release(added);
            return 1;
        }
        if (name == "CertDuplicateCertificateContext") {
            if (!c.arg(0)) return 0;
            ++context(c.arg(0)).references;
            return c.arg(0);
        }
        if (name == "CertFreeCertificateContext") {
            if (c.arg(0)) release(c.arg(0));
            return 1;
        }
        if (name == "CertDeleteCertificateFromStore") {
            auto& item = context(c.arg(0));
            if (item.stored && stores.contains(item.store)) {
                auto& list = store(item.store).certificates;
                if (std::ranges::find(list, c.arg(0)) != list.end()) {
                    std::erase(list, c.arg(0));
                    item.stored = false;
                    release(c.arg(0)); // the store's reference
                }
            }
            release(c.arg(0)); // the caller's reference
            return 1;
        }
        if (name == "CertEnumCertificatesInStore" || name == "CertFindCertificateInStore") {
            const bool find = name == "CertFindCertificateInStore";
            const auto handle = c.arg(0);
            const auto previous = c.arg(find ? 5 : 1);
            const auto list = members(handle);
            std::size_t start = 0;
            if (previous) {
                const auto order = context(previous).order;
                start = list.size();
                for (std::size_t i = 0; i < list.size(); ++i)
                    if (contexts.at(list[i]).order > order) { start = i; break; }
                if (const auto at = std::ranges::find(list, previous); at != list.end())
                    start = std::size_t(at - list.begin()) + 1;
                release(previous);
            }
            const auto type = dword(3);
            const auto para = c.arg(4);
            for (std::size_t i = start; i < list.size(); ++i) {
                auto& item = contexts.at(list[i]);
                if (find && !matches(c, item, type, para)) continue;
                ++item.references;
                return list[i];
            }
            throw Failure{not_found};
        }
        if (name == "CertGetIssuerCertificateFromStore") {
            // (store, subject, previous, flags*)
            const auto& subject = context(c.arg(1)).parsed;
            const auto list = members(c.arg(0));
            std::size_t start = 0;
            if (c.arg(2)) {
                if (const auto at = std::ranges::find(list, c.arg(2)); at != list.end()) start = std::size_t(at - list.begin()) + 1;
                release(c.arg(2));
            }
            if (c.arg(3)) {
                auto flags = m.read<Dword>(c.arg(3));
                if (flags & ~Dword(0x7 | 0x10000 | 0x20000)) throw Failure{invalid_arg};
                // CERT_STORE_TIME_VALIDITY_FLAG: clear when valid.
                if (flags & 4) {
                    const auto now = current_filetime();
                    if (now >= subject.not_before && now <= subject.not_after) flags &= ~4u;
                }
                flags &= ~(1u | 2u); // no signature or revocation failures are reported
                m.write<Dword>(c.arg(3), flags);
            }
            for (std::size_t i = start; i < list.size(); ++i)
                if (contexts.at(list[i]).parsed.subject == subject.issuer) {
                    ++contexts.at(list[i]).references;
                    return list[i];
                }
            throw Failure{not_found};
        }
        if (name == "CertGetSubjectCertificateFromStore") {
            // (store, encoding, CERT_INFO* with Issuer and SerialNumber)
            const In info{m, c.arg(2)};
            const auto issuer = info.blob(48), serial = info.blob(8);
            for (auto item : members(c.arg(0))) {
                auto& entry = contexts.at(item);
                if (entry.parsed.issuer == issuer && entry.parsed.serial == serial) { ++entry.references; return item; }
            }
            throw Failure{not_found};
        }
        if (name == "CertGetCertificateContextProperty") {
            auto& item = context(c.arg(0));
            const auto id = dword(1);
            if (id == prop_access_state) {
                const Dword state = 0;
                return deliver(c, View(reinterpret_cast<const std::uint8_t*>(&state), 4), c.arg(2), c.arg(3));
            }
            if (id == prop_key_prov_info && item.properties.contains(id))
                return deliver(c, key_prov_info(item.properties.at(id)), c.arg(2), c.arg(3));
            const auto value = property(item, id);
            if (id == prop_sha1 || id == prop_md5) item.properties.try_emplace(id, value);
            return deliver(c, value, c.arg(2), c.arg(3));
        }
        if (name == "CertSetCertificateContextProperty") {
            auto& item = context(c.arg(0));
            const Dword id = dword(1); const Va data = c.arg(3);
            if (id == prop_cert || id == 0) throw Failure{invalid_arg};
            if (!data) { item.properties.erase(id); return 1; }
            if (id == prop_key_prov_info) {
                item.properties[id] = flatten_key_prov_info(In{m, data});
                return 1;
            }
            if (id == prop_key_spec || id == prop_access_state) {
                item.properties[id] = In{m, 0}.bytes(data, 4);
                return 1;
            }
            if (id == prop_key_context) {
                item.properties[id] = In{m, 0}.bytes(data, m.read<Dword>(data));
                return 1;
            }
            const auto value = In{m, data}.blob(0);
            if ((id == prop_sha1 && value.size() != 20) || (id == prop_md5 && value.size() != 16) || value.empty())
                if (id == prop_sha1 || id == prop_md5) throw Failure{invalid_arg};
            item.properties[id] = value;
            return 1;
        }
        if (name == "CertEnumCertificateContextProperties") {
            auto& item = context(c.arg(0));
            const auto it = item.properties.upper_bound(dword(1));
            return it == item.properties.end() ? 0 : it->first;
        }
        if (name == "CertSerializeCertificateStoreElement") {
            auto& item = context(c.arg(0));
            Bytes out;
            auto element = [&](Dword id, View value) {
                const Dword header[3]{id, 1, Dword(value.size())};
                out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(header),
                           reinterpret_cast<const std::uint8_t*>(header) + 12);
                out.insert(out.end(), value.begin(), value.end());
            };
            for (const auto& [id, value] : item.properties) element(id, value);
            element(prop_cert, item.encoded);
            return deliver(c, out, c.arg(2), c.arg(3));
        }
        if (name == "CertVerifyTimeValidity") {
            // (time or null for now, CERT_INFO*): -1 before, 1 after, 0 within.
            const auto now = c.arg(0) ? m.read<std::uint64_t>(c.arg(0)) : current_filetime();
            const auto before = m.read<std::uint64_t>(c.arg(1) + 64), after = m.read<std::uint64_t>(c.arg(1) + 72);
            return now < before ? ~Va{} >> 32 : now > after ? 1 : 0;
        }
        if (name == "CertCompareCertificate") {
            const In a{m, c.arg(1)}, b{m, c.arg(2)};
            return a.blob(48) == b.blob(48) && compare_integer(a.blob(8), b.blob(8));
        }
        if (name == "CertCompareCertificateName") {
            const In a{m, c.arg(1)}, b{m, c.arg(2)};
            return a.blob(0) == b.blob(0);
        }
        if (name == "CertCompareIntegerBlob") return compare_integer(In{m, c.arg(0)}.blob(0), In{m, c.arg(1)}.blob(0));
        if (name == "CertComparePublicKeyInfo") {
            const In a{m, c.arg(1)}, b{m, c.arg(2)};
            auto key = [](const In& in) {
                auto bits = in.blob(24);
                // RSA keys compare by their decoded values; leading zeros do not matter.
                return std::pair{bits, in.u32(40)};
            };
            return key(a) == key(b);
        }
        if (name == "CertGetPublicKeyLength") {
            const In info{m, c.arg(1)};
            const auto key = info.blob(24);
            try {
                const auto node = der::read(key);
                der::Cursor fields(node);
                auto modulus = fields.next(der::integer).content;
                while (!modulus.empty() && !modulus[0]) modulus = modulus.subspan(1);
                return modulus.size() * 8;
            } catch (const der::Error&) { throw Failure{0x80090005u}; } // NTE_BAD_DATA
        }
        // The Find helpers return null without setting the last error.
        if (name == "CertFindExtension" || name == "CertFindAttribute") {
            // (oid, count, CERT_EXTENSION* or CRYPT_ATTRIBUTE*)
            if (!c.arg(0) || !c.arg(2)) return 0;
            const auto wanted = c.narrow(c.arg(0), 256);
            const Va stride = name == "CertFindExtension" ? 32 : 24;
            for (Dword i = 0; i < dword(1); ++i) {
                const auto item = c.arg(2) + stride * Va(i);
                if (In{m, item}.string(0) == wanted) return item;
            }
            return 0;
        }
        if (name == "CertFindRDNAttr") {
            // (oid, CERT_NAME_INFO*)
            if (!c.arg(0) || !c.arg(1)) return 0;
            const auto wanted = c.narrow(c.arg(0), 256);
            const In info{m, c.arg(1)};
            for (Dword i = 0; i < info.u32(0); ++i) {
                const In rdn{m, info.ptr(8) + 16 * Va(i)};
                for (Dword j = 0; j < rdn.u32(0); ++j) {
                    const auto item = rdn.ptr(8) + 32 * Va(j);
                    if (In{m, item}.string(0) == wanted) return item;
                }
            }
            return 0;
        }
        if (name == "CertGetEnhancedKeyUsage") {
            // (context, flags, CTL_USAGE*, size*): from the extension.
            auto& item = context(c.arg(0));
            if (!c.arg(3)) throw Failure{invalid_parameter};
            if (const auto list = usages(item, dword(1))) {
                deliver(c, decode_struct(36, {}, usage_encoding(*list), 0), c.arg(2), c.arg(3));
                if (list->empty()) c.error(not_found);
                return 1;
            }
            Layout empty(16);
            deliver(c, empty, c.arg(2), c.arg(3));
            c.error(not_found);
            return 1;
        }
        if (name == "CertGetIntendedKeyUsage") {
            // (encoding, CERT_INFO*, usage bytes, count)
            const In info{m, c.arg(1)};
            for (Dword i = 0; i < info.u32(192); ++i) {
                const In extension{m, info.ptr(200) + 32 * Va(i)};
                if (extension.string(0) != "2.5.29.15") continue;
                const auto node = der::read(extension.blob(16));
                const auto bits = node.content.size() > 1 ? Bytes(node.content.begin() + 1, node.content.end()) : Bytes{};
                for (Dword k = 0; k < dword(3); ++k) m.write<std::uint8_t>(c.arg(2) + k, k < bits.size() ? bits[k] : 0);
                return 1;
            }
            c.error(0);
            return 0;
        }
        if (name == "CryptHashCertificate" || name == "CryptHashToBeSigned" || name == "CryptHashPublicKeyInfo") {
            Dword algorithm = 0x8004;
            Bytes data;
            Va out, size;
            if (name == "CryptHashCertificate") {
                // (provider, algid, flags, data, length, hash, hash length*)
                if (dword(1)) algorithm = dword(1);
                data = In{m, 0}.bytes(c.arg(3), dword(4));
                out = c.arg(5);
                size = c.arg(6);
            } else if (name == "CryptHashToBeSigned") {
                // (provider, encoding, data, length, hash, hash length*)
                const auto encoded = In{m, 0}.bytes(c.arg(2), dword(3));
                const auto node = der::read(encoded);
                if (node.tag != der::sequence) throw der::Error{der::bad_tag};
                data.assign(der::children(node).at(0).whole.begin(), der::children(node).at(0).whole.end());
                out = c.arg(4);
                size = c.arg(5);
            } else {
                // (provider, algid, flags, encoding, CERT_PUBLIC_KEY_INFO*, hash, length*)
                if (dword(1)) algorithm = dword(1);
                if (!(dword(3) & x509_encoding)) throw Failure{0x80090008u};
                const In info{m, c.arg(4)};
                data = sequence_key(info);
                out = c.arg(5);
                size = c.arg(6);
            }
            const auto value = digest(algorithm, data);
            if (value.empty()) throw Failure{0x80090008u}; // NTE_BAD_ALGID
            return deliver(c, value, out, size);
        }
        if (name.starts_with("CertGetNameString")) {
            // (context, type, flags, type parameter, output, capacity)
            const bool wide = name.back() == 'W';
            auto& item = context(c.arg(0));
            const bool issuer = dword(2) & 1;
            std::u16string text;
            switch (dword(1)) {
            case 1: // CERT_NAME_EMAIL_TYPE
                if (auto email = alt_name(item.parsed, issuer, 2)) text = *email;
                else text = attribute(issuer ? item.parsed.issuer : item.parsed.subject, "1.2.840.113549.1.9.1");
                break;
            case 2: { // CERT_NAME_RDN_TYPE
                const auto format = c.arg(3) ? m.read<Dword>(c.arg(3)) : 1u;
                text = name_to_string(issuer ? item.parsed.issuer : item.parsed.subject, format);
                break;
            }
            case 3: // CERT_NAME_ATTR_TYPE
                if (c.arg(3)) text = attribute(issuer ? item.parsed.issuer : item.parsed.subject, c.narrow(c.arg(3), 256));
                break;
            case 5: // CERT_NAME_FRIENDLY_DISPLAY_TYPE
                if (auto it = item.properties.find(prop_friendly_name); it != item.properties.end() && !issuer) {
                    text.assign(reinterpret_cast<const char16_t*>(it->second.data()), it->second.size() / 2);
                    while (!text.empty() && !text.back()) text.pop_back();
                    break;
                }
                [[fallthrough]];
            case 4: text = simple_name(item.parsed, issuer); break;
            case 6: // CERT_NAME_DNS_TYPE
                if (auto dns = alt_name(item.parsed, issuer, 3)) text = *dns;
                else text = attribute(issuer ? item.parsed.issuer : item.parsed.subject, "2.5.4.3");
                break;
            case 7: if (auto url = alt_name(item.parsed, issuer, 7)) text = *url; break;
            default: break;
            }
            return deliver_text(c, text, c.arg(4), dword(5), wide);
        }
        if (name.starts_with("CertNameToStr")) {
            // (encoding, CERT_NAME_BLOB*, format, output, capacity)
            const bool wide = name.back() == 'W';
            std::u16string text;
            const auto encoded = In{m, c.arg(1)}.blob(0);
            try { text = name_to_string(encoded, dword(2)); } catch (const der::Error&) {}
            return deliver_text(c, text, c.arg(3), dword(4), wide);
        }
        if (name.starts_with("CertStrToName")) {
            // (encoding, text, format, reserved, output, size*, error*)
            const bool wide = name.back() == 'W';
            if (!c.arg(1) || !c.arg(5)) throw Failure{invalid_arg};
            const auto text = wide ? c.wide(c.arg(1)) : crypt::utf16(c.narrow(c.arg(1)));
            std::size_t error_at = 0;
            Bytes encoded;
            try { encoded = string_to_name(text, dword(2), error_at); }
            catch (const Failure&) {
                if (c.arg(6)) {
                    // The error pointer addresses the caller's string.
                    Va offset = error_at;
                    if (!wide) offset = crypt::utf8(std::u16string_view(text).substr(0, error_at)).size();
                    m.write<Va>(c.arg(6), c.arg(1) + offset * (wide ? 2 : 1));
                }
                throw;
            }
            if (!(dword(0) & x509_encoding)) throw Failure{file_missing};
            if (c.arg(6)) m.write<Va>(c.arg(6), 0);
            deliver(c, encoded, c.arg(4), c.arg(5));
            c.error(0);
            return 1;
        }
        if (name.starts_with("CertRDNValueToStr")) {
            // (value type, CERT_RDN_VALUE_BLOB*, output, capacity)
            const bool wide = name.back() == 'W';
            const auto type = dword(0) & 0xff;
            const auto value = In{m, c.arg(1)}.blob(0);
            std::u16string text;
            if (type == 12 || type == 13) { // BMP and UTF-8 values are already WCHARs
                text.resize(value.size() / 2);
                std::memcpy(text.data(), value.data(), text.size() * 2);
            } else if (type >= 3 && type <= 11 && type != 1 && type != 2) text.assign(value.begin(), value.end());
            return deliver_text(c, text, c.arg(2), dword(3), wide);
        }

        if (name == "CertGetCertificateChain") {
            // (engine, context, time, additional store, para, flags, reserved, chain*)
            if (!c.arg(1) || !c.arg(7)) throw Failure{invalid_arg};
            context(c.arg(1));
            m.write<Va>(c.arg(7), build_chain(c, c.arg(1), c.arg(3), c.arg(2)));
            return 1;
        }
        if (name == "CertFreeCertificateChain") {
            const auto it = chains.find(c.arg(0));
            if (it == chains.end()) return 0;
            if (--it->second.references) return 0;
            for (auto item : it->second.contexts) release(item);
            vm.release(it->first);
            chains.erase(it);
            return 0;
        }
        if (name == "CertDuplicateCertificateChain") {
            const auto it = chains.find(c.arg(0));
            if (it == chains.end()) return 0;
            ++it->second.references;
            return c.arg(0);
        }
        if (name == "CertVerifyCertificateChainPolicy") {
            // (policy, chain, para, CERT_CHAIN_POLICY_STATUS*)
            if (!chains.contains(c.arg(1)) || !c.arg(3)) throw Failure{invalid_arg};
            const auto errors = m.read<Dword>(c.arg(1) + 4);
            Dword status = 0;
            if (errors & 0x10000) status = 0x800b010au;   // CERT_E_CHAINING
            else if (errors & 0x20) status = 0x800b0109u; // CERT_E_UNTRUSTEDROOT
            else if (errors & 1) status = 0x800b0101u;    // CERT_E_EXPIRED
            m.write<Dword>(c.arg(3) + 4, status);
            m.write<std::int32_t>(c.arg(3) + 8, status ? 0 : -1);
            m.write<std::int32_t>(c.arg(3) + 12, status ? 0 : -1);
            return 1;
        }
        if (name == "CertCreateCertificateChainEngine") {
            if (!c.arg(1)) throw Failure{invalid_arg};
            m.write<Va>(c.arg(1), 0x1c00001);
            return 1;
        }
        if (name == "CertFreeCertificateChainEngine") return 0;

        if (name == "CryptEncodeObjectEx" || name == "CryptEncodeObject") {
            const bool extended = name == "CryptEncodeObjectEx";
            std::string oid;
            const auto type = type_key(c, c.arg(1), oid);
            const auto info = c.arg(2);
            const auto flags = extended ? dword(3) : 0u;
            const auto output = c.arg(extended ? 5 : 3), size = c.arg(extended ? 6 : 4);
            if (!(dword(0) & (x509_encoding | pkcs7_encoding))) throw Failure{file_missing};
            if (!info) throw Failure{invalid_arg};
            const auto encoded = encode_struct(m, type, oid, info);
            constexpr Dword allocate = 0x8000;
            if (flags & allocate) {
                if (!output) throw Failure{invalid_arg};
                const auto block = local(c, encoded.size(), c.arg(4));
                if (!block) throw Failure{out_of_memory};
                m.write(block, encoded.data(), encoded.size());
                m.write<Va>(output, block);
                if (size) m.write<Dword>(size, Dword(encoded.size()));
                return 1;
            }
            return deliver(c, encoded, output, size);
        }
        if (name == "CryptDecodeObjectEx" || name == "CryptDecodeObject") {
            const bool extended = name == "CryptDecodeObjectEx";
            std::string oid;
            const auto type = type_key(c, c.arg(1), oid);
            const auto data = In{m, 0}.bytes(c.arg(2), dword(3));
            const auto flags = dword(4);
            const auto output = c.arg(extended ? 6 : 5), size = c.arg(extended ? 7 : 6);
            if (!(dword(0) & (x509_encoding | pkcs7_encoding))) throw Failure{file_missing};
            if (!c.arg(2) && dword(3)) throw Failure{invalid_arg};
            const auto layout = decode_struct(type, oid, data, flags);
            constexpr Dword allocate = 0x8000;
            if (extended && (flags & allocate)) {
                if (!output) throw Failure{invalid_arg};
                const auto block = local(c, layout.size(), c.arg(5));
                if (!block) throw Failure{out_of_memory};
                const auto bytes = layout.resolve(block);
                m.write(block, bytes.data(), bytes.size());
                m.write<Va>(output, block);
                if (size) m.write<Dword>(size, Dword(layout.size()));
                return 1;
            }
            return deliver(c, layout, output, size);
        }

        if (name == "CryptMsgOpenToDecode") {
            // (encoding, flags, type, provider, recipient, stream)
            if (!(dword(0) & pkcs7_encoding)) throw Failure{invalid_arg};
            const auto type = dword(2);
            if (type > 6) throw Failure{invalid_msg_type};
            return open_message(type);
        }
        if (name == "CryptMsgOpenToEncode") {
            // (encoding, flags, type, info, inner OID, stream): data only.
            if (!(dword(0) & pkcs7_encoding)) throw Failure{invalid_arg};
            if (dword(2) != 1) throw Failure{invalid_msg_type};
            const auto handle = open_message(1);
            messages.at(handle).encoding = true;
            return handle;
        }
        if (name == "CryptMsgDuplicate") {
            if (!c.arg(0)) return 0;
            ++message(c.arg(0)).references;
            return c.arg(0);
        }
        if (name == "CryptMsgClose") {
            if (!c.arg(0)) return 1;
            auto it = messages.find(c.arg(0));
            if (it == messages.end()) throw Failure{invalid_handle};
            if (!--it->second.references) messages.erase(it);
            return 1;
        }
        if (name == "CryptMsgUpdate") {
            auto& msg = message(c.arg(0));
            if (msg.decoded) throw Failure{msg_error};
            const auto data = In{m, 0}.bytes(c.arg(1), dword(2));
            if (msg.encoding) {
                msg.data.insert(msg.data.end(), data.begin(), data.end());
                if (dword(3)) msg.decoded = true;
                return 1;
            }
            msg.input.insert(msg.input.end(), data.begin(), data.end());
            try { decode_message(msg); }
            catch (const der::Error& e) {
                if (e.code == der::end_of_data && !dword(3)) return 1; // more data to come
                throw;
            }
            return 1;
        }
        if (name == "CryptMsgGetParam") {
            // (message, parameter, index, data, size*)
            auto& msg = message(c.arg(0));
            const auto parameter = dword(1), index = dword(2);
            const auto output = c.arg(3), size = c.arg(4);
            auto deliver_dword = [&](Dword value) {
                return deliver(c, View(reinterpret_cast<const std::uint8_t*>(&value), 4), output, size);
            };
            if (msg.encoding) {
                if (parameter == 1) return deliver_dword(1);
                if (parameter == 2 || parameter == 3) {
                    if (!msg.decoded) throw Failure{0x80091010u}; // CRYPT_E_STREAM_MSG_NOT_READY
                    return deliver(c, encoded_data_message(msg, parameter == 3), output, size);
                }
                throw Failure{invalid_msg_type};
            }
            if (!msg.decoded) throw Failure{0x80091010u};
            const bool is_signed = msg.type == 2;
            switch (parameter) {
            case 1: return deliver_dword(msg.type);
            case 2: return deliver(c, msg.content, output, size);
            case 4: {
                if (!is_signed) throw Failure{invalid_msg_type};
                const auto& text = msg.inner_type;
                return deliver(c, View(reinterpret_cast<const std::uint8_t*>(text.c_str()), text.size() + 1), output, size);
            }
            case 5: if (!is_signed) throw Failure{invalid_msg_type}; return deliver_dword(Dword(msg.signers.size()));
            case 6: case 39: case 7: case 8: case 9: case 10: {
                if (!is_signed) throw Failure{invalid_msg_type};
                if (index >= msg.signers.size()) throw Failure{invalid_index};
                const auto& signer = msg.signers[index];
                if (parameter == 6 || parameter == 39) {
                    Layout out(parameter == 6 ? 136 : 144);
                    put_signer(out, 0, signer, parameter == 39);
                    return deliver(c, out, output, size);
                }
                if (parameter == 7) {
                    Layout out(208);
                    out.blob(48, signer.issuer);
                    out.blob(8, signer.serial);
                    return deliver(c, out, output, size);
                }
                if (parameter == 8) {
                    Layout out(24);
                    out.str(0, signer.hash.oid);
                    out.blob(8, signer.hash.parameters);
                    return deliver(c, out, output, size);
                }
                Layout out(16);
                put_attributes(out, 0, parameter == 9 ? signer.authenticated : signer.unauthenticated);
                return deliver(c, out, output, size);
            }
            case 11: if (!is_signed) throw Failure{invalid_msg_type}; return deliver_dword(Dword(msg.certificates.size()));
            case 12:
                if (!is_signed) throw Failure{invalid_msg_type};
                if (index >= msg.certificates.size()) throw Failure{invalid_index};
                return deliver(c, msg.certificates[index], output, size);
            case 13: if (!is_signed) throw Failure{invalid_msg_type}; return deliver_dword(Dword(msg.crls.size()));
            case 14:
                if (!is_signed) throw Failure{invalid_msg_type};
                if (index >= msg.crls.size()) throw Failure{invalid_index};
                return deliver(c, msg.crls[index], output, size);
            case 29: return deliver(c, msg.input, output, size);
            case 30: if (!is_signed) throw Failure{invalid_msg_type}; return deliver_dword(msg.version);
            default: throw Failure{invalid_msg_type};
            }
        }
        if (name == "CryptMsgControl") {
            message(c.arg(0));
            throw Failure{0x80090006u}; // NTE_BAD_SIGNATURE: signatures are not verified
        }
        if (name == "CryptGetMessageSignerCount") {
            // (encoding, data, length): -1 on failure.
            Message temporary;
            temporary.input = In{m, 0}.bytes(c.arg(1), dword(2));
            try { decode_message(temporary); }
            catch (const der::Error& e) { c.error(e.code); return Dword(-1); }
            catch (const Failure& f) { c.error(f.code); return Dword(-1); }
            if (temporary.type != 2) { c.error(invalid_msg_type); return Dword(-1); }
            return temporary.signers.size();
        }
        if (name == "CryptQueryObject") return query(c);

        if (name.starts_with("CryptBinaryToString")) return binary_to_string(c, name.back() == 'W');
        if (name.starts_with("CryptStringToBinary")) return string_to_binary(c, name.back() == 'W');

        if (name == "CertOIDToAlgId") {
            if (!c.arg(0)) return 0;
            const auto text = c.narrow(c.arg(0), 256);
            for (auto [oid, id] : algorithms) if (text == oid) return id;
            return 0;
        }
        if (name == "CertAlgIdToOID") {
            for (auto [id, oid] : algorithm_oids)
                if (id == dword(0)) {
                    const auto address = guest_string(oid);
                    m.write(address, oid, std::strlen(oid) + 1);
                    return address;
                }
            return 0;
        }
        if (name == "CryptFindOIDInfo") return find_oid_info(c);
        if (const auto result = more(c, name); result != ~Va{}) return result;
        if (name == "CryptFormatObject") {
            // (encoding, format type, string flags, struct, type, data,
            // length, output, size*). Only the default hex formatter is
            // provided: types with their own formatter fail without data.
            constexpr Dword no_hex = 0x10;
            if (!(dword(0) & x509_encoding)) throw Failure{file_missing};
            if (c.arg(4) && !c.arg(5)) throw Failure{invalid_arg};
            if (dword(2) & no_hex) throw Failure{file_missing};
            const auto data = In{m, 0}.bytes(c.arg(5), dword(6));
            static const char digits[] = "0123456789abcdef";
            std::u16string text;
            for (std::size_t i = 0; i < data.size(); ++i) {
                if (i) text += u' ';
                text += char16_t(digits[data[i] >> 4]);
                text += char16_t(digits[data[i] & 15]);
            }
            text.push_back(0);
            return deliver(c, View(reinterpret_cast<const std::uint8_t*>(text.data()), text.size() * 2), c.arg(7), c.arg(8));
        }
        if (name == "I_CryptAllocTls") {
            const auto index = next_tls++;
            tls[index];
            return index;
        }
        if (name == "I_CryptGetTls" || name == "I_CryptSetTls" || name == "I_CryptDetachTls" || name == "I_CryptFreeTls") {
            const auto slot = tls.find(dword(0));
            if (slot == tls.end()) throw Failure{invalid_arg};
            auto& values = slot->second;
            const auto thread = c.thread_id();
            if (name == "I_CryptSetTls") { values[thread] = c.arg(1); return 1; }
            const auto it = values.find(thread);
            const Va value = it == values.end() ? 0 : it->second;
            if (name == "I_CryptDetachTls" && it != values.end()) values.erase(it);
            if (name == "I_CryptFreeTls") { tls.erase(slot); return 1; }
            return value;
        }
        if (name == "I_CryptInstallOssGlobal") return oss_globals++;
        throw Failure{invalid_parameter};
    }

    static bool compare_integer(Bytes a, Bytes b) {
        // Little-endian blobs; high-order sign padding is not significant.
        auto trim = [](Bytes& v) {
            while (v.size() > 1 && ((v.back() == 0 && !(v[v.size() - 2] & 0x80)) ||
                                    (v.back() == 0xff && (v[v.size() - 2] & 0x80)))) v.pop_back();
        };
        trim(a);
        trim(b);
        return a == b;
    }

    static Bytes sequence_key(const In& info) {
        const auto algorithm = info.string(0);
        auto parameters = info.blob(8);
        auto bits = info.blob(24);
        Bytes content{std::uint8_t(info.u32(40))};
        content.insert(content.end(), bits.begin(), bits.end());
        const auto id = der::tlv(der::sequence, der::join({View(der::tlv(der::oid, der::oid_content(algorithm))), View(parameters)}));
        return der::tlv(der::sequence, der::join({View(id), View(der::tlv(der::bit_string, content))}));
    }

    bool matches(Call& c, const Context& item, Dword type, Va para) {
        auto& m = c.memory;
        const auto kind = type >> 16, info = type & 0xffff;
        const bool issuer = info == 4;
        const auto& name_bytes = issuer ? item.parsed.issuer : item.parsed.subject;
        switch (kind) {
        case 0: return true; // CERT_FIND_ANY
        case 1: return item.properties.count(prop_sha1) ? item.properties.at(prop_sha1) == In{m, para}.blob(0)
                                                        : digest(0x8004, item.encoded) == In{m, para}.blob(0);
        case 4: return digest(0x8003, item.encoded) == In{m, para}.blob(0);
        case 2: return name_bytes == In{m, para}.blob(0); // CERT_FIND_SUBJECT_NAME / ISSUER_NAME
        case 6: { // CERT_FIND_PUBLIC_KEY
            const In key{m, para};
            return key.blob(24) == item.parsed.key && key.string(0) == item.parsed.key_algorithm.oid;
        }
        case 7: case 8: { // CERT_FIND_SUBJECT_STR_A / _W: a case-insensitive substring of the name
            const auto wanted = kind == 7 ? crypt::utf16(c.narrow(para, 4096)) : c.wide(para, 4096);
            auto fold = [](std::u16string text) {
                for (auto& ch : text) if (ch >= 'A' && ch <= 'Z') ch += 32;
                return text;
            };
            const auto text = fold(name_to_string(name_bytes, 1));
            return text.find(fold(wanted)) != std::u16string::npos;
        }
        case 11: { // CERT_FIND_SUBJECT_CERT: CERT_INFO with Issuer and SerialNumber
            const In wanted{m, para};
            return wanted.blob(48) == item.parsed.issuer && compare_integer(wanted.blob(8), item.parsed.serial);
        }
        case 12: { // CERT_FIND_ISSUER_OF
            const auto& subject = context(para).parsed;
            return item.parsed.subject == subject.issuer;
        }
        case 13: return context(para).encoded == item.encoded; // CERT_FIND_EXISTING
        default: throw Failure{invalid_arg};
        }
    }

    Va binary_to_string(Call& c, bool wide) {
        // (data, length, flags, output, characters*)
        auto& m = c.memory;
        const auto data = In{m, 0}.bytes(c.arg(0), Dword(c.arg(1)));
        const auto flags = Dword(c.arg(2));
        const auto format = flags & 0xffff;
        if (!c.arg(4)) throw Failure{invalid_parameter};
        const char* newline = flags & 0x40000000 ? "" : flags & 0x80000000 ? "\n" : "\r\n";
        const bool wrap = !(flags & 0x40000000);
        std::string text;
        auto armor = [&](const char* label) {
            text = std::string("-----BEGIN ") + label + "-----" + newline + base64(data, true, newline) +
                   "-----END " + label + "-----" + newline;
        };
        auto hex_line = [&](bool ascii, bool address) {
            static const char digits[] = "0123456789abcdef";
            for (std::size_t row = 0; row < data.size(); row += 16) {
                if (address) { char buffer[16]; std::snprintf(buffer, sizeof buffer, "%04zx    ", row); text += buffer; }
                std::string line;
                for (std::size_t i = row; i < std::min(row + 16, data.size()); ++i) {
                    if (i > row) line += i - row == 8 ? "  " : " ";
                    line += digits[data[i] >> 4];
                    line += digits[data[i] & 15];
                }
                if (ascii) {
                    line.resize(47, ' ');
                    line += "   ";
                    for (std::size_t i = row; i < std::min(row + 16, data.size()); ++i)
                        line += data[i] >= 0x20 && data[i] < 0x7f ? char(data[i]) : '.';
                }
                text += line + newline;
            }
        };
        switch (format) {
        case 0: armor("CERTIFICATE"); break;
        case 1: text = base64(data, wrap, newline); break;
        case 2:
            if (wide) throw Failure{invalid_parameter};
            text.assign(data.begin(), data.end());
            break;
        case 3: armor("NEW CERTIFICATE REQUEST"); break;
        case 4: hex_line(false, false); break;
        case 5: hex_line(true, false); break;
        case 9: armor("X509 CRL"); break;
        case 0xa: hex_line(false, true); break;
        case 0xb: hex_line(true, true); break;
        case 0xc: {
            static const char digits[] = "0123456789abcdef";
            for (auto byte : data) { text += digits[byte >> 4]; text += digits[byte & 15]; }
            text += newline;
            break;
        }
        default: throw Failure{invalid_parameter};
        }
        const auto output = c.arg(3);
        const bool binary = format == 2;
        const std::size_t needed = text.size() + (binary ? 0 : 1);
        if (!output) { m.write<Dword>(c.arg(4), Dword(needed)); return 1; }
        if (m.read<Dword>(c.arg(4)) < needed) { m.write<Dword>(c.arg(4), Dword(needed)); throw Failure{more_data}; }
        if (wide) {
            const auto converted = crypt::utf16(text);
            m.write(output, converted.c_str(), (converted.size() + 1) * 2);
        } else m.write(output, text.c_str(), text.size() + (binary ? 0 : 1));
        m.write<Dword>(c.arg(4), Dword(text.size()));
        return 1;
    }

    Va string_to_binary(Call& c, bool wide) {
        // (text, characters, flags, output, size*, skip*, flags*)
        auto& m = c.memory;
        const auto length = Dword(c.arg(1));
        std::string text;
        if (!c.arg(0)) throw Failure{invalid_parameter};
        if (wide) {
            std::u16string source;
            if (length) { source.resize(length); m.read(c.arg(0), source.data(), length * 2); }
            else source = c.wide(c.arg(0), 1u << 24);
            text = crypt::utf8(source);
        } else if (length) {
            text.resize(length);
            m.read(c.arg(0), text.data(), length);
        } else text = c.narrow(c.arg(0), 1u << 24);
        if (!c.arg(4)) throw Failure{invalid_parameter};
        const auto format = Dword(c.arg(2)) & 0xffff;
        std::optional<Bytes> result;
        Dword used = format;
        switch (format) {
        case 0: case 3: case 9: result = unarmor(text); break;
        case 1: result = unbase64(text); break;
        case 2: result = Bytes(text.begin(), text.end()); break;
        case 4: case 0xc: result = unhex(text); break;
        case 6:
            if ((result = unarmor(text))) used = 0;
            else if ((result = unbase64(text))) used = 1;
            break;
        case 7:
            if ((result = unarmor(text))) used = 0;
            else if ((result = unbase64(text))) used = 1;
            else { result = Bytes(text.begin(), text.end()); used = 2; }
            break;
        case 8:
            if ((result = unhex(text))) used = 4;
            break;
        default: throw Failure{invalid_parameter};
        }
        if (!result) throw Failure{invalid_data};
        if (c.arg(5)) m.write<Dword>(c.arg(5), 0);
        if (c.arg(6)) m.write<Dword>(c.arg(6), used);
        const auto output = c.arg(3);
        const auto available = m.read<Dword>(c.arg(4));
        m.write<Dword>(c.arg(4), Dword(result->size()));
        if (!output) return 1;
        if (available < result->size()) throw Failure{more_data};
        if (!result->empty()) m.write(output, result->data(), result->size());
        return 1;
    }

    Va find_oid_info(Call& c) {
        // (key type, key, group): CRYPT_OID_INFO {cbSize, pszOID, pwszName,
        // dwGroupId, Algid, ExtraInfo, ...}. Hash and signature groups only.
        const auto& table = oid_infos;
        auto& m = c.memory;
        const auto key_type = Dword(c.arg(0)), group = Dword(c.arg(2));
        const OidInfo* found = nullptr;
        for (const auto& item : table) {
            if (group && group != item.group) continue;
            bool match = false;
            if (key_type == 1) match = c.narrow(c.arg(1), 256) == item.oid;
            else if (key_type == 2) match = c.wide(c.arg(1), 256) == item.name;
            else if (key_type == 3) match = m.read<Dword>(c.arg(1)) == item.algorithm;
            if (match) { found = &item; break; }
        }
        if (!found) return 0;
        return oid_info(c, *found);
    }

    Va oid_info(Call& c, const OidInfo& info) {
        auto& m = c.memory;
        const auto* found = &info;
        const auto key = std::string("oidinfo:") + found->oid;
        auto& address = strings[key];
        if (!address) {
            const std::string oid = found->oid;
            const std::u16string text = found->name;
            Layout out(64);
            out.u32(0, 64);
            out.str(8, oid);
            out.wstr(16, text);
            out.u32(24, found->group);
            out.u32(28, found->algorithm);
            out.wstr(48, found->cng);
            out.wstr(56, found->cng_extra);
            address = vm.allocate(out.size(), true);
            if (!address) throw Failure{out_of_memory};
            const auto data = out.resolve(address);
            m.write(address, data.data(), data.size());
        }
        return address;
    }
};

// Exports beyond the store, context and message core: DPAPI, signature
// checks, serialization, key usages, OID registries and the parts of
// crypt32 that report documented failures (CRLs, CTLs, private keys).
// Returns ~0 for names it does not handle.
Va CertStores::Impl::more(Call& c, Text name) {
    auto& m = c.memory;
    auto dword = [&](unsigned i) { return Dword(c.arg(i)); };
    constexpr Va unhandled = ~Va{};
    constexpr Dword not_impl = 0x80004001u, bad_signature = 0x80090006u, subject_form_unknown = 0x800b0003u,
                    no_key_property = 0x8009200bu, no_revocation_check = 0x80092012u;

    if (name == "CryptProtectData" || name == "CryptUnprotectData") {
        // (in, description, entropy, reserved, prompt, flags, out)
        const bool protecting = name == "CryptProtectData";
        if (!c.arg(0) || !c.arg(6)) throw Failure{invalid_parameter};
        const auto input = In{m, c.arg(0)}.blob(0);
        const auto entropy = c.arg(2) ? In{m, c.arg(2)}.blob(0) : Bytes{};
        Bytes output;
        if (protecting) output = protect(input, c.arg(1) ? c.wide(c.arg(1)) : std::u16string{}, entropy);
        else {
            auto [plain, description] = unprotect(input, entropy);
            output = std::move(plain);
            if (c.arg(1)) {
                const auto text = local(c, (description.size() + 1) * 2);
                if (!text) throw Failure{out_of_memory};
                m.write(text, description.data(), description.size() * 2);
                m.write<char16_t>(text + description.size() * 2, 0);
                m.write<Va>(c.arg(1), text);
            }
        }
        const auto block = local(c, output.size());
        if (!block) throw Failure{out_of_memory};
        if (!output.empty()) m.write(block, output.data(), output.size());
        m.write<Dword>(c.arg(6), Dword(output.size()));
        m.write<Va>(c.arg(6) + 8, block);
        c.error(0);
        return 1;
    }

    if (name == "CryptVerifyCertificateSignature" || name == "CryptVerifyCertificateSignatureEx") {
        // (provider, encoding, data, length, CERT_PUBLIC_KEY_INFO*) or
        // (provider, encoding, subject type, subject, issuer type, issuer, flags, extra)
        Bytes encoded;
        std::string key_algorithm;
        Bytes key;
        if (name == "CryptVerifyCertificateSignature") {
            if (!(dword(1) & x509_encoding)) throw Failure{invalid_arg};
            encoded = In{m, 0}.bytes(c.arg(2), dword(3));
            if (!c.arg(4)) throw Failure{invalid_arg};
            const In info{m, c.arg(4)};
            key_algorithm = info.string(0);
            key = info.blob(24);
        } else {
            if (!(dword(1) & x509_encoding)) throw Failure{invalid_arg};
            const auto subject_type = dword(2), issuer_type = dword(4);
            if (!c.arg(3)) throw Failure{invalid_arg};
            if (subject_type == 1) encoded = In{m, c.arg(3)}.blob(0);
            else if (subject_type == 2) encoded = context(c.arg(3)).encoded;
            else throw Failure{invalid_arg};
            if (issuer_type == 4) return 1; // CRYPT_VERIFY_CERT_SIGN_ISSUER_NULL
            if (!c.arg(5)) throw Failure{invalid_arg};
            if (issuer_type == 1) {
                const In info{m, c.arg(5)};
                key_algorithm = info.string(0);
                key = info.blob(24);
            } else if (issuer_type == 2) {
                const auto& issuer = context(c.arg(5)).parsed;
                key_algorithm = issuer.key_algorithm.oid;
                key = issuer.key;
            } else throw Failure{invalid_arg};
        }
        verify_signed_blob(encoded, key_algorithm, key);
        return 1;
    }

    if (name == "CryptHashCertificate2") {
        // (CNG algorithm name, flags, reserved, data, length, hash, hash length*)
        const auto algorithm = c.arg(0) ? c.wide(c.arg(0), 64) : std::u16string{};
        const Dword id = algorithm == u"SHA1" ? 0x8004 : algorithm == u"SHA256" ? 0x800c : algorithm == u"SHA384" ? 0x800d :
                         algorithm == u"SHA512" ? 0x800e : algorithm == u"MD5" ? 0x8003 : 0;
        if (!id) throw Failure{0x80090008u};
        return deliver(c, digest(id, In{m, 0}.bytes(c.arg(3), dword(4))), c.arg(5), c.arg(6));
    }

    if (name == "CertEnumSystemStore") {
        // (flags, location parameter, argument, callback(store name, flags, info, reserved, argument))
        if (!c.arg(3)) throw Failure{invalid_arg};
        const auto location = dword(0) & 0xff0000;
        if (location != 0x10000 && location != 0x20000) throw Failure{2}; // current user, local machine
        static const std::array<std::u16string_view, 5> stores{u"MY", u"Root", u"Trust", u"CA", u"TrustedPublisher"};
        const auto block = vm.allocate(64 + 4, true);
        if (!block) throw Failure{out_of_memory};
        m.write<Dword>(block + 64, 4); // CERT_SYSTEM_STORE_INFO.cbSize
        bool more_items = true;
        for (auto store_name : stores) {
            if (!more_items) break;
            m.write(block, store_name.data(), store_name.size() * 2);
            m.write<char16_t>(block + store_name.size() * 2, 0);
            const std::array<Va, 5> args{block, Va(dword(0) & 0xff0000), block + 64, 0, c.arg(2)};
            mutex.unlock();
            Va result;
            try { result = c.callback(c.arg(3), args); } catch (...) { mutex.lock(); vm.release(block); throw; }
            mutex.lock();
            more_items = Dword(result) != 0;
        }
        vm.release(block);
        return 1;
    }

    if (name == "CertGetStoreProperty") {
        // (store, id, data, size*): CERT_ACCESS_STATE_PROP_ID 14 is derived.
        auto& target = store(c.arg(0));
        const auto id = dword(1);
        if (id == prop_access_state) {
            const Dword state = target.provider == 10 ? 2 : 0; // CERT_ACCESS_STATE_SYSTEM_STORE_FLAG
            return deliver(c, View(reinterpret_cast<const std::uint8_t*>(&state), 4), c.arg(2), c.arg(3));
        }
        const auto it = target.properties.find(id);
        if (it == target.properties.end()) throw Failure{not_found};
        return deliver(c, it->second, c.arg(2), c.arg(3));
    }
    if (name == "CertSetStoreProperty") {
        // (store, id, flags, CRYPT_DATA_BLOB*)
        auto& target = store(c.arg(0));
        const auto id = dword(1);
        if (id == prop_access_state) throw Failure{invalid_arg};
        if (!c.arg(3)) target.properties.erase(id);
        else target.properties[id] = In{m, c.arg(3)}.blob(0);
        return 1;
    }

    if (name == "CertSaveStore") {
        // (store, encoding, save as, save to, parameter, flags)
        constexpr Dword as_store = 1, as_pkcs7 = 2, to_file = 1, to_memory = 2, to_filename_a = 3, to_filename_w = 4;
        const auto list = members(c.arg(0));
        Bytes data;
        if (dword(2) == as_store) {
            const Dword header[2]{0, serialized_magic};
            data.assign(reinterpret_cast<const std::uint8_t*>(header), reinterpret_cast<const std::uint8_t*>(header) + 8);
            for (auto item : list) {
                const auto element = serialize_element(context(item));
                data.insert(data.end(), element.begin(), element.end());
            }
            data.resize(data.size() + 12);
        } else if (dword(2) == as_pkcs7) {
            if (!(dword(1) & pkcs7_encoding)) throw Failure{invalid_arg};
            std::vector<Bytes> certificates;
            for (auto item : list) certificates.push_back(context(item).encoded);
            data = certificates_message(certificates);
        } else throw Failure{invalid_arg};
        switch (dword(3)) {
        case to_memory: {
            const auto blob = c.arg(4);
            const auto available = m.read<Dword>(blob);
            m.write<Dword>(blob, Dword(data.size()));
            const auto buffer = m.read<Va>(blob + 8);
            if (!buffer) return 1;
            if (available < data.size()) throw Failure{more_data};
            m.write(buffer, data.data(), data.size());
            return 1;
        }
        case to_filename_a: case to_filename_w:
            write_file(dword(3) == to_filename_w ? c.wide(c.arg(4)) : crypt::utf16(c.narrow(c.arg(4))), data);
            return 1;
        case to_file: throw Failure{not_impl}; // a guest file handle
        default: throw Failure{invalid_arg};
        }
    }

    if (name == "CertAddSerializedElementToStore") {
        // (store, element, length, disposition, flags, context types, type*, context*)
        const auto data = In{m, 0}.bytes(c.arg(1), dword(2));
        if (c.arg(0)) store(c.arg(0));
        if (!(dword(5) & 1)) throw Failure{not_found}; // only certificate contexts
        auto added = load_elements(c, c.arg(0), data, c.arg(0) ? dword(3) : 4, true);
        if (added.empty()) throw Failure{not_found};
        if (c.arg(6)) m.write<Dword>(c.arg(6), 1); // CERT_STORE_CERTIFICATE_CONTEXT
        if (c.arg(7)) m.write<Va>(c.arg(7), added[0]);
        else release(added[0]);
        return 1;
    }

    if (name == "CertGetValidUsages") {
        // (count, contexts, number*, OID strings, size*): -1 means all usages.
        if (!c.arg(2) || !c.arg(4)) throw Failure{invalid_arg};
        std::optional<std::vector<std::string>> result;
        for (Dword i = 0; i < dword(0); ++i) {
            const auto list = usages(context(m.read<Va>(c.arg(1) + 8 * Va(i))), 0);
            if (!list) continue;
            if (!result) result = *list;
            else std::erase_if(*result, [&](const std::string& oid) { return std::ranges::find(*list, oid) == list->end(); });
        }
        if (!result) {
            m.write<std::int32_t>(c.arg(2), -1);
            m.write<Dword>(c.arg(4), 0);
            return 1;
        }
        m.write<Dword>(c.arg(2), Dword(result->size()));
        Layout out(8 * result->size());
        for (std::size_t i = 0; i < result->size(); ++i) out.str(8 * i, (*result)[i]);
        return deliver(c, out, c.arg(3), c.arg(4));
    }
    if (name == "CertSetEnhancedKeyUsage") {
        // (context, CERT_ENHKEY_USAGE*)
        auto& item = context(c.arg(0));
        if (!c.arg(1)) { item.properties.erase(prop_enhkey_usage); return 1; }
        const In usage{m, c.arg(1)};
        std::vector<std::string> list;
        for (Dword i = 0; i < usage.u32(0); ++i) list.push_back(usage.text(m.read<Va>(usage.ptr(8) + 8 * Va(i))));
        item.properties[prop_enhkey_usage] = usage_encoding(list);
        return 1;
    }
    if (name == "CertAddEnhancedKeyUsageIdentifier" || name == "CertRemoveEnhancedKeyUsageIdentifier") {
        auto& item = context(c.arg(0));
        if (!c.arg(1)) throw Failure{invalid_arg};
        const auto oid = c.narrow(c.arg(1), 256);
        std::vector<std::string> list;
        if (auto it = item.properties.find(prop_enhkey_usage); it != item.properties.end()) list = usage_list(it->second);
        if (name == "CertAddEnhancedKeyUsageIdentifier") {
            if (std::ranges::find(list, oid) == list.end()) list.push_back(oid);
        } else {
            if (!item.properties.contains(prop_enhkey_usage)) return 1;
            std::erase(list, oid);
        }
        item.properties[prop_enhkey_usage] = usage_encoding(list);
        return 1;
    }

    if (name == "CertIsRDNAttrsInCertificateName") {
        // (encoding, flags, CERT_NAME_BLOB*, CERT_RDN*)
        constexpr Dword unicode = 1;
        if (!(dword(0) & x509_encoding)) throw Failure{invalid_arg};
        const auto parsed = parse_name(In{m, c.arg(2)}.blob(0));
        const In rdn{m, c.arg(3)};
        for (Dword i = 0; i < rdn.u32(0); ++i) {
            const In attribute{m, rdn.ptr(8) + 32 * Va(i)};
            const auto oid = attribute.string(0);
            const auto value = attribute.blob(16);
            bool found = false;
            for (const auto& set : parsed)
                for (const auto& item : set) {
                    if (item.oid != oid && !oid.empty()) continue;
                    if (dword(1) & unicode) {
                        const auto text = value_text(value_type(item.tag), item.value);
                        std::u16string wanted(value.size() / 2, u'\0');
                        std::memcpy(wanted.data(), value.data(), wanted.size() * 2);
                        while (!wanted.empty() && !wanted.back()) wanted.pop_back();
                        found = found || text == wanted;
                    } else found = found || item.value == value;
                }
            if (!found) throw Failure{no_match};
        }
        return 1;
    }

    if (name == "CertVerifySubjectCertificateContext") {
        // (subject, issuer, flags*): clears the checks that pass.
        constexpr Dword signature = 1, revocation = 2, time = 4, no_crl = 0x10000;
        if (!c.arg(2)) throw Failure{invalid_arg};
        auto flags = m.read<Dword>(c.arg(2));
        if (flags & ~(signature | revocation | time)) throw Failure{invalid_arg};
        const auto& subject = context(c.arg(0));
        if ((flags & (signature | revocation)) && !c.arg(1)) throw Failure{invalid_arg};
        if (flags & time) {
            const auto now = current_filetime();
            if (now >= subject.parsed.not_before && now <= subject.parsed.not_after) flags &= ~time;
        }
        if (flags & signature) {
            const auto& issuer = context(c.arg(1)).parsed;
            try { verify_signed_blob(subject.encoded, issuer.key_algorithm.oid, issuer.key); flags &= ~signature; }
            catch (const Failure&) {} catch (const der::Error&) {}
        }
        if (flags & revocation) flags |= no_crl;
        m.write<Dword>(c.arg(2), flags);
        return 1;
    }

    if (name == "CryptEnumOIDInfo") {
        // (group, flags, argument, callback(CRYPT_OID_INFO*, argument))
        if (!c.arg(3)) throw Failure{invalid_arg};
        for (const auto& info : oid_infos) {
            if (dword(0) && dword(0) != info.group) continue;
            const auto address = oid_info(c, info);
            const std::array<Va, 2> args{address, c.arg(2)};
            mutex.unlock();
            Va result;
            try { result = c.callback(c.arg(3), args); } catch (...) { mutex.lock(); throw; }
            mutex.lock();
            if (!Dword(result)) break;
        }
        return 1;
    }

    // OID function sets: functions installed by the process are found;
    // nothing is registered by DLL name.
    if (name == "CryptInitOIDFunctionSet") {
        if (!c.arg(0)) throw Failure{invalid_arg};
        auto& handle = function_sets[c.narrow(c.arg(0), 256)];
        if (!handle) handle = 0x1c20000 + function_sets.size();
        return handle;
    }
    auto function_key = [&](Va oid) {
        return oid <= 0xffff ? "#" + std::to_string(oid) : c.narrow(oid, 256);
    };
    auto known_set = [&](Va handle) {
        return std::ranges::any_of(function_sets, [&](const auto& entry) { return entry.second == handle; });
    };
    if (name == "CryptInstallOIDFunctionAddress") {
        // (module, encoding, function name, count, CRYPT_OID_FUNC_ENTRY*, flags)
        if (!c.arg(2)) throw Failure{invalid_arg};
        auto& handle = function_sets[c.narrow(c.arg(2), 256)];
        if (!handle) handle = 0x1c20000 + function_sets.size();
        for (Dword i = 0; i < dword(3); ++i) {
            const auto entry = c.arg(4) + 16 * Va(i);
            functions[{handle, function_key(m.read<Va>(entry))}] = m.read<Va>(entry + 8);
        }
        return 1;
    }
    if (name == "CryptGetOIDFunctionAddress") {
        // (set, encoding, OID, flags, function*, handle*)
        if (!known_set(c.arg(0))) throw Failure{invalid_arg};
        if (!c.arg(2)) throw Failure{invalid_arg};
        const auto it = functions.find({c.arg(0), function_key(c.arg(2))});
        if (it == functions.end()) throw Failure{2};
        if (c.arg(4)) m.write<Va>(c.arg(4), it->second);
        if (c.arg(5)) m.write<Va>(c.arg(5), c.arg(0));
        return 1;
    }
    if (name == "CryptGetDefaultOIDFunctionAddress") {
        if (!known_set(c.arg(0))) throw Failure{invalid_arg};
        throw Failure{2};
    }
    if (name == "CryptFreeOIDFunctionAddress") return 1;
    if (name == "CryptGetDefaultOIDDllList") {
        // (set, encoding, list, characters*): an empty MULTI_SZ.
        if (!known_set(c.arg(0)) || !c.arg(3)) throw Failure{invalid_arg};
        const auto available = m.read<Dword>(c.arg(3));
        m.write<Dword>(c.arg(3), 1);
        if (!c.arg(2)) return 1;
        if (available < 1) throw Failure{more_data};
        m.write<char16_t>(c.arg(2), 0);
        return 1;
    }
    if (name == "CryptRegisterOIDFunction" || name == "CryptUnregisterOIDFunction" ||
        name == "CryptRegisterDefaultOIDFunction" || name == "CryptUnregisterDefaultOIDFunction") {
        // The registrations would live in HKLM; nothing loads DLLs by them here.
        const bool by_default = name.find("Default") != Text::npos;
        if (!c.arg(1) || (!by_default && !c.arg(2))) throw Failure{invalid_arg};
        return 1;
    }
    if (name == "CryptRegisterOIDInfo" || name == "CryptUnregisterOIDInfo") {
        if (!c.arg(0)) throw Failure{invalid_arg};
        return 1;
    }

    // Subject interface packages: the PE and cabinet SIPs are recognised.
    if (name == "CryptSIPAddProvider" || name == "CryptSIPRemoveProvider") {
        if (!c.arg(0)) throw Failure{invalid_parameter};
        return 1;
    }
    if (name == "CryptSIPLoad") throw Failure{subject_form_unknown};
    if (name == "CryptSIPRetrieveSubjectGuid") {
        // (file name, handle, GUID*)
        if (!c.arg(0) || !c.arg(2)) throw Failure{invalid_parameter};
        const auto data = read_file(c.wide(c.arg(0)));
        static constexpr std::array<std::uint8_t, 16> pe{0xb8, 0xaa, 0x89, 0xc6, 0x78, 0x8e, 0xd0, 0x11,
                                                         0x8c, 0x47, 0x00, 0xc0, 0x4f, 0xc2, 0x95, 0xee};
        static constexpr std::array<std::uint8_t, 16> cabinet{0xba, 0xaa, 0x89, 0xc6, 0x78, 0x8e, 0xd0, 0x11,
                                                              0x8c, 0x47, 0x00, 0xc0, 0x4f, 0xc2, 0x95, 0xee};
        if (data.size() >= 2 && data[0] == 'M' && data[1] == 'Z') { m.write(c.arg(2), pe.data(), 16); return 1; }
        if (data.size() >= 4 && std::memcmp(data.data(), "MSCF", 4) == 0) { m.write(c.arg(2), cabinet.data(), 16); return 1; }
        m.write(c.arg(2), std::array<std::uint8_t, 16>{}.data(), 16);
        throw Failure{subject_form_unknown};
    }

    // No private keys exist in the guest.
    if (name == "CertCreateSelfSignCertificate" || name == "CryptAcquireCertificatePrivateKey" ||
        name == "CryptSignCertificate" || name == "CryptSignAndEncodeCertificate" || name == "CryptSignMessage")
        throw Failure{no_key_property};
    if (name == "PFXImportCertStore") throw Failure{bad_encode};
    if (name == "CryptEncryptMessage" || name == "CryptHashMessage" || name == "CryptVerifyMessageHash" ||
        name == "CryptVerifyDetachedMessageHash" || name == "CryptImportPublicKeyInfo" ||
        name == "CryptImportPublicKeyInfoEx" || name == "CryptImportPublicKeyInfoEx2" ||
        name == "CryptExportPublicKeyInfoEx")
        throw Failure{not_impl};

    if (name == "CryptVerifyMessageSignature" || name == "CryptVerifyDetachedMessageSignature") {
        // (para, signer index, blob, length, decoded, decoded length*, signer**)
        // (para, signer index, detached signature, length, count, data*, lengths*, signer**)
        const bool detached = name == "CryptVerifyDetachedMessageSignature";
        const Va signer_out = c.arg(detached ? 7 : 6);
        if (signer_out) m.write<Va>(signer_out, 0);
        if (!c.arg(0) || In{m, c.arg(0)}.u32(0) != 32) throw Failure{invalid_arg};
        Message msg;
        msg.input = In{m, 0}.bytes(c.arg(2), dword(3));
        decode_message(msg);
        if (msg.type != 2) throw Failure{invalid_msg_type};
        if (detached) {
            msg.content.clear();
            for (Dword i = 0; i < dword(4); ++i) {
                const auto part = In{m, 0}.bytes(m.read<Va>(c.arg(5) + 8 * Va(i)), m.read<Dword>(c.arg(6) + 4 * Va(i)));
                msg.content.insert(msg.content.end(), part.begin(), part.end());
            }
            msg.octets = true;
        }
        if (dword(1) >= msg.signers.size()) throw Failure{0x8009200eu}; // CRYPT_E_NO_SIGNER
        const auto& signer = msg.signers[dword(1)];
        const auto cert = signer_certificate(msg, signer, {});
        if (!cert) throw Failure{not_found};
        if (!verify_signer(msg, signer, *cert)) throw Failure{bad_signature};
        if (!detached && c.arg(5)) {
            const auto available = c.arg(4) ? m.read<Dword>(c.arg(5)) : 0;
            m.write<Dword>(c.arg(5), Dword(msg.content.size()));
            if (c.arg(4)) {
                if (available < msg.content.size()) throw Failure{more_data};
                m.write(c.arg(4), msg.content.data(), msg.content.size());
            }
        }
        if (signer_out) m.write<Va>(signer_out, make_context(c, *cert, 0));
        return 1;
    }

    if (name == "CryptMsgGetAndVerifySigner") {
        // (message, store count, stores, flags, signer**, index*)
        auto& msg = message(c.arg(0));
        constexpr Dword use_index = 4, trusted_only = 1;
        if (c.arg(4)) m.write<Va>(c.arg(4), 0);
        if (!msg.decoded || msg.type != 2) throw Failure{invalid_msg_type};
        std::vector<Va> extra;
        for (Dword i = 0; i < dword(1); ++i)
            for (auto item : members(m.read<Va>(c.arg(2) + 8 * Va(i)))) extra.push_back(item);
        Dword first = 0, last = Dword(msg.signers.size());
        if (dword(3) & use_index) {
            if (!c.arg(5)) throw Failure{invalid_arg};
            first = m.read<Dword>(c.arg(5));
            last = first + 1;
        }
        for (auto i = first; i < last && i < msg.signers.size(); ++i) {
            const auto cert = signer_certificate(msg, msg.signers[i],
                                                 extra);
            if (!cert) continue;
            if ((dword(3) & trusted_only) && std::ranges::find_if(extra, [&](Va item) {
                    return context(item).encoded == cert->encoded; }) == extra.end()) continue;
            if (!verify_signer(msg, msg.signers[i], *cert)) throw Failure{bad_signature};
            if (c.arg(4)) m.write<Va>(c.arg(4), make_context(c, *cert, 0));
            if (c.arg(5)) m.write<Dword>(c.arg(5), i);
            return 1;
        }
        throw Failure{0x8009200eu}; // CRYPT_E_NO_TRUSTED_SIGNER
    }

    // No revocation source (CRL distribution or OCSP fetch) exists:
    // revocation cannot be checked.

    if (name == "CertVerifyRevocation") {
        // (encoding, type, count, contexts, flags, para, CERT_REVOCATION_STATUS*)
        if (!dword(2)) return 1;
        if (const auto status = c.arg(6)) {
            m.write<Dword>(status + 4, 0);
            m.write<Dword>(status + 8, no_revocation_check);
            m.write<Dword>(status + 12, 0);
        }
        throw Failure{no_revocation_check};
    }
    if (name == "CertRegisterSystemStore" || name == "CertUnregisterSystemStore") return 1;
    return unhandled;
}

// CRL contexts and their store operations. Returns ~0 for other names.
Va CertStores::Impl::crl_api(Call& c, Text name) {
    auto& m = c.memory;
    auto dword = [&](unsigned i) { return Dword(c.arg(i)); };
    constexpr Dword revoked = 0x80092010u;
    if (name == "CertCreateCRLContext") {
        if (!(dword(0) & x509_encoding)) throw Failure{invalid_arg};
        if (!c.arg(1)) throw Failure{invalid_arg};
        return make_crl(c, parse_crl(In{m, 0}.bytes(c.arg(1), dword(2))), hidden_store());
    }
    if (name == "CertAddEncodedCRLToStore") {
        // (store, encoding, data, length, disposition, context*)
        if (!c.arg(0) || !(dword(1) & x509_encoding)) throw Failure{invalid_arg};
        store(c.arg(0));
        const auto added = add_crl(c, c.arg(0), parse_crl(In{m, 0}.bytes(c.arg(2), dword(3))), dword(4), nullptr);
        if (c.arg(5)) m.write<Va>(c.arg(5), added);
        else release_crl(added);
        return 1;
    }
    if (name == "CertAddCRLContextToStore") {
        // (store, context, disposition, context*)
        if (!c.arg(1)) throw Failure{invalid_arg};
        auto& source = crl_context(c.arg(1));
        Va added;
        if (!c.arg(0)) { ++source.references; added = c.arg(1); }
        else added = add_crl(c, c.arg(0), source.parsed, dword(2), &source);
        if (c.arg(3)) m.write<Va>(c.arg(3), added);
        else release_crl(added);
        return 1;
    }
    if (name == "CertDuplicateCRLContext") {
        if (!c.arg(0)) return 0;
        ++crl_context(c.arg(0)).references;
        return c.arg(0);
    }
    if (name == "CertFreeCRLContext") {
        if (c.arg(0)) release_crl(c.arg(0));
        return 1;
    }
    if (name == "CertDeleteCRLFromStore") {
        if (!c.arg(0)) throw Failure{invalid_arg};
        auto& item = crl_context(c.arg(0));
        if (stores.contains(item.store)) {
            auto& list = store(item.store).crls;
            if (std::ranges::find(list, c.arg(0)) != list.end()) {
                std::erase(list, c.arg(0));
                release_crl(c.arg(0));
            }
        }
        release_crl(c.arg(0));
        return 1;
    }
    if (name == "CertEnumCRLsInStore" || name == "CertFindCRLInStore" || name == "CertGetCRLFromStore") {
        // (store, previous) / (store, encoding, flags, type, para, previous)
        // / (store, issuer certificate, previous, flags*)
        const bool find = name == "CertFindCRLInStore", from = name == "CertGetCRLFromStore";
        const auto previous = c.arg(find ? 5 : from ? 2 : 1);
        if (!c.arg(0)) throw Failure{invalid_arg};
        const auto list = crl_members(c.arg(0));
        std::size_t start = 0;
        if (previous) {
            if (const auto at = std::ranges::find(list, previous); at != list.end()) start = std::size_t(at - list.begin()) + 1;
            else start = list.size();
            release_crl(previous);
        }
        std::function<bool(const CrlContext&)> wanted = [](const CrlContext&) { return true; };
        if (find) {
            const Dword type = dword(3);
            const Va para = c.arg(4);
            constexpr Dword any = 0, issued_by = 1, existing = 2, issued_for = 3;
            if (type == issued_by && para) {
                const auto subject = context(para).parsed.subject;
                wanted = [subject](const CrlContext& item) { return item.parsed.issuer == subject; };
            } else if (type == existing && para) {
                const auto issuer = crl_context(para).parsed.issuer;
                wanted = [issuer](const CrlContext& item) { return item.parsed.issuer == issuer; };
            } else if (type == issued_for) {
                if (!para) throw Failure{not_found};
                const auto issuer_cert = m.read<Va>(para + 8);
                if (!issuer_cert) throw Failure{not_found};
                const auto subject = context(issuer_cert).parsed.subject;
                wanted = [subject](const CrlContext& item) { return item.parsed.issuer == subject; };
            } else if (type != any && type != issued_by && type != existing) throw Failure{invalid_arg};
        } else if (from) {
            if (c.arg(3)) {
                auto flags = m.read<Dword>(c.arg(3));
                if (flags & ~Dword(1 | 4 | 0x10000 | 0x20000)) throw Failure{invalid_arg};
                // Signature and time checks are reported as passed.
                m.write<Dword>(c.arg(3), flags & ~Dword(1 | 4));
            }
            if (c.arg(1)) {
                const auto subject = context(c.arg(1)).parsed.subject;
                wanted = [subject](const CrlContext& item) { return item.parsed.issuer == subject; };
            }
        }
        for (std::size_t i = start; i < list.size(); ++i) {
            auto& item = crl_contexts.at(list[i]);
            if (!wanted(item)) continue;
            ++item.references;
            return list[i];
        }
        throw Failure{not_found};
    }
    if (name == "CertGetCRLContextProperty") {
        auto& item = crl_context(c.arg(0));
        const auto id = dword(1);
        if (const auto it = item.properties.find(id); it != item.properties.end()) return deliver(c, it->second, c.arg(2), c.arg(3));
        if (id == prop_sha1 || id == prop_md5) {
            const auto value = digest(id == prop_sha1 ? 0x8004 : 0x8003, item.parsed.encoded);
            item.properties[id] = value;
            return deliver(c, value, c.arg(2), c.arg(3));
        }
        throw Failure{not_found};
    }
    if (name == "CertSetCRLContextProperty") {
        auto& item = crl_context(c.arg(0));
        const auto id = dword(1);
        if (!id || id == prop_cert) throw Failure{invalid_arg};
        if (!c.arg(3)) { item.properties.erase(id); return 1; }
        item.properties[id] = id == prop_key_spec || id == prop_access_state ? In{m, 0}.bytes(c.arg(3), 4) : In{m, c.arg(3)}.blob(0);
        return 1;
    }
    if (name == "CertEnumCRLContextProperties") {
        auto& item = crl_context(c.arg(0));
        const auto it = item.properties.upper_bound(dword(1));
        return it == item.properties.end() ? 0 : it->first;
    }
    if (name == "CertFindCertificateInCRL") {
        // (certificate, CRL, flags, reserved, CRL_ENTRY**)
        if (!c.arg(0) || !c.arg(1) || !c.arg(4)) throw Failure{invalid_arg};
        const auto& cert = context(c.arg(0)).parsed;
        crl_context(c.arg(1));
        m.write<Va>(c.arg(4), 0);
        const auto info = m.read<Va>(c.arg(1) + 24);
        const auto count = m.read<Dword>(info + 64);
        const auto entries = m.read<Va>(info + 72);
        for (Dword i = 0; i < count; ++i)
            if (compare_integer(In{m, entries + 40 * Va(i)}.blob(0), cert.serial)) {
                m.write<Va>(c.arg(4), entries + 40 * Va(i));
                break;
            }
        return 1;
    }
    if (name == "CertIsValidCRLForCertificate") {
        // (certificate, CRL, flags, reserved): same issuer.
        const auto& cert = context(c.arg(0)).parsed;
        if (crl_context(c.arg(1)).parsed.issuer != cert.issuer) throw Failure{no_match};
        return 1;
    }
    if (name == "CertVerifyCRLRevocation") {
        // (encoding, CERT_INFO*, count, CRL_INFO**)
        const In cert{m, c.arg(1)};
        const auto serial = cert.blob(8);
        for (Dword i = 0; i < dword(2); ++i) {
            const auto info = m.read<Va>(c.arg(3) + 8 * Va(i));
            const auto count = m.read<Dword>(info + 64);
            const auto entries = m.read<Va>(info + 72);
            for (Dword k = 0; k < count; ++k)
                if (compare_integer(In{m, entries + 40 * Va(k)}.blob(0), serial)) throw Failure{revoked};
        }
        return 1;
    }
    return ~Va{};
}

CertStores::CertStores(VirtualMemory& vm, Files& files)
 : impl_(std::make_unique<Impl>(vm, files)) {}
CertStores::~CertStores() = default;

bool CertStores::supports(Text name) {
    return std::ranges::find(names, name) != names.end();
}

std::optional<Va> CertStores::dispatch(Text name, Call& c) {
    if (!supports(name)) return std::nullopt;
    // BOOL-returning services report failures through the last error.
    // Pointer and count results return 0 on failure.
    std::lock_guard lock(impl_->mutex);
    try {
        return impl_->dispatch(name, c);
    } catch (const Failure& f) {
        c.error(f.code);
    } catch (const der::Error& e) {
        c.error(e.code);
    } catch (const MemoryFault&) {
        c.error(998);
    } catch (const std::out_of_range&) {
        c.error(invalid_parameter);
    }
    return 0;
}

} // namespace transmute::win64
