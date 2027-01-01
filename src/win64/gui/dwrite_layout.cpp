#include "win64/gui/dwrite_layout.hpp"

#include "win64/gui/dwrite_render.hpp"
#include "win64/gui/unicode.hpp"

#include <algorithm>
#include <limits>

namespace transmute::win64::dwrite {
namespace {

constexpr Word flow_conflict = 0x8898500bu;

constexpr Facet typography_facets[]{{"Typography", 6}};
constexpr Interface typography_ids[]{{iid::typography, 0}};
constexpr Class typography_class{typography_facets, typography_ids};
constexpr Facet format_facets[]{{"TextFormat", 43}};
constexpr Interface format_ids[]{{iid::text_format, 0}, {iid::text_format1, 0}, {iid::text_format2, 0}, {iid::text_format3, 0}};
constexpr Class format_class{format_facets, format_ids};
constexpr Facet layout_facets[]{{"TextLayout", 89}, {"TextFormat", 43}};
constexpr Interface layout_ids[]{
    {iid::text_layout, 0}, {iid::text_layout1, 0}, {iid::text_layout2, 0}, {iid::text_layout3, 0}, {iid::text_layout4, 0},
    {iid::text_format, 1}, {iid::text_format1, 1}, {iid::text_format2, 1}, {iid::text_format3, 1}};
constexpr Class layout_class{layout_facets, layout_ids};
constexpr Facet inline_facets[]{{"InlineObject", 7}};
constexpr Interface inline_ids[]{{iid::inline_object, 0}};
constexpr Class inline_class{inline_facets, inline_ids};
constexpr Facet fallback_facets[]{{"FontFallback", 5}};
constexpr Interface fallback_ids[]{{iid::font_fallback, 0}, {iid::font_fallback1, 0}};
constexpr Class fallback_class{fallback_facets, fallback_ids};
constexpr Facet builder_facets[]{{"FontFallbackBuilder", 6}};
constexpr Interface builder_ids[]{{iid::font_fallback_builder, 0}};
constexpr Class builder_class{builder_facets, builder_ids};

std::u16string lower(std::u16string text) {
    for (auto& ch : text) ch = fold(ch);
    return text;
}

bool line_end(char16_t ch) {
    return (ch >= 0xa && ch <= 0xd) || ch == 0x85 || ch == 0x2028 || ch == 0x2029;
}

// The properties a text format has, for the format itself and for the
// format interface and setters of a layout. `changed` tells a layout that
// it has to start over.
Va settings_method(Host& h, Call& c, Settings& s, unsigned slot, bool layout, Factory& factory, bool& changed) {
    const auto choose = [&](Word& field, Word last) -> Va {
        if (word(c, 1) > last) return invalid;
        field = word(c, 1);
        changed = true;
        return ok;
    };
    switch (slot) {
    case 3: return choose(s.text_alignment, 3);
    case 4: return choose(s.paragraph_alignment, 2);
    case 5: return choose(s.wrapping, 4);
    case 6: return choose(s.reading, 3);
    case 7: return choose(s.flow, 3);
    case 8:
        if (!(real(c, 1) > 0)) return invalid;
        s.tab = real(c, 1);
        changed = true;
        return ok;
    case 9: {
        if (!c.arg(1)) return invalid;
        const auto trimming = c.memory.read<Trimming>(c.arg(1));
        if (trimming.granularity > 2) return invalid;
        s.trimming = trimming;
        s.sign = share(h, c, c.arg(2));
        changed = true;
        return ok;
    }
    case 10:
        if (word(c, 1) > 2 || !(real(c, 2) >= 0)) return invalid;
        s.spacing.method = word(c, 1);
        s.spacing.height = real(c, 2);
        s.spacing.baseline = real(c, 3);
        changed = true;
        return ok;
    case 11: return s.text_alignment;
    case 12: return s.paragraph_alignment;
    case 13: return s.wrapping;
    case 14: return s.reading;
    case 15: return s.flow;
    case 16: c.return_float(s.tab); return 0;
    case 17:
        put(c, 1, s.trimming);
        return give(c, 2, s.sign ? s.sign->copy(c) : Com());
    case 18:
        put(c, 1, s.spacing.method);
        put(c, 2, s.spacing.height);
        put(c, 3, s.spacing.baseline);
        return ok;
    case 19:
        if (s.collection) return give(c, 1, s.collection->copy(c));
        return give(c, 1, factory.system_collection(s.model, false));
    case 20: return s.family.size();
    case 21: return text_out(c, 1, word(c, 2), s.family);
    case 22: return s.weight;
    case 23: return s.style;
    case 24: return s.stretch;
    case 25: c.return_float(s.size); return 0;
    case 26: return s.locale.size();
    case 27: return text_out(c, 1, word(c, 2), s.locale);
    case 28: return choose(s.vertical, 1);
    case 29: return s.vertical;
    case 30: s.wrap_last_line = word(c, 1) != 0; changed = true; return ok;
    case 31: return s.wrap_last_line;
    case 32: return choose(s.optical, 1);
    case 33: return s.optical;
    case 34: s.fallback = share(h, c, c.arg(1)); changed = true; return ok;
    case 35: return give(c, 1, s.fallback ? s.fallback->copy(c) : Com());
    case 36: {
        if (!c.arg(1)) return invalid;
        const auto spacing = c.memory.read<LineSpacing>(c.arg(1));
        if (spacing.method > 2 || !(spacing.height >= 0) || !(spacing.leading >= 0 && spacing.leading <= 1)) return invalid;
        s.spacing = spacing;
        changed = true;
        return ok;
    }
    case 37: put(c, 1, s.spacing); return ok;
    case 38: s.axes = read_axes(c, c.arg(1), word(c, 2)); changed = true; return ok;
    case 39: return s.axes.size();
    case 40: {
        const auto room = word(c, 2);
        if (room < s.axes.size()) return insufficient;
        auto axes = s.axes;
        axes.resize(room);
        store(c, c.arg(1), axes);
        return ok;
    }
    case 41: return s.automatic_axes;
    case 42:
        if (layout && word(c, 1) > 1) return invalid;
        s.automatic_axes = word(c, 1);
        changed = true;
        return ok;
    default: return unsupported;
    }
}

struct Metrics2 { float left, top, width, full, height, layout_width, layout_height; Word depth, lines; float full_height; };
struct HitMetrics { Word position, length; float left, top, width, height; Word level, text, trimmed; };
static_assert(sizeof(HitMetrics) == 36);

// Whether a line may end between two neighbours that each have a say.
bool breaks(unsigned after, unsigned before) {
    if (after == must_break || before == must_break) return true;
    if (after == no_break || before == no_break) return false;
    return true;
}

bool selector(char32_t ch) { return (ch >= 0xfe00 && ch <= 0xfe0f) || (ch >= 0xe0100 && ch <= 0xe01ef); }
bool mongolian_selector(char32_t ch) { return ch >= 0x180b && ch <= 0x180d; }

// Whether a face can draw a whole user-perceived character.
bool draws(const Design& d, std::u16string_view character) {
    for (std::size_t at = 0; at < character.size();) {
        const auto [ch, units] = unicode::decode(character, at);
        at += units;
        if (selector(ch) || mongolian_selector(ch) || ch == 0x200c || ch == 0x200d) continue;
        if (!d.has(ch)) return false;
    }
    return true;
}
std::size_t next_character(const std::vector<bool>& starts, std::size_t at) {
    do ++at; while (at < starts.size() && !starts[at]);
    return at;
}

} // namespace

Shared share(Host& h, Call& c, Va object) { return object ? std::make_shared<Com>(h, c, object) : Shared(); }

// -------------------------------------------------------------- typography

Typography::Typography(Host& h) : Object(h, typography_class) {}

Va Typography::method(Call& c, unsigned, unsigned slot) {
    switch (slot) {
    case 3: {
        const auto packed = c.arg(1);
        features.push_back({Word(packed), Word(packed >> 32)});
        return ok;
    }
    case 4: return features.size();
    case 5:
        if (word(c, 1) >= features.size()) return invalid;
        put(c, 2, features[word(c, 1)]);
        return ok;
    default: return unsupported;
    }
}

// ----------------------------------------------------------------- formats

TextFormat::TextFormat(Host& h, Factory& f, Settings s) : Object(h, format_class), factory(&f), settings(std::move(s)) {}
TextFormat::~TextFormat() = default;

Va TextFormat::method(Call& c, unsigned, unsigned slot) {
    bool changed = false;
    return settings_method(host, c, settings, slot, false, *factory, changed);
}

const Settings* settings_of(Host& h, Va format) {
    if (const auto* own = h.as<TextFormat>(format)) return &own->settings;
    if (const auto* layout = h.as<TextLayout>(format)) return &layout->settings;
    return nullptr;
}

Ptr<TextFormat> create_format(Host& h, Call&, Factory& f, Settings s) {
    if (!(s.size > 0) || s.weight > 999 || s.style > 2 || s.stretch < 1 || s.stretch > 9) throw Failure{invalid};
    s.tab = 4 * s.size;
    s.locale = lower(std::move(s.locale));
    return h.make<TextFormat>(f, std::move(s));
}

// ---------------------------------------------------------------- fallback

std::optional<Instance> find_font(Host& h, Call& c, Factory& f, Va collection, Word model, std::u16string_view family,
                                  const Wanted& wanted) {
    Ptr<FontCollection> own;
    if (!collection) own = f.system_collection(model, false);
    else own = Ptr<FontCollection>(h.as<FontCollection>(collection));
    if (own) {
        const auto all = own->families;
        const auto index = all->find(family);
        if (!index) return {};
        const auto& found = all->load(*index);
        if (found.fonts.empty()) return {};
        auto font = found.fonts[matching(found, wanted).front()];
        return font;
    }
    // A collection the program implements itself.
    Block out(h, 16), name(h, (family.size() + 1) * 2);
    const std::u16string copy(family);
    h.memory.write(name, copy.c_str(), (copy.size() + 1) * 2);
    check(Com::invoke(c, collection, 5, {name, out, out + 8}));
    if (!out.read<Word>(8)) return {};
    const auto index = out.read<Word>();
    out.write(0, Va{});
    check(Com::invoke(c, collection, 4, {index, out}));
    const Com members(h, c, out.read<Va>(), true);
    if (!members) return {};
    out.write(0, Va{});
    check(members.call(c, 7, {wanted.weight, wanted.stretch, wanted.style, out}));
    const Com font(h, c, out.read<Va>(), true);
    if (auto* known = h.as<Font>(font.get())) return known->instance;
    if (!font) return {};
    out.write(0, Va{});
    check(font.call(c, 13, {out}));
    const Com face(h, c, out.read<Va>(), true);
    if (auto* known = h.as<FontFace>(face.get())) return known->instance;
    return {};
}

std::optional<Instance> host_fallback(const Design& base, std::u16string_view character, std::u16string_view locale,
                                      const Wanted& wanted) {
    static std::mutex lock;
    static std::map<std::tuple<const void*, std::u16string, std::u16string>, FacePtr> known;
    static std::uint64_t seen{};
    std::u16string text(character);
    if (mongolian_selector(text[0])) text = u"\u1820";
    FacePtr found;
    {
        std::scoped_lock hold(lock);
        if (const auto now = offscreen::fonts::generation(); now != seen) { known.clear(); seen = now; }
        const auto key = std::tuple(static_cast<const void*>(base.face.get()), text, std::u16string(locale));
        if (const auto it = known.find(key); it != known.end()) found = it->second;
        else {
            found = fallback_face(base, text, locale);
            if (found) {
                if (known.size() >= 2048) known.clear();
                known.emplace(key, found);
            }
        }
    }
    if (!found) return {};
    Instance out{found, {}, 0, 0, {}};
    const auto d = out.design();
    if (wanted.weight >= 600 && d->weight < 550) out.simulations |= bold_simulation;
    if (wanted.style && !d->style) out.simulations |= oblique_simulation;
    return out;
}

FontFallback::FontFallback(Host& h, Factory& f, std::vector<Mapping> m, bool s)
    : Object(h, fallback_class), visible(&f), factory(&f), mappings(std::move(m)), system(s) {}
FontFallback::~FontFallback() { if (factory->fallback == this) factory->fallback = nullptr; }

Mapped FontFallback::map(Call& c, std::u16string_view text, std::u16string_view locale, const std::optional<Instance>& base,
                         const Wanted& wanted) {
    const auto starts = unicode::graphemes(text);
    if (text.empty()) return {};
    // Selectors with nothing before them belong to no font.
    std::size_t lead = 0;
    while (lead < text.size()) {
        const auto [ch, units] = unicode::decode(text, lead);
        if (!selector(ch)) break;
        lead += units;
    }
    if (lead) return {lead, {}, 1};
    std::optional<Instance> usual; // what the system draws ordinary text with
    const auto choose = [&](std::size_t at) -> Mapped {
        const auto end = next_character(starts, at);
        const auto character = text.substr(at, end - at);
        const auto ch = unicode::decode(text, at).first;
        if (base && draws(*base->design(), character)) return {end - at, base, 1};
        for (const auto& m : mappings) {
            if (!m.locale.empty() && !same_name(m.locale, locale.substr(0, m.locale.size()))) continue;
            if (std::ranges::none_of(m.ranges, [&](const Range& r) { return ch >= r.first && ch <= r.last; })) continue;
            for (const auto& family : m.families) {
                auto font = find_font(host, c, *factory, address_of(m.collection), model_wws, family, wanted);
                if (font && draws(*font->design(), character)) return {end - at, std::move(font), m.scale};
            }
        }
        if (!system) return {end - at, {}, 1};
        if (!usual) usual = find_font(host, c, *factory, 0, model_wws, u"Segoe UI", wanted);
        if (usual && draws(*usual->design(), character)) return {end - at, usual, 1};
        const auto design = base ? base->design() : usual ? usual->design() : nullptr;
        if (!design) return {end - at, {}, 1};
        return {end - at, host_fallback(*design, character, locale, wanted), 1};
    };
    auto out = choose(0);
    while (out.length < text.size()) {
        const auto next = choose(out.length);
        const bool same = out.font && next.font ? out.font->same(*next.font) : !out.font && !next.font;
        if (!same || next.scale != out.scale) {
            // Punctuation and spaces stay with the text before them.
            const auto character = text.substr(out.length, next.length);
            const bool neutral = unicode::inherits_script(unicode::script(unicode::decode(character, 0).first));
            const bool base_draws = base && draws(*base->design(), character);
            if (!neutral || base_draws || !out.font || !draws(*out.font->design(), character)) break;
        }
        out.length += next.length;
    }
    return out;
}

Va FontFallback::method(Call& c, unsigned, unsigned slot) {
    // (source, position, length, collection, family, weight, style, stretch, mapped, font, scale) or
    // (source, position, length, collection, family, axes, count, mapped, scale, face)
    if (slot != 3 && slot != 4) return unsupported;
    const unsigned mapped = slot == 3 ? 9 : 8, font = 10, scale = slot == 3 ? 11 : 9;
    put(c, mapped, Word{});
    put(c, scale, 1.0f);
    put(c, font, Va{});
    if (!c.arg(1)) return invalid;
    const Word position = word(c, 2), length = word(c, 3);
    if (!length) return ok;
    const auto text = source_text(host, c, c.arg(1), position, length);
    if (text.empty()) return ok;
    const auto locale = source_locale(host, c, c.arg(1), position);
    Wanted wanted;
    std::vector<Axis> axes;
    if (slot == 3) wanted = {word(c, 6), word(c, 8), word(c, 7)};
    else {
        axes = read_axes(c, c.arg(6), word(c, 7));
        for (const auto& a : axes) {
            if (a.tag == weight_axis) wanted.weight = unsigned(a.value);
            if ((a.tag == italic_axis && a.value > 0) || (a.tag == slant_axis && a.value < 0)) wanted.style = 2;
        }
    }
    std::optional<Instance> base;
    if (c.arg(5)) base = find_font(host, c, *factory, c.arg(4), model_wws, c.wide(c.arg(5), 512), wanted);
    auto found = map(c, text, locale, base, wanted);
    put(c, mapped, Word(found.length));
    put(c, scale, found.scale);
    if (!found.font) return ok;
    if (slot == 4) {
        if (!axes.empty()) found.font->axes = std::move(axes);
        return give(c, font, factory->face(c, *found.font));
    }
    return give(c, font, font_object(host, *factory, *found.font));
}

Ptr<FontFallback> system_fallback(Host& h, Factory& f) {
    if (f.fallback) return Ptr<FontFallback>(static_cast<FontFallback*>(f.fallback));
    auto made = h.make<FontFallback>(f, std::vector<FontFallback::Mapping>(), true);
    f.fallback = made.get();
    return made;
}

namespace {

class FontFallbackBuilder final : public Object {
public:
    Ptr<Factory> factory;
    std::vector<FontFallback::Mapping> mappings;
    bool system{};
    FontFallbackBuilder(Host& h, Factory& f) : Object(h, builder_class), factory(&f) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        switch (slot) {
        case 3: { // AddMapping(ranges, count, families, count, collection, locale, base family, scale)
            const Word ranges = word(c, 2), families = word(c, 4);
            const auto scale = real(c, 8);
            if (!c.arg(1) || !ranges || !c.arg(3) || !families || !(scale >= 0)) return invalid;
            FontFallback::Mapping m;
            m.ranges = array<Range>(c, c.arg(1), ranges);
            for (const auto name : array<Va>(c, c.arg(3), families)) {
                if (!name) return invalid;
                m.families.push_back(c.wide(name, 512));
            }
            m.collection = share(host, c, c.arg(5));
            if (c.arg(6)) m.locale = c.wide(c.arg(6), 128);
            m.scale = scale;
            if (std::ranges::any_of(m.ranges, [](const Range& r) { return r.first <= r.last; })) mappings.push_back(std::move(m));
            return ok;
        }
        case 4: { // AddMappings(fallback)
            const auto* other = host.as<FontFallback>(c.arg(1));
            if (!other) return invalid;
            mappings.insert(mappings.end(), other->mappings.begin(), other->mappings.end());
            system |= other->system;
            return ok;
        }
        case 5: return give(c, 1, host.make<FontFallback>(*factory, mappings, system));
        default: return unsupported;
        }
    }
};

} // namespace

Ptr<Object> make_fallback_builder(Host& h, Factory& f) { return h.make<FontFallbackBuilder>(f); }

// ----------------------------------------------------------------- layouts

TextLayout::TextLayout(Host& h, Factory& f, std::u16string t, const Settings& s, float width, float height, Gdi g)
    : Object(h, layout_class), factory(&f), text(std::move(t)), settings(s), gdi(g), max_width(width), max_height(height),
      collection(s.collection), family(s.family), locale(s.locale), weight(s.weight), style(s.style), stretch(s.stretch),
      size(s.size), axes(s.axes) {}
TextLayout::~TextLayout() = default;

Ptr<TextLayout> create_layout(Host& h, Call& c, Factory& f, Va text, Word length, Va format, float width, float height,
                              TextLayout::Gdi gdi) {
    const auto* settings = settings_of(h, format);
    if (!settings || !text || !(width >= 0) || !(height >= 0)) throw Failure{invalid};
    const auto units = array<char16_t>(c, text, length);
    return h.make<TextLayout>(f, std::u16string(units.begin(), units.end()), *settings, width, height, gdi);
}

Va TextLayout::method(Call& c, unsigned facet, unsigned slot) {
    // The format's members, wherever the layout interfaces repeat them.
    unsigned member = facet || slot < 28 ? slot : 0;
    if (!facet) {
        if (slot >= 72 && slot <= 79) member = slot - 44;
        if (slot == 81 || slot == 82) member = slot - 45;
        if (slot == 87 || slot == 88) member = slot - 46;
    }
    if (!member) return layout_method(c, slot);
    bool changed = false;
    const auto result = settings_method(host, c, settings, member, true, *factory, changed);
    if (changed) result_.reset();
    return result;
}

Va TextLayout::layout_method(Call& c, unsigned slot) {
    const auto range = [&](unsigned i) -> Range {
        const auto packed = c.arg(i);
        const Range r{Word(packed), Word(packed >> 32)};
        if (r.last > ~0u - r.first) throw Failure{invalid};
        return r;
    };
    const auto set = [&](auto& ranges, unsigned i, const auto& value) -> Va {
        const auto r = range(i);
        ranges.set(r.first, r.last, value);
        result_.reset();
        return ok;
    };
    const auto say = [&](const auto& ranges, unsigned i) { put_optional(c, i, ranges.range(word(c, 1))); };
    const auto get = [&](const auto& ranges) -> Va {
        put(c, 2, ranges[word(c, 1)]);
        say(ranges, 3);
        return ok;
    };
    const auto flag = [&](const Ranges<bool>& ranges) -> Va {
        put(c, 2, Word(ranges[word(c, 1)]));
        say(ranges, 3);
        return ok;
    };
    const auto object = [&](const Ranges<Shared>& ranges) -> Va {
        const auto& value = ranges[word(c, 1)];
        const auto r = ranges.range(word(c, 1));
        give(c, 2, value ? value->copy(c) : Com());
        put_optional(c, 3, r);
        return ok;
    };
    const auto name = [&](const Ranges<std::u16string>& ranges, bool length) -> Va {
        const auto& value = ranges[word(c, 1)];
        if (length) {
            put(c, 2, Word(value.size()));
            say(ranges, 3);
            return ok;
        }
        const auto r = ranges.range(word(c, 1));
        if (!c.arg(2) && !word(c, 3)) return invalid;
        const auto hr = text_out(c, 2, word(c, 3), value);
        if (hr == ok) put_optional(c, 4, r);
        return hr;
    };
    switch (slot) {
    case 28:
    case 29: {
        const auto value = real(c, 1);
        if (!(value >= 0)) return invalid;
        auto& limit = slot == 28 ? max_width : max_height;
        if (limit != value) result_.reset();
        limit = value;
        return ok;
    }
    case 30: return set(collection, 2, share(host, c, c.arg(1)));
    case 31:
        if (!c.arg(1)) return invalid;
        return set(family, 2, c.wide(c.arg(1), 4096));
    case 32: return word(c, 1) > 999 ? Va(invalid) : set(weight, 2, word(c, 1));
    case 33: return word(c, 1) > 2 ? Va(invalid) : set(style, 2, word(c, 1));
    case 34: return word(c, 1) < 1 || word(c, 1) > 9 ? Va(invalid) : set(stretch, 2, word(c, 1));
    case 35: return !(real(c, 1) > 0) ? Va(invalid) : set(size, 2, real(c, 1));
    case 36: return set(underline, 2, word(c, 1) != 0);
    case 37: return set(strike, 2, word(c, 1) != 0);
    case 38: return set(effect, 2, share(host, c, c.arg(1)));
    case 39: return set(item, 2, share(host, c, c.arg(1)));
    case 40: return set(typography, 2, share(host, c, c.arg(1)));
    case 41: {
        if (!c.arg(1)) return invalid;
        const auto value = c.wide(c.arg(1), 4096);
        return value.size() >= 85 ? Va(invalid) : set(locale, 2, lower(value));
    }
    case 42: c.return_float(max_width); return 0;
    case 43: c.return_float(max_height); return 0;
    case 44: {
        const auto& value = collection[word(c, 1)];
        const auto r = collection.range(word(c, 1));
        if (value) give(c, 2, value->copy(c));
        else give(c, 2, factory->system_collection(settings.model, false));
        put_optional(c, 3, r);
        return ok;
    }
    case 45: return name(family, true);
    case 46: return name(family, false);
    case 47: return get(weight);
    case 48: return get(style);
    case 49: return get(stretch);
    case 50: return get(size);
    case 51: return flag(underline);
    case 52: return flag(strike);
    case 53: return object(effect);
    case 54: return object(item);
    case 55: return object(typography);
    case 56: return name(locale, true);
    case 57: return name(locale, false);
    case 58: return c.arg(2) ? draw(c, c.arg(1), c.arg(2), {real(c, 3), real(c, 4)}) : invalid;
    case 59: case 83: { // GetLineMetrics
        const auto r = result(c);
        std::vector<std::array<Word, 6>> basic;
        std::vector<std::array<Word, 8>> extended;
        for (const auto& l : r->lines) {
            basic.push_back({Word(l.length), Word(l.trailing), Word(l.newline), Word(bits(l.height)), Word(bits(l.baseline)), l.trimmed});
            const auto& b = basic.back();
            extended.push_back({b[0], b[1], b[2], b[3], b[4], b[5], 0, 0});
        }
        return slot == 59 ? fill(c, 1, word(c, 2), 3, basic) : fill(c, 1, word(c, 2), 3, extended);
    }
    case 60: case 71: { // GetMetrics
        const auto r = result(c);
        const Metrics2 out{r->left, r->top, r->width, r->full, r->height, max_width, max_height, r->depth, Word(r->lines.size()), r->height};
        if (!c.arg(1)) return bad_pointer;
        c.memory.write(c.arg(1), &out, slot == 60 ? 36 : 40);
        return ok;
    }
    case 61: put(c, 1, overhang(c)); return ok;
    case 62: {
        const auto r = result(c);
        std::vector<std::array<Word, 2>> out;
        for (const auto& k : r->clusters)
            out.push_back({Word(bits(k.width)), Word(k.length) | Word(k.wraps) << 16 | Word(k.space) << 17 | Word(k.newline) << 18 |
                                                    Word(k.hyphen) << 19 | Word(r->parts[k.part].rtl()) << 20});
        return fill(c, 1, word(c, 2), 3, out);
    }
    case 63: { // DetermineMinWidth
        if (!c.arg(1)) return invalid;
        const auto r = result(c);
        float widest = 0, run = 0, spaces = 0;
        for (const auto& k : r->clusters) {
            if (k.space) spaces += k.width; // counts only between visible characters
            else {
                run += (run > 0 ? spaces : 0) + k.width;
                spaces = 0;
            }
            widest = std::max(widest, run);
            if (k.wraps || k.newline) run = spaces = 0;
        }
        put(c, 1, widest);
        return ok;
    }
    case 64: return hit_point(c);
    case 65: return hit_position(c);
    case 66: return hit_range(c);
    case 67: return set(kerning, 2, word(c, 1) != 0);
    case 68: return flag(kerning);
    case 69: {
        const Spacing value{real(c, 1), real(c, 2), real(c, 3)};
        return value.minimum < 0 ? Va(invalid) : set(spacing, 4, value);
    }
    case 70: {
        const auto& value = spacing[word(c, 1)];
        put(c, 2, value.leading);
        put(c, 3, value.trailing);
        put(c, 4, value.minimum);
        say(spacing, 5);
        return ok;
    }
    case 80: result_.reset(); return ok;
    case 84: return set(axes, 3, read_axes(c, c.arg(1), word(c, 2)));
    case 85: return axes[word(c, 1)].size();
    case 86: {
        const auto& value = axes[word(c, 1)];
        const auto room = word(c, 3);
        if (room < value.size()) return insufficient;
        auto copy = value;
        copy.resize(room);
        store(c, c.arg(2), copy);
        say(axes, 4);
        return ok;
    }
    default: return unsupported;
    }
}

// ----------------------------------------------------------------- shaping

Pin<FontFace> TextLayout::face(Call& c, Word at) {
    const Wanted wanted{weight[at], stretch[at], style[at]};
    auto font = find_font(host, c, *factory, address_of(collection[at]), settings.model, family[at], wanted);
    for (const auto* usual : {u"Segoe UI", u"Tahoma", u"Arial", u"Helvetica"})
        if (!font) font = find_font(host, c, *factory, 0, model_wws, usual, wanted);
    if (!font) throw Failure{no_font};
    auto coordinates = axes[at];
    if (settings.automatic_axes == 1 && std::ranges::none_of(coordinates, [](const Axis& a) { return a.tag == size_axis; }))
        coordinates.push_back({size_axis, size[at]});
    if (!coordinates.empty()) font->axes = std::move(coordinates);
    return Pin<FontFace>(factory->face(c, std::move(*font)).get());
}

void TextLayout::measure(Part& p) const {
    if (p.kind == Part::object) {
        p.above = p.metrics.baseline;
        p.below = p.metrics.height - p.metrics.baseline;
        return;
    }
    const auto& d = *p.face->design;
    const auto pixels = double(p.em) * gdi.pixels * (gdi.transform.yy > 0 ? gdi.transform.yy : 1);
    const auto m = gdi.on ? gdi_metrics(d, pixels) : d.metrics;
    const int gap = settings.spacing.gap == 1 ? 0 : m.gap;
    p.above = float(m.ascent + gap) * p.em / float(d.units);
    p.below = float(m.descent) * p.em / float(d.units);
}

void TextLayout::shape(Call& c, Result& r) {
    const auto n = text.size();
    if (!n) return;
    const auto levels = unicode::bidi(text, settings.reading == 1);
    const auto scripts = itemize(text);
    const auto letters = unicode::graphemes(text);
    const auto points = breakpoints(text);
    r.levels = levels.resolved;
    Ptr<FontFallback> fallback(host.as<FontFallback>(address_of(settings.fallback)));
    if (!fallback) fallback = system_fallback(host, *factory);
    std::size_t script = 0;
    for (std::size_t at = 0; at < n;) {
        while (at >= scripts[script].start + scripts[script].length) ++script;
        const auto position = Word(at);
        Part p{};
        p.start = at;
        p.level = levels.resolved[at];
        p.locale = locale[position];
        p.em = size[position];
        if (item[position]) {
            p.kind = Part::object;
            p.item = item[position];
            p.length = std::min<std::size_t>(item.next(position), n) - at;
            Block out(host, 32);
            if (Word(p.item->call(c, 4, {out})) & 0x80000000u) p.metrics = {};
            else p.metrics = out.read<InlineMetrics>();
            measure(p);
            r.clusters.push_back({at, p.length, r.parts.size(), 0, 0, p.metrics.width});
            at += p.length;
            r.parts.push_back(std::move(p));
            continue;
        }
        const auto base = face(c, position);
        p.face = base;
        const auto stop = [&](std::size_t limit) { // where a property other than an effect changes
            limit = std::min({limit, scripts[script].start + scripts[script].length, n});
            for (const auto next : {collection.next(position), family.next(position), weight.next(position), style.next(position),
                                    stretch.next(position), size.next(position), locale.next(position), item.next(position),
                                    typography.next(position), kerning.next(position), spacing.next(position), axes.next(position)})
                limit = std::min<std::size_t>(limit, next);
            for (auto i = at + 1; i < limit; ++i)
                if (levels.resolved[i] != p.level || line_end(text[i]) || text[i] == 0xad) return i;
            return limit;
        };
        const auto spread = [&](std::size_t end) { // one empty cluster per character
            p.length = end - at;
            for (auto i = at; i < end;) {
                const auto units = unicode::decode(text, i).second;
                r.clusters.push_back({i, units, r.parts.size(), 0, 0, 0});
                i += units;
            }
        };
        if (line_end(text[at])) {
            p.kind = Part::newline;
            spread(at + 1);
        } else if (text[at] == 0xad) {
            p.kind = Part::hyphen;
            p.length = 1;
            p.glyphs = {base->design->glyph(u'-')};
            p.clusters = {0};
            p.advances = {float(base->scaled(p.glyphs[0], p.em))};
            p.offsets = {{}};
            r.clusters.push_back({at, 1, r.parts.size(), 0, 0, 0});
        } else if (scripts[script].analysis.shapes && text[at] != u'\t') {
            p.kind = Part::hidden;
            auto end = stop(n);
            for (auto i = at + 1; i < end; ++i) if (text[i] == u'\t') end = i;
            spread(end);
        } else if (text[at] == u'\t') {
            p.kind = Part::text;
            p.length = 1;
            p.glyphs = {base->design->glyph(u' ')};
            p.clusters = {0};
            p.advances = {0};
            p.offsets = {{}};
            r.clusters.push_back({at, 1, r.parts.size(), 0, 1, 0});
            r.clusters.back().tab = true;
        } else {
            p.kind = Part::text;
            auto end = stop(n);
            while (end < n && unicode::low(text[end]) && unicode::high(text[end - 1])) ++end;
            const std::u16string_view piece(text.data() + at, end - at);
            if (!draws(*base->design, piece)) {
                const auto mapped = fallback->map(c, piece, p.locale, base->instance,
                                                  {weight[position], stretch[position], style[position]});
                end = at + mapped.length;
                if (mapped.font) {
                    p.face = Pin<FontFace>(factory->face(c, *mapped.font).get());
                    p.em *= mapped.scale;
                }
            }
            p.length = end - at;
            const auto& d = *p.face->design;
            std::vector<FeatureRange> features;
            features.push_back({p.length, {}});
            if (kerning[position]) features[0].features.push_back({axis_tag("kern"), 1});
            if (const auto* chosen = host.as<Typography>(address_of(typography[position])))
                features[0].features.insert(features[0].features.end(), chosen->features.begin(), chosen->features.end());
            auto run = shape_text(d, std::u16string_view(text).substr(at, p.length), false, p.rtl(),
                                  scripts[script].analysis.script, p.locale, features);
            const double scale = double(p.em) / d.units;
            p.glyphs = std::move(run.shaped.glyphs);
            p.clusters = std::move(run.shaped.clusters);
            for (std::size_t g = 0; g < p.glyphs.size(); ++g) {
                auto advance = run.shaped.advances[g] * scale;
                if (gdi.on) advance = std::floor(advance * gdi.pixels + .5) / gdi.pixels;
                p.advances.push_back(float(advance));
                p.offsets.push_back({float(run.shaped.offsets[g].first * scale), float(run.shaped.offsets[g].second * scale)});
            }
            if (const auto& s = spacing[position]; s != Spacing{})
                space_clusters(s.leading, s.trailing, s.minimum, p.clusters, run.glyph_properties, p.advances, p.offsets);
            for (std::size_t i = 0; i < p.length;) {
                auto next = i + 1;
                while (next < p.length && p.clusters[next] == p.clusters[i]) ++next;
                const std::size_t first = p.clusters[i], last = next < p.length ? p.clusters[next] : p.glyphs.size();
                float width = 0;
                for (auto g = first; g < last; ++g) width += p.advances[g];
                r.clusters.push_back({at + i, next - i, r.parts.size(), first, last, width});
                i = next;
            }
        }
        measure(p);
        at += p.length;
        r.parts.push_back(std::move(p));
    }
    // What may follow each cluster.
    const auto condition = [&](const Part& p, unsigned which) -> unsigned {
        Block out(host, 16);
        if (Word(p.item->call(c, 6, {out, out + 4})) & 0x80000000u) return no_break;
        return out.read<Word>(which * 4);
    };
    for (std::size_t i = 0; i < r.clusters.size(); ++i) {
        auto& k = r.clusters[i];
        const auto& p = r.parts[k.part];
        const auto end = k.start + k.length;
        if (p.kind != Part::object) {
            k.space = true;
            for (auto t = k.start; t < end; ++t) k.space &= (points[t] & space_mark) != 0;
            k.hyphen = p.kind == Part::hyphen;
            k.newline = p.kind == Part::newline && !(text[k.start] == u'\r' && end < n && text[end] == u'\n');
        }
        if (i + 1 == r.clusters.size() || k.newline) k.wraps = true;
        else {
            const auto& following = r.parts[r.clusters[i + 1].part];
            if (p.kind == Part::object || following.kind == Part::object)
                k.wraps = breaks(p.kind == Part::object ? condition(p, 1) : after(points[end - 1]) == must_break ? must_break : 0u,
                                 following.kind == Part::object ? condition(following, 0) : 0u);
            else k.wraps = after(points[end - 1]) != no_break;
        }
    }
}

// ------------------------------------------------------------------- lines

void TextLayout::lines(Call& c, Result& r) {
    auto& all = r.clusters;
    const auto n = all.size();
    constexpr float slack = 1.0f / 1024;
    float sign = 0;
    if (settings.sign && settings.trimming.granularity) {
        Block out(host, 32);
        if (!(Word(settings.sign->call(c, 4, {out})) & 0x80000000u)) sign = out.read<InlineMetrics>().width;
    }
    const auto empty = [&](std::size_t start) { // a line without text still has a height
        Part p{};
        p.kind = Part::newline;
        p.face = face(c, Word(start && start == text.size() ? start - 1 : start));
        p.em = size[Word(start && start == text.size() ? start - 1 : start)];
        measure(p);
        return std::pair(p.above, p.below);
    };
    const auto finish = [&](std::size_t first, std::size_t last) {
        Line line;
        line.first = first;
        line.last = line.kept = line.tail = last;
        line.start = first < n ? all[first].start : text.size();
        for (auto i = first; i < last; ++i) line.length += all[i].length;
        if (last > first && all[last - 1].hyphen && last < n) {
            auto& k = all[last - 1];
            k.width = r.parts[k.part].advances[0];
            k.glyph_end = 1;
        }
        auto visible = last;
        while (visible > first && all[visible - 1].space) line.trailing += all[--visible].length;
        if (last > first && all[last - 1].newline) {
            line.newline = 1;
            if (last - first > 1 && text[all[last - 1].start] == u'\n' && text[all[last - 2].start] == u'\r' &&
                r.parts[all[last - 2].part].kind == Part::newline) line.newline = 2;
        }
        float above = 0, below = 0;
        for (auto i = first; i < last; ++i) {
            const auto& p = r.parts[all[i].part];
            above = std::max(above, p.above);
            below = std::max(below, p.below);
            line.full += all[i].width;
            if (i < visible) line.width += all[i].width;
        }
        if (first == last) std::tie(above, below) = empty(line.start);
        line.baseline = above;
        line.height = above + below;
        if (settings.spacing.method == 1) {
            line.height = settings.spacing.height;
            line.baseline = settings.spacing.baseline;
        } else if (settings.spacing.method == 2) {
            line.height *= settings.spacing.height;
            line.baseline *= settings.spacing.baseline;
        }
        if (settings.trimming.granularity && line.width > max_width + slack) {
            line.trimmed = true;
            float room = max_width - sign;
            // Keep the text from the last delimiters on, as in a path.
            if (settings.trimming.delimiter && settings.trimming.count) {
                auto from = visible;
                Word seen = 0;
                float width = 0;
                while (from > first && seen < settings.trimming.count) {
                    width += all[--from].width;
                    if (unicode::decode(text, all[from].start).first == settings.trimming.delimiter) ++seen;
                }
                if (seen == settings.trimming.count && width <= room) {
                    line.tail = from;
                    line.last = last;
                    room -= width;
                }
            }
            float width = 0;
            auto kept = first;
            while (kept < line.tail && width + all[kept].width <= room) width += all[kept++].width;
            if (settings.trimming.granularity == 2) {
                auto whole = kept;
                while (whole > first && !all[whole - 1].wraps) --whole;
                if (whole > first) kept = whole;
            }
            if (kept == first && line.tail == last) ++kept; // never an empty line
            line.kept = kept;
            line.sign = settings.sign && (last - first > 1);
            line.sign_width = line.sign ? sign : 0;
            line.width = line.sign_width;
            for (auto i = first; i < last; ++i) if (i < kept || i >= line.tail) line.width += all[i].width;
            line.full = line.width;
        }
        r.lines.push_back(std::move(line));
    };
    std::size_t first = 0;
    bool open = true; // text or a line break asks for one more line
    while (first < n) {
        float x = 0;
        std::size_t allowed = first, end = n;
        open = false;
        for (auto i = first; i < n; ++i) {
            auto& k = all[i];
            if (k.tab) {
                const auto stop = settings.tab;
                k.width = (std::floor(x / stop + 1e-4f) + 1) * stop - x;
                r.parts[k.part].advances[0] = k.width;
            }
            if (k.hyphen) { k.width = 0; k.glyph_end = 0; }
            if (!k.space && settings.wrapping != 1 && i > first && x + k.width > max_width + slack) {
                if (settings.wrapping == 4) { end = i; break; }
                if (allowed > first) { end = allowed; break; }
                // A line that can be trimmed keeps a word that does not fit.
                if (settings.wrapping != 3 && !(settings.wrapping == 0 && settings.trimming.granularity)) { end = i; break; }
            }
            x += k.width;
            if (k.wraps) allowed = i + 1;
            if (k.newline) { end = i + 1; open = true; break; }
            if (settings.wrapping == 3 && allowed == i + 1 && x > max_width + slack && i + 1 < n && !all[i + 1].space) {
                end = i + 1;
                break;
            }
        }
        finish(first, end);
        first = end;
    }
    if (open) finish(n, n);

    float top = 0;
    for (auto& line : r.lines) {
        line.top = top;
        top += line.height;
    }
    r.height = top;
    r.top = settings.paragraph_alignment == 1 ? max_height - r.height
          : settings.paragraph_alignment == 2 ? (max_height - r.height) / 2 : 0;
    float left = std::numeric_limits<float>::max(), right = std::numeric_limits<float>::lowest();
    Byte high = 0;
    for (auto& line : r.lines) {
        place(r, line);
        left = std::min(left, line.left);
        right = std::max(right, line.left + line.width);
        r.width = std::max(r.width, line.width);
        r.full = std::max(r.full, line.full);
        for (const auto level : line.levels) high = std::max(high, level);
        line.top += r.top;
    }
    r.left = left;
    if (right - left > r.width + slack) r.width = right - left;
    r.depth = unsigned(high) + 1; // boxes a range may need in one line
}

void TextLayout::place(Result& r, Line& line) {
    const Byte base = settings.reading == 1;
    const auto count = line.last - line.first;
    line.widths.resize(count);
    line.x.resize(count);
    line.order.resize(count);
    line.levels.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& k = r.clusters[line.first + i];
        line.widths[i] = k.width;
        line.levels[i] = r.levels[k.start];
    }
    // Trailing white space takes the paragraph's direction.
    for (auto i = count; i-- && r.clusters[line.first + i].space;) line.levels[i] = base;
    auto alignment = settings.text_alignment;
    if (alignment == 3) { // justified: spaces share what is left, except on a paragraph's last line
        const bool last = line.last == r.clusters.size() || line.newline;
        const auto rest = max_width - line.width;
        std::vector<std::size_t> gaps;
        auto end = count;
        while (end && r.clusters[line.first + end - 1].space) --end;
        for (std::size_t i = 0; i < end; ++i) if (r.clusters[line.first + i].space && !r.clusters[line.first + i].tab) gaps.push_back(i);
        if (!last && rest > 0 && !gaps.empty() && !line.trimmed) {
            for (const auto i : gaps) line.widths[i] += rest / float(gaps.size());
            line.width = max_width;
            line.full += rest;
        }
        alignment = 0;
    }
    if (settings.reading == 1 && alignment < 2) alignment ^= 1;
    line.left = alignment == 0 ? 0 : alignment == 1 ? max_width - line.width : (max_width - line.width) / 2;
    if (gdi.on) line.left = std::floor(line.left * gdi.pixels) / gdi.pixels;
    // Rule L2 over the clusters shown, with the trimming sign between them.
    constexpr auto sign = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> visual;
    std::vector<Byte> levels;
    for (std::size_t i = 0; i < count; ++i) {
        const auto at = line.first + i;
        if (at == line.kept && line.sign) { visual.push_back(sign); levels.push_back(base); }
        if (at >= line.kept && at < line.tail) continue;
        visual.push_back(i);
        levels.push_back(line.levels[i]);
    }
    if (line.sign && line.kept == line.last) { visual.push_back(sign); levels.push_back(base); }
    unsigned high = 0;
    for (const auto level : levels) high = std::max<unsigned>(high, level);
    for (; high > 0; --high)
        for (std::size_t i = 0; i < levels.size();) {
            if (levels[i] < high) { ++i; continue; }
            auto end = i;
            while (end < levels.size() && levels[end] >= high) ++end;
            std::reverse(visual.begin() + std::ptrdiff_t(i), visual.begin() + std::ptrdiff_t(end));
            std::reverse(levels.begin() + std::ptrdiff_t(i), levels.begin() + std::ptrdiff_t(end));
            i = end;
        }
    // White space that ends a right-to-left line hangs over its left edge.
    float x = line.left - (base ? line.full - line.width : 0);
    for (std::size_t v = 0; v < visual.size(); ++v) {
        if (visual[v] == sign) {
            line.sign_left = x;
            x += line.sign_width;
            continue;
        }
        line.x[visual[v]] = x;
        line.order[visual[v]] = v;
        x += line.widths[visual[v]];
    }
    for (auto i = line.kept; i < line.tail; ++i) {
        line.x[i - line.first] = line.sign_left;
        line.widths[i - line.first] = 0;
        line.order[i - line.first] = sign;
    }
}

std::shared_ptr<const TextLayout::Result> TextLayout::result(Call& c) {
    if (result_) return result_;
    if ((settings.flow < 2) == (settings.reading >= 2)) throw Failure{flow_conflict};
    auto made = std::make_shared<Result>();
    shape(c, *made);
    lines(c, *made);
    result_ = made;
    return made;
}

// ----------------------------------------------------------------- drawing

namespace {

// Places a baseline on whole pixels of a target that is not rotated by
// anything but a multiple of 90 degrees.
float snap(const Matrix& m, float pixels, float y) {
    const bool straight = m.xy == 0 && m.yx == 0, turned = m.xx == 0 && m.yy == 0;
    if (!(pixels > 0) || (!straight && !turned)) return y;
    const float determinant = m.xx * m.yy - m.xy * m.yx;
    if (std::fabs(determinant) <= 1e-10f) return std::floor(y * pixels + .5f) / pixels;
    const float scale = straight ? m.yy : m.yx, shift = straight ? m.dy : m.dx;
    return (std::floor(scale * (y * pixels) + shift + .5f) - shift) / scale / pixels;
}

struct Description { Va locale, string; Word length, padding; Va clusters; Word position, more; };
static_assert(sizeof(Description) == 40);
struct Underline { float width, thickness, offset, run_height; Word reading, flow; Va locale; Word measuring, padding; };
struct Strikethrough { float width, thickness, offset; Word reading, flow, padding; Va locale; Word measuring, more; };
static_assert(sizeof(Underline) == 40 && sizeof(Strikethrough) == 40);

struct Name16 { // a string and its terminator in guest memory
    Block block;
    Name16(Host& h, const std::u16string& s) : block(h, (s.size() + 1) * 2) {
        h.memory.write(block, s.c_str(), (s.size() + 1) * 2);
    }
};

} // namespace

Word TextLayout::draw(Call& c, Va context, Va target, Point origin) {
    const auto r = result(c);
    Pin<Recorder> own(host.as<Recorder>(target));
    const Word measuring = !gdi.on ? 0 : gdi.natural ? 2 : 1;
    if (!own && !r->text) {
        const_cast<Result&>(*r).text = std::make_shared<Block>(host, (text.size() + 1) * 2);
        host.memory.write(*r->text, text.c_str(), (text.size() + 1) * 2);
    }
    Matrix matrix;
    float pixels = 0;
    if (own) {
        if (own->snap) { matrix = own->matrix; pixels = own->pixels; }
    } else {
        Block out(host, 32);
        out.write(0, Word{});
        check(Com::invoke(c, target, 3, {context, out}));
        if (!out.read<Word>()) {
            check(Com::invoke(c, target, 4, {context, out}));
            matrix = out.read<Matrix>();
            check(Com::invoke(c, target, 5, {context, out}));
            pixels = out.read<float>();
        }
    }
    struct Rule { float left, right, y, thickness, offset, height; std::u16string locale; Shared effect; bool strike; };
    struct Object { Va item; Shared keep; float x, y; bool rtl; Shared effect; };
    std::vector<Rule> rules;
    std::vector<Object> objects;
    const auto call = [&](unsigned slot, float x, float y, std::initializer_list<Va> rest) {
        std::vector<Va> all{target, context, bits(x), bits(y)};
        all.insert(all.end(), rest);
        CallbackFp layout{};
        layout.slot_bytes[2] = layout.slot_bytes[3] = 4;
        check(c.callback_fp(c.memory.read<Va>(c.memory.read<Va>(target) + 8 * slot), all, layout));
    };
    for (const auto& line : r->lines) {
        const float baseline = snap(matrix, pixels, origin.y + line.top + line.baseline);
        for (auto first = line.first; first < line.last;) {
            if (first >= line.kept && first < line.tail) { first = line.tail; continue; }
            const auto& k = r->clusters[first];
            const auto& p = r->parts[k.part];
            const auto at = Word(k.start);
            const bool lined = underline[at], struck = strike[at];
            const auto& tint = effect[at];
            const auto index = [&](std::size_t i) { return i - line.first; };
            auto end = first + 1;
            const int step = line.levels[index(first)] & 1 ? -1 : 1;
            while (end < line.last && end != line.kept && r->clusters[end].part == k.part && r->clusters[end].hyphen == k.hyphen) {
                const auto next = Word(r->clusters[end].start);
                if (underline[next] != lined || strike[next] != struck || address_of(effect[next]) != address_of(tint)) break;
                if (std::ptrdiff_t(line.order[index(end)]) != std::ptrdiff_t(line.order[index(end - 1)]) + step) break;
                ++end;
            }
            float left = std::numeric_limits<float>::max(), right = std::numeric_limits<float>::lowest();
            for (auto i = first; i < end; ++i) {
                left = std::min(left, line.x[index(i)]);
                right = std::max(right, line.x[index(i)] + line.widths[index(i)]);
            }
            left += origin.x;
            right += origin.x;
            if (p.kind == Part::object) {
                objects.push_back({p.item->get(), p.item, left, baseline - p.metrics.baseline, p.rtl(), tint});
                first = end;
                continue;
            }
            if (p.kind == Part::newline || (p.kind == Part::hyphen && !k.glyph_end)) { first = end; continue; }
            const auto g0 = k.glyph, g1 = r->clusters[end - 1].glyph_end;
            const auto count = g1 > g0 ? g1 - g0 : 0;
            std::vector<Short> glyphs(p.glyphs.begin() + std::ptrdiff_t(count ? g0 : 0), p.glyphs.begin() + std::ptrdiff_t(count ? g1 : 0));
            std::vector<float> advances(p.advances.begin() + std::ptrdiff_t(count ? g0 : 0), p.advances.begin() + std::ptrdiff_t(count ? g1 : 0));
            std::vector<Offset> offsets(p.offsets.begin() + std::ptrdiff_t(count ? g0 : 0), p.offsets.begin() + std::ptrdiff_t(count ? g1 : 0));
            for (auto i = first; i < end; ++i) { // justification
                const auto& cluster = r->clusters[i];
                if (cluster.glyph_end > cluster.glyph && line.widths[index(i)] != cluster.width)
                    advances[cluster.glyph_end - 1 - g0] += line.widths[index(i)] - cluster.width;
            }
            const float x = p.rtl() ? right : left;
            const auto start = k.start, length = r->clusters[end - 1].start + r->clusters[end - 1].length - start;
            if (own) own->run(c, run_glyphs(p.face->design, p.face->simulations(), p.em, false, p.rtl(), glyphs, advances, offsets, {x, baseline}),
                              address_of(tint));
            else {
                std::vector<Short> clusters(length);
                for (std::size_t i = 0; i < length; ++i)
                    clusters[i] = p.clusters.empty() ? Short(i) : Short(p.clusters[start - p.start + i] - g0);
                const auto align = [](std::size_t v) { return (v + 7) & ~std::size_t(7); };
                const auto at_offsets = align(sizeof(RunHeader)), at_advances = at_offsets + 8 * count,
                           at_glyphs = align(at_advances + 4 * count), at_clusters = align(at_glyphs + 2 * count),
                           at_text = align(at_clusters + 2 * length);
                Block block(host, at_text + sizeof(Description));
                const Name16 name(host, p.locale);
                store(c, block + at_offsets, offsets);
                store(c, block + at_advances, advances);
                store(c, block + at_glyphs, glyphs);
                store(c, block + at_clusters, clusters);
                block.write(0, RunHeader{p.face->address, p.em, Word(count), block + at_glyphs, block + at_advances,
                                         block + at_offsets, 0, p.level});
                block.write(at_text, Description{name.block, *r->text + 2 * start, Word(length), 0, block + at_clusters, Word(start), 0});
                call(6, x, baseline, {measuring, block, block + at_text, address_of(tint)});
            }
            const auto& d = *p.face->design;
            const float scale = p.em / float(d.units);
            const auto add = [&](bool cross) {
                Rule rule{left, right, baseline, float(cross ? d.metrics.strike_size : d.metrics.underline_size) * scale,
                          -float(cross ? d.metrics.strike : d.metrics.underline) * scale, float(d.metrics.cap) * scale, p.locale, tint, cross};
                for (auto& o : rules) // neighbours share one line
                    if (o.strike == cross && o.y == rule.y && o.locale == rule.locale && address_of(o.effect) == address_of(tint) &&
                        (std::fabs(o.right - left) < .01f || std::fabs(o.left - right) < .01f)) {
                        o.left = std::min(o.left, left);
                        o.right = std::max(o.right, right);
                        o.thickness = std::max(o.thickness, rule.thickness);
                        o.offset = cross ? std::min(o.offset, rule.offset) : std::max(o.offset, rule.offset);
                        o.height = std::max(o.height, rule.height);
                        return;
                    }
                rules.push_back(std::move(rule));
            };
            if (lined && right > left) add(false);
            if (struck && right > left) add(true);
            first = end;
        }
        if (line.sign) objects.push_back({settings.sign->get(), settings.sign, origin.x + line.sign_left, baseline, false, {}});
    }
    const auto reading = settings.reading, flow = settings.flow;
    for (const auto& o : objects) {
        if (own) check(Com::invoke_fp(c, o.item, 3, {context, target, bits(o.x), bits(o.y), 0, o.rtl, address_of(o.effect)}, 1 << 3));
        else call(9, o.x, o.y, {o.item, 0, o.rtl, address_of(o.effect)});
    }
    for (const bool cross : {false, true})
        for (const auto& rule : rules) {
            if (rule.strike != cross) continue;
            if (own) {
                own->bar(c, {rule.left, rule.y + rule.offset, rule.right, rule.y + rule.offset + rule.thickness}, address_of(rule.effect));
                continue;
            }
            const Name16 name(host, rule.locale);
            Block block(host, 40);
            const auto width = rule.right - rule.left;
            if (cross) block.write(0, Strikethrough{width, rule.thickness, rule.offset, reading, flow, 0, name.block, measuring, 0});
            else block.write(0, Underline{width, rule.thickness, rule.offset, rule.height, reading, flow, name.block, measuring, 0});
            call(cross ? 8 : 7, rule.left, rule.y, {block, address_of(rule.effect)});
        }
    return ok;
}

// ------------------------------------------------------------- hit testing

Word TextLayout::hit_point(Call& c) { // (x, y, trailing, inside, metrics)
    const auto r = result(c);
    const auto x = real(c, 1), y = real(c, 2);
    std::size_t row = 0;
    while (row + 1 < r->lines.size() && y >= r->lines[row].top + r->lines[row].height) ++row;
    const auto& line = r->lines[row];
    HitMetrics out{Word(line.start), 0, line.left, line.top, 0, line.height, Word(settings.reading == 1), 1, 0};
    bool trailing = false, inside = y >= line.top && y < line.top + line.height;
    const auto count = line.last - line.first;
    // The nearest cluster; a line end only when the line has nothing else.
    std::optional<std::size_t> best;
    float distance = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto at = line.first + i;
        if ((at >= line.kept && at < line.tail) || (r->clusters[at].newline && at != line.first)) continue;
        if (line.widths[i] <= 0 && count > 1) continue;
        const auto left = line.x[i], right = left + line.widths[i];
        const auto away = x < left ? left - x : x >= right ? x - right : 0;
        if (!best || away < distance) { best = i; distance = away; }
    }
    if (best) {
        const auto& k = r->clusters[line.first + *best];
        const auto left = line.x[*best], width = line.widths[*best];
        const bool rtl = line.levels[*best] & 1;
        inside &= x >= left && x < left + width;
        trailing = width > 0 && (rtl ? x < left + width / 2 : x >= left + width / 2);
        out = {Word(k.start), Word(k.length), left, line.top, width, line.height, line.levels[*best],
               Word(r->parts[k.part].kind != Part::object), 0};
    } else inside = false;
    put(c, 3, Word(trailing));
    put(c, 4, Word(inside));
    put(c, 5, out);
    return ok;
}

namespace {
struct Caret { float x; HitMetrics metrics; };
}

static Caret caret(const TextLayout& layout, const TextLayout::Result& r, std::size_t position, bool trailing) {
    const auto n = layout.text.size();
    position = std::min(position, n);
    if (position < n) {
        for (const auto& line : r.lines) {
            if (position >= line.start + line.length) continue;
            auto i = line.first;
            while (i + 1 < line.last && r.clusters[i + 1].start <= position) ++i;
            const auto& k = r.clusters[i];
            const auto index = i - line.first;
            const auto left = line.x[index], width = line.widths[index];
            const bool rtl = line.levels[index] & 1;
            // Inside a ligature the caret moves in equal steps.
            float part = trailing ? 1 : 0;
            if (k.length > 1 && r.parts[k.part].kind == TextLayout::Part::text) {
                const auto letters = unicode::graphemes(std::u16string_view(layout.text).substr(k.start, k.length));
                const auto before = std::count(letters.begin(), letters.begin() + std::ptrdiff_t(position - k.start) + 1, true);
                const auto total = std::max<std::ptrdiff_t>(1, std::ranges::count(letters, true));
                part = float(before - 1 + (trailing ? 1 : 0)) / float(total);
            }
            const auto x = rtl ? left + width * (1 - part) : left + width * part;
            return {x, {Word(k.start), Word(k.length), left, line.top, width, line.height, line.levels[index],
                        Word(r.parts[k.part].kind != TextLayout::Part::object), Word(i >= line.kept && i < line.tail)}};
        }
    }
    // After the last character.
    const auto& line = r.lines.back();
    const Byte base = layout.settings.reading == 1;
    auto x = base ? line.left + line.width : line.left;
    if (line.last > line.first) {
        const auto index = line.last - line.first - 1;
        x = line.levels[index] & 1 ? line.x[index] : line.x[index] + line.widths[index];
    }
    return {x, {Word(n), 0, x, line.top, 0, line.height, base, 1, 0}};
}

Word TextLayout::hit_position(Call& c) { // (position, trailing, x, y, metrics)
    const auto r = result(c);
    const auto found = caret(*this, *r, word(c, 1), word(c, 2) != 0);
    put(c, 3, found.x);
    put(c, 4, found.metrics.top);
    put(c, 5, found.metrics);
    return ok;
}

Word TextLayout::hit_range(Call& c) { // (position, length, x, y, metrics, capacity, count)
    const auto r = result(c);
    const auto n = text.size();
    const auto start = std::min<std::size_t>(word(c, 1), n), end = std::min<std::size_t>(std::size_t(word(c, 1)) + word(c, 2), n);
    const auto x = real(c, 3), y = real(c, 4);
    std::vector<HitMetrics> out;
    for (const auto& line : r->lines) {
        if (start >= end || line.start + line.length <= start || line.start >= end) continue;
        std::vector<std::pair<std::size_t, std::size_t>> shown; // visual position, cluster
        for (auto i = line.first; i < line.last; ++i) {
            const auto& k = r->clusters[i];
            if (k.start + k.length <= start || k.start >= end || line.order[i - line.first] == std::size_t(-1)) continue;
            shown.push_back({line.order[i - line.first], i});
        }
        std::ranges::sort(shown);
        for (std::size_t v = 0; v < shown.size(); ++v) {
            const auto i = shown[v].second, index = i - line.first;
            const auto& k = r->clusters[i];
            const HitMetrics one{Word(k.start), Word(k.length), line.x[index] + x, line.top + y, line.widths[index], line.height,
                                 line.levels[index], Word(r->parts[k.part].kind != Part::object), Word(line.trimmed)};
            if (v && shown[v - 1].first + 1 == shown[v].first && out.back().level == one.level && out.back().text == one.text) {
                auto& last = out.back();
                last.position = std::min(last.position, one.position);
                last.length += one.length;
                last.width += one.width;
            } else out.push_back(one);
        }
    }
    if (out.empty()) {
        auto one = caret(*this, *r, start, false).metrics;
        one.length = 0;
        one.width = 0;
        one.text = start < n || r->clusters.empty() || r->parts[r->clusters.back().part].kind != Part::object;
        one.left += x;
        one.top += y;
        out.push_back(one);
    }
    return fill(c, 5, word(c, 6), 7, out);
}

Overhang TextLayout::overhang(Call& c) {
    const auto r = result(c);
    float left = std::numeric_limits<float>::max(), top = left, right = std::numeric_limits<float>::lowest(), bottom = right;
    const auto cover = [&](float l, float t, float rr, float b) {
        left = std::min(left, l);
        top = std::min(top, t);
        right = std::max(right, rr);
        bottom = std::max(bottom, b);
    };
    for (const auto& line : r->lines) {
        const auto baseline = line.top + line.baseline;
        for (auto i = line.first; i < line.last; ++i) {
            if (i >= line.kept && i < line.tail) continue;
            const auto& k = r->clusters[i];
            const auto& p = r->parts[k.part];
            const auto x = line.x[i - line.first];
            if (p.kind == Part::object) {
                Block block(host, 16);
                Overhang o;
                p.item->call(c, 5, {block}); // whatever it returns
                o = block.read<Overhang>();
                const auto above = baseline - p.metrics.baseline;
                cover(x - o.left, above - o.top, x + p.metrics.width + o.right, above + p.metrics.height + o.bottom);
                continue;
            }
            float pen = p.rtl() ? x + k.width : x;
            const auto& d = *p.face->design;
            const float scale = p.em / float(d.units);
            for (auto g = k.glyph; g < k.glyph_end; ++g) {
                const auto m = d.glyph_metrics(p.glyphs[g], p.face->simulations());
                if (p.rtl()) pen -= p.advances[g];
                const auto l = pen + (p.rtl() ? -p.offsets[g].advance : p.offsets[g].advance) + float(m.left) * scale;
                const auto w = float(int(m.advance) - m.left - m.right) * scale;
                const auto t = baseline - p.offsets[g].ascender + float(m.top - m.origin) * scale;
                const auto h = float(int(m.height) - m.top - m.bottom) * scale;
                if (w > 0 && h > 0) cover(l, t, l + w, t + h);
                if (!p.rtl()) pen += p.advances[g];
            }
        }
    }
    if (left > right) return {0, 0, -max_width, -max_height};
    return {-left, -top, right - max_width, bottom - max_height};
}

// ----------------------------------------------------------- trimming sign

namespace {

class EllipsisSign final : public Object {
public:
    Ptr<TextLayout> layout; // of the one character
    EllipsisSign(Host& h, Ptr<TextLayout> l) : Object(h, inline_class), layout(std::move(l)) {}
    Va method(Call& c, unsigned, unsigned slot) override {
        const auto r = layout->result(c);
        switch (slot) {
        case 3: // Draw(context, renderer, x, y, sideways, rtl, effect): the origin is on the baseline
            return layout->draw(c, c.arg(1), c.arg(2), {real(c, 3), real(c, 4) - r->lines[0].baseline});
        case 4: put(c, 1, InlineMetrics{r->width, 0, 0, 0}); return ok;
        case 5: put(c, 1, Overhang{}); return ok;
        case 6: put(c, 1, Word{}); put(c, 2, Word{}); return ok;
        default: return unsupported;
        }
    }
};

} // namespace

Ptr<Object> make_ellipsis(Host& h, Call&, Factory& f, Va format) {
    const auto* settings = settings_of(h, format);
    if (!settings) throw Failure{invalid};
    if ((settings->flow < 2) == (settings->reading >= 2)) throw Failure{flow_conflict};
    auto own = *settings;
    own.text_alignment = own.paragraph_alignment = 0;
    own.wrapping = 1;
    own.reading = 0;
    own.trimming = {};
    own.sign.reset();
    return h.make<EllipsisSign>(h.make<TextLayout>(f, u"\u2026", own, 0.0f, 0.0f, TextLayout::Gdi{}));
}

} // namespace transmute::win64::dwrite
