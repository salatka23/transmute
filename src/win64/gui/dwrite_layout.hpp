#pragma once

// Text formats, paragraph layout, typography, trimming signs and font
// fallback. Layout is computed when first asked for and kept until a
// property changes.

#include "win64/gui/dwrite_analysis.hpp"

namespace transmute::win64::dwrite {

// A COM reference several ranges can share.
using Shared = std::shared_ptr<Com>;
inline Va address_of(const Shared& s) { return s ? s->get() : 0; }
Shared share(Host& h, Call& c, Va object);

struct Trimming { Word granularity{}, delimiter{}, count{}; };
struct LineSpacing { Word method{}; float height{}, baseline{}, leading{}; Word gap{}; };

struct Settings { // what a text format holds and a layout starts from
    Shared collection;              // null for the system's
    Word model{model_wws};
    std::u16string family, locale;
    Word weight{400}, style{}, stretch{5};
    float size{};
    Word text_alignment{}, paragraph_alignment{}, wrapping{}, reading{}, flow{};
    float tab{};
    Trimming trimming;
    Shared sign;
    LineSpacing spacing;
    Word vertical{}, optical{}, automatic_axes{};
    bool wrap_last_line{true};
    Shared fallback;
    std::vector<Axis> axes;
};

class Typography final : public Object {
public:
    std::vector<Feature> features;
    explicit Typography(Host& h);
    Va method(Call& c, unsigned facet, unsigned slot) override;
};

class TextFormat final : public Object {
public:
    Pin<Factory> factory;
    Settings settings;
    TextFormat(Host& h, Factory& f, Settings s);
    ~TextFormat() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
Ptr<TextFormat> create_format(Host& h, Call& c, Factory& f, Settings s);

// Values over text positions 0..2^32-2, as runs of equal values.
template<class T> class Ranges {
    T base_;
    // Strictly sorted transitions at positions > 0; empty for uniform ranges.
    std::vector<std::pair<Word, T>> extra_;
    static bool same(const T& a, const T& b) {
        if constexpr (std::is_same_v<T, Shared>) return address_of(a) == address_of(b);
        else return a == b;
    }
    auto upper(Word position) const {
        return std::upper_bound(extra_.begin(), extra_.end(), position,
                                [](Word p, const std::pair<Word, T>& e) { return p < e.first; });
    }
    auto lower(Word position) {
        return std::lower_bound(extra_.begin(), extra_.end(), position,
                                [](const std::pair<Word, T>& e, Word p) { return e.first < p; });
    }
public:
    explicit Ranges(T value) : base_(std::move(value)) {}
    const T& operator[](Word position) const {
        if (extra_.empty() || position < extra_.front().first) return base_;
        return std::prev(upper(position))->second;
    }
    Word next(Word position) const {
        if (extra_.empty()) return ~0u;
        const auto it = upper(position);
        return it == extra_.end() ? ~0u : it->first;
    }
    Range range(Word position) const {
        if (extra_.empty()) return {0, ~0u};
        const auto it = upper(position);
        const Word first = it == extra_.begin() ? 0 : std::prev(it)->first;
        const Word end = it == extra_.end() ? ~0u : it->first;
        return {first, end - first};
    }
    void set(Word start, Word length, const T& value) {
        if (!length) return;
        const auto end = start + length;
        std::optional<T> after;
        if (end != ~0u) after.emplace((*this)[end]);
        if (start == 0) {
            base_ = value;
            const auto to = end == ~0u ? extra_.end() : lower(end);
            extra_.erase(extra_.begin(), to);
        } else {
            const auto from = lower(start);
            const auto to = end == ~0u ? extra_.end() : lower(end);
            const auto at = extra_.erase(from, to);
            extra_.emplace(at, start, value);
        }
        if (end != ~0u) {
            const auto it = lower(end);
            if (it != extra_.end() && it->first == end) it->second = std::move(*after);
            else extra_.emplace(it, end, std::move(*after));
        }
        auto merge_at = [&](Word edge) {
            if (edge == 0 || edge == ~0u) return;
            const auto it = lower(edge);
            if (it == extra_.end() || it->first != edge) return;
            const T& prev = it == extra_.begin() ? base_ : std::prev(it)->second;
            if (same(prev, it->second)) extra_.erase(it);
        };
        merge_at(end);
        merge_at(start);
    }
};

struct InlineMetrics { float width{}, height{}, baseline{}; Word sideways{}; };
struct Overhang { float left{}, top{}, right{}, bottom{}; };

class TextLayout final : public Object {
public:
    struct Spacing { float leading{}, trailing{}, minimum{}; bool operator==(const Spacing&) const = default; };
    struct Gdi { bool on{}, natural{}; float pixels{1}; Matrix transform; };

    struct Part { // one shaped run, control characters, a line end or an object
        enum Kind { text, hidden, newline, hyphen, object } kind;
        std::size_t start{}, length{};
        Byte level{};
        Pin<FontFace> face;
        float em{}, above{}, below{};
        std::u16string locale;
        std::vector<Short> glyphs, clusters;
        std::vector<float> advances;
        std::vector<Offset> offsets;
        Shared item;
        InlineMetrics metrics;
        bool rtl() const { return level & 1; }
    };
    struct Cluster {
        std::size_t start{}, length{}, part{}, glyph{}, glyph_end{};
        float width{};
        bool wraps{}, space{}, newline{}, hyphen{}, tab{};
    };
    struct Line {
        std::size_t first{}, last{};        // clusters
        std::size_t kept{}, tail{};         // [first, kept) and [tail, last) stay when trimmed
        std::size_t start{}, length{};      // text
        std::size_t trailing{}, newline{};
        float width{}, full{}, height{}, baseline{}, top{};
        float left{}, sign_left{}, sign_width{};
        bool trimmed{}, sign{};
        std::vector<float> x, widths;       // of each cluster, with alignment applied
        std::vector<std::size_t> order;     // visual position of each cluster
        std::vector<Byte> levels;
    };
    struct Result {
        std::vector<Part> parts;
        std::vector<Cluster> clusters;
        std::vector<Line> lines;
        std::vector<Byte> levels;
        float left{}, top{}, width{}, full{}, height{};
        unsigned depth{1};
        std::shared_ptr<Block> text;        // guest copy the renderer sees
    };

    Pin<Factory> factory;
    std::u16string text;
    Settings settings;
    Gdi gdi;
    float max_width, max_height;
    Ranges<Shared> collection;
    Ranges<std::u16string> family, locale;
    Ranges<Word> weight, style, stretch;
    Ranges<float> size;
    Ranges<bool> underline{false}, strike{false}, kerning{false};
    Ranges<Shared> effect{Shared()}, item{Shared()}, typography{Shared()};
    Ranges<Spacing> spacing{Spacing{}};
    Ranges<std::vector<Axis>> axes;

    TextLayout(Host& h, Factory& f, std::u16string text, const Settings& s, float width, float height, Gdi gdi);
    ~TextLayout() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;

    std::shared_ptr<const Result> result(Call& c);
    // Everything drawn at `origin` through an IDWriteTextRenderer.
    Word draw(Call& c, Va context, Va renderer, Point origin);

private:
    std::shared_ptr<const Result> result_;
    Va layout_method(Call& c, unsigned slot);
    void shape(Call& c, Result& r);
    Pin<FontFace> face(Call& c, Word position);
    void measure(Part& p) const;
    void lines(Call& c, Result& r);
    void place(Result& r, Line& line);
    Word hit_point(Call& c);
    Word hit_position(Call& c);
    Word hit_range(Call& c);
    Overhang overhang(Call& c);
};
const Settings* settings_of(Host& h, Va format);
Ptr<TextLayout> create_layout(Host& h, Call& c, Factory& f, Va text, Word length, Va format, float width, float height,
                              TextLayout::Gdi gdi);
Ptr<Object> make_ellipsis(Host& h, Call& c, Factory& f, Va format);

// ---------------------------------------------------------------- fallback

struct Mapped { std::size_t length{}; std::optional<Instance> font; float scale{1}; };
class FontFallback final : public Object {
public:
    struct Mapping {
        std::vector<Range> ranges;  // first and last character
        std::vector<std::u16string> families;
        Shared collection;
        std::u16string locale;
        float scale;
    };
    Ptr<Factory> visible;           // for one a program built
    Pin<Factory> factory;
    std::vector<Mapping> mappings;
    bool system;                    // ends with the system's own choice
    FontFallback(Host& h, Factory& f, std::vector<Mapping> m, bool system);
    ~FontFallback() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
    // The font for the start of `text`, trying `base` first.
    Mapped map(Call& c, std::u16string_view text, std::u16string_view locale, const std::optional<Instance>& base,
               const Wanted& wanted);
};
Ptr<FontFallback> system_fallback(Host& h, Factory& f);
Ptr<Object> make_fallback_builder(Host& h, Factory& f);
// The nearest font of a family in a collection, ours or a program's own;
// address 0 is the system collection.
std::optional<Instance> find_font(Host& h, Call& c, Factory& f, Va collection, Word model, std::u16string_view family,
                                  const Wanted& wanted);
// Fonts for characters a font lacks.
std::optional<Instance> host_fallback(const Design& base, std::u16string_view character, std::u16string_view locale,
                                      const Wanted& wanted);

} // namespace transmute::win64::dwrite
