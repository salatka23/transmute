#include "win64/runtime/der.hpp"

#include <algorithm>
#include <charconv>

namespace transmute::win64::der {

Node read(View data) {
    if (data.size() < 2) throw Error{end_of_data};
    Node node;
    node.tag = data[0];
    if ((node.tag & 0x1f) == 0x1f) throw Error{bad_tag}; // multi-byte tags are not used by X.509
    std::size_t header = 2, size = data[1];
    if (size & 0x80) {
        const auto count = size & 0x7f;
        if (!count) throw Error{corrupt};                 // indefinite length is BER only
        if (count > sizeof(std::size_t)) throw Error{too_large};
        if (data.size() < 2 + count) throw Error{end_of_data};
        size = 0;
        for (std::size_t i = 0; i < count; ++i) size = size << 8 | data[2 + i];
        header += count;
    }
    if (size > data.size() - header) throw Error{end_of_data};
    node.whole = data.subspan(0, header + size);
    node.content = data.subspan(header, size);
    return node;
}

std::vector<Node> children(View data) {
    std::vector<Node> items;
    while (!data.empty()) {
        items.push_back(read(data));
        data = data.subspan(items.back().whole.size());
    }
    return items;
}

Bytes length(std::size_t n) {
    if (n < 0x80) return {std::uint8_t(n)};
    Bytes digits;
    for (; n; n >>= 8) digits.insert(digits.begin(), std::uint8_t(n));
    digits.insert(digits.begin(), std::uint8_t(0x80 | digits.size()));
    return digits;
}

Bytes tlv(std::uint8_t tag, View content) {
    Bytes out{tag};
    const auto size = length(content.size());
    out.insert(out.end(), size.begin(), size.end());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

Bytes join(std::initializer_list<View> parts) {
    Bytes out;
    for (auto part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

Bytes join(const std::vector<Bytes>& parts) {
    Bytes out;
    for (const auto& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

Bytes integer_content(View little, bool is_unsigned) {
    Bytes big(little.rbegin(), little.rend());
    if (big.empty()) big.push_back(0);
    if (is_unsigned) {
        while (big.size() > 1 && !big[0]) big.erase(big.begin());
        if (big[0] & 0x80) big.insert(big.begin(), 0);
        return big;
    }
    // Drop redundant sign bytes: 00 before a clear bit, FF before a set bit.
    while (big.size() > 1 && ((big[0] == 0 && !(big[1] & 0x80)) || (big[0] == 0xff && (big[1] & 0x80))))
        big.erase(big.begin());
    return big;
}

Bytes integer_little(View content) {
    return Bytes(content.rbegin(), content.rend());
}

Bytes encode_integer(std::int64_t value) {
    Bytes little(8);
    for (int i = 0; i < 8; ++i) little[i] = std::uint8_t(std::uint64_t(value) >> (8 * i));
    return tlv(Tag::integer, integer_content(little, false));
}

std::int64_t small_integer(View content) {
    if (content.empty()) throw Error{corrupt};
    if (content.size() > 8) throw Error{too_large};
    std::uint64_t value = content[0] & 0x80 ? ~std::uint64_t{} : 0;
    for (auto byte : content) value = value << 8 | byte;
    return std::int64_t(value);
}

Bytes oid_content(std::string_view dotted) {
    if (dotted.empty()) return {};
    std::vector<std::uint64_t> arcs;
    for (std::size_t at = 0; at <= dotted.size();) {
        const auto end = std::min(dotted.find('.', at), dotted.size());
        std::uint64_t arc{};
        const auto [next, error] = std::from_chars(dotted.data() + at, dotted.data() + end, arc);
        if (error != std::errc{} || next != dotted.data() + end || end == at) throw Error{bad_encode};
        arcs.push_back(arc);
        at = end + 1;
    }
    if (arcs.size() < 2 || arcs[0] > 2 || (arcs[0] < 2 && arcs[1] > 39)) throw Error{bad_encode};
    Bytes out;
    auto put = [&](std::uint64_t arc) {
        Bytes digits{std::uint8_t(arc & 0x7f)};
        for (arc >>= 7; arc; arc >>= 7) digits.insert(digits.begin(), std::uint8_t(0x80 | (arc & 0x7f)));
        out.insert(out.end(), digits.begin(), digits.end());
    };
    put(arcs[0] * 40 + arcs[1]);
    for (std::size_t i = 2; i < arcs.size(); ++i) put(arcs[i]);
    return out;
}

std::string oid_string(View content) {
    if (content.empty()) return {}; // CryptoAPI round-trips an empty OID
    if (content.back() & 0x80) throw Error{corrupt};
    std::string text;
    std::uint64_t arc{};
    bool first = true;
    for (auto byte : content) {
        if (arc >> 57) throw Error{corrupt};
        arc = arc << 7 | (byte & 0x7f);
        if (byte & 0x80) continue;
        if (first) {
            const auto top = arc < 40 ? 0 : arc < 80 ? 1 : 2;
            text = std::to_string(top) + "." + std::to_string(arc - 40 * top);
            first = false;
        } else text += "." + std::to_string(arc);
        arc = 0;
    }
    return text;
}

namespace {

constexpr std::uint64_t ticks_per_second = 10000000, seconds_per_day = 86400;

// Days from 1601-01-01 for a proleptic Gregorian date.
std::int64_t days(std::int64_t year, unsigned month, unsigned day) {
    year -= month <= 2;
    const auto era = (year >= 0 ? year : year - 399) / 400;
    const auto yoe = year - era * 400;
    const auto doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const auto doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 584694; // 719468 days from 0000-03-01 to 1970, less 134774 to 1601
}

struct Civil { std::int64_t year; unsigned month, day; };
Civil civil(std::int64_t z) {
    z += 584694;
    const auto era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = z - era * 146097;
    const auto yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const auto doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const auto mp = (5 * doy + 2) / 153;
    const unsigned day = unsigned(doy - (153 * mp + 2) / 5 + 1);
    const unsigned month = unsigned(mp < 10 ? mp + 3 : mp - 9);
    return {yoe + era * 400 + (month <= 2), month, day};
}

unsigned digits(View text, std::size_t at, std::size_t count) {
    if (at + count > text.size()) throw Error{corrupt};
    unsigned value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto ch = text[at + i];
        if (ch < '0' || ch > '9') throw Error{corrupt};
        value = value * 10 + (ch - '0');
    }
    return value;
}

} // namespace

Bytes time(std::uint64_t ticks) {
    const auto seconds = ticks / ticks_per_second;
    const auto date = civil(std::int64_t(seconds / seconds_per_day));
    const auto rest = seconds % seconds_per_day;
    char text[24];
    const bool utc = date.year >= 1950 && date.year < 2050;
    const auto hour = unsigned(rest / 3600), minute = unsigned(rest / 60 % 60), second = unsigned(rest % 60);
    int n = utc ? std::snprintf(text, sizeof text, "%02u%02u%02u%02u%02u%02uZ", unsigned(date.year % 100),
                                date.month, date.day, hour, minute, second)
                : std::snprintf(text, sizeof text, "%04u%02u%02u%02u%02u%02uZ", unsigned(date.year),
                                date.month, date.day, hour, minute, second);
    return tlv(utc ? utc_time : generalized_time, View(reinterpret_cast<const std::uint8_t*>(text), std::size_t(n)));
}

std::uint64_t filetime(const Node& node) {
    if (node.tag != utc_time && node.tag != generalized_time) throw Error{bad_tag};
    const auto text = node.content;
    std::size_t at = 0;
    std::int64_t year;
    if (node.tag == utc_time) {
        year = digits(text, 0, 2);
        year += year < 50 ? 2000 : 1900;
        at = 2;
    } else {
        year = digits(text, 0, 4);
        at = 4;
    }
    const auto month = digits(text, at, 2), day = digits(text, at + 2, 2), hour = digits(text, at + 4, 2);
    const auto minute = digits(text, at + 6, 2);
    at += 8;
    unsigned second = 0;
    if (at < text.size() && text[at] >= '0' && text[at] <= '9') { second = digits(text, at, 2); at += 2; }
    std::uint64_t fraction = 0;
    if (node.tag == generalized_time && at < text.size() && (text[at] == '.' || text[at] == ',')) {
        ++at;
        std::uint64_t scale = ticks_per_second;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            scale /= 10;
            fraction += (text[at++] - '0') * scale;
        }
    }
    std::int64_t offset = 0;
    if (at < text.size() && text[at] == 'Z') ++at;
    else if (at < text.size() && (text[at] == '+' || text[at] == '-')) {
        const auto sign = text[at] == '-' ? -1 : 1;
        const auto hours = digits(text, at + 1, 2), minutes = digits(text, at + 3, 2);
        if (hours > 23 || minutes > 59) throw Error{corrupt};
        offset = sign * std::int64_t(hours * 3600 + minutes * 60);
        at += 5;
    }
    if (at != text.size() || month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 ||
        second > 59) throw Error{corrupt};
    const auto total = days(year, month, day) * std::int64_t(seconds_per_day) + hour * 3600 + minute * 60 + second -
                       offset;
    if (total < 0) throw Error{corrupt};
    return std::uint64_t(total) * ticks_per_second + fraction;
}

} // namespace transmute::win64::der
