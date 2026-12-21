#include "win64/gui/dwrite.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/dwrite_interop.hpp"
#include "win64/runtime/vm.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <utility>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Short = std::uint16_t;
using Name = std::string_view;
constexpr Word invalid = 0x80070057u, bad_pointer = 0x80004003u, no_interface = 0x80004002u;
constexpr Word unsupported = 0x80004001u, no_memory = 0x8007000eu, insufficient = 0x8007007au;
constexpr Word max_units = 1 << 20;
struct Failure { Word code; };

struct Guid {
    Word first;
    Short second, third;
    std::array<std::uint8_t, 8> tail;
    bool operator==(const Guid&) const = default;
};
constexpr Guid unknown{0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
enum Kind : unsigned { Factory, Format, Layout };
constexpr Guid identity[]{
    {0xb859ee5a,0xd838,0x4b5b,{0xa2,0xe8,0x1a,0xdc,0x7d,0x93,0xdb,0x48}},
    {0x9c906818,0x31d7,0x4fd3,{0xa1,0x51,0x7c,0x5e,0x22,0x5d,0xb5,0x5a}},
    {0x53737037,0x6d14,0x410b,{0x9b,0xfe,0x0b,0x18,0x2b,0xb7,0x09,0x61}}
};

struct Metrics {
    float left{}, top{}, width{}, full{}, height{}, box_width{}, box_height{};
    Word depth{1}, lines{};
};
struct LineMetrics {
    Word length{}, whitespace{}, newline{};
    float height{}, baseline{};
    Word trimmed{};
};
struct Cluster { float width; Short length, flags; };
struct Hit {
    Word start{}, length{};
    float x{}, y{}, width{}, height{};
    Word level{}, text{1}, trimmed{};
};
static_assert(sizeof(Guid) == 16 && sizeof(Metrics) == 36 && sizeof(LineMetrics) == 24);
static_assert(sizeof(Cluster) == 8 && sizeof(Hit) == 36);

template<class T> struct Ref {
    T value;
    explicit Ref(T pointer) : value(pointer) {
        if (!pointer) throw Failure{no_memory};
    }
    Ref(Ref&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Ref(const Ref&) = delete;
    ~Ref() { if (value) CFRelease(value); }
};

struct FormatData {
    std::u16string family, locale;
    Word weight{}, style{}, stretch{}, alignment{}, paragraph{}, wrapping{}, direction{};
    float size{}, tab{}, spacing{}, baseline{};
};

NSString* string(std::u16string_view text) {
    return [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(text.data())
                                          length:text.size()];
}

CTFontRef make_font(const FormatData& f) {
    auto base = CTFontCreateWithName((__bridge CFStringRef)string(f.family), f.size, nullptr);
    if (!base) return nullptr;
    CTFontSymbolicTraits traits{};
    if (f.weight >= 600) traits |= kCTFontBoldTrait;
    if (f.style) traits |= kCTFontItalicTrait;
    if (f.stretch && f.stretch < 5) traits |= kCTFontCondensedTrait;
    if (f.stretch > 5) traits |= kCTFontExpandedTrait;
    if (traits) {
        if (auto alt = CTFontCreateCopyWithSymbolicTraits(base, f.size, nullptr, traits, traits)) {
            CFRelease(base);
            return alt;
        }
    }
    return base;
}

struct Row {
    Word start{}, first_hit{}, end_hit{};
    float x{}, y{}, width{}, full{}, tail{};
    LineMetrics metrics{};
    CTLineRef line{};
    Row() = default;
    Row(const Row&) = delete;
    ~Row() { if (line) CFRelease(line); }
};

struct Shaped {
    Metrics metrics;
    std::vector<std::unique_ptr<Row>> rows;
    std::vector<Cluster> clusters;
    std::vector<Hit> hits;

    static bool newline(char16_t ch) {
        return ch == u'\r' || ch == u'\n' || ch == 0x2028 || ch == 0x2029;
    }

    // Index everything in UTF-16 code units. Surrogate pairs, combining
    // marks and composed emoji must advance and hit-test as single clusters.
    void shape_row(Row& row, NSString* text, Word end, Word line_break, CTTypesetterRef typesetter,
                   CTFontRef font, const FormatData& format, std::span<const std::uint8_t> breaks) {
        const auto start = row.start;
        auto& m = row.metrics;
        m.newline = line_break;
        m.length = end - start + line_break;
        auto* spaces = [NSCharacterSet whitespaceCharacterSet];
        Word trimmed = end;
        while (trimmed > start && [spaces characterIsMember:[text characterAtIndex:trimmed-1]]) --trimmed;
        m.whitespace = end - trimmed + line_break;
        CGFloat ascent = CTFontGetAscent(font), descent = CTFontGetDescent(font);
        CGFloat leading = CTFontGetLeading(font);
        if (end > start) {
            row.line = CTTypesetterCreateLine(typesetter, CFRangeMake(start, end - start));
            if (!row.line) throw Failure{no_memory};
            row.full = float(CTLineGetTypographicBounds(row.line, &ascent, &descent, &leading));
            row.width = std::max(0.f, row.full - float(CTLineGetTrailingWhitespaceWidth(row.line)));
        }
        m.height = format.spacing ? format.spacing : std::max(1.f, float(ascent + descent + leading));
        m.baseline = format.spacing ? format.baseline : float(ascent);
        float remaining = metrics.box_width - row.width;
        if (format.alignment == 2) row.x = remaining / 2;
        else if (format.alignment != format.direction) row.x = remaining;
        row.y = metrics.height;
        metrics.width = std::max(metrics.width, row.width);
        metrics.full = std::max(metrics.full, row.full);
        metrics.left = rows.empty() ? row.x : std::min(metrics.left, row.x);
        metrics.height += m.height;
        row.first_hit = Word(hits.size());
        for (auto index = start; index < end;) {
            const auto next = std::min<Word>(end, Word(NSMaxRange([text rangeOfComposedCharacterSequenceAtIndex:index])));
            if (next <= index || next - index > 65535) throw Failure{invalid};
            const auto first = float(CTLineGetOffsetForStringIndex(row.line, index, nullptr));
            const auto last = float(CTLineGetOffsetForStringIndex(row.line, next, nullptr));
            const auto ch = [text characterAtIndex:index];
            const bool rtl = first > last;
            const bool space = [spaces characterIsMember:ch];
            const bool soft = ch == 0xad;
            const bool can_wrap = breaks[next];
            const float advance = std::abs(last - first);
            Short flags = (can_wrap ? 1 : 0) | (space ? 2 : 0) | (soft ? 8 : 0) | (rtl ? 16 : 0);
            clusters.push_back({advance, Short(next-index), flags});
            hits.push_back({index, next-index, row.x + std::min(first, last), row.y, advance, m.height, rtl});
            if (rtl) metrics.depth = 2;
            index = next;
        }
        // A logical line end can be the visual left edge in RTL text.
        row.tail = row.x + (row.line ? float(CTLineGetOffsetForStringIndex(row.line, end, nullptr)) : 0.f);
        if (line_break) {
            clusters.push_back({0, Short(line_break), 7});
            hits.push_back({end, line_break, row.tail, row.y, 0, m.height, format.direction});
        }
        row.end_hit = Word(hits.size());
    }

    Shaped(const FormatData& f, std::u16string_view input, float width, float height) {
        metrics.box_width = width;
        metrics.box_height = height;
        Ref font(make_font(f));
        auto direction = f.direction ? kCTWritingDirectionRightToLeft : kCTWritingDirectionLeftToRight;
        CGFloat tab = f.tab;
        const CTParagraphStyleSetting options[]{
            {kCTParagraphStyleSpecifierBaseWritingDirection, sizeof(direction), &direction},
            {kCTParagraphStyleSpecifierDefaultTabInterval, sizeof(tab), &tab}
        };
        Ref paragraph(CTParagraphStyleCreate(options, std::size(options)));
        NSString* text = string(input);
        auto* attributes = @{
            (__bridge id)kCTFontAttributeName: (__bridge id)font.value,
            (__bridge id)kCTLanguageAttributeName: string(f.locale),
            (__bridge id)kCTParagraphStyleAttributeName: (__bridge id)paragraph.value,
            (__bridge id)kCTForegroundColorFromContextAttributeName: @YES
        };
        auto* attributed = [[NSAttributedString alloc] initWithString:text attributes:attributes];
        Ref typesetter(CTTypesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attributed));
        // Use Unicode line-break opportunities, independent of the current
        // width. Emergency breaks must not split words in DetermineMinWidth.
        std::vector<std::uint8_t> breaks(input.size() + 1);
        Ref tokenizer(CFStringTokenizerCreate(nullptr, (__bridge CFStringRef)text,
                      CFRangeMake(0, text.length), kCFStringTokenizerUnitLineBreak, nullptr));
        while (CFStringTokenizerAdvanceToNextToken(tokenizer.value)) {
            auto token = CFStringTokenizerGetCurrentTokenRange(tokenizer.value);
            breaks[token.location + token.length] = 1;
        }
        Word start{};
        for (;;) {
            Word end = start;
            while (end < input.size() && !newline(input[end])) ++end;
            breaks[end] = 1;
            Word br = end == input.size() ? 0 : input[end] == u'\r' &&
                      end + 1 < input.size() && input[end+1] == u'\n' ? 2 : 1;
            do {
                if (rows.size() >= 32768) throw Failure{no_memory};
                Word stop = end;
                if (start < end && f.wrapping != 1) {
                    const auto fit = f.wrapping == 4 ?
                        CTTypesetterSuggestClusterBreak(typesetter.value, start, width) :
                        CTTypesetterSuggestLineBreak(typesetter.value, start, width);
                    Word minimum = Word(NSMaxRange([text rangeOfComposedCharacterSequenceAtIndex:start]));
                    stop = std::min(end, std::max(minimum, start + Word(std::max<CFIndex>(0, fit))));
                    if (f.wrapping == 3)
                        while (stop < end && !breaks[stop]) ++stop;
                }
                auto row = std::make_unique<Row>();
                row->start = start;
                shape_row(*row, text, stop, stop == end ? br : 0, typesetter.value, font.value, f, breaks);
                rows.push_back(std::move(row));
                start = stop;
            } while (start < end);
            if (!br) break;
            start += br;
        }
        metrics.lines = Word(rows.size());
        if (f.paragraph) metrics.top = (height - metrics.height) / (f.paragraph == 2 ? 2 : 1);
        for (auto& row : rows) row->y += metrics.top;
        for (auto& hit : hits) hit.y += metrics.top;
    }

    Hit at(Word position) const {
        auto slot = std::ranges::lower_bound(hits, position, {}, [](const Hit& h) {
            return h.start + h.length - 1;
        });
        if (slot != hits.end()) return *slot;
        const auto& row = *rows.back();
        return {row.start + row.metrics.length, 0, row.tail, row.y, 0, row.metrics.height};
    }

    Hit pick(float x, float y, Word& trailing, Word& inside) const {
        auto line = std::ranges::find_if(rows, [&](const auto& r) { return r->y + r->metrics.height > y; });
        const auto& row = *(line == rows.end() ? rows.back() : *line);
        Hit best{row.start, 0, row.x, row.y, 0, row.metrics.height};
        auto distance = std::numeric_limits<float>::max();
        for (Word i = row.first_hit; i < row.end_hit; ++i) {
            const auto& hit = hits[i];
            auto gap = std::max({hit.x - x, x - hit.x - hit.width, 0.f});
            if (gap < distance) { distance = gap; best = hit; }
            if (x >= hit.x && x < hit.x + hit.width) { best = hit; break; }
        }
        inside = x >= best.x && x < best.x + best.width && y >= best.y && y < best.y + best.height;
        trailing = best.width && ((x >= best.x + best.width / 2) != bool(best.level & 1));
        return best;
    }

    std::vector<Hit> range(Word start, Word length, float x, float y) const {
        const auto end = Va(start) + length;
        std::vector<Hit> result;
        if (!length) return result;
        for (const auto& hit : hits) {
            if (hit.start + hit.length <= start) continue;
            if (hit.start >= end) break;
            if (!result.empty() && result.back().y == hit.y && result.back().level == hit.level) {
                auto& box = result.back();
                const auto right = std::max(box.x + box.width, hit.x + hit.width);
                box.x = std::min(box.x, hit.x);
                box.width = right - box.x;
                box.length += hit.length;
            } else result.push_back(hit);
        }
        for (auto& box : result) { box.x += x; box.y += y; }
        return result;
    }

    CGRect ink_bounds() const;
    DirectWrite::Mask rasterize(float scale) const;
};

CGRect Shaped::ink_bounds() const {
    CGRect ink = CGRectNull;
    for (const auto& row : rows) {
        if (!row->line) continue;
        auto r = CTLineGetBoundsWithOptions(row->line, kCTLineBoundsUseGlyphPathBounds);
        if (CGRectIsEmpty(r)) continue;
        r.origin.x += row->x;
        r.origin.y = row->y + row->metrics.baseline - CGRectGetMaxY(r);
        ink = CGRectUnion(ink, r);
    }
    return ink;
}

DirectWrite::Mask Shaped::rasterize(float scale) const {
    if (!(scale > 0) || scale > 64) throw Failure{invalid};
    DirectWrite::Mask out;
    const auto& first = *rows.front();
    out.baseline = (first.y + first.metrics.baseline) * scale;
    out.advance = rows.back()->full * scale;
    out.layout_width = metrics.box_width * scale;
    out.layout_height = metrics.box_height * scale;
    const auto ink = ink_bounds();
    if (CGRectIsEmpty(ink)) return out;
    auto left = std::floor(CGRectGetMinX(ink) * scale) - 1;
    auto top = std::floor(CGRectGetMinY(ink) * scale) - 1;
    auto width = std::ceil(CGRectGetMaxX(ink) * scale) - left + 1;
    auto height = std::ceil(CGRectGetMaxY(ink) * scale) - top + 1;
    if (!(std::abs(left) < 1e9 && std::abs(top) < 1e9 && width > 0 && width <= 16384 &&
          height > 0 && height <= 16384 && width * height <= (16u << 20))) throw Failure{no_memory};
    out.x = int(left);
    out.y = int(top);
    out.width = int(width);
    out.height = int(height);
    out.coverage.resize(out.width * out.height);
    Ref space(CGColorSpaceCreateDeviceGray());
    Ref context(CGBitmapContextCreate(out.coverage.data(), out.width, out.height, 8, out.width,
                                      space.value, kCGImageAlphaNone));
    CGContextSetGrayFillColor(context.value, 1, 1);
    CGContextSetShouldSmoothFonts(context.value, false);
    CGContextScaleCTM(context.value, scale, scale);
    for (const auto& row : rows) {
        if (!row->line) continue;
        CGContextSetTextMatrix(context.value, CGAffineTransformIdentity);
        CGContextSetTextPosition(context.value, row->x - left / scale,
                                 (top + height) / scale - row->y - row->metrics.baseline);
        CTLineDraw(row->line, context.value);
    }
    CGContextFlush(context.value);
    return out;
}

struct Object {
    Kind kind{};
    Word refs{1};
    FormatData format;
    std::u16string text;
    float width{}, height{};
    std::unique_ptr<Shaped> cached;

    Shaped& shape() {
        if (kind != Layout) throw Failure{invalid};
        if (!cached) cached = std::make_unique<Shaped>(format, text, width, height);
        return *cached;
    }
};

float number(Call& c, unsigned i) {
    auto value = c.fp<float>(i);
    if (!std::isfinite(value)) throw Failure{invalid};
    return value;
}

template<class T> void put(Call& c, unsigned i, T value) {
    if (!c.arg(i)) throw Failure{bad_pointer};
    c.memory.write(c.arg(i), value);
}

template<class T> Word array_out(Call& c, unsigned i, const std::vector<T>& values) {
    auto capacity = Word(c.arg(i+1));
    put(c, i+2, Word(values.size()));
    const auto copied = std::min<std::size_t>(capacity, values.size());
    if (copied) {
        if (!c.arg(i)) return bad_pointer;
        c.memory.write(c.arg(i), values.data(), copied * sizeof(T));
    }
    return capacity < values.size() ? insufficient : 0;
}

Word name_out(Call& c, unsigned i, const std::u16string& text) {
    if (Word(c.arg(i+1)) <= text.size()) return insufficient;
    if (!c.arg(i)) return bad_pointer;
    c.memory.write(c.arg(i), text.c_str(), (text.size() + 1) * sizeof(char16_t));
    return 0;
}

Word format_method(Call& c, Object& o, Word slot) {
    auto& f = o.format;
    auto set = [&](Word& field, Word maximum) {
        auto value = Word(c.arg(1));
        if (value > maximum) return invalid;
        field = value;
        o.cached.reset();
        return 0u;
    };
    switch (slot) {
    case 3: return set(f.alignment, 2);
    case 4: return set(f.paragraph, 2);
    case 5: return set(f.wrapping, 4);
    case 6: return set(f.direction, 1);
    case 7: return Word(c.arg(1)) ? unsupported : 0;
    case 8: {
        float tab = number(c, 1);
        if (tab <= 0) return invalid;
        f.tab = tab;
        o.cached.reset();
        return 0;
    }
    case 10: {
        auto method = Word(c.arg(1));
        if (method > 1) return invalid;
        auto height = method ? number(c, 2) : 0.f;
        auto base = method ? number(c, 3) : 0.f;
        if ((method && height <= 0) || base < 0) return invalid;
        f.spacing = height;
        f.baseline = base;
        o.cached.reset();
        return 0;
    }
    case 11: return f.alignment;
    case 12: return f.paragraph;
    case 13: return f.wrapping;
    case 14: return f.direction;
    case 15: return 0; // top-to-bottom flow
    case 16: c.return_float(f.tab); return 0;
    case 18:
        put(c, 1, Word(f.spacing != 0));
        put(c, 2, f.spacing);
        put(c, 3, f.baseline);
        return 0;
    case 20: return Word(f.family.size());
    case 21: return name_out(c, 1, f.family);
    case 22: return f.weight;
    case 23: return f.style;
    case 24: return f.stretch;
    case 25: c.return_float(f.size); return 0;
    case 26: return Word(f.locale.size());
    case 27: return name_out(c, 1, f.locale);
    default: return unsupported;
    }
}

Word layout_method(Call& c, Object& o, Word slot) {
    if (slot == 28 || slot == 29) {
        auto value = number(c, 1);
        if (value < 0) return invalid;
        (slot == 28 ? o.width : o.height) = value;
        o.cached.reset();
        return 0;
    }
    if (slot == 42 || slot == 43) {
        c.return_float(slot == 42 ? o.width : o.height);
        return 0;
    }
    if (slot >= 45 && slot <= 57) {
        // This revision has one format run covering all text positions.
        // Querying an optional range therefore returns the entire run.
        auto& f = o.format;
        const auto which = slot == 46 || slot == 57 ? 4u : 3u;
        if (c.arg(which)) c.memory.write(c.arg(which), Va(o.text.size()) << 32);
        switch (slot) {
        case 45: put(c, 2, Word(f.family.size())); break;
        case 46: return name_out(c, 2, f.family);
        case 47: put(c, 2, f.weight); break;
        case 48: put(c, 2, f.style); break;
        case 49: put(c, 2, f.stretch); break;
        case 50: put(c, 2, f.size); break;
        case 51: case 52: put(c, 2, 0u); break;
        case 53: case 54: case 55: put(c, 2, Va{}); break;
        case 56: put(c, 2, Word(f.locale.size())); break;
        case 57: return name_out(c, 2, f.locale);
        }
        return 0;
    }
    if (slot < 59) return unsupported;
    auto& shaped = o.shape();
    switch (slot) {
    case 59: {
        std::vector<LineMetrics> lines;
        for (const auto& row : shaped.rows) lines.push_back(row->metrics);
        return array_out(c, 1, lines);
    }
    case 60: put(c, 1, shaped.metrics); return 0;
    case 61: {
        const auto ink = shaped.ink_bounds();
        std::array<float, 4> overhang{};
        if (!CGRectIsEmpty(ink))
            overhang = {-float(CGRectGetMinX(ink)), -float(CGRectGetMinY(ink)),
                        float(CGRectGetMaxX(ink)) - o.width, float(CGRectGetMaxY(ink)) - o.height};
        put(c, 1, overhang);
        return 0;
    }
    case 62: return array_out(c, 1, shaped.clusters);
    case 63: {
        float minimum{}, word{}, spaces{};
        for (const auto& cluster : shaped.clusters) {
            if (cluster.flags & 2) spaces += cluster.width;
            else {
                word += spaces + cluster.width;
                spaces = 0;
            }
            if (cluster.flags & 1) {
                minimum = std::max(minimum, word);
                word = spaces = 0;
            }
        }
        put(c, 1, std::max(minimum, word));
        return 0;
    }
    case 64: {
        Word trailing{}, inside{};
        const auto hit = shaped.pick(number(c, 1), number(c, 2), trailing, inside);
        put(c, 3, trailing);
        put(c, 4, inside);
        put(c, 5, hit);
        return 0;
    }
    case 65: {
        const auto hit = shaped.at(Word(c.arg(1)));
        auto trailing = (Word(c.arg(2)) != 0) != bool(hit.level & 1);
        put(c, 3, hit.x + (trailing ? hit.width : 0.f));
        put(c, 4, hit.y);
        put(c, 5, hit);
        return 0;
    }
    case 66:
        return array_out(c, 5, shaped.range(Word(c.arg(1)), Word(c.arg(2)), number(c, 3), number(c, 4)));
    default: return unsupported;
    }
}

constexpr Name tags[]{"DWrite.Factory.", "DWrite.Format.", "DWrite.Layout."};
constexpr unsigned slots[]{24, 28, 67};

} // namespace

struct DirectWrite::Impl {
    Memory& memory;
    VirtualMemory& vm;
    RegisterService service;
    mutable std::mutex mutex;
    std::map<Va, Object> objects;
    std::array<Va, 3> tables{};
    Va shared{};
    dwrite::Interop interop;

    Impl(Memory& m, VirtualMemory& v) : memory(m), vm(v), interop(m, v) {}
    ~Impl() {
        for (const auto& [address, object] : objects) vm.release(address);
        for (auto table : tables) if (table) vm.release(table);
    }

    Va allocate(std::size_t bytes) {
        auto address = vm.allocate(bytes, true);
        if (!address) throw Failure{no_memory};
        return address;
    }

    Va table(Kind kind) {
        if (tables[kind]) return tables[kind];
        if (!service) throw Failure{unsupported};
        std::vector<Va> methods;
        for (unsigned i = 0; i < slots[kind]; ++i)
            methods.push_back(service(std::string(tags[kind]) + std::to_string(i)));
        auto bytes = methods.size() * sizeof(Va);
        auto address = allocate(bytes);
        memory.write(address, methods.data(), bytes);
        return tables[kind] = address;
    }

    Va create(Object object) {
        const auto methods = table(object.kind);
        auto address = allocate(sizeof(Va));
        try {
            memory.write(address, methods);
            if (!objects.emplace(address, std::move(object)).second) throw Failure{invalid};
            return address;
        } catch (...) {
            vm.release(address);
            throw;
        }
    }

    Object& get(Va address) {
        auto it = objects.find(address);
        if (it == objects.end()) throw Failure{invalid};
        return it->second;
    }

    Word factory(Call& c) {
        put(c, 2, Va{});
        auto type = Word(c.arg(0));
        if (type > 1) return invalid;
        if (!c.arg(1)) return bad_pointer;
        auto guid = memory.read<Guid>(c.arg(1));
        if (guid != identity[Factory] && guid != unknown) return no_interface;
        Va object = type ? 0 : shared;
        if (object) ++get(object).refs;
        else {
            object = create(Object{});
            if (!type) shared = object;
        }
        put(c, 2, object);
        return 0;
    }

    Word make_format(Call& c) {
        put(c, 8, Va{});
        if (!c.arg(1) || !c.arg(7)) return bad_pointer;
        if (c.arg(2)) return unsupported;
        Object obj;
        obj.kind = Format;
        auto& f = obj.format;
        f.weight = Word(c.arg(3));
        f.style = Word(c.arg(4));
        f.stretch = Word(c.arg(5));
        f.size = number(c, 6);
        if (!f.weight || f.weight > 999 || f.style > 2 || f.stretch > 9 || f.size <= 0 ||
            f.size > 16384) return invalid;
        f.family = c.wide(c.arg(1));
        f.locale = c.wide(c.arg(7));
        if (f.family.empty() || f.family.size() > 255 || f.locale.size() > 85) return invalid;
        f.tab = f.size * 4;
        put(c, 8, create(std::move(obj)));
        return 0;
    }

    Word make_layout(Call& c) {
        put(c, 6, Va{});
        const auto length = Word(c.arg(2));
        if (!c.arg(1) && length) return bad_pointer;
        auto& original = get(c.arg(3));
        if (length > max_units || original.kind == Factory) return invalid;
        Object obj;
        obj.kind = Layout;
        obj.width = number(c, 4);
        obj.height = number(c, 5);
        if (obj.width < 0 || obj.height < 0) return invalid;
        obj.format = original.format;
        obj.text.resize(length);
        if (length) memory.read(c.arg(1), obj.text.data(), length * 2);
        put(c, 6, create(std::move(obj)));
        return 0;
    }

    Word method(Name name, Call& c) {
        auto address = c.arg(0);
        auto& obj = get(address);
        auto tag = tags[obj.kind];
        if (!name.starts_with(tag)) return invalid;
        auto suffix = name.substr(tag.size());
        Word slot{};
        auto end = suffix.data() + suffix.size();
        auto parsed = std::from_chars(suffix.data(), end, slot);
        if (parsed.ec != std::errc{} || parsed.ptr != end || slot >= slots[obj.kind]) return invalid;
        if (slot == 0) {
            put(c, 2, Va{});
            if (!c.arg(1)) return bad_pointer;
            auto id = memory.read<Guid>(c.arg(1));
            if (id != unknown && id != identity[obj.kind] && !(obj.kind == Layout && id == identity[Format]))
                return no_interface;
            put(c, 2, address);
            ++obj.refs;
            return 0;
        }
        if (slot == 1) return ++obj.refs;
        if (slot == 2) {
            if (--obj.refs) return obj.refs;
            if (shared == address) shared = 0;
            objects.erase(address);
            vm.release(address);
            return 0;
        }
        if (obj.kind == Factory) {
            if (slot == 3) return interop.system_collection(c);
            if (slot >= 10 && slot <= 12) return interop.rendering_params(c, slot);
            if (slot == 17) return interop.gdi_interop(c);
            if (slot == 15) return make_format(c);
            if (slot == 18) return make_layout(c);
            return unsupported;
        }
        return slot < 28 ? format_method(c, obj, slot) : layout_method(c, obj, slot);
    }
};

DirectWrite::DirectWrite(Memory& memory, VirtualMemory& vm)
    : impl_(std::make_unique<Impl>(memory, vm)) {}
DirectWrite::~DirectWrite() = default;

void DirectWrite::bind(RegisterService service) {
    std::lock_guard lock(impl_->mutex);
    impl_->interop.bind(service);
    impl_->service = std::move(service);
}

void DirectWrite::bind_gdi(std::function<Va(std::string_view, std::span<const Va>)> gdi) {
    std::lock_guard lock(impl_->mutex);
    impl_->interop.bind_gdi(std::move(gdi));
}

bool DirectWrite::supports(Name name) { return name == "DWriteCreateFactory"; }

std::optional<Va> DirectWrite::dispatch(Name name, Call& c) {
    if (!supports(name) && !name.starts_with("DWrite.")) return {};
    std::lock_guard lock(impl_->mutex);
    @autoreleasepool {
        try {
            if (dwrite::Interop::owns(name)) return impl_->interop.method(name, c);
            return supports(name) ? impl_->factory(c) : impl_->method(name, c);
        } catch (const Failure& error) { return error.code; }
        catch (const MemoryFault&) { return bad_pointer; }
        catch (const std::bad_alloc&) { return no_memory; }
    }
}

Va DirectWrite::live_objects() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->objects.size() + impl_->interop.live_objects();
}

std::optional<DirectWrite::Mask> DirectWrite::rasterize(Va layout, float scale) const {
    std::lock_guard lock(impl_->mutex);
    @autoreleasepool {
        try { return impl_->get(layout).shape().rasterize(scale); }
        catch (const Failure&) { return {}; }
        catch (const std::bad_alloc&) { return {}; }
    }
}

std::optional<DirectWrite::Mask> DirectWrite::rasterize_text(
    Va format, std::u16string_view text, float width, float height, float scale) const {
    if (text.size() > max_units || !std::isfinite(width) || !std::isfinite(height) ||
        width < 0 || height < 0) return {};
    std::lock_guard lock(impl_->mutex);
    @autoreleasepool {
        try {
            const auto& object = impl_->get(format);
            if (object.kind == Factory) return {};
            return Shaped(object.format, text, width, height).rasterize(scale);
        } catch (const Failure&) { return {}; }
        catch (const std::bad_alloc&) { return {}; }
    }
}

} // namespace transmute::win64
