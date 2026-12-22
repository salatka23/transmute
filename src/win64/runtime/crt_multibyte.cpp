// The CRT's multibyte strings (_mbs*, _mbc* and _ismb*). They follow the
// process's multibyte code page, which _setmbcp selects: a double-byte code
// page gives lead and trail bytes, and every other one, including the UTF-8
// default, makes each byte a character.
#include "win64/runtime/service_util.hpp"

#include <algorithm>
#include <map>

namespace transmute::win64 {
namespace {
using Context = CoreOps::Context;
using Dword = std::uint32_t;
using Byte = std::uint8_t;
constexpr std::string_view C = "crt"; // every C runtime the program may use
constexpr Dword einval = 22, erange = 34, eilseq = 42;

// ---- Code pages ----
struct Span { Byte first, last; };
struct Page {
    unsigned id;
    std::array<Span,4> lead, trail;
};
constexpr Page pages[]{
    {932,{{{0x81,0x9f},{0xe0,0xfc}}},{{{0x40,0x7e},{0x80,0xfc}}}},
    {936,{{{0x81,0xfe}}},{{{0x40,0xfe}}}},
    {949,{{{0x81,0xfe}}},{{{0x41,0xfe}}}},
    {950,{{{0x81,0xfe}}},{{{0x40,0x7e},{0xa1,0xfe}}}},
    {1361,{{{0x81,0xd3},{0xd8,0xde},{0xe0,0xf9}}},{{{0x31,0x7e},{0x81,0xfe}}}}};
bool within(const std::array<Span,4>& spans, unsigned byte) {
    return std::ranges::any_of(spans,[&](const Span& s) { return s.last && byte >= s.first && byte <= s.last; });
}
struct Multibyte {
    const Page* page{};
    std::map<Va,Va> tokens;    // where _mbstok goes on, for each thread
};
template <class Body> auto with_state(Context& x, Body body) {
    return CoreOps::with_state<Multibyte>(x,"crt.multibyte",body);
}
const Page* page(Context& x) { return with_state(x,[](Multibyte& s) { return s.page; }); }
bool lead(const Page* p, unsigned byte) { return p && within(p->lead,byte); }
bool trail(const Page* p, unsigned byte) { return p && within(p->trail,byte); }
bool japanese(const Page* p) { return p && p->id == 932; }

// Flags of _mbctype (mbctype.h).
constexpr Byte kana = 1, kana_punctuation = 2, lead_flag = 4, trail_flag = 8, upper = 0x10, lower = 0x20;
Byte type_of(const Page* p, unsigned byte) {
    Byte flags = byte >= 'A' && byte <= 'Z' ? upper : byte >= 'a' && byte <= 'z' ? lower : 0;
    if (lead(p,byte)) flags |= lead_flag;
    if (trail(p,byte)) flags |= trail_flag;
    if (japanese(p) && byte >= 0xa1 && byte <= 0xdf) flags |= byte <= 0xa5 ? kana_punctuation : kana;
    return flags;
}
Va types(Context& x) {
    return CoreOps::crt_data(x,"_mbctype"); // 257 bytes, the first one for EOF
}

Va set_error(Context& x, Dword error) {
    x.m.write(CoreOps::invoke(x,"ucrtbase.dll","_errno",{}),error);
    return error;
}
Va invalid(Context& x) {
    set_error(x,einval);
    if (x.library == "ucrtbase.dll") CoreOps::invoke(x,x.library,"_invalid_parameter_noinfo",{});
    return einval;
}

// ---- Characters and strings ----
struct Char { Dword value; std::size_t at, size; };
struct Text8 {
    std::string bytes;
    std::vector<Char> chars; // up to a lead byte without a trail byte, if any
    bool dangling{};

    Text8(const Page* p, std::string text) : bytes(std::move(text)) {
        for (std::size_t i = 0; i < bytes.size();) {
            const auto first = Byte(bytes[i]);
            if (!lead(p,first)) { chars.push_back({first,i++,1}); continue; }
            if (i+1 == bytes.size()) { dangling = true; return; }
            chars.push_back({Dword(first << 8 | Byte(bytes[i+1])),i,2});
            i += 2;
        }
    }
};
Text8 string(Context& x, unsigned index) { return {page(x),x.c.narrow(x.arg(index),1u << 24)}; }
Va signed_result(int value) { return Va(std::int64_t(value)); }

Dword fold(const Page* p, Dword c, bool up) {
    if (c < 256) return up ? (c >= 'a' && c <= 'z' ? c-32 : c) : c >= 'A' && c <= 'Z' ? c+32 : c;
    if (!japanese(p)) return c;
    if (up) return c >= 0x8281 && c <= 0x829a ? c-0x21 : c; // full-width Latin letters
    return c >= 0x8260 && c <= 0x8279 ? c+0x21 : c;
}
void append(std::string& out, Dword c) {
    if (c > 0xff) out.push_back(char(c >> 8));
    out.push_back(char(c));
}

Va get_page(Context& x) { const auto* p = page(x); return p ? p->id : 0; }
Va set_page(Context& x) {
    const int wanted = int(x.arg32(0));
    const Page* next = nullptr;
    const auto it = std::ranges::find_if(pages,[&](const Page& p) { return int(p.id) == wanted; });
    if (it != std::end(pages)) next = it;
    else if (wanted && (wanted < -4 || !(wanted < 0 || Dword(CoreOps::invoke(x,"kernel32.dll","IsValidCodePage",{Va(wanted)})))))
        return set_error(x,einval), signed_result(-1);
    const auto table = types(x);
    std::array<Byte,257> flags{};
    for (unsigned i = 0; i < 256; ++i) flags[i+1] = type_of(next,i);
    x.m.write(table,flags);
    with_state(x,[&](Multibyte& s) { s.page = next; return 0; });
    return 0;
}

// ---- Classification ----
enum class Kind { Alpha, Digit, Upper, Lower, Space, Punct, Alnum, Print, Graph };
bool classify(const Page* p, Dword c, Kind kind) {
    const bool wide = c > 0xff;
    const auto ascii = [&](auto low, auto high) { return c >= Dword(low) && c <= Dword(high); };
    const bool jp = japanese(p);
    const bool up = ascii('A','Z') || (jp && ascii(0x8260,0x8279));
    const bool low = ascii('a','z') || (jp && ascii(0x8281,0x829a));
    const bool digit = ascii('0','9') || (jp && ascii(0x824f,0x8258));
    const bool legal = wide && lead(p,c >> 8) && trail(p,c & 0xff);
    const bool space = c == ' ' || ascii(9,13) || (jp && c == 0x8140);
    switch (kind) {
    case Kind::Upper: return up;
    case Kind::Lower: return low;
    case Kind::Alpha: return up || low || (jp && ascii(0xa6,0xdf));
    case Kind::Digit: return digit;
    case Kind::Alnum: return up || low || digit || (jp && ascii(0xa6,0xdf));
    case Kind::Space: return space;
    case Kind::Punct:
        if (wide) return legal && jp && ascii(0x8141,0x81ac);
        return (ascii(0x21,0x7e) && !up && !low && !digit) || (jp && ascii(0xa1,0xa5));
    case Kind::Print: return wide ? legal : ascii(0x20,0x7e) || (jp && ascii(0xa1,0xdf));
    case Kind::Graph: return wide ? legal && !space : ascii(0x21,0x7e) || (jp && ascii(0xa1,0xdf));
    }
    return false;
}
template <Kind kind> Va is_kind(Context& x) { return classify(page(x),x.arg32(0),kind); }
template <Kind kind> Va is_byte_kind(Context& x) { return classify(page(x),x.arg32(0) & 0xff,kind); }
Va is_lead(Context& x) { return lead(page(x),x.arg32(0) & 0xff); }
Va is_trail(Context& x) { return trail(page(x),x.arg32(0) & 0xff); }
Va is_legal(Context& x) {
    const auto c = x.arg32(0);
    const auto* p = page(x);
    return c <= 0xffff && lead(p,c >> 8) && trail(p,c & 0xff);
}
Va is_symbol(Context& x) { const auto c = x.arg32(0); return japanese(page(x)) && c >= 0x8141 && c <= 0x81ac; }
Va is_hiragana(Context& x) { const auto c = x.arg32(0); return japanese(page(x)) && c >= 0x829f && c <= 0x82f1; }
Va is_katakana(Context& x) {
    const auto c = x.arg32(0);
    return japanese(page(x)) && c >= 0x8340 && c <= 0x8396 && c != 0x837f;
}
Va is_kana_byte(Context& x) { const auto c = x.arg32(0) & 0xff; return japanese(page(x)) && c >= 0xa1 && c <= 0xdf; }
// JIS level 0 is everything that is not kanji; levels 1 and 2 are kanji.
Va is_level(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x)) || !is_legal(x)) return 0;
    switch (x.name[7]) {
    case '0': return c < 0x889f;
    case '1': return c >= 0x889f && c <= 0x9872;
    default: return c >= 0x989f && c <= 0xeaa4;
    }
}

// The lead or trail position of `at` in the string at `start`; -1 when true.
Va position(Context& x) {
    const auto* p = page(x);
    const bool want_lead = x.name == "_ismbslead" || x.name == "_ismbslead_l";
    const auto target = x.arg(1);
    for (auto at = x.arg(0); at <= target;) {
        const auto first = x.m.read<Byte>(at);
        if (!first) return 0;
        const bool pair = lead(p,first);
        if (at == target) return pair && want_lead ? signed_result(-1) : 0;
        if (pair && at+1 == target) return want_lead ? 0 : signed_result(-1);
        if (pair && !x.m.read<Byte>(at+1)) return 0;
        at += pair ? 2 : 1;
    }
    return 0;
}
constexpr Va single = 0, is_a_lead = 1, is_a_trail = 2;
Va illegal() { return signed_result(-1); }
Va byte_type(Context& x) { // (byte, type of the byte before)
    const auto* p = page(x);
    const auto c = x.arg32(0) & 0xff;
    if (x.arg32(1) == is_a_lead) return trail(p,c) ? is_a_trail : illegal();
    if (lead(p,c)) return is_a_lead;
    return (c >= 0x20 && c <= 0x7e) || (japanese(p) && c >= 0xa1 && c <= 0xdf) ? single : illegal();
}
Va string_byte_type(Context& x) { // (string, offset)
    if (!x.arg(0)) return illegal();
    const auto* p = page(x);
    Va type = illegal();
    for (Va i = 0; i <= x.arg(1); ++i) {
        const auto c = x.m.read<Byte>(x.arg(0)+i);
        if (!c) return illegal();
        if (type == is_a_lead) type = trail(p,c) ? is_a_trail : illegal();
        else type = lead(p,c) ? is_a_lead : single;
    }
    return type;
}

// ---- Conversions between Japanese encodings ----
Va jis_to_ms(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x))) return c;
    const auto high = c >> 8, low = c & 0xff;
    if (high < 0x21 || high > 0x7e || low < 0x21 || low > 0x7e) return set_error(x,eilseq), 0;
    auto h = (high-0x21)/2+0x81;
    if (h > 0x9f) h += 0x40;
    const auto l = high & 1 ? low+(low > 0x5f ? 0x20 : 0x1f) : low+0x7e;
    return h << 8 | l;
}
Va ms_to_jis(Context& x) {
    const auto c = x.arg32(0);
    const auto* p = page(x);
    if (!japanese(p)) return c;
    const auto high = c >> 8, low = c & 0xff;
    if (c > 0xffff || !lead(p,high) || !trail(p,low) || high >= 0xf0) return set_error(x,eilseq), 0;
    const auto row = (high-(high < 0xe0 ? 0x81 : 0xc1))*2+0x21;
    if (low >= 0x9f) return (row+1) << 8 | (low-0x7e);
    return row << 8 | (low-(low >= 0x80 ? 0x20 : 0x1f));
}
Va to_hiragana(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x)) || c < 0x8340 || c > 0x8393 || c == 0x837f) return c;
    return c-(c < 0x837f ? 0xa1 : 0xa2);
}
Va to_katakana(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x)) || c < 0x829f || c > 0x82f1) return c;
    return c+(c < 0x82de ? 0xa1 : 0xa2);
}
constexpr std::array<std::uint16_t,95> full_width{ // 0x20 to 0x7e
    0x8140,0x8149,0x8168,0x8194,0x8190,0x8193,0x8195,0x8166,0x8169,0x816a,0x8196,0x817b,0x8143,0x817c,0x8144,0x815e,
    0x824f,0x8250,0x8251,0x8252,0x8253,0x8254,0x8255,0x8256,0x8257,0x8258,0x8146,0x8147,0x8183,0x8181,0x8184,0x8148,
    0x8197,0x8260,0x8261,0x8262,0x8263,0x8264,0x8265,0x8266,0x8267,0x8268,0x8269,0x826a,0x826b,0x826c,0x826d,0x826e,
    0x826f,0x8270,0x8271,0x8272,0x8273,0x8274,0x8275,0x8276,0x8277,0x8278,0x8279,0x816d,0x818f,0x816e,0x814f,0x8151,
    0x8165,0x8281,0x8282,0x8283,0x8284,0x8285,0x8286,0x8287,0x8288,0x8289,0x828a,0x828b,0x828c,0x828d,0x828e,0x828f,
    0x8290,0x8291,0x8292,0x8293,0x8294,0x8295,0x8296,0x8297,0x8298,0x8299,0x829a,0x816f,0x8162,0x8170,0x8150};
constexpr std::array<std::uint16_t,63> full_kana{ // half-width katakana 0xa1 to 0xdf
    0x8142,0x8175,0x8176,0x8141,0x8145,0x8392,0x8340,0x8342,0x8344,0x8346,0x8348,0x8383,0x8385,0x8387,0x8362,0x815b,
    0x8341,0x8343,0x8345,0x8347,0x8349,0x834a,0x834c,0x834e,0x8350,0x8352,0x8354,0x8356,0x8358,0x835a,0x835c,0x835e,
    0x8360,0x8363,0x8365,0x8367,0x8369,0x836a,0x836b,0x836c,0x836d,0x836e,0x8371,0x8374,0x8377,0x837a,0x837d,0x837e,
    0x8380,0x8381,0x8382,0x8384,0x8386,0x8388,0x8389,0x838a,0x838b,0x838c,0x838d,0x838f,0x8393,0x814a,0x814b};
Va widen_byte(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x))) return c;
    if (c >= 0x20 && c <= 0x7e) return full_width[c-0x20];
    return c >= 0xa1 && c <= 0xdf ? full_kana[c-0xa1] : c;
}
Va narrow_char(Context& x) {
    const auto c = x.arg32(0);
    if (!japanese(page(x))) return c;
    if (const auto it = std::ranges::find(full_width,c); it != full_width.end()) return 0x20+Va(it-full_width.begin());
    if (const auto it = std::ranges::find(full_kana,c); it != full_kana.end()) return 0xa1+Va(it-full_kana.begin());
    // Hiragana shares the half-width katakana, which have no small ka and ke.
    if (c >= 0x829f && c <= 0x82f1) {
        const auto same = 0x8340+c-0x829f;
        const auto it = std::ranges::find(full_kana,same+(same >= 0x837f));
        return it == full_kana.end() ? c : 0xa1+Va(it-full_kana.begin());
    }
    if (c == 0x8395 || c == 0x8396) return c == 0x8395 ? 0xb6 : 0xb9;
    return c;
}
Va change_case(Context& x) { return fold(page(x),x.arg32(0),x.name.find("upper") != x.name.npos); }

// ---- Moving through a string ----
unsigned width(Context& x, const Page* p, Va at) {
    return lead(p,x.m.read<Byte>(at)) && x.m.read<Byte>(at+1) ? 2 : 1;
}
Va char_width(Context& x) { return width(x,page(x),x.arg(0)); }
Va next_char(Context& x) { return x.arg(0)+width(x,page(x),x.arg(0)); }
Va previous_char(Context& x) { // (start, current)
    const auto start = x.arg(0), current = x.arg(1);
    if (!start || !current) return invalid(x), 0;
    if (start >= current) return 0;
    const auto* p = page(x);
    Va at = start;
    for (;;) {
        const auto next = at+width(x,p,at);
        if (next >= current) return at;
        at = next;
    }
}
Va char_value(Context& x) {
    const auto first = x.m.read<Byte>(x.arg(0));
    return width(x,page(x),x.arg(0)) == 2 ? Va(first) << 8 | x.m.read<Byte>(x.arg(0)+1) : first;
}
Va skip_chars(Context& x) { // (string, count)
    if (!x.arg(0)) return 0;
    const auto text = string(x,0);
    const auto count = std::min<Va>(x.arg(1),text.chars.size());
    return x.arg(0)+(count ? text.chars[count-1].at+text.chars[count-1].size : 0);
}
Va length(Context& x) { return string(x,0).chars.size(); }
Va bounded_length(Context& x) { // (string, bytes)
    const auto* p = page(x);
    Va count = 0;
    for (Va i = 0; i < x.arg(1); ++i) {
        const auto first = x.m.read<Byte>(x.arg(0)+i);
        if (!first) return count;
        if (lead(p,first) && i+1 < x.arg(1)) {
            if (!x.m.read<Byte>(x.arg(0)+i+1)) return count;
            ++i;
        }
        ++count;
    }
    return x.arg(1);
}
Va locale_length(Context& x) { // characters of the locale's code page, UTF-8 or single-byte
    if (!x.arg(0)) return invalid(x), ~Va{};
    return x.c.narrow(x.arg(0),1u << 24).size();
}
Va count_in_bytes(Context& x) { // _mbsnccnt: characters in the first n bytes
    const auto text = string(x,0);
    Va count = 0;
    for (const auto& c : text.chars) count += c.at+c.size <= x.arg(1);
    return count;
}
Va bytes_in_count(Context& x) { // _mbsnbcnt: bytes of the first n characters
    const auto text = string(x,0);
    const auto count = std::min<Va>(x.arg(1),text.chars.size());
    return count ? text.chars[count-1].at+text.chars[count-1].size : 0;
}

// ---- Searching ----
Va find_char(Context& x) { // (string, character)
    if (!x.arg(0)) return invalid(x), 0;
    const auto text = string(x,0);
    const auto wanted = x.arg32(1);
    if (!wanted) return x.arg(0)+(text.dangling ? text.bytes.size()-1 : text.bytes.size());
    const bool last = x.name.starts_with("_mbsr");
    Va found = 0;
    for (const auto& c : text.chars)
        if (c.value == wanted) { found = x.arg(0)+c.at; if (!last) break; }
    return found;
}
Va find_string(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return invalid(x), 0;
    const auto text = string(x,0), wanted = string(x,1);
    if (wanted.chars.empty()) return x.arg(0);
    const auto it = std::search(text.chars.begin(),text.chars.end(),wanted.chars.begin(),wanted.chars.end(),
                                [](const Char& a, const Char& b) { return a.value == b.value; });
    return it == text.chars.end() ? 0 : x.arg(0)+it->at;
}
// The first character that is, or is not, in the set. A set that ends in a
// lead byte ends before it.
const Char* first_in_set(const Text8& text, const Text8& set, bool wanted) {
    for (const auto& c : text.chars) {
        const bool in = std::ranges::any_of(set.chars,[&](const Char& s) { return s.value == c.value; });
        if (in == wanted) return &c;
    }
    return nullptr;
}
Va span(Context& x) { // _mbsspn, _mbscspn: a length in bytes
    const auto text = string(x,0), set = string(x,1);
    const auto* stop = first_in_set(text,set,x.name.starts_with("_mbsc"));
    return stop ? stop->at : text.bytes.size();
}
Va find_in_set(Context& x) { // _mbspbrk, _mbsspnp: a pointer or null
    if (!x.arg(0) || !x.arg(1)) return invalid(x), 0;
    const auto text = string(x,0), set = string(x,1);
    const auto* stop = first_in_set(text,set,x.name.starts_with("_mbsp"));
    return stop ? x.arg(0)+stop->at : 0;
}

// ---- Comparing ----
int compare(const Page* p, const std::vector<Char>& a, const std::vector<Char>& b, bool ignore_case) {
    for (std::size_t i = 0;; ++i) {
        const auto left = i < a.size() ? a[i].value : 0, right = i < b.size() ? b[i].value : 0;
        const auto l = ignore_case ? fold(p,left,false) : left, r = ignore_case ? fold(p,right,false) : right;
        if (l != r) return l < r ? -1 : 1;
        if (!left) return 0;
    }
}
constexpr int nlscmp_error = 0x7fffffff;
// (a, b[, count]): "nb" counts bytes and "n" characters; "i" ignores case.
Va compare_strings(Context& x) {
    auto name = x.name.substr(4); // after "_mbs"
    const bool counted = name.starts_with('n'), in_bytes = name.starts_with("nb");
    name.remove_prefix(in_bytes ? 2 : counted);
    const bool ignore_case = name.starts_with('i');
    if (counted && !x.arg(2)) return 0;
    if (!x.arg(0) || !x.arg(1)) return invalid(x), nlscmp_error;
    const auto limited = [&](unsigned index) {
        // Bounded strings need no NUL within the count.
        std::string bytes;
        const Va most = !counted ? ~Va{} : in_bytes ? x.arg(2) : x.arg(2) > ~Va{}/2 ? ~Va{} : 2*x.arg(2);
        for (Va i = 0; i < most; ++i) {
            const auto c = x.m.read<char>(x.arg(index)+i);
            if (!c) break;
            bytes.push_back(c);
        }
        Text8 text(page(x),std::move(bytes));
        if (counted && !in_bytes && text.chars.size() > x.arg(2)) text.chars.resize(x.arg(2));
        return text;
    };
    return signed_result(compare(page(x),limited(0).chars,limited(1).chars,ignore_case));
}

// ---- Changing strings in place ----
Va put_back(Context& x, const std::string& bytes) {
    x.m.write(x.arg(0),bytes.data(),bytes.size());
    return x.arg(0);
}
Va reverse(Context& x) {
    if (!x.arg(0)) return invalid(x), 0;
    const auto text = string(x,0);
    std::string out;
    for (auto it = text.chars.rbegin(); it != text.chars.rend(); ++it) append(out,it->value);
    if (text.dangling) out.push_back(text.bytes.back());
    return put_back(x,out);
}
std::string recase(const Page* p, const Text8& text, bool up) {
    std::string out;
    for (const auto& c : text.chars) append(out,fold(p,c.value,up));
    if (text.dangling) out.push_back(text.bytes.back());
    return out;
}
Va recase_string(Context& x) {
    if (!x.arg(0)) return invalid(x), 0;
    return put_back(x,recase(page(x),string(x,0),x.name.starts_with("_mbsu")));
}
// Read a string that must end within `size` bytes; null when it does not.
std::optional<std::string> terminated(Context& x, Va at, Va size) {
    std::string out;
    for (Va i = 0; i < size; ++i) {
        const auto c = x.m.read<char>(at+i);
        if (!c) return out;
        out.push_back(c);
    }
    return std::nullopt;
}
Va recase_checked(Context& x) { // (string, size)
    if (!x.arg(0) && !x.arg(1)) return 0;
    const auto text = x.arg(0) ? terminated(x,x.arg(0),x.arg(1)) : std::nullopt;
    if (!text) {
        if (x.arg(0) && x.arg(1)) x.m.write<char>(x.arg(0),0);
        return invalid(x);
    }
    const auto* p = page(x);
    put_back(x,recase(p,{p,*text},x.name.starts_with("_mbsu")));
    return 0;
}
Va fill(Context& x) { // _mbsset(string, c), _mbsnset(string, c, characters), _mbsnbset(string, c, bytes)
    if (!x.arg(0)) return invalid(x), 0;
    const auto text = string(x,0);
    const auto c = x.arg32(1);
    const bool bytes = x.name.starts_with("_mbsnb"), counted = bytes || x.name.starts_with("_mbsn");
    std::size_t room = counted && bytes ? std::min<Va>(x.arg(2),text.bytes.size()) : text.bytes.size();
    if (counted && !bytes) {
        const auto count = std::min<Va>(x.arg(2),text.chars.size());
        room = count ? text.chars[count-1].at+text.chars[count-1].size : 0;
    }
    std::string out;
    const std::size_t size = c > 0xff ? 2 : 1;
    while (out.size()+size <= room) append(out,c);
    out.resize(room,' '); // half of a double-byte character does not fit
    return put_back(x,out);
}

// ---- Copying ----
// The part of a source string that a count allows, and whether its last
// byte was a lead byte that had to go.
struct Part { std::string bytes; bool cut{}; std::size_t used{}; };
Part part(Context& x, const Page* p, Va source, Va count, bool in_bytes) {
    Part out;
    for (Va n = 0, at = source; n < count;) {
        const auto first = x.m.read<Byte>(at);
        if (!first) break;
        if (!lead(p,first)) {
            out.bytes.push_back(char(first));
            ++at, ++n;
        } else {
            const auto second = in_bytes && n+1 == count ? Byte{} : x.m.read<Byte>(at+1);
            if (!second) { out.cut = true; out.used = n+1; return out; }
            out.bytes.push_back(char(first));
            out.bytes.push_back(char(second));
            at += 2;
            n += in_bytes ? 2 : 1;
        }
        out.used = n;
    }
    return out;
}
Va copy(Context& x) { // _mbsncpy(out, source, characters), _mbsnbcpy(out, source, bytes)
    const bool in_bytes = x.name.starts_with("_mbsnb");
    const auto count = x.arg(2);
    if (!count) return x.arg(0);
    if (!x.arg(0) || !x.arg(1)) return invalid(x), 0;
    const auto text = part(x,page(x),x.arg(1),count,in_bytes);
    auto bytes = text.bytes;
    if (in_bytes) bytes.resize(count);
    else bytes.resize(bytes.size()+(text.cut ? 2 : 0)+(count-text.used));
    x.m.write(x.arg(0),bytes.data(),bytes.size());
    return x.arg(0);
}
Va concatenate(Context& x) { // _mbsncat, _mbsnbcat
    if (!x.arg(2)) return x.arg(0);
    if (!x.arg(0) || !x.arg(1)) return invalid(x), 0;
    const auto head = string(x,0);
    const auto end = x.arg(0)+(head.dangling ? head.bytes.size()-1 : head.bytes.size());
    const auto text = part(x,page(x),x.arg(1),x.arg(2),x.name.starts_with("_mbsnb"));
    x.m.write(end,text.bytes.c_str(),text.bytes.size()+1);
    return x.arg(0);
}
Va plain_copy(Context& x) {
    const auto text = x.c.narrow(x.arg(1),1u << 24);
    const auto at = x.arg(0)+(x.name == "_mbscat" ? x.c.narrow(x.arg(0),1u << 24).size() : 0);
    x.m.write(at,text.c_str(),text.size()+1);
    return x.arg(0);
}
Va duplicate(Context& x) { return CoreOps::invoke(x,x.library,"_strdup",{x.arg(0)}); }
constexpr Va truncate = ~Va{}; // _TRUNCATE
// (out, size, source[, count]): an error code. The empty string replaces the
// output on failure, and a lone lead byte is dropped with EILSEQ.
Va checked_copy(Context& x) {
    const bool append_to = x.name.find("cat") != x.name.npos, counted = x.name.starts_with("_mbsn"),
               in_bytes = x.name.starts_with("_mbsnb");
    const auto out = x.arg(0), size = x.arg(1), source = x.arg(2);
    const auto count = counted ? x.arg(3) : ~Va{};
    const bool truncating = counted && count == truncate;
    if (counted && !count && !out && !size) return 0;
    if (!out || !size) return invalid(x);
    const auto* p = page(x);
    std::size_t start = 0;
    bool broken = false;
    if (append_to) {
        const auto head = terminated(x,out,size);
        if (!head) { x.m.write<char>(out,0); return invalid(x); }
        const Text8 text(p,*head);
        broken = text.dangling;
        start = head->size()-(broken ? 1 : 0);
    }
    if (!source) {
        if (counted && !count) { if (!append_to) x.m.write<char>(out,0); return 0; }
        x.m.write<char>(out,0);
        return invalid(x);
    }
    const auto text = part(x,p,source,truncating ? ~Va{} : count,in_bytes && !truncating);
    // A count only bounds the characters taken; a lead byte cut by it is not an error.
    if (text.cut && (!in_bytes || !counted || truncating || text.used < count)) broken = true;
    auto bytes = text.bytes;
    if (start+bytes.size()+1 > size) {
        const auto room = size-start-1;
        const Text8 whole(p,bytes);
        std::size_t fits = 0;
        for (const auto& c : whole.chars) if (c.at+c.size <= room) fits = c.at+c.size;
        bytes.resize(truncating ? fits : room+1);
        x.m.write(out+start,bytes.c_str(),bytes.size()+(truncating ? 1 : 0));
        if (truncating) return 80; // STRUNCATE
        x.m.write<char>(out,0);
        set_error(x,erange);
        if (x.library == "ucrtbase.dll") CoreOps::invoke(x,x.library,"_invalid_parameter_noinfo",{});
        return erange;
    }
    x.m.write(out+start,bytes.c_str(),bytes.size()+1);
    return broken ? set_error(x,eilseq) : 0;
}
Va copy_char(Context& x) { // _mbccpy(out, in)
    const auto size = width(x,page(x),x.arg(1));
    std::array<Byte,2> bytes{};
    x.m.read(x.arg(1),bytes.data(),size);
    x.m.write(x.arg(0),bytes.data(),size);
    return 0;
}
Va copy_char_checked(Context& x) { // _mbccpy_s(out, size, copied*, in)
    if (x.arg(2)) x.m.write<Dword>(x.arg(2),0);
    if (!x.arg(0) || !x.arg(1)) return invalid(x);
    if (!x.arg(3)) { x.m.write<char>(x.arg(0),0); return invalid(x); }
    const auto* p = page(x);
    const auto first = x.m.read<Byte>(x.arg(3));
    if (lead(p,first) && !x.m.read<Byte>(x.arg(3)+1)) {
        x.m.write<char>(x.arg(0),0);
        if (x.arg(2)) x.m.write<Dword>(x.arg(2),1);
        return set_error(x,eilseq);
    }
    const auto size = width(x,p,x.arg(3));
    if (size > x.arg(1)) { x.m.write<char>(x.arg(0),0); return set_error(x,erange); }
    std::array<Byte,2> bytes{};
    x.m.read(x.arg(3),bytes.data(),size);
    x.m.write(x.arg(0),bytes.data(),size);
    if (x.arg(2)) x.m.write<Dword>(x.arg(2),size);
    return 0;
}

// ---- Tokens ----
Va token(Context& x, Va start, Va delimiters, const auto& save) {
    const auto* p = page(x);
    const Text8 set(p,x.c.narrow(delimiters,1u << 20)), text(p,x.c.narrow(start,1u << 24));
    const auto in_set = [&](const Char& c) { return std::ranges::any_of(set.chars,[&](const Char& s) { return s.value == c.value; }); };
    const auto first = std::ranges::find_if_not(text.chars,in_set);
    if (first == text.chars.end()) { save(start+text.bytes.size()); return 0; }
    const auto last = std::find_if(first,text.chars.end(),in_set);
    if (last == text.chars.end()) save(start+text.bytes.size());
    else {
        constexpr std::array<char,2> zeros{};
        x.m.write(start+last->at,zeros.data(),last->size);
        save(start+last->at+last->size);
    }
    return start+first->at;
}
Va next_token(Context& x) { // (string or null, delimiters)
    const auto thread = x.t.cpu.gs_base;
    auto start = x.arg(0);
    if (!start) start = with_state(x,[&](Multibyte& s) { return s.tokens[thread]; });
    if (!start) return 0;
    return token(x,start,x.arg(1),[&](Va at) { with_state(x,[&](Multibyte& s) { s.tokens[thread] = at; return 0; }); });
}
Va next_token_checked(Context& x) { // (string or null, delimiters, context*)
    if (!x.arg(1) || !x.arg(2)) return invalid(x), 0;
    const auto start = x.arg(0) ? x.arg(0) : x.m.read<Va>(x.arg(2));
    if (!start) return invalid(x), 0;
    return token(x,start,x.arg(1),[&](Va at) { x.m.write(x.arg(2),at); });
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::crt_multibyte() {
#define L(name, handler) {C,name,handler}, {C,name "_l",handler}
    static constexpr Entry entries[]{
        {C,"_getmbcp",get_page}, {C,"_setmbcp",set_page}, {C,"__p__mbctype",types},
        L("_ismbblead",is_lead), L("_ismbbtrail",is_trail), L("_ismbslead",position), L("_ismbstrail",position),
        L("_ismbcalpha",is_kind<Kind::Alpha>), L("_ismbcdigit",is_kind<Kind::Digit>), L("_ismbcupper",is_kind<Kind::Upper>),
        L("_ismbclower",is_kind<Kind::Lower>), L("_ismbcspace",is_kind<Kind::Space>), L("_ismbcpunct",is_kind<Kind::Punct>),
        L("_ismbcalnum",is_kind<Kind::Alnum>), L("_ismbcprint",is_kind<Kind::Print>), L("_ismbcgraph",is_kind<Kind::Graph>),
        L("_ismbbalpha",is_byte_kind<Kind::Alpha>), L("_ismbbalnum",is_byte_kind<Kind::Alnum>),
        L("_ismbbpunct",is_byte_kind<Kind::Punct>), L("_ismbbprint",is_byte_kind<Kind::Print>),
        L("_ismbbgraph",is_byte_kind<Kind::Graph>), L("_ismbbkana",is_kana_byte),
        L("_ismbclegal",is_legal), L("_ismbcsymbol",is_symbol), L("_ismbchira",is_hiragana), L("_ismbckata",is_katakana),
        L("_ismbcl0",is_level), L("_ismbcl1",is_level), L("_ismbcl2",is_level),
        L("_mbbtype",byte_type), L("_mbsbtype",string_byte_type),
        L("_mbcjistojms",jis_to_ms), L("_mbcjmstojis",ms_to_jis), L("_mbctohira",to_hiragana), L("_mbctokata",to_katakana),
        L("_mbbtombc",widen_byte), L("_mbctombb",narrow_char), L("_mbctolower",change_case), L("_mbctoupper",change_case),
        L("_mbclen",char_width), L("_mbsinc",next_char), L("_mbsdec",previous_char), L("_mbsnextc",char_value),
        L("_mbsninc",skip_chars), L("_mbslen",length), L("_mbsnlen",bounded_length), L("_mbstrlen",locale_length),
        L("_mbsnccnt",count_in_bytes), L("_mbsnbcnt",bytes_in_count),
        L("_mbschr",find_char), L("_mbsrchr",find_char), L("_mbsstr",find_string), L("_mbsspn",span), L("_mbscspn",span),
        L("_mbspbrk",find_in_set), L("_mbsspnp",find_in_set),
        L("_mbscmp",compare_strings), L("_mbsicmp",compare_strings), L("_mbsncmp",compare_strings),
        L("_mbsnicmp",compare_strings), L("_mbsnbcmp",compare_strings), L("_mbsnbicmp",compare_strings),
        L("_mbscoll",compare_strings), L("_mbsicoll",compare_strings), L("_mbsncoll",compare_strings),
        L("_mbsnicoll",compare_strings), L("_mbsnbcoll",compare_strings), L("_mbsnbicoll",compare_strings),
        L("_mbsrev",reverse), L("_mbslwr",recase_string), L("_mbsupr",recase_string),
        L("_mbslwr_s",recase_checked), L("_mbsupr_s",recase_checked),
        L("_mbsset",fill), L("_mbsnset",fill), L("_mbsnbset",fill),
        L("_mbsncpy",copy), L("_mbsnbcpy",copy), L("_mbsncat",concatenate), L("_mbsnbcat",concatenate),
        {C,"_mbscpy",plain_copy}, {C,"_mbscat",plain_copy}, {C,"_mbsdup",duplicate},
        L("_mbscpy_s",checked_copy), L("_mbsncpy_s",checked_copy), L("_mbsnbcpy_s",checked_copy),
        L("_mbscat_s",checked_copy), L("_mbsncat_s",checked_copy), L("_mbsnbcat_s",checked_copy),
        L("_mbccpy",copy_char), L("_mbccpy_s",copy_char_checked), L("_mbstok",next_token), L("_mbstok_s",next_token_checked),
    };
#undef L
    return entries;
}

} // namespace transmute::win64
