#include "win64/gui/fonts.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/core_text.hpp"
#include "win64/runtime/foundation.hpp"

namespace transmute::win64::offscreen::fonts {
namespace {

using namespace sfnt;

std::u16string text(NSString* value) {
    std::u16string out(value.length, u'\0');
    if (value.length) [value getCharacters:reinterpret_cast<unichar*>(out.data())];
    return out;
}
NSString* string(std::u16string_view value) {
    return [[TM_CLASS(Foundation, NSString) alloc] initWithCharacters:reinterpret_cast<const unichar*>(value.data()) length:value.size()];
}

std::vector<std::uint8_t> copy_table(CTFontRef font, std::uint32_t name) {
    std::vector<std::uint8_t> out;
    if (auto data = CTFontCopyTable(font, name, kCTFontTableOptionNoOptions)) {
        out.assign(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
        CFRelease(data);
    }
    return out;
}

struct Script { unsigned charset, codepage, range; char32_t sample; };
constexpr Script scripts[]{
    {0, 0, 0, 'A'}, {238, 1, 2, 0x0119}, {204, 2, 9, 0x0416}, {161, 3, 7, 0x03a9}, {162, 4, 2, 0x011f},
    {177, 5, 11, 0x05d0}, {178, 6, 13, 0x0627}, {186, 7, 2, 0x0173}, {163, 8, 1, 0x20ab}, {222, 16, 24, 0x0e01},
    {128, 17, 49, 0x3042}, {134, 18, 59, 0x4e2d}, {129, 19, 56, 0xac00}, {136, 20, 59, 0x570b}};

// GDI's view of a face, from its OS/2, hhea, head, post and cmap tables.
FacePtr describe(CTFontDescriptorRef descriptor, std::shared_ptr<const File> file, unsigned index) {
    auto font = CTFontCreateWithFontDescriptor(descriptor, 64, nullptr);
    if (!font) return {};
    auto face = std::make_shared<Face>();
    face->descriptor = CFRetain(descriptor);
    face->file = std::move(file);
    face->index = index;
    const auto os2 = copy_table(font, tag("OS/2")), hhea = copy_table(font, tag("hhea"));
    const auto head = copy_table(font, tag("head")), post = copy_table(font, tag("post"));
    const auto cmap = copy_table(font, tag("cmap"));
    face->units = CTFontGetUnitsPerEm(font);
    if (!face->units) face->units = 2048;
    const auto scale = [&](double v) { return int(std::lround(v * face->units / 64)); };
    const auto traits = CTFontGetSymbolicTraits(font);
    face->italic = traits & kCTFontItalicTrait;
    face->weight = traits & kCTFontBoldTrait ? 700 : 400;
    face->mono = u32(post, 12) || (traits & kCTFontMonoSpaceTrait);
    face->symbol = symbol(cmap);
    if (face->file) {
        const auto list = names(table(face->file->bytes, index, tag("name")).value_or(Bytes{}));
        face->family = name(list, 1);
        face->style = name(list, 2);
        face->full = name(list, 4);
        face->alias = second_name(list, 1);
        face->full_alias = second_name(list, 4);
    }
    if (face->family.empty()) face->family = text(CFBridgingRelease(CTFontCopyName(font, kCTFontFamilyNameKey)));
    if (face->full.empty()) face->full = text(CFBridgingRelease(CTFontCopyName(font, kCTFontFullNameKey)));
    if (face->style.empty()) face->style = text(CFBridgingRelease(CTFontCopyName(font, kCTFontStyleNameKey)));
    if (face->full.empty()) face->full = face->family;
    if (face->style.empty()) face->style = u"Regular";
    if (hhea.size() >= 36) {
        face->ascent = s16(hhea, 4);
        face->descent = -s16(hhea, 6);
        face->external = std::max(0, s16(hhea, 8));
    } else {
        face->ascent = scale(CTFontGetAscent(font));
        face->descent = scale(CTFontGetDescent(font));
        face->external = scale(CTFontGetLeading(font));
    }
    if (os2.size() >= 78) {
        if (const auto weight = u16(os2, 4)) face->weight = weight < 10 ? weight * 100 : std::min(weight, 1000u);
        face->width = std::clamp(u16(os2, 6), 1u, 9u);
        face->average = std::abs(s16(os2, 2));
        std::copy_n(os2.begin() + 32, 10, face->panose.begin());
        for (int i = 0; i < 4; ++i) face->unicode[i] = u32(os2, 42 + 4 * i);
        face->selection = u16(os2, 62);
        face->italic = face->selection & 1;
        face->embedding = u16(os2, 8);
        face->first = u16(os2, 64);
        face->last = u16(os2, 66);
        if (const int ascent = int(u16(os2, 74)), descent = int(u16(os2, 76));
            ascent + descent > int(face->units) / 4) { // less is not a cell but a mistake
            // The external leading rule of the OpenType recommendations.
            face->external = std::max(0, s16(hhea, 8) - (ascent + descent - (s16(hhea, 4) - s16(hhea, 6))));
            face->ascent = ascent;
            face->descent = descent;
        }
        if (u16(os2, 0) >= 1 && os2.size() >= 86) {
            face->codepages[0] = u32(os2, 78);
            face->codepages[1] = u32(os2, 82);
        }
    }
    if (!face->average) {
        UniChar x = 'x';
        CGGlyph glyph{};
        CTFontGetGlyphsForCharacters(font, &x, &glyph, 1);
        face->average = scale(CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, nullptr, 1));
    }
    face->widest = head.size() >= 44 ? s16(head, 40) - s16(head, 36) : scale(CTFontGetBoundingBox(font).size.width);
    if (!face->codepages[0] && !face->codepages[1]) {
        if (face->symbol) face->codepages[0] = 1u << 31;
        else for (const auto& script : scripts) {
            UniChar sample = UniChar(script.sample);
            CGGlyph glyph{};
            if (!CTFontGetGlyphsForCharacters(font, &sample, &glyph, 1)) continue;
            face->codepages[0] |= 1u << script.codepage;
            face->unicode[script.range / 32] |= 1u << (script.range % 32);
        }
        if (!face->codepages[0] && !face->file) face->codepages[0] = 1u << 31;
    }
    face->device_metrics = copy_table(font, tag("VDMX"));
    CFRelease(font);
    if (face->family.empty() || face->ascent + face->descent <= 0) return {};
    return face;
}

struct Added_ {
    std::uint64_t token;
    std::string key;
    bool listed;
    std::vector<FacePtr> faces;
};

struct Library {
    std::recursive_mutex lock;
    std::vector<std::u16string> names{u""};
    std::map<std::u16string, unsigned> ids;
    std::map<std::u16string, std::u16string> installed; // folded name to name
    std::map<std::u16string, std::vector<FacePtr>> host;
    std::vector<Added_> guest;
    std::uint64_t next{1}, changes{1};
    struct Key {
        unsigned family;
        int height, weight, width;
        unsigned flags;
        float stretch;
        auto operator<=>(const Key&) const = default;
    };
    std::map<Key, std::shared_ptr<const Realized>> realized;

    const std::map<std::u16string, std::u16string>& families() {
        if (installed.empty()) {
            NSArray<NSString*>* all = CFBridgingRelease(CTFontManagerCopyAvailableFontFamilyNames());
            for (NSString* name in all) {
                if (!name.length || [name hasPrefix:TM_STRING(".")]) continue;
                auto value = text(name);
                installed.emplace(fold_case(value), std::move(value));
            }
        }
        return installed;
    }

    const std::vector<FacePtr>& host_faces(const std::u16string& folded) {
        auto [it, fresh] = host.try_emplace(folded);
        if (!fresh) return it->second;
        const auto found = families().find(folded);
        if (found == families().end()) { host.erase(it); static const std::vector<FacePtr> none; return none; }
        NSDictionary* attributes = [TM_CLASS(Foundation, NSDictionary)
            dictionaryWithObject:string(found->second) forKey:(__bridge NSString*)kCTFontFamilyNameAttribute];
        auto descriptor = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attributes);
        NSSet* keys = [TM_CLASS(Foundation, NSSet) setWithObject:(__bridge NSString*)kCTFontFamilyNameAttribute];
        NSArray* matching = CFBridgingRelease(CTFontDescriptorCreateMatchingFontDescriptors(descriptor, (__bridge CFSetRef)keys));
        CFRelease(descriptor);
        for (id value in matching)
            if (auto face = describe((__bridge CTFontDescriptorRef)value, nullptr, 0)) {
                auto named = std::const_pointer_cast<Face>(face);
                named->family = found->second;
                if (folded == u"symbol") { named->symbol = true; named->codepages[0] = 1u << 31; named->codepages[1] = 0; }
                it->second.push_back(std::move(face));
            }
        // The plain face first: enumeration and matching prefer it.
        std::ranges::stable_sort(it->second, {}, [](const FacePtr& f) {
            return std::abs(int(f->weight) - 400) + (f->italic ? 1 : 0) + std::abs(int(f->width) - 5) * 50;
        });
        return it->second;
    }
};

Library& library() {
    static Library value;
    return value;
}

// The Unicode value of a byte in the Symbol encoding.
char32_t symbol_unicode(unsigned byte) {
    static const std::array<char16_t, 256> table = [] {
        std::array<char16_t, 256> out{};
        for (unsigned i = 0x20; i < 256; ++i) {
            const UInt8 ch = UInt8(i);
            if (auto value = CFStringCreateWithBytes(nullptr, &ch, 1, kCFStringEncodingMacSymbol, false)) {
                if (CFStringGetLength(value)) out[i] = CFStringGetCharacterAtIndex(value, 0);
                CFRelease(value);
            }
        }
        return out;
    }();
    return byte < 256 ? table[byte] : 0;
}

int whole(double v) { return int(std::lround(v)); }

CTFontRef styled(CTFontRef font, bool slant, double stretch) {
    if (!slant && stretch == 1) return font;
    CGAffineTransform m = CGAffineTransformMake(stretch, 0, slant ? 0.25 * stretch : 0, 1, 0, 0);
    auto copy = CTFontCreateCopyWithAttributes(font, CTFontGetSize(font), &m, nullptr);
    if (!copy) return font;
    CFRelease(font);
    return copy;
}

// The interface fonts of the host stand in for Windows' own.
std::shared_ptr<Realized> interface_font(const Style& style) {
    const auto kind = style.mono ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem;
    const auto requested = std::clamp(style.height, -4096, 4096);
    CGFloat points = requested ? std::abs(requested) : 13;
    auto font = CTFontCreateUIFontForLanguage(kind, points, nullptr);
    if (!font) throw std::runtime_error("CoreText system font unavailable");
    auto replace = [&](CTFontRef other) { if (other) { CFRelease(font); font = other; } };
    if (requested > 0) {
        // Positive LOGFONT height requests a cell, negative requests em.
        const auto cell = CTFontGetAscent(font) + CTFontGetDescent(font);
        if (cell > 0) replace(CTFontCreateCopyWithAttributes(font, std::max<CGFloat>(1, std::floor(points * points / cell)), nullptr, nullptr));
    }
    CTFontSymbolicTraits traits = (style.weight >= 600 ? kCTFontTraitBold : 0) | (style.italic ? kCTFontTraitItalic : 0);
    if (traits) replace(CTFontCreateCopyWithSymbolicTraits(font, 0, nullptr, traits, traits));
    auto out = std::make_shared<Realized>();
    out->em = whole(CTFontGetSize(font));
    out->ascent = int(std::ceil(CTFontGetAscent(font)));
    out->descent = int(std::ceil(CTFontGetDescent(font)));
    out->external = int(std::ceil(CTFontGetLeading(font)));
    UniChar x = 'x';
    CGGlyph glyph{};
    CTFontGetGlyphsForCharacters(font, &x, &glyph, 1);
    const double average = CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, nullptr, 1);
    if (style.width) out->stretch = std::clamp(std::abs(style.width) / std::max(average, 1.0), 0.01, 100.0);
    else out->stretch = style.stretch;
    out->average = std::max(1, int(std::ceil(average * out->stretch)));
    out->widest = std::max(out->average, int(std::ceil(CTFontGetBoundingBox(font).size.width * out->stretch)));
    out->font = styled(font, false, out->stretch);
    return out;
}

FacePtr match(const std::vector<FacePtr>& faces, const Style& style) {
    const int want = style.weight ? style.weight : 400;
    FacePtr best;
    int score = 0;
    for (const auto& face : faces) {
        const int s = std::abs(int(face->weight) - want) + (face->italic != style.italic ? (style.italic ? 2000 : 4000) : 0) +
                      std::abs(int(face->width) - 5) * 100;
        if (!best || s < score) { best = face; score = s; }
    }
    return best;
}

bool simple(char32_t ch) {
    // Scripts whose text is a row of separate glyphs: no joining, no
    // reordering, no marks to position.
    return ch < 0x300 || (ch >= 0x370 && ch < 0x483) || (ch >= 0x48a && ch < 0x590) || (ch >= 0x1e00 && ch < 0x200b) ||
           (ch >= 0x2010 && ch < 0x2028) || (ch >= 0x2030 && ch < 0x2060) || (ch >= 0x20a0 && ch < 0x20d0) ||
           (ch >= 0x2100 && ch < 0x302a) || (ch >= 0x3030 && ch < 0x3099) || (ch >= 0x309b && ch < 0xa66f) ||
           (ch >= 0xac00 && ch < 0xd7a4) || (ch >= 0xe000 && ch < 0xfb00) || (ch >= 0xff00 && ch < 0xfff0);
}

} // namespace

std::uint16_t symbol_glyph(const void* font, unsigned byte) {
    const auto look = [&](UniChar code) {
        CGGlyph found{};
        CTFontGetGlyphsForCharacters(static_cast<CTFontRef>(font), &code, &found, 1);
        return std::uint16_t(found);
    };
    const auto own = look(UniChar(0xf000 + byte));
    if (own) return own;
    // The host's Symbol is encoded in Unicode instead.
    const auto code = symbol_unicode(byte);
    return code ? look(UniChar(code)) : 0;
}

Face::~Face() { if (descriptor) CFRelease(descriptor); }
Realized::~Realized() { if (font) CFRelease(font); }

std::vector<std::uint8_t> Face::table(std::uint32_t name) const {
    if (file) {
        const auto found = sfnt::table(file->bytes, index, name);
        return found ? std::vector<std::uint8_t>(found->begin(), found->end()) : std::vector<std::uint8_t>{};
    }
    @autoreleasepool {
        auto font = CTFontCreateWithFontDescriptor(static_cast<CTFontDescriptorRef>(descriptor), 16, nullptr);
        if (!font) return {};
        auto out = copy_table(font, name);
        CFRelease(font);
        return out;
    }
}

std::vector<unsigned> Face::charsets() const {
    std::vector<unsigned> out;
    if (symbol || (codepages[0] & (1u << 31))) out.push_back(2);
    if (!symbol) for (const auto& script : scripts) if (codepages[0] & (1u << script.codepage)) out.push_back(script.charset);
    if (out.empty()) out.push_back(0);
    return out;
}

bool Face::covers(unsigned charset) const {
    if (charset == 1) return true;
    const auto& set = charsets();
    return std::ranges::find(set, charset) != set.end();
}

unsigned Face::glyphs() const {
    const auto maxp = table(tag("maxp"));
    return u16(maxp, 4);
}

std::vector<PathElement> outline(const Placed& glyph) {
    std::vector<PathElement> out;
    auto path = CTFontCreatePathForGlyph(static_cast<CTFontRef>(glyph.font), glyph.id, nullptr);
    if (!path) return out;
    CGPathApply(path, &out, [](void* info, const CGPathElement* e) {
        PathElement element;
        int points = 0;
        switch (e->type) {
        case kCGPathElementMoveToPoint: element.kind = 0; points = 1; break;
        case kCGPathElementAddLineToPoint: element.kind = 1; points = 1; break;
        case kCGPathElementAddQuadCurveToPoint: element.kind = 2; points = 2; break;
        case kCGPathElementAddCurveToPoint: element.kind = 3; points = 3; break;
        case kCGPathElementCloseSubpath: element.kind = 4; break;
        }
        for (int i = 0; i < points; ++i) {
            element.x[i] = e->points[i].x;
            element.y[i] = e->points[i].y;
        }
        static_cast<std::vector<PathElement>*>(info)->push_back(element);
    });
    CGPathRelease(path);
    return out;
}

std::u16string decode(unsigned codepage, std::string_view bytes, std::vector<int>* units) {
    std::u16string out;
    if (codepage == 65001 || codepage == 42) {
        if (codepage == 42) for (unsigned char b : bytes) out += b < 0x20 ? char16_t(b) : char16_t(0xf000 + b);
        else {
            // Bytes that are not UTF-8 show the replacement character.
            acp::Decoder decoder;
            std::size_t waiting = 0; // bytes of an unfinished sequence
            const auto finish = [&](std::size_t end) {
                if (units) units->insert(units->end(), waiting, int(end));
                waiting = 0;
            };
            for (unsigned char b : bytes) {
                if (decoder.remaining && !decoder.continuation(b)) finish(out.size() + 1);
                decoder.append(out, b);
                ++waiting;
                if (!decoder.remaining) finish(out.size());
            }
            if (decoder.remaining) {
                out += u'\ufffd';
                finish(out.size());
            }
        }
        if (units && codepage == 42) for (std::size_t i = 1; i <= bytes.size(); ++i) units->push_back(int(i));
        return out;
    }
    const auto encoding = CFStringConvertWindowsCodepageToEncoding(codepage);
    const bool wide = codepage == 932 || codepage == 936 || codepage == 949 || codepage == 950 || codepage == 1361;
    for (std::size_t i = 0; i < bytes.size();) {
        const auto b = static_cast<unsigned char>(bytes[i]);
        const bool lead = wide && b > 0x80 && b < 0xff && !(codepage == 932 && b >= 0xa0 && b < 0xe0);
        const std::size_t count = lead && i + 1 < bytes.size() ? 2 : 1;
        if (b < 0x80) out += char16_t(b);
        else {
            auto text = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(bytes.data() + i), CFIndex(count), encoding, false);
            UniChar ch = text && CFStringGetLength(text) ? CFStringGetCharacterAtIndex(text, 0) : 0;
            if (text) CFRelease(text);
            out += ch ? char16_t(ch) : char16_t(b);
        }
        if (units) units->insert(units->end(), count, int(out.size()));
        i += count;
    }
    return out;
}

std::uint64_t generation() {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    return lib.changes;
}

unsigned intern(std::u16string_view family) {
    if (family.starts_with(u'@')) family.remove_prefix(1); // vertical variants share the face
    if (family.empty()) return 0;
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    auto folded = fold_case(family);
    if (auto it = lib.ids.find(folded); it != lib.ids.end()) return it->second;
    const auto id = unsigned(lib.names.size());
    lib.names.emplace_back(family);
    return lib.ids[std::move(folded)] = id;
}

std::u16string interned(unsigned id) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    return id < lib.names.size() ? lib.names[id] : std::u16string{};
}

std::u16string_view substitute(std::u16string_view family) {
    // The FontSubstitutes Windows installs, and the outline font closest to
    // each of its bitmap fonts (sorted by folded key).
    constexpr std::pair<std::u16string_view, std::u16string_view> table[]{
        {u"arial baltic", u"Arial"}, {u"arial ce", u"Arial"}, {u"arial cyr", u"Arial"},
        {u"arial greek", u"Arial"}, {u"arial tur", u"Arial"}, {u"courier", u"Courier New"},
        {u"courier new ce", u"Courier New"}, {u"courier new cyr", u"Courier New"},
        {u"helv", u"Microsoft Sans Serif"}, {u"ms sans serif", u"Microsoft Sans Serif"},
        {u"ms serif", u"Times New Roman"}, {u"ms shell dlg", u"Microsoft Sans Serif"},
        {u"ms shell dlg 2", u"Tahoma"}, {u"times", u"Times New Roman"},
        {u"times new roman ce", u"Times New Roman"}, {u"times new roman cyr", u"Times New Roman"},
        {u"tms rmn", u"Times New Roman"}};
    const auto key = fold_case(family);
    const auto it = std::ranges::lower_bound(table, std::u16string_view(key), {},
                                             &std::pair<std::u16string_view, std::u16string_view>::first);
    return it != std::end(table) && it->first == key ? it->second : std::u16string_view{};
}

std::vector<FacePtr> faces(std::u16string_view family) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    @autoreleasepool {
        const auto folded = fold_case(family);
        std::vector<FacePtr> out, full;
        for (const auto& added : lib.guest)
            for (const auto& face : added.faces) {
                // LOGFONT holds 31 characters of a name.
                auto same = [&](const std::u16string& name) {
                    const auto other = fold_case(name);
                    return other == folded || (folded.size() == 31 && other.starts_with(folded));
                };
                if (same(face->family) || (!face->alias.empty() && same(face->alias))) out.push_back(face);
                else if (same(face->full) || (!face->full_alias.empty() && same(face->full_alias))) full.push_back(face);
            }
        const auto& installed = lib.host_faces(folded);
        out.insert(out.end(), installed.begin(), installed.end());
        if (!out.empty()) return out;
        if (!full.empty()) return full;
        // "Arial Bold": a full name starts with its family.
        for (auto end = folded.rfind(u' '); end != folded.npos && end; end = folded.rfind(u' ', end - 1))
            for (const auto& face : lib.host_faces(folded.substr(0, end)))
                if (fold_case(face->full) == folded) return {face};
        return {};
    }
}

std::shared_ptr<Face> describe_host(const void* descriptor) {
    @autoreleasepool {
        return std::const_pointer_cast<Face>(describe(static_cast<CTFontDescriptorRef>(descriptor), nullptr, 0));
    }
}

std::vector<std::u16string> family_names() {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    std::map<std::u16string, std::u16string> names;
    @autoreleasepool { names = lib.families(); }
    for (const auto& added : lib.guest)
        if (added.listed) for (const auto& face : added.faces) names.emplace(fold_case(face->family), face->family);
    std::vector<std::u16string> out;
    for (auto& [folded, name] : names) out.push_back(std::move(name));
    return out;
}

std::vector<FacePtr> family_faces(const std::u16string& name) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    const auto folded = fold_case(name);
    std::vector<FacePtr> out;
    for (const auto& added : lib.guest)
        if (added.listed) for (const auto& face : added.faces) if (fold_case(face->family) == folded) out.push_back(face);
    @autoreleasepool {
        const auto& host = lib.host_faces(folded);
        out.insert(out.end(), host.begin(), host.end());
    }
    return out;
}

void each_family(const std::function<bool(const std::u16string&, const std::vector<FacePtr>&)>& visitor) {
    // The visitor may call back into the guest, so no lock is held for it.
    for (const auto& name : family_names())
        if (const auto list = family_faces(name); !list.empty() && !visitor(name, list)) return;
}

std::vector<FacePtr> load(std::shared_ptr<const File> file) {
    std::vector<FacePtr> out;
    const unsigned count = sfnt::faces(file->bytes);
    if (!count) return out;
    @autoreleasepool {
        NSData* data = [TM_CLASS(Foundation, NSData) dataWithBytes:file->bytes.data() length:file->bytes.size()];
        NSArray* found = CFBridgingRelease(CTFontManagerCreateFontDescriptorsFromData((__bridge CFDataRef)data));
        unsigned index = 0;
        for (id value in found) {
            if (index >= count) break;
            if (auto face = describe((__bridge CTFontDescriptorRef)value, file, index)) out.push_back(std::move(face));
            ++index;
        }
    }
    return out;
}

Added add(std::vector<std::uint8_t> bytes, bool listed, std::string key) {
    auto found = load(std::make_shared<const File>(File{std::move(bytes)}));
    if (found.empty()) return {};
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    // Adding a file again only counts: its faces stay listed once.
    if (!key.empty() && std::ranges::find(lib.guest, key, &Added_::key) != lib.guest.end()) listed = false;
    if (!listed) for (auto& face : found) std::const_pointer_cast<Face>(face)->listed = false;
    const Added result{lib.next++, unsigned(found.size())};
    lib.guest.push_back({result.token, std::move(key), listed, std::move(found)});
    ++lib.changes;
    lib.realized.clear();
    return result;
}

bool remove(std::uint64_t token) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    const auto it = std::ranges::find(lib.guest, token, &Added_::token);
    if (it == lib.guest.end()) return false;
    lib.guest.erase(it);
    ++lib.changes;
    lib.realized.clear();
    return true;
}

bool remove(std::string_view key) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    auto it = std::ranges::find(lib.guest, key, &Added_::key);
    for (auto next = it; next != lib.guest.end(); ++next)
        if (next->key == key) it = next;
    if (key.empty() || it == lib.guest.end()) return false;
    lib.guest.erase(it);
    ++lib.changes;
    lib.realized.clear();
    return true;
}

std::shared_ptr<const Realized> realize(const FacePtr& face, const Style& style) {
    if (!face) return interface_font(style);
    @autoreleasepool {
        auto out = std::make_shared<Realized>();
        const int cell = face->ascent + face->descent, units = int(face->units);
        const int height = std::clamp(style.height ? style.height : -13, -0x100000, 0x100000);
        std::optional<sfnt::Cell> hinted;
        if (!face->device_metrics.empty())
            hinted = sfnt::device_metrics(face->device_metrics, 1, height < 0 ? -height : 0, height > 0 ? height : 0);
        const auto scaled = [&](std::int64_t v) { return int((v * out->em + units / 2) / units); };
        if (hinted) {
            out->em = hinted->em;
            out->ascent = hinted->ascent;
            out->descent = hinted->descent;
        } else {
            out->em = height < 0 ? -height : std::max(1, int((std::int64_t(height) * units + cell / 2) / cell));
            out->ascent = scaled(face->ascent);
            out->descent = scaled(face->descent);
            // A cell height is a limit, also after rounding.
            while (height > 0 && out->ascent + out->descent > height && out->em > 1) {
                --out->em;
                out->ascent = scaled(face->ascent);
                out->descent = scaled(face->descent);
            }
        }
        out->external = scaled(face->external);
        const int natural = std::max(1, scaled(face->average));
        // A width beyond a hundred cells is ignored.
        const auto width = std::abs(std::int64_t(style.width)) <= 100 * std::int64_t(out->ascent + out->descent) ? std::abs(style.width) : 0;
        out->stretch = width ? std::clamp(double(width) / natural, 0.001, 1000.0) : double(style.stretch);
        out->average = std::max(1, whole(natural * out->stretch));
        out->widest = std::max(out->average, whole(scaled(face->widest) * out->stretch));
        out->slanted = style.italic && !face->italic;
        out->embolden = style.weight >= 600 && face->weight < 600;
        out->aliased = style.aliased;
        auto font = CTFontCreateWithFontDescriptor(static_cast<CTFontDescriptorRef>(face->descriptor), out->em, nullptr);
        if (!font) throw std::runtime_error("CoreText face unavailable");
        out->font = styled(font, out->slanted, out->stretch);
        out->face = face;
        return out;
    }
}

std::shared_ptr<const Realized> realize(const Style& style) {
    auto& lib = library();
    std::scoped_lock hold(lib.lock);
    const Library::Key key{style.family, style.height, style.weight, style.width,
        unsigned(style.mono) | unsigned(style.italic) << 1 | unsigned(style.aliased) << 2, style.stretch};
    if (auto it = lib.realized.find(key); it != lib.realized.end()) return it->second;
    @autoreleasepool {
        FacePtr face;
        if (style.family) {
            const auto name = lib.names.at(style.family);
            auto found = faces(name);
            if (found.empty()) if (const auto other = substitute(name); !other.empty()) found = faces(other);
            face = match(found, style);
        }
        std::shared_ptr<const Realized> out;
        if (face) out = realize(face, style);
        else {
            auto plain = interface_font(style);
            plain->aliased = style.aliased;
            out = std::move(plain);
        }
        if (lib.realized.size() >= 1024) lib.realized.clear();
        lib.realized.emplace(key, out);
        return out;
    }
}

int Realized::advance(std::uint16_t id) const {
    const CGGlyph glyph = id;
    const double w = CTFontGetAdvancesForGlyphs(static_cast<CTFontRef>(font), kCTFontOrientationHorizontal, &glyph, nullptr, 1);
    return whole(w) + (embolden && w > 0 ? 1 : 0);
}

Realized::Glyph Realized::glyph(char32_t ch) const {
    auto look = [&](char32_t code) {
        UniChar units[2]{UniChar(code), 0};
        CFIndex count = 1;
        if (code >= 0x10000) {
            units[0] = UniChar(0xd800 + ((code - 0x10000) >> 10));
            units[1] = UniChar(0xdc00 + ((code - 0x10000) & 0x3ff));
            count = 2;
        }
        CGGlyph found[2]{};
        CTFontGetGlyphsForCharacters(static_cast<CTFontRef>(font), units, found, count);
        return std::uint16_t(found[0]);
    };
    auto fresh = [&] {
        // A symbol font keeps its glyphs at U+F020 to U+F0FF.
        std::uint16_t id = 0;
        if (face && face->symbol && (ch < 0x100 || (ch >= 0xf020 && ch < 0xf100))) {
            id = look(0xf000 + (ch & 0xff));
            // The host's Symbol is encoded in Unicode instead.
            if (!id && !face->file) if (const auto code = symbol_unicode(ch & 0xff)) id = look(code);
        }
        if (!id) id = look(ch);
        return Glyph{id, advance(id)};
    };
    if (ch >= cache_limit) return fresh();
    // Guarded by the library lock; every caller goes through layout().
    std::scoped_lock hold(library().lock);
    CachedGlyph* slot = nullptr;
    if (ch < page_size) {
        slot = &ascii_[ch];
    } else {
        auto& page = pages_[(ch / page_size) - 1];
        if (!page) page = std::make_unique<std::array<CachedGlyph, page_size>>();
        slot = &(*page)[ch % page_size];
    }
    if (!slot->populated()) {
        const auto g = fresh();
        slot->id = g.id;
        slot->advance = g.advance;
    }
    return {slot->id, slot->advance};
}

Layout layout(std::u16string_view text, const Style& style, std::span<const Size> steps, bool indices) {
    Layout out;
    out.face = realize(style);
    const auto& face = *out.face;
    out.height = face.ascent + face.descent;
    out.advances.assign(text.size(), 0);
    out.glyphs.reserve(text.size());
    bool plain = true;
    if (indices) {
        for (std::size_t i = 0; i < text.size(); ++i) {
            out.glyphs.push_back({face.font, std::uint16_t(text[i]), 0, 0});
            out.advances[i] = face.advance(std::uint16_t(text[i]));
        }
    } else {
        for (auto ch : text) plain = plain && simple(ch);
        for (std::size_t i = 0; plain && i < text.size(); ++i) {
            // Control characters are blank, as wide as a space.
            const auto glyph = face.glyph(text[i] < 0x20 ? u' ' : text[i]);
            if (!glyph.id && text[i] >= 0x80 && !(face.face && face.face->symbol)) plain = false;
            out.glyphs.push_back({face.font, glyph.id, 0, 0});
            out.advances[i] = glyph.advance;
        }
    }
    std::vector<int> origin; // of each glyph from the start of its unit
    std::vector<std::size_t> unit;
    if (!plain) {
        // CoreText chooses fallback fonts, joins, reorders and places marks.
        out.glyphs.clear();
        std::ranges::fill(out.advances, 0);
        @autoreleasepool {
            auto source = string(text);
            NSMutableDictionary* style = [TM_CLASS(Foundation, NSMutableDictionary) dictionary];
            style[(__bridge NSString*)kCTFontAttributeName] = (__bridge id)static_cast<CTFontRef>(face.font);
            style[(__bridge NSString*)kCTKernAttributeName] = [TM_CLASS(Foundation, NSNumber) numberWithInt:0];
            NSAttributedString* attributed = [[TM_CLASS(Foundation, NSAttributedString) alloc] initWithString:source attributes:style];
            auto line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attributed);
            if (!line) throw std::runtime_error("CoreText line creation failed");
            int pen = 0;
            for (id value in (__bridge NSArray*)CTLineGetGlyphRuns(line)) {
                auto run = (__bridge CTRunRef)value;
                auto attributes = (__bridge NSDictionary*)CTRunGetAttributes(run);
                auto font = (__bridge CTFontRef)attributes[(__bridge NSString*)kCTFontAttributeName];
                if (!CFEqual(font, face.font)) {
                    CFRetain(font);
                    out.keep.emplace_back(static_cast<const void*>(font), [](const void* p) { CFRelease(p); });
                } else font = static_cast<CTFontRef>(face.font);
                const auto count = CTRunGetGlyphCount(run);
                std::vector<CGGlyph> ids(std::size_t(count), 0);
                std::vector<CGPoint> at(ids.size());
                std::vector<CGSize> step(ids.size());
                std::vector<CFIndex> index(ids.size());
                CTRunGetGlyphs(run, CFRangeMake(0, 0), ids.data());
                CTRunGetPositions(run, CFRangeMake(0, 0), at.data());
                CTRunGetAdvances(run, CFRangeMake(0, 0), step.data());
                CTRunGetStringIndices(run, CFRangeMake(0, 0), index.data());
                double ideal = ids.empty() ? 0 : at[0].x;
                for (std::size_t i = 0; i < ids.size(); ++i) {
                    const auto w = whole(step[i].width);
                    out.glyphs.push_back({font, ids[i], pen + whole(at[i].x - ideal), -whole(at[i].y)});
                    const auto u = std::size_t(std::clamp<CFIndex>(index[i], 0, CFIndex(text.size()) - 1));
                    out.advances[u] += w;
                    unit.push_back(u);
                    origin.push_back(pen);
                    pen += w;
                    ideal += step[i].width;
                }
            }
            CFRelease(line);
        }
    }
    const bool spaced = !steps.empty();
    if (spaced) for (std::size_t i = 0; i < text.size(); ++i) out.advances[i] = i < steps.size() ? steps[i].width : 0;
    const auto& widened = out.advances;
    if (plain) {
        int pen = 0, y = 0;
        for (std::size_t i = 0; i < out.glyphs.size(); ++i) {
            out.glyphs[i].x = pen;
            out.glyphs[i].y = y;
            pen += widened[i];
            if (i < steps.size()) y += steps[i].height;
        }
    } else if (spaced) {
        // Follow the visual order CoreText chose, one unit at a time.
        std::vector<int> moved(text.size(), 0), rise(text.size(), 0);
        for (std::size_t i = 1; i < text.size() && i <= steps.size(); ++i) rise[i] = rise[i - 1] + steps[i - 1].height;
        int pen = 0;
        std::size_t last = text.size();
        std::vector<char> seen(text.size(), 0);
        int base = 0;
        for (std::size_t g = 0; g < out.glyphs.size(); ++g) {
            const auto u = unit[g];
            if (u != last && !seen[u]) { base = pen - origin[g]; pen += widened[u]; seen[u] = 1; last = u; }
            out.glyphs[g].x += base;
            out.glyphs[g].y += rise[u];
        }
    }
    for (auto w : out.advances) out.width += w;
    return out;
}

} // namespace transmute::win64::offscreen::fonts
