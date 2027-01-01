#pragma once

#include "win64/gui/offscreen.hpp"
#include "win64/gui/sfnt.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Font faces by the names Windows programs use: the families installed on
// the host and the fonts a guest supplies itself. Host files and tables stay
// inside this module and its callers; only a guest font's own bytes are ever
// handed back to the guest, and descriptions of host faces that are made here.
namespace transmute::win64::offscreen {

struct PathElement {
    int kind{};               // 0 move, 1 line, 2 quadratic, 3 cubic, 4 close
    double x[3]{}, y[3]{};    // the control points then the end point
};

} // namespace transmute::win64::offscreen

namespace transmute::win64::offscreen::fonts {

struct File {
    std::vector<std::uint8_t> bytes;
};

struct Face {
    std::u16string family, style, full;
    std::u16string alias, full_alias;    // the same names in one more language
    unsigned units{2048}, weight{400}, width{5}, index{};
    bool italic{}, mono{}, symbol{};
    bool listed{true};
    int ascent{}, descent{}, external{}; // the GDI cell, from usWinAscent and usWinDescent
    int average{}, widest{};
    unsigned first{0x20}, last{0xffff};  // OS/2 character range
    unsigned selection{}, embedding{};
    std::array<std::uint8_t, 10> panose{};
    std::uint32_t unicode[4]{}, codepages[2]{};
    std::vector<std::uint8_t> device_metrics;  // VDMX
    const void* descriptor{};                  // CTFontDescriptorRef, retained
    std::shared_ptr<const File> file;          // null for a host face

    Face() = default;
    Face(const Face&) = delete;
    Face& operator=(const Face&) = delete;
    ~Face();

    std::vector<std::uint8_t> table(std::uint32_t tag) const;
    // The Windows character sets this face covers.
    std::vector<unsigned> charsets() const;
    bool covers(unsigned charset) const;
    unsigned glyphs() const;
};
using FacePtr = std::shared_ptr<const Face>;

// Changes whenever a guest font is added or removed.
std::uint64_t generation();

// Family names are interned so that a Style stays a small value. 0 is no name.
unsigned intern(std::u16string_view family);
std::u16string interned(unsigned id);

// Faces of one family, or the face with this full name, guest fonts first.
std::vector<FacePtr> faces(std::u16string_view family);
// What Windows substitutes for a family name that is not a real face, such
// as "MS Shell Dlg"; empty when there is no substitution.
std::u16string_view substitute(std::u16string_view family);
// Visit the faces of every family, sorted by name; false stops.
void each_family(const std::function<bool(const std::u16string&, const std::vector<FacePtr>&)>& visitor);

// Guest fonts. Bytes that hold no usable face give 0. A private font can be
// selected but is not enumerated.
struct Added { std::uint64_t token{}; unsigned faces{}; };
Added add(std::vector<std::uint8_t> bytes, bool listed, std::string key = {});
bool remove(std::uint64_t token);
bool remove(std::string_view key);
// Faces from bytes without making them selectable by name.
std::vector<FacePtr> load(std::shared_ptr<const File> file);

// GDI's view of one more face of the host, described by a CTFontDescriptorRef.
std::shared_ptr<Face> describe_host(const void* descriptor);
// The names each_family visits, and the faces of one of them. Asking for the
// names alone opens no font.
std::vector<std::u16string> family_names();
std::vector<FacePtr> family_faces(const std::u16string& name);

// One of the tables that describe a host face: names, metrics, characters and
// widths, made from what GDI reports. Empty for every other table.
std::vector<std::uint8_t> described_table(const FacePtr& face, std::uint32_t tag);
// The glyph for a byte in the encoding of a symbol font (a CTFontRef).
std::uint16_t symbol_glyph(const void* font, unsigned byte);

// A face at a size in device pixels.
struct Realized {
    const void* font{};   // CTFontRef including stretch and simulated slant
    FacePtr face;         // null for the host's own interface fonts
    int em{}, ascent{}, descent{}, external{}, average{}, widest{};
    double stretch{1};
    bool embolden{}, slanted{}, aliased{};

    ~Realized();
    struct Glyph { std::uint16_t id{}; int advance{}; };
    Glyph glyph(char32_t ch) const;      // id 0 when the face has none
    int advance(std::uint16_t id) const; // whole pixels, as GDI lays out text

private:
    struct CachedGlyph {
        std::uint16_t id{};
        std::int32_t advance{std::numeric_limits<std::int32_t>::min()};
        bool populated() const noexcept { return advance != std::numeric_limits<std::int32_t>::min(); }
    };
    static constexpr std::size_t page_size = 128;
    static constexpr std::size_t page_count = 0x500 / page_size;
    static constexpr std::size_t cache_limit = page_size * page_count;
    mutable std::array<CachedGlyph, page_size> ascii_{};
    mutable std::array<std::unique_ptr<std::array<CachedGlyph, page_size>>, page_count - 1> pages_{};
};
std::shared_ptr<const Realized> realize(const Style& style);
std::shared_ptr<const Realized> realize(const FacePtr& face, const Style& style);

// Text laid out on whole pixels relative to its start on the baseline.
struct Placed {
    const void* font;
    std::uint16_t id;
    int x, y;
};
struct Layout {
    std::shared_ptr<const Realized> face;
    std::vector<std::shared_ptr<const void>> keep; // fallback fonts
    std::vector<Placed> glyphs;
    std::vector<int> advances;  // per code unit, or per glyph index
    int width{}, height{};
};
// `steps` replaces the font's advance of each code unit; `indices` makes the
// text a row of glyph indices.
Layout layout(std::u16string_view text, const Style& style, std::span<const Size> steps = {}, bool indices = false);

// The outline of a placed glyph, y up from its own origin.
std::vector<PathElement> outline(const Placed& glyph);
// Text in a Windows code page. `units` receives the number of UTF-16 units
// complete after each byte, as an advance array for the bytes needs.
std::u16string decode(unsigned codepage, std::string_view bytes, std::vector<int>* units = nullptr);

} // namespace transmute::win64::offscreen::fonts
