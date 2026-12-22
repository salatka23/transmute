#include "win64/gui/uniscribe_items.hpp"
#include "win64/gui/unicode.hpp"

#include <algorithm>
#include <map>
#include <numeric>

namespace transmute::win64::uniscribe {

namespace {

enum : unsigned { complex = 1, breaking = 2, caret = 4 };
struct Entry { char four[5]; Short language; Byte charset; unsigned flags; };
// ISO 15924 names, primary languages, character sets.
constexpr Entry letters[]{
    {"Latn", 0x09, 0, 0}, {"Grek", 0x08, 161, 0}, {"Cyrl", 0x19, 204, 0}, {"Armn", 0x2b, 1, 0}, {"Geor", 0x37, 1, 0},
    {"Hebr", 0x0d, 177, complex | caret}, {"Arab", 0x01, 178, complex}, {"Syrc", 0x5a, 1, complex},
    {"Thaa", 0x65, 1, complex | caret}, {"Nkoo", 0, 1, complex},
    {"Deva", 0x39, 1, complex | caret}, {"Beng", 0x45, 1, complex | caret}, {"Guru", 0x46, 1, complex | caret},
    {"Gujr", 0x47, 1, complex | caret}, {"Orya", 0x48, 1, complex | caret}, {"Taml", 0x49, 1, complex | caret},
    {"Telu", 0x4a, 1, complex | caret}, {"Knda", 0x4b, 1, complex | caret}, {"Mlym", 0x4c, 1, complex | caret},
    {"Sinh", 0x5b, 1, complex | caret}, {"Thai", 0x1e, 222, complex | breaking | caret},
    {"Laoo", 0x54, 1, complex | breaking | caret}, {"Tibt", 0x51, 1, complex | breaking | caret},
    {"Mymr", 0x55, 1, complex | breaking | caret}, {"Khmr", 0x53, 1, complex | breaking | caret},
    {"Mong", 0x50, 1, complex}, {"Phag", 0, 1, complex}, {"Hang", 0x12, 129, 0}, {"Hani", 0x04, 134, 0},
    {"Kana", 0x11, 128, 0}, {"Bopo", 0x04, 136, 0}, {"Yiii", 0x78, 1, 0}, {"Ethi", 0x5e, 1, 0}, {"Cher", 0x5c, 1, 0},
    {"Cans", 0x5d, 1, 0}, {"Ogam", 0, 1, 0}, {"Runr", 0, 1, 0}, {"Brai", 0, 1, 0}, {"Tfng", 0, 1, 0}, {"Vaii", 0, 1, 0},
    {"Tale", 0, 1, breaking}, {"Talu", 0, 1, complex | breaking}, {"Dsrt", 0, 1, 0}, {"Osma", 0, 1, 0},
    {"Copt", 0, 1, 0}, {"Glag", 0, 1, 0}, {"Goth", 0, 1, 0}, {"Limb", 0, 1, complex}, {"Bugi", 0, 1, complex},
    {"Bali", 0, 1, complex}, {"Cham", 0, 1, complex}, {"Java", 0, 1, complex}, {"Sund", 0, 1, complex},
    {"Lepc", 0, 1, complex}, {"Olck", 0, 1, 0}, {"Lana", 0, 1, complex | breaking}, {"Tavt", 0, 1, complex},
    {"Mtei", 0, 1, complex}, {"Saur", 0, 1, complex}, {"Kali", 0, 1, 0}, {"Rjng", 0, 1, complex}, {"Lisu", 0, 1, 0},
    {"Tglg", 0, 1, complex}, {"Hano", 0, 1, complex}, {"Buhd", 0, 1, complex}, {"Tagb", 0, 1, complex}};

struct Digits { Short language; char16_t zero; };
constexpr Digits national[]{{0x01, 0x660}, {0x29, 0x6f0}, {0x20, 0x6f0}, {0x63, 0x6f0}, {0x39, 0x966}, {0x4e, 0x966},
    {0x61, 0x966}, {0x4f, 0x966}, {0x45, 0x9e6}, {0x4d, 0x9e6}, {0x46, 0xa66}, {0x47, 0xae6}, {0x48, 0xb66},
    {0x49, 0xbe6}, {0x4a, 0xc66}, {0x4b, 0xce6}, {0x4c, 0xd66}, {0x1e, 0xe50}, {0x54, 0xed0}, {0x51, 0xf20},
    {0x55, 0x1040}, {0x53, 0x17e0}};

constexpr Word four(std::string_view s) {
    Word out = 0;
    for (unsigned i = 0; i < 4; ++i) out |= Word(Byte(s[i])) << (8 * i);
    return out;
}

struct Table {
    std::vector<Kind> all{8};
    std::map<int, unsigned> by_script;
    unsigned latin{}, arabic{}, han{}, kana{}, math{}, description{}, arabic_digits{}, persian_digits{}, national_first{};

    Table() {
        const auto plain = [&](unsigned i, bool numeric = false) -> Kind& {
            all[i].numeric = numeric;
            all[i].ambiguous = true;
            return all[i];
        };
        plain(digits, true).language = 9;
        all[digits].charset = 0;
        plain(superscripts, true).language = 9;
        plain(controls).control = true;
        plain(punctuation);
        plain(marks);
        plain(private_letters).private_use = true;
        plain(surrogates);
        for (const auto& e : letters) {
            std::string tag(e.four);
            for (auto& ch : tag) ch = char(ch | 0x20);
            if (tag == "laoo") tag = "lao ";
            else if (tag == "yiii") tag = "yi  ";
            else if (tag == "nkoo") tag = "nko ";
            else if (tag == "vaii") tag = "vai ";
            by_script.emplace(unicode::script_code(e.four), unsigned(all.size()));
            Kind k;
            k.tag = four(tag);
            k.language = e.language;
            k.charset = e.charset;
            k.complex = e.flags & complex;
            k.breaking = e.flags & breaking;
            k.caret = e.flags & caret;
            all.push_back(k);
        }
        const auto find = [&](const char* name) { return by_script.at(unicode::script_code(name)); };
        latin = find("Latn");
        arabic = find("Arab");
        han = find("Hani");
        kana = find("Kana");
        by_script.emplace(unicode::script_code("Hira"), kana);
        const auto extra = [&](Kind k) { all.push_back(k); return unsigned(all.size() - 1); };
        Kind k = all[han];
        description = extra(k);
        k = {};
        k.tag = four("math");
        math = extra(k);
        k = all[arabic];
        k.numeric = true;
        k.complex = false;
        k.zero = 0x660;
        arabic_digits = extra(k);
        k.zero = 0x6f0;
        k.language = 0x29;
        persian_digits = extra(k);
        national_first = unsigned(all.size());
        for (const auto& d : national) {
            Kind n;
            n.numeric = true;
            n.language = d.language;
            n.zero = d.zero;
            n.ambiguous = true;
            extra(n);
        }
    }
};
const Table& table() {
    static const Table made;
    return made;
}

bool rtl_kind(unsigned kind) {
    static const auto names = [] {
        std::vector<Word> out;
        for (const auto* name : {"hebr", "arab", "syrc", "thaa", "nko "}) out.push_back(four(name));
        return out;
    }();
    const auto& k = kinds()[kind];
    return k.tag && std::ranges::find(names, k.tag) != names.end();
}

// UCharDirection
enum : int { L, R, EN, ES, ET, AN, CS, B, S, WS, ON, LRE, LRO, AL, RLE, RLO, PDF, NSM, BN };

struct Weak { std::vector<bool> number, arabic, right; }; // right: the strong character before is right to left

// The number rules of the algorithm (W1 to W5) in the version Windows
// applies, where plus and minus are terminators.
Weak numbers(std::u16string_view text, unsigned base) {
    std::vector<int> type(text.size());
    Weak out;
    out.right.resize(text.size());
    int before = base & 1 ? R : L, strong = before;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto [ch, units] = unicode::decode(text, i);
        int t = unicode::bidi_class(ch);
        if (ch == u'+' || ch == u'-') t = ET;
        if (t == NSM) t = before;
        if (t == LRE || t == LRO) strong = L;
        if (t == RLE || t == RLO) strong = R;
        if (t == L || t == R || t == AL) strong = t;
        if (t == EN && strong == AL) t = AN;
        for (unsigned j = 0; j < units; ++j) {
            type[i + j] = t;
            out.right[i + j] = strong != L;
        }
        before = t;
        i += units - 1;
    }
    const auto original = type;
    for (std::size_t i = 1; i + 1 < type.size(); ++i)
        if ((original[i] == CS || original[i] == ES) && type[i - 1] == original[i + 1] && (type[i - 1] == EN || (original[i] == CS && type[i - 1] == AN)))
            type[i] = type[i - 1];
    for (std::size_t i = 0; i < type.size();) {
        if (type[i] != ET) { ++i; continue; }
        auto end = i;
        while (end < type.size() && type[end] == ET) ++end;
        if ((i && type[i - 1] == EN) || (end < type.size() && type[end] == EN)) std::fill(type.begin() + long(i), type.begin() + long(end), EN);
        i = end;
    }
    for (const auto t : type) {
        out.number.push_back(t == EN || t == AN);
        out.arabic.push_back(t == AN);
    }
    return out;
}

} // namespace

const std::vector<Kind>& kinds() { return table().all; }

char16_t national_zero(unsigned language) {
    for (const auto& d : national) if (d.language == (language & 0x3ff)) return d.zero;
    return 0;
}

unsigned kind_of(char32_t ch) {
    const auto& t = table();
    if (ch == ' ') return joins;
    if (ch >= '0' && ch <= '9') return digits;
    if (ch < 0x80) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) return t.latin;
        if (ch < 0x20 || ch == 0x7f) return controls;
        return (ch >= '#' && ch <= '%') || ch == '+' || ch == ',' ? t.latin : unsigned(punctuation);
    }
    if (ch >= 0x200b && ch <= 0x200d) return joins;
    if (ch == 0xb2 || ch == 0xb3 || ch == 0xb9 || (ch >= 0x2070 && ch <= 0x209c && unicode::category(ch) == unicode::other_number))
        return superscripts;
    if ((ch >= 0x660 && ch <= 0x669) || ch == 0x66b || ch == 0x66c) return t.arabic_digits;
    if (ch >= 0x6f0 && ch <= 0x6f9) return t.persian_digits;
    const auto category = unicode::category(ch);
    switch (category) {
    case unicode::space_separator: return joins;
    case unicode::control: case unicode::line_separator: case unicode::paragraph_separator: return controls;
    case unicode::private_use: return private_letters;
    case unicode::surrogate: return surrogates;
    case unicode::unassigned: if (ch >= 0x10000) return surrogates; break;
    default: break;
    }
    if (category == unicode::format && (ch == 0xfeff || (ch >= 0x200e && ch < 0x2070))) return controls;
    if (ch >= 0x1d400 && ch < 0x1d800) return t.math;
    if (ch >= 0x2ff0 && ch < 0x3000) return t.description;
    const auto script = unicode::script(ch);
    if (!unicode::inherits_script(script)) {
        const auto it = t.by_script.find(script);
        return it == t.by_script.end() ? unsigned(punctuation) : it->second;
    }
    if (unicode::mark(ch)) return inherits;
    if (ch >= 0x600 && ch < 0x700) return t.arabic;
    if ((ch >= 0x3031 && ch <= 0x3035) || (ch >= 0x3099 && ch <= 0x309c) || ch == 0x30a0 || ch == 0x30fb || ch == 0x30fc ||
        ch == 0xff70 || ch == 0xff9e || ch == 0xff9f)
        return t.kana;
    if ((ch >= 0x3000 && ch < 0xa000) || (ch >= 0xfe30 && ch < 0xfe70) || ch >= 0xff00) return unicode::wide(ch) ? t.han : unsigned(punctuation);
    if (ch < 0x250 && unicode::category(ch) <= unicode::other_letter) return t.latin;
    return punctuation;
}

std::vector<Item> itemize(std::u16string_view text, bool full, Control control, Analysis given) {
    const auto& t = table();
    const auto size = text.size();
    const unsigned base = given.level() & 1;
    const bool overridden = full && given.state & Analysis::override_direction;
    std::vector<Byte> levels(size);
    std::vector<unsigned> kind(size);
    bool right = false;
    for (std::size_t i = 0; i < size;) {
        const auto [ch, units] = unicode::decode(text, i);
        for (unsigned j = 0; j < units; ++j) kind[i + j] = kind_of(ch);
        const auto type = unicode::bidi_class(ch);
        right |= type == R || type == AL || type == AN || (type >= LRE && type <= LRO) || (type >= RLE && type <= PDF);
        i += units;
    }
    const bool bidi = full && (right || base);
    const auto numeric = [](unsigned k) { return k < inherits && kinds()[k].numeric; };
    Weak weak;
    if (bidi) {
        weak = numbers(text, base);
        std::u16string plain(text);
        for (auto& ch : plain) if (ch == u'+' || ch == u'-') ch = u'#';
        const auto resolved = unicode::bidi(plain, base);
        for (std::size_t i = 0; i < size; ++i) {
            levels[i] = resolved.resolved[i];
            if (!weak.number[i]) continue;
            // A number is an island of its own even in left-to-right text.
            if (!(resolved.explicit_[i] & 1)) levels[i] = Byte(resolved.explicit_[i] + 2);
            // Separators inside it belong to the number.
            if (numeric(kind[i])) continue;
            auto j = i;
            while (j && weak.number[j] && !numeric(kind[j])) --j;
            if (!weak.number[j] || !numeric(kind[j]))
                for (j = i; j + 1 < size && weak.number[j] && !numeric(kind[j]);) ++j;
            if (weak.number[j] && numeric(kind[j])) kind[i] = kind[j];
        }
        if (overridden) std::ranges::fill(levels, Byte(given.level()));
    }

    std::vector<Item> out;
    std::vector<unsigned> chosen;
    unsigned current = joins; // of the open item
    bool closed = true;
    for (std::size_t i = 0; i < size; ++i) {
        const auto k = kind[i];
        const bool follows = k >= inherits;
        bool fresh = closed || k == controls || (bidi && levels[i] != levels[i - 1]);
        if (!fresh && !follows && current != joins && current != k) fresh = true;
        if (!fresh && k == inherits && current == joins) fresh = true;
        if (fresh) {
            out.push_back({int(i), {}});
            chosen.push_back(joins);
            current = joins;
            closed = false;
        }
        if (!follows) current = k;
        else if (k == inherits && current == joins) current = marks;
        chosen.back() = current;
        if (k == controls) closed = true;
    }

    // Digits of the language the caller asks for.
    const auto language = control.language() & 0x3ff;
    unsigned substitute = 0;
    if (given.state & Analysis::digit_substitute) {
        for (unsigned i = 0; i < std::size(national); ++i) substitute = national[i].language == language ? t.national_first + i : substitute;
    }
    bool context = false;
    for (std::size_t i = 0; i < out.size(); ++i) {
        auto& item = out[i];
        auto k = chosen[i] == joins ? unsigned(punctuation) : chosen[i];
        auto at = std::size_t(item.position);
        Short bits = 0;
        unsigned level = levels[at];
        const auto end = i + 1 < out.size() ? std::size_t(out[i + 1].position) : size;
        while (at + 1 < end && kind[at] >= inherits) ++at; // the character that decides
        if (bidi) {
            const bool number = weak.number[at];
            if (overridden) {
                if (level & 1) bits |= Analysis::rtl | Analysis::layout_rtl;
                else if (number && weak.right[at]) bits |= Analysis::layout_rtl;
            } else if (number) {
                if (weak.right[at] || weak.arabic[at]) bits |= Analysis::layout_rtl;
            } else if (level & 1) bits |= Analysis::rtl | Analysis::layout_rtl;
        } else if (k == t.arabic_digits || k == t.persian_digits) {
            level = 2;
            bits |= Analysis::layout_rtl;
        } else if (rtl_kind(k)) {
            level = 1;
            bits |= Analysis::rtl | Analysis::layout_rtl;
        }
        if (kinds()[k].tag && !kinds()[k].numeric) context = kinds()[k].language == language;
        Short state = Short(given.state & ~(Analysis::level_mask | Analysis::override_direction | Analysis::digit_substitute));
        if (k == digits && substitute && (!control.context_digits() || context)) {
            k = substitute;
            state |= Analysis::digit_substitute;
        }
        chosen[i] = k;
        item.analysis = {Short(k | bits), Short(state | level | (bidi && overridden ? Analysis::override_direction : 0))};
    }
    if (full && control.merge_neutral())
        for (std::size_t i = 1; i < out.size();) {
            const auto& k = kinds()[chosen[i]];
            const auto& before = kinds()[chosen[i - 1]];
            const bool neutral = !k.tag && !k.control && !k.private_use && chosen[i] != surrogates && chosen[i] != marks;
            if (neutral && before.tag && out[i].analysis.level() == out[i - 1].analysis.level()) {
                out.erase(out.begin() + long(i));
                chosen.erase(chosen.begin() + long(i));
            } else ++i;
        }
    // What one script writes again after a merge continues its item.
    if (full && control.merge_neutral()) {
        for (std::size_t i = 1; i < out.size();)
            if (chosen[i] == chosen[i - 1] && kinds()[chosen[i]].tag && out[i].analysis.level() == out[i - 1].analysis.level()) {
                out.erase(out.begin() + long(i));
                chosen.erase(chosen.begin() + long(i));
            } else ++i;
    }
    out.push_back({int(size), {}});
    return out;
}

std::vector<int> visual_order(std::span<const Byte> levels) {
    std::vector<int> out(levels.size());
    std::iota(out.begin(), out.end(), 0);
    if (levels.empty()) return out;
    for (int level = *std::ranges::max_element(levels); level > 0; --level)
        for (std::size_t i = 0; i < levels.size();) {
            if (levels[i] < level) { ++i; continue; }
            auto end = i;
            while (end < levels.size() && levels[end] >= level) ++end;
            std::reverse(out.begin() + long(i), out.begin() + long(end));
            i = end;
        }
    return out;
}

// ---------------------------------------------------------------- positions

namespace {
struct Cluster { int first, count, before, width; }; // characters, then the widths in reading order

std::vector<Cluster> clusters(const Placed& run) {
    std::vector<Cluster> out;
    const int size = int(run.clusters.size()), glyphs = int(run.advances.size());
    int pen = 0;
    for (int i = 0; i < size;) {
        int end = i + 1;
        while (end < size && run.clusters[std::size_t(end)] == run.clusters[std::size_t(i)]) ++end;
        const int here = run.clusters[std::size_t(i)];
        int from, to;
        if (run.descending()) {
            from = end < size ? run.clusters[std::size_t(end)] + 1 : 0;
            to = here + 1;
        } else {
            from = here;
            to = end < size ? int(run.clusters[std::size_t(end)]) : glyphs;
        }
        int width = 0;
        for (int g = std::max(from, 0); g < std::min(to, glyphs); ++g) width += run.advances[std::size_t(g)];
        out.push_back({i, end - i, pen, width});
        pen += width;
        i = end;
    }
    return out;
}

int position(const Placed& run, const Cluster& at, int inside, int total) {
    // In whole units, rounded down as measured from the left.
    if (run.analysis.has(Analysis::rtl)) {
        const auto value = (long long)(total - at.before) * at.count - (long long)at.width * inside;
        return int(value >= 0 ? value / at.count : -((-value + at.count - 1) / at.count));
    }
    return at.before + int((long long)at.width * inside / at.count);
}
}

int Placed::width() const {
    int total = 0;
    for (const auto& cluster : uniscribe::clusters(*this)) total += cluster.width;
    return total;
}

int Placed::x_of(int character, bool trailing) const {
    const auto all = uniscribe::clusters(*this);
    const int total = all.empty() ? 0 : all.back().before + all.back().width;
    const bool rtl = analysis.has(Analysis::rtl);
    if (character < 0) return rtl ? total : 0;
    for (const auto& cluster : all) {
        if (character >= cluster.first + cluster.count) continue;
        const int inside = caret() ? (trailing ? cluster.count : 0) : character - cluster.first + trailing;
        return position(*this, cluster, inside, total);
    }
    return rtl ? 0 : total;
}

Placed::Hit Placed::hit(int x) const {
    const auto all = uniscribe::clusters(*this);
    const int total = all.empty() ? 0 : all.back().before + all.back().width, size = int(clusters.size());
    const bool rtl = analysis.has(Analysis::rtl);
    if (rtl ? x > total : x < 0) return {-1, 1};
    if (rtl ? x < 0 : x >= total) return {size, 0};
    for (const auto& cluster : all) {
        const int pieces = caret() ? 1 : cluster.count;
        for (int i = 0; i < pieces; ++i) {
            const int lead = position(*this, cluster, i * cluster.count / pieces, total);
            const int trail = position(*this, cluster, (i + 1) * cluster.count / pieces, total);
            if (rtl ? x <= trail : x >= trail) continue;
            const bool late = 2 * std::abs(x - lead) >= std::abs(trail - lead);
            return {cluster.first + i, late ? (caret() ? cluster.count : 1) : 0};
        }
    }
    return {all.empty() ? 0 : all.back().first + (caret() ? 0 : all.back().count - 1), all.empty() ? 0 : caret() ? all.back().count : 1};
}

std::vector<int> logical_widths(const Placed& run, std::span<const Short> attributes) {
    std::vector<int> out(run.clusters.size());
    const int glyphs = int(run.advances.size());
    for (std::size_t i = 0; i < out.size();) {
        auto end = i + 1;
        while (end < out.size() && run.clusters[end] == run.clusters[i]) ++end;
        // Up to the next glyph that begins a cluster.
        const int step = run.descending() ? -1 : 1;
        int width = 0;
        for (int g = run.clusters[i]; g >= 0 && g < glyphs; g += step) {
            if (g != run.clusters[i] && attributes[std::size_t(g)] & Attribute::cluster_start) break;
            width += run.advances[std::size_t(g)];
        }
        const int count = int(end - i);
        for (auto j = i; j < end; ++j) out[j] = width / count;
        out[i] += width % count;
        i = end;
    }
    return out;
}

} // namespace transmute::win64::uniscribe
