#include "win64/gui/dwrite_analysis.hpp"

#include "win64/gui/unicode.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <set>

namespace transmute::win64::dwrite {
namespace {

using sfnt::tag;
using sfnt::u16;
using sfnt::u32;

constexpr Facet analyzer_facets[]{{"TextAnalyzer", 22}};
constexpr Interface analyzer_ids[]{{iid::text_analyzer, 0}, {iid::text_analyzer1, 0}, {iid::text_analyzer2, 0}};
constexpr Class analyzer_class{analyzer_facets, analyzer_ids};
constexpr Facet substitution_facets[]{{"NumberSubstitution", 3}};
constexpr Interface substitution_ids[]{{iid::number_substitution, 0}};
constexpr Class substitution_class{substitution_facets, substitution_ids};

// ISO 15924 scripts in the order of their identifiers: Unicode 6.0's
// scripts by name after the three special ones, then later additions.
struct ScriptName { char four[5]; Short number; };
constexpr ScriptName scripts[]{
    {"Zzzz", 999}, {"Zyyy", 998}, {"Zinh", 994}, {"Arab", 160}, {"Armn", 230}, {"Avst", 134}, {"Bali", 360},
    {"Bamu", 435}, {"Batk", 365}, {"Beng", 325}, {"Bopo", 285}, {"Brah", 300}, {"Brai", 570}, {"Bugi", 367},
    {"Buhd", 372}, {"Cans", 440}, {"Cari", 201}, {"Cham", 358}, {"Cher", 445}, {"Copt", 204}, {"Xsux", 20},
    {"Cprt", 403}, {"Cyrl", 220}, {"Dsrt", 250}, {"Deva", 315}, {"Egyp", 50}, {"Ethi", 430}, {"Geor", 240},
    {"Glag", 225}, {"Goth", 206}, {"Grek", 200}, {"Gujr", 320}, {"Guru", 310}, {"Hani", 500}, {"Hang", 286},
    {"Hano", 371}, {"Hebr", 125}, {"Hira", 410}, {"Armi", 124}, {"Phli", 131}, {"Prti", 130}, {"Java", 361},
    {"Kthi", 317}, {"Knda", 345}, {"Kana", 411}, {"Kali", 357}, {"Khar", 305}, {"Khmr", 355}, {"Laoo", 356},
    {"Latn", 215}, {"Lepc", 335}, {"Limb", 336}, {"Linb", 401}, {"Lisu", 399}, {"Lyci", 202}, {"Lydi", 116},
    {"Mlym", 347}, {"Mand", 140}, {"Mtei", 337}, {"Mong", 145}, {"Mymr", 350}, {"Talu", 354}, {"Nkoo", 165},
    {"Ogam", 212}, {"Olck", 261}, {"Ital", 210}, {"Xpeo", 30}, {"Sarb", 105}, {"Orkh", 175}, {"Orya", 327},
    {"Osma", 260}, {"Phag", 331}, {"Phnx", 115}, {"Rjng", 363}, {"Runr", 211}, {"Samr", 123}, {"Saur", 344},
    {"Shaw", 281}, {"Sinh", 348}, {"Sund", 362}, {"Sylo", 316}, {"Syrc", 135}, {"Tglg", 370}, {"Tagb", 373},
    {"Tale", 353}, {"Lana", 351}, {"Tavt", 359}, {"Taml", 346}, {"Telu", 340}, {"Thaa", 170}, {"Thai", 352},
    {"Tibt", 330}, {"Tfng", 120}, {"Ugar", 40}, {"Vaii", 470}, {"Yiii", 460}, {"Cakm", 349}, {"Merc", 101},
    {"Mero", 100}, {"Plrd", 282}, {"Shrd", 319}, {"Sora", 398}, {"Takr", 321}, {"Bass", 259}, {"Aghb", 239},
    {"Dupl", 755}, {"Elba", 226}, {"Gran", 343}, {"Khoj", 322}, {"Sind", 318}, {"Lina", 400}, {"Mahj", 314},
    {"Mani", 139}, {"Mend", 438}, {"Modi", 324}, {"Mroo", 264}, {"Narb", 106}, {"Nbat", 159}, {"Palm", 126},
    {"Pauc", 263}, {"Perm", 227}, {"Phlp", 132}, {"Sidd", 302}, {"Tirh", 326}, {"Wara", 262}, {"Ahom", 338},
    {"Hluw", 80}, {"Hatr", 127}, {"Mult", 323}, {"Hung", 176}, {"Sgnw", 95}, {"Adlm", 166}, {"Bhks", 334},
    {"Marc", 332}, {"Newa", 333}, {"Osge", 219}, {"Tang", 520}, {"Gonm", 313}, {"Nshu", 499}, {"Soyo", 329},
    {"Zanb", 339}, {"Dogr", 328}, {"Gong", 312}, {"Maka", 366}, {"Medf", 265}, {"Rohg", 167}, {"Sogd", 141},
    {"Sogo", 142}, {"Elym", 128}, {"Nand", 311}, {"Hmnp", 451}, {"Wcho", 283}, {"Chrs", 109}, {"Diak", 342},
    {"Kits", 288}, {"Yezi", 192}};

const std::map<int, Short>& script_ids() {
    static const auto ids = [] {
        std::map<int, Short> out;
        for (Short i = 0; i < std::size(scripts); ++i)
            if (const auto code = unicode::script_code(scripts[i].four); code >= 0) out.emplace(code, i);
        return out;
    }();
    return ids;
}
Short script_id(int code) {
    const auto it = script_ids().find(code);
    return it == script_ids().end() ? 0 : it->second;
}
std::string_view script_name(Short id) { return id < std::size(scripts) ? scripts[id].four : "Zzzz"; }

// Characters that are never drawn.
bool invisible(char32_t ch) {
    if (unicode::category(ch) == unicode::control) return true;
    return (ch >= 0x202a && ch <= 0x202e) || ch == 0x200b || ch == 0x2028 || ch == 0x2029 ||
           (ch >= 0x1d173 && ch <= 0x1d17a) || (ch >= 0xe0001 && ch <= 0xe007f);
}

bool complex_script(Short id) {
    constexpr std::string_view simple[]{
        "Armn", "Bamu", "Bopo", "Brai", "Cans", "Cher", "Copt", "Cyrl", "Dsrt", "Ethi", "Geor",
        "Glag", "Goth", "Grek", "Hang", "Hani", "Hira", "Ital", "Kana", "Latn", "Lisu", "Ogam",
        "Olck", "Osma", "Runr", "Shaw", "Tfng", "Vaii", "Yiii", "Zyyy", "Zzzz"};
    return !std::ranges::binary_search(simple, script_name(id));
}
// A character drawn as its one nominal glyph whatever surrounds it.
bool simple_character(char32_t ch) {
    const auto category = unicode::category(ch);
    return !invisible(ch) && !unicode::mark(ch) && category != unicode::format && category != unicode::surrogate &&
           !(ch >= 0x1100 && ch < 0x1200) && !complex_script(script_id(unicode::script(ch)));
}

// ------------------------------------------------------------ justification

enum Justification : Short { // the values Uniscribe's documentation lists
    just_none = 0, arabic_blank = 1, just_character = 2, just_blank = 4, arabic_normal = 7, arabic_kashida = 8,
    arabic_alef = 9, arabic_ha = 10, arabic_ra = 11, arabic_ba = 12, arabic_bara = 13, arabic_seen = 14,
    arabic_seen_middle = 15
};

// Of the cluster at `at`, which ends before `end`.
Short justification(std::u16string_view text, std::size_t at, std::size_t end, bool arabic) {
    const auto ch = text[at];
    if (unicode::white_space(ch)) return arabic ? arabic_blank : just_blank;
    if (!arabic) return unicode::mark(unicode::decode(text, at).first) ? just_none : just_character;
    if (ch == 0x640) return arabic_kashida;
    // A ligature joins the letter after it the way its last letter does.
    auto type = unicode::joining(ch);
    auto tail = at;
    for (auto i = at + 1; i < end; ++i)
        if (const auto next = unicode::joining(text[i]); next != unicode::joins_transparent) { type = next; tail = i; }
    if (type != unicode::joins_dual && type != unicode::joins_right) return just_none;
    const auto neighbour = [&](std::size_t from, int step) {
        for (auto i = std::ptrdiff_t(from) + step; i >= 0 && i < std::ptrdiff_t(text.size()); i += step)
            if (const auto kind = unicode::joining(text[std::size_t(i)]); kind != unicode::joins_transparent) return kind;
        return int(unicode::joins_none);
    };
    const auto earlier = neighbour(at, -1), later = neighbour(tail, 1);
    const bool joined = earlier == unicode::joins_dual || earlier == unicode::joins_causing || earlier == unicode::joins_left;
    const bool joins = type == unicode::joins_dual &&
        (later == unicode::joins_dual || later == unicode::joins_right || later == unicode::joins_causing);
    if (ch >= 0x633 && ch <= 0x636 && joins) return joined ? arabic_seen_middle : arabic_seen;
    if (!joined || joins) return just_none;
    switch (ch) {
    case 0x622: case 0x623: case 0x625: case 0x627: case 0x671: return arabic_alef;
    case 0x647: case 0x629: case 0x6c1: case 0x6d5: return arabic_ha;
    case 0x631: case 0x632: case 0x691: case 0x698: return arabic_bara;
    default: return arabic_normal;
    }
}

// -------------------------------------------------------- OpenType features

// Feature records of a GSUB or GPOS table for one script.
struct Layout {
    std::vector<Byte> table;
    std::vector<std::pair<Word, std::vector<unsigned>>> features; // tag, lookups

    Layout(std::vector<Byte> data, std::string_view iso, std::u16string_view locale) : table(std::move(data)) {
        const unsigned list = u16(table, 4), records = u16(table, 6);
        if (!list || !records) return;
        std::string lower;
        for (char ch : iso) lower += char(ch | 0x20);
        const auto wanted = lower == "laoo" ? std::string("lao ") : lower == "yiii" ? std::string("yi  ")
                          : lower == "nkoo" ? std::string("nko ") : lower == "vaii" ? std::string("vai ")
                          : lower == "hira" ? std::string("kana") : lower;
        constexpr std::pair<std::string_view, std::string_view> second[]{ // the newer Indic shaping tags (sorted)
            {"beng", "bng2"}, {"deva", "dev2"}, {"gujr", "gjr2"}, {"guru", "gur2"}, {"knda", "knd2"},
            {"mlym", "mlm2"}, {"mymr", "mym2"}, {"orya", "ory2"}, {"taml", "tml2"}, {"telu", "tel2"}};
        const auto it = std::ranges::lower_bound(second, std::string_view(wanted), {},
                                                 &std::pair<std::string_view, std::string_view>::first);
        const std::string_view newer = it != std::end(second) && it->first == wanted ? it->second : std::string_view(wanted);
        std::size_t script = 0, fallback = 0;
        for (unsigned i = 0; i < u16(table, list); ++i) {
            const auto at = list + 2 + 6 * std::size_t(i);
            const auto name = u32(table, at);
            const auto offset = list + std::size_t(u16(table, at + 4));
            if (name == four(newer) || (name == four(wanted) && !script)) script = offset;
            if (name == tag("DFLT") || (name == tag("latn") && !fallback)) fallback = offset;
        }
        if (!script) script = fallback;
        if (!script) return;
        std::size_t language = u16(table, script) ? script + u16(table, script) : 0;
        if (locale.size() >= 2) // language systems are mostly named after ISO 639-2
            for (unsigned i = 0; i < u16(table, script + 2); ++i) {
                const auto at = script + 4 + 6 * std::size_t(i);
                if (char16_t(table_byte(at) | 0x20) == locale[0] && char16_t(table_byte(at + 1) | 0x20) == locale[1])
                    language = script + u16(table, at + 4);
            }
        if (!language) return;
        const auto add = [&](unsigned index) {
            const auto at = records + 2 + 6 * std::size_t(index);
            if (index >= u16(table, records)) return;
            const auto body = records + std::size_t(u16(table, at + 4));
            std::vector<unsigned> lookups;
            for (unsigned i = 0; i < u16(table, body + 2); ++i) lookups.push_back(u16(table, body + 4 + 2 * std::size_t(i)));
            features.push_back({__builtin_bswap32(u32(table, at)), std::move(lookups)});
        };
        if (const auto required = u16(table, language + 2); required != 0xffff) add(required);
        for (unsigned i = 0; i < u16(table, language + 4); ++i) add(u16(table, language + 6 + 2 * std::size_t(i)));
    }

    static Word four(std::string_view name) {
        Word out = 0;
        for (char ch : name) out = out << 8 | Byte(ch);
        return out;
    }
    unsigned table_byte(std::size_t at) const { return sfnt::u8(table, at); }

    bool covers(std::size_t coverage, Short glyph) const {
        const auto count = u16(table, coverage + 2);
        if (u16(table, coverage) == 1) {
            for (unsigned i = 0; i < count; ++i) if (u16(table, coverage + 4 + 2 * std::size_t(i)) == glyph) return true;
        } else
            for (unsigned i = 0; i < count; ++i) {
                const auto at = coverage + 4 + 6 * std::size_t(i);
                if (glyph >= u16(table, at) && glyph <= u16(table, at + 2)) return true;
            }
        return false;
    }
    bool starts(unsigned lookup, Short glyph, bool positioning) const {
        const std::size_t list = u16(table, 8);
        if (!list || lookup >= u16(table, list)) return false;
        const auto at = list + u16(table, list + 2 + 2 * std::size_t(lookup));
        for (unsigned i = 0; i < u16(table, at + 4); ++i) {
            auto sub = at + u16(table, at + 6 + 2 * std::size_t(i));
            auto kind = u16(table, at);
            if (kind == (positioning ? 9u : 7u)) { // extension
                kind = u16(table, sub + 2);
                sub += u32(table, sub + 4);
            }
            const bool context = kind == (positioning ? 7u : 5u), chained = kind == (positioning ? 8u : 6u);
            std::size_t coverage = sub + u16(table, sub + 2);
            if (u16(table, sub) == 3 && context) coverage = sub + u16(table, sub + 6);
            if (u16(table, sub) == 3 && chained) {
                const auto input = sub + 4 + 2 * std::size_t(u16(table, sub + 2));
                coverage = sub + u16(table, input + 2);
            }
            if (covers(coverage, glyph)) return true;
        }
        return false;
    }
};

// ----------------------------------------------------------------- baseline

std::optional<int> base_coordinate(const Design& d, Word kind, bool vertical, std::string_view iso) {
    const auto base = d.table(tag("BASE"));
    const std::size_t axis = u16(base, vertical ? 6 : 4);
    if (!axis) return {};
    const std::size_t tags = axis + u16(base, axis), list = axis + u16(base, axis + 2);
    std::string lower;
    for (char ch : iso) lower += char(ch | 0x20);
    std::size_t script = 0, fallback = 0;
    for (unsigned i = 0; i < u16(base, list); ++i) {
        const auto at = list + 2 + 6 * std::size_t(i);
        if (u32(base, at) == Layout::four(lower)) script = list + u16(base, at + 4);
        if (u32(base, at) == tag("DFLT")) fallback = list + u16(base, at + 4);
    }
    if (!script) script = fallback;
    if (!script) return {};
    const auto coordinate = [&](std::size_t from, unsigned offset) -> std::optional<int> {
        if (!offset) return {};
        return sfnt::s16(base, from + offset + 2);
    };
    if (kind == 7 || kind == 8) {
        const std::size_t limits = script + u16(base, script + 2);
        return limits == script ? std::nullopt : coordinate(limits, u16(base, limits + (kind == 7 ? 0 : 2)));
    }
    const std::size_t values = script + u16(base, script);
    if (values == script) return {};
    if (kind == 0) return coordinate(values, u16(base, values + 4 + 2 * std::size_t(u16(base, values))));
    constexpr Word names[]{0, tag("romn"), 0, tag("math"), tag("hang"), tag("ideo"), tag("idtp")};
    if (kind >= std::size(names) || !names[kind]) return {};
    for (unsigned i = 0; i < u16(base, tags); ++i)
        if (u32(base, tags + 2 + 4 * std::size_t(i)) == names[kind])
            return coordinate(values, u16(base, values + 4 + 2 * std::size_t(i)));
    return {};
}

int simulated_baseline(const Design& d, Word kind) {
    const auto& m = d.metrics;
    switch (kind) {
    case 2: return (int(m.ascent) - m.descent) / 2;
    case 3: return m.cap / 2;
    case 4: return m.ascent * 4 / 5;
    case 5: case 7: return -int(m.descent);
    case 6: case 8: return m.ascent;
    default: return 0;
    }
}

} // namespace

// ------------------------------------------------------------------ scripts

std::vector<ScriptRun> itemize(std::u16string_view text) {
    std::vector<ScriptRun> out;
    int script = -1; // of the current run, once a character decides it
    for (std::size_t at = 0; at < text.size();) {
        const auto [ch, units] = unicode::decode(text, at);
        const bool hidden = invisible(ch);
        const auto code = hidden ? 0 : unicode::script(ch);
        const bool decides = !hidden && !unicode::inherits_script(code);
        if (out.empty() || bool(out.back().analysis.shapes) != hidden || (decides && script >= 0 && script != code)) {
            out.push_back({at, 0, {common_script, 0, hidden}});
            script = -1;
        }
        auto& run = out.back();
        run.length += units;
        if (decides) {
            script = code;
            run.analysis.script = script_id(code);
        }
        at += units;
    }
    return out;
}

// -------------------------------------------------------------- line breaks

std::vector<Byte> breakpoints(std::u16string_view text) {
    std::vector<Byte> out(text.size());
    const auto at = unicode::line_breaks(text, "");
    const auto condition = [&](std::size_t boundary) -> unsigned {
        if (!boundary) return no_break;
        if (at[boundary] == 2) return must_break;
        // LB30 in the form Windows applies: letters and digits also stay
        // with a wide opening bracket.
        if (boundary < text.size() && unicode::category(text[boundary]) == 20 && unicode::wide(text[boundary])) {
            const auto last = text[boundary - 1];
            const auto kind = unicode::category(last);
            if (!unicode::wide(last) && ((kind >= 1 && kind <= 5) || kind == 9)) return no_break;
        }
        return at[boundary] || boundary == text.size() ? may_break : no_break;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto ch = text[i];
        out[i] = Byte(condition(i) | condition(i + 1) << 2);
        if (unicode::white_space(ch)) out[i] |= space_mark;
        if (ch == 0xad) out[i] |= hyphen_mark;
    }
    return out;
}

// ------------------------------------------------------- number substitution

NumberSubstitution::NumberSubstitution(Host& h, Word m, std::u16string_view locale, bool ignore)
    : Object(h, substitution_class), mode(m), ignore_override(ignore) {
    struct Digits { std::u16string_view language; char16_t zero; };
    static constexpr Digits table[]{{u"ar", 0x660}, {u"fa", 0x6f0}, {u"ur", 0x6f0}, {u"ps", 0x6f0}, {u"ku", 0x660},
        {u"ug", 0x660}, {u"sd", 0x660}, {u"hi", 0x966}, {u"mr", 0x966}, {u"ne", 0x966}, {u"sa", 0x966},
        {u"bn", 0x9e6}, {u"as", 0x9e6}, {u"pa", 0xa66}, {u"gu", 0xae6}, {u"or", 0xb66}, {u"ta", 0xbe6},
        {u"te", 0xc66}, {u"kn", 0xce6}, {u"ml", 0xd66}, {u"th", 0xe50}, {u"lo", 0xed0}, {u"bo", 0xf20},
        {u"my", 0x1040}, {u"km", 0x17e0}, {u"mn", 0x1810}};
    const auto language = locale.substr(0, locale.find_first_of(u"-_"));
    for (const auto& entry : table) if (same_name(entry.language, language)) zero = entry.zero;
    // The Maghreb writes European digits.
    for (const auto* region : {u"ar-dz", u"ar-ma", u"ar-tn", u"ar-ly"}) if (same_name(region, locale)) zero = 0;
}

std::u16string NumberSubstitution::apply(std::u16string_view text, Short script) const {
    std::u16string out(text);
    if (!zero || mode == 2) return out;
    // From the culture and by context, digits follow the text around them.
    const bool arabic = zero == 0x660 || zero == 0x6f0;
    if (mode < 2 && (!arabic || script != arabic_script)) return out;
    for (auto& ch : out) {
        if (ch >= u'0' && ch <= u'9') ch = char16_t(zero + (ch - u'0'));
        else if (arabic && mode != 1 && ch == u'%') ch = 0x66a;
    }
    return out;
}

Word create_number_substitution(Host& h, Call& c) { // (method, locale, ignore user override, out)
    put(c, 4, Va{});
    const auto method = word(c, 1);
    const auto locale = c.arg(2) ? c.wide(c.arg(2), 128) : std::u16string();
    const std::string narrow(locale.begin(), locale.end());
    if (method > 4 || (method != 2 && !unicode::language(narrow))) return invalid;
    return give(c, 4, h.make<NumberSubstitution>(method, locale, word(c, 3) != 0));
}

// ------------------------------------------------------------------ shaping

Run shape_text(const Design& d, std::u16string_view source, bool sideways, bool rtl, Short script,
               std::u16string_view locale, std::span<const FeatureRange> ranges, const NumberSubstitution* digits) {
    Run out;
    auto& s = out.shaped;
    const auto text = digits ? digits->apply(source, script) : std::u16string(source);
    s.clusters.resize(text.size());
    const auto append = [&](std::size_t at, const Shaped& part) {
        const auto base = s.glyphs.size();
        for (std::size_t i = 0; i < part.clusters.size(); ++i) s.clusters[at + i] = Short(part.clusters[i] + base);
        s.glyphs.insert(s.glyphs.end(), part.glyphs.begin(), part.glyphs.end());
        s.advances.insert(s.advances.end(), part.advances.begin(), part.advances.end());
        s.offsets.insert(s.offsets.end(), part.offsets.begin(), part.offsets.end());
        s.starts.insert(s.starts.end(), part.starts.begin(), part.starts.end());
    };
    // Characters nothing shapes keep the glyph the font maps them to.
    const auto alone = [](char32_t ch) { return invisible(ch) || ch == 0xad; };
    std::size_t range = 0, range_end = ranges.empty() ? text.size() : ranges[0].length;
    for (std::size_t at = 0; at < text.size();) {
        while (at >= range_end && range < ranges.size()) {
            ++range;
            range_end = range < ranges.size() ? range_end + ranges[range].length : text.size();
        }
        const auto [first, units] = unicode::decode(text, at);
        if (alone(first)) {
            const auto id = d.glyph(first);
            Shaped part;
            part.glyphs = {id};
            part.clusters.assign(units, 0);
            part.advances = {d.advance(id)};
            part.offsets = {{0, 0}};
            part.starts = {1};
            append(at, part);
            at += units;
            continue;
        }
        auto end = at + units;
        while (end < std::min(range_end, text.size())) {
            const auto [ch, more] = unicode::decode(text, end);
            if (alone(ch)) break;
            end += more;
        }
        end = std::min(end, text.size());
        append(at, d.shape(std::u16string_view(text).substr(at, end - at), rtl,
                           range < ranges.size() ? std::span<const Feature>(ranges[range].features) : std::span<const Feature>(),
                           locale));
        at = end;
    }
    const auto count = s.glyphs.size();
    out.text_properties.assign(text.size(), 0);
    out.glyph_properties.assign(count, 0);
    for (std::size_t g = 0; g < count; ++g) {
        if (s.starts[g]) out.glyph_properties[g] |= cluster_start;
        if (sideways) s.advances[g] = d.glyph_metrics(s.glyphs[g], 0).height;
    }
    const bool arabic = script == arabic_script && rtl;
    for (std::size_t at = 0; at < text.size(); ++at) {
        if (at && s.clusters[at] == s.clusters[at - 1]) continue;
        const auto g = s.clusters[at];
        std::size_t end = at + 1;
        while (end < text.size() && s.clusters[end] == g) ++end;
        out.glyph_properties[g] |= justification(text, at, end, arabic);
        // Marks that stand as glyphs of their own after the cluster's base.
        std::vector<bool> marks;
        for (auto i = at; i < end;) {
            const auto [ch, units] = unicode::decode(text, i);
            const auto category = unicode::category(ch);
            marks.push_back(category == unicode::nonspacing_mark || category == unicode::enclosing_mark);
            i += units;
        }
        std::size_t last = g + std::size_t(1);
        while (last < count && !s.starts[last]) ++last;
        if (last - g == marks.size())
            for (std::size_t i = 0; i < marks.size(); ++i)
                if (marks[i]) out.glyph_properties[g + i] |= diacritic | zero_width;
        if (complex_script(script) && last - g == 1) continue;
        out.text_properties[at] |= 1; // shaped alone
    }
    return out;
}

void space_clusters(float leading, float trailing, float minimum, std::span<const Short> clusters,
                    std::span<const Short> properties, std::vector<float>& advances, std::vector<Offset>& offsets) {
    const auto count = advances.size();
    for (std::size_t text = 0; text < clusters.size();) {
        const std::size_t begin = clusters[text];
        while (text < clusters.size() && clusters[text] == begin) ++text;
        const std::size_t end = std::min<std::size_t>(text < clusters.size() ? clusters[text] : count, count);
        std::size_t first = end, last = end;
        float width = 0;
        for (auto g = begin; g < end; ++g) {
            width += advances[g];
            if (properties[g] & zero_width) continue;
            if (first == end) first = g;
            last = g;
        }
        if (first == end) continue; // nothing here takes spacing
        float before = 0, behind = 0, lead = leading, trail = trailing;
        if (width < minimum) {
            before = behind = (minimum - width) / 2;
            width = minimum;
        }
        // Negative spacing stops at the least width a cluster may have.
        if (lead < 0 && trail < 0) {
            if (const auto lack = minimum - (width + lead + trail); lack > 0) {
                lead += lack / 2;
                trail += lack / 2;
            }
        } else if (lead < 0) lead = std::max(lead, minimum - width);
        else if (trail < 0) trail = std::max(trail, minimum - width);
        before += lead;
        behind += trail;
        advances[first] += before;
        advances[last] += behind;
        for (auto g = begin; g <= first; ++g) offsets[g].advance += before;
        for (auto g = last + 1; g < end; ++g) offsets[g].advance -= behind;
    }
}

// ----------------------------------------------------------- guest sources

std::u16string source_text(Host& h, Call& c, Va source, Word position, Word length) {
    std::u16string out;
    Block block(h, 16);
    while (out.size() < length) {
        block.write(0, Va{});
        block.write(8, Word{});
        check(Com::invoke(c, source, 3, {position + out.size(), block, block + 8}));
        const auto text = block.read<Va>();
        const auto size = std::min<std::size_t>(block.read<Word>(8), length - out.size());
        if (!text || !size) break;
        const auto at = out.size();
        out.resize(at + size);
        c.memory.read(text, out.data() + at, size * 2);
    }
    return out;
}

std::u16string source_locale(Host& h, Call& c, Va source, Word position) {
    Block block(h, 16);
    if (Word(Com::invoke(c, source, 6, {position, block + 8, block})) & 0x80000000u) return {};
    const auto name = block.read<Va>();
    return name ? c.wide(name, 128) : std::u16string();
}

// ----------------------------------------------------------------- analyzer

namespace {

class TextAnalyzer final : public Object {
public:
    explicit TextAnalyzer(Host& h) : Object(h, analyzer_class) {}

    std::vector<FeatureRange> features(Call& c, Va lists, Va lengths, Word count) {
        std::vector<FeatureRange> out;
        if (!lists || !lengths || !count) return out;
        const auto sets = array<Va>(c, lists, count);
        const auto sizes = array<Word>(c, lengths, count);
        for (Word i = 0; i < count; ++i) {
            out.push_back({sizes[i], {}});
            if (!sets[i]) continue;
            struct { Va features; Word count, padding; } set;
            c.memory.read(sets[i], &set, 16);
            out.back().features = array<Feature>(c, set.features, set.count);
        }
        return out;
    }

    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: { // AnalyzeScript(source, position, length, sink)
            const auto text = source_text(host, c, c.arg(1), word(c, 2), word(c, 3));
            Block block(host, 16);
            for (const auto& run : itemize(text)) {
                block.write(0, run.analysis);
                check(Com::invoke(c, c.arg(4), 3, {word(c, 2) + run.start, run.length, block}));
            }
            return ok;
        }
        case 4: { // AnalyzeBidi
            const auto text = source_text(host, c, c.arg(1), word(c, 2), word(c, 3));
            if (text.empty()) return ok;
            const auto base = Word(Com::invoke(c, c.arg(1), 5, {})) == 1;
            const auto levels = unicode::bidi(text, base);
            for (std::size_t at = 0, end; at < text.size(); at = end) {
                for (end = at + 1; end < text.size() && levels.resolved[end] == levels.resolved[at] &&
                                   levels.explicit_[end] == levels.explicit_[at];) ++end;
                check(Com::invoke(c, c.arg(4), 5, {word(c, 2) + at, end - at, levels.explicit_[at], levels.resolved[at]}));
            }
            return ok;
        }
        case 5: { // AnalyzeNumberSubstitution
            const Word begin = word(c, 2), length = word(c, 3);
            Block block(host, 16);
            for (Word at = 0; at < length;) {
                block.write(0, Va{});
                block.write(8, Word{});
                check(Com::invoke(c, c.arg(1), 7, {begin + at, block + 8, block}));
                const auto size = std::min(block.read<Word>(8), length - at);
                if (!size) break;
                if (const auto substitution = block.read<Va>())
                    check(Com::invoke(c, c.arg(4), 6, {begin + at, size, substitution}));
                at += size;
            }
            return ok;
        }
        case 6: { // AnalyzeLineBreakpoints
            if (!word(c, 3)) return ok;
            const auto text = source_text(host, c, c.arg(1), word(c, 2), word(c, 3));
            if (text.empty()) return ok;
            const auto points = breakpoints(text);
            Block block(host, points.size());
            store(c, block, points);
            return Va(Word(Com::invoke(c, c.arg(4), 4, {word(c, 2), points.size(), block})));
        }
        case 7: return glyphs(c);
        case 8: return placements(c, false);
        case 9: return placements(c, true);
        case 10: { // ApplyCharacterSpacing
            const auto minimum = real(c, 3);
            const Word length = word(c, 4), count = word(c, 5);
            if (minimum < 0) {
                if (c.arg(10) != c.arg(7)) store(c, c.arg(10), std::vector<float>(count));
                if (c.arg(11) != c.arg(8)) store(c, c.arg(11), array<Offset>(c, c.arg(8), count));
                return invalid;
            }
            const auto clusters = array<Short>(c, c.arg(6), length), properties = array<Short>(c, c.arg(9), count);
            auto advances = array<float>(c, c.arg(7), count);
            auto offsets = array<Offset>(c, c.arg(8), count);
            space_clusters(real(c, 1), real(c, 2), minimum, clusters, properties, advances, offsets);
            store(c, c.arg(10), advances);
            store(c, c.arg(11), offsets);
            return ok;
        }
        case 11: { // GetBaseline(face, baseline, vertical, simulation, script, locale, coordinate, exists)
            put(c, 7, std::int32_t{});
            put(c, 8, Word{});
            const auto kind = word(c, 2);
            if (kind > 8) return invalid;
            const auto& face = host.get<FontFace>(c.arg(1));
            const auto found = base_coordinate(*face.design, kind, word(c, 3), script_name(Short(c.arg(5))));
            if (found) put(c, 8, Word{1});
            put(c, 7, found ? *found : word(c, 4) ? simulated_baseline(*face.design, kind) : 0);
            return ok;
        }
        case 12: return orientation(c);
        case 13: case 19: { // GetGlyphOrientationTransform(angle, sideways[, origin x, origin y], transform)
            const unsigned out = slot == 13 ? 3 : 5;
            const auto angle = word(c, 1);
            if (angle > 3) {
                put(c, out, std::array<float, 6>{});
                return invalid;
            }
            const auto turns = (angle + (word(c, 2) ? 1 : 0)) & 3;
            constexpr Matrix table[]{{1, 0, 0, 1}, {0, 1, -1, 0}, {-1, 0, 0, -1}, {0, -1, 1, 0}};
            auto m = table[turns];
            if (slot == 19) {
                const auto x = real(c, 3), y = real(c, 4);
                if (turns && (x != 0 || y != 0)) {
                    m.dx = turns == 1 ? x + y : turns == 2 ? x + x : x - y;
                    m.dy = turns == 1 ? y - x : turns == 2 ? y + y : y + x;
                }
            }
            put(c, out, m);
            return ok;
        }
        case 14: { // GetScriptProperties(script, properties)
            const auto id = Short(c.arg(1));
            if (id >= std::size(scripts)) return invalid;
            const auto& s = scripts[id];
            const std::string_view name = s.four;
            const auto among = [&](std::initializer_list<std::string_view> list) { return std::ranges::find(list, name) != list.end(); };
            const bool cursive = among({"Arab", "Syrc", "Mong", "Nkoo", "Phag", "Mand"});
            const bool wide = among({"Hani", "Hira", "Kana", "Bopo", "Yiii"});
            const bool wordless = wide || among({"Thai", "Laoo", "Khmr", "Mymr", "Java", "Bali", "Tibt", "Talu", "Lana"});
            const bool connected = among({"Deva", "Beng", "Guru", "Tibt"});
            Word iso;
            std::memcpy(&iso, s.four, 4);
            const Word flags = Word(complex_script(id) && !cursive) | Word(!wordless) << 1 |
                               Word(!cursive && !connected) << 2 | Word(wide || name == "Hang") << 3 |
                               Word(among({"Thai", "Laoo"})) << 4 | Word(connected) << 5 | Word(cursive) << 6;
            put(c, 2, std::array<Word, 5>{iso, s.number, 1, name == "Arab" || name == "Syrc" ? 0x640u : 0x20u, flags});
            return ok;
        }
        case 15: return complexity(c);
        case 16: { // GetJustificationOpportunities(face, em, script, length, glyphs, text, clusters, properties, out)
            const Word length = word(c, 4), count = word(c, 5);
            const auto properties = array<Short>(c, c.arg(8), count);
            array<Short>(c, c.arg(7), length);
            const auto em = real(c, 2);
            std::vector<Opportunity> out(count);
            for (Word g = 0; g < count; ++g) {
                const auto kind = properties[g] & justification_mask;
                auto& o = out[g];
                if (kind == just_blank || kind == arabic_blank)
                    o = {0, std::numeric_limits<float>::infinity(), em / 5, 1 | 1 << 8 | 1 << 16 | 1 << 19};
                else if (kind == just_character) o = {0, 0, 0, 2 | 2 << 8 | 1 << 16 | 1 << 17 | 1 << 19};
            }
            store(c, c.arg(9), out);
            return ok;
        }
        case 17: return justify(c);
        case 18: { // GetJustifiedGlyphs: spaces take all the extra width, so no glyph is added
            const Word length = word(c, 4), count = word(c, 5);
            put(c, 13, count);
            if (word(c, 6) < count) return insufficient;
            store(c, c.arg(14), array<Short>(c, c.arg(7), length));
            store(c, c.arg(15), array<Short>(c, c.arg(8), count));
            store(c, c.arg(16), array<float>(c, c.arg(10), count));
            store(c, c.arg(17), array<Offset>(c, c.arg(11), count));
            return ok;
        }
        case 20: { // GetTypographicFeatures(face, script, locale, capacity, count, tags)
            const auto& face = host.get<FontFace>(c.arg(1));
            const auto locale = c.arg(3) ? c.wide(c.arg(3), 128) : std::u16string();
            std::vector<Word> tags;
            for (const auto name : {tag("GSUB"), tag("GPOS")})
                for (const auto& [feature, lookups] : Layout(face.design->table(name), script_name(Short(c.arg(2))), locale).features)
                    if (std::ranges::find(tags, feature) == tags.end()) tags.push_back(feature);
            return fill(c, 6, word(c, 4), 5, tags);
        }
        case 21: { // CheckTypographicFeature(face, script, locale, feature, count, glyphs, applies)
            const auto& face = host.get<FontFace>(c.arg(1));
            const auto locale = c.arg(3) ? c.wide(c.arg(3), 128) : std::u16string();
            const auto glyphs = array<Short>(c, c.arg(6), word(c, 5));
            std::vector<Byte> out(glyphs.size());
            for (const auto name : {tag("GSUB"), tag("GPOS")}) {
                const Layout layout(face.design->table(name), script_name(Short(c.arg(2))), locale);
                for (const auto& [feature, lookups] : layout.features) {
                    if (feature != word(c, 4)) continue;
                    for (std::size_t g = 0; g < glyphs.size(); ++g)
                        for (const auto lookup : lookups)
                            if (!out[g] && layout.starts(lookup, glyphs[g], name == tag("GPOS"))) out[g] = 1;
                }
            }
            store(c, c.arg(7), out);
            return ok;
        }
        default: return unsupported;
        }
    }

private:
    // Expansion and compression priorities take 8 bits each, then the flags
    // for residual expansion, residual compression, leading and trailing edge.
    struct Opportunity { float least{}, most{}, compression{}; Word flags{}; };

    Va glyphs(Call& c) {
        // (text, length, face, sideways, rtl, script, locale, digits, features, lengths, ranges,
        //  capacity, clusters, text properties, glyphs, glyph properties, count)
        const auto& face = host.get<FontFace>(c.arg(3));
        const auto units = array<char16_t>(c, c.arg(1), word(c, 2));
        const auto analysis = c.memory.read<ScriptAnalysis>(c.arg(6));
        const auto run = shape_text(*face.design, {units.data(), units.size()}, word(c, 4), word(c, 5), analysis.script,
                                    c.arg(7) ? c.wide(c.arg(7), 128) : std::u16string(),
                                    features(c, c.arg(9), c.arg(10), word(c, 11)), host.as<NumberSubstitution>(c.arg(8)));
        const auto count = Word(run.shaped.glyphs.size());
        if (c.arg(17)) put(c, 17, count);
        if (count > word(c, 12)) return insufficient;
        store(c, c.arg(13), run.shaped.clusters);
        store(c, c.arg(14), run.text_properties);
        store(c, c.arg(15), run.shaped.glyphs);
        store(c, c.arg(16), run.glyph_properties);
        return ok;
    }

    Va placements(Call& c, bool gdi) {
        // (text, clusters, text properties, length, glyphs, glyph properties, count, face, em,
        //  [pixels per dip, transform, natural,] sideways, rtl, script, locale, features, lengths,
        //  ranges, advances, offsets)
        const Word length = word(c, 4), count = word(c, 7);
        if (!count) return ok;
        const unsigned i = gdi ? 13 : 10;
        const auto& face = host.get<FontFace>(c.arg(8));
        const auto& d = *face.design;
        const auto em = double(real(c, 9));
        const bool sideways = word(c, i), rtl = word(c, i + 1);
        const auto glyphs = array<Short>(c, c.arg(5), count), properties = array<Short>(c, c.arg(6), count);
        const auto units = array<char16_t>(c, c.arg(1), length);
        const auto analysis = c.arg(i + 2) ? c.memory.read<ScriptAnalysis>(c.arg(i + 2)) : ScriptAnalysis{};
        // The font's positioning needs the text; glyphs the caller changed
        // since only have their own advances.
        std::vector<double> widths(count);
        std::vector<std::pair<double, double>> moves(count);
        const auto run = shape_text(d, {units.data(), units.size()}, sideways, rtl, analysis.script,
                                    c.arg(i + 3) ? c.wide(c.arg(i + 3), 128) : std::u16string(),
                                    features(c, c.arg(i + 4), c.arg(i + 5), word(c, i + 6)));
        if (run.shaped.glyphs == glyphs) {
            widths = run.shaped.advances;
            moves = run.shaped.offsets;
        } else
            for (Word g = 0; g < count; ++g)
                widths[g] = sideways ? d.glyph_metrics(glyphs[g], 0).height : d.advance(glyphs[g]);
        const double scale = em / d.units, pixels = gdi ? real(c, 10) : 1;
        std::vector<float> advances(count);
        std::vector<Offset> offsets(count);
        for (Word g = 0; g < count; ++g) {
            advances[g] = float(widths[g] * scale);
            if (gdi && pixels > 0) {
                const auto nominal = sideways ? d.glyph_metrics(glyphs[g], 0).height : d.advance(glyphs[g]);
                const auto adjusted = std::floor((widths[g] - nominal) * scale * pixels + 0.5) / pixels;
                advances[g] = float((sideways ? std::floor(nominal * scale * pixels + 0.5) / pixels
                                              : face.gdi_advance(glyphs[g], em, pixels)) + adjusted);
            }
            if (properties[g] & zero_width) advances[g] = 0;
            offsets[g] = {float(moves[g].first * scale), float(moves[g].second * scale)};
        }
        store(c, c.arg(i + 7), advances);
        store(c, c.arg(i + 8), offsets);
        return ok;
    }

    Va complexity(Call& c) { // (text, length, face, simple, read, glyphs)
        put(c, 4, Word{});
        put(c, 5, Word{});
        auto* face = host.as<FontFace>(c.arg(3));
        if (!face) return invalid;
        const auto length = word(c, 2);
        // Never read past the end of the first run: the length may be an upper bound.
        std::vector<Short> glyphs;
        const auto at = [&](Word i) { return c.memory.read<char16_t>(c.arg(1) + 2 * Va(i)); };
        const auto next = [&](Word i) -> std::pair<char32_t, unsigned> {
            const char16_t pair[]{at(i), unicode::high(at(i)) && i + 1 < length ? at(i + 1) : u'\0'};
            return unicode::decode({pair, 2}, 0);
        };
        Word i = 0;
        while (i < length) {
            const auto [ch, units] = next(i);
            if (!simple_character(ch)) break;
            glyphs.push_back(face->design->glyph(ch));
            i += units;
        }
        // A mark takes the character it follows with it.
        const bool attached = i && i < length && unicode::mark(next(i).first);
        const bool simple = i == length || (i && !attached);
        if (!simple) {
            i = attached ? i : 0;
            while (i < length) {
                const auto [ch, units] = next(i);
                if (simple_character(ch)) break;
                i += units;
                if (!ch) break;
            }
        }
        put(c, 4, Word(simple));
        put(c, 5, i);
        if (simple) store(c, c.arg(6), glyphs);
        return ok;
    }

    Va justify(Call& c) { // (width, count, opportunities, advances, offsets, new advances, new offsets)
        const auto count = word(c, 2);
        const auto opportunities = array<Opportunity>(c, c.arg(3), count);
        auto advances = array<float>(c, c.arg(4), count);
        auto offsets = array<Offset>(c, c.arg(5), count);
        double rest = real(c, 1) - std::accumulate(advances.begin(), advances.end(), 0.0);
        const bool grow = rest > 0;
        const auto priority = [&](const Opportunity& o) { return o.flags >> (grow ? 0 : 8) & 0xff; };
        std::vector<double> extra(count);
        std::set<Word> levels;
        for (const auto& o : opportunities) if (priority(o)) levels.insert(priority(o));
        const auto share = [&](const auto& chosen, const auto& limit) {
            for (;;) {
                std::vector<Word> open;
                for (Word g = 0; g < count; ++g)
                    if (chosen(opportunities[g]) && std::abs(extra[g]) < limit(opportunities[g])) open.push_back(g);
                if (open.empty() || std::abs(rest) < 1e-6) return;
                const auto part = rest / double(open.size());
                bool limited = false;
                for (const auto g : open) {
                    const auto room = limit(opportunities[g]) - std::abs(extra[g]);
                    const auto given = grow ? std::min(part, room) : std::max(part, -room);
                    limited |= std::abs(given) < std::abs(part);
                    extra[g] += given;
                    rest -= given;
                }
                if (!limited) return;
            }
        };
        for (const auto level : levels)
            share([&](const Opportunity& o) { return priority(o) == level; },
                  [&](const Opportunity& o) { return double(grow ? o.most : o.compression); });
        for (const auto level : levels) // what the limits left over
            share([&](const Opportunity& o) { return priority(o) == level && (o.flags >> (grow ? 16 : 17) & 1); },
                  [&](const Opportunity&) { return std::numeric_limits<double>::infinity(); });
        for (Word g = 0; g < count; ++g) {
            advances[g] += float(extra[g]);
            const bool leading = opportunities[g].flags >> 18 & 1, trailing = opportunities[g].flags >> 19 & 1;
            if (leading) offsets[g].advance += float(trailing ? extra[g] / 2 : extra[g]);
        }
        store(c, c.arg(6), advances);
        store(c, c.arg(7), offsets);
        return ok;
    }

    Va orientation(Call& c) { // AnalyzeVerticalGlyphOrientation(source1, position, length, sink1)
        const Word begin = word(c, 2);
        const auto text = source_text(host, c, c.arg(1), begin, word(c, 3));
        const auto runs = itemize(text);
        Block block(host, 16);
        for (std::size_t at = 0; at < text.size();) {
            block.write(0, std::array<Word, 3>{});
            check(Com::invoke(c, c.arg(1), 8, {begin + at, block, block + 4, block + 8}));
            const auto stacked = block.read<Word>(4) == 1;
            const auto level = block.read<Byte>(8);
            const auto end = std::min<std::size_t>(text.size(), at + std::max<Word>(block.read<Word>(), 1));
            struct Way { Word angle; bool sideways, rtl; bool operator==(const Way&) const = default; };
            const auto way = [&](std::size_t i) -> Way {
                const auto ch = unicode::decode(text, i).first;
                const auto run = std::ranges::find_if(runs, [&](const auto& r) { return i < r.start + r.length; });
                const auto name = script_name(run->analysis.script);
                const bool rtl = level & 1;
                if (name == "Mong" || name == "Phag") return {0, false, false}; // drawn for vertical lines
                if (unicode::upright(ch) || (stacked && !complex_script(run->analysis.script))) return {rtl ? 2u : 0u, true, rtl};
                return {rtl ? 3u : 1u, false, rtl};
            };
            while (at < end) {
                const auto first = way(at);
                auto stop = at + unicode::decode(text, at).second;
                while (stop < end && (unicode::mark(unicode::decode(text, stop).first) || way(stop) == first))
                    stop += unicode::decode(text, stop).second;
                stop = std::min(stop, end);
                check(Com::invoke(c, c.arg(4), 7, {begin + at, stop - at, first.angle, level, first.sideways, first.rtl}));
                at = stop;
            }
        }
        return ok;
    }
};

} // namespace

Ptr<Object> make_analyzer(Host& h) { return h.make<TextAnalyzer>(); }

} // namespace transmute::win64::dwrite
