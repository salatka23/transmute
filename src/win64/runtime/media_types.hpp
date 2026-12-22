#pragma once

#include <string_view>

namespace transmute::win64 {

// Files the DirectShow file source recognises by their contents. Windows
// setup writes these below HKEY_CLASSES_ROOT\Media Type, and players read them
// there; a new prefix gets the same. A pattern is a list of offset, length,
// mask and value, and all of them have to fit.
struct MediaTypePattern {
    std::u16string_view major, sub;
    std::string_view pattern;
};

namespace media_type {
inline constexpr std::u16string_view stream = u"{e436eb83-524f-11ce-9f53-0020af0ba770}", midi = u"{7364696d-0000-0010-8000-00aa00389b71}";
// File Source (Async.)
inline constexpr std::u16string_view source_filter = u"{e436ebb5-524f-11ce-9f53-0020af0ba770}";
}

inline constexpr MediaTypePattern media_type_patterns[] = {
    {media_type::stream, u"{e436eb88-524f-11ce-9f53-0020af0ba770}", "0,4,,52494646,8,4,,41564920"}, // AVI
    {media_type::stream, u"{e436eb8b-524f-11ce-9f53-0020af0ba770}", "0,4,,52494646,8,4,,57415645"}, // WAVE
    {media_type::stream, u"{e436eb84-524f-11ce-9f53-0020af0ba770}", "0,16,FFFFFFFFF100010001800001FFFFFFFF,000001BA2100010001800001000001BB"}, // MPEG-1 system
    {media_type::stream, u"{e436eb86-524f-11ce-9f53-0020af0ba770}", "0,4,,000001B3"}, // MPEG-1 video
    {media_type::stream, u"{e06d8022-db46-11cf-b4d1-00805f6cbbea}", "0,5,FFFFFFFFC0,000001BA40"}, // MPEG-2 program
    {media_type::stream, u"{e436eb87-524f-11ce-9f53-0020af0ba770}", "0,2,FFE0,FFE0"}, // MPEG audio
    {media_type::stream, u"{e436eb87-524f-11ce-9f53-0020af0ba770}", "0,10,FFFFFF00000080808080,49443300000000000000"}, // with an ID3 tag
    {media_type::stream, media_type::midi, "0,4,,4D546864"},
    {media_type::stream, u"{e436eb8c-524f-11ce-9f53-0020af0ba770}", "0,4,,2E736E64"}, // AU
    {media_type::stream, u"{e436eb8d-524f-11ce-9f53-0020af0ba770}", "0,4,,464F524D,8,4,,41494646"}, // AIFF
};

} // namespace transmute::win64
