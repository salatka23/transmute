#pragma once

// The parts of Uniscribe that need no font: scripts, items, and the
// arithmetic between characters, clusters and positions.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::uniscribe {

using Byte = std::uint8_t;
using Word = std::uint32_t;
using Short = std::uint16_t;

struct Analysis { // SCRIPT_ANALYSIS with its SCRIPT_STATE
    Short bits{}, state{};
    enum : Short { rtl = 0x400, layout_rtl = 0x800, logical = 0x4000, no_glyphs = 0x8000 };
    enum : Short { level_mask = 0x1f, override_direction = 0x20, digit_substitute = 0x100 };
    unsigned script() const { return bits & 0x3ff; }
    bool has(Short flag) const { return bits & flag; }
    unsigned level() const { return state & level_mask; }
};
struct Item { int position{}; Analysis analysis; };
static_assert(sizeof(Item) == 8);
struct Control { // SCRIPT_CONTROL
    Word bits{};
    unsigned language() const { return bits & 0xffff; }
    bool context_digits() const { return bits & 0x10000; }
    bool merge_neutral() const { return bits & 0x1000000; }
};

struct Kind { // what one eScript value stands for
    Word tag{};                 // OpenType script, first letter lowest
    Short language{};
    Byte charset{1};
    bool numeric{}, complex{}, breaking{}, caret{}, control{}, private_use{}, ambiguous{};
    char16_t zero{};            // of the digits this numeric script writes
};
const std::vector<Kind>& kinds();
enum : Short { digits = 1, superscripts, controls, punctuation, marks, private_letters, surrogates };

// `full` runs the bidirectional algorithm; otherwise only characters decide.
std::vector<Item> itemize(std::u16string_view text, bool full, Control control, Analysis state);
// A Kind; `inherits` is a mark of the script before it, `joins` a space
// that also takes the script after it.
constexpr unsigned joins = ~0u, inherits = joins - 1;
unsigned kind_of(char32_t ch);

// The language's own digits, 0 when it writes European ones.
char16_t national_zero(unsigned language);

// Visual order of runs from their levels.
std::vector<int> visual_order(std::span<const Byte> levels); // visual to logical

struct Attribute { // SCRIPT_VISATTR
    enum : Short { justification = 0xf, cluster_start = 0x10, diacritic = 0x20, zero_width = 0x40 };
};

// One shaped item as the caller passes it back.
struct Placed {
    std::span<const Short> clusters;    // per character
    std::span<const int> advances;      // per glyph
    Analysis analysis;
    bool descending() const { return analysis.has(Analysis::rtl) && !analysis.has(Analysis::logical); }
    bool caret() const { return analysis.script() < kinds().size() && kinds()[analysis.script()].caret; }
    int width() const;
    int x_of(int character, bool trailing) const;
    struct Hit { int character, trailing; };
    Hit hit(int x) const;
};
std::vector<int> logical_widths(const Placed& run, std::span<const Short> attributes);

} // namespace transmute::win64::uniscribe
