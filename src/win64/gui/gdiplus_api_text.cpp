#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include <algorithm>

// Font families, collections and fonts, string formats, and text drawn or
// measured on a graphics.
//
// Public references:
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-text-flat
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-font-flat
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-stringformat-flat
namespace transmute::win64::gdip {
namespace {

namespace fonts = offscreen::fonts;

// ------------------------------------------------------------- families

bool same_name(std::u16string_view a, std::u16string_view b) {
    const auto lower = [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; };
    return std::ranges::equal(a, b, {}, lower, lower);
}

// Windows has these as bitmaps, which GDI+ does not take. GDI draws their
// names with other faces here.
bool bitmap_font(std::u16string_view name) {
    constexpr std::u16string_view names[]{u"MS Sans Serif", u"MS Serif", u"Courier", u"Small Fonts", u"System", u"Fixedsys", u"Terminal"};
    return std::ranges::any_of(names, [&](auto n) { return same_name(n, name); });
}

Va family_from_name(Args& a) {
    a.need({0, 2});
    const auto name = a.c.wide(a.at(0), 1024);
    std::shared_ptr<Family> family;
    if (const auto collection = a.maybe<Collection>(1); collection && !collection->installed) {
        const auto it = std::ranges::find_if(collection->families, [&](const auto& f) { return same_name(f->name, name); });
        if (it != collection->families.end()) family = *it;
    } else if (!bitmap_font(name)) family = find_family(name);
    require(family != nullptr, FontFamilyNotFound);
    return a.put(2, a.e.add_family(family));
}

Va generic_family(Args& a, std::initializer_list<const char16_t*> names) {
    a.need({0});
    for (const auto* name : names)
        if (const auto family = find_family(name)) return a.put(0, a.e.add_family(family));
    return FontFamilyNotFound;
}

Va delete_family(Args& a) {
    const auto family = a.object<Family>(0);
    const auto it = a.e.families.find(family.get());
    if (it != a.e.families.end() && it->second.handle == a.at(0) && --it->second.uses) return Ok;
    if (it != a.e.families.end()) a.e.families.erase(it);
    a.e.objects.erase(a.at(0));
    return Ok;
}

Va family_name(Args& a) {
    const auto family = a.object<Family>(0);
    if (!a.at(1)) return Ok;
    std::array<char16_t, 32> name{};
    std::copy_n(family->name.begin(), std::min(family->name.size(), name.size() - 1), name.begin());
    return a.put(1, name);
}

// Bold and italic are made up where a family lacks them, upright is not.
bool has_style(const Family& family, int style) {
    return style & 2 || std::ranges::any_of(family.faces, [](const auto& f) { return !f->italic; });
}

template<int FamilyMetrics::* member> Va family_metric(Args& a) {
    const auto family = a.object<Family>(0);
    return a.put(2, Short(metrics(*family, a.i32(1)).*member));
}

// ----------------------------------------------------------- collections

const std::vector<std::shared_ptr<Family>>& families_of(Collection& collection) {
    if (collection.installed && collection.families.empty())
        for (const auto& name : installed_families())
            if (auto family = find_family(name); family && std::ranges::find(collection.families, family) == collection.families.end())
                collection.families.push_back(std::move(family));
    return collection.families;
}

Va installed_collection(Args& a) {
    a.need({0});
    if (!a.e.installed) {
        auto collection = std::make_shared<Collection>();
        collection->installed = true;
        a.e.installed = a.e.add(collection);
    }
    return a.put(0, a.e.installed);
}

Va delete_collection(Args& a) {
    a.need({0});
    const auto handle = a.m.read<Va>(a.at(0));
    require(!a.e.get<Collection>(handle)->installed);
    a.e.objects.erase(handle);
    return a.put<Va>(0, 0);
}

Va family_list(Args& a) {
    const auto collection = a.object<Collection>(0);
    a.need({2, 3});
    require(a.i32(1) >= 0);
    const auto& all = families_of(*collection);
    const auto count = std::min(all.size(), std::size_t(a.i32(1)));
    std::vector<Va> handles;
    for (std::size_t i = 0; i < count; ++i) handles.push_back(a.e.add_family(all[i]));
    a.put_list(a.at(2), std::span<const Va>(handles));
    return a.put(3, int(count));
}

// Fonts of a private collection stay out of sight for everything else.
Va add_fonts(Args& a, std::vector<Byte> bytes) {
    const auto collection = a.object<Collection>(0);
    require(!collection->installed);
    auto file = std::make_shared<fonts::File>();
    file->bytes = std::move(bytes);
    const auto faces = fonts::load(file);
    require(!faces.empty(), FileNotFound);
    for (const auto& added : group_families(faces)) {
        const auto it = std::ranges::find_if(collection->families, [&](const auto& f) { return same_name(f->name, added->name); });
        if (it == collection->families.end()) { collection->families.push_back(added); continue; }
        for (const auto& face : added->faces) {
            const bool known = std::ranges::any_of((*it)->faces, [&](const auto& f) {
                return f->weight == face->weight && f->italic == face->italic && f->width == face->width;
            });
            if (!known) (*it)->faces.push_back(face);
        }
    }
    return Ok;
}

// ----------------------------------------------------------------- fonts

Va create_font(Args& a) {
    const auto family = a.object<Family>(0);
    a.need({4});
    const float size = a.real(1);
    require(size > 0 && std::isfinite(size) && a.word(3) <= 6 && a.word(3) != 1);
    require(has_style(*family, a.i32(2)), FontStyleNotFound);
    auto font = std::make_shared<Font>();
    font->family = family;
    font->size = size;
    font->style = a.i32(2) & 15;
    font->unit = a.word(3);
    return a.put_new(4, font);
}

Va font_of(Args& a, unsigned out, const LogFont& lf, std::u16string_view name) {
    auto font = std::make_shared<Font>();
    font->family = find_family(name);
    if (!font->family) font->family = find_family(u"Arial");
    require(font->family != nullptr, NotTrueTypeFont);
    font->style = (lf.weight >= 600 ? 1 : 0) | (lf.italic ? 2 : 0) | (lf.underline ? 4 : 0) | (lf.strike ? 8 : 0);
    font->unit = 0; // UnitWorld
    if (lf.height < 0) font->size = float(-lf.height);
    else { // a cell height, which GDI fits an em to
        offscreen::Style style;
        style.height = lf.height;
        style.weight = font->style & 1 ? 700 : 400;
        style.italic = font->style & 2;
        style.family = fonts::intern(font->family->name);
        font->size = float(std::max(1, fonts::realize(pick(*font->family, font->style), style)->em));
    }
    return a.put_new(out, font);
}

std::u16string face_name(Args& a, Va at) {
    std::array<char16_t, 32> name{};
    a.m.read(at, name.data(), sizeof name);
    return {name.begin(), std::ranges::find(name, u'\0')};
}

template<bool wide> Va font_from_logfont(Args& a) {
    a.need({0, 1, 2});
    const auto lf = a.m.read<LogFont>(a.at(1));
    if constexpr (wide) return font_of(a, 2, lf, face_name(a, a.at(1) + sizeof lf));
    std::array<char, 33> name{};
    a.m.read(a.at(1) + sizeof lf, name.data(), 32);
    const std::string_view narrow(name.data());
    return font_of(a, 2, lf, std::u16string(narrow.begin(), narrow.end()));
}

Va font_from_dc(Args& a) {
    a.need({0, 1});
    const auto handle = a.e.gdi(a.c, "GetCurrentObject", {a.at(0), 6}); // OBJ_FONT
    const Scratch scratch(a.e.vm, 92);
    require(handle && a.e.gdi(a.c, "GetObjectW", {handle, 92, scratch.at}) >= sizeof(LogFont));
    return font_of(a, 1, a.m.read<LogFont>(scratch.at), face_name(a, scratch.at + sizeof(LogFont)));
}

// Units of the page in one unit of the font, which are the page's own
// for a font in world units or pixels.
double page_units(const Graphics& g, const Font& font) {
    if (font.unit == 0 || font.unit == 2) return 1;
    // A page in pixels takes the horizontal resolution.
    const bool vertical = g.now.page_unit > 2;
    return g.unit(font.unit, vertical) / g.per_page_unit(vertical);
}

template<bool wide> Va get_logfont(Args& a) {
    const auto font = a.object<Font>(0);
    const auto g = a.object<Graphics>(1);
    a.need({2});
    const auto& face = *pick(*font->family, font->style);
    const auto m = g->device();
    const double em = font->size * page_units(*g, *font), along = std::hypot(m.a, m.b);
    LogFont lf{};
    lf.height = -int(std::lround(em * (along ? determinant(m) / along : 0)));
    const double turn = std::atan2(-m.b, m.a) * 1800 / 3.14159265358979323846;
    lf.escapement = lf.orientation = int(std::lround(turn < -.5 ? turn + 3600 : turn));
    lf.weight = font->style & 1 ? 700 : int(face.weight);
    lf.italic = font->style & 2 ? 1 : 0;
    lf.underline = font->style & 4 ? 1 : 0;
    lf.strike = font->style & 8 ? 1 : 0;
    lf.charset = face.symbol ? 2 : 0;
    a.m.write(a.at(2), lf);
    std::u16string name = font->family->name.substr(0, 31);
    if constexpr (wide) {
        std::array<char16_t, 32> out{};
        std::ranges::copy(name, out.begin());
        a.m.write(a.at(2) + sizeof lf, out);
    } else {
        std::array<char, 32> out{};
        std::ranges::transform(name, out.begin(), [](char16_t c) { return c < 128 ? char(c) : '?'; });
        a.m.write(a.at(2) + sizeof lf, out);
    }
    return Ok;
}

double line_height(const Font& font) {
    const auto m = metrics(*font.family, font.style);
    return double(font.size) * m.spacing / m.em;
}
Va font_height(Args& a) {
    const auto font = a.object<Font>(0);
    a.need({2});
    const auto g = a.maybe<Graphics>(1);
    return a.put_real(2, line_height(*font) * (g ? page_units(*g, *font) : 1));
}
Va font_height_at(Args& a) {
    const auto font = a.object<Font>(0);
    a.need({2});
    Graphics g;
    g.dpi_x = g.dpi_y = a.real(1);
    return a.put_real(2, line_height(*font) * g.unit(font->unit));
}

// --------------------------------------------------------------- formats

Va generic_format(Args& a, Va& handle, bool typographic) {
    a.need({0});
    if (!handle) {
        auto format = std::make_shared<Format>();
        format->generic = true;
        if (typographic) {
            format->flags = format_no_fit | format_line_limit | format_no_clip;
            format->trimming = 0;
            format->lead = format->trail = 0;
            format->tracking = 1;
        }
        handle = a.e.add(format);
    }
    return a.put(0, handle);
}

template<auto member, unsigned limit = 0xffffffff> Va set_format(Args& a) {
    const auto format = a.object<Format>(0);
    require(a.word(1) <= limit);
    (*format).*member = static_cast<std::remove_reference_t<decltype((*format).*member)>>(a.word(1));
    return Ok;
}
template<auto member> Va get_format(Args& a) { return a.put(1, (*a.object<Format>(0)).*member); }

Va set_tabs(Args& a) {
    const auto format = a.object<Format>(0);
    a.need({3});
    const int count = a.i32(2);
    if (count <= 0) return Ok;
    require(a.real(1) >= 0, NotImplemented);
    auto tabs = a.list<float>(a.at(3), std::size_t(count));
    require(std::ranges::all_of(tabs, [](float t) { return t >= 0; }), NotImplemented);
    format->tabs = std::move(tabs);
    format->first_tab = a.real(1);
    return Ok;
}
Va get_tabs(Args& a) {
    const auto format = a.object<Format>(0);
    a.need({2, 3});
    const auto count = std::min(format->tabs.size(), std::size_t(std::max(0, a.i32(1))));
    a.put_list(a.at(3), std::span<const float>(format->tabs).first(count));
    return a.put(2, format->first_tab);
}

Va set_ranges(Args& a) {
    const auto format = a.object<Format>(0);
    a.need({2});
    require(a.i32(1) >= 0);
    require(a.i32(1) <= 32, ValueOverflow);
    format->ranges.clear();
    for (const auto& r : a.list<std::array<int, 2>>(a.at(2), a.word(1))) format->ranges.emplace_back(r[0], r[1]);
    return Ok;
}

// ------------------------------------------------- strings on a graphics

// The arguments that the string calls share: graphics, text, length, font
// and rectangle.
struct Drawn {
    std::shared_ptr<Graphics> g;
    std::u16string text;
    std::shared_ptr<Font> font;
    RectF area;
    Format format;
    TextLayout layout;
    Drawn(Args& a, unsigned format_at) : g(a.object<Graphics>(0)), font(a.object<Font>(3)) {
        a.need({1, 4});
        const int length = a.i32(2);
        require(length >= -1);
        if (length < 0) text = a.c.wide(a.at(1), std::size_t(1) << 24);
        else {
            const auto units = a.list<char16_t>(a.at(1), std::size_t(length));
            text.assign(units.begin(), std::ranges::find(units, u'\0'));
        }
        area = a.m.read<RectF>(a.at(4));
        if (const auto given = a.maybe<Format>(format_at)) format = *given;
        require(!g->busy, ObjectBusy);
        layout = lay_out(text, *font, font->size * page_units(*g, *font), area, format);
    }
};

Va draw_string(Args& a) {
    const auto brush = a.object<Brush>(6);
    const Drawn d(a, 5);
    if (!d.layout.lines.empty()) draw(a.e.gui, *d.g, *brush, d.layout);
    return Ok;
}

Va measure_string(Args& a) {
    a.need({6});
    const Drawn d(a, 5);
    a.put(6, d.layout.lines.empty() ? RectF{d.area.x, d.area.y, 0, 0} : d.layout.box);
    if (a.at(7)) a.put(7, int(d.layout.fitted));
    if (a.at(8)) a.put(8, int(d.layout.lines.size()));
    return Ok;
}

Va measure_ranges(Args& a) {
    a.need({5, 7});
    const Drawn d(a, 5);
    const auto& ranges = d.format.ranges;
    require(a.i32(6) >= int(ranges.size()));
    const auto handles = a.list<Va>(a.at(7), ranges.size());
    // An empty rectangle holds nothing, where it clips.
    const bool none = d.area.w <= 0 && d.area.h <= 0 && !(d.format.flags & format_no_clip);
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        const auto region = a.e.get<Region>(handles[i]);
        auto [first, count] = ranges[i];
        const auto size = std::int64_t(d.text.size());
        std::int64_t from = first, to = std::int64_t(first) + count;
        if (count < 0) std::swap(from, to);
        from = std::clamp<std::int64_t>(from, 0, size);
        to = std::clamp<std::int64_t>(to, 0, size);
        auto out = Region::nothing();
        if (!none) for (const auto& r : d.layout.boxes(std::size_t(from), std::size_t(to - from)))
            out.combine(Region(RectF{float(r.origin.x), float(r.origin.y), float(r.size.width), float(r.size.height)}), 2); // CombineModeUnion
        region->root = out.root;
    }
    return Ok;
}

// Glyphs at given places: graphics, text, length, font, then the positions.
struct Driver {
    std::shared_ptr<Graphics> g;
    Glyphs glyphs{};
    std::vector<double> widths;
    double ascent{}, descent{};
    Driver(Args& a, unsigned positions, unsigned flags_at, unsigned matrix) : g(a.object<Graphics>(0)) {
        enum : Word { FromText = 1, Vertical = 2, OwnAdvance = 4 };
        const auto font = a.object<Font>(3);
        a.need({1, positions});
        require(!g->busy, ObjectBusy);
        const int length = a.i32(2);
        const Word flags = a.word(flags_at);
        require(length >= -1);
        require(!(flags & Vertical), NotImplemented);
        std::vector<Short> units;
        if (length < 0) {
            const auto text = a.c.wide(a.at(1), std::size_t(1) << 24);
            units.assign(text.begin(), text.end());
        } else units = a.list<Short>(a.at(1), std::size_t(length));
        glyphs.em = font->size * page_units(*g, *font);
        glyphs.face = face_at(*font->family, font->style, glyphs.em);
        glyphs.turn = or_identity(a.maybe<MatrixObject>(matrix));
        const auto m = metrics(*font->family, font->style);
        ascent = glyphs.em * m.ascent / m.em;
        descent = glyphs.em * m.descent / m.em;
        std::vector<CGGlyph> ids(units.begin(), units.end());
        if (flags & FromText && !units.empty())
            CTFontGetGlyphsForCharacters(glyphs.face.font.get(), units.data(), ids.data(), CFIndex(units.size()));
        std::vector<CGSize> steps(ids.size());
        if (!ids.empty()) CTFontGetAdvancesForGlyphs(glyphs.face.font.get(), kCTFontOrientationHorizontal, ids.data(), steps.data(), CFIndex(ids.size()));
        const auto given = a.points(positions, int(flags & OwnAdvance ? std::min<std::size_t>(1, ids.size()) : ids.size()), false);
        double x = 0;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto low = flags & FromText && i && units[i] >= 0xdc00 && units[i] < 0xe000;
            const auto p = flags & OwnAdvance ? PointF{float(given[0].x + x), given[0].y} : given[i];
            x += steps[i].width;
            if (low) continue; // the pair has one glyph
            glyphs.glyphs.push_back(ids[i]);
            glyphs.at.push_back(apply(p, glyphs.turn));
            widths.push_back(steps[i].width);
        }
        glyphs.turn.tx = glyphs.turn.ty = 0; // each place has it already
    }
};

Va draw_driver(Args& a) {
    const auto brush = a.object<Brush>(4);
    const Driver d(a, 5, 6, 7);
    if (!d.glyphs.glyphs.empty()) draw(a.e.gui, *d.g, *brush, d.glyphs);
    return Ok;
}

Va measure_driver(Args& a) {
    a.need({7});
    const Driver d(a, 4, 5, 6);
    auto box = CGRectNull;
    for (std::size_t i = 0; i < d.widths.size(); ++i) {
        auto r = CGRectApplyAffineTransform(CGRectMake(0, -d.ascent, d.widths[i], d.ascent + d.descent), d.glyphs.turn);
        box = CGRectUnion(box, CGRectOffset(r, d.glyphs.at[i].x, d.glyphs.at[i].y));
    }
    if (CGRectIsNull(box)) box = CGRectZero;
    return a.put(7, RectF{float(box.origin.x), float(box.origin.y), float(box.size.width), float(box.size.height)});
}

template<class T, unsigned out = 1> Va copy(Args& a) { return a.put_new(out, std::make_shared<T>(*a.object<T>(0))); }

constexpr Entry table[]{
    {"GdipCreateFontFamilyFromName", family_from_name}, {"GdipDeleteFontFamily", delete_family},
    {"GdipCloneFontFamily", [](Args& a) -> Va { return a.put(1, a.e.add_family(a.object<Family>(0))); }},
    {"GdipGetGenericFontFamilySansSerif", [](Args& a) -> Va { return generic_family(a, {u"Microsoft Sans Serif", u"Arial"}); }},
    {"GdipGetGenericFontFamilySerif", [](Args& a) -> Va { return generic_family(a, {u"Times New Roman"}); }},
    {"GdipGetGenericFontFamilyMonospace", [](Args& a) -> Va { return generic_family(a, {u"Courier New"}); }},
    {"GdipGetFamilyName", family_name},
    {"GdipIsStyleAvailable", [](Args& a) -> Va { return a.put_flag(2, has_style(*a.object<Family>(0), a.i32(1))); }},
    {"GdipGetEmHeight", family_metric<&FamilyMetrics::em>}, {"GdipGetCellAscent", family_metric<&FamilyMetrics::ascent>},
    {"GdipGetCellDescent", family_metric<&FamilyMetrics::descent>}, {"GdipGetLineSpacing", family_metric<&FamilyMetrics::spacing>},

    {"GdipNewInstalledFontCollection", installed_collection},
    {"GdipNewPrivateFontCollection", [](Args& a) -> Va { return a.put_new(0, std::make_shared<Collection>()); }},
    {"GdipDeletePrivateFontCollection", delete_collection},
    {"GdipGetFontCollectionFamilyCount", [](Args& a) -> Va {
        const auto collection = a.object<Collection>(0);
        a.need({1});
        return a.put(1, int(families_of(*collection).size()));
    }},
    {"GdipGetFontCollectionFamilyList", family_list},
    {"GdipPrivateAddFontFile", [](Args& a) -> Va { a.need({0, 1}); return add_fonts(a, a.e.read_file(a.c, a.at(1))); }},
    {"GdipPrivateAddMemoryFont", [](Args& a) -> Va {
        a.need({0, 1});
        require(a.i32(2) > 0);
        return add_fonts(a, a.list<Byte>(a.at(1), a.word(2)));
    }},

    {"GdipCreateFont", create_font}, {"GdipCreateFontFromLogfontW", font_from_logfont<true>},
    {"GdipCreateFontFromLogfontA", font_from_logfont<false>}, {"GdipCreateFontFromDC", font_from_dc}, {"GdipCloneFont", copy<Font>},
    {"GdipDeleteFont", [](Args& a) -> Va { a.object<Font>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipGetFamily", [](Args& a) -> Va { const auto font = a.object<Font>(0); a.need({1}); return a.put(1, a.e.add_family(font->family)); }},
    {"GdipGetFontStyle", [](Args& a) -> Va { return a.put(1, a.object<Font>(0)->style); }},
    {"GdipGetFontSize", [](Args& a) -> Va { return a.put(1, a.object<Font>(0)->size); }},
    {"GdipGetFontUnit", [](Args& a) -> Va { return a.put(1, a.object<Font>(0)->unit); }},
    {"GdipGetFontHeight", font_height}, {"GdipGetFontHeightGivenDPI", font_height_at},
    {"GdipGetLogFontW", get_logfont<true>}, {"GdipGetLogFontA", get_logfont<false>},

    {"GdipCreateStringFormat", [](Args& a) -> Va {
        auto format = std::make_shared<Format>();
        format->flags = a.word(0);
        format->language = a.word(1);
        return a.put_new(2, format);
    }},
    {"GdipStringFormatGetGenericDefault", [](Args& a) -> Va { return generic_format(a, a.e.generic_default, false); }},
    {"GdipStringFormatGetGenericTypographic", [](Args& a) -> Va { return generic_format(a, a.e.generic_typographic, true); }},
    {"GdipCloneStringFormat", [](Args& a) -> Va {
        auto format = std::make_shared<Format>(*a.object<Format>(0));
        format->generic = false;
        return a.put_new(1, format);
    }},
    {"GdipDeleteStringFormat", [](Args& a) -> Va {
        if (!a.object<Format>(0)->generic) a.e.objects.erase(a.at(0));
        return Ok;
    }},
    {"GdipSetStringFormatFlags", set_format<&Format::flags>}, {"GdipGetStringFormatFlags", get_format<&Format::flags>},
    {"GdipSetStringFormatAlign", set_format<&Format::align, 2>}, {"GdipGetStringFormatAlign", get_format<&Format::align>},
    {"GdipSetStringFormatLineAlign", set_format<&Format::line_align, 2>}, {"GdipGetStringFormatLineAlign", get_format<&Format::line_align>},
    {"GdipSetStringFormatTrimming", set_format<&Format::trimming, 5>}, {"GdipGetStringFormatTrimming", get_format<&Format::trimming>},
    {"GdipSetStringFormatHotkeyPrefix", set_format<&Format::hotkey, 2>}, {"GdipGetStringFormatHotkeyPrefix", get_format<&Format::hotkey>},
    {"GdipSetStringFormatDigitSubstitution", [](Args& a) -> Va {
        const auto format = a.object<Format>(0);
        format->digit_language = a.i32(1) & 0xffff;
        format->digits = a.i32(2);
        return Ok;
    }},
    {"GdipGetStringFormatDigitSubstitution", [](Args& a) -> Va {
        const auto format = a.object<Format>(0);
        if (a.at(1)) a.put(1, Short(format->digit_language));
        if (a.at(2)) a.put(2, format->digits);
        return Ok;
    }},
    {"GdipSetStringFormatTabStops", set_tabs}, {"GdipGetStringFormatTabStops", get_tabs},
    {"GdipGetStringFormatTabStopCount", [](Args& a) -> Va { return a.put(1, int(a.object<Format>(0)->tabs.size())); }},
    {"GdipSetStringFormatMeasurableCharacterRanges", set_ranges},
    {"GdipGetStringFormatMeasurableCharacterRangeCount", [](Args& a) -> Va { return a.put(1, int(a.object<Format>(0)->ranges.size())); }},

    {"GdipDrawString", draw_string}, {"GdipMeasureString", measure_string}, {"GdipMeasureCharacterRanges", measure_ranges},
    {"GdipDrawDriverString", draw_driver}, {"GdipMeasureDriverString", measure_driver},
};

} // namespace

std::span<const Entry> text_calls() { return table; }

} // namespace transmute::win64::gdip
