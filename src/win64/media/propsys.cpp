#include "win64/media/registry.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <cstring>

// The PROPVARIANT helpers of propsys.dll that media programs use.
namespace transmute::win64::media {
namespace {

enum : Word {
    vt_empty = 0, vt_null, vt_i2, vt_i4, vt_r4, vt_r8, vt_cy, vt_date, vt_bstr, vt_bool = 11, vt_i1 = 16, vt_ui1, vt_ui2, vt_ui4, vt_i8, vt_ui8,
    vt_int, vt_uint, vt_lpstr = 30, vt_lpwstr, vt_filetime = 64, vt_clsid = 72, vt_vector = 0x1000, vt_array = 0x2000, vt_byref = 0x4000,
};
constexpr Dword type_mismatch = 0x80020005;

struct Variant {
    Word type;
    std::array<Va, 2> raw;
    Variant(Context& x, Va at) : type(x.memory.read<Word>(at)), raw(x.memory.read<std::array<Va, 2>>(at + 8)) {}
};

bool is_string(Word t) { return t == vt_bstr || t == vt_lpstr || t == vt_lpwstr; }
bool is_empty(Context& x, const Variant& v) {
    if (v.type == vt_empty || v.type == vt_null) return true;
    if (v.type & vt_array) {
        if (!v.raw[0]) return true;
        // Every dimension of a SAFEARRAY has elements, or none has.
        const auto dimensions = x.memory.read<Word>(v.raw[0]);
        for (unsigned i = 0; i < dimensions; ++i)
            if (!x.memory.read<Dword>(v.raw[0] + 24 + 8 * i)) return true;
        return !dimensions;
    }
    if (v.type & vt_vector) return !Dword(v.raw[0]);
    return (is_string(v.type) || v.type == vt_clsid) && !v.raw[0];
}

struct Number {
    bool real{};
    __int128 whole{};
    double value{};
    double as_real() const { return real ? value : double(whole); }
};
std::optional<Number> number(const Variant& v) {
    const auto whole = [](auto n) { return Number{false, n, 0}; };
    switch (v.type) {
    case vt_i1: return whole(std::int8_t(v.raw[0]));
    case vt_ui1: return whole(Byte(v.raw[0]));
    case vt_i2: case vt_bool: return whole(std::int16_t(v.raw[0]));
    case vt_ui2: return whole(Word(v.raw[0]));
    case vt_i4: case vt_int: return whole(Long(v.raw[0]));
    case vt_ui4: case vt_uint: return whole(Dword(v.raw[0]));
    case vt_i8: case vt_cy: return whole(std::int64_t(v.raw[0]));
    case vt_ui8: case vt_filetime: return whole(v.raw[0]);
    case vt_r4: return Number{true, 0, std::bit_cast<float>(Dword(v.raw[0]))};
    case vt_r8: case vt_date: return Number{true, 0, std::bit_cast<double>(v.raw[0])};
    default: return {};
    }
}
bool holds(Word type, const Number& n) {
    const auto range = [&](auto low, auto high) {
        return n.real ? n.value >= double(low) && n.value <= double(high) : n.whole >= low && n.whole <= high;
    };
    switch (type) {
    case vt_i1: return range(std::int8_t(-128), std::int8_t(127));
    case vt_ui1: return range(0, 255);
    case vt_i2: return range(-32768, 32767);
    case vt_ui2: return range(0, 65535);
    case vt_i4: case vt_int: return range(INT32_MIN, INT32_MAX);
    case vt_ui4: case vt_uint: return range(0u, UINT32_MAX);
    case vt_i8: case vt_cy: return range(INT64_MIN, INT64_MAX);
    case vt_ui8: case vt_filetime: return range(Va{}, UINT64_MAX);
    default: return true;
    }
}

std::optional<Number> parse(const std::u16string& text) {
    std::string narrow;
    for (const auto c : text) {
        if (c > 126) return {};
        narrow += char(c);
    }
    std::int64_t whole{};
    if (const auto [end, error] = std::from_chars(narrow.data(), narrow.data() + narrow.size(), whole); error == std::errc{} && end == narrow.data() + narrow.size())
        return Number{false, whole, 0};
    char* end{};
    const auto real = std::strtod(narrow.c_str(), &end);
    if (narrow.empty() || *end) return {};
    return Number{true, 0, real};
}
std::u16string text_of(Context& x, const Variant& v) { return x.text(v.raw[0], v.type != vt_lpstr); }
std::u16string text_of(const Number& n) {
    char s[64];
    if (n.real) std::snprintf(s, sizeof s, "%.15g", n.value);
    else std::snprintf(s, sizeof s, "%lld", static_cast<long long>(n.whole));
    return widen(s);
}

template<class T> int order(const T& a, const T& b) { return a < b ? -1 : b < a ? 1 : 0; }

unsigned element_size(Word type) {
    switch (type) {
    case vt_i1: case vt_ui1: return 1;
    case vt_i2: case vt_ui2: case vt_bool: return 2;
    case vt_i4: case vt_ui4: case vt_r4: return 4;
    case vt_clsid: return 16;
    default: return 8;
    }
}

Va PropVariantCompareEx(Context& x) {
    const Variant a(x, x.arg(0)), b(x, x.arg(1));
    const auto flags = x.u32(3);
    const bool a_empty = is_empty(x, a), b_empty = is_empty(x, b);
    if (a_empty || b_empty) return Dword(a_empty && b_empty ? 0 : a_empty == bool(flags & 1) ? 1 : -1); // PVCF_TREATEMPTYASGREATERTHAN
    const auto strings = [&](std::u16string s, std::u16string t) {
        if (flags & 0x18) // PVCF_USESTRCMPI, PVCF_USESTRCMPIC
            for (auto* p : {&s, &t})
                for (auto& c : *p) c = c >= u'A' && c <= u'Z' ? c + 32 : c;
        return Dword(order(s, t));
    };
    if (a.type & vt_vector) {
        if (a.type != b.type) return Dword(-1);
        const auto width = element_size(a.type & 0xfff);
        const auto count = std::min(Dword(a.raw[0]), Dword(b.raw[0]));
        for (Dword i = 0; i < count; ++i) {
            Variant p = a, q = b;
            p.type = q.type = a.type & 0xfff;
            p.raw = q.raw = {};
            x.memory.read(a.raw[1] + width * i, p.raw.data(), width);
            x.memory.read(b.raw[1] + width * i, q.raw.data(), width);
            int c;
            if (is_string(p.type)) c = Long(strings(text_of(x, p), text_of(x, q)));
            else if (const auto m = number(p), n = number(q); m && n) c = m->real ? order(m->value, n->value) : order(m->whole, n->whole);
            else c = std::memcmp(p.raw.data(), q.raw.data(), 16) < 0 ? -1 : p.raw != q.raw;
            if (c) return Dword(c);
        }
        return Dword(order(Dword(a.raw[0]), Dword(b.raw[0])));
    }
    if (a.type == vt_clsid && b.type == vt_clsid) {
        const auto c = std::memcmp(x.memory.read<Guid>(a.raw[0]).data(), x.memory.read<Guid>(b.raw[0]).data(), 16);
        return Dword(c < 0 ? -1 : c > 0);
    }
    // The second value is converted to the type of the first.
    const auto n = is_string(b.type) ? parse(text_of(x, b)) : number(b);
    if (is_string(a.type)) return is_string(b.type) ? strings(text_of(x, a), text_of(x, b)) : n ? strings(text_of(x, a), text_of(*n)) : Dword(-1);
    const auto m = number(a);
    if (!m || !n || !holds(a.type, *n)) return Dword(-1);
    return Dword(m->real || n->real ? order(m->as_real(), n->as_real()) : order(m->whole, n->whole));
}

void copy_variant(Context& x, Va to, Va from) {
    std::array<Byte, 24> bytes;
    x.memory.read(from, bytes.data(), 24);
    x.memory.write(to, bytes.data(), 24);
}
bool in_place(Word t) { return t <= vt_date || t == vt_bool || (t >= vt_i1 && t <= vt_uint) || t == vt_filetime; }

Va VariantToPropVariant(Context& x) {
    const Variant v(x, x.arg(0));
    if (in_place(v.type)) return copy_variant(x, x.arg(1), x.arg(0)), s_ok;
    if (v.type & vt_byref) return e_not_impl;
    return Dword(x.system("ole32.dll", "PropVariantCopy", x.arg(1), x.arg(0)));
}
Va PropVariantToVariant(Context& x) {
    const Variant v(x, x.arg(0));
    if (in_place(v.type) && v.type != vt_filetime) return copy_variant(x, x.arg(1), x.arg(0)), s_ok;
    std::u16string text;
    if (is_string(v.type)) text = v.raw[0] ? text_of(x, v) : u"";
    else if (v.type == vt_clsid && v.raw[0]) text = guid_text(x.memory.read<Guid>(v.raw[0]));
    else return type_mismatch;
    const Scratch s(x, 2 * text.size() + 2);
    x.memory.write(s, text.c_str(), 2 * text.size() + 2);
    const std::array<Va, 3> out{vt_bstr, x.system("oleaut32.dll", "SysAllocString", s), 0};
    x.put(1, out);
    return s_ok;
}

constexpr Name lib = "propsys.dll";
constexpr Export exports[] = {
    {lib, "PropVariantCompareEx", PropVariantCompareEx}, {lib, "VariantToPropVariant", VariantToPropVariant},
    {lib, "PropVariantToVariant", PropVariantToVariant},
};

} // namespace

std::span<const Export> propsys_exports() { return exports; }

} // namespace transmute::win64::media
