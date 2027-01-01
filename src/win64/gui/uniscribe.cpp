#include "win64/gui/uniscribe.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/dwrite_analysis.hpp"
#include "win64/gui/dwrite_design.hpp"
#include "win64/gui/gdi_text.hpp"
#include "win64/gui/unicode.hpp"
#include "win64/gui/uniscribe_items.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <unordered_map>

namespace transmute::win64 {

using namespace uniscribe;
using dwrite::Failure;
using dwrite::Feature;
using dwrite::FeatureRange;

namespace {

constexpr Word ok = 0, no = 1, invalid = 0x80070057u, pending = 0x8000000au, no_memory = 0x8007000eu,
               failed = 0x80004005u, bad_handle = 0x80070006u, not_in_font = 0x80040200u;

struct Abc { int a{}; Word b{}; int c{}; };
struct GlyphOffset { int along{}, up{}; };                    // GOFFSET
struct Properties { Word first{}, second{}; };                // SCRIPT_PROPERTIES
struct FontProperties { int size; Short blank, fallback, bad, kashida; int kashida_width; };
static_assert(sizeof(FontProperties) == 16);
struct Rect { int left{}, top{}, right{}, bottom{}; };

using Metric = gdi::TextMetric<char16_t>;

enum : Word { // SSA flags of ScriptStringAnalyse
    password = 1, tabs = 2, clip = 4, fit = 8, fall_back = 0x20, breaks = 0x40, rtl_text = 0x100, hotkey = 0x400,
    link = 0x1000, hide_hotkey = 0x2000
};

struct Service { std::string_view name; unsigned id; };
enum : unsigned {
    free_cache, itemize_text, itemize_open, layout_runs, shape_run, shape_open, place_run, place_open, text_out, justify,
    break_text, cp_to_x, x_to_cp, logical_width, apply_width, get_cmap, glyph_abc, properties, font_properties, cache_height,
    is_complex, record_digits, apply_digits, script_tags, language_tags, feature_tags, string_analyse, string_free, string_out,
    string_cp_to_x, string_x_to_cp, string_widths, string_order, string_validate, string_size, string_attributes, string_chars
};
constexpr Service services[]{
    {"ScriptFreeCache", free_cache}, {"ScriptItemize", itemize_text}, {"ScriptItemizeOpenType", itemize_open},
    {"ScriptLayout", layout_runs}, {"ScriptShape", shape_run}, {"ScriptShapeOpenType", shape_open},
    {"ScriptPlace", place_run}, {"ScriptPlaceOpenType", place_open}, {"ScriptTextOut", text_out}, {"ScriptJustify", justify},
    {"ScriptBreak", break_text}, {"ScriptCPtoX", cp_to_x}, {"ScriptXtoCP", x_to_cp}, {"ScriptGetLogicalWidths", logical_width},
    {"ScriptApplyLogicalWidth", apply_width}, {"ScriptGetCMap", get_cmap}, {"ScriptGetGlyphABCWidth", glyph_abc},
    {"ScriptGetProperties", properties}, {"ScriptGetFontProperties", font_properties}, {"ScriptCacheGetHeight", cache_height},
    {"ScriptIsComplex", is_complex}, {"ScriptRecordDigitSubstitution", record_digits},
    {"ScriptApplyDigitSubstitution", apply_digits}, {"ScriptGetFontScriptTags", script_tags},
    {"ScriptGetFontLanguageTags", language_tags}, {"ScriptGetFontFeatureTags", feature_tags},
    {"ScriptStringAnalyse", string_analyse}, {"ScriptStringFree", string_free}, {"ScriptStringOut", string_out},
    {"ScriptStringCPtoX", string_cp_to_x}, {"ScriptStringXtoCP", string_x_to_cp},
    {"ScriptStringGetLogicalWidths", string_widths}, {"ScriptStringGetOrder", string_order},
    {"ScriptStringValidate", string_validate}, {"ScriptString_pSize", string_size}, {"ScriptString_pLogAttr", string_attributes},
    {"ScriptString_pcOutChars", string_chars}};

const Service* find(std::string_view name) {
    const auto it = std::ranges::find(services, name, &Service::name);
    return it == std::end(services) ? nullptr : it;
}

// Everything that depends on one font at one size: what a SCRIPT_CACHE is.
struct Cache {
    Va address{};
    unsigned references{};
    std::string key;
    gdi::Font font;
    Metric metric;
    std::shared_ptr<const offscreen::fonts::Realized> realized;
    dwrite::DesignPtr design;
    double across{}, up{};                       // logical units per design unit
    std::unordered_map<char16_t, Short> glyphs;  // GDI's character map
    std::unordered_map<Word, Abc> widths;        // by glyph, or by character above 0xffff
    struct Position { double advance, along, up; };
    // Clusters whose glyphs do not simply follow each other, in reading order.
    std::map<std::vector<Short>, std::vector<Position>> clusters;
    Short blank{};
};

struct Shape {
    std::vector<Short> glyphs, clusters, attributes, alone;
    bool missing{};                              // characters without a glyph
};

} // namespace

struct Uniscribe::Impl {
    Memory& memory;
    VirtualMemory& vm;
    SystemCall system;
    std::mutex mutex;
    std::map<std::string, std::unique_ptr<Cache>> by_key;
    std::unordered_map<Va, Cache*> caches;
    std::map<const void*, std::weak_ptr<const dwrite::Design>> designs;
    Va property_table{};

    struct Piece { // one item of an analysed string
        std::size_t start{}, length{};
        Analysis analysis;
        Shape shape;
        std::vector<int> advances;
        std::vector<GlyphOffset> offsets;
        Placed placed() const { return {shape.clusters, advances, analysis}; }
    };
    struct Text {
        Va address{}, attributes{};
        Va dc{}, cache{};
        std::u16string characters;
        std::vector<Piece> pieces;
        std::vector<int> order;                  // visual to logical
        std::vector<std::size_t> underlined;
        int width{};
    };
    std::unordered_map<Va, std::unique_ptr<Text>> texts;

    Impl(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}

    // ------------------------------------------------------------- helpers

    class Scratch {
        VirtualMemory& vm_;
        Va address_;
    public:
        Scratch(Impl& i, std::size_t bytes) : vm_(i.vm), address_(i.allocate(bytes)) {}
        ~Scratch() { vm_.release(address_); }
        Scratch(const Scratch&) = delete;
        operator Va() const { return address_; }
    };
    Va allocate(std::size_t bytes) {
        const auto address = vm.allocate(std::max<std::size_t>(bytes, 16), true);
        if (!address) throw Failure{no_memory};
        return address;
    }
    Va gdi(Call& c, std::string_view name, std::initializer_list<Va> args) {
        return system(c, name, std::span(args.begin(), args.size()));
    }
    template<class T> std::vector<T> read(Va address, std::size_t count) {
        if (count > (1u << 24)) throw Failure{invalid};
        std::vector<T> out(count);
        if (count) memory.read(address, out.data(), count * sizeof(T));
        return out;
    }
    template<class T> void write(Va address, const std::vector<T>& values) {
        if (address && !values.empty()) memory.write(address, values.data(), values.size() * sizeof(T));
    }
    std::u16string characters(Va address, std::size_t count) {
        if (count > (1u << 24)) throw Failure{invalid};
        std::u16string out(count, 0);
        if (count) memory.read(address, out.data(), count * 2);
        return out;
    }
    static int number(Call& c, unsigned i) { return int(Word(c.arg(i))); }

    // -------------------------------------------------------------- caches

    // The cache a caller holds, or one for the font its DC selects.
    Cache& cache(Call& c, Va dc, Va holder) {
        if (!holder) throw Failure{invalid};
        if (const auto held = memory.read<Va>(holder)) {
            const auto it = caches.find(held);
            if (it == caches.end()) throw Failure{invalid};
            return *it->second;
        }
        if (!dc) throw Failure{pending};
        auto& made = open(c, dc);
        ++made.references;
        memory.write(holder, made.address);
        return made;
    }

    Cache& open(Call& c, Va dc) {
        Scratch block(*this, sizeof(gdi::Font) + sizeof(Metric));
        const auto handle = gdi(c, "GetCurrentObject", {dc, 6});
        if (!handle || !gdi(c, "GetObjectW", {handle, sizeof(gdi::Font), block}) ||
            !gdi(c, "GetTextMetricsW", {dc, block + sizeof(gdi::Font)}))
            throw Failure{bad_handle};
        auto font = memory.read<gdi::Font>(block);
        const auto metric = memory.read<Metric>(block + sizeof(gdi::Font));
        const auto end = std::ranges::find(font.family, u'\0');
        std::fill(end, std::end(font.family), u'\0');
        if (std::size(font.family) && end == std::end(font.family)) font.family[31] = 0;
        std::string key(reinterpret_cast<const char*>(&font), sizeof(font));
        key.append(reinterpret_cast<const char*>(&metric), sizeof(metric));
        key += std::to_string(offscreen::fonts::generation());
        auto& slot = by_key[key];
        if (slot) return *slot;
        slot = std::make_unique<Cache>();
        slot->key = key;
        slot->font = font;
        slot->metric = metric;
        slot->realized = offscreen::fonts::realize(gdi::style(font));
        if (const auto face = dwrite::realized_face(*slot->realized)) {
            // A design of our own: the shared ones belong to DirectWrite's lock.
            auto& known = designs[face.get()];
            slot->design = known.lock();
            if (!slot->design || slot->design->face != face) known = slot->design = std::make_shared<const dwrite::Design>(face, std::vector<dwrite::Axis>{});
            slot->up = double(metric.height - metric.internal) / slot->design->units;
            slot->across = slot->up * slot->realized->stretch;
        }
        slot->address = allocate(16);
        caches.emplace(slot->address, slot.get());
        slot->blank = character_map(c, dc, *slot, u" ").front();
        return *slot;
    }

    void release(Va holder) {
        const auto it = caches.find(memory.read<Va>(holder));
        memory.write(holder, Va{});
        if (it == caches.end() || --it->second->references) return;
        const auto key = it->second->key;
        vm.release(it->first);
        caches.erase(it);
        by_key.erase(key);
        std::erase_if(designs, [](const auto& d) { return d.second.expired(); });
    }

    std::vector<Short> character_map(Call& c, Va dc, Cache& at, std::u16string_view text) {
        if (at.glyphs.size() > 16384) at.glyphs.clear();
        std::u16string unknown;
        for (const auto ch : text) if (!at.glyphs.contains(ch) && unknown.find(ch) == unknown.npos) unknown += ch;
        if (!unknown.empty()) {
            if (!dc) throw Failure{pending};
            const auto size = unknown.size() * 2;
            Scratch block(*this, size * 2);
            memory.write(block, unknown.data(), size);
            if (Word(gdi(c, "GetGlyphIndicesW", {dc, block, unknown.size(), block + size, 0})) == ~0u) throw Failure{failed};
            const auto found = read<Short>(block + size, unknown.size());
            for (std::size_t i = 0; i < unknown.size(); ++i) at.glyphs.emplace(unknown[i], found[i]);
        }
        std::vector<Short> out;
        for (const auto ch : text) out.push_back(at.glyphs.at(ch));
        return out;
    }

    // Widths as GDI draws them. Characters stand for glyphs when `direct`.
    std::vector<Abc> widths(Call& c, Va dc, Cache& at, std::span<const Short> glyphs, bool direct) {
        if (at.widths.size() > 16384) at.widths.clear();
        const Word page = direct ? 0x10000 : 0;
        std::vector<Short> unknown;
        for (const auto g : glyphs)
            if (!at.widths.contains(g | page) && std::ranges::find(unknown, g) == unknown.end()) unknown.push_back(g);
        if (!unknown.empty()) {
            if (!dc) throw Failure{pending};
            Scratch one(*this, sizeof(Abc));
            const bool bitmap = gdi::choose(at.font).bitmap; // no side bearings
            for (const auto g : unknown) {
                Abc abc;
                const bool scalable = bitmap ? false : direct ? gdi(c, "GetCharABCWidthsW", {dc, g, g, one}) != 0
                                             : gdi(c, "GetCharABCWidthsI", {dc, g, 1, 0, one}) != 0;
                if (scalable) abc = memory.read<Abc>(one);
                else if (direct ? gdi(c, "GetCharWidth32W", {dc, g, g, one}) : gdi(c, "GetCharWidthI", {dc, g, 1, 0, one}))
                    abc.b = memory.read<Word>(one);
                else throw Failure{failed};
                at.widths.emplace(g | page, abc);
            }
        }
        std::vector<Abc> all;
        for (const auto g : glyphs) all.push_back(at.widths.at(g | page));
        return all;
    }

    // ------------------------------------------------------------- shaping

    static bool joiner(char16_t ch) { return ch >= 0x200b && ch <= 0x200d; }

    // `text` in reading order gives glyphs in reading order.
    Shape shape(Call& c, Va dc, Cache& at, Analysis analysis, std::u16string text, std::span<const FeatureRange> features) {
        const auto& kind = kinds()[std::min<std::size_t>(analysis.script(), kinds().size() - 1)];
        Shape out;
        const auto size = text.size();
        out.alone.resize(size);
        for (std::size_t i = 0; i < size; ++i) out.alone[i] = unicode::white_space(text[i]) && !kind.control;
        const auto each = [&] { // a glyph for each character
            out.clusters.resize(size);
            std::iota(out.clusters.begin(), out.clusters.end(), Short(0));
            out.attributes.assign(size, Attribute::cluster_start | 2);
            for (std::size_t i = 0; i < size; ++i) if (unicode::white_space(text[i])) out.attributes[i] = Attribute::cluster_start | 4;
        };
        if (analysis.has(Analysis::no_glyphs)) {
            each();
            for (std::size_t i = 0; i < size; ++i) {
                const bool hidden = joiner(text[i]);
                out.glyphs.push_back(hidden ? u' ' : text[i]);
                if (hidden) out.attributes[i] |= Attribute::zero_width;
            }
            return out;
        }
        if (kind.zero && kind.numeric) for (auto& ch : text) if (ch >= u'0' && ch <= u'9') ch = char16_t(kind.zero + (ch - u'0'));
        if (kind.control || !at.design || at.design->symbol) {
            each();
            out.glyphs = kind.control ? std::vector<Short>(size, at.blank) : character_map(c, dc, at, text);
            if (kind.control) for (auto& a : out.attributes) a |= Attribute::zero_width;
            out.missing = std::ranges::find(out.glyphs, 0) != out.glyphs.end();
            return out;
        }
        Short script = dwrite::common_script;
        for (const auto& run : dwrite::itemize(text))
            if (run.analysis.script > 2) { script = run.analysis.script; break; }
        auto run = dwrite::shape_text(*at.design, text, false, analysis.has(Analysis::rtl), script, u"", features);
        auto& shaped = run.shaped;
        out.glyphs = shaped.glyphs;
        out.clusters = shaped.clusters;
        for (const auto p : run.glyph_properties)
            out.attributes.push_back(p & (Attribute::justification | Attribute::cluster_start | Attribute::diacritic | Attribute::zero_width));
        // Justification as this library reports it: the letters of most complex
        // scripts take none, and Thai and Lao take it after the last mark.
        const auto extent = [&](std::size_t g) {
            auto end = g + 1;
            while (end < out.glyphs.size() && !(out.attributes[end] & Attribute::cluster_start)) ++end;
            return end;
        };
        static const std::array none_kinds = [] {
            std::array<unsigned, 14> out{};
            constexpr char32_t samples[]{0x905, 0x985, 0xa05, 0xa85, 0xb05, 0xb85, 0xc05, 0xc85, 0xd05, 0xd85, 0xf40, 0x710, 0x780, 0x1000};
            for (std::size_t i = 0; i < std::size(samples); ++i) out[i] = kind_of(samples[i]);
            return out;
        }();
        static const unsigned thai = kind_of(0xe01), lao = kind_of(0xe81);
        const bool unjustified = std::ranges::find(none_kinds, analysis.script()) != none_kinds.end();
        const bool after_marks = analysis.script() == thai || analysis.script() == lao;
        for (std::size_t g = 0; g < out.glyphs.size() && (unjustified || after_marks); g = extent(g)) {
            const auto end = extent(g);
            if ((out.attributes[g] & Attribute::justification) != 2) continue;
            out.attributes[g] &= Short(~Attribute::justification);
            if (after_marks && end < out.glyphs.size()) out.attributes[end - 1] |= 2;
        }
        for (std::size_t i = 0; i < size;) {
            const auto g = out.clusters[i];
            auto end = i + 1;
            while (end < size && out.clusters[end] == g) ++end;
            // Joiners show nothing when they have a glyph of their own.
            if (extent(g) - g == end - i)
                for (auto j = i; j < end; ++j)
                    if (joiner(text[j])) {
                        out.glyphs[g + (j - i)] = at.blank;
                        out.attributes[g + (j - i)] |= Attribute::zero_width;
                    }
            for (; i < end; ++i)
                if (!out.glyphs[g] && !unicode::white_space(text[i]) && kind_of(text[i]) < inherits) out.missing = true;
        }
        // Positions a later ScriptPlace cannot work out from glyphs alone.
        for (std::size_t g = 0; g < out.glyphs.size();) {
            auto end = g + 1;
            while (end < out.glyphs.size() && !(out.attributes[end] & Attribute::cluster_start)) ++end;
            bool plain = end == g + 1;
            for (auto i = g; i < end; ++i) plain &= shaped.offsets[i] == std::pair<double, double>{};
            if (!plain) {
                if (at.clusters.size() > 8192) at.clusters.clear();
                auto& kept = at.clusters[{out.glyphs.begin() + long(g), out.glyphs.begin() + long(end)}];
                kept.clear();
                for (auto i = g; i < end; ++i) {
                    const double natural = at.design->advance(out.glyphs[i]);
                    const double advance = std::abs(shaped.advances[i] - natural) < 1 ? NAN : shaped.advances[i];
                    kept.push_back({advance, shaped.offsets[i].first, shaped.offsets[i].second});
                }
            }
            g = end;
        }
        return out;
    }

    // Shape an item as the caller stores it: visual order for right-to-left
    // text unless the analysis asks for logical order.
    Shape shape_item(Call& c, Va dc, Cache& at, Analysis analysis, std::u16string text, std::span<const FeatureRange> features) {
        static const unsigned arabic = kind_of(0x627);
        // Arabic given as left-to-right is already in visual order.
        const bool visual = analysis.script() == arabic && !analysis.has(Analysis::rtl) && !analysis.has(Analysis::no_glyphs);
        if (visual) {
            std::ranges::reverse(text);
            analysis.bits |= Analysis::rtl;
        }
        auto out = shape(c, dc, at, analysis, std::move(text), features);
        if (visual || (analysis.has(Analysis::rtl) && !analysis.has(Analysis::logical))) {
            std::ranges::reverse(out.glyphs);
            std::ranges::reverse(out.attributes);
            for (auto& cluster : out.clusters) cluster = Short(out.glyphs.size() - 1 - cluster);
        }
        if (visual) {
            std::ranges::reverse(out.clusters);
            std::ranges::reverse(out.alone);
        }
        return out;
    }

    struct Placement { std::vector<int> advances; std::vector<GlyphOffset> offsets; Abc total; };
    Placement place(Call& c, Va dc, Cache& at, Analysis analysis, std::span<const Short> glyphs, std::span<const Short> attributes) {
        Placement out;
        const auto size = glyphs.size();
        const bool direct = analysis.has(Analysis::no_glyphs);
        const auto abc = widths(c, dc, at, glyphs, direct);
        out.offsets.resize(size);
        for (std::size_t i = 0; i < size; ++i)
            out.advances.push_back(attributes[i] & Attribute::zero_width ? 0 : abc[i].a + int(abc[i].b) + abc[i].c);
        if (!direct && !at.clusters.empty()) {
            const bool backwards = analysis.has(Analysis::rtl) && !analysis.has(Analysis::logical);
            const auto index = [&](std::size_t i) { return backwards ? size - 1 - i : i; };
            for (std::size_t i = 0; i < size;) {
                std::vector<Short> cluster{glyphs[index(i)]};
                auto end = i + 1;
                for (; end < size && !(attributes[index(end)] & Attribute::cluster_start); ++end) cluster.push_back(glyphs[index(end)]);
                if (const auto it = at.clusters.find(cluster); it != at.clusters.end())
                    for (std::size_t j = 0; j < cluster.size(); ++j) {
                        const auto& p = it->second[j];
                        const auto g = index(i + j);
                        if (!std::isnan(p.advance) && !(attributes[g] & Attribute::zero_width)) out.advances[g] = int(std::lround(p.advance * at.across));
                        out.offsets[g] = {int(std::lround(p.along * at.across)), int(std::lround(p.up * at.up))};
                    }
                i = end;
            }
        }
        if (size) {
            const int width = std::accumulate(out.advances.begin(), out.advances.end(), 0);
            const bool backwards = analysis.has(Analysis::rtl) && analysis.has(Analysis::logical);
            const auto& first = abc[backwards ? size - 1 : 0];
            const auto& last = abc[backwards ? 0 : size - 1];
            out.total = {first.a, Word(width - first.a - last.c), last.c};
        }
        return out;
    }

    std::vector<FeatureRange> features(Va counts, Va lists, int ranges) {
        std::vector<FeatureRange> out;
        if (ranges <= 0 || !counts || !lists) return out;
        const auto lengths = read<int>(counts, std::size_t(ranges));
        const auto sets = read<Va>(lists, std::size_t(ranges));
        for (std::size_t i = 0; i < lengths.size(); ++i) {
            FeatureRange range{std::size_t(std::max(lengths[i], 0)), {}};
            if (sets[i]) {
                const auto records = memory.read<Va>(sets[i]);
                const auto count = memory.read<int>(sets[i] + 8);
                if (records && count > 0) range.features = read<Feature>(records, std::size_t(count));
            }
            out.push_back(std::move(range));
        }
        return out;
    }

    // ------------------------------------------------------------- drawing

    Word draw(Call& c, Va dc, int x, int y, Word options, Va rect, Analysis analysis, std::vector<Short> glyphs,
              std::vector<int> advances, std::vector<GlyphOffset> offsets) {
        const auto size = glyphs.size();
        const bool rtl = analysis.has(Analysis::rtl);
        offsets.resize(size);
        if (rtl && analysis.has(Analysis::logical)) {
            std::ranges::reverse(glyphs);
            std::ranges::reverse(advances);
            std::ranges::reverse(offsets);
        }
        if (!size && !rect) return ok;
        // The glyphs' own origins as steps from one to the next.
        std::vector<int> steps(size * 2);
        bool level = true;
        int pen = 0, at = 0, height = 0, first = 0, lift = 0;
        for (std::size_t i = 0; i < size; ++i) {
            const int origin = pen + (rtl ? -offsets[i].along : offsets[i].along);
            if (!i) { first = origin; lift = offsets[i].up; }
            else {
                steps[2 * i - 2] = origin - at;
                steps[2 * i - 1] = offsets[i].up - height;
                level &= steps[2 * i - 1] == 0;
            }
            at = origin;
            height = offsets[i].up;
            pen += advances[i];
        }
        if (size) steps[2 * size - 2] = pen - at;
        options &= 0x6; // ETO_OPAQUE and ETO_CLIPPED
        options |= analysis.has(Analysis::no_glyphs) ? 0x1000 : 0x10;
        if (level) {
            for (std::size_t i = 0; i < size; ++i) steps[i] = steps[2 * i];
            steps.resize(size);
        } else options |= 0x2000; // ETO_PDY
        const auto words = (size * 2 + 7) & ~std::size_t(7);
        Scratch block(*this, words + steps.size() * 4 + 8);
        write(block, glyphs);
        write(block + words, steps);
        return gdi(c, "ExtTextOutW", {dc, Va(std::int64_t(x + first)), Va(std::int64_t(y - lift)), options, rect, block, size, block + words}) ? ok : failed;
    }

    // ------------------------------------------------------------- services

    Word itemize_service(Call& c, bool open) {
        const auto text = c.arg(0), items = c.arg(5);
        const int size = number(c, 1), room = number(c, 2);
        if (!text || !items || size <= 0 || room < 2) return invalid;
        const bool full = c.arg(3) && c.arg(4);
        Control control;
        Analysis state;
        if (c.arg(3)) control = memory.read<Control>(c.arg(3));
        if (c.arg(4)) state.state = memory.read<Short>(c.arg(4));
        const auto found = itemize(characters(text, std::size_t(size)), full, control, state);
        if (found.size() > std::size_t(room)) return no_memory;
        write(items, found);
        if (open && c.arg(6))
            for (std::size_t i = 0; i + 1 < found.size(); ++i) memory.write(c.arg(6) + 4 * i, kinds()[found[i].analysis.script()].tag);
        if (const auto count = c.arg(open ? 7 : 6)) memory.write(count, int(found.size()) - 1);
        return ok;
    }

    Word shape_service(Call& c) {
        // (dc, cache, chars, count, room, analysis, glyphs, clusters, attributes, count out)
        const int size = number(c, 3), room = number(c, 4);
        if (!c.arg(1) || !c.arg(5) || !c.arg(8) || !c.arg(9)) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        if (!c.arg(2) || !c.arg(6) || !c.arg(7) || size <= 0) return invalid;
        if (room < size) return no_memory;
        const auto analysis = memory.read<Analysis>(c.arg(5));
        const auto out = shape_item(c, c.arg(0), at, analysis, characters(c.arg(2), std::size_t(size)), {});
        if (const auto error = unusable(analysis, out)) return error;
        if (out.glyphs.size() > std::size_t(room)) return no_memory;
        write(c.arg(6), out.glyphs);
        write(c.arg(7), out.clusters);
        write(c.arg(8), out.attributes);
        memory.write(c.arg(9), int(out.glyphs.size()));
        return ok;
    }
    // A complex script needs a font made for it.
    static Word unusable(Analysis analysis, const Shape& s) {
        const auto script = analysis.script();
        const bool complex = script < kinds().size() && kinds()[script].complex;
        return complex && s.missing && std::ranges::none_of(s.glyphs, [](Short g) { return g != 0; }) ? not_in_font : ok;
    }

    Word shape_open_service(Call& c) {
        // (dc, cache, analysis, script, language, range lengths, range properties, ranges, chars, count, room,
        //  clusters, character properties, glyphs, glyph properties, count out)
        const int size = number(c, 9), room = number(c, 10);
        for (const unsigned i : {1u, 2u, 8u, 11u, 12u, 13u, 14u, 15u}) if (!c.arg(i)) return invalid;
        if (size <= 0) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        if (room < 1) return no_memory;
        const auto analysis = memory.read<Analysis>(c.arg(2));
        const auto ranges = features(c.arg(5), c.arg(6), number(c, 7));
        const auto out = shape_item(c, c.arg(0), at, analysis, characters(c.arg(8), std::size_t(size)), ranges);
        if (const auto error = unusable(analysis, out)) return error;
        if (out.glyphs.size() > std::size_t(room)) return no_memory;
        write(c.arg(11), out.clusters);
        write(c.arg(12), out.alone);
        write(c.arg(13), out.glyphs);
        write(c.arg(14), std::vector<Word>(out.attributes.begin(), out.attributes.end()));
        memory.write(c.arg(15), int(out.glyphs.size()));
        return ok;
    }

    Word place_service(Call& c) {
        // (dc, cache, glyphs, count, attributes, analysis, advances, offsets, ABC)
        const int size = number(c, 3);
        if (!c.arg(1) || !c.arg(4) || !c.arg(5) || !c.arg(6) || !c.arg(2) || size < 0) return invalid;
        if (!c.arg(7) && !c.arg(0)) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        const auto glyphs = read<Short>(c.arg(2), std::size_t(size)), attributes = read<Short>(c.arg(4), std::size_t(size));
        const auto out = place(c, c.arg(0), at, memory.read<Analysis>(c.arg(5)), glyphs, attributes);
        write(c.arg(6), out.advances);
        write(c.arg(7), out.offsets);
        if (c.arg(8)) memory.write(c.arg(8), out.total);
        return ok;
    }

    Word place_open_service(Call& c) {
        // (dc, cache, analysis, script, language, range lengths, range properties, ranges, chars, clusters,
        //  character properties, characters, glyphs, glyph properties, glyph count, advances, offsets, ABC)
        const int size = number(c, 14), length = number(c, 11);
        if (!c.arg(1) || !c.arg(2) || !c.arg(12) || !c.arg(13) || !c.arg(15) || !c.arg(16) || size < 0) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        const auto analysis = memory.read<Analysis>(c.arg(2));
        const auto glyphs = read<Short>(c.arg(12), std::size_t(size));
        std::vector<Short> attributes;
        for (const auto p : read<Word>(c.arg(13), std::size_t(size))) attributes.push_back(Short(p));
        auto out = place(c, c.arg(0), at, analysis, glyphs, attributes);
        const auto ranges = features(c.arg(5), c.arg(6), number(c, 7));
        const bool kerned = std::ranges::any_of(ranges, [](const FeatureRange& r) {
            return std::ranges::any_of(r.features, [](const Feature& f) { return f.tag == dwrite::axis_tag("kern") && f.value; });
        });
        if (kerned && at.design && at.design->kerns() && c.arg(8) && length > 0 && !analysis.has(Analysis::no_glyphs)) {
            const bool rtl = analysis.has(Analysis::rtl), backwards = rtl && !analysis.has(Analysis::logical);
            const auto text = characters(c.arg(8), std::size_t(length));
            const auto run = dwrite::shape_text(*at.design, text, false, rtl, dwrite::common_script, u"", ranges).shaped;
            if (run.glyphs.size() == glyphs.size())
                for (std::size_t i = 0; i < glyphs.size(); ++i) {
                    const auto g = backwards ? glyphs.size() - 1 - i : i;
                    if (run.glyphs[i] != glyphs[g] || attributes[g] & Attribute::zero_width) continue;
                    const double change = run.advances[i] - at.design->advance(glyphs[g]);
                    const int step = int(std::lround(change * at.across));
                    out.advances[g] += step;
                    out.total.b += Word(step);
                }
        }
        write(c.arg(15), out.advances);
        write(c.arg(16), out.offsets);
        if (c.arg(17)) memory.write(c.arg(17), out.total);
        return ok;
    }

    Word text_out_service(Call& c) {
        // (dc, cache, x, y, options, rect, analysis, reserved, reserved, glyphs, count, advances, justify, offsets)
        const int size = number(c, 10);
        if (!c.arg(0) || !c.arg(1) || !c.arg(6) || !c.arg(9) || !c.arg(11) || size < 0) return invalid;
        cache(c, c.arg(0), c.arg(1));
        const auto count = std::size_t(size);
        return draw(c, c.arg(0), number(c, 2), number(c, 3), Word(c.arg(4)), c.arg(5), memory.read<Analysis>(c.arg(6)),
                    read<Short>(c.arg(9), count), read<int>(c.arg(12) ? c.arg(12) : c.arg(11), count),
                    c.arg(13) ? read<GlyphOffset>(c.arg(13), count) : std::vector<GlyphOffset>(count));
    }

    // Spread `extra` units over the glyphs that take them: spaces first,
    // then the ends of other characters.
    static std::vector<int> spread(std::span<const Short> attributes, std::vector<int> advances, int extra) {
        std::vector<std::size_t> takers;
        const auto collect = [&](auto wanted) {
            for (std::size_t i = 0; i < advances.size(); ++i)
                if (!(attributes[i] & Attribute::zero_width) && wanted(attributes[i] & Attribute::justification)) takers.push_back(i);
        };
        collect([](int kind) { return kind == 1 || kind == 4; });
        if (takers.empty()) {
            collect([](int kind) { return kind == 2; });
            if (!takers.empty() && takers.back() + 1 == advances.size() && takers.size() > 1) takers.pop_back();
        }
        for (std::size_t left = takers.size(), i = 0; left; --left, ++i) {
            const int share = std::max(extra / int(left), -advances[takers[i]]);
            advances[takers[i]] += share;
            extra -= share;
        }
        return advances;
    }

    Word justify_service(Call& c) { // (attributes, advances, count, extra, least kashida, out)
        const int size = number(c, 2);
        if (!c.arg(0) || !c.arg(1) || !c.arg(5) || size <= 0) return invalid;
        const auto count = std::size_t(size);
        write(c.arg(5), spread(read<Short>(c.arg(0), count), read<int>(c.arg(1), count), number(c, 3)));
        return ok;
    }

    // SCRIPT_LOGATTR: soft break, white space, character stop, word stop.
    static std::vector<Byte> break_attributes(std::u16string_view text) {
        std::vector<Byte> out(text.size());
        const auto lines = unicode::line_breaks(text, "");
        const auto letters = unicode::graphemes(text);
        const auto wordy = [](char32_t ch) {
            const auto category = unicode::category(ch);
            return (category >= unicode::upper && category <= unicode::other_number) || category == unicode::connector;
        };
        bool before = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto [ch, units] = unicode::decode(text, i);
            const bool control = unicode::category(ch) == unicode::control;
            Byte bits = 0;
            if (i && lines[i] && !control) bits |= 1;
            if (unicode::white_space(ch) && !control) bits |= 2;
            if (ch == u'\t') bits |= 2;
            if (letters[i] || control) bits |= 4;
            const bool word = wordy(ch);
            // Without spaces between words, a line may break where a word starts.
            const auto kind = kind_of(ch);
            const bool dense = kind < inherits && kinds()[kind].breaking;
            if (word && (!before || (dense && bits & 1))) bits |= 8;
            before = word;
            out[i] = bits;
            for (unsigned j = 1; j < units; ++j) out[i + j] = 0;
            i += units - 1;
        }
        return out;
    }

    Va properties_service(Call& c) {
        if (!c.arg(0) && !c.arg(1)) return invalid;
        const auto& all = kinds();
        if (!property_table) {
            const auto count = all.size();
            property_table = allocate(count * 16);
            for (std::size_t i = 0; i < count; ++i) {
                const auto& k = all[i];
                Properties p;
                const bool complex = k.complex || (k.numeric && k.zero);
                p.first = Word(k.language) | Word(k.numeric) << 16 | Word(complex) << 17 | Word(k.breaking) << 18 |
                          Word(k.caret) << 19 | Word(k.charset) << 20 | Word(k.control) << 28 | Word(k.private_use) << 29;
                p.second = Word(k.ambiguous) | Word(complex) << 1;
                const auto at = property_table + count * 8 + i * 8;
                memory.write(property_table + i * 8, at);
                memory.write(at, p);
            }
        }
        if (c.arg(0)) memory.write(c.arg(0), property_table);
        if (c.arg(1)) memory.write(c.arg(1), int(all.size()));
        return ok;
    }

    Word cmap_service(Call& c) { // (dc, cache, chars, count, flags, glyphs)
        const int size = number(c, 3);
        if (!c.arg(1) || !c.arg(2) || !c.arg(5) || size < 0) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        auto text = characters(c.arg(2), std::size_t(size));
        if (Word(c.arg(4)) & 1) // SGCM_RTL
            for (auto& ch : text) if (const auto other = unicode::mirrored(ch); other < 0x10000) ch = char16_t(other);
        const auto out = character_map(c, c.arg(0), at, text);
        write(c.arg(5), out);
        return std::ranges::find(out, 0) == out.end() ? ok : no;
    }

    Word font_properties_service(Call& c) {
        if (!c.arg(1) || !c.arg(2)) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        auto p = memory.read<FontProperties>(c.arg(2));
        if (p.size != int(sizeof p)) return invalid;
        const auto ids = character_map(c, c.arg(0), at, u" \u200b\uf71b\u0640");
        p.blank = ids[0];
        p.fallback = 0;
        p.bad = ids[2] ? ids[2] : ids[1] ? ids[1] : ids[0];
        p.kashida = ids[3] ? ids[3] : 0xffff;
        p.kashida_width = 0;
        if (ids[3]) {
            const auto abc = widths(c, c.arg(0), at, std::span(&ids[3], 1), false).front();
            p.kashida_width = abc.a + int(abc.b) + abc.c;
        }
        memory.write(c.arg(2), p);
        return ok;
    }

    static Word complexity(std::u16string_view text, Word flags) {
        for (std::size_t i = 0; i < text.size();) {
            const auto [ch, units] = unicode::decode(text, i);
            i += units;
            if (flags & 2 && ch >= '0' && ch <= '9') return ok;
            const bool directs = ch == 0x200e || ch == 0x200f || (ch >= 0x202a && ch <= 0x202e) || (ch >= 0x2066 && ch <= 0x2069);
            const auto kind = kind_of(ch);
            const bool complex = directs || ch == 0x200c || ch == 0x200d || kind == inherits ||
                                 (kind < inherits && (kinds()[kind].complex || kinds()[kind].zero));
            if (flags & 1 && complex) return ok;
            if (flags & 4 && !complex && kind == punctuation) return ok;
        }
        return no;
    }

    // ---------------------------------------------------------- font tables

    struct Tags { std::vector<Word> scripts, languages, features; bool found{}; };
    static unsigned big16(const std::vector<Byte>& t, std::size_t at) { return at + 2 <= t.size() ? unsigned(t[at] << 8 | t[at + 1]) : 0; }
    static Word tag_at(const std::vector<Byte>& t, std::size_t at) {
        Word out = 0;
        if (at + 4 <= t.size()) std::memcpy(&out, t.data() + at, 4);
        return out;
    }
    Tags tags(const Cache& at, Word script, Word language) {
        Tags out;
        if (!at.design) return out;
        const auto add = [](std::vector<Word>& to, Word tag) { if (std::ranges::find(to, tag) == to.end()) to.push_back(tag); };
        for (const Word name : {0x47535542u, 0x47504f53u}) { // GSUB, GPOS
            const auto t = at.design->table(name);
            const std::size_t scripts = big16(t, 4), features = big16(t, 6);
            if (!scripts || !features) continue;
            for (unsigned i = 0; i < big16(t, scripts); ++i) {
                const auto entry = scripts + 2 + 6 * std::size_t(i);
                const auto name_of = tag_at(t, entry);
                add(out.scripts, name_of);
                if (name_of != script) continue;
                out.found = true;
                const auto body = scripts + big16(t, entry + 4);
                std::size_t chosen = !language && big16(t, body) ? body + big16(t, body) : 0;
                for (unsigned j = 0; j < big16(t, body + 2); ++j) {
                    const auto system = body + 4 + 6 * std::size_t(j);
                    add(out.languages, tag_at(t, system));
                    if (tag_at(t, system) == language) chosen = body + big16(t, system + 4);
                }
                if (!chosen) continue;
                for (unsigned j = 0; j < big16(t, chosen + 4); ++j)
                    add(out.features, tag_at(t, features + 2 + 6 * std::size_t(big16(t, chosen + 6 + 2 * std::size_t(j)))));
            }
        }
        return out;
    }

    Word tags_service(Call& c, unsigned id) {
        const unsigned room_at = id == script_tags ? 3 : id == language_tags ? 4 : 5;
        const int room = number(c, room_at);
        const auto list = c.arg(room_at + 1), count = c.arg(room_at + 2);
        if (!c.arg(1) || !list || !count || room <= 0) return invalid;
        auto& at = cache(c, c.arg(0), c.arg(1));
        const Word wanted = id == script_tags ? 0 : Word(c.arg(3));
        auto found = tags(at, wanted, id == feature_tags ? Word(c.arg(4)) : 0);
        std::vector<Word> out;
        if (id == script_tags) out = found.scripts;
        else out = id == language_tags ? found.languages : found.features;
        if (c.arg(2)) {
            const auto script = memory.read<Analysis>(c.arg(2)).script();
            const auto own = script < kinds().size() ? kinds()[script].tag : 0;
            if (id == script_tags) {
                if (own) {
                    // The newer Indic tags share their first letters.
                    std::erase_if(out, [&](Word tag) { return tag != own && ((tag ^ own) & 0xffff || Byte(tag >> 24) != '2'); });
                    if (out.empty()) return not_in_font;
                }
            } else if (own && own != wanted) return invalid;
        }
        if (out.size() > std::size_t(room)) {
            memory.write(count, 0);
            return no_memory;
        }
        write(list, out);
        memory.write(count, int(out.size()));
        return ok;
    }

    // ------------------------------------------------------------- strings

    Text& text(Va address) {
        const auto it = texts.find(address);
        if (it == texts.end()) throw Failure{invalid};
        return *it->second;
    }

    void drop(Va address) {
        const auto it = texts.find(address);
        if (it == texts.end()) return;
        if (const auto held = it->second->cache) { release(held); vm.release(held); }
        vm.release(it->second->attributes);
        vm.release(address);
        texts.erase(it);
    }

    Word analyse(Call& c) {
        // (dc, string, count, glyphs, charset, flags, width, control, state, dx, tabs, classes, out)
        int size = number(c, 2);
        const Word flags = Word(c.arg(5));
        const int wanted = number(c, 6);
        if (!c.arg(1) || size <= 0 || !c.arg(12)) return invalid;
        if (!c.arg(0)) return pending;
        const auto dc = c.arg(0);
        auto made = std::make_unique<Text>();
        auto& t = *made;
        t.dc = dc;
        if (number(c, 4) == -1) t.characters = characters(c.arg(1), std::size_t(size));
        else {
            std::string bytes(std::size_t(size), 0);
            memory.read(c.arg(1), bytes.data(), bytes.size());
            t.characters = offscreen::fonts::decode(gdi::page_of(unsigned(number(c, 4)) & 0xff), bytes);
        }
        if (flags & password) t.characters.assign(std::size_t(std::max(wanted, 0)), t.characters.front());
        if (t.characters.empty()) return invalid;
        t.cache = allocate(8);
        t.address = allocate(16);
        const auto address = t.address;
        texts.emplace(address, std::move(made));
        try { lay_out(c, t, flags, wanted); }
        catch (...) { drop(address); throw; }
        memory.write(c.arg(12), address);
        return ok;
    }

    void lay_out(Call& c, Text& t, Word flags, int wanted) {
        const auto dc = t.dc;
        auto& at = cache(c, dc, t.cache);
        std::u16string text = t.characters;
        std::vector<std::size_t> hidden; // hot key marks, drawn as nothing
        if (flags & (hotkey | hide_hotkey))
            for (std::size_t i = 0; i + 1 < text.size(); ++i)
                if (text[i] == u'&') {
                    hidden.push_back(i);
                    if (text[i + 1] != u'&' && !(flags & hide_hotkey)) t.underlined.push_back(i + 1);
                    ++i;
                }
        Control control;
        Analysis state;
        const bool full = (c.arg(7) && c.arg(8)) || flags & rtl_text;
        if (c.arg(7)) control = memory.read<Control>(c.arg(7));
        if (c.arg(8)) state.state = memory.read<Short>(c.arg(8));
        if (flags & rtl_text && !state.level()) state.state |= 1;
        const auto items = itemize(text, full, control, state);

        int stop_unit = 0, origin = 0;
        std::vector<int> stops;
        if (c.arg(10) && flags & tabs) {
            struct Definition { int count, scale; Va stops; int origin, padding; };
            const auto d = memory.read<Definition>(c.arg(10));
            stops = d.stops && d.count > 0 ? read<int>(d.stops, std::size_t(std::min(d.count, 4096))) : std::vector<int>{};
            if (d.scale) for (auto& s : stops) s = s * d.scale * at.metric.average / 4 / 4;
            origin = d.origin;
        }
        stop_unit = stops.size() == 1 ? stops[0] : 8 * at.metric.average;
        const auto next_stop = [&](int x) {
            if (stops.size() > 1) for (const int s : stops) if (s > x) return s;
            return stop_unit > 0 ? (x / stop_unit + 1) * stop_unit : x;
        };

        int x = 0;
        for (std::size_t i = 0; i + 1 < items.size(); ++i) {
            Piece p;
            p.start = std::size_t(items[i].position);
            p.length = std::size_t(items[i + 1].position) - p.start;
            p.analysis = items[i].analysis;
            const auto part = text.substr(p.start, p.length);
            p.shape = shape_item(c, dc, at, p.analysis, part, {});
            if (p.shape.missing && flags & (fall_back | link)) {
                // GDI draws characters the font lacks with another font.
                p.analysis.bits |= Analysis::no_glyphs;
                p.shape = shape_item(c, dc, at, p.analysis, part, {});
            }
            const auto placed = place(c, dc, at, p.analysis, p.shape.glyphs, p.shape.attributes);
            p.advances = placed.advances;
            p.offsets = placed.offsets;
            for (const auto mark : hidden)
                if (mark >= p.start && mark < p.start + p.length) {
                    const auto g = p.shape.clusters[mark - p.start];
                    p.shape.glyphs[g] = p.analysis.has(Analysis::no_glyphs) ? Short(u' ') : at.blank;
                    p.advances[g] = 0;
                }
            if (flags & tabs && part == u"\t") p.advances[0] = next_stop(x + origin) - origin - x;
            if (c.arg(9)) { // the caller's own widths
                const auto own = read<int>(c.arg(9) + 4 * p.start, p.length);
                if (std::ranges::any_of(own, [](int w) { return w != 0; })) apply(p, own);
            }
            x += std::accumulate(p.advances.begin(), p.advances.end(), 0);
            t.pieces.push_back(std::move(p));
        }
        if (flags & clip && x > wanted) shorten(t, wanted);
        std::vector<Byte> levels;
        for (const auto& p : t.pieces) levels.push_back(Byte(p.analysis.level()));
        t.order = visual_order(levels);
        if (flags & fit && x && x != wanted && wanted > 0) {
            int left = wanted - x;
            std::vector<Short> attributes;
            std::vector<int> advances;
            for (const auto& p : t.pieces) {
                attributes.insert(attributes.end(), p.shape.attributes.begin(), p.shape.attributes.end());
                advances.insert(advances.end(), p.advances.begin(), p.advances.end());
            }
            advances = spread(attributes, std::move(advances), left);
            auto from = advances.begin();
            for (auto& p : t.pieces) {
                std::copy_n(from, p.advances.size(), p.advances.begin());
                from += long(p.advances.size());
            }
        }
        t.width = 0;
        for (const auto& p : t.pieces) t.width += std::accumulate(p.advances.begin(), p.advances.end(), 0);
        memory.write(t.address, t.width);
        memory.write(t.address + 4, at.metric.height);
        memory.write(t.address + 8, int(t.characters.size()));
        t.attributes = allocate(text.size());
        write(t.attributes, break_attributes(text));
    }

    // The characters of the string that fit into `wanted`.
    static void shorten(Text& t, int wanted) {
        std::size_t keep = 0;
        int x = 0;
        for (std::size_t i = 0; i < t.pieces.size(); ++i) {
            auto& p = t.pieces[i];
            const auto widths = logical_widths(p.placed(), p.shape.attributes);
            std::size_t n = 0;
            while (n < p.length && x + widths[n] <= wanted) x += widths[n++];
            while (n && n < p.length && p.shape.clusters[n] == p.shape.clusters[n - 1]) --n;
            keep += n;
            if (n == p.length) continue;
            // Glyphs of the characters that go.
            if (n) {
                const auto first = p.shape.clusters[n];
                if (p.placed().descending()) {
                    const auto cut = std::size_t(first) + 1;
                    const auto trim = [&](auto& v) { v.erase(v.begin(), v.begin() + long(cut)); };
                    trim(p.shape.glyphs); trim(p.shape.attributes); trim(p.advances); trim(p.offsets);
                    for (auto& cluster : p.shape.clusters) cluster = Short(cluster - cut);
                } else {
                    p.shape.glyphs.resize(first); p.shape.attributes.resize(first); p.advances.resize(first); p.offsets.resize(first);
                }
                p.shape.clusters.resize(n);
                p.length = n;
            }
            t.pieces.resize(i + (n != 0));
            break;
        }
        t.characters.resize(keep);
        std::erase_if(t.underlined, [&](auto at) { return at >= keep; });
    }

    // Make the glyphs of each cluster as wide as its characters should be.
    static void apply(Piece& p, std::span<const int> own) {
        apply(p.shape.clusters, p.shape.attributes, p.advances, p.analysis, own);
    }
    static void apply(std::span<const Short> clusters, std::span<const Short> attributes, std::vector<int>& advances,
                      Analysis analysis, std::span<const int> own) {
        const Placed run{clusters, advances, analysis};
        const int step = run.descending() ? -1 : 1;
        for (std::size_t i = 0; i < clusters.size();) {
            auto end = i + 1;
            while (end < clusters.size() && clusters[end] == clusters[i]) ++end;
            int target = 0, width = 0;
            for (auto j = i; j < end; ++j) target += own[j];
            for (int g = clusters[i]; g >= 0 && g < int(advances.size()); g += step) {
                if (g != clusters[i] && attributes[std::size_t(g)] & Attribute::cluster_start) break;
                width += advances[std::size_t(g)];
            }
            if (clusters[i] < advances.size()) advances[clusters[i]] += target - width;
            i = end;
        }
    }

    Word string_out_service(Call& c) { // (string, x, y, options, rect, first, last, disabled)
        const auto address = c.arg(0);
        auto& t = text(address);
        const int left = number(c, 1), y = number(c, 2);
        const Word options = Word(c.arg(3));
        const auto rect = c.arg(4);
        const int first = number(c, 5), last = std::min(number(c, 6), int(t.characters.size()));
        const bool disabled = Word(c.arg(7)) != 0;
        const auto dc = t.dc;
        const auto row = [&](Word how, Va where) {
            int x = left;
            for (const int index : t.order) {
                const auto& p = t.pieces[std::size_t(index)];
                if (const auto error = draw(c, dc, x, y, how, where, p.analysis, p.shape.glyphs, p.advances, p.offsets)) return error;
                x += std::accumulate(p.advances.begin(), p.advances.end(), 0);
                how &= ~2u; // the background is there already
            }
            return ok;
        };
        const auto color = [&](unsigned index) { return gdi(c, "GetSysColor", {index}); };
        const auto text_color = gdi(c, "GetTextColor", {dc});
        if (disabled) gdi(c, "SetTextColor", {dc, color(17)});
        Word result = row(options, rect);
        if (!result) underline(c, t, left, y);
        if (!result && first < last && first >= 0) {
            const auto back = gdi(c, "SetBkColor", {dc, color(disabled ? 15 : 13)});
            gdi(c, "SetTextColor", {dc, color(disabled ? 17 : 14)});
            Scratch block(*this, sizeof(Rect));
            const int top = rect ? memory.read<Rect>(rect).top : y;
            const int bottom = rect ? memory.read<Rect>(rect).bottom : y + memory.read<int>(t.address + 4);
            int x = left;
            for (const int index : t.order) {
                const auto& p = t.pieces[std::size_t(index)];
                const int width = std::accumulate(p.advances.begin(), p.advances.end(), 0);
                const int from = std::max(first - int(p.start), 0), to = std::min(last - int(p.start), int(p.length));
                if (from < to && !result) {
                    const int one = p.placed().x_of(from, false), two = p.placed().x_of(to - 1, true);
                    Rect part{x + std::min(one, two), top, x + std::max(one, two), bottom};
                    memory.write(block, part);
                    result = row(options | 6, block);
                }
                x += width;
            }
            gdi(c, "SetBkColor", {dc, back});
        }
        gdi(c, "SetTextColor", {dc, text_color});
        return result;
    }

    void underline(Call& c, const Text& t, int left, int y) {
        if (t.underlined.empty()) return;
        const auto& metric = caches.at(memory.read<Va>(t.cache))->metric;
        Scratch block(*this, sizeof(Rect));
        const auto brush = gdi(c, "CreateSolidBrush", {gdi(c, "GetTextColor", {t.dc})});
        for (const auto at : t.underlined) {
            const int one = string_x(t, int(at), false), two = string_x(t, int(at), true);
            const int line = y + metric.ascent + 1;
            memory.write(block, Rect{left + std::min(one, two), line, left + std::max(one, two), line + std::max(1, metric.height / 16)});
            gdi(c, "FillRect", {t.dc, block, brush});
        }
        gdi(c, "DeleteObject", {brush});
    }

    static int string_x(const Text& t, int character, bool trailing) {
        int x = 0;
        for (const int index : t.order) {
            const auto& p = t.pieces[std::size_t(index)];
            const bool last = std::size_t(index) + 1 == t.pieces.size();
            if (character >= int(p.start) && (character < int(p.start + p.length) || last))
                return x + p.placed().x_of(character - int(p.start), trailing);
            x += std::accumulate(p.advances.begin(), p.advances.end(), 0);
        }
        return x;
    }

    Va string_service(Call& c, unsigned id) {
        if (id == string_free) {
            if (!c.arg(0)) return invalid;
            const auto address = memory.read<Va>(c.arg(0));
            if (!texts.contains(address)) return invalid;
            drop(address);
            memory.write(c.arg(0), Va{});
            return ok;
        }
        if (id >= string_size) { // these answer pointers
            const auto it = texts.find(c.arg(0));
            if (it == texts.end()) return 0;
            return id == string_size ? it->first : id == string_chars ? it->first + 8 : it->second->attributes;
        }
        auto& t = text(c.arg(0));
        switch (id) {
        case string_out: return string_out_service(c);
        case string_cp_to_x: {
            const int at = number(c, 1);
            if (!c.arg(3) || at < 0 || at > int(t.characters.size())) return invalid;
            memory.write(c.arg(3), string_x(t, at, Word(c.arg(2)) != 0));
            return ok;
        }
        case string_x_to_cp: {
            if (!c.arg(2) || !c.arg(3)) return invalid;
            const int x = number(c, 1);
            int pen = 0;
            for (std::size_t i = 0; i < t.order.size(); ++i) {
                const auto& p = t.pieces[std::size_t(t.order[i])];
                const int width = std::accumulate(p.advances.begin(), p.advances.end(), 0);
                if (x < pen + width || i + 1 == t.order.size()) {
                    const auto hit = p.placed().hit(x - pen);
                    memory.write(c.arg(2), int(p.start) + hit.character);
                    memory.write(c.arg(3), hit.trailing);
                    return ok;
                }
                pen += width;
            }
            return invalid;
        }
        case string_widths: {
            if (!c.arg(1)) return invalid;
            for (const auto& p : t.pieces) write(c.arg(1) + 4 * p.start, logical_widths(p.placed(), p.shape.attributes));
            return ok;
        }
        case string_order: {
            if (!c.arg(1)) return invalid;
            std::size_t before = 0;
            for (const int index : t.order) {
                const auto& p = t.pieces[std::size_t(index)];
                for (std::size_t i = 0; i < p.length; ++i) memory.write(c.arg(1) + 4 * (p.start + i), Word(before + p.shape.clusters[i]));
                before += p.shape.glyphs.size();
            }
            return ok;
        }
        default: return ok; // ScriptStringValidate: nothing here is ill formed
        }
    }

    // ------------------------------------------------------------- dispatch

    Placed placed(Call& c, unsigned chars_at, std::vector<Short>& clusters, std::vector<int>& advances) {
        // (.., characters, glyphs, clusters, attributes, advances, analysis, ..)
        const int size = number(c, chars_at), glyphs = number(c, chars_at + 1);
        if (size < 0 || glyphs < 0 || !c.arg(chars_at + 2) || !c.arg(chars_at + 4) || !c.arg(chars_at + 5)) throw Failure{invalid};
        clusters = read<Short>(c.arg(chars_at + 2), std::size_t(size));
        advances = read<int>(c.arg(chars_at + 4), std::size_t(glyphs));
        return {clusters, advances, memory.read<Analysis>(c.arg(chars_at + 5))};
    }

    Va serve(Call& c, unsigned id) {
        std::vector<Short> clusters;
        std::vector<int> advances;
        switch (id) {
        case free_cache:
            if (!c.arg(0)) return invalid;
            release(c.arg(0));
            return ok;
        case itemize_text: return itemize_service(c, false);
        case itemize_open: return itemize_service(c, true);
        case layout_runs: { // (count, levels, visual to logical, logical to visual)
            if (number(c, 0) < 0 || !c.arg(1) || (!c.arg(2) && !c.arg(3))) return invalid;
            const auto order = visual_order(read<Byte>(c.arg(1), std::size_t(number(c, 0))));
            write(c.arg(2), order);
            if (c.arg(3)) for (std::size_t i = 0; i < order.size(); ++i) memory.write(c.arg(3) + 4 * Va(order[i]), int(i));
            return ok;
        }
        case shape_run: return shape_service(c);
        case shape_open: return shape_open_service(c);
        case place_run: return place_service(c);
        case place_open: return place_open_service(c);
        case text_out: return text_out_service(c);
        case justify: return justify_service(c);
        case break_text: {
            if (!c.arg(0) || !c.arg(2) || !c.arg(3) || number(c, 1) < 0) return invalid;
            if (!number(c, 1)) return failed;
            write(c.arg(3), break_attributes(characters(c.arg(0), std::size_t(number(c, 1)))));
            return ok;
        }
        case cp_to_x: {
            if (!c.arg(8)) return invalid;
            memory.write(c.arg(8), placed(c, 2, clusters, advances).x_of(number(c, 0), Word(c.arg(1)) != 0));
            return ok;
        }
        case x_to_cp: {
            if (!c.arg(7) || !c.arg(8)) return invalid;
            const auto hit = placed(c, 1, clusters, advances).hit(number(c, 0));
            memory.write(c.arg(7), hit.character);
            memory.write(c.arg(8), hit.trailing);
            return ok;
        }
        case logical_width: { // (analysis, characters, glyphs, advances, clusters, attributes, widths)
            const int size = number(c, 1), glyphs = number(c, 2);
            for (const unsigned i : {0u, 3u, 4u, 5u, 6u}) if (!c.arg(i)) return invalid;
            if (size < 0 || glyphs < 0) return invalid;
            clusters = read<Short>(c.arg(4), std::size_t(size));
            advances = read<int>(c.arg(3), std::size_t(glyphs));
            write(c.arg(6), logical_widths({clusters, advances, memory.read<Analysis>(c.arg(0))}, read<Short>(c.arg(5), std::size_t(glyphs))));
            return ok;
        }
        case apply_width: { // (widths, characters, glyphs, clusters, attributes, advances, analysis, ABC, out)
            const int size = number(c, 1), glyphs = number(c, 2);
            for (const unsigned i : {0u, 3u, 4u, 5u, 6u, 8u}) if (!c.arg(i)) return invalid;
            if (size < 0 || glyphs < 0) return invalid;
            clusters = read<Short>(c.arg(3), std::size_t(size));
            advances = read<int>(c.arg(5), std::size_t(glyphs));
            const int before = std::accumulate(advances.begin(), advances.end(), 0);
            apply(clusters, read<Short>(c.arg(4), std::size_t(glyphs)), advances, memory.read<Analysis>(c.arg(6)),
                  read<int>(c.arg(0), std::size_t(size)));
            write(c.arg(8), advances);
            if (c.arg(7)) {
                auto abc = memory.read<Abc>(c.arg(7));
                abc.b += Word(std::accumulate(advances.begin(), advances.end(), 0) - before);
                memory.write(c.arg(7), abc);
            }
            return ok;
        }
        case get_cmap: return cmap_service(c);
        case glyph_abc: {
            if (!c.arg(1) || !c.arg(3)) return invalid;
            auto& at = cache(c, c.arg(0), c.arg(1));
            const auto glyph = Short(c.arg(2));
            memory.write(c.arg(3), widths(c, c.arg(0), at, std::span(&glyph, 1), false).front());
            return ok;
        }
        case properties: return properties_service(c);
        case font_properties: return font_properties_service(c);
        case cache_height: {
            if (!c.arg(1) || !c.arg(2)) return invalid;
            memory.write(c.arg(2), cache(c, c.arg(0), c.arg(1)).metric.height);
            return ok;
        }
        case is_complex:
            if (!c.arg(0) || number(c, 1) < 0) return invalid;
            return complexity(characters(c.arg(0), std::size_t(number(c, 1))), Word(c.arg(2)));
        case record_digits: { // (locale, SCRIPT_DIGITSUBSTITUTE*)
            if (!c.arg(1)) return invalid;
            const auto language = Word(c.arg(0)) & 0x3ff;
            const auto zero = national_zero(language);
            // Arabic and Persian write their digits by context, others European ones.
            const bool context = zero == 0x660 || zero == 0x6f0;
            const Word own = zero ? language : 9;
            const std::array<Word, 3> out{own | own << 16, context ? 0u : 1u, 0};
            memory.write(c.arg(1), out);
            return ok;
        }
        case apply_digits: { // (SCRIPT_DIGITSUBSTITUTE*, control, state)
            if (!c.arg(1) || !c.arg(2)) return invalid;
            const auto d = c.arg(0) ? memory.read<std::array<Word, 3>>(c.arg(0)) : std::array<Word, 3>{9 | 9 << 16, 1, 0};
            auto control = memory.read<Word>(c.arg(1));
            auto state = memory.read<Short>(c.arg(2));
            const Word how = d[1] & 0xff;
            if (how > 3) return invalid;
            const Word language = how == 1 ? 9 : how == 2 ? d[0] & 0xffff : d[0] >> 16;
            control = (control & ~0x1ffffu) | language | (how == 0 ? 0x10000u : 0);
            state = Short((state & ~Analysis::digit_substitute) | (how != 1 ? Analysis::digit_substitute : 0));
            memory.write(c.arg(1), control);
            memory.write(c.arg(2), state);
            return ok;
        }
        case script_tags: case language_tags: case feature_tags: return tags_service(c, id);
        case string_analyse: return analyse(c);
        default: return string_service(c, id);
        }
    }
};

Uniscribe::Uniscribe(Memory& memory, VirtualMemory& vm) : memory_(memory), vm_(vm) {}
Uniscribe::~Uniscribe() = default;

Uniscribe::Impl& Uniscribe::ensure_impl() {
    if (auto* p = impl_ptr_.load(std::memory_order_acquire)) return *p;
    std::lock_guard lock(init_mutex_);
    if (!impl_) {
        auto made = std::make_unique<Impl>(memory_, vm_);
        made->system = system_;
        impl_ptr_.store(made.get(), std::memory_order_release);
        impl_ = std::move(made);
    }
    return *impl_;
}

void Uniscribe::bind(SystemCall system) {
    std::lock_guard lock(init_mutex_);
    system_ = std::move(system);
    if (impl_) {
        std::lock_guard guard(impl_->mutex);
        impl_->system = system_;
    }
}
bool Uniscribe::supports(std::string_view name) { return find(name) != nullptr; }

std::optional<Va> Uniscribe::dispatch(std::string_view name, Call& c) {
    const auto* service = find(name);
    if (!service) return {};
    auto& impl = ensure_impl();
    dwrite::Hold lock(impl.mutex);
    const bool pointer = service->id >= string_size;
    try { return impl.serve(c, service->id); }
    catch (const Failure& error) { return pointer ? 0 : error.code; }
    catch (const std::bad_alloc&) { return pointer ? 0 : no_memory; }
}

} // namespace transmute::win64
