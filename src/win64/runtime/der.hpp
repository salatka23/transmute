#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ASN.1 DER (ITU-T X.690) for crypt32. Only host bytes are handled here;
// guest structures are built and read by the callers.
namespace transmute::win64::der {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

// CRYPT_E_ASN1_* results as HRESULT values.
constexpr std::uint32_t corrupt = 0x80093100u, end_of_data = 0x80093102u, too_large = 0x80093103u,
                        bad_tag = 0x8009310bu, bad_encode = 0x80092002u;
struct Error { std::uint32_t code; };

// Universal tags and the constructed bit.
enum Tag : std::uint8_t {
    boolean = 0x01, integer = 0x02, bit_string = 0x03, octet_string = 0x04, null = 0x05, oid = 0x06,
    enumerated = 0x0a, utf8_string = 0x0c, sequence = 0x30, set = 0x31, numeric_string = 0x12,
    printable_string = 0x13, t61_string = 0x14, videotex_string = 0x15, ia5_string = 0x16,
    utc_time = 0x17, generalized_time = 0x18, graphic_string = 0x19, visible_string = 0x1a,
    general_string = 0x1b, universal_string = 0x1c, bmp_string = 0x1e,
};
constexpr std::uint8_t constructed = 0x20, context = 0x80;

// One encoded element: whole = tag, length and content.
struct Node {
    std::uint8_t tag{};
    View whole, content;
};

// Reads the element at the start of data. Long-form lengths and
// single-byte tags only; indefinite lengths are rejected as in DER.
Node read(View data);
// Reads consecutive elements filling data exactly.
std::vector<Node> children(View data);
inline std::vector<Node> children(const Node& node) { return children(node.content); }
// The next element of a sequence when its tag matches, else nothing.
class Cursor {
    std::vector<Node> items_;
    std::size_t at_{};
public:
    explicit Cursor(const Node& node) : items_(children(node)) {}
    bool done() const { return at_ == items_.size(); }
    const Node* peek() const { return done() ? nullptr : &items_[at_]; }
    const Node* optional(std::uint8_t tag) { return peek() && peek()->tag == tag ? &items_[at_++] : nullptr; }
    const Node& next() { if (done()) throw Error{end_of_data}; return items_[at_++]; }
    const Node& next(std::uint8_t tag) {
        const auto& node = next();
        if (node.tag != tag) throw Error{bad_tag};
        return node;
    }
};

Bytes length(std::size_t n);
Bytes tlv(std::uint8_t tag, View content);
inline Bytes tlv(std::uint8_t tag, const Bytes& content) { return tlv(tag, View(content)); }
Bytes join(std::initializer_list<View> parts);
Bytes join(const std::vector<Bytes>& parts);

// INTEGER content from little-endian two's complement (CryptoAPI order),
// trimmed to the minimal DER form. Unsigned forms gain a leading zero.
Bytes integer_content(View little_endian, bool is_unsigned);
// Little-endian two's complement bytes of INTEGER content.
Bytes integer_little(View content);
Bytes encode_integer(std::int64_t value);
std::int64_t small_integer(View content); // throws too_large beyond 64 bits

Bytes oid_content(std::string_view dotted); // throws bad_encode
std::string oid_string(View content);       // throws corrupt

// UTCTime and GeneralizedTime as FILETIME ticks; X.509 picks UTCTime for
// 1950-2049.
Bytes time(std::uint64_t filetime);
std::uint64_t filetime(const Node& node);

} // namespace transmute::win64::der
