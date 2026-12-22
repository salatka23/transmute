// crypt32's conversions between binary data and text.
#include "win64/runtime/crypt_text.hpp"

#include "win64/runtime/service_util.hpp"

#include <algorithm>
#include <cstdio>

namespace transmute::win64 {
namespace crypt {

std::string base64(std::span<const std::uint8_t> data, bool wrap, std::string_view newline) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t line = 0;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const auto left = data.size()-i;
        const std::uint32_t chunk = std::uint32_t(data[i]) << 16 | (left > 1 ? data[i+1] << 8 : 0) | (left > 2 ? data[i+2] : 0);
        out += alphabet[chunk >> 18 & 63];
        out += alphabet[chunk >> 12 & 63];
        out += left > 1 ? alphabet[chunk >> 6 & 63] : '=';
        out += left > 2 ? alphabet[chunk & 63] : '=';
        if (wrap && (line += 4) == 64) { out += newline; line = 0; }
    }
    if (line) out += newline;
    return out;
}

std::optional<std::vector<std::uint8_t>> unbase64(std::string_view text) {
    std::vector<std::uint8_t> out;
    std::uint32_t group = 0;
    unsigned count = 0, padding = 0;
    for (const char ch : text) {
        int value;
        if (ch >= 'A' && ch <= 'Z') value = ch-'A';
        else if (ch >= 'a' && ch <= 'z') value = ch-'a'+26;
        else if (ch >= '0' && ch <= '9') value = ch-'0'+52;
        else if (ch == '+') value = 62;
        else if (ch == '/') value = 63;
        else if (ch == '=') {
            // A complete group before the padding ends the data as well.
            if (!count || count+ ++padding == 4) { padding = 4-count; break; }
            continue;
        }
        else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        else return std::nullopt;
        if (padding) return std::nullopt;
        group = group << 6 | std::uint32_t(value);
        if (++count == 4) {
            for (int shift = 16; shift >= 0; shift -= 8) out.push_back(std::uint8_t(group >> shift));
            group = 0;
            count = 0;
        }
    }
    if (!count) return out;
    if (padding && count+padding != 4) return std::nullopt;
    group <<= 6*(4-count);
    // One character carries only six bits, but still yields a byte.
    for (unsigned i = 0; i < std::max(count-1,1u); ++i) out.push_back(std::uint8_t(group >> (16-8*i)));
    return out;
}

std::optional<std::vector<std::uint8_t>> unarmor(std::string_view text, std::size_t* skipped) {
    constexpr std::string_view begin = "-----BEGIN ", end = "-----END ", dashes = "-----";
    const auto header = text.find(begin);
    if (header == text.npos) return std::nullopt;
    auto body = text.find(dashes,header+begin.size());
    if (body == text.npos) return std::nullopt;
    body += dashes.size();
    const auto trailer = text.find(end,body);
    if (trailer == text.npos || text.find(dashes,trailer+end.size()) == text.npos) return std::nullopt;
    if (skipped) *skipped = header;
    return unbase64(text.substr(body,trailer-body));
}

} // namespace crypt

namespace {
using Dword = std::uint32_t;
using service::Bytes;
using Context = CoreOps::Context;
constexpr Dword invalid_data = 13, invalid_parameter = 87, more_data = 234;
constexpr Dword no_newline = 0x40000000, no_return = 0x80000000;
enum Format : Dword {
    base64_header, base64_plain, binary, request_header, hex, hex_ascii, base64_any, any, hex_any, crl_header,
    hex_address, hex_ascii_address, hex_raw
};
constexpr char digits[] = "0123456789abcdef";

Bytes read(Context& x, Va address, std::size_t size) {
    Bytes out(size);
    if (size) x.m.read(address,out.data(),size);
    return out;
}

std::string hex_lines(const Bytes& data, std::string_view newline, bool address, bool ascii) {
    std::string out;
    for (std::size_t row = 0; row < data.size() || !row; row += 16) {
        const auto end = std::min(row+16,data.size());
        if (row && newline.empty()) out += ' ';
        if (address) {
            char text[16];
            std::snprintf(text,sizeof text,"%04zx    ",row);
            out += text;
        }
        std::string line;
        for (auto i = row; i < end; ++i) {
            if (i > row) line += i-row == 8 && !newline.empty() ? "  " : " ";
            line += digits[data[i] >> 4];
            line += digits[data[i] & 15];
        }
        if (ascii) {
            line.resize(newline.empty() ? 47 : 48,' ');
            line += "  ";
            for (auto i = row; i < end; ++i) line += data[i] >= 0x20 && data[i] < 0x7f ? char(data[i]) : '.';
        }
        out += line;
        out += newline;
    }
    return out;
}

// (data, length, flags, output, characters*)
Va binary_to_string(Context& x) {
    const auto flags = x.arg32(2), format = flags & 0xffff;
    const auto output = x.arg(3), size = x.arg(4);
    if (!x.arg(0) || !size) return x.fail(invalid_parameter);
    const auto data = read(x,x.arg(0),x.arg32(1));
    const auto given = x.m.read<Dword>(size);
    if (format == binary) {
        x.m.write(size,Dword(data.size()));
        if (!output) return 1;
        if (given < data.size()) return x.fail(more_data);
        if (!data.empty()) x.m.write(output,data.data(),data.size());
        return 1;
    }
    const std::string newline = flags & no_newline ? "" : flags & no_return ? "\n" : "\r\n";
    std::string text;
    auto armor = [&](const std::string& label) {
        text = "-----BEGIN "+label+"-----"+newline+crypt::base64(data,!newline.empty(),newline)+"-----END "+label+"-----"+newline;
    };
    switch (format) {
    case base64_header: armor("CERTIFICATE"); break;
    case request_header: armor("NEW CERTIFICATE REQUEST"); break;
    case crl_header: armor("X509 CRL"); break;
    case base64_plain: text = crypt::base64(data,!newline.empty(),newline); break;
    case hex: text = hex_lines(data,newline,false,false); break;
    case hex_ascii: text = hex_lines(data,newline,false,true); break;
    case hex_address: text = hex_lines(data,newline,true,false); break;
    case hex_ascii_address: text = hex_lines(data,newline,true,true); break;
    case hex_raw:
        for (const auto byte : data) { text += digits[byte >> 4]; text += digits[byte & 15]; }
        text += newline;
        break;
    default: return x.fail(invalid_parameter);
    }
    const auto needed = Dword(text.size()+1);
    if (!output) { x.m.write(size,needed); return 1; }
    if (given < needed) {
        // The ANSI form leaves what fits; for hexadecimal text that is a
        // whole number of bytes, and the size stays as it was.
        const bool raw = format == hex_raw, digits_only = raw || format == hex;
        if (!x.wide() && given) {
            if (!raw) x.m.write(output,text.data(),given);
            else if (given >= 3) {
                text.resize((given-1) & ~1u);
                x.m.write(output,text.c_str(),text.size()+1);
            }
        }
        if (!digits_only) x.m.write(size,needed);
        return x.fail(more_data);
    }
    const auto result = x.wide() ? service::encoded(service::widen(text),true) : Bytes(text.c_str(),text.c_str()+needed);
    x.m.write(output,result.data(),result.size());
    x.m.write(size,needed-1);
    return 1;
}

int hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch-'0';
    ch |= 0x20;
    return ch >= 'a' && ch <= 'f' ? ch-'a'+10 : -1;
}

struct Decoded { Bytes data; bool valid; };

// Pairs of digits; '-' and ',' may separate them as whitespace does.
Decoded read_hex(std::string_view text) {
    Decoded out{{},false};
    auto separator = [](char ch) { return ch == '-' || ch == ',' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    for (std::size_t i = 0; i < text.size();) {
        if (separator(text[i])) { ++i; continue; }
        const int high = hex_digit(text[i]), low = i+1 < text.size() ? hex_digit(text[i+1]) : -1;
        if (high < 0 || low < 0) return out;
        out.data.push_back(std::uint8_t(high << 4 | low));
        i += 2;
    }
    out.valid = true;
    return out;
}

// The dump formats: an optional address, up to 16 bytes, optional characters.
Decoded read_dump(std::string_view text, bool address, bool ascii) {
    Decoded out{{},false};
    while (!text.empty()) {
        const auto end = std::min(text.find('\n'),text.size());
        auto line = text.substr(0,end);
        text.remove_prefix(std::min(end+1,text.size()));
        auto blanks = [&] {
            std::size_t count = 0;
            while (!line.empty() && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r')) { line.remove_prefix(1); ++count; }
            return count;
        };
        blanks();
        if (address && !line.empty()) {
            std::size_t count = 0;
            while (!line.empty() && hex_digit(line[0]) >= 0) { line.remove_prefix(1); ++count; }
            if (count < 4 || !blanks()) return out;
        }
        for (unsigned i = 0; i < 16 && !line.empty(); ++i) {
            const int high = hex_digit(line[0]), low = line.size() > 1 ? hex_digit(line[1]) : -1;
            if (high < 0 || low < 0) return out;
            out.data.push_back(std::uint8_t(high << 4 | low));
            line.remove_prefix(2);
            if (blanks() > 2 && ascii) break;
        }
        if (!line.empty() && !ascii) return out;
    }
    out.valid = true;
    return out;
}

// (text, characters, flags, output, size*, skipped*, format*)
Va string_to_binary(Context& x) {
    const auto source = x.arg(0), output = x.arg(3), size = x.arg(4);
    const auto length = x.arg32(1), flags = x.arg32(2);
    if (!source || !size) return x.fail(invalid_parameter);
    std::string text;
    if (x.wide()) {
        std::u16string wide;
        if (length) { wide.resize(length); x.m.read(source,wide.data(),length*std::size_t(2)); }
        else wide = x.c.wide(source,1u << 26);
        if (wide.empty()) return x.fail(invalid_parameter);
        // Nothing outside ASCII is part of any format but the binary one.
        for (const auto ch : wide) text += ch < 0x80 || (flags & 0xffff) == binary ? char(ch) : '\x80';
    } else if (length) {
        text.resize(length);
        x.m.read(source,text.data(),length);
    } else text = x.c.narrow(source,1u << 26);

    Dword used = flags & 0xffff;
    std::size_t skipped = 0;
    Decoded result{{},false};
    auto take = [&](std::optional<Bytes> data, Dword format) {
        if (!data) return false;
        result = {std::move(*data),true};
        used = format;
        return true;
    };
    const bool is_hex = used == hex || used == hex_raw || used == hex_any;
    if (flags & no_return) return x.fail(invalid_data);
    switch (used) {
    case base64_header: case request_header: case crl_header: take(crypt::unarmor(text,&skipped),used); break;
    case base64_plain: take(crypt::unbase64(text),used); break;
    case binary: take(Bytes(text.begin(),text.end()),used); break;
    case base64_any: case any:
        if (take(crypt::unarmor(text,&skipped),base64_header) || take(crypt::unbase64(text),base64_plain)) break;
        if (used == any) take(Bytes(text.begin(),text.end()),binary);
        break;
    case hex: case hex_raw: result = read_hex(text); break;
    case hex_ascii: result = read_dump(text,false,true); break;
    case hex_address: result = read_dump(text,true,false); break;
    case hex_ascii_address: result = read_dump(text,true,true); break;
    case hex_any: {
        constexpr Dword order[]{hex_ascii_address,hex_address,hex,hex_ascii};
        for (const auto format : order) {
            result = format == hex ? read_hex(text) : read_dump(text,format != hex_ascii,format != hex_address);
            used = format;
            if (result.valid) break;
        }
        break;
    }
    default: return x.fail(invalid_parameter);
    }
    const auto given = x.m.read<Dword>(size);
    const auto needed = Dword(result.data.size());
    const bool fits = !output || given >= needed;
    if (x.arg(5)) x.m.write(x.arg(5),Dword(result.valid && fits ? skipped : 0));
    if (x.arg(6)) x.m.write(x.arg(6),Dword(result.valid && fits ? used : 0));
    // Hexadecimal digits are stored as they are read.
    if (output && needed && (is_hex || (result.valid && fits))) x.m.write(output,result.data.data(),std::min(given,needed));
    if (!result.valid) {
        if (!output && is_hex) x.m.write(size,Dword(0));
        return x.fail(invalid_data);
    }
    if (!fits) return x.fail(more_data);
    x.m.write(size,needed);
    return 1;
}

constexpr std::string_view C = "crypt32.dll";
constexpr CoreOps::Entry entries[]{
    {C,"CryptBinaryToStringA",binary_to_string}, {C,"CryptBinaryToStringW",binary_to_string},
    {C,"CryptStringToBinaryA",string_to_binary}, {C,"CryptStringToBinaryW",string_to_binary},
};
} // namespace

std::span<const CoreOps::Entry> CoreOps::crypt_text() { return entries; }

} // namespace transmute::win64
