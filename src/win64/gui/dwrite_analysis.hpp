#pragma once

// Text analysis: scripts, line breaks, bidirectional levels and shaping,
// for IDWriteTextAnalyzer and for the layout engine.

#include "win64/gui/dwrite_fonts.hpp"

namespace transmute::win64::dwrite {

struct ScriptAnalysis { Short script{}, padding{}; Word shapes{}; }; // DWRITE_SCRIPT_ANALYSIS
static_assert(sizeof(ScriptAnalysis) == 8);
struct ScriptRun { std::size_t start, length; ScriptAnalysis analysis; };
std::vector<ScriptRun> itemize(std::u16string_view text);
constexpr Short common_script = 1, arabic_script = 3;

// DWRITE_LINE_BREAKPOINT: before in bits 0-1, after in 2-3, white space in
// bit 4 and a soft hyphen in bit 5.
enum : Byte { may_break = 1, no_break = 2, must_break = 3 };
std::vector<Byte> breakpoints(std::u16string_view text);
inline unsigned before(Byte b) { return b & 3; }
inline unsigned after(Byte b) { return b >> 2 & 3; }
constexpr Byte space_mark = 0x10, hyphen_mark = 0x20;

class NumberSubstitution final : public Object {
public:
    Word mode;
    char16_t zero{};            // of the locale's own digits; 0 when they are European
    bool ignore_override;
    NumberSubstitution(Host& h, Word method, std::u16string_view locale, bool ignore);
    Va method(Call&, unsigned, unsigned) override { return unsupported; }
    std::u16string apply(std::u16string_view text, Short script) const;
};
Word create_number_substitution(Host& h, Call& c);

struct FeatureRange { std::size_t length; std::vector<Feature> features; };

// Shaped glyphs with the properties the interface reports.
struct Run {
    Shaped shaped;
    std::vector<Short> text_properties, glyph_properties;
};
enum : Short { justification_mask = 0xf, cluster_start = 0x10, diacritic = 0x20, zero_width = 0x40 };
Run shape_text(const Design& d, std::u16string_view text, bool sideways, bool rtl, Short script,
               std::u16string_view locale, std::span<const FeatureRange> features,
               const NumberSubstitution* digits = nullptr);

// Character spacing of whole clusters. `clusters` maps text to glyphs.
void space_clusters(float leading, float trailing, float minimum, std::span<const Short> clusters,
                    std::span<const Short> properties, std::vector<float>& advances, std::vector<Offset>& offsets);

Ptr<Object> make_analyzer(Host& h);

// Text and its attributes as a guest's IDWriteTextAnalysisSource gives them.
std::u16string source_text(Host& h, Call& c, Va source, Word position, Word length);
std::u16string source_locale(Host& h, Call& c, Va source, Word position);

} // namespace transmute::win64::dwrite
