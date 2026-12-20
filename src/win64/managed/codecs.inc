// Unicode scalar and maximal-subpart handling is independent of the host
// locale. CLI argument decoding rejects malformed bytes, while text readers
// consume malformed subsequences as replacement characters.
enum class Codec { Utf8, Utf16LE, Utf16BE, Utf32LE, Utf32BE, Ascii };
enum class BadText { Replace, Argument, Fallback };

void bad_text(BadText policy, bool encoding) {
    if (policy == BadText::Argument) fail("invalid UTF-8 argument");
    if (policy == BadText::Fallback)
        fault(encoding ? "System.Text.EncoderFallbackException" : "System.Text.DecoderFallbackException",
              "invalid Unicode data");
}

std::u16string decode_text(Bytes data, Codec codec, BadText policy = BadText::Replace) {
    std::u16string out;
    auto scalar = [&](Word cp) {
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            bad_text(policy,false);
            cp = 0xfffd;
        }
        constexpr auto max_units = Heap::limit / sizeof(char16_t);
        if (out.size() + 1 + (cp >= 0x10000) > max_units) fail("decoded text limit");
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out += static_cast<char16_t>(0xd800 + (cp >> 10));
            cp = 0xdc00 + (cp & 1023);
        }
        out += static_cast<char16_t>(cp);
    };
    if (codec == Codec::Ascii) {
        for (auto byte : data) scalar(byte < 128 ? byte : '?');
        return out;
    }
    if (codec == Codec::Utf8) {
        for (std::size_t i = 0; i < data.size();) {
            const Word lead = data[i++];
            if (lead < 128) {
                scalar(lead);
                continue;
            }
            if (lead < 0xc2 || lead > 0xf4) {
                scalar(UINT32_MAX);
                continue;
            }
            const unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
            Word cp = lead & (0x7f >> (count+1));
            for (unsigned j = 0; j < count; ++j) {
                const auto low = j ? 0x80 : lead == 0xe0 ? 0xa0 : lead == 0xf0 ? 0x90 : 0x80;
                const auto high = j ? 0xbf : lead == 0xed ? 0x9f : lead == 0xf4 ? 0x8f : 0xbf;
                if (i == data.size() || data[i] < low || data[i] > high) {
                    cp = UINT32_MAX;
                    break;
                }
                cp = (cp << 6) | (data[i++] & 63);
            }
            scalar(cp);
        }
        return out;
    }
    const unsigned size = codec == Codec::Utf16LE || codec == Codec::Utf16BE ? 2 : 4;
    const bool big = codec == Codec::Utf16BE || codec == Codec::Utf32BE;
    auto unit = [&](std::size_t i) {
        Word cp = 0;
        for (unsigned j = 0; j < size; ++j)
            cp = (cp << 8) | data[i+(big ? j : size-1-j)];
        return cp;
    };
    std::size_t i = 0;
    while (i+size <= data.size()) {
        auto cp = unit(i);
        i += size;
        if (size == 2 && cp >= 0xd800 && cp <= 0xdbff && i+size <= data.size()) {
            const auto low = unit(i);
            if (low >= 0xdc00 && low <= 0xdfff) {
                cp = 0x10000 + ((cp-0xd800) << 10) + low-0xdc00;
                i += size;
            }
        }
        scalar(cp);
    }
    if (i < data.size()) scalar(UINT32_MAX);
    return out;
}

std::string encode_text(std::u16string_view text, Codec codec, BadText policy = BadText::Replace) {
    std::string out;
    auto byte = [&](Word b) {
        if (out.size() == Heap::limit) fail("encoded text limit");
        out += static_cast<char>(b);
    };
    const bool big = codec == Codec::Utf16BE || codec == Codec::Utf32BE;
    auto unit = [&](Word cp, unsigned size) {
        for (unsigned j = 0; j < size; ++j) byte(cp >> (8*(big ? size-1-j : j)));
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        Word c = text[i];
        if (codec == Codec::Ascii) {
            byte(c < 128 ? c : '?');
            continue;
        }
        if (c >= 0xd800 && c <= 0xdfff) {
            if (c < 0xdc00 && i+1 < text.size() && text[i+1] >= 0xdc00 && text[i+1] <= 0xdfff)
                c = 0x10000 + ((c-0xd800) << 10) + text[++i]-0xdc00;
            else {
                bad_text(policy,true);
                c = 0xfffd;
            }
        }
        if (codec == Codec::Utf32LE || codec == Codec::Utf32BE) unit(c,4);
        else if (codec == Codec::Utf16LE || codec == Codec::Utf16BE) {
            if (c >= 0x10000) {
                c -= 0x10000;
                unit(0xd800 + (c >> 10),2);
                c = 0xdc00 + (c & 1023);
            }
            unit(c,2);
        } else if (c < 128) byte(c);
        else {
            if (c >= 0x10000) {
                byte(0xf0 | (c >> 18));
                byte(0x80 | ((c >> 12) & 63));
            } else if (c >= 0x800) byte(0xe0 | (c >> 12));
            if (c >= 0x800) byte(0x80 | ((c >> 6) & 63));
            else byte(0xc0 | (c >> 6));
            byte(0x80 | (c & 63));
        }
    }
    return out;
}

Bytes byte_view(std::string_view text) {
    return {reinterpret_cast<const Byte*>(text.data()),text.size()};
}

std::u16string widen(std::string_view text) { return decode_text(byte_view(text),Codec::Utf8,BadText::Argument); }
std::string narrow(std::u16string_view text) { return encode_text(text,Codec::Utf8); }
