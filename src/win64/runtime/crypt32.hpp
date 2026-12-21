#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/der.hpp"

#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// crypt32 internals shared by the structure codec (crypt32_codec.cpp) and
// the store, context and message objects (cert_store.cpp). Guest layouts are
// the documented x64 wincrypt structures.
namespace transmute::win64::crypt {

using der::Bytes;
using der::View;
using Dword = std::uint32_t;

constexpr Dword x509_encoding = 1, pkcs7_encoding = 0x10000;
constexpr Dword invalid_arg = 0x80070057u, out_of_memory = 0x8007000eu, not_found = 0x80092004u,
                exists = 0x80092005u, file_not_found = 0x80092003u /* CRYPT_E_FILE_ERROR */,
                no_match = 0x80092009u, invalid_msg_type = 0x80091004u, invalid_index = 0x80091008u,
                msg_error = 0x80091001u, not_char_string = 0x80092020u, bad_encode = der::bad_encode;
struct Failure { Dword code; };

// Guest structure reader. Blobs are {DWORD cbData; BYTE* pbData}.
struct In {
    const Memory& memory;
    Va base;
    Dword u32(std::size_t at) const { return memory.read<Dword>(base + at); }
    Va ptr(std::size_t at) const { return memory.read<Va>(base + at); }
    Bytes bytes(Va address, std::size_t count) const {
        Bytes data(count);
        if (count) memory.read(address, data.data(), count);
        return data;
    }
    Bytes blob(std::size_t at) const { return bytes(ptr(at + 8), u32(at)); }
    std::string text(Va address) const {
        std::string value;
        if (!address) return value;
        for (char ch; (ch = memory.read<char>(address + value.size())) != 0;) {
            value.push_back(ch);
            if (value.size() > 65536) throw Failure{invalid_arg};
        }
        return value;
    }
    std::u16string wide(Va address) const {
        std::u16string value;
        if (!address) return value;
        for (char16_t ch; (ch = memory.read<char16_t>(address + 2 * value.size())) != 0;) {
            value.push_back(ch);
            if (value.size() > 65536) throw Failure{invalid_arg};
        }
        return value;
    }
    std::string string(std::size_t at) const { return text(ptr(at)); }
    In at(Va address) const { return {memory, address}; }
};

// A decoded structure: the head at offset 0, then referenced data. Links
// are pointer fields resolved when the block's guest address is known.
class Layout {
    Bytes data_;
    std::vector<std::pair<std::size_t, std::size_t>> links_;
public:
    explicit Layout(std::size_t head = 0) : data_(head) {}
    std::size_t size() const { return data_.size(); }
    std::size_t take(std::size_t n, std::size_t align = 8) {
        const auto at = (data_.size() + align - 1) / align * align;
        data_.resize(at + n);
        return at;
    }
    void u32(std::size_t at, Dword v) { std::memcpy(data_.data() + at, &v, 4); }
    void u64(std::size_t at, std::uint64_t v) { std::memcpy(data_.data() + at, &v, 8); }
    void link(std::size_t at, std::size_t target) { links_.emplace_back(at, target); }
    std::size_t put(View v, std::size_t align = 1) {
        const auto at = take(v.size(), align);
        if (!v.empty()) std::memcpy(data_.data() + at, v.data(), v.size());
        return at;
    }
    void blob(std::size_t at, View v) {
        u32(at, Dword(v.size()));
        if (!v.empty()) link(at + 8, put(v));
    }
    void bits(std::size_t at, View v, Dword unused) { blob(at, v); u32(at + 16, unused); }
    void str(std::size_t at, std::string_view s) {
        const auto target = take(s.size() + 1, 1);
        std::memcpy(data_.data() + target, s.data(), s.size());
        link(at, target);
    }
    void wstr(std::size_t at, std::u16string_view s) {
        const auto target = take((s.size() + 1) * 2, 2);
        std::memcpy(data_.data() + target, s.data(), s.size() * 2);
        link(at, target);
    }
    // {DWORD count; T* items}: returns the offset of the first item.
    std::size_t array(std::size_t at_count, std::size_t at_items, std::size_t count, std::size_t item) {
        u32(at_count, Dword(count));
        if (!count) return 0;
        const auto target = take(count * item);
        link(at_items, target);
        return target;
    }
    Bytes resolve(Va base) const {
        auto out = data_;
        for (auto [at, target] : links_) {
            const Va address = base + target;
            std::memcpy(out.data() + at, &address, 8);
        }
        return out;
    }
};

struct Algorithm {
    std::string oid;
    Bytes parameters; // whole DER of the parameters, if present
};
struct Extension {
    std::string oid;
    bool critical{};
    Bytes value;
};
struct Certificate {
    Bytes encoded, to_be_signed;
    Dword version{};
    Bytes serial;           // little-endian, as CryptoAPI stores it
    Algorithm signature_algorithm, key_algorithm, outer_algorithm;
    Bytes issuer, subject;  // whole encoded Names
    std::uint64_t not_before{}, not_after{};
    Bytes key, issuer_id, subject_id, signature;
    Dword key_unused{}, issuer_id_unused{}, subject_id_unused{}, signature_unused{};
    std::vector<Extension> extensions;
    bool has_issuer_id{}, has_subject_id{}, is_signed{};
};
Certificate parse_certificate(View encoded); // throws der::Error

// CERT_INFO (208 bytes) at offset at of the layout.
void put_cert_info(Layout& out, std::size_t at, const Certificate& cert);

struct CrlEntry {
    Bytes serial; // little-endian
    std::uint64_t date{};
    std::vector<Extension> extensions;
};
struct Crl {
    Bytes encoded, to_be_signed;
    Dword version{};
    Algorithm signature_algorithm, outer_algorithm;
    Bytes issuer;
    std::uint64_t this_update{}, next_update{};
    std::vector<CrlEntry> entries;
    std::vector<Extension> extensions;
    bool is_signed{};
};
Crl parse_crl(View encoded); // a CertificateList or bare TBSCertList; throws der::Error
// CRL_INFO (96 bytes) at offset at of the layout.
void put_crl_info(Layout& out, std::size_t at, const Crl& crl);

struct Attribute {
    std::string oid;
    std::vector<Bytes> values; // whole DER of each value
};
struct Signer {
    Dword version{};
    Bytes issuer, serial;     // serial little-endian
    Bytes key_id;             // CMS SubjectKeyIdentifier form
    Algorithm hash, encryption;
    Bytes encrypted;
    std::vector<Attribute> authenticated, unauthenticated;
    Bytes authenticated_der; // the [0] SET for signature checks
};
Signer parse_signer(const der::Node& node);
// CMSG_SIGNER_INFO (136 bytes) or CMSG_CMS_SIGNER_INFO at offset at.
void put_signer(Layout& out, std::size_t at, const Signer& signer, bool cms);
void put_attributes(Layout& out, std::size_t at, const std::vector<Attribute>& attributes);

// One relative distinguished name attribute.
struct NameAttribute {
    std::string oid;
    std::uint8_t tag{};
    Bytes value; // content octets as encoded
};
using Name = std::vector<std::vector<NameAttribute>>;
Name parse_name(View encoded);
// CERT_RDN_* value type for a string tag; 1 (ENCODED_BLOB) otherwise.
Dword value_type(std::uint8_t tag);
// Displayable text of an attribute value of a given RDN value type.
std::u16string value_text(Dword type, View content);
std::u16string name_to_string(View encoded, Dword format);
const char* short_name(std::string_view oid);
std::string oid_for_short_name(std::u16string_view name);
// CertStrToName; on CRYPT_E_INVALID_X500_STRING error_at is the offending
// character.
Bytes string_to_name(std::u16string_view text, Dword flags, std::size_t& error_at);

// CryptEncodeObjectEx/CryptDecodeObjectEx on documented struct types.
// type is the X509_* constant or 0 with oid set.
Bytes encode_struct(const Memory& memory, Va type, const std::string& oid, Va info); // throws
Layout decode_struct(Va type, const std::string& oid, View encoded, Dword flags);   // throws

std::u16string utf16(std::string_view utf8);
std::string utf8(std::u16string_view text);

} // namespace transmute::win64::crypt
