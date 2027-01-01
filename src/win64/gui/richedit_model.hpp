#pragma once

// The text model behind the RichEdit control: UTF-16 text with a character
// format per position, a paragraph format per paragraph, multi-level undo
// and search. Written from the Microsoft Learn RichEdit documentation
// (CHARFORMAT2, PARAFORMAT2, EM_FINDTEXTEX, EM_UNDO and related messages).
// Paragraphs end in U+000D. RichEdit 1.0 documents keep CR LF pairs.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::richedit {

using Word = std::uint32_t;

// CHARFORMAT2 dwMask and dwEffects bits.
enum : Word {
    cfm_bold = 1, cfm_italic = 2, cfm_underline = 4, cfm_strikeout = 8, cfm_protected = 0x10,
    cfm_link = 0x20, cfm_smallcaps = 0x40, cfm_allcaps = 0x80, cfm_hidden = 0x100, cfm_outline = 0x200,
    cfm_shadow = 0x400, cfm_emboss = 0x800, cfm_imprint = 0x1000, cfm_disabled = 0x2000,
    cfm_revised = 0x4000, cfm_revauthor = 0x8000, cfm_subscript = 0x30000, cfm_animation = 0x40000,
    cfm_style = 0x80000, cfm_kerning = 0x100000, cfm_spacing = 0x200000, cfm_weight = 0x400000,
    cfm_underlinetype = 0x800000, cfm_lcid = 0x2000000, cfm_backcolor = 0x4000000,
    cfm_charset = 0x8000000, cfm_offset = 0x10000000, cfm_face = 0x20000000, cfm_color = 0x40000000,
    cfm_size = 0x80000000u,
    cfe_subscript = 0x10000, cfe_superscript = 0x20000, cfe_autobackcolor = 0x4000000,
    cfe_autocolor = 0x40000000,
    // The effect bits a CHARFORMAT (version 1) can carry, and all CHARFORMAT2 ones.
    cfm_all = 0xf800003fu, cfm_all2 = 0xfeffffffu,
    cfm_effects2 = 0x44037fffu,
};

// PARAFORMAT2 dwMask bits.
enum : Word {
    pfm_startindent = 1, pfm_rightindent = 2, pfm_offset = 4, pfm_alignment = 8, pfm_tabstops = 0x10,
    pfm_numbering = 0x20, pfm_spacebefore = 0x40, pfm_spaceafter = 0x80, pfm_linespacing = 0x100,
    pfm_style = 0x400, pfm_border = 0x800, pfm_shading = 0x1000, pfm_numberingstyle = 0x2000,
    pfm_numberingtab = 0x4000, pfm_numberingstart = 0x8000, pfm_rtlpara = 0x10000,
    pfm_offsetindent = 0x80000000u,
    pfm_all = 0x8001003fu, pfm_all2 = 0xc0fffdffu,
};

struct CharFormat {
    std::u16string face{u"System"};
    Word effects{cfe_autocolor | cfe_autobackcolor};
    std::int32_t height{200}, offset{};       // twips
    Word color{}, back{0xffffff};             // COLORREF
    Word lcid{0x409};
    Word object{};                            // the embedded object behind a U+FFFC
    std::uint16_t weight{400};
    std::int16_t spacing{}, style{};
    std::uint16_t kerning{};
    std::uint8_t charset{1}, pitch{0};
    std::uint8_t underline_type{1}, animation{}, author{};
    bool operator==(const CharFormat&) const = default;
};

struct ParaFormat {
    std::vector<std::int32_t> tabs;
    std::int32_t start{}, right{}, offset{};
    std::int32_t before{}, after{}, line{};
    std::uint16_t numbering{}, effects{};
    std::uint16_t alignment{1};               // PFA_LEFT
    std::int16_t style{};
    std::uint16_t shading_weight{}, shading_style{}, numbering_start{}, numbering_style{}, numbering_tab{};
    std::uint16_t border_space{}, border_width{}, borders{};
    std::uint8_t rule{}, outline{};
    bool operator==(const ParaFormat&) const = default;
};

// A contiguous edit: the range [start, start+count) replaced the saved
// text and formats. Applying a record swaps them back and yields its inverse.
struct Change {
    std::size_t start{}, count{};
    std::u16string text;
    std::vector<std::uint16_t> chars, paras;
    std::uint16_t end_para{}, end_char{};
    std::size_t anchor{}, caret{};
    int kind{};                               // UID_* for EM_GETUNDONAME
    int group{};                              // steps undone together, or 0
    bool typing{};
};

// A range that follows edits made elsewhere in the document (TOM ranges).
struct Span { std::size_t start{}, end{}; };

class Document {
public:
    std::u16string text;
    std::vector<std::uint16_t> chars;         // character format per position
    std::vector<std::uint16_t> paras;         // paragraph format per position
    std::uint16_t end_para{};                 // format of the final paragraph
    std::uint16_t end_char{};                 // format of the final paragraph mark
    std::vector<CharFormat> char_table{CharFormat{}};
    std::vector<ParaFormat> para_table{ParaFormat{}};
    bool crlf{};                              // RichEdit 1.0 keeps CR LF pairs
    std::vector<Span*> spans;                 // registered by their owners

    // Positions behind the edit move with their text; those inside the
    // removed text collapse to its start.
    void shift_spans(std::size_t start, std::size_t removed, std::size_t inserted) {
        auto move = [&](std::size_t& p) {
            if (p <= start) return;
            p = p >= start + removed ? p - removed + inserted : start;
        };
        for (auto* span : spans) { move(span->start); move(span->end); }
    }

    std::uint16_t intern(const CharFormat& f) {
        for (std::size_t i = 0; i < char_table.size(); ++i) if (char_table[i] == f) return std::uint16_t(i);
        // Undo records hold indices, so the table only grows; a document
        // with 65535 distinct formats falls back to the first one.
        if (char_table.size() >= 0xffff) return 0;
        char_table.push_back(f);
        return std::uint16_t(char_table.size() - 1);
    }
    std::uint16_t intern(const ParaFormat& f) {
        for (std::size_t i = 0; i < para_table.size(); ++i) if (para_table[i] == f) return std::uint16_t(i);
        if (para_table.size() >= 0xffff) return 0;
        para_table.push_back(f);
        return std::uint16_t(para_table.size() - 1);
    }

    std::size_t size() const { return text.size(); }

    // [first, last) of the paragraph containing position p (excluding its mark).
    std::size_t paragraph_start(std::size_t p) const {
        p = std::min(p, text.size());
        if (!crlf) {
            while (p > 0 && text[p - 1] != u'\r') --p;
            return p;
        }
        // Marks have one to three characters: walk over those before p.
        auto breaks = [&](std::size_t i) { return text[i] == u'\r' || text[i] == u'\n'; };
        auto at = p;
        while (at > 0 && breaks(at - 1)) --at;
        while (at > 0 && !breaks(at - 1)) --at;
        for (;;) {
            const auto end = paragraph_end(at), next = end + mark_length(end);
            if (next == end || next > p) return at;
            at = next;
        }
    }
    std::size_t paragraph_end(std::size_t p) const {
        while (p < text.size() && !mark_length(p)) ++p;
        return p;
    }
    // The paragraph mark at a position. RichEdit 1.0 keeps the text as it
    // came: CR LF, CR CR LF, a lone LF, and a lone CR except at the end.
    std::size_t mark_length(std::size_t end) const {
        if (end >= text.size()) return 0;
        if (!crlf) return text[end] == u'\r';
        if (text[end] == u'\n') return 1;
        if (text[end] != u'\r' || end + 1 >= text.size()) return 0;
        if (text[end + 1] == u'\n') return 2;
        return text[end + 1] == u'\r' && end + 2 < text.size() && text[end + 2] == u'\n' ? 3 : 1;
    }
    std::uint16_t para_at(std::size_t p) const {
        const auto end = paragraph_end(p);
        return end < paras.size() ? paras[end] : end_para;
    }

    // Replaces [start, start+count) and returns the record that undoes it.
    Change replace(std::size_t start, std::size_t count, std::u16string_view with, std::uint16_t format) {
        start = std::min(start, text.size());
        count = std::min(count, text.size() - start);
        Change undo{start, with.size(), text.substr(start, count),
                    {chars.begin() + start, chars.begin() + start + count},
                    {paras.begin() + start, paras.begin() + start + count}, end_para, end_char};
        shift_spans(start, count, with.size());
        // A paragraph split keeps the original format on both halves.
        const auto para = para_at(start + count);
        text.replace(start, count, with);
        chars.erase(chars.begin() + start, chars.begin() + start + count);
        paras.erase(paras.begin() + start, paras.begin() + start + count);
        chars.insert(chars.begin() + start, with.size(), format);
        paras.insert(paras.begin() + start, with.size(), para);
        return undo;
    }

    // Applies a record, returning its inverse.
    Change apply(const Change& change) {
        Change inverse{change.start, change.text.size(), text.substr(change.start, change.count),
                       {chars.begin() + change.start, chars.begin() + change.start + change.count},
                       {paras.begin() + change.start, paras.begin() + change.start + change.count}, end_para, end_char};
        inverse.kind = change.kind;
        inverse.group = change.group;
        if (inverse.text != change.text) shift_spans(change.start, change.count, change.text.size());
        text.replace(change.start, change.count, change.text);
        chars.erase(chars.begin() + change.start, chars.begin() + change.start + change.count);
        paras.erase(paras.begin() + change.start, paras.begin() + change.start + change.count);
        chars.insert(chars.begin() + change.start, change.chars.begin(), change.chars.end());
        paras.insert(paras.begin() + change.start, change.paras.begin(), change.paras.end());
        end_para = change.end_para;
        end_char = change.end_char;
        return inverse;
    }

    // A record of [start, end) before a format-only change.
    Change snapshot(std::size_t start, std::size_t end) const {
        end = std::min(end, text.size());
        start = std::min(start, end);
        return {start, end - start, text.substr(start, end - start),
                {chars.begin() + start, chars.begin() + end}, {paras.begin() + start, paras.begin() + end}, end_para, end_char};
    }

    void clear() {
        for (auto* span : spans) *span = {};
        if (text.capacity() > 4096) std::u16string().swap(text);
        else text.clear();
        if (chars.capacity() > 4096) std::vector<std::uint16_t>().swap(chars);
        else chars.clear();
        if (paras.capacity() > 4096) std::vector<std::uint16_t>().swap(paras);
        else paras.clear();
    }

    // Plain text of a range; with crlf, paragraph marks become CR LF.
    std::u16string range(std::size_t start, std::size_t end, bool use_crlf = false) const {
        end = std::min(end, text.size());
        start = std::min(start, end);
        std::u16string out;
        for (std::size_t i = start; i < end; ++i) {
            out.push_back(text[i]);
            if (use_crlf && !crlf && text[i] == u'\r') out.push_back(u'\n');
        }
        return out;
    }

    // Case-folded comparison for FR_MATCHCASE off. Only ASCII and Latin-1
    // letters fold, which is what the common UI searches need.
    static char16_t fold(char16_t c) {
        if ((c >= u'A' && c <= u'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7)) return char16_t(c + 32);
        return c;
    }
    static bool word_char(char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') ||
               c == u'_' || (c >= 0xc0 && c != 0xd7 && c != 0xf7);
    }

    // EM_FINDTEXT(EX): returns the start of the match or -1. A forward
    // search covers [min, max); a backward one, [max, min) from the end.
    long find(std::u16string_view needle, long min, long max, Word flags, std::size_t& found_end) const {
        const bool down = flags & 1, whole = flags & 2, exact = flags & 4;
        const long length = long(text.size());
        if (needle.empty() || min < 0) return -1;
        auto matches = [&](long at) {
            if (at < 0 || at + long(needle.size()) > length) return false;
            for (std::size_t i = 0; i < needle.size(); ++i) {
                auto a = text[at + i], b = needle[i];
                if (!exact) { a = fold(a); b = fold(b); }
                if (a != b) return false;
            }
            if (whole) {
                if (at > 0 && word_char(text[at - 1]) && word_char(text[at])) return false;
                const auto end = at + long(needle.size());
                if (end < length && word_char(text[end]) && word_char(text[end - 1])) return false;
            }
            return true;
        };
        if (down) {
            if (max < 0 || max > length) max = length;
            for (long at = min; at + long(needle.size()) <= max; ++at)
                if (matches(at)) { found_end = at + needle.size(); return at; }
        } else {
            // The search runs back from min. A max above it names no limit.
            min = std::min(min, length);
            if (max < 0 || max > min) max = 0;
            for (long at = min - long(needle.size()); at >= max; --at)
                if (matches(at)) { found_end = at + needle.size(); return at; }
        }
        return -1;
    }

};

} // namespace transmute::win64::richedit
