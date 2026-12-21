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
};

bool detect(std::string_view bytes);

// `base` is the format that plain text takes before any control word.
Parsed read(std::string_view bytes, const CharFormat& base, const ParaFormat& para);

// [start, end) of the document as RTF. Paragraph marks become \par.
std::string write(const Document& document, std::size_t start, std::size_t end,
                  const CharFormat& default_format);

// Windows-1252 bytes 0x80-0x9f; the rest of the page is Latin-1.
char16_t windows1252(unsigned char byte);

} // namespace transmute::win64::richedit::rtf
