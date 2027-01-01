#include "win64/runtime/collation.hpp"

#include "win64/runtime/files.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <unicode/utypes.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

// The macOS SDK ships only some headers of its ICU library.
extern "C" {
struct UCollator;
UCollator* ucol_open(const char*, UErrorCode*);
void ucol_setAttribute(UCollator*, int, int, UErrorCode*);
std::int32_t ucol_getSortKey(const UCollator*, const char16_t*, std::int32_t, std::uint8_t*, std::int32_t);
}

// CompareString documents a "word sort": hyphens and apostrophes only decide
// between texts that are otherwise equal, and symbols come before digits and
// digits before letters. The weights of everything but those characters are
// the ones of the host's Unicode collation.
namespace transmute::win64::collation {
namespace {

TM_FUNCTION(libicucore.A, ucol_open);
TM_FUNCTION(libicucore.A, ucol_setAttribute);
TM_FUNCTION(libicucore.A, ucol_getSortKey);

using Text = std::u16string;
using View = std::u16string_view;

// ASCII symbols in the order of the word sort.
constexpr View symbols = u" \t\n\v\f\r!\"#$%&()*,./:;?@[\\]^_`{|}~+<=>";

constexpr char16_t hyphens[]{0x2d, 0xff0d, 0xfe63, 0x207b, 0x208b, 0x2010, 0x58a, 0x2011, 0x2012, 0x2013,
                             0xfe32, 0xfe58, 0x2014, 0xfe31, 0x2015, 0x2027, 0x301c, 0x3030};
constexpr char16_t apostrophes[]{0x27, 0xff07, 0x7f4, 0x7f5};

// Compile-time ASCII tables (zero global constructors, zero runtime init guards).
constexpr auto ascii_weights = [] {
    std::array<std::uint8_t, 128> all{};
    for (std::size_t i = 0; i < symbols.size(); ++i) all[symbols[i]] = static_cast<std::uint8_t>(0x80 + i);
    for (unsigned i = 0; i < 10; ++i) all['0' + i] = static_cast<std::uint8_t>(0xb0 + i);
    for (unsigned i = 0; i < 26; ++i) all['a' + i] = all['A' + i] = static_cast<std::uint8_t>(0xc0 + i);
    return all;
}();

constexpr auto ascii_aside = [] {
    std::array<std::uint8_t, 128> table{};
    for (unsigned ch = 1; ch < 0x20; ++ch)
        if (ch < 9 || ch > 13) table[ch] = static_cast<std::uint8_t>(ch + 2);
    table[0x27] = 0x50; // apostrophes[0]
    table[0x2d] = 0x60; // hyphens[0]
    table[0x7f] = 0x22;
    return table;
}();

constexpr auto ascii_symbol_weight = [] {
    std::array<std::uint8_t, 128> table{};
    for (std::size_t i = 0; i < symbols.size(); ++i) table[symbols[i]] = static_cast<std::uint8_t>(0x80 + i);
    return table;
}();

// The weight of a character the word sort sets aside, or 0.
std::uint8_t aside(char16_t ch) {
    if (ch < 0x80) return ascii_aside[ch];
    if (ch <= 0x9f) return static_cast<std::uint8_t>(ch - 0x7f + 0x22);
    if (const auto at = std::ranges::find(apostrophes, ch); at != std::end(apostrophes))
        return static_cast<std::uint8_t>(0x50 + (at - apostrophes));
    if (const auto at = std::ranges::find(hyphens, ch); at != std::end(hyphens))
        return static_cast<std::uint8_t>(0x60 + (at - hyphens));
    return 0;
}

bool ignorable(char16_t ch) {
    return !ch || ch == 0xad || ch == 0x640 || (ch >= 0x2060 && ch <= 0x2064) || ch >= 0xfff0;
}

View expansion(char16_t ch) {
    switch (ch) {
    case 0xc6: return u"AE";
    case 0xe6: return u"ae";
    case 0xdf: return u"ss";
    case 0x152: return u"OE";
    case 0x153: return u"oe";
    case 0x132: return u"IJ";
    case 0x133: return u"ij";
    case 0xfb00: return u"ff";
    case 0xfb01: return u"fi";
    case 0xfb02: return u"fl";
    case 0xfb03: return u"ffi";
    case 0xfb04: return u"ffl";
    case 0x5f0: return u"\u05d5\u05d5";
    default: return {};
    }
}

constexpr bool hiragana(char16_t ch) { return (ch >= 0x3041 && ch <= 0x3096) || ch == 0x309d || ch == 0x309e; }
constexpr bool katakana(char16_t ch) { return (ch >= 0x30a1 && ch <= 0x30fe) || (ch >= 0x31f0 && ch <= 0x31ff); }
constexpr bool half_width(char16_t ch) { return ch >= 0xff61 && ch <= 0xffdc; }

// The full size letter of a small Katakana letter.
char16_t full_size(char16_t ch) {
    constexpr View small = u"\u30a1\u30a3\u30a5\u30a7\u30a9\u30c3\u30e3\u30e5\u30e7\u30ee\u30f5\u30f6";
    constexpr View large = u"\u30a2\u30a4\u30a6\u30a8\u30aa\u30c4\u30e4\u30e6\u30e8\u30ef\u30ab\u30b1";
    constexpr View extended = u"\u30af\u30b7\u30b9\u30c8\u30cc\u30cf\u30d2\u30d5\u30d8\u30db\u30e0\u30e9\u30ea\u30eb\u30ec\u30ed";
    if (ch >= 0x31f0 && ch <= 0x31ff) return extended[ch - 0x31f0];
    const auto at = small.find(ch);
    return at == View::npos ? ch : large[at];
}

using String = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>, decltype(&CFRelease)>;

template<typename Change> Text changed(View text, Change&& change) {
    String value(CFStringCreateMutable(nullptr, 0), CFRelease);
    if (!value) throw FileError(8, "cannot allocate collation text");
    CFStringAppendCharacters(value.get(), reinterpret_cast<const UniChar*>(text.data()), CFIndex(text.size()));
    change(value.get());
    Text result(std::size_t(CFStringGetLength(value.get())), 0);
    CFStringGetCharacters(value.get(), CFRangeMake(0, CFIndex(result.size())), reinterpret_cast<UniChar*>(result.data()));
    return result;
}

std::string host_name(std::string_view locale) {
    if (locale.empty() || locale == "en-US") return "en_US";
    const auto suffix = locale.find('_');
    std::string name(locale.substr(0, suffix));
    std::ranges::replace(name, '-', '_');
    if (name.empty()) return "en_US";
    constexpr std::pair<std::string_view, std::string_view> orders[]{
        {"phoneb", "phonebook"}, {"tradnl", "traditional"}, {"stroke", "stroke"}, {"pronun", "zhuyin"}, {"radstr", "unihan"},
    };
    if (suffix != std::string_view::npos)
        for (const auto& [windows, host] : orders)
            if (locale.substr(suffix + 1) == windows) return name + "@collation=" + std::string(host);
    return name;
}

// Collators are kept. A sort key may be made on any thread.
const UCollator* collator(const std::string& name, bool numbers) {
    struct Key {
        std::string name;
        bool numbers{};
        bool operator<(const Key& o) const {
            return numbers != o.numbers ? numbers < o.numbers : name < o.name;
        }
    };
    struct KeyView {
        std::string_view name;
        bool numbers{};
    };
    struct Compare {
        using is_transparent = void;
        bool operator()(const Key& a, const Key& b) const { return a < b; }
        bool operator()(const Key& a, const KeyView& b) const {
            return a.numbers != b.numbers ? a.numbers < b.numbers : a.name < b.name;
        }
        bool operator()(const KeyView& a, const Key& b) const {
            return a.numbers != b.numbers ? a.numbers < b.numbers : a.name < b.name;
        }
    };
    static std::mutex mutex;
    static std::map<Key, UCollator*, Compare> known;
    std::lock_guard lock(mutex);
    if (const auto it = known.find(KeyView{name, numbers}); it != known.end()) return it->second;
    // Values of the public unicode/ucol.h.
    enum { french = 0, alternate = 1, case_level = 3, strength = 5, numeric = 7 };
    enum { tertiary = 2, on = 17, non_ignorable = 21 };
    UErrorCode status = U_ZERO_ERROR;
    const auto created = ucol_open(name.c_str(), &status);
    if (U_FAILURE(status)) throw FileError(8, "cannot create a collator");
    ucol_setAttribute(created, strength, tertiary, &status);
    ucol_setAttribute(created, alternate, non_ignorable, &status);
    ucol_setAttribute(created, case_level, on, &status);
    if (numbers) ucol_setAttribute(created, numeric, on, &status);
    if (name.starts_with("fr")) ucol_setAttribute(created, french, on, &status);
    if (U_FAILURE(status)) throw FileError(1359, "cannot set up a collator");
    known.emplace(Key{name, numbers}, created);
    return created;
}

using Levels = std::array<std::string, 4>; // weights, diacritics, case, presentation

// A host key is these levels, separated by 1 and ended by 0.
void append(Levels& levels, const UCollator* order, View text) {
    std::array<std::uint8_t, 512> local;
    std::vector<std::uint8_t> large;
    const auto count = std::int32_t(text.size());
    std::uint8_t* ptr = local.data();
    std::size_t cap = local.size();
    const std::size_t estimate = text.size() * 6 + 32;
    if (estimate > cap) {
        large.resize(estimate);
        ptr = large.data();
        cap = large.size();
    }
    auto size = std::size_t(ucol_getSortKey(order, text.data(), count, ptr, std::int32_t(cap)));
    if (size > cap) {
        large.resize(size);
        ptr = large.data();
        size = std::size_t(ucol_getSortKey(order, text.data(), count, ptr, std::int32_t(size)));
    }
    if (!size) throw FileError(1359, "no collation key");
    std::size_t level = 0;
    for (std::size_t i = 0; i + 1 < size; ++i) {
        if (ptr[i] != 1) levels[level] += static_cast<char>(ptr[i]);
        else if (++level == levels.size()) break;
    }
}

struct Aside {
    std::size_t position{};
    std::uint8_t weight{};
    bool operator==(const Aside&) const = default;
};

struct AsideList {
    std::array<Aside, 32> local;
    std::vector<Aside> overflow;
    std::size_t count{};

    void push(Aside value) {
        if (overflow.empty()) {
            if (count < local.size()) { local[count++] = value; return; }
            overflow.reserve(local.size() * 2);
            overflow.assign(local.begin(), local.end());
        }
        overflow.push_back(value);
        ++count;
    }
    std::size_t size() const { return count; }
    const Aside& operator[](std::size_t i) const { return overflow.empty() ? local[i] : overflow[i]; }
};

constexpr bool plain(char16_t ch) { return ch < 0x80; }

bool all_plain(View text) {
    const char16_t* p = text.data();
    std::size_t n = text.size();
    while (n >= 4) {
        std::uint64_t w;
        std::memcpy(&w, p, sizeof(w));
        if (w & 0xff80ff80ff80ff80ull) return false;
        p += 4;
        n -= 4;
    }
    for (std::size_t i = 0; i < n; ++i)
        if (p[i] >= 0x80) return false;
    return true;
}

// ASCII needs no host collation: every character has one weight, and only
// letters have a case.
int compare_plain(View a, View b, std::uint32_t flags) {
    // Identical ASCII prefixes contribute identical weights, case, and aside
    // entries on both sides and cancel out completely.
    const std::size_t min_len = std::min(a.size(), b.size());
    std::size_t prefix = 0;
    while (prefix + 4 <= min_len) {
        std::uint64_t wa, wb;
        std::memcpy(&wa, a.data() + prefix, sizeof(wa));
        std::memcpy(&wb, b.data() + prefix, sizeof(wb));
        if (wa != wb) break;
        prefix += 4;
    }
    while (prefix < min_len && a[prefix] == b[prefix]) ++prefix;
    a.remove_prefix(prefix);
    b.remove_prefix(prefix);

    struct Reader {
        View text;
        std::uint32_t flags;
        std::size_t at{}, kept{};
        AsideList special{};
        unsigned next(bool& upper) {
            while (at < text.size()) {
                const auto ch = text[at++];
                if (!ch) continue;
                unsigned weight = ascii_weights[ch];
                if (weight < 0xb0 && (flags & ignore_symbols)) continue;
                if (!weight) {
                    weight = ascii_aside[ch];
                    if (!(flags & string_sort)) {
                        special.push({kept, static_cast<std::uint8_t>(weight)});
                        continue;
                    }
                }
                ++kept;
                upper = ch >= 'A' && ch <= 'Z';
                return weight;
            }
            return 0;
        }
    };
    Reader left{a, flags}, right{b, flags};
    int by_case = 0;
    for (;;) {
        bool upper_left = false, upper_right = false;
        const auto x = left.next(upper_left), y = right.next(upper_right);
        if (x != y) return x < y ? -1 : 1;
        if (!x) break;
        if (!by_case) by_case = int(upper_left) - int(upper_right);
    }
    if (by_case && !(flags & (ignore_case | linguistic_ignore_case))) return by_case;
    const auto common = std::min(left.special.size(), right.special.size());
    for (std::size_t i = 0; i < common; ++i) {
        const auto& x = left.special[i];
        const auto& y = right.special[i];
        if (x == y) continue;
        return x.position != y.position ? (x.position < y.position ? -1 : 1) : x.weight < y.weight ? -1 : 1;
    }
    return int(left.special.size() > common) - int(right.special.size() > common);
}

} // namespace

bool symbol(char16_t ch) {
    if (plain(ch)) return ch && !((ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'z'));
    if (aside(ch)) return true;
    for (const auto set : {kCFCharacterSetPunctuation, kCFCharacterSetSymbol, kCFCharacterSetWhitespaceAndNewline})
        if (CFCharacterSetIsCharacterMember(CFCharacterSetGetPredefined(set), ch)) return true;
    return false;
}

std::string key(View source, std::uint32_t flags, std::string_view locale) {
    Text text(source);
    const auto name = host_name(locale);
    if (flags & (ignore_case | linguistic_ignore_case)) {
        if (flags & linguistic_casing)
            text = changed(text, [&](CFMutableStringRef value) {
                const auto id = CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingASCII);
                const auto rules = CFLocaleCreate(nullptr, id);
                CFStringLowercase(value, rules);
                CFRelease(rules);
                CFRelease(id);
            });
        else text = fold_case(text);
    }
    const bool accents = !(flags & (ignore_accents | linguistic_ignore_accents));
    const bool strings = (flags & string_sort) != 0;
    if (!accents && !all_plain(text))
        text = changed(text, [](CFMutableStringRef value) {
            CFStringTransform(value, nullptr, kCFStringTransformStripCombiningMarks, false);
        });

    Levels levels;
    std::string kinds, widths, special;
    Text run;
    bool japanese = false;
    std::size_t kept = 0;
    const auto order = collator(name, (flags & digits_as_numbers) != 0);
    auto end_run = [&] {
        if (!run.empty()) append(levels, order, run);
        run.clear();
    };
    auto add = [&](char16_t ch, bool full) {
        if (hiragana(ch) || katakana(ch) || !full) {
            japanese = true;
            kinds += hiragana(ch) && !(flags & ignore_kana_type) ? 3 : 2;
            widths += full && !(flags & ignore_width) ? 3 : 2;
        }
        if (hiragana(ch)) ch += 0x60;
        run += accents ? ch : full_size(ch);
        ++kept;
    };
    // Symbols of our own take a segment between two host keys. The levels of
    // segments are separated by 2, so that each is compared with its like.
    auto separate = [&](std::uint8_t weight) {
        end_run();
        levels[0] += {2, static_cast<char>(weight)};
        for (std::size_t i = 1; i < levels.size(); ++i) levels[i] += '\2';
        ++kept;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto ch = text[i];
        if (ignorable(ch) || ((flags & ignore_symbols) && symbol(ch))) continue;
        if ((flags & ignore_width) && ch >= 0xff01 && ch <= 0xff5e) ch -= 0xfee0;
        if (const auto weight = aside(ch)) {
            if (strings) separate(weight);
            else {
                const auto place = std::min<std::size_t>(kept, 0xfefe);
                // No byte of a key but its separators is below 2.
                special += {static_cast<char>(2 + place / 254), static_cast<char>(2 + place % 254),
                            static_cast<char>(weight)};
            }
            continue;
        }
        if (plain(ch)) {
            if (const auto weight = ascii_symbol_weight[ch]) {
                separate(weight);
                continue;
            }
        }
        if (const auto expanded = expansion(ch); !expanded.empty()) {
            for (const auto part : expanded) add(part, true);
        } else if (half_width(ch)) {
            // A voiced sound mark joins its letter.
            auto end = i + 1;
            while (end < text.size() && half_width(text[end])) ++end;
            const auto wide = changed(View(text).substr(i, end - i), [](CFMutableStringRef value) {
                CFStringTransform(value, nullptr, kCFStringTransformFullwidthHalfwidth, true);
            });
            for (const auto part : wide) add(part, false);
            i = end - 1;
        } else {
            add(ch, true);
        }
    }
    end_run();
    if (!accents) std::erase_if(levels[1], [](char byte) { return byte != 2; });
    auto result = levels[0] + '\1' + levels[1] + '\1' + levels[2] + '\2' + levels[3];
    if (japanese) result += '\2' + kinds + '\2' + widths;
    result += '\1';
    result += special;
    result += '\0';
    return result;
}

int compare(View a, View b, std::uint32_t flags, std::string_view locale) {
    if (a == b) return 0;
    if (!(flags & (digits_as_numbers | linguistic_casing)) && all_plain(a) && all_plain(b))
        return compare_plain(a, b, flags);
    const auto left = key(a, flags, locale), right = key(b, flags, locale);
    const auto common = std::min(left.size(), right.size());
    if (const auto order = std::memcmp(left.data(), right.data(), common)) return order;
    return int(left.size() > common) - int(right.size() > common);
}

} // namespace transmute::win64::collation
