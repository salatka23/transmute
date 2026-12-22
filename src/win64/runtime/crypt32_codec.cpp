#include "win64/runtime/crypt32.hpp"

#include <algorithm>
#include <array>

// X.509 (RFC 5280), PKCS #7 (RFC 2315) and CMS (RFC 5652) structures as
// the wincrypt struct types of CryptEncodeObjectEx and CryptDecodeObjectEx.
namespace transmute::win64::crypt {
namespace {

using der::Node;
using der::Cursor;

// X509_* and PKCS_* struct type constants.
enum Struct : Va {
    cert = 1, cert_to_be_signed = 2, crl_to_be_signed = 3, extensions = 5, name_value = 6, name = 7, public_key_info = 8,
    alternate_name = 12, basic_constraints2 = 15, key_usage = 14, utc_time = 17, rsa_public_key = 19,
    unicode_name = 20, attribute = 22, unicode_name_value = 24, octet_string = 25, bits = 26, integer = 27,
    multi_byte_integer = 28, enumerated = 29, choice_of_time = 30, authority_key_id2 = 31,
    content_info = 33, sequence_of_any = 34, enhanced_key_usage = 36, multi_byte_uint = 38,
    attributes = 48, ocsp_signed_request = 65, ocsp_request = 66,
    ocsp_response = 67, ocsp_basic_signed_response = 68, ocsp_basic_response = 69, object_identifier = 73, algorithm_identifier = 74, signer_info = 500,
    cms_signer_info = 501,
};

// Struct types selected by OID strings.
Va struct_for_oid(const std::string& oid) {
    static const std::pair<const char*, Va> table[]{
        {"2.5.29.19", basic_constraints2}, {"2.5.29.15", key_usage}, {"2.5.29.37", enhanced_key_usage},
        {"2.5.29.17", alternate_name}, {"2.5.29.18", alternate_name}, {"2.5.29.7", alternate_name},
        {"2.5.29.8", alternate_name}, {"2.5.29.14", octet_string}, {"2.5.29.35", authority_key_id2},
        {"2.5.29.20", multi_byte_uint}, {"1.2.840.113549.1.9.5", choice_of_time},
        {"1.2.840.113549.1.9.3", object_identifier}, {"1.2.840.113549.1.9.4", octet_string},
        {"1.2.840.113549.1.9.6", signer_info},
    };
    for (auto [key, value] : table) if (oid == key) return value;
    return 0;
}

Bytes sequence(std::initializer_list<View> parts) { return der::tlv(der::sequence, der::join(parts)); }
Bytes sequence(const std::vector<Bytes>& parts) { return der::tlv(der::sequence, der::join(parts)); }
Bytes set_of(std::vector<Bytes> parts) {
    std::sort(parts.begin(), parts.end()); // DER orders SET OF by encoding
    return der::tlv(der::set, der::join(parts));
}
Bytes oid(std::string_view dotted) { return der::tlv(der::oid, der::oid_content(dotted)); }
Bytes octets(View v) { return der::tlv(der::octet_string, v); }
Bytes bit_string(View v, Dword unused) {
    if (unused > 7 || (v.empty() && unused)) throw der::Error{der::bad_encode};
    Bytes content{std::uint8_t(unused)};
    content.insert(content.end(), v.begin(), v.end());
    if (!v.empty()) content.back() &= std::uint8_t(0xff << unused);
    return der::tlv(der::bit_string, content);
}

Algorithm read_algorithm(const Node& node) {
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    Cursor items(node);
    Algorithm result{der::oid_string(items.next(der::oid).content), {}};
    if (auto parameters = items.peek()) {
        result.parameters.assign(parameters->whole.begin(), parameters->whole.end());
        items.next();
    }
    return result;
}

Bytes encode_algorithm(const In& in, std::size_t at) {
    const auto name = in.string(at); // may be absent, which encodes as an empty identifier
    auto parameters = in.blob(at + 8);
    return sequence({oid(name), parameters});
}

void put_algorithm(Layout& out, std::size_t at, const Algorithm& algorithm) {
    out.str(at, algorithm.oid);
    out.blob(at + 8, algorithm.parameters);
}

std::pair<Bytes, Dword> read_bits(const Node& node) {
    if (node.tag != der::bit_string && (node.tag & 0x1f) != der::bit_string) throw der::Error{der::bad_tag};
    if (node.content.empty()) throw der::Error{der::corrupt};
    const Dword unused = node.content[0];
    if (unused > 7 || (node.content.size() == 1 && unused)) throw der::Error{der::corrupt};
    return {Bytes(node.content.begin() + 1, node.content.end()), unused};
}

// String value conversions between DER content and CryptoAPI values.
std::u16string from_utf8(View v) { return utf16(std::string(v.begin(), v.end())); }
std::u16string from_bmp(View v) {
    std::u16string text;
    for (std::size_t i = 0; i + 1 < v.size(); i += 2) text.push_back(char16_t(v[i] << 8 | v[i + 1]));
    return text;
}
std::u16string from_universal(View v) {
    std::u16string text;
    for (std::size_t i = 0; i + 3 < v.size(); i += 4) {
        const char32_t ch = char32_t(v[i]) << 24 | char32_t(v[i + 1]) << 16 | char32_t(v[i + 2]) << 8 | v[i + 3];
        if (ch < 0x10000) text.push_back(char16_t(ch));
        else { text.push_back(char16_t(0xd800 + ((ch - 0x10000) >> 10))); text.push_back(char16_t(0xdc00 + (ch & 0x3ff))); }
    }
    return text;
}
std::u16string from_bytes(View v) { return std::u16string(v.begin(), v.end()); }

bool printable(char16_t ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
           std::u16string_view(u" '()+,-./:=?").find(ch) != std::u16string_view::npos;
}

constexpr Dword rdn_any = 0, rdn_encoded = 1, rdn_octet = 2, rdn_numeric = 3, rdn_printable = 4,
                rdn_teletex = 5, rdn_videotex = 6, rdn_ia5 = 7, rdn_graphic = 8, rdn_visible = 9,
                rdn_general = 10, rdn_universal = 11, rdn_bmp = 12, rdn_utf8 = 13;
constexpr Dword type_mask = 0xff;

std::uint8_t tag_for(Dword type) {
    switch (type & type_mask) {
    case rdn_octet: return der::octet_string;
    case rdn_numeric: return der::numeric_string;
    case rdn_printable: return der::printable_string;
    case rdn_teletex: return der::t61_string;
    case rdn_videotex: return der::videotex_string;
    case rdn_ia5: return der::ia5_string;
    case rdn_graphic: return der::graphic_string;
    case rdn_visible: return der::visible_string;
    case rdn_general: return der::general_string;
    case rdn_universal: return der::universal_string;
    case rdn_bmp: return der::bmp_string;
    case rdn_utf8: return der::utf8_string;
    default: return 0;
    }
}

// The guest Value of a name attribute in X509_NAME form: 8-bit strings as
// encoded, BMP and UTF-8 as WCHARs, universal strings as 32-bit units.
Bytes value_bytes(Dword type, View content) {
    std::u16string text;
    switch (type) {
    case rdn_bmp: text = from_bmp(content); break;
    case rdn_utf8: text = from_utf8(content); break;
    case rdn_universal: {
        Bytes out;
        for (std::size_t i = 0; i + 3 < content.size(); i += 4)
            for (int b = 3; b >= 0; --b) out.push_back(content[i + b]);
        return out;
    }
    default: return Bytes(content.begin(), content.end());
    }
    Bytes out(text.size() * 2);
    std::memcpy(out.data(), text.data(), out.size());
    return out;
}

// Encodes the guest value of a CERT_NAME_VALUE-like record. Unicode forms
// hold a null-terminated WCHAR string; the plain form holds raw bytes.
Bytes encode_value(const In& in, std::size_t at_type, std::size_t at_value, bool unicode) {
    auto type = in.u32(at_type) & type_mask;
    auto raw = in.blob(at_value);
    if (type == rdn_encoded) {
        if (unicode) throw der::Error{der::bad_encode};
        return raw;
    }
    std::u16string text;
    if (unicode || type == rdn_bmp || type == rdn_utf8) {
        if (unicode) {
            const auto address = in.ptr(at_value + 8);
            const auto count = in.u32(at_value);
            text = count ? std::u16string(count / 2, u'\0') : in.wide(address);
            if (count && address) in.memory.read(address, text.data(), text.size() * 2);
            while (!text.empty() && text.back() == 0) text.pop_back();
        } else {
            text.resize(raw.size() / 2);
            std::memcpy(text.data(), raw.data(), text.size() * 2);
        }
    }
    if (type == rdn_any) {
        if (!unicode) throw Failure{not_char_string};
        type = std::all_of(text.begin(), text.end(), printable) ? rdn_printable : rdn_bmp;
    }
    const auto tag = tag_for(type);
    if (!tag) throw Failure{not_char_string};
    Bytes content;
    if (type == rdn_bmp) {
        for (auto ch : text) { content.push_back(std::uint8_t(ch >> 8)); content.push_back(std::uint8_t(ch)); }
    } else if (type == rdn_utf8) {
        const auto narrow = utf8(text);
        content.assign(narrow.begin(), narrow.end());
    } else if (type == rdn_universal) {
        if (unicode) for (auto ch : text) content.insert(content.end(), {0, 0, std::uint8_t(ch >> 8), std::uint8_t(ch)});
        else for (std::size_t i = 0; i + 3 < raw.size(); i += 4)
            content.insert(content.end(), {raw[i + 3], raw[i + 2], raw[i + 1], raw[i]});
    } else if (unicode) {
        for (auto ch : text) {
            if (ch > 0xff) throw Failure{not_char_string};
            if (type == rdn_printable && !printable(ch)) throw Failure{0x80092021u}; // CRYPT_E_INVALID_PRINTABLE_STRING
            if (type == rdn_numeric && !(ch == ' ' || (ch >= '0' && ch <= '9'))) throw Failure{0x80092020u};
            if (type == rdn_ia5 && ch > 0x7f) throw Failure{0x80092022u}; // CRYPT_E_INVALID_IA5_STRING
            content.push_back(std::uint8_t(ch));
        }
    } else content = raw;
    return der::tlv(tag, content);
}

// The value fields of a decoded name attribute: dwValueType at at_type and
// the CERT_RDN_VALUE_BLOB at at_value.
void put_value(Layout& out, std::size_t at_type, std::size_t at_value, const Node& node, bool unicode) {
    const auto type = value_type(node.tag);
    out.u32(at_type, type);
    if (type == rdn_encoded) {
        out.blob(at_value, node.whole);
        return;
    }
    if (!unicode || type == rdn_octet) {
        out.blob(at_value, value_bytes(type, node.content));
        return;
    }
    const auto text = value_text(type, node.content);
    out.u32(at_value, Dword(text.size() * 2));
    out.wstr(at_value + 8, text);
}

Bytes encode_name(const In& in, bool unicode) {
    std::vector<Bytes> rdns;
    const auto count = in.u32(0);
    const auto items = in.at(in.ptr(8));
    for (Dword i = 0; i < count; ++i) {
        const auto rdn = items.at(items.base + 16 * i);
        std::vector<Bytes> attributes;
        const auto attribute_count = rdn.u32(0);
        const auto attribute_items = rdn.at(rdn.ptr(8));
        for (Dword j = 0; j < attribute_count; ++j) {
            const auto item = attribute_items.at(attribute_items.base + 32 * j);
            const auto id = item.string(0);
            if (id.empty()) throw der::Error{der::bad_encode};
            attributes.push_back(sequence({oid(id), encode_value(item, 8, 16, unicode)}));
        }
        rdns.push_back(set_of(std::move(attributes)));
    }
    return sequence(rdns);
}

Layout decode_name(View encoded, bool unicode) {
    const auto node = der::read(encoded);
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    const auto rdns = der::children(node);
    Layout out(16);
    const auto first = out.array(0, 8, rdns.size(), 16);
    for (std::size_t i = 0; i < rdns.size(); ++i) {
        if (rdns[i].tag != der::set) throw der::Error{der::bad_tag};
        const auto attributes = der::children(rdns[i]);
        const auto items = out.array(first + 16 * i, first + 16 * i + 8, attributes.size(), 32);
        for (std::size_t j = 0; j < attributes.size(); ++j) {
            if (attributes[j].tag != der::sequence) throw der::Error{der::bad_tag};
            Cursor fields(attributes[j]);
            const auto at = items + 32 * j;
            out.str(at, der::oid_string(fields.next(der::oid).content));
            put_value(out, at + 8, at + 16, fields.next(), unicode);
        }
    }
    return out;
}

// CERT_ALT_NAME_ENTRY choices 1-9 map to context tags [0]-[8].
Bytes encode_alt_entry(const In& entry) {
    const auto choice = entry.u32(0);
    auto text = [&] { return utf8(entry.wide(entry.ptr(8))); };
    switch (choice) {
    case 2: case 3: case 7: { // RFC822, DNS, URL: IA5String
        const auto value = text();
        for (unsigned char ch : value) if (ch > 0x7f) throw Failure{0x80092022u};
        return der::tlv(std::uint8_t(der::context | (choice - 1)), View(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
    }
    case 5: // directory name: [4] EXPLICIT Name
        return der::tlv(der::context | der::constructed | 4, entry.blob(8));
    case 8: return der::tlv(der::context | 7, entry.blob(8)); // IP address
    case 9: return der::tlv(der::context | 8, der::oid_content(entry.string(8)));
    case 1: { // other name: [0] { type-id OID, [0] EXPLICIT value }
        const auto other = entry.at(entry.ptr(8));
        return der::tlv(der::context | der::constructed, der::join({oid(other.string(0)),
            der::tlv(der::context | der::constructed, other.blob(8))}));
    }
    default: throw der::Error{der::bad_encode};
    }
}

Bytes encode_alt_names(const In& in) {
    std::vector<Bytes> entries;
    const auto items = in.at(in.ptr(8));
    for (Dword i = 0; i < in.u32(0); ++i) entries.push_back(encode_alt_entry(items.at(items.base + 24 * i)));
    return sequence(entries);
}

void put_alt_names(Layout& out, std::size_t at, View content) {
    const auto entries = der::children(content);
    const auto items = out.array(at, at + 8, entries.size(), 24);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        const auto item = items + 24 * i;
        if (!(entry.tag & der::context)) throw der::Error{der::bad_tag};
        const Dword choice = (entry.tag & 0x1f) + 1;
        out.u32(item, choice);
        switch (choice) {
        case 2: case 3: case 7: out.wstr(item + 8, from_bytes(entry.content)); break;
        case 5: out.blob(item + 8, entry.content); break;
        case 8: out.blob(item + 8, entry.content); break;
        case 9: out.str(item + 8, der::oid_string(entry.content)); break;
        case 1: {
            Cursor fields(entry);
            const auto type = der::oid_string(fields.next(der::oid).content);
            const auto& value = fields.next(der::context | der::constructed);
            const auto other = out.take(24);
            out.link(item + 8, other);
            out.str(other, type);
            out.blob(other + 8, value.content);
            break;
        }
        default: out.blob(item + 8, entry.content); break;
        }
    }
}

Bytes encode_extensions(const In& in) {
    std::vector<Bytes> items;
    const auto list = in.at(in.ptr(8));
    for (Dword i = 0; i < in.u32(0); ++i) {
        const auto item = list.at(list.base + 32 * i);
        const auto id = item.string(0);
        Bytes body = oid(id);
        if (item.u32(8)) { const Bytes yes{0x01, 0x01, 0xff}; body.insert(body.end(), yes.begin(), yes.end()); }
        const auto value = octets(item.blob(16));
        body.insert(body.end(), value.begin(), value.end());
        items.push_back(der::tlv(der::sequence, body));
    }
    return sequence(items);
}

std::vector<Extension> read_extensions(const Node& node) {
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    std::vector<Extension> result;
    for (const auto& item : der::children(node)) {
        if (item.tag != der::sequence) throw der::Error{der::bad_tag};
        Cursor fields(item);
        Extension extension{der::oid_string(fields.next(der::oid).content), false, {}};
        if (auto critical = fields.optional(der::boolean))
            extension.critical = !critical->content.empty() && critical->content[0];
        const auto& value = fields.next(der::octet_string);
        extension.value.assign(value.content.begin(), value.content.end());
        result.push_back(std::move(extension));
    }
    return result;
}

void put_extensions(Layout& out, std::size_t at, const std::vector<Extension>& list) {
    const auto items = out.array(at, at + 8, list.size(), 32);
    for (std::size_t i = 0; i < list.size(); ++i) {
        out.str(items + 32 * i, list[i].oid);
        out.u32(items + 32 * i + 8, list[i].critical);
        out.blob(items + 32 * i + 16, list[i].value);
    }
}

std::vector<Attribute> read_attributes(View content) {
    std::vector<Attribute> result;
    for (const auto& item : der::children(content)) {
        if (item.tag != der::sequence) throw der::Error{der::bad_tag};
        Cursor fields(item);
        Attribute attribute{der::oid_string(fields.next(der::oid).content), {}};
        const auto& values = fields.next(der::set);
        for (const auto& value : der::children(values)) attribute.values.emplace_back(value.whole.begin(), value.whole.end());
        result.push_back(std::move(attribute));
    }
    return result;
}

void put_attribute(Layout& out, std::size_t at, const Attribute& attribute) {
    out.str(at, attribute.oid);
    const auto values = out.array(at + 8, at + 16, attribute.values.size(), 16);
    for (std::size_t i = 0; i < attribute.values.size(); ++i) out.blob(values + 16 * i, attribute.values[i]);
}

Bytes encode_attribute(const In& item) {
    std::vector<Bytes> values;
    const auto list = item.at(item.ptr(16));
    for (Dword i = 0; i < item.u32(8); ++i) values.push_back(list.blob(16 * i));
    return sequence({oid(item.string(0)), set_of(std::move(values))});
}

Bytes encode_cert_info(const In& in) {
    std::vector<Bytes> fields;
    const auto version = in.u32(0);
    if (version) fields.push_back(der::tlv(der::context | der::constructed, der::encode_integer(version)));
    auto serial = in.blob(8);
    fields.push_back(der::tlv(der::integer, serial.empty() ? Bytes{} : der::integer_content(serial, false)));
    fields.push_back(encode_algorithm(in, 24));
    fields.push_back(in.blob(48));
    fields.push_back(sequence({der::time(in.memory.read<std::uint64_t>(in.base + 64)),
                               der::time(in.memory.read<std::uint64_t>(in.base + 72))}));
    fields.push_back(in.blob(80));
    fields.push_back(sequence({encode_algorithm(in, 96), bit_string(in.blob(120), in.u32(136))}));
    if (in.u32(144)) {
        auto id = bit_string(in.blob(144), in.u32(160));
        id[0] = der::context | 1;
        fields.push_back(id);
    }
    if (in.u32(168)) {
        auto id = bit_string(in.blob(168), in.u32(184));
        id[0] = der::context | 2;
        fields.push_back(id);
    }
    if (in.u32(192)) {
        const In extensions{in.memory, in.base + 192};
        fields.push_back(der::tlv(der::context | der::constructed | 3, encode_extensions(extensions)));
    }
    return sequence(fields);
}

Bytes encode_rsa_key(const In& in, Dword size) {
    // BLOBHEADER, RSAPUBKEY {magic, bitlen, pubexp}, little-endian modulus.
    if (size < 20 || in.memory.read<std::uint8_t>(in.base) != 6 || in.u32(8) != 0x31415352u)
        throw Failure{invalid_arg};
    const auto bits = in.u32(12), exponent = in.u32(16);
    const auto modulus = in.bytes(in.base + 20, bits / 8);
    Bytes exponent_little{std::uint8_t(exponent), std::uint8_t(exponent >> 8), std::uint8_t(exponent >> 16),
                          std::uint8_t(exponent >> 24)};
    return sequence({der::tlv(der::integer, der::integer_content(modulus, true)),
                     der::tlv(der::integer, der::integer_content(exponent_little, true))});
}

Layout decode_rsa_key(const Node& node) {
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    Cursor fields(node);
    auto modulus = fields.next(der::integer).content;
    auto exponent = fields.next(der::integer).content;
    while (modulus.size() > 1 && !modulus[0]) modulus = modulus.subspan(1);
    while (exponent.size() > 1 && !exponent[0]) exponent = exponent.subspan(1);
    if (exponent.size() > 4) throw der::Error{der::too_large};
    Dword e = 0;
    for (auto byte : exponent) e = e << 8 | byte;
    // PUBLICKEYBLOB, CUR_BLOB_VERSION, CALG_RSA_KEYX; RSAPUBKEY; modulus.
    Bytes data{6, 2, 0, 0, 0x00, 0xa4, 0, 0};
    data.resize(20 + modulus.size());
    const Dword magic = 0x31415352u, bitlen = Dword(modulus.size() * 8);
    std::memcpy(data.data() + 8, &magic, 4);
    std::memcpy(data.data() + 12, &bitlen, 4);
    std::memcpy(data.data() + 16, &e, 4);
    std::reverse_copy(modulus.begin(), modulus.end(), data.begin() + 20);
    Layout blob(0);
    blob.put(data);
    return blob;
}

// Little-endian INTEGER content for CryptoAPI blobs.
Bytes integer_blob(const Node& node, bool is_unsigned) {
    if (node.tag != der::integer) throw der::Error{der::bad_tag};
    if (node.content.empty()) throw der::Error{der::corrupt};
    auto content = node.content;
    if (is_unsigned) while (content.size() > 1 && !content[0]) content = content.subspan(1);
    return der::integer_little(content);
}

} // namespace

std::u16string utf16(std::string_view text) {
    std::u16string out;
    for (std::size_t i = 0; i < text.size();) {
        const auto c = std::uint8_t(text[i]);
        char32_t ch;
        std::size_t n;
        if (c < 0x80) { ch = c; n = 1; }
        else if ((c & 0xe0) == 0xc0) { ch = c & 0x1f; n = 2; }
        else if ((c & 0xf0) == 0xe0) { ch = c & 0x0f; n = 3; }
        else if ((c & 0xf8) == 0xf0) { ch = c & 0x07; n = 4; }
        else { out.push_back(0xfffd); ++i; continue; }
        if (i + n > text.size()) { out.push_back(0xfffd); break; }
        for (std::size_t k = 1; k < n; ++k) ch = ch << 6 | (std::uint8_t(text[i + k]) & 0x3f);
        i += n;
        if (ch >= 0x10000) { out.push_back(char16_t(0xd800 + ((ch - 0x10000) >> 10))); out.push_back(char16_t(0xdc00 + (ch & 0x3ff))); }
        else out.push_back(char16_t(ch));
    }
    return out;
}

std::string utf8(std::u16string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char32_t ch = text[i];
        if (ch >= 0xd800 && ch < 0xdc00 && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
            ch = 0x10000 + ((ch - 0xd800) << 10) + (text[++i] - 0xdc00);
        if (ch < 0x80) out.push_back(char(ch));
        else if (ch < 0x800) { out.push_back(char(0xc0 | ch >> 6)); out.push_back(char(0x80 | (ch & 0x3f))); }
        else if (ch < 0x10000) { out.push_back(char(0xe0 | ch >> 12)); out.push_back(char(0x80 | (ch >> 6 & 0x3f))); out.push_back(char(0x80 | (ch & 0x3f))); }
        else { out.push_back(char(0xf0 | ch >> 18)); out.push_back(char(0x80 | (ch >> 12 & 0x3f))); out.push_back(char(0x80 | (ch >> 6 & 0x3f))); out.push_back(char(0x80 | (ch & 0x3f))); }
    }
    return out;
}

Dword value_type(std::uint8_t tag) {
    switch (tag) {
    case der::octet_string: return rdn_octet;
    case der::numeric_string: return rdn_numeric;
    case der::printable_string: return rdn_printable;
    case der::t61_string: return rdn_teletex;
    case der::videotex_string: return rdn_videotex;
    case der::ia5_string: return rdn_ia5;
    case der::graphic_string: return rdn_graphic;
    case der::visible_string: return rdn_visible;
    case der::general_string: return rdn_general;
    case der::universal_string: return rdn_universal;
    case der::bmp_string: return rdn_bmp;
    case der::utf8_string: return rdn_utf8;
    default: return rdn_encoded;
    }
}

std::u16string value_text(Dword type, View content) {
    switch (type) {
    case rdn_bmp: return from_bmp(content);
    case rdn_utf8: return from_utf8(content);
    case rdn_universal: return from_universal(content);
    default: return from_bytes(content);
    }
}

Certificate parse_certificate(View encoded) {
    const auto outer = der::read(encoded);
    if (outer.tag != der::sequence) throw der::Error{der::bad_tag};
    Certificate result;
    result.encoded.assign(outer.whole.begin(), outer.whole.end());
    // A signed certificate starts with the TBSCertificate SEQUENCE. CryptoAPI
    // also accepts a bare TBSCertificate, which starts with [0] or INTEGER.
    Cursor top(outer);
    const auto* first = top.peek();
    const bool is_signed = first && first->tag == der::sequence;
    const auto& tbs = is_signed ? top.next(der::sequence) : outer;
    if (is_signed) {
        result.outer_algorithm = read_algorithm(top.next());
        std::tie(result.signature, result.signature_unused) = read_bits(top.next(der::bit_string));
        result.is_signed = true;
    }
    result.to_be_signed.assign(tbs.whole.begin(), tbs.whole.end());
    Cursor fields(tbs);
    if (auto version = fields.optional(der::context | der::constructed)) {
        const auto inner = der::read(version->content);
        if (inner.tag != der::integer) throw der::Error{der::bad_tag};
        result.version = Dword(der::small_integer(inner.content));
    }
    result.serial = integer_blob(fields.next(), false);
    result.signature_algorithm = read_algorithm(fields.next());
    const auto& issuer = fields.next(der::sequence);
    result.issuer.assign(issuer.whole.begin(), issuer.whole.end());
    Cursor validity(fields.next(der::sequence));
    result.not_before = der::filetime(validity.next());
    result.not_after = der::filetime(validity.next());
    const auto& subject = fields.next(der::sequence);
    result.subject.assign(subject.whole.begin(), subject.whole.end());
    Cursor key(fields.next(der::sequence));
    result.key_algorithm = read_algorithm(key.next());
    std::tie(result.key, result.key_unused) = read_bits(key.next(der::bit_string));
    if (auto id = fields.optional(der::context | 1)) {
        std::tie(result.issuer_id, result.issuer_id_unused) = read_bits(*id);
        result.has_issuer_id = true;
    }
    if (auto id = fields.optional(der::context | 2)) {
        std::tie(result.subject_id, result.subject_id_unused) = read_bits(*id);
        result.has_subject_id = true;
    }
    if (auto list = fields.optional(der::context | der::constructed | 3))
        result.extensions = read_extensions(der::read(list->content));
    return result;
}

// RFC 5280 section 5.1 CertificateList, or a bare TBSCertList.
Crl parse_crl(View encoded) {
    const auto outer = der::read(encoded);
    if (outer.tag != der::sequence) throw der::Error{der::bad_tag};
    Crl result;
    result.encoded.assign(outer.whole.begin(), outer.whole.end());
    // A bare TBSCertList may also start with a SEQUENCE (the signature
    // algorithm when the version is omitted): a signed list is exactly
    // { SEQUENCE, SEQUENCE, BIT STRING }.
    const auto parts = der::children(outer);
    const bool is_signed = parts.size() == 3 && parts[0].tag == der::sequence && parts[1].tag == der::sequence &&
                           parts[2].tag == der::bit_string;
    Cursor top(outer);
    const auto& tbs = is_signed ? top.next(der::sequence) : outer;
    if (is_signed) {
        result.outer_algorithm = read_algorithm(top.next());
        top.next(der::bit_string);
        result.is_signed = true;
    }
    result.to_be_signed.assign(tbs.whole.begin(), tbs.whole.end());
    Cursor fields(tbs);
    if (auto version = fields.optional(der::integer)) result.version = Dword(der::small_integer(version->content));
    result.signature_algorithm = read_algorithm(fields.next());
    const auto& issuer = fields.next(der::sequence);
    result.issuer.assign(issuer.whole.begin(), issuer.whole.end());
    result.this_update = der::filetime(fields.next());
    if (const auto* next = fields.peek(); next && (next->tag == der::utc_time || next->tag == der::generalized_time))
        result.next_update = der::filetime(fields.next());
    if (auto list = fields.optional(der::sequence)) {
        for (const auto& item : der::children(*list)) {
            Cursor entry(item);
            CrlEntry value;
            value.serial = integer_blob(entry.next(der::integer), false);
            value.date = der::filetime(entry.next());
            if (auto extensions = entry.optional(der::sequence)) value.extensions = read_extensions(*extensions);
            result.entries.push_back(std::move(value));
        }
    }
    if (auto list = fields.optional(der::context | der::constructed))
        result.extensions = read_extensions(der::read(list->content));
    return result;
}

void put_crl_info(Layout& out, std::size_t at, const Crl& crl) {
    out.u32(at, crl.version);
    put_algorithm(out, at + 8, crl.signature_algorithm);
    out.blob(at + 32, crl.issuer);
    out.u64(at + 48, crl.this_update);
    out.u64(at + 56, crl.next_update);
    const auto entries = out.array(at + 64, at + 72, crl.entries.size(), 40);
    for (std::size_t i = 0; i < crl.entries.size(); ++i) {
        const auto item = entries + 40 * i;
        out.blob(item, crl.entries[i].serial);
        out.u64(item + 16, crl.entries[i].date);
        put_extensions(out, item + 24, crl.entries[i].extensions);
    }
    put_extensions(out, at + 80, crl.extensions);
}

void put_cert_info(Layout& out, std::size_t at, const Certificate& cert) {
    out.u32(at, cert.version);
    out.blob(at + 8, cert.serial);
    put_algorithm(out, at + 24, cert.signature_algorithm);
    out.blob(at + 48, cert.issuer);
    out.u64(at + 64, cert.not_before);
    out.u64(at + 72, cert.not_after);
    out.blob(at + 80, cert.subject);
    put_algorithm(out, at + 96, cert.key_algorithm);
    out.bits(at + 120, cert.key, cert.key_unused);
    if (cert.has_issuer_id) out.bits(at + 144, cert.issuer_id, cert.issuer_id_unused);
    if (cert.has_subject_id) out.bits(at + 168, cert.subject_id, cert.subject_id_unused);
    put_extensions(out, at + 192, cert.extensions);
}

Signer parse_signer(const Node& node) {
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    Cursor fields(node);
    Signer signer;
    signer.version = Dword(der::small_integer(fields.next(der::integer).content));
    const auto& id = fields.next();
    if (id.tag == der::sequence) {
        Cursor parts(id);
        const auto& issuer = parts.next(der::sequence);
        signer.issuer.assign(issuer.whole.begin(), issuer.whole.end());
        signer.serial = integer_blob(parts.next(), false);
    } else if (id.tag == der::context) signer.key_id.assign(id.content.begin(), id.content.end());
    else throw der::Error{der::bad_tag};
    signer.hash = read_algorithm(fields.next());
    if (auto attributes = fields.optional(der::context | der::constructed)) {
        signer.authenticated = read_attributes(attributes->content);
        signer.authenticated_der = der::tlv(der::set, attributes->content);
    }
    signer.encryption = read_algorithm(fields.next());
    const auto& digest = fields.next(der::octet_string);
    signer.encrypted.assign(digest.content.begin(), digest.content.end());
    if (auto attributes = fields.optional(der::context | der::constructed | 1))
        signer.unauthenticated = read_attributes(attributes->content);
    return signer;
}

void put_attributes(Layout& out, std::size_t at, const std::vector<Attribute>& attributes) {
    const auto items = out.array(at, at + 8, attributes.size(), 24);
    for (std::size_t i = 0; i < attributes.size(); ++i) put_attribute(out, items + 24 * i, attributes[i]);
}

void put_signer(Layout& out, std::size_t at, const Signer& signer, bool cms) {
    out.u32(at, signer.version);
    std::size_t next = at + 8;
    if (cms) {
        // CERT_ID {DWORD dwIdChoice; union {CERT_ISSUER_SERIAL_NUMBER; CRYPT_HASH_BLOB}}
        if (signer.key_id.empty()) {
            out.u32(next, 1);
            out.blob(next + 8, signer.issuer);
            out.blob(next + 24, signer.serial);
        } else {
            out.u32(next, 2);
            out.blob(next + 8, signer.key_id);
        }
        next += 40;
    } else {
        out.blob(next, signer.issuer);
        out.blob(next + 16, signer.serial);
        next += 32;
    }
    put_algorithm(out, next, signer.hash);
    put_algorithm(out, next + 24, signer.encryption);
    out.blob(next + 48, signer.encrypted);
    put_attributes(out, next + 64, signer.authenticated);
    put_attributes(out, next + 80, signer.unauthenticated);
}

Name parse_name(View encoded) {
    const auto node = der::read(encoded);
    if (node.tag != der::sequence) throw der::Error{der::bad_tag};
    Name result;
    for (const auto& rdn : der::children(node)) {
        if (rdn.tag != der::set) throw der::Error{der::bad_tag};
        auto& attributes = result.emplace_back();
        for (const auto& item : der::children(rdn)) {
            Cursor fields(item);
            NameAttribute attribute;
            attribute.oid = der::oid_string(fields.next(der::oid).content);
            const auto& value = fields.next();
            attribute.tag = value.tag;
            if (value_type(value.tag) == rdn_encoded) attribute.value.assign(value.whole.begin(), value.whole.end());
            else attribute.value.assign(value.content.begin(), value.content.end());
            attributes.push_back(std::move(attribute));
        }
    }
    return result;
}

namespace {
const std::pair<const char*, const char*> short_names[]{
    {"2.5.4.3", "CN"}, {"2.5.4.4", "SN"}, {"2.5.4.5", "SERIALNUMBER"}, {"2.5.4.6", "C"}, {"2.5.4.7", "L"},
    {"2.5.4.8", "S"}, {"2.5.4.9", "STREET"}, {"2.5.4.10", "O"}, {"2.5.4.11", "OU"}, {"2.5.4.12", "T"},
    {"2.5.4.42", "G"}, {"2.5.4.43", "I"}, {"1.2.840.113549.1.9.1", "E"},
    {"0.9.2342.19200300.100.1.25", "DC"}, {"2.5.4.13", "Description"}, {"2.5.4.17", "PostalCode"},
    {"2.5.4.18", "POBox"}, {"2.5.4.20", "Phone"}, {"2.5.4.24", "X21Address"}, {"2.5.4.46", "dnQualifier"},
    {"1.2.840.113549.1.9.2", "UnstructuredName"}, {"1.2.840.113549.1.9.8", "UnstructuredAddress"},
    {"0.9.2342.19200300.100.1.1", "UID"},
};
}

const char* short_name(std::string_view oid) {
    for (auto [key, value] : short_names) if (oid == key) return value;
    return nullptr;
}

std::string oid_for_short_name(std::u16string_view name) {
    auto fold = [](std::u16string_view text) {
        std::string out;
        for (auto ch : text) out.push_back(char(ch >= 'a' && ch <= 'z' ? ch - 32 : ch));
        return out;
    };
    const auto wanted = fold(name);
    for (auto [key, value] : short_names) {
        std::string upper(value);
        for (auto& ch : upper) if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (upper == wanted) return key;
    }
    if (wanted == "EMAIL") return "1.2.840.113549.1.9.1";
    return {};
}

// CertStrToName: "key=value" pairs separated by ',' or ';' (or as the
// separator flags select), '+' joining attributes of one RDN, values
// optionally in double quotes with "" for a quote. Keys are short names,
// "OID.n.n" or dotted OIDs. Values encode as PrintableString when they can,
// IA5String for e-mail and domain components, else BMPString (UTF8String
// with CERT_NAME_STR_ENABLE_UTF8_UNICODE_FLAG).
Bytes string_to_name(std::u16string_view text, Dword flags, std::size_t& error_at) {
    constexpr Dword semicolon = 0x40000000, no_plus = 0x20000000, no_quoting = 0x10000000, crlf = 0x08000000,
                    comma = 0x04000000, reverse = 0x02000000, utf8_flag = 0x00080000;
    constexpr Dword invalid = 0x80092023u; // CRYPT_E_INVALID_X500_STRING
    const bool any_separator = !(flags & (semicolon | comma | crlf));
    auto separator = [&](std::size_t at) -> std::size_t {
        if (at >= text.size()) return 0;
        const auto ch = text[at];
        if (ch == ',' && (any_separator || (flags & comma))) return 1;
        if (ch == ';' && (any_separator || (flags & semicolon))) return 1;
        if ((flags & crlf) && ch == '\r' && at + 1 < text.size() && text[at + 1] == '\n') return 2;
        if (any_separator && (ch == '\r' || ch == '\n')) return 1;
        return 0;
    };
    auto fail = [&](std::size_t at) -> Failure { error_at = at; return Failure{invalid}; };
    auto space = [](char16_t ch) { return ch == ' ' || ch == '\t'; };
    std::vector<std::vector<Bytes>> rdns(1);
    std::size_t at = 0;
    while (true) {
        while (at < text.size() && (space(text[at]) || text[at] == '\r' || text[at] == '\n')) ++at;
        if (at >= text.size()) {
            if (rdns.size() == 1 && rdns[0].empty()) break; // empty string: empty name
            throw fail(at);
        }
        const auto key_start = at;
        while (at < text.size() && text[at] != '=' && !space(text[at]) && !separator(at)) ++at;
        std::u16string key(text.substr(key_start, at - key_start));
        while (at < text.size() && space(text[at])) ++at;
        if (at >= text.size() || text[at] != '=') throw fail(key_start);
        ++at;
        std::string oid_text;
        auto upper = key;
        for (auto& ch : upper) if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (upper.starts_with(u"OID.")) key = key.substr(4);
        if (!key.empty() && key[0] >= '0' && key[0] <= '9') {
            for (auto ch : key) {
                if (!((ch >= '0' && ch <= '9') || ch == '.')) throw fail(key_start);
                oid_text.push_back(char(ch));
            }
        } else oid_text = oid_for_short_name(key);
        if (oid_text.empty()) throw fail(key_start);
        while (at < text.size() && space(text[at])) ++at;
        std::u16string value;
        bool joined = false;
        if (at < text.size() && text[at] == '"' && !(flags & no_quoting)) {
            ++at;
            while (true) {
                if (at >= text.size()) throw fail(at);
                if (text[at] == '"') {
                    if (at + 1 < text.size() && text[at + 1] == '"') { value.push_back('"'); at += 2; continue; }
                    ++at;
                    break;
                }
                value.push_back(text[at++]);
            }
            while (at < text.size() && space(text[at])) ++at;
            if (at < text.size()) {
                if (const auto n = separator(at)) at += n;
                else if (text[at] == '+' && !(flags & no_plus)) { ++at; joined = true; }
                else throw fail(at);
            }
        } else {
            while (at < text.size() && !separator(at) && !(text[at] == '+' && !(flags & no_plus))) value.push_back(text[at++]);
            while (!value.empty() && space(value.back())) value.pop_back();
            if (at < text.size()) {
                if (text[at] == '+') joined = true;
                at += separator(at) ? separator(at) : 1;
            }
        }
        Bytes encoded;
        const bool ia5 = oid_text == "1.2.840.113549.1.9.1" || oid_text == "0.9.2342.19200300.100.1.25";
        if (std::ranges::all_of(value, printable) && !ia5)
            encoded = der::tlv(der::printable_string, Bytes(value.begin(), value.end()));
        else if (ia5 && std::ranges::all_of(value, [](char16_t ch) { return ch < 0x80; }))
            encoded = der::tlv(der::ia5_string, Bytes(value.begin(), value.end()));
        else if (flags & utf8_flag) {
            const auto narrow = utf8(value);
            encoded = der::tlv(der::utf8_string, Bytes(narrow.begin(), narrow.end()));
        } else {
            Bytes wide;
            for (auto ch : value) { wide.push_back(std::uint8_t(ch >> 8)); wide.push_back(std::uint8_t(ch)); }
            encoded = der::tlv(der::bmp_string, wide);
        }
        rdns.back().push_back(sequence({oid(oid_text), encoded}));
        if (at >= text.size()) break;
        if (!joined) rdns.emplace_back();
    }
    if (rdns.back().empty()) rdns.pop_back();
    if (flags & reverse) std::reverse(rdns.begin(), rdns.end());
    std::vector<Bytes> sets;
    for (auto& rdn : rdns) sets.push_back(set_of(std::move(rdn)));
    return sequence(sets);
}

// CertNameToStr formats: 1 simple, 2 OID, 3 X.500, plus separator,
// ordering and quoting flags.
std::u16string name_to_string(View encoded, Dword format) {
    constexpr Dword semicolon = 0x40000000, no_plus = 0x20000000, no_quoting = 0x10000000, crlf = 0x08000000,
                    comma = 0x04000000, reverse = 0x02000000;
    const auto kind = format & 0xff;
    auto name = parse_name(encoded);
    if (format & reverse) std::reverse(name.begin(), name.end());
    const std::u16string separator = format & semicolon ? u"; " : format & crlf ? u"\r\n" : u", ";
    const std::u16string plus = format & no_plus ? u" " : u" + ";
    std::u16string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (i) out += separator;
        for (std::size_t j = 0; j < name[i].size(); ++j) {
            if (j) out += plus;
            const auto& attribute = name[i][j];
            if (kind == 2 || kind == 3) {
                const char* label = kind == 3 ? short_name(attribute.oid) : nullptr;
                out += utf16(label ? std::string(label) : attribute.oid);
                out += u'=';
            }
            const auto type = value_type(attribute.tag);
            auto value = type == rdn_encoded ? std::u16string{} : value_text(type, attribute.value);
            if (type == rdn_encoded) {
                static const char hex[] = "0123456789ABCDEF";
                out += u'#';
                for (auto byte : attribute.value) { out += char16_t(hex[byte >> 4]); out += char16_t(hex[byte & 15]); }
                continue;
            }
            const bool quote = !(format & no_quoting) &&
                (value.empty() || value.front() == u' ' || value.back() == u' ' ||
                 value.find_first_of(u",+=\"\n<>#;") != std::u16string::npos);
            if (quote) {
                out += u'"';
                for (auto ch : value) { if (ch == u'"') out += u'"'; out += ch; }
                out += u'"';
            } else out += value;
        }
    }
    (void)comma;
    return out;
}

Bytes encode_struct(const Memory& memory, Va type, const std::string& oid_name, Va info) {
    if (!type) type = struct_for_oid(oid_name);
    if (!type) throw Failure{2};
    (void)memory.read<std::uint8_t>(info); // a null structure is an access violation
    const In in{memory, info};
    switch (type) {
    case integer: case enumerated: {
        const auto value = memory.read<std::int32_t>(info);
        auto encoded = der::encode_integer(value);
        if (type == enumerated) encoded[0] = der::enumerated;
        return encoded;
    }
    case multi_byte_integer: case multi_byte_uint:
        return der::tlv(der::integer, der::integer_content(in.blob(0), type == multi_byte_uint));
    case octet_string: return octets(in.blob(0));
    case bits: return bit_string(in.blob(0), in.u32(16));
    case key_usage: {
        auto value = in.blob(0);
        Dword unused = in.u32(16);
        // A named bit list drops trailing zero bits.
        while (!value.empty() && !(value.back() & std::uint8_t(0xff << unused))) { value.pop_back(); unused = 0; }
        if (!value.empty()) {
            unused = 0;
            while (!(value.back() >> unused & 1)) ++unused;
        }
        return bit_string(value, value.empty() ? 0 : unused);
    }
    case utc_time: {
        const auto encoded = der::time(memory.read<std::uint64_t>(info));
        if (encoded[0] != der::utc_time) throw der::Error{der::bad_encode};
        return encoded;
    }
    case choice_of_time: return der::time(memory.read<std::uint64_t>(info));
    case name: case unicode_name: return encode_name(in, type == unicode_name);
    case name_value: case unicode_name_value: return encode_value(in, 0, 8, type == unicode_name_value);
    case public_key_info: return sequence({encode_algorithm(in, 0), bit_string(in.blob(24), in.u32(40))});
    case algorithm_identifier: return encode_algorithm(in, 0);
    case object_identifier: return oid(in.text(memory.read<Va>(info)));
    case extensions: return encode_extensions(in);
    case basic_constraints2: {
        std::vector<Bytes> fields;
        if (in.u32(0)) fields.push_back({0x01, 0x01, 0xff});
        if (in.u32(4)) fields.push_back(der::encode_integer(in.u32(8)));
        return sequence(fields);
    }
    case enhanced_key_usage: {
        std::vector<Bytes> items;
        const auto list = in.ptr(8);
        for (Dword i = 0; i < in.u32(0); ++i) items.push_back(oid(in.text(memory.read<Va>(list + 8 * i))));
        return sequence(items);
    }
    case sequence_of_any: {
        std::vector<Bytes> items;
        const auto list = in.at(in.ptr(8));
        for (Dword i = 0; i < in.u32(0); ++i) items.push_back(list.blob(16 * i));
        return sequence(items);
    }
    case content_info: {
        auto content = in.blob(8);
        if (content.empty()) return sequence({oid(in.string(0))});
        return sequence({oid(in.string(0)), der::tlv(der::context | der::constructed, content)});
    }
    case alternate_name: return encode_alt_names(in);
    case attribute: return encode_attribute(in);
    case attributes: {
        std::vector<Bytes> items;
        const auto list = in.at(in.ptr(8));
        for (Dword i = 0; i < in.u32(0); ++i) items.push_back(encode_attribute(list.at(list.base + 24 * i)));
        return set_of(std::move(items));
    }
    case cert: {
        auto signature = in.blob(40);
        std::reverse(signature.begin(), signature.end());
        return sequence({in.blob(0), encode_algorithm(in, 16), bit_string(signature, in.u32(56))});
    }
    case cert_to_be_signed: return encode_cert_info(in);
    case rsa_public_key: return encode_rsa_key(in, 20 + in.u32(12) / 8);
    case authority_key_id2: {
        std::vector<Bytes> fields;
        if (in.u32(0)) fields.push_back(der::tlv(der::context, in.blob(0)));
        if (in.u32(16)) {
            auto names = encode_alt_names(in.at(in.base + 16));
            names[0] = der::context | der::constructed | 1;
            fields.push_back(names);
        }
        if (in.u32(32)) fields.push_back(der::tlv(der::context | 2, der::integer_content(in.blob(32), false)));
        return sequence(fields);
    }
    case ocsp_request: {
        // RFC 6960 TBSRequest: version v1 is the DEFAULT and omitted.
        std::vector<Bytes> fields;
        if (const auto version = in.u32(0)) fields.push_back(der::tlv(der::context | der::constructed, der::encode_integer(version)));
        if (const auto requestor = in.ptr(8))
            fields.push_back(der::tlv(der::context | der::constructed | 1, encode_alt_entry(in.at(requestor))));
        std::vector<Bytes> requests;
        const auto entries = in.ptr(24);
        for (Dword i = 0; i < in.u32(16); ++i) {
            const auto entry = in.at(entries + 88 * Va(i));
            auto parameters = entry.blob(8);
            if (parameters.empty()) parameters = {der::null, 0};
            std::vector<Bytes> request{sequence({sequence({oid(entry.string(0)), parameters}), octets(entry.blob(24)),
                                                 octets(entry.blob(40)),
                                                 der::tlv(der::integer, der::integer_content(entry.blob(56), false))})};
            if (entry.u32(72))
                request.push_back(der::tlv(der::context | der::constructed, encode_extensions(entry.at(entry.base + 72))));
            requests.push_back(sequence(request));
        }
        fields.push_back(sequence(requests));
        if (in.u32(32)) fields.push_back(der::tlv(der::context | der::constructed | 2, encode_extensions(in.at(in.base + 32))));
        return sequence(fields);
    }
    case ocsp_signed_request: {
        // OCSPRequest: the encoded TBSRequest and an optional signature,
        // which is not produced.
        if (in.ptr(16)) throw der::Error{der::bad_encode};
        return sequence({in.blob(0)});
    }
    default: throw Failure{2}; // no encoder is registered for the type: ERROR_FILE_NOT_FOUND
    }
}

Layout decode_struct(Va type, const std::string& oid_name, View encoded, Dword) {
    if (!type) type = struct_for_oid(oid_name);
    if (encoded.empty()) throw der::Error{der::end_of_data};
    const auto node = der::read(encoded);
    auto expect = [&](std::uint8_t tag) { if (node.tag != tag) throw der::Error{der::bad_tag}; };
    switch (type) {
    case integer: case enumerated: {
        expect(type == integer ? der::integer : der::enumerated);
        if (node.content.size() > 4) throw der::Error{der::too_large};
        Layout out(4);
        out.u32(0, Dword(std::int32_t(der::small_integer(node.content))));
        return out;
    }
    case multi_byte_integer: case multi_byte_uint: {
        Layout out(16);
        out.blob(0, integer_blob(node, type == multi_byte_uint));
        return out;
    }
    case octet_string: {
        expect(der::octet_string);
        Layout out(16);
        out.blob(0, node.content);
        return out;
    }
    case bits: case key_usage: {
        const auto [value, unused] = read_bits(node);
        Layout out(24);
        out.bits(0, value, unused);
        return out;
    }
    case utc_time: case choice_of_time: {
        if (type == utc_time) expect(der::utc_time);
        Layout out(8);
        out.u64(0, der::filetime(node));
        return out;
    }
    case name: case unicode_name: return decode_name(encoded, type == unicode_name);
    case name_value: case unicode_name_value: {
        Layout out(24);
        put_value(out, 0, 8, node, type == unicode_name_value);
        return out;
    }
    case public_key_info: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(48);
        put_algorithm(out, 0, read_algorithm(fields.next()));
        const auto [key, unused] = read_bits(fields.next());
        out.bits(24, key, unused);
        return out;
    }
    case algorithm_identifier: {
        Layout out(24);
        put_algorithm(out, 0, read_algorithm(node));
        return out;
    }
    case object_identifier: {
        expect(der::oid);
        Layout out(8);
        out.str(0, der::oid_string(node.content));
        return out;
    }
    case extensions: {
        Layout out(16);
        put_extensions(out, 0, read_extensions(node));
        return out;
    }
    case basic_constraints2: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(12);
        if (auto ca = fields.optional(der::boolean)) out.u32(0, !ca->content.empty() && ca->content[0]);
        if (auto length = fields.optional(der::integer)) {
            out.u32(4, 1);
            out.u32(8, Dword(der::small_integer(length->content)));
        }
        return out;
    }
    case enhanced_key_usage: {
        expect(der::sequence);
        const auto items = der::children(node);
        Layout out(16);
        const auto list = out.array(0, 8, items.size(), 8);
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].tag != der::oid) throw der::Error{der::bad_tag};
            out.str(list + 8 * i, der::oid_string(items[i].content));
        }
        return out;
    }
    case sequence_of_any: {
        expect(der::sequence);
        const auto items = der::children(node);
        Layout out(16);
        const auto list = out.array(0, 8, items.size(), 16);
        for (std::size_t i = 0; i < items.size(); ++i) out.blob(list + 16 * i, items[i].whole);
        return out;
    }
    case content_info: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(24);
        out.str(0, der::oid_string(fields.next(der::oid).content));
        if (auto content = fields.optional(der::context | der::constructed)) out.blob(8, content->content);
        return out;
    }
    case alternate_name: {
        expect(der::sequence);
        Layout out(16);
        put_alt_names(out, 0, node.content);
        return out;
    }
    case attribute: {
        expect(der::sequence);
        Layout out(24);
        put_attribute(out, 0, read_attributes(node.whole).front());
        return out;
    }
    case attributes: {
        expect(der::set);
        Layout out(16);
        put_attributes(out, 0, read_attributes(node.content));
        return out;
    }
    case cert: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(64);
        out.blob(0, fields.next().whole);
        put_algorithm(out, 16, read_algorithm(fields.next()));
        auto [signature, unused] = read_bits(fields.next());
        std::reverse(signature.begin(), signature.end());
        out.bits(40, signature, unused);
        return out;
    }
    case crl_to_be_signed: {
        const auto crl = parse_crl(node.whole);
        if (crl.is_signed) throw der::Error{der::bad_tag};
        Layout out(96);
        put_crl_info(out, 0, crl);
        return out;
    }
    case cert_to_be_signed: {
        expect(der::sequence);
        const auto certificate = parse_certificate(node.whole);
        if (certificate.is_signed) throw der::Error{der::bad_tag};
        Layout out(208);
        put_cert_info(out, 0, certificate);
        return out;
    }
    case rsa_public_key: return decode_rsa_key(node);
    case ocsp_response: {
        // OCSPResponse: status, then [0] EXPLICIT { responseType, OCTET STRING }.
        expect(der::sequence);
        Cursor fields(node);
        Layout out(32);
        out.u32(0, Dword(der::small_integer(fields.next(der::enumerated).content)));
        if (auto bytes = fields.optional(der::context | der::constructed)) {
            Cursor response(der::read(bytes->content));
            out.str(8, der::oid_string(response.next(der::oid).content));
            out.blob(16, response.next(der::octet_string).content);
        }
        return out;
    }
    case ocsp_basic_signed_response: {
        // BasicOCSPResponse: OCSP_BASIC_SIGNED_RESPONSE_INFO with the
        // ResponseData as encoded, the signature and any certificates.
        expect(der::sequence);
        Cursor fields(node);
        Layout out(80);
        out.blob(0, fields.next(der::sequence).whole);
        put_algorithm(out, 16, read_algorithm(fields.next()));
        const auto [signature, unused] = read_bits(fields.next(der::bit_string)); // kept in network order
        out.bits(40, signature, unused);
        if (auto list = fields.optional(der::context | der::constructed)) {
            const auto certificates = der::children(der::read(list->content));
            const auto items = out.array(64, 72, certificates.size(), 16);
            for (std::size_t i = 0; i < certificates.size(); ++i) out.blob(items + 16 * i, certificates[i].whole);
        }
        return out;
    }
    case ocsp_basic_response: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(64);
        if (auto version = fields.optional(der::context | der::constructed))
            out.u32(0, Dword(der::small_integer(der::read(version->content).content)));
        const auto& responder = fields.next();
        const auto inner = der::read(responder.content);
        if (responder.tag == (der::context | der::constructed | 1)) { out.u32(4, 1); out.blob(8, inner.whole); }
        else if (responder.tag == (der::context | der::constructed | 2)) { out.u32(4, 2); out.blob(8, inner.content); }
        else throw der::Error{der::bad_tag};
        out.u64(24, der::filetime(fields.next()));
        const auto responses = der::children(fields.next(der::sequence));
        const auto entries = out.array(32, 40, responses.size(), 120);
        for (std::size_t i = 0; i < responses.size(); ++i) {
            const auto at = entries + 120 * i;
            Cursor single(responses[i]);
            Cursor id(single.next(der::sequence));
            put_algorithm(out, at, read_algorithm(id.next()));
            out.blob(at + 24, id.next(der::octet_string).content);
            out.blob(at + 40, id.next(der::octet_string).content);
            out.blob(at + 56, integer_blob(id.next(der::integer), false));
            const auto& status = single.next();
            const Dword choice = status.tag & 0x1f;
            out.u32(at + 72, choice);
            if (choice == 1) { // revoked: OCSP_BASIC_REVOKED_INFO
                const auto revoked = out.take(16);
                out.link(at + 80, revoked);
                Cursor info(status);
                out.u64(revoked, der::filetime(info.next()));
                if (auto reason = info.optional(der::context | der::constructed))
                    out.u32(revoked + 8, Dword(der::small_integer(der::read(reason->content).content)));
            }
            out.u64(at + 88, der::filetime(single.next()));
            if (auto next = single.optional(der::context | der::constructed)) out.u64(at + 96, der::filetime(der::read(next->content)));
            if (auto list = single.optional(der::context | der::constructed | 1))
                put_extensions(out, at + 104, read_extensions(der::read(list->content)));
        }
        if (auto list = fields.optional(der::context | der::constructed | 1))
            put_extensions(out, 48, read_extensions(der::read(list->content)));
        return out;
    }
    case authority_key_id2: {
        expect(der::sequence);
        Cursor fields(node);
        Layout out(48);
        if (auto id = fields.optional(der::context)) out.blob(0, id->content);
        if (auto names = fields.optional(der::context | der::constructed | 1)) put_alt_names(out, 16, names->content);
        if (auto serial = fields.optional(der::context | 2)) out.blob(32, der::integer_little(serial->content));
        return out;
    }
    case signer_info: case cms_signer_info: {
        const auto signer = parse_signer(node);
        Layout out(type == signer_info ? 136 : 144);
        put_signer(out, 0, signer, type == cms_signer_info);
        return out;
    }
    default: throw Failure{2}; // ERROR_FILE_NOT_FOUND
    }
}

} // namespace transmute::win64::crypt
