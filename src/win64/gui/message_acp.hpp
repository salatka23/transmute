#pragma once

#include "win64/runtime/files.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace transmute::win64::acp {

// GetACP() is CP_UTF8. WM_CHAR and WM_SYSCHAR deliver individual code
// units, so a sequence can cross calls. Keep the four message types and
// posted/sent paths separate. No state lives in a host locale or HWND.
inline bool character(unsigned id) {
    return id==0x102 || id==0x103 || id==0x106 || id==0x107;
}
inline unsigned slot(unsigned id) { return (id&1) | ((id&4)>>1); }
inline bool high(char16_t c) { return c>=0xd800 && c<0xdc00; }
inline bool low(char16_t c) { return c>=0xdc00 && c<0xe000; }

struct Decoder {
    std::uint32_t scalar{};
    unsigned remaining{},lower{0x80},upper{0xbf};

    bool continuation(unsigned char ch) const { return ch>=lower && ch<=upper; }

    void append(std::u16string& result,unsigned char ch) {
        if (remaining && !continuation(ch)) {
            result.push_back(u'\ufffd');
            remaining=0;
        }
        if (!remaining) {
            if (ch<0x80) result.push_back(ch);
            else if (ch<0xc2 || ch>0xf4) result.push_back(u'\ufffd');
            else {
                remaining=ch<0xe0 ? 1 : ch<0xf0 ? 2 : 3;
                // Restrict the first continuation to exclude overlong
                // encodings, surrogates and values greater than U+10FFFF.
                lower=ch==0xe0 ? 0xa0 : ch==0xf0 ? 0x90 : 0x80;
                upper=ch==0xed ? 0x9f : ch==0xf4 ? 0x8f : 0xbf;
                scalar=ch & (0x3f>>remaining);
            }
            return;
        }
        lower=0x80;
        upper=0xbf;
        scalar=(scalar<<6)|(ch&0x3f);
        if (--remaining) return;
        if (scalar<0x10000) result.push_back(char16_t(scalar));
        else {
            auto cp=scalar-0x10000;
            result.push_back(char16_t(0xd800+(cp>>10)));
            result.push_back(char16_t(0xdc00+(cp&1023)));
        }
    }

    std::u16string take(unsigned char ch) {
        std::u16string text;
        append(text,ch);
        return text;
    }
};

inline std::u16string decode(std::string_view bytes) {
    Decoder decoder;
    std::u16string result;
    result.reserve(bytes.size());
    for (unsigned char ch : bytes) decoder.append(result,ch);
    if (decoder.remaining) result.push_back(u'\ufffd');
    return result;
}

inline std::string encode(std::u16string_view text) {
    try { return utf8(text); }
    catch (const FileError&) {
        std::u16string valid(text);
        for (std::size_t i=0;i<valid.size();++i) {
            if (high(valid[i]) && i+1<valid.size() && low(valid[i+1])) ++i;
            else if (high(valid[i]) || low(valid[i])) valid[i]=u'\ufffd';
        }
        return utf8(valid);
    }
}

struct Stream {
    std::array<Decoder,4> incoming;
    std::array<char16_t,4> lead{};

    std::string emit(unsigned id,char16_t ch) {
        auto& pending=lead[slot(id)];
        auto previous=std::exchange(pending,char16_t{});
        std::u16string text;
        if (previous) text.push_back(previous);
        if (high(ch)) pending=ch;
        else text.push_back(ch);
        return encode(text);
    }
};

// System messages with pointer parameters cannot be posted asynchronously.
// Messages owned by applications (WM_USER and higher) are opaque scalars.
inline bool sync_only(unsigned id) {
    switch (id) {
    case 0x1: case 0xc: case 0xd: case 0x1a: case 0x1b: case 0x24:
    case 0x2b: case 0x2c: case 0x2d: case 0x39: case 0x46: case 0x47:
    case 0x4a: case 0x4e: case 0x7c: case 0x7d: case 0x81: case 0x83:
    case 0xc2: case 0xc4: case 0xd0: case 0xdc: case 0xdd:
    case 0x214: case 0x216: case 0x220: case 0x229: case 0x2e0:
    // Edit, combo box and list box messages that take a buffer, string
    // or rectangle.
    case 0xb0: case 0xb2: case 0xb3: case 0xb4: case 0xcb:
    case 0x143: case 0x145: case 0x148: case 0x14a: case 0x14c: case 0x14d:
    case 0x152: case 0x158: case 0x164:
    case 0x180: case 0x181: case 0x189: case 0x18c: case 0x18d: case 0x18f:
    case 0x191: case 0x192: case 0x196: case 0x198: case 0x1a2:
        return true;
    default: return false;
    }
}

// The same for one message: WM_DEVICECHANGE events with the 0x8000 bit
// carry a DEV_BROADCAST pointer.
inline bool sync_only(unsigned id, std::uint64_t w) {
    return sync_only(id) || (id == 0x219 && (w & 0x8000));
}

} // namespace transmute::win64::acp
