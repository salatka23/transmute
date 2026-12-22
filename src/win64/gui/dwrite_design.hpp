#pragma once

// One design of a font as DirectWrite describes it: design-unit metrics,
// names, coverage, shaping and rasters. CoreText does the shaping and the
// drawing; its objects never leave this module.

#include "win64/gui/dwrite_core.hpp"
#include "win64/gui/fonts.hpp"

namespace transmute::win64::dwrite {

using offscreen::fonts::FacePtr;

struct Metrics { // DWRITE_FONT_METRICS1; the first 20 bytes are DWRITE_FONT_METRICS
    Short units{}, ascent{}, descent{};
    std::int16_t gap{};
    Short cap{}, x_height{};
    std::int16_t underline{};
    Short underline_size{};
    std::int16_t strike{};
    Short strike_size{};
    std::int16_t left{}, top{}, right{}, bottom{};
    std::int16_t sub_x{}, sub_y{}, sub_width{}, sub_height{}, super_x{}, super_y{}, super_width{}, super_height{};
    Word typographic{};
};
static_assert(sizeof(Metrics) == 48);

struct GlyphMetrics {
    std::int32_t left{};
    Word advance{};
    std::int32_t right{}, top{};
    Word height{};
    std::int32_t bottom{}, origin{};
};
static_assert(sizeof(GlyphMetrics) == 28);

struct Axis {
    Word tag{};
    float value{};
    bool operator==(const Axis&) const = default;
};
struct AxisRange { Word tag{}; float low{}, high{}; };
struct Variation { Word tag; float low, normal, high; Word flags, name; float own{}; };

constexpr Word axis_tag(const char (&s)[5]) { // stored little endian on the wire
    return Word(Byte(s[0])) | Word(Byte(s[1])) << 8 | Word(Byte(s[2])) << 16 | Word(Byte(s[3])) << 24;
}
constexpr Word weight_axis = axis_tag("wght"), width_axis = axis_tag("wdth"), slant_axis = axis_tag("slnt"),
               italic_axis = axis_tag("ital"), size_axis = axis_tag("opsz");

// Locale names and strings, in the order GetLocaleName returns them.
using Strings = std::vector<std::pair<std::u16string, std::u16string>>;

enum : unsigned { bold_simulation = 1, oblique_simulation = 2 };
constexpr double slope = 1.0 / 3; // of a simulated oblique

struct Feature { Word tag{}, value{}; bool operator==(const Feature&) const = default; };

// Shaped text of one script and direction. Glyphs are in logical order and
// advances and offsets in design units, positive along the reading direction.
struct Shaped {
    std::vector<Short> glyphs, clusters;          // a first glyph per code unit
    std::vector<double> advances;
    std::vector<std::pair<double, double>> offsets;
    std::vector<Byte> starts;                     // per glyph: begins a cluster
};

class Design {
public:
    FacePtr face;
    std::vector<Axis> axes;       // given coordinates of a variable font
    const void* font{};           // CTFontRef of one pixel per design unit
    unsigned units{}, count{};
    unsigned weight{400}, stretch{5}, style{};
    bool mono{}, symbol{}, color{}, cff{};
    Metrics metrics;
    std::vector<sfnt::Name> names;
    std::vector<Variation> variations;

    Design(FacePtr face, std::vector<Axis> axes);
    ~Design();
    Design(const Design&) = delete;

    std::vector<Byte> table(std::uint32_t tag) const { return face->table(tag); }
    Short glyph(char32_t ch) const;
    double advance(Short glyph) const;
    GlyphMetrics glyph_metrics(Short glyph, unsigned simulations) const;
    // Coverage as sorted, merged character ranges.
    const std::vector<std::pair<Word, Word>>& coverage() const;
    bool has(char32_t ch) const;
    int kerning(Short left, Short right) const;
    bool kerns() const;
    Shaped shape(std::u16string_view text, bool rtl, std::span<const Feature> features, std::u16string_view locale) const;
    // An outline at `em` units per em, y up.
    std::vector<offscreen::PathElement> outline(Short glyph, double em, unsigned simulations) const;

    Strings strings(unsigned id) const;             // by name table identifier
    Strings family_names(bool typographic = false) const;
    Strings face_names(unsigned simulations, bool typographic = false) const;
    Strings information(unsigned kind) const;       // DWRITE_INFORMATIONAL_STRING_ID
    std::vector<Axis> axis_values(unsigned simulations) const;

private:
    mutable std::optional<std::vector<std::pair<Word, Word>>> coverage_;
    mutable std::optional<std::map<std::pair<Short, Short>, int>> kerning_;
    mutable std::unordered_map<Short, GlyphMetrics> metrics_;
    mutable std::unordered_map<char32_t, Short> glyphs_;
    mutable std::optional<bool> positions_;       // has GPOS kerning
};
using DesignPtr = std::shared_ptr<const Design>;
DesignPtr design(const FacePtr& face, const std::vector<Axis>& axes = {});

// The families Windows always has and the host does not, drawn with the
// host's own interface fonts: Segoe UI and Consolas.
std::vector<FacePtr> interface_faces(std::u16string_view family);
// The face behind a font GDI realized, the host's interface fonts included.
FacePtr realized_face(const offscreen::fonts::Realized& font);
// The host face that draws a character the text's own font lacks.
FacePtr fallback_face(const Design& base, std::u16string_view text, std::u16string_view locale);

struct Glyphs {               // a positioned run, y down in DIPs
    DesignPtr design;
    unsigned simulations{};
    double em{};
    bool sideways{};
    std::vector<Short> glyphs;
    std::vector<Point> origins;
};
struct Bar { double left, top, right, bottom; };
struct Raster {
    int x{}, y{}, width{}, height{};
    std::vector<Byte> coverage;
};
// Coverage of runs and bars under `matrix` (DIPs to pixels), three times as
// wide when `triple`. An empty result has no area.
Raster rasterize(std::span<const Glyphs> runs, std::span<const Bar> bars, const Matrix& matrix, bool aliased,
                 bool triple = false);

inline double percent(unsigned stretch) {
    constexpr double table[]{100, 50, 62.5, 75, 87.5, 100, 112.5, 125, 150, 200};
    return table[std::min(stretch, 9u)];
}

} // namespace transmute::win64::dwrite
