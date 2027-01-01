#include "win64/gui/richedit_rtf.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>

namespace transmute::win64::richedit::rtf {

char16_t windows1252(unsigned char byte) {
    static constexpr char16_t high[32]{
        0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039,
        0x0152, 0x008d, 0x017d, 0x008f, 0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
        0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178};
    return byte >= 0x80 && byte < 0xa0 ? high[byte - 0x80] : char16_t(byte);
}

bool detect(std::string_view bytes) {
    return bytes.starts_with("{\\rtf") || bytes.starts_with("{\\urtf");
}

namespace {

enum class Destination { Text, FontTable, FontName, ColorTable, Skip, FieldInstruction, Numbering, Before, After };

struct Font {
    std::u16string name;
    std::uint8_t charset{1}, pitch{};
};

struct State {
    CharFormat chars;
    ParaFormat para;
    Destination destination{Destination::Text};
    int unicode_skip{1};
    int font{-1};
};

class Reader {
public:
    Reader(std::string_view input, const CharFormat& base, const ParaFormat& para) : in_(input) {
        state_.chars = base;
        state_.para = para;
        base_ = base;
        base_para_ = para;
    }

    Parsed run() {
        while (at_ < in_.size()) {
            const char ch = in_[at_];
            if (ch == '{') {
                ++at_;
                flush_bytes();
                stack_.push_back(state_);
                if (state_.destination == Destination::FontTable) {
                    state_.destination = Destination::FontName;
                    current_font_ = {};
                    current_font_index_ = -1;
                }
                continue;
            }
            if (ch == '}') {
                ++at_;
                flush_bytes();
                end_group();
                if (stack_.empty()) break;
                const auto ended = state_.destination;
                state_ = stack_.back();
                stack_.pop_back();
                if (ended == Destination::Numbering && state_.destination != Destination::Numbering) numbered();
                if (stack_.empty()) break;    // what follows the document is not text
                continue;
            }
            if (ch == '\\') {
                ++at_;
                control();
                continue;
            }
            ++at_;
            if (ch == '\r' || ch == '\n') continue;
            if (skipping_ > 0) { --skipping_; continue; }
            byte(static_cast<unsigned char>(ch));
        }
        flush_bytes();
        // Text after the last \par takes the properties in effect at the end.
        for (std::size_t i = paragraph_start_; i < out_.text.size(); ++i) out_.paras[i] = state_.para;
        out_.last = state_.para;
        out_.last_set = para_seen_;
        out_.last_char = state_.chars;
        return std::move(out_);
    }

private:
    std::string_view in_;
    std::size_t at_{};
    State state_;
    std::vector<State> stack_;
    CharFormat base_;
    ParaFormat base_para_;
    Parsed out_;
    std::size_t paragraph_start_{};
    std::map<int, Font> fonts_;
    Font current_font_;
    int current_font_index_{-1};
    std::vector<Word> colors_;
    std::optional<Word> pending_color_;
    int red_{}, green_{}, blue_{};
    bool color_set_{};
    std::string bytes_;                       // \'hh and literal bytes awaiting decoding
    int skipping_{};                          // characters to skip after \uN
    bool para_seen_{};
    int code_page_{1252};
    // The {\*\pn ...} group of the paragraph numbering properties.
    ParaFormat list_;
    std::string before_, after_;

    void numbered() {
        auto& p = state_.para;
        p.numbering = list_.numbering;
        p.numbering_start = list_.numbering_start;
        p.numbering_tab = list_.numbering_tab;
        p.numbering_style = list_.numbering < 2 ? 0 : before_ == "(" && after_ == ")" ? 0x100 :
                            after_ == ")" ? 0 : after_ == "." ? 0x200 : 0x300;
        para_seen_ = true;
    }

    void emit(char16_t ch) {
        if (state_.destination == Destination::FontName) {
            if (ch != u';') current_font_.name.push_back(ch);
            else store_font();
            return;
        }
        if (state_.destination != Destination::Text) return;
        out_.text.push_back(ch);
        out_.chars.push_back(state_.chars);
        out_.paras.push_back(state_.para);
    }

    void byte(unsigned char b) {
        if (state_.destination == Destination::ColorTable) {
            if (b == ';') {
                colors_.push_back(color_set_ ? (Word(red_) | (Word(green_) << 8) | (Word(blue_) << 16)) : 0xffffffffu);
                red_ = green_ = blue_ = 0;
                color_set_ = false;
            }
            return;
        }
        if (state_.destination == Destination::Before) before_.push_back(char(b));
        if (state_.destination == Destination::After) after_.push_back(char(b));
        if (state_.destination != Destination::Text && state_.destination != Destination::FontName &&
            state_.destination != Destination::FontTable) return;
        if (!b) b = ' ';
        bytes_.push_back(char(b));
    }

    void flush_bytes() {
        if (bytes_.empty()) return;
        const auto pending = std::move(bytes_);
        bytes_.clear();
        if (code_page_ == 65001) {
            // UTF-8 in \ansicpg65001 documents.
            std::size_t i = 0;
            while (i < pending.size()) {
                const auto c = static_cast<unsigned char>(pending[i]);
                unsigned n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
                char32_t value = n == 1 ? c : c & (0x3f >> (n - 1));
                for (unsigned k = 1; k < n && i + k < pending.size(); ++k)
                    value = (value << 6) | (static_cast<unsigned char>(pending[i + k]) & 0x3f);
                i += n;
                if (value >= 0x10000) {
                    value -= 0x10000;
                    emit(char16_t(0xd800 + (value >> 10)));
                    emit(char16_t(0xdc00 + (value & 0x3ff)));
                } else emit(char16_t(value));
            }
            return;
        }
        for (char b : pending) emit(windows1252(static_cast<unsigned char>(b)));
    }

    void store_font() {
        while (!current_font_.name.empty() && current_font_.name.back() == u' ') current_font_.name.pop_back();
        if (current_font_index_ >= 0) fonts_[current_font_index_] = current_font_;
        current_font_ = {};
    }

    void end_group() {
        if (state_.destination == Destination::FontName && !current_font_.name.empty()) store_font();
    }

    Word color(int index) const {
        if (index <= 0 || index >= int(colors_.size()) || colors_[index] == 0xffffffffu) return 0xffffffffu;
        return colors_[index];
    }

    void paragraph_mark() {
        flush_bytes();
        if (state_.destination != Destination::Text) return;
        out_.text.push_back(u'\r');
        out_.chars.push_back(state_.chars);
        out_.paras.push_back(state_.para);
        for (std::size_t i = paragraph_start_; i < out_.text.size(); ++i) out_.paras[i] = state_.para;
        paragraph_start_ = out_.text.size();
    }

    void control() {
        if (at_ >= in_.size()) return;
        const char first = in_[at_];
        if (!std::isalpha(static_cast<unsigned char>(first))) {
            ++at_;
            switch (first) {
            case '\'': {
                if (at_ + 2 > in_.size()) return;
                const auto value = std::strtol(std::string(in_.substr(at_, 2)).c_str(), nullptr, 16);
                at_ += 2;
                if (skipping_ > 0) { --skipping_; return; }
                byte(static_cast<unsigned char>(value));
                return;
            }
            case '*': state_.destination = Destination::Skip; return;
            case '~': flush_bytes(); emit(0xa0); return;
            case '-': flush_bytes(); emit(0xad); return;
            case '_': flush_bytes(); emit(0x2011); return;
            case '\r': case '\n': paragraph_mark(); return;
            case '\\': case '{': case '}':
                if (skipping_ > 0) { --skipping_; return; }
                byte(static_cast<unsigned char>(first));
                return;
            default: return;
            }
        }
        std::size_t start = at_;
        while (at_ < in_.size() && std::isalpha(static_cast<unsigned char>(in_[at_]))) ++at_;
        const std::string word(in_.substr(start, at_ - start));
        bool has_value = false;
        long value = 0;
        if (at_ < in_.size() && (in_[at_] == '-' || std::isdigit(static_cast<unsigned char>(in_[at_])))) {
            const auto number = at_;
            ++at_;
            while (at_ < in_.size() && std::isdigit(static_cast<unsigned char>(in_[at_]))) ++at_;
            value = std::strtol(std::string(in_.substr(number, at_ - number)).c_str(), nullptr, 10);
            has_value = true;
        }
        if (at_ < in_.size() && in_[at_] == ' ') ++at_;
        apply(word, has_value, value);
    }

    void apply(const std::string& word, bool has_value, long value) {
        auto& f = state_.chars;
        auto& p = state_.para;
        const bool on = !has_value || value != 0;
        auto effect = [&](Word bit) { f.effects = on ? f.effects | bit : f.effects & ~bit; };
        if (word == "u") {
            flush_bytes();
            if (skipping_ > 0) { --skipping_; return; }
            emit(char16_t(value < 0 ? value + 65536 : value));
            skipping_ = state_.unicode_skip;
            return;
        }
        // Text-producing words (sorted for binary search).
        constexpr std::pair<std::string_view, char16_t> symbols[]{
            {"bullet", 0x2022}, {"cell", u'\t'}, {"emdash", 0x2014}, {"emspace", u' '},
            {"endash", 0x2013}, {"enspace", u' '}, {"ldblquote", 0x201c}, {"line", 0x0b},
            {"lquote", 0x2018}, {"ltrmark", 0x200e}, {"qmspace", 0x2005}, {"rdblquote", 0x201d},
            {"rquote", 0x2019}, {"rtlmark", 0x200f}, {"tab", u'\t'}, {"zwj", 0x200d},
            {"zwnj", 0x200c}};
        if (auto it = std::ranges::lower_bound(symbols, std::string_view(word), {}, &std::pair<std::string_view, char16_t>::first);
            it != std::end(symbols) && it->first == word) {
            flush_bytes();
            if (skipping_ > 0) { --skipping_; return; }
            emit(it->second);
            return;
        }
        if (word == "par" || word == "row" || word == "sect" || word == "page") { paragraph_mark(); return; }
        flush_bytes();
        // Destinations.
        if (word == "pn" && state_.destination == Destination::Skip) {
            state_.destination = Destination::Numbering;
            list_ = {};
            before_.clear();
            after_.clear();
            return;
        }
        if (state_.destination == Destination::Numbering) {
            constexpr std::pair<std::string_view, std::uint16_t> kinds[]{
                {"pndec", 2}, {"pnlcltr", 3}, {"pnlcrm", 5}, {"pnlvlblt", 1}, {"pnlvlbody", 2},
                {"pnlvlcont", 0}, {"pnucltr", 4}, {"pnucrm", 6}};
            if (auto it = std::ranges::lower_bound(kinds, std::string_view(word), {}, &std::pair<std::string_view, std::uint16_t>::first);
                it != std::end(kinds) && it->first == word) list_.numbering = it->second;
            else if (word == "pnstart") list_.numbering_start = std::uint16_t(value);
            else if (word == "pnindent") list_.numbering_tab = std::uint16_t(value);
            else if (word == "pntxtb") state_.destination = Destination::Before;
            else if (word == "pntxta") state_.destination = Destination::After;
            return;
        }
        if (word == "pntext") { state_.destination = Destination::Skip; return; }
        if (word == "fonttbl") { state_.destination = Destination::FontTable; return; }
        if (word == "colortbl") { state_.destination = Destination::ColorTable; colors_.clear(); return; }
        if (word == "fldinst") { state_.destination = Destination::FieldInstruction; return; }
        if (word == "fldrslt") { state_.destination = Destination::Text; return; }
        static const char* skipped[]{
            "info", "stylesheet", "pict", "object", "header", "footer", "headerl", "headerr", "headerf",
            "footerl", "footerr", "footerf", "footnote", "listtable", "listoverridetable", "rsidtbl",
            "generator", "xmlnstbl", "latentstyles", "themedata", "colorschememapping", "datastore",
            "mmathPr", "pgdsctbl", "filetbl", "revtbl", "author", "operator", "title", "subject",
            "comment", "keywords", "doccomm", "bkmkstart", "bkmkend", "nonshppict", "shp", "private"};
        for (auto name : skipped) if (word == name) { state_.destination = Destination::Skip; return; }
        if (state_.destination == Destination::ColorTable) {
            if (word == "red") { red_ = int(value); color_set_ = true; }
            else if (word == "green") { green_ = int(value); color_set_ = true; }
            else if (word == "blue") { blue_ = int(value); color_set_ = true; }
            return;
        }
        if (state_.destination == Destination::FontTable || state_.destination == Destination::FontName) {
            if (word == "f") {
                if (state_.destination == Destination::FontTable) {
                    // A font table without inner groups: "\f0\fswiss Arial;".
                    state_.destination = Destination::FontName;
                }
                current_font_index_ = int(value);
                current_font_ = {};
            } else if (word == "fcharset") current_font_.charset = std::uint8_t(value);
            else if (word == "fnil" || word == "froman" || word == "fswiss" || word == "fmodern" ||
                     word == "fscript" || word == "fdecor" || word == "ftech" || word == "fbidi") {
                constexpr std::pair<std::string_view, std::uint8_t> families[]{
                    {"fbidi", 0x00}, {"fdecor", 0x50}, {"fmodern", 0x30}, {"fnil", 0x00},
                    {"froman", 0x10}, {"fscript", 0x40}, {"fswiss", 0x20}, {"ftech", 0x00}};
                auto it = std::ranges::lower_bound(families, std::string_view(word), {}, &std::pair<std::string_view, std::uint8_t>::first);
                current_font_.pitch = std::uint8_t((current_font_.pitch & 0x0f) | it->second);
            } else if (word == "fprq") current_font_.pitch = std::uint8_t((current_font_.pitch & 0xf0) | (value & 3));
            return;
        }
        if (state_.destination != Destination::Text) return;
        // Document properties.
        if (word == "ansicpg") { code_page_ = int(value); return; }
        if (word == "uc") { state_.unicode_skip = int(std::max(0L, value)); return; }
        // Character properties.
        if (word == "plain") {
            const auto face = f.face;
            const auto charset = f.charset;
            const auto pitch = f.pitch;
            f = base_;
            f.effects = (base_.effects & (cfe_autocolor | cfe_autobackcolor)) | cfe_autocolor | cfe_autobackcolor;
            f.height = 240;
            f.face = face;
            f.charset = charset;
            f.pitch = pitch;
            return;
        }
        if (word == "b") { effect(cfm_bold); f.weight = on ? 700 : 400; return; }
        if (word == "i") { effect(cfm_italic); return; }
        if (word == "ul" || word == "uld" || word == "uldb" || word == "ulw" || word == "uldash" ||
            word == "ulwave" || word == "ulth") {
            effect(cfm_underline);
            f.underline_type = on ? 1 : 0;
            return;
        }
        if (word == "ulnone") { f.effects &= ~cfm_underline; f.underline_type = 0; return; }
        if (word == "strike" || word == "striked") { effect(cfm_strikeout); return; }
        if (word == "v") { effect(cfm_hidden); return; }
        if (word == "caps") { effect(cfm_allcaps); return; }
        if (word == "scaps") { effect(cfm_smallcaps); return; }
        if (word == "outl") { effect(cfm_outline); return; }
        if (word == "shad") { effect(cfm_shadow); return; }
        if (word == "embo") { effect(cfm_emboss); return; }
        if (word == "impr") { effect(cfm_imprint); return; }
        if (word == "protect") { effect(cfm_protected); return; }
        if (word == "sub") { f.effects = (f.effects & ~cfm_subscript) | cfe_subscript; return; }
        if (word == "super") { f.effects = (f.effects & ~cfm_subscript) | cfe_superscript; return; }
        if (word == "nosupersub") { f.effects &= ~cfm_subscript; return; }
        if (word == "up") { f.offset = int(has_value ? value : 6) * 10; return; }
        if (word == "dn") { f.offset = -int(has_value ? value : 6) * 10; return; }
        if (word == "fs") { f.height = int(has_value ? value : 24) * 10; return; }
        if (word == "expndtw") { f.spacing = std::int16_t(value); return; }
        if (word == "lang") { f.lcid = Word(value); return; }
        if (word == "f") {
            state_.font = int(value);
            if (auto it = fonts_.find(int(value)); it != fonts_.end()) {
                f.face = it->second.name;
                f.charset = it->second.charset;
                f.pitch = it->second.pitch;
            }
            return;
        }
        if (word == "cf") {
            const auto c = color(int(value));
            if (c == 0xffffffffu) f.effects |= cfe_autocolor;
            else { f.effects &= ~cfe_autocolor; f.color = c; }
            return;
        }
        if (word == "cb" || word == "highlight" || word == "chcbpat") {
            const auto c = color(int(value));
            if (c == 0xffffffffu) f.effects |= cfe_autobackcolor;
            else { f.effects &= ~cfe_autobackcolor; f.back = c; }
            return;
        }
        // Paragraph properties.
        if (word == "pard") { p = base_para_; para_seen_ = true; return; }
        para_seen_ = true;
        if (word == "ql") { p.alignment = 1; return; }
        if (word == "qr") { p.alignment = 2; return; }
        if (word == "qc") { p.alignment = 3; return; }
        if (word == "qj") { p.alignment = 4; return; }
        // \li is the indent of the lines after the first, whose own indent
        // is \li plus \fi.
        if (word == "li") { p.start = int(value) - p.offset; return; }
        if (word == "ri") { p.right = int(value); return; }
        if (word == "fi") { p.start += p.offset + int(value); p.offset = -int(value); return; }
        if (word == "sb") { p.before = int(value); return; }
        if (word == "sa") { p.after = int(value); return; }
        if (word == "sl") { p.line = int(value); p.rule = value ? 4 : 0; return; }
        if (word == "slmult") { if (value) p.rule = 5; return; }
        if (word == "tx") { if (p.tabs.size() < 32) p.tabs.push_back(int(value)); return; }
        if (word == "rtlpar") { p.effects |= 1; return; }
        if (word == "ltrpar") { p.effects &= ~1; return; }
        para_seen_ = para_seen_ || false;
    }
};

std::string number(long value) { return std::to_string(value); }

} // namespace

Parsed read(std::string_view bytes, const CharFormat& base, const ParaFormat& para) {
    Reader reader(bytes, base, para);
    return reader.run();
}

std::string write(const Document& document, std::size_t start, std::size_t end, const CharFormat& default_format, bool final) {
    end = std::min(end, document.text.size());
    start = std::min(start, end);
    // Collect fonts and colours in first-use order.
    std::vector<std::pair<std::u16string, std::uint8_t>> fonts;
    std::vector<Word> colors;
    auto font_index = [&](const CharFormat& f) {
        for (std::size_t i = 0; i < fonts.size(); ++i) if (fonts[i].first == f.face) return int(i);
        fonts.push_back({f.face, f.charset});
        return int(fonts.size() - 1);
    };
    auto color_index = [&](Word c) {
        for (std::size_t i = 0; i < colors.size(); ++i) if (colors[i] == c) return int(i + 1);
        colors.push_back(c);
        return int(colors.size());
    };
    font_index(default_format);
    for (std::size_t i = start; i < end; ++i) {
        const auto& f = document.char_table[document.chars[i]];
        font_index(f);
        if (!(f.effects & cfe_autocolor)) color_index(f.color);
        if (!(f.effects & cfe_autobackcolor)) color_index(f.back);
    }
    if (final) {
        const auto& f = document.char_table[document.end_char];
        font_index(f);
        if (!(f.effects & cfe_autocolor)) color_index(f.color);
        if (!(f.effects & cfe_autobackcolor)) color_index(f.back);
    }
    auto ascii = [](std::u16string_view text) {
        std::string out;
        for (auto c : text) {
            if (c < 0x80 && c != '\\' && c != '{' && c != '}') out.push_back(char(c));
            else if (c < 0x100) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\'%02x", unsigned(c));
                out += buffer;
            } else out += "\\u" + number(std::int16_t(c)) + "?";
        }
        return out;
    };
    std::string out = "{\\rtf1\\ansi\\ansicpg1252\\deff0\\nouicompat\\deflang1033{\\fonttbl";
    for (std::size_t i = 0; i < fonts.size(); ++i)
        out += "{\\f" + number(long(i)) + "\\fnil\\fcharset" + number(fonts[i].second == 1 ? 0 : fonts[i].second) +
               " " + ascii(fonts[i].first) + ";}";
    out += "}\r\n";
    if (!colors.empty()) {
        out += "{\\colortbl ;";
        for (auto c : colors)
            out += "\\red" + number(c & 0xff) + "\\green" + number((c >> 8) & 0xff) + "\\blue" + number((c >> 16) & 0xff) + ";";
        out += "}\r\n";
    }
    out += "\\viewkind4\\uc1 ";
    std::optional<CharFormat> current;
    std::optional<ParaFormat> para;
    auto paragraph = [&](const ParaFormat& p) {
        out += "\\pard";
        if (p.alignment == 2) out += "\\qr";
        else if (p.alignment == 3) out += "\\qc";
        else if (p.alignment == 4) out += "\\qj";
        if (p.start + p.offset) out += "\\li" + number(p.start + p.offset);
        if (p.right) out += "\\ri" + number(p.right);
        if (p.offset) out += "\\fi" + number(-p.offset);
        if (p.before) out += "\\sb" + number(p.before);
        if (p.after) out += "\\sa" + number(p.after);
        for (auto t : p.tabs) out += "\\tx" + number(t);
        if (p.effects & 1) out += "\\rtlpar";
        if (p.numbering) {
            static constexpr const char* kinds[]{"", "\\pnlvlblt", "\\pnlvlbody\\pndec", "\\pnlvlbody\\pnlcltr",
                                                 "\\pnlvlbody\\pnucltr", "\\pnlvlbody\\pnlcrm", "\\pnlvlbody\\pnucrm"};
            out += std::string("{\\*\\pn") + kinds[std::min<std::size_t>(p.numbering, 6)] + "\\pnindent" + number(p.numbering_tab);
            if (p.numbering > 1) {
                out += "\\pnstart" + number(p.numbering_start);
                const auto kind = p.numbering_style & 0xf00;
                if (kind == 0x100) out += "{\\pntxtb(}";
                if (kind == 0 || kind == 0x100) out += "{\\pntxta)}";
                if (kind == 0x200) out += "{\\pntxta.}";
            } else out += "{\\pntxtb\\'b7}";
            out += "}";
        }
    };
    auto character = [&](const CharFormat& f) {
        std::string run;
        if (!current || current->face != f.face) run += "\\f" + number(font_index(f));
        auto toggle = [&](Word bit, const char* word) {
            const bool now = f.effects & bit, before = current ? (current->effects & bit) != 0 : false;
            if (now != before) run += std::string("\\") + word + (now ? "" : "0");
        };
        toggle(cfm_bold, "b");
        toggle(cfm_italic, "i");
        if (!current || (current->effects & cfm_underline) != (f.effects & cfm_underline))
            run += (f.effects & cfm_underline) ? "\\ul" : "\\ulnone";
        toggle(cfm_strikeout, "strike");
        toggle(cfm_hidden, "v");
        if (!current || (current->effects & cfm_subscript) != (f.effects & cfm_subscript))
            run += (f.effects & cfe_subscript) ? "\\sub" : (f.effects & cfe_superscript) ? "\\super" : "\\nosupersub";
        if (!current || current->color != f.color || (current->effects & cfe_autocolor) != (f.effects & cfe_autocolor))
            run += "\\cf" + number((f.effects & cfe_autocolor) ? 0 : color_index(f.color));
        if (!current || current->back != f.back ||
            (current->effects & cfe_autobackcolor) != (f.effects & cfe_autobackcolor))
            if (!(f.effects & cfe_autobackcolor) || current) run += "\\highlight" + number((f.effects & cfe_autobackcolor) ? 0 : color_index(f.back));
        if (!current || current->offset != f.offset) {
            if (f.offset > 0) run += "\\up" + number(f.offset / 10);
            else if (f.offset < 0) run += "\\dn" + number(-f.offset / 10);
            else if (current) run += "\\up0";
        }
        if (!current || current->height != f.height) run += "\\fs" + number(f.height / 10);
        current = f;
        if (!run.empty()) out += run + " ";
    };
    for (std::size_t i = start; i < end; ++i) {
        const auto& p = document.para_table[document.paras[i]];
        if (!para || !(*para == p)) {
            paragraph(p);
            para = p;
            current.reset();
        }
        character(document.char_table[document.chars[i]]);
        const auto c = document.text[i];
        if (const auto mark = document.mark_length(i)) {
            out += "\\par\r\n";
            i += mark - 1;
            continue;
        }
        if (c == u'\r') continue;
        if (c == u'\t') { out += "\\tab "; continue; }
        if (c == 0x0b) { out += "\\line "; continue; }
        out += ascii(std::u16string_view(&c, 1));
    }
    if (final) {
        const auto& p = document.para_table[document.end_para];
        if (!para || !(*para == p)) {
            paragraph(p);
            para = p;
            current.reset();
        }
        character(document.char_table[document.end_char]);
        out += "\\par\r\n";
    }
    if (!para) {
        // An empty range still describes the paragraph and default font.
        paragraph(document.para_table[document.end_para]);
        character(default_format);
    }
    out += "}\r\n";
    return out;
}

} // namespace transmute::win64::richedit::rtf
