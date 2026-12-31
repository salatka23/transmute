#include "win64/gui/unicode.hpp"

#include "win64/runtime/darwin_framework.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

extern "C" {
std::int32_t u_getIntPropertyValue(std::int32_t, std::int32_t);
std::int8_t u_hasBinaryProperty(std::int32_t, std::int32_t);
std::int8_t u_charType(std::int32_t);
std::int32_t u_charDirection(std::int32_t);
std::int32_t u_getBidiPairedBracket(std::int32_t);
std::int32_t u_charMirror(std::int32_t);
std::int32_t uscript_getScript(std::int32_t, std::int32_t*);
std::int8_t uscript_hasScript(std::int32_t, std::int32_t);
const char* uscript_getShortName(std::int32_t);
std::int32_t u_getPropertyValueEnum(std::int32_t, const char*);
const char* uloc_getISO3Language(const char*);
void* ubidi_open();
void ubidi_close(void*);
void ubidi_setPara(void*, const char16_t*, std::int32_t, std::uint8_t, std::uint8_t*, std::int32_t*);
const std::uint8_t* ubidi_getLevels(void*, std::int32_t*);
void* ubrk_open(std::int32_t, const char*, const char16_t*, std::int32_t, std::int32_t*);
void ubrk_close(void*);
std::int32_t ubrk_next(void*);
std::int32_t ubrk_getRuleStatus(void*);
}

namespace transmute::win64::unicode {
namespace {

#define TM_BIND(name) TM_FUNCTION(libicucore.A, name);
TM_BIND(u_getIntPropertyValue) TM_BIND(u_hasBinaryProperty) TM_BIND(u_charType) TM_BIND(u_charDirection)
TM_BIND(u_getBidiPairedBracket) TM_BIND(u_charMirror) TM_BIND(uscript_getScript) TM_BIND(uscript_hasScript)
TM_BIND(uscript_getShortName) TM_BIND(u_getPropertyValueEnum) TM_BIND(uloc_getISO3Language) TM_BIND(ubidi_open)
TM_BIND(ubidi_close) TM_BIND(ubidi_setPara) TM_BIND(ubidi_getLevels) TM_BIND(ubrk_open) TM_BIND(ubrk_close)
TM_BIND(ubrk_next) TM_BIND(ubrk_getRuleStatus)
#undef TM_BIND

} // namespace

Category category(char32_t ch) { return Category(u_charType(std::int32_t(ch))); }
int bidi_class(char32_t ch) { return u_charDirection(std::int32_t(ch)); }
int script(char32_t ch) {
    std::int32_t error = 0;
    return uscript_getScript(std::int32_t(ch), &error);
}
bool inherits_script(int code) { return code == 0 || code == 1; }
bool script_extension(char32_t ch, int code) { return uscript_hasScript(std::int32_t(ch), code); }
std::string script_name(int code) {
    const auto* name = uscript_getShortName(code);
    return name ? name : "Zzzz";
}
int script_code(std::string_view four) { return u_getPropertyValueEnum(0x100a, std::string(four).c_str()); }
char32_t mirror(char32_t ch) { return char32_t(u_getBidiPairedBracket(std::int32_t(ch))); }
char32_t mirrored(char32_t ch) { return char32_t(u_charMirror(std::int32_t(ch))); }
bool white_space(char32_t ch) { return u_hasBinaryProperty(std::int32_t(ch), 31); } // UCHAR_WHITE_SPACE
int joining(char32_t ch) { return u_getIntPropertyValue(std::int32_t(ch), 0x1007); }  // UCHAR_JOINING_TYPE
bool upright(char32_t ch) { return u_getIntPropertyValue(std::int32_t(ch), 0x1018) != 0; } // UCHAR_VERTICAL_ORIENTATION
bool language(std::string_view tag) {
    const std::string name(tag.substr(0, tag.find_first_of("-_")));
    return name.size() >= 2 && name.size() <= 3 && *uloc_getISO3Language(name.c_str());
}
bool wide(char32_t ch) {
    const auto width = u_getIntPropertyValue(std::int32_t(ch), 0x1004); // UCHAR_EAST_ASIAN_WIDTH
    return width == 3 || width == 5;
}

Levels bidi(std::u16string_view text, unsigned base) {
    // Explicit levels follow the embedding controls (rules X1 to X8);
    // resolved ones come from ICU. DirectWrite predates the isolates and
    // takes them for neutral characters.
    Levels out;
    out.base = std::uint8_t(base);
    out.explicit_.assign(text.size(), std::uint8_t(base));
    out.resolved = out.explicit_;
    if (text.empty()) return out;
    std::vector<unsigned> stack{base};
    unsigned overflow = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto [ch, units] = decode(text, i);
        unsigned level = stack.back();
        const auto push = [&](bool rtl) {
            const unsigned next = rtl ? (level + 1) | 1 : (level + 2) & ~1u;
            if (next <= 125 && !overflow) stack.push_back(next);
            else ++overflow;
        };
        switch (ch) {
        case 0x202a: case 0x202d: push(false); level = overflow ? level : stack.back(); break;
        case 0x202b: case 0x202e: push(true); level = overflow ? level : stack.back(); break;
        case 0x202c:
            if (overflow) --overflow;
            else if (stack.size() > 1) stack.pop_back();
            break;
        case 0x2029: stack.resize(1); overflow = 0; level = base; break;
        default: break;
        }
        for (unsigned j = 0; j < units; ++j) out.explicit_[i + j] = std::uint8_t(level);
        i += units;
    }
    std::int32_t error = 0;
    std::unique_ptr<void, void (*)(void*)> bidi(ubidi_open(), ubidi_close);
    std::u16string line(text);
    for (auto& ch : line) if (ch >= 0x2066 && ch <= 0x2069) ch = u'\u2016';
    // Text of one direction would skip its embeddings, so a second
    // paragraph makes it mixed.
    line += base & 1 ? u"\u2029a" : u"\u2029\u05d0";
    ubidi_setPara(bidi.get(), line.data(), std::int32_t(line.size()), std::uint8_t(base), nullptr, &error);
    if (error <= 0)
        if (const auto* levels = ubidi_getLevels(bidi.get(), &error); levels && error <= 0)
            out.resolved.assign(levels, levels + text.size());
    // Boundary neutrals and the controls stay with the text before them.
    for (std::size_t i = 0; i < text.size(); ++i)
        if (const auto type = bidi_class(text[i]); type == 18 || (text[i] >= 0x202a && text[i] <= 0x202e))
            out.resolved[i] = i ? out.resolved[i - 1] : out.base;
    return out;
}

namespace {
struct Breaks {
    std::int32_t error{}; // first: opening the iterator reads it
    void* it;
    Breaks(int kind, const char* locale, std::u16string_view text)
        : it(ubrk_open(kind, locale, text.data(), std::int32_t(text.size()), &error)) {}
    ~Breaks() { if (it) ubrk_close(it); }
    bool ready() const { return it && error <= 0; }
};
}

std::vector<std::uint8_t> line_breaks(std::u16string_view text, const char* locale) {
    std::vector<std::uint8_t> out(text.size() + 1);
    if (text.empty()) return out;
    Breaks breaks(2, locale, text); // UBRK_LINE
    if (!breaks.ready()) return out;
    for (auto at = ubrk_next(breaks.it); at != -1; at = ubrk_next(breaks.it))
        if (at >= 0 && std::size_t(at) <= text.size()) {
            const auto status = ubrk_getRuleStatus(breaks.it);
            out[std::size_t(at)] = status >= 100 && status < 200 ? 2 : 1;
        }
    return out;
}

std::vector<bool> graphemes(std::u16string_view text) {
    std::vector<bool> out(text.size());
    if (text.empty()) return out;
    out[0] = true;
    Breaks breaks(0, "", text); // UBRK_CHARACTER
    if (!breaks.ready()) return std::vector<bool>(text.size(), true);
    for (auto at = ubrk_next(breaks.it); at != -1; at = ubrk_next(breaks.it))
        if (at >= 0 && std::size_t(at) < text.size()) out[std::size_t(at)] = true;
    return out;
}

} // namespace transmute::win64::unicode
