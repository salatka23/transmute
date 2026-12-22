#pragma once

// Rich Text Format reading and writing for the RichEdit control, written
// from the public RTF 1.9.1 specification. The reader handles the document
// header (font and colour tables), character and paragraph properties,
// Unicode escapes, special characters and fields, and skips destinations
// it does not model (pictures, objects, style sheets, information groups).

#include "win64/gui/richedit_model.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::richedit::rtf {

struct Parsed {
    std::u16string text;                      // paragraphs end in U+000D
    std::vector<CharFormat> chars;            // one per text position
    std::vector<ParaFormat> paras;            // one per text position
    ParaFormat last;                          // the paragraph after the last \par
    bool last_set{};                          // the input set paragraph properties
    CharFormat last_char;                     // the character format at the end

    // A document's last \par ends its final paragraph, which a control
    // always has: replacing the whole text does not add an empty one.
    void drop_final_mark(bool line = false) {
        if (text.empty() || (text.back() != u'\r' && !(line && text.back() == 0x0b))) return;
        last = paras.back();
        last_char = chars.back();
        text.pop_back();
        chars.pop_back();
        paras.pop_back();
    }
    // RichEdit 1.0 marks are CR LF, and it has no other line break.
    void expand_marks() {
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] != u'\r' && text[i] != 0x0b) continue;
            text[i] = u'\r';
            text.insert(text.begin() + std::ptrdiff_t(i) + 1, u'\n');
            chars.insert(chars.begin() + std::ptrdiff_t(i) + 1, CharFormat(chars[i]));
            paras.insert(paras.begin() + std::ptrdiff_t(i) + 1, ParaFormat(paras[i]));
            ++i;
        }
    }
    // The text of a single-line control ends at the first mark.
    void keep_first_line() {
        const auto at = text.find(u'\r');
        if (at == text.npos) return;
        last = paras[at];
        last_char = chars[at];
        text.resize(at);
        chars.resize(at);
        paras.resize(at);
    }
};

bool detect(std::string_view bytes);

// `base` is the format that plain text takes before any control word.
Parsed read(std::string_view bytes, const CharFormat& base, const ParaFormat& para);

// [start, end) of the document as RTF. Paragraph marks become \par; with
// `final` the mark behind the text is part of the range.
std::string write(const Document& document, std::size_t start, std::size_t end,
                  const CharFormat& default_format, bool final = false);

// Windows-1252 bytes 0x80-0x9f; the rest of the page is Latin-1.
char16_t windows1252(unsigned char byte);

} // namespace transmute::win64::richedit::rtf
