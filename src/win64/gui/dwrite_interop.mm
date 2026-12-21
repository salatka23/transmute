#include "win64/gui/dwrite_interop.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/glyphs.hpp"
#include "win64/runtime/vm.hpp"

#import <CoreText/CoreText.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace transmute::win64::dwrite {
namespace {

using Word = std::uint32_t;
using Short = std::uint16_t;
using Name = std::string_view;
constexpr Word ok = 0, invalid = 0x80070057u, bad_pointer = 0x80004003u, no_interface = 0x80004002u;
constexpr Word unsupported = 0x80004001u, no_memory = 0x8007000eu, insufficient = 0x8007007au;
constexpr Word no_font = 0x88985002u;       // DWRITE_E_NOFONT
constexpr Word failure = 0x80004005u;
struct Failure { Word code; };

struct Guid {
    Word first;
    Short second, third;
    std::array<std::uint8_t, 8> tail;
    bool operator==(const Guid&) const = default;
};
constexpr Guid unknown{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};

enum Kind : unsigned { InteropKind, FontKind, FaceKind, FamilyKind, CollectionKind, StringsKind, TargetKind, ParamsKind };
constexpr Name tags[]{"DWrite.Interop.", "DWrite.Font.", "DWrite.Face.", "DWrite.Family.", "DWrite.Collection.",
                      "DWrite.Strings.", "DWrite.Target.", "DWrite.Params."};
constexpr unsigned slots[]{8, 14, 18, 9, 7, 9, 11, 8};
// The interface identifiers each kind answers besides IUnknown.
constexpr Guid gdi_interop_id{0x1edd9491, 0x9853, 0x4299, {0x89, 0x8f, 0x64, 0x32, 0x98, 0x3b, 0x6f, 0x3a}};
constexpr Guid font_id{0xacd16696, 0x8c14, 0x4f5d, {0x87, 0x7e, 0xfe, 0x3f, 0xc1, 0xd3, 0x27, 0x37}};
constexpr Guid face_id{0x5f49804d, 0x7024, 0x4d43, {0xbf, 0xa9, 0xd2, 0x59, 0x84, 0xf5, 0x38, 0x49}};
constexpr Guid family_id{0xda20d8ef, 0x812a, 0x4c43, {0x98, 0x02, 0x62, 0xec, 0x4a, 0xbd, 0x7a, 0xdd}};
constexpr Guid list_id{0x1a0d8438, 0x1d97, 0x4ec1, {0xae, 0xf9, 0xa2, 0xfb, 0x86, 0xed, 0x6a, 0xcb}};
constexpr Guid collection_id{0xa84cee02, 0x3eea, 0x4eee, {0xa8, 0x27, 0x87, 0xc1, 0xa0, 0x2a, 0x0f, 0xcc}};
constexpr Guid strings_id{0x08256209, 0x099a, 0x4b34, {0xb8, 0x6d, 0xc2, 0x2b, 0x11, 0x0e, 0x77, 0x71}};
constexpr Guid target_id{0x5e5a32a3, 0x8dff, 0x4773, {0x9f, 0xf6, 0x06, 0x96, 0xea, 0xb7, 0x72, 0x67}};
constexpr Guid params_id{0x2f0da53a, 0x2add, 0x47cd, {0x82, 0xee, 0xd9, 0xec, 0x34, 0x68, 0x8e, 0x75}};

bool answers(Kind kind, const Guid& id) {
    if (id == unknown) return true;
    switch (kind) {
    case InteropKind: return id == gdi_interop_id;
    case FontKind: return id == font_id;
    case FaceKind: return id == face_id;
    case FamilyKind: return id == family_id || id == list_id;
    case CollectionKind: return id == collection_id;
    case StringsKind: return id == strings_id;
    case TargetKind: return id == target_id;
    case ParamsKind: return id == params_id;
    }
    return false;
}

// One face: a family name plus the properties GDI matches on.
struct Key {
    std::u16string family, face{u"Regular"};
    Word weight{400}, style{}, stretch{5};
    bool mono{};
};

struct FamilyInfo {
    std::u16string name;
    std::vector<Key> fonts;
};

char16_t fold(char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; }
bool same_name(std::u16string_view a, std::u16string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char16_t x, char16_t y) {
        return fold(x) == fold(y);
    });
}

offscreen::Style style_of(const Key& key, double pixels) {
    offscreen::Style s;
    s.height = -std::max(1, int(std::lround(pixels)));
    s.weight = int(key.weight);
    s.italic = key.style != 0;
    s.mono = key.mono;
    return s;
}

// DWRITE_FONT_METRICS and DWRITE_GLYPH_METRICS.
struct FontMetrics {
    Short units, ascent, descent;
    std::int16_t gap;
    Short cap, x_height;
    std::int16_t underline_position;
    Short underline_thickness;
    std::int16_t strike_position;
    Short strike_thickness;
};
struct GlyphMetrics {
    std::int32_t left;
    Word advance;
    std::int32_t right, top;
    Word advance_height;
    std::int32_t bottom, origin_y;
};
static_assert(sizeof(FontMetrics) == 20 && sizeof(GlyphMetrics) == 28);

struct Design {
    FontMetrics metrics{};
    unsigned glyphs{};
};

struct Object {
    Kind kind{};
    Word refs{1};
    Key key;
    std::vector<Key> list;                    // a family or matching-font list
    std::u16string list_name;
    std::vector<std::pair<std::u16string, std::u16string>> strings; // locale, text
    // Bitmap render target.
    Va dc{}, bitmap{}, previous{}, bits{};
    int width{}, height{};
    float pixels_per_dip{1};
    std::array<float, 6> transform{1, 0, 0, 1, 0, 0};
    // Rendering parameters.
    float gamma{2.2f}, contrast{0.5f}, cleartype{};
    Word geometry{}, mode{};
};

template<class T> void put(Call& c, unsigned i, const T& value) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), value);
}

float number(Call& c, unsigned i) {
    const auto value = c.fp<float>(i);
    if (!std::isfinite(value)) throw Failure{invalid};
    return value;
}

std::u16string text_of(std::span<const char16_t> chars) {
    return {chars.begin(), std::find(chars.begin(), chars.end(), u'\0')};
}

} // namespace

struct Interop::Impl {
    using Byte = std::uint8_t;
    Memory& memory;
    VirtualMemory& vm;
    RegisterService service;
    GdiCall gdi;
    std::map<Va, Object> objects;
    std::array<Va, std::size(tags)> tables{};
    std::vector<FamilyInfo> families;
    bool enumerated{};
    std::map<std::tuple<Word, bool, bool>, Design> designs;

    Impl(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}
    ~Impl() {
        for (auto& [address, object] : objects) {
            release_target(object);
            vm.release(address);
        }
        for (auto table : tables) if (table) vm.release(table);
    }

    // ------------------------------------------------------------- objects

    Va allocate(std::size_t bytes) {
        const auto address = vm.allocate(bytes, true);
        if (!address) throw Failure{no_memory};
        return address;
    }

    Va table(Kind kind) {
        if (tables[kind]) return tables[kind];
        if (!service) throw Failure{unsupported};
        std::vector<Va> methods;
        for (unsigned i = 0; i < slots[kind]; ++i) methods.push_back(service(std::string(tags[kind]) + std::to_string(i)));
        const auto bytes = methods.size() * sizeof(Va);
        const auto address = allocate(bytes);
        memory.write(address, methods.data(), bytes);
        return tables[kind] = address;
    }

    Va create(Object object) {
        const auto methods = table(object.kind);
        const auto address = allocate(sizeof(Va));
        memory.write(address, methods);
        objects.emplace(address, std::move(object));
        return address;
    }

    Object& get(Va address, std::optional<Kind> kind = {}) {
        auto it = objects.find(address);
        if (it == objects.end() || (kind && it->second.kind != *kind)) throw Failure{invalid};
        return it->second;
    }

    void release_target(Object& o) {
        if (o.kind != TargetKind || !gdi) return;
        if (o.dc && o.previous) call("SelectObject", {o.dc, o.previous});
        if (o.bitmap) call("DeleteObject", {o.bitmap});
        if (o.dc) call("DeleteDC", {o.dc});
        o.dc = o.bitmap = o.previous = o.bits = 0;
    }

    Va call(Name name, std::initializer_list<Va> args) {
        if (!gdi) throw Failure{unsupported};
        const std::vector<Va> list(args);
        return gdi(name, list);
    }

    // --------------------------------------------------------------- fonts

    const std::vector<FamilyInfo>& system() {
        if (enumerated) return families;
        enumerated = true;
        offscreen::font_families(u"", 1, [&](const offscreen::Family& face) {
            auto found = std::ranges::find_if(families, [&](const FamilyInfo& f) { return f.name == face.name; });
            if (found == families.end()) {
                families.push_back({face.name, {}});
                found = families.end() - 1;
            }
            Key key;
            key.family = face.name;
            key.face = face.style.empty() ? u"Regular" : face.style;
            key.weight = face.bold ? 700 : 400;
            key.style = face.italic ? 2 : 0;
            key.mono = face.mono;
            const bool duplicate = std::ranges::any_of(found->fonts, [&](const Key& k) {
                return k.weight == key.weight && k.style == key.style;
            });
            if (!duplicate) found->fonts.push_back(std::move(key));
            return true;
        });
        std::erase_if(families, [](const FamilyInfo& f) { return f.fonts.empty(); });
        return families;
    }

    const FamilyInfo* family(std::u16string_view name) {
        for (const auto& f : system()) if (same_name(f.name, name)) return &f;
        return nullptr;
    }

    static int distance(const Key& k, Word weight, Word stretch, Word style) {
        return std::abs(int(k.weight) - int(weight)) + (k.style == style ? 0 : (k.style && style ? 100 : 1000)) +
               std::abs(int(k.stretch) - int(stretch)) * 50;
    }

    // The face of `family` nearest to the requested properties. GDI
    // synthesizes bold and italic, so the result keeps the request.
    Key match(const FamilyInfo& info, Word weight, Word stretch, Word style) {
        const auto best = std::ranges::min_element(info.fonts, {}, [&](const Key& k) {
            return distance(k, weight, stretch, style);
        });
        return *best;
    }

    const Design& design(const Key& key) {
        auto& entry = designs[{key.weight, key.style != 0, key.mono}];
        if (entry.metrics.units) return entry;
        const auto probe = offscreen::font_facts(style_of(key, 64));
        const unsigned units = std::clamp(probe.units ? probe.units : 2048u, 16u, 16384u);
        const auto f = offscreen::font_facts(style_of(key, units));
        auto u = [](double v) { return Short(std::clamp(std::lround(std::abs(v)), 0L, 65535L)); };
        auto s = [](double v) { return std::int16_t(std::clamp(std::lround(v), -32768L, 32767L)); };
        entry.metrics = {Short(units), u(f.ascent), u(f.descent), s(f.leading), u(f.cap_height), u(f.x_height),
                         s(f.underline_position), u(f.underline_thickness), s(f.strikeout_position),
                         u(f.strikeout_size)};
        if (!entry.metrics.ascent) entry.metrics.ascent = Short(units * 4 / 5);
        if (!entry.metrics.descent) entry.metrics.descent = Short(units / 5);
        if (!entry.metrics.underline_thickness) entry.metrics.underline_thickness = Short(std::max(1u, units / 20));
        if (!entry.metrics.strike_thickness) entry.metrics.strike_thickness = entry.metrics.underline_thickness;
        if (auto font = (CTFontRef)offscreen::copy_font(style_of(key, 16))) {
            entry.glyphs = unsigned(CTFontGetGlyphCount(font));
            CFRelease(font);
        }
        return entry;
    }

    std::vector<Short> indices(const Key& key, std::span<const char32_t> codes) {
        std::vector<Short> out;
        if (codes.empty()) return out;
        for (const auto& box : offscreen::glyph_boxes(style_of(key, 32), codes, false))
            out.push_back(Short(std::min(box.glyph, 0xffffu)));
        return out;
    }

    std::vector<GlyphMetrics> glyph_metrics(const Key& key, std::span<const char32_t> glyphs) {
        const auto& d = design(key);
        const auto units = d.metrics.units;
        std::vector<GlyphMetrics> out;
        if (glyphs.empty()) return out;
        const Word height = Word(d.metrics.ascent) + d.metrics.descent;
        for (const auto& b : offscreen::glyph_boxes(style_of(key, units), glyphs, true)) {
            GlyphMetrics m{};
            m.advance = Word(std::max(0L, std::lround(b.advance)));
            m.left = std::int32_t(std::lround(b.left));
            m.right = std::int32_t(std::lround(b.advance - (b.left + b.width)));
            m.origin_y = d.metrics.ascent;
            m.advance_height = height;
            m.top = std::int32_t(std::lround(d.metrics.ascent - (b.bottom + b.height)));
            m.bottom = std::int32_t(std::lround(d.metrics.descent + b.bottom));
            out.push_back(m);
        }
        return out;
    }

    // ----------------------------------------------------------- LOGFONT

    struct LogFont {
        std::int32_t height, width, escapement, orientation, weight;
        std::uint8_t italic, underline, strike, charset, out_precision, clip_precision, quality, pitch;
        char16_t face[32];
    };
    static_assert(sizeof(LogFont) == 92);

    std::optional<Key> from_logfont(const LogFont& lf, bool strict) {
        const auto name = text_of(lf.face);
        const auto* info = name.empty() ? nullptr : family(name);
        const Word weight = lf.weight > 0 ? Word(std::min(lf.weight, 999)) : 400;
        const Word style = lf.italic ? 2 : 0;
        if (!info) {
            if (strict) return {};
            Key key;
            key.family = name.empty() ? u"Arial" : name;
            key.weight = weight;
            key.style = style;
            key.mono = (lf.pitch & 3) == 1 || (lf.pitch & 0xf0) == 0x30;
            return key;
        }
        auto key = match(*info, weight, 5, style);
        key.weight = weight;
        key.style = style;
        return key;
    }

    LogFont to_logfont(const Key& key) {
        LogFont lf{};
        lf.weight = std::int32_t(key.weight);
        lf.italic = key.style ? 1 : 0;
        lf.charset = 1;                       // DEFAULT_CHARSET
        lf.out_precision = 7;                 // OUT_TT_ONLY_PRECIS
        lf.pitch = key.mono ? 1 : 2;
        std::copy_n(key.family.begin(), std::min<std::size_t>(31, key.family.size()), lf.face);
        return lf;
    }

    Va font_object(const Key& key) {
        Object o;
        o.kind = FontKind;
        o.key = key;
        return create(std::move(o));
    }

    Va face_object(const Key& key) {
        Object o;
        o.kind = FaceKind;
        o.key = key;
        return create(std::move(o));
    }

    Va family_object(const std::u16string& name, std::vector<Key> fonts) {
        Object o;
        o.kind = FamilyKind;
        o.list_name = name;
        o.list = std::move(fonts);
        return create(std::move(o));
    }

    Va strings_object(std::vector<std::pair<std::u16string, std::u16string>> strings) {
        Object o;
        o.kind = StringsKind;
        o.strings = std::move(strings);
        return create(std::move(o));
    }

    // -------------------------------------------------------- the methods

    Word interop_method(Call& c, Word slot) {
        switch (slot) {
        case 3: { // CreateFontFromLOGFONT
            put(c, 2, Va{});
            if (!c.arg(1)) return invalid;
            const auto key = from_logfont(memory.read<LogFont>(c.arg(1)), true);
            if (!key) return no_font;
            put(c, 2, font_object(*key));
            return ok;
        }
        case 4: { // ConvertFontToLOGFONT
            if (!c.arg(2)) return invalid;
            const auto& font = get(c.arg(1), FontKind);
            memory.write(c.arg(2), to_logfont(font.key));
            if (c.arg(3)) memory.write(c.arg(3), Word(1));
            return ok;
        }
        case 5: { // ConvertFontFaceToLOGFONT
            if (!c.arg(2)) return invalid;
            memory.write(c.arg(2), to_logfont(get(c.arg(1), FaceKind).key));
            return ok;
        }
        case 6: { // CreateFontFaceFromHdc
            put(c, 2, Va{});
            const auto font = call("GetCurrentObject", {c.arg(1), 6});
            if (!font) return invalid;
            const auto buffer = allocate(sizeof(LogFont));
            const auto copied = call("GetObjectW", {font, sizeof(LogFont), buffer});
            const auto lf = memory.read<LogFont>(buffer);
            vm.release(buffer);
            if (copied != sizeof(LogFont)) return invalid;
            put(c, 2, face_object(*from_logfont(lf, false)));
            return ok;
        }
        case 7: { // CreateBitmapRenderTarget
            put(c, 4, Va{});
            Object o;
            o.kind = TargetKind;
            o.dc = call("CreateCompatibleDC", {c.arg(1)});
            if (!o.dc) return failure;
            try {
                resize(o, int(Word(c.arg(2))), int(Word(c.arg(3))));
            } catch (...) {
                release_target(o);
                throw;
            }
            put(c, 4, create(std::move(o)));
            return ok;
        }
        default: return unsupported;
        }
    }

    void resize(Object& o, int width, int height) {
        if (width < 0 || height < 0 || width > 16384 || height > 16384) throw Failure{invalid};
        // A zero size still selects a 1x1 bitmap, as a memory DC always has one.
        const int w = std::max(1, width), h = std::max(1, height);
        const auto info = allocate(64);
        const std::int32_t header[10]{40, w, -h, 1 | (32 << 16), 0, 0, 0, 0, 0, 0};
        memory.write(info, header);
        const auto bitmap = call("CreateDIBSection", {o.dc, info, 0, info + 48, 0, 0});
        const auto bits = memory.read<Va>(info + 48);
        vm.release(info);
        if (!bitmap || !bits) throw Failure{no_memory};
        const auto previous = call("SelectObject", {o.dc, bitmap});
        if (!o.previous) o.previous = previous;
        if (o.bitmap) call("DeleteObject", {o.bitmap});
        o.bitmap = bitmap;
        o.bits = bits;
        o.width = width;
        o.height = height;
    }

    Word font_method(Call& c, Object& o, Word slot) {
        const auto& key = o.key;
        switch (slot) {
        case 3: { // GetFontFamily
            put(c, 1, Va{});
            const auto* info = family(key.family);
            put(c, 1, family_object(key.family, info ? info->fonts : std::vector<Key>{key}));
            return ok;
        }
        case 4: return key.weight;
        case 5: return key.stretch;
        case 6: return key.style;
        case 7: return 0; // IsSymbolFont
        case 8: put(c, 1, strings_object({{u"en-us", key.face}})); return ok;
        case 9: // GetInformationalStrings: none are provided
            put(c, 2, Va{});
            put(c, 3, Word(0));
            return ok;
        case 10: return 0; // GetSimulations
        case 11: put(c, 1, design(key).metrics); return ok;
        case 12: { // HasCharacter
            const char32_t code = char32_t(Word(c.arg(1)));
            put(c, 2, Word(indices(key, std::span(&code, 1)).at(0) != 0));
            return ok;
        }
        case 13: put(c, 1, Va{}); put(c, 1, face_object(key)); return ok;
        default: return unsupported;
        }
    }

    Word face_method(Call& c, Object& o, Word slot) {
        const auto& key = o.key;
        switch (slot) {
        case 3: return 1; // DWRITE_FONT_FACE_TYPE_TRUETYPE
        case 4: // GetFiles: the host files stay on the host
            put(c, 1, Word(0));
            return ok;
        case 5: return 0; // GetIndex
        case 6: return 0; // GetSimulations
        case 7: return 0; // IsSymbolFont
        case 8: put(c, 1, design(key).metrics); return ok;
        case 9: return std::min(design(key).glyphs, 0xffffu);
        case 10: case 17: { // GetDesignGlyphMetrics, GetGdiCompatibleGlyphMetrics
            const unsigned base = slot == 10 ? 1 : 5;
            const auto count = Word(c.arg(base + 1));
            if (count > (1u << 20)) return invalid;
            if (!count) return ok;
            if (!c.arg(base) || !c.arg(base + 2)) return bad_pointer;
            std::vector<Short> glyphs(count);
            memory.read(c.arg(base), glyphs.data(), count * 2);
            std::vector<char32_t> wide(glyphs.begin(), glyphs.end());
            const auto metrics = glyph_metrics(key, wide);
            memory.write(c.arg(base + 2), metrics.data(), metrics.size() * sizeof(GlyphMetrics));
            return ok;
        }
        case 11: { // GetGlyphIndices
            const auto count = Word(c.arg(2));
            if (count > (1u << 20)) return invalid;
            if (!count) return ok;
            if (!c.arg(1) || !c.arg(3)) return bad_pointer;
            std::vector<Word> codes(count);
            memory.read(c.arg(1), codes.data(), count * 4);
            std::vector<char32_t> wide(codes.begin(), codes.end());
            const auto out = indices(key, wide);
            memory.write(c.arg(3), out.data(), out.size() * 2);
            return ok;
        }
        case 12: // TryGetFontTable: table payloads are not exposed
            if (c.arg(2)) memory.write(c.arg(2), Va{});
            if (c.arg(3)) memory.write(c.arg(3), Word(0));
            if (c.arg(4)) memory.write(c.arg(4), Va{});
            put(c, 5, Word(0));
            return ok;
        case 13: return 0; // ReleaseFontTable
        case 14: return unsupported; // GetGlyphRunOutline
        case 15: put(c, 5, Word(4)); return ok; // GetRecommendedRenderingMode: NATURAL
        case 16: put(c, 4, design(key).metrics); return ok; // GetGdiCompatibleMetrics
        default: return unsupported;
        }
    }

    Word family_method(Call& c, Object& o, Word slot) {
        switch (slot) {
        case 3: put(c, 1, Va{}); return system_collection_object(c, 1);
        case 4: return Word(o.list.size());
        case 5: {
            put(c, 2, Va{});
            const auto index = Word(c.arg(1));
            if (index >= o.list.size()) return invalid;
            put(c, 2, font_object(o.list[index]));
            return ok;
        }
        case 6: put(c, 1, strings_object({{u"en-us", o.list_name}})); return ok;
        case 7: { // GetFirstMatchingFont
            put(c, 4, Va{});
            if (o.list.empty()) return no_font;
            FamilyInfo info{o.list_name, o.list};
            put(c, 4, font_object(match(info, Word(c.arg(1)), Word(c.arg(2)), Word(c.arg(3)))));
            return ok;
        }
        case 8: { // GetMatchingFonts, nearest first
            put(c, 4, Va{});
            auto fonts = o.list;
            const Word weight = Word(c.arg(1)), stretch = Word(c.arg(2)), style = Word(c.arg(3));
            std::ranges::stable_sort(fonts, {}, [&](const Key& k) { return distance(k, weight, stretch, style); });
            put(c, 4, family_object(o.list_name, std::move(fonts)));
            return ok;
        }
        default: return unsupported;
        }
    }

    Word system_collection_object(Call& c, unsigned out) {
        Object o;
        o.kind = CollectionKind;
        put(c, out, create(std::move(o)));
        return ok;
    }

    Word collection_method(Call& c, Word slot) {
        const auto& all = system();
        switch (slot) {
        case 3: return Word(all.size());
        case 4: {
            put(c, 2, Va{});
            const auto index = Word(c.arg(1));
            if (index >= all.size()) return invalid;
            put(c, 2, family_object(all[index].name, all[index].fonts));
            return ok;
        }
        case 5: { // FindFamilyName
            if (!c.arg(1)) return bad_pointer;
            const auto name = c.wide(c.arg(1), 256);
            Word index = 0xffffffffu;
            for (std::size_t i = 0; i < all.size(); ++i)
                if (same_name(all[i].name, name)) { index = Word(i); break; }
            put(c, 2, index);
            put(c, 3, Word(index != 0xffffffffu));
            return ok;
        }
        case 6: { // GetFontFromFontFace
            put(c, 2, Va{});
            put(c, 2, font_object(get(c.arg(1), FaceKind).key));
            return ok;
        }
        default: return unsupported;
        }
    }

    Word strings_method(Call& c, Object& o, Word slot) {
        auto index = [&]() -> const std::pair<std::u16string, std::u16string>& {
            const auto i = Word(c.arg(1));
            if (i >= o.strings.size()) throw Failure{invalid};
            return o.strings[i];
        };
        auto copy = [&](const std::u16string& text) -> Word {
            const auto size = Word(c.arg(3));
            if (size <= text.size()) {
                if (c.arg(2) && size) memory.write<char16_t>(c.arg(2), 0);
                return insufficient;
            }
            if (!c.arg(2)) return bad_pointer;
            memory.write(c.arg(2), text.c_str(), (text.size() + 1) * 2);
            return ok;
        };
        switch (slot) {
        case 3: return Word(o.strings.size());
        case 4: { // FindLocaleName
            if (!c.arg(1)) return bad_pointer;
            const auto name = c.wide(c.arg(1), 86);
            Word found = 0xffffffffu;
            for (std::size_t i = 0; i < o.strings.size(); ++i)
                if (same_name(o.strings[i].first, name)) { found = Word(i); break; }
            put(c, 2, found);
            put(c, 3, Word(found != 0xffffffffu));
            return ok;
        }
        case 5: put(c, 2, Word(index().first.size())); return ok;
        case 6: return copy(index().first);
        case 7: put(c, 2, Word(index().second.size())); return ok;
        case 8: return copy(index().second);
        default: return unsupported;
        }
    }

    Va target_method(Call& c, Object& o, Word slot) {
        switch (slot) {
        case 3: return draw(c, o);
        case 4: return o.dc; // GetMemoryDC
        case 5: c.return_float(o.pixels_per_dip); return 0;
        case 6: {
            const auto ppd = number(c, 1);
            if (ppd <= 0) return invalid;
            o.pixels_per_dip = ppd;
            return ok;
        }
        case 7: put(c, 1, o.transform); return ok;
        case 8:
            if (!c.arg(1)) o.transform = {1, 0, 0, 1, 0, 0};
            else o.transform = memory.read<std::array<float, 6>>(c.arg(1));
            for (auto v : o.transform) if (!std::isfinite(v)) { o.transform = {1, 0, 0, 1, 0, 0}; return invalid; }
            return ok;
        case 9: {
            const std::int32_t size[2]{o.width, o.height};
            put(c, 1, size);
            return ok;
        }
        case 10: resize(o, int(Word(c.arg(1))), int(Word(c.arg(2)))); return ok;
        default: return unsupported;
        }
    }

    // DrawGlyphRun: host coverage blended into the DIB in the text colour.
    Word draw(Call& c, Object& o) {
        const float x = number(c, 1), y = number(c, 2);
        const Va run = c.arg(4);
        if (!run) return invalid;
        const Word color = Word(c.arg(6));
        const auto face_address = memory.read<Va>(run);
        const auto em = memory.read<float>(run + 8);
        const auto count = memory.read<Word>(run + 12);
        const auto glyph_list = memory.read<Va>(run + 16), advances = memory.read<Va>(run + 24),
                   offsets = memory.read<Va>(run + 32);
        if (!std::isfinite(em) || em < 0 || count > (1u << 16)) return invalid;
        const auto& face = get(face_address, FaceKind);
        std::int32_t box[4]{0, 0, 0, 0};
        auto finish = [&] {
            if (c.arg(7)) memory.write(c.arg(7), box);
            return ok;
        };
        if (!count || em == 0 || !glyph_list) return finish();
        std::vector<Short> glyphs(count);
        memory.read(glyph_list, glyphs.data(), count * 2);
        std::vector<float> advance(count), offset(count * 2);
        if (advances) memory.read(advances, advance.data(), count * 4);
        if (offsets) memory.read(offsets, offset.data(), count * 8);
        const auto& t = o.transform;
        const double ppd = o.pixels_per_dip;
        const double scale = std::sqrt(std::abs(double(t[0]) * t[3] - double(t[1]) * t[2]));
        const double pixels = em * ppd * (scale > 0 ? scale : 1);
        const auto style = style_of(face.key, pixels);
        std::vector<char32_t> wide(glyphs.begin(), glyphs.end());
        const auto boxes = offscreen::glyph_boxes(style, wide, true);
        if (!advances) {
            const auto& d = design(face.key);
            const auto metrics = glyph_metrics(face.key, wide);
            for (Word i = 0; i < count; ++i) advance[i] = float(metrics[i].advance) * em / d.metrics.units;
        }
        bool any = false;
        double pen = x;
        const Byte r = Byte(color), g = Byte(color >> 8), b = Byte(color >> 16);
        std::vector<std::uint8_t> row;
        for (Word i = 0; i < count; ++i) {
            const double px = pen + offset[i * 2], py = y - offset[i * 2 + 1];
            pen += advance[i];
            const auto& glyph = boxes[i];
            if (glyph.width <= 0 || glyph.height <= 0) continue;
            const double dx = ppd * (t[0] * px + t[2] * py + t[4]), dy = ppd * (t[1] * px + t[3] * py + t[5]);
            const int ox = int(std::lround(dx)), oy = int(std::lround(dy));
            const int left = int(std::floor(glyph.left)) - 1, right = int(std::ceil(glyph.left + glyph.width)) + 1;
            const int bottom = int(std::floor(glyph.bottom)) - 1, top = int(std::ceil(glyph.bottom + glyph.height)) + 1;
            const int w = right - left, h = top - bottom;
            if (w <= 0 || h <= 0 || w > 4096 || h > 4096) continue;
            const auto coverage = offscreen::glyph_coverage(style, glyph.glyph, left, top, w, h, {1, 0, 0, 1});
            if (coverage.size() < std::size_t(w) * h) continue;
            const int x0 = ox + left, y0 = oy - top;
            const int cx0 = std::max(0, x0), cx1 = std::min(o.width, x0 + w);
            for (int j = 0; j < h; ++j) {
                const int yy = y0 + j;
                if (yy < 0 || yy >= o.height || cx0 >= cx1) continue;
                row.resize(std::size_t(cx1 - cx0) * 4);
                const Va at = o.bits + (Va(yy) * o.width + cx0) * 4;
                memory.read(at, row.data(), row.size());
                bool touched = false;
                for (int xx = cx0; xx < cx1; ++xx) {
                    const unsigned a = coverage[std::size_t(j) * w + (xx - x0)];
                    if (!a) continue;
                    touched = true;
                    auto* p = &row[std::size_t(xx - cx0) * 4];
                    p[0] = Byte((p[0] * (255 - a) + b * a + 127) / 255);
                    p[1] = Byte((p[1] * (255 - a) + g * a + 127) / 255);
                    p[2] = Byte((p[2] * (255 - a) + r * a + 127) / 255);
                }
                if (touched) memory.write(at, row.data(), row.size());
            }
            const std::int32_t glyph_box[4]{x0, y0, x0 + w, y0 + h};
            if (!any) std::copy_n(glyph_box, 4, box);
            else {
                box[0] = std::min(box[0], glyph_box[0]);
                box[1] = std::min(box[1], glyph_box[1]);
                box[2] = std::max(box[2], glyph_box[2]);
                box[3] = std::max(box[3], glyph_box[3]);
            }
            any = true;
        }
        return finish();
    }

    Word params_method(Call& c, Object& o, Word slot) {
        switch (slot) {
        case 3: c.return_float(o.gamma); return 0;
        case 4: c.return_float(o.contrast); return 0;
        case 5: c.return_float(o.cleartype); return 0;
        case 6: return o.geometry;
        case 7: return o.mode;
        default: return unsupported;
        }
    }

    Va method(Name name, Call& c) {
        const auto address = c.arg(0);
        auto& o = get(address);
        const auto tag = tags[o.kind];
        if (!name.starts_with(tag)) return invalid;
        const auto suffix = name.substr(tag.size());
        Word slot{};
        const auto end = suffix.data() + suffix.size();
        const auto parsed = std::from_chars(suffix.data(), end, slot);
        if (parsed.ec != std::errc{} || parsed.ptr != end || slot >= slots[o.kind]) return invalid;
        if (slot == 0) {
            put(c, 2, Va{});
            if (!c.arg(1)) return bad_pointer;
            if (!answers(o.kind, memory.read<Guid>(c.arg(1)))) return no_interface;
            put(c, 2, address);
            ++o.refs;
            return ok;
        }
        if (slot == 1) return ++o.refs;
        if (slot == 2) {
            if (--o.refs) return o.refs;
            release_target(o);
            objects.erase(address);
            vm.release(address);
            return 0;
        }
        switch (o.kind) {
        case InteropKind: return interop_method(c, slot);
        case FontKind: return font_method(c, o, slot);
        case FaceKind: return face_method(c, o, slot);
        case FamilyKind: return family_method(c, o, slot);
        case CollectionKind: return collection_method(c, slot);
        case StringsKind: return strings_method(c, o, slot);
        case TargetKind: return target_method(c, o, slot);
        case ParamsKind: return params_method(c, o, slot);
        }
        return unsupported;
    }
};

Interop::Interop(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
Interop::~Interop() = default;

void Interop::bind(RegisterService service) { impl_->service = std::move(service); }
void Interop::bind_gdi(GdiCall gdi) { impl_->gdi = std::move(gdi); }

bool Interop::owns(std::string_view service) {
    return std::ranges::any_of(tags, [&](Name tag) { return service.starts_with(tag); });
}

template<class F> static std::uint32_t guarded(F&& body) {
    try { return body(); }
    catch (const Failure& error) { return error.code; }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const std::bad_alloc&) { return no_memory; }
}

std::uint32_t Interop::gdi_interop(Call& c) {
    return guarded([&] {
        put(c, 1, Va{});
        Object o;
        o.kind = InteropKind;
        put(c, 1, impl_->create(std::move(o)));
        return ok;
    });
}

std::uint32_t Interop::system_collection(Call& c) {
    return guarded([&] {
        put(c, 1, Va{});
        return impl_->system_collection_object(c, 1);
    });
}

std::uint32_t Interop::rendering_params(Call& c, unsigned slot) {
    return guarded([&] {
        // CreateRenderingParams(out), CreateMonitorRenderingParams(monitor,
        // out), CreateCustomRenderingParams(gamma, contrast, level,
        // geometry, mode, out).
        const unsigned out = slot == 10 ? 1 : slot == 11 ? 2 : 6;
        put(c, out, Va{});
        Object o;
        o.kind = ParamsKind;
        if (slot == 12) {
            o.gamma = number(c, 1);
            o.contrast = number(c, 2);
            o.cleartype = number(c, 3);
            o.geometry = Word(c.arg(4));
            o.mode = Word(c.arg(5));
            if (o.gamma <= 0 || o.gamma > 256 || o.contrast < 0 || o.cleartype < 0 || o.cleartype > 1 ||
                o.geometry > 2 || o.mode > 6) return invalid;
        }
        put(c, out, impl_->create(std::move(o)));
        return ok;
    });
}

Va Interop::method(std::string_view service, Call& c) {
    try { return impl_->method(service, c); }
    catch (const Failure& error) { return error.code; }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const std::bad_alloc&) { return no_memory; }
}

Va Interop::live_objects() const { return impl_->objects.size(); }

} // namespace transmute::win64::dwrite
