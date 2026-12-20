#include "win64/runtime/format.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>

namespace transmute::win64 {
namespace {

constexpr int max_width = 4096;
constexpr std::size_t max_output = 1u << 20;
int bounded(std::int64_t n) {
    if (n > max_width || n < -max_width) throw std::length_error("excessive guest printf width");
    return static_cast<int>(n);
}

std::string read_text(Call& c, Va value, bool wide, int precision) {
    if (!value) return std::string("(null)").substr(0, precision);
    if (precision < 0) return wide ? utf8(c.wide(value)) : c.narrow(value);
    // Precision bounds the read, too. The guest need not supply a terminator.
    std::string text;
    if (!wide) {
        for (int i = 0; i < precision; ++i) {
            const auto ch = c.memory.read<char>(value + i);
            if (!ch) break;
            text.push_back(ch);
        }
    } else {
        for (Va i = 0; text.size() < static_cast<unsigned>(precision); ++i) {
            const auto ch = c.memory.read<char16_t>(value + 2*i);
            if (!ch) break;
            std::u16string cp(1, ch);
            if (ch >= 0xd800 && ch <= 0xdbff) cp += c.memory.read<char16_t>(value + 2*++i);
            auto bytes = utf8(cp);
            if (text.size() + bytes.size() > static_cast<unsigned>(precision)) break;
            text += bytes;
        }
    }
    return text;
}

std::u16string read_wide(Call& c, Va value, bool wide, int precision) {
    if (!value) return std::u16string(u"(null)").substr(0, precision);
    if (precision < 0) return wide ? c.wide(value) : utf16(c.narrow(value));
    std::u16string result;
    const auto limit = static_cast<std::size_t>(precision);
    while (result.size() < limit) {
        if (wide) {
            const auto ch = c.memory.read<char16_t>(value);
            if (!ch) break;
            result += ch;
            value += 2;
        } else {
            // The virtual ANSI code page is UTF-8. Decode at most one scalar
            // ahead so precision also bounds the source memory access.
            const auto byte = c.memory.read<std::uint8_t>(value);
            if (!byte) break;
            const auto n = byte < 0x80 ? 1u : byte < 0xe0 ? 2u : byte < 0xf0 ? 3u : 4u;
            char sequence[4];
            c.memory.read(value, sequence, n);
            auto decoded = utf16(std::string_view(sequence, n));
            if (result.size() + decoded.size() > limit) break;
            result += decoded;
            value += n;
        }
    }
    return result;
}

std::string decimal(double number, char type, int precision, bool alternate) {
    // Every format supplied to the host is a literal. The guest controls
    // neither native va_list argument types nor destination addresses.
    char buffer[max_width + 352];
    const int p = precision < 0 ? 6 : precision;
    int n = 0;
    switch (type) {
    case 'f': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*f" : "%.*f", p, number); break;
    case 'F': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*F" : "%.*F", p, number); break;
    case 'e': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*e" : "%.*e", p, number); break;
    case 'E': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*E" : "%.*E", p, number); break;
    case 'g': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*g" : "%.*g", p, number); break;
    case 'G': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*G" : "%.*G", p, number); break;
    default: throw std::runtime_error("unsupported guest printf format");
    }
    if (n < 0 || static_cast<unsigned>(n) >= sizeof(buffer)) throw std::runtime_error("guest decimal overflow");
    return std::string(buffer, n);
}

template<class Char>
std::basic_string<Char> render(Call& c, const std::basic_string<Char>& text, unsigned arg,
                               bool user, bool indirect) {
    constexpr bool wide = sizeof(Char) == 2;
    constexpr std::size_t user_limit = 1024 / sizeof(Char) - 1;
    const auto limit = user ? user_limit : max_output;
    Va cursor = indirect ? c.arg(arg) : 0;
    auto next = [&] {
        if (!indirect) return c.arg(arg++);
        if (cursor > UINT64_MAX - sizeof(Va)) throw FileError(998, "invalid guest va_list");
        const auto value = c.memory.read<Va>(cursor);
        cursor += sizeof(Va);
        return value;
    };
    std::basic_string<Char> result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (result.size() >= limit) throw std::length_error("excessive guest printf output");
        if (text[i] != '%') { result += text[i]; continue; }
        if (text.at(++i) == '%') { result += '%'; continue; }
        bool left = false, zero = false, plus = false, space = false, alternate = false;
        while (true) {
            const auto flag = text.at(i);
            if (flag == '0') zero = true;
            else if (flag == '-') left = true;
            else if (flag == '+') plus = true;
            else if (flag == ' ') space = true;
            else if (flag == '#') alternate = true;
            else break;
            ++i;
        }
        auto count = [&]() {
            if (text.at(i) == '*') { ++i; return bounded(static_cast<int>(next())); }
            int n = 0;
            while (text.at(i) >= '0' && text[i] <= '9') n = bounded(n*10 + text[i++] - '0');
            return n;
        };
        int width = count();
        if (width < 0) { left = true; width = -width; }
        int precision = -1;
        if (text.at(i) == '.') { ++i; precision = count(); }
        unsigned bits = 32; // LLP64: long stays 32 bits
        bool long_type = false;
        if (text.at(i) == 'w') {
            ++i;
            long_type = true;
        } else if (text.at(i) == 'l') {
            ++i;
            if (text.at(i) == 'l') { ++i; bits = 64; }
            else long_type = true;
        } else if (text[i] == 'h') {
            ++i;
            bits = 16;
            if (text.at(i) == 'h') { ++i; bits = 8; }
        } else if (text[i] == 'z' || text[i] == 't' || text[i] == 'j') {
            ++i;
            bits = 64;
        } else if (text[i] == 'I') {
            ++i;
            bits = 64;
            if (text.at(i) == '6' && text.at(i+1) == '4') i += 2;
            else if (text[i] == '3' && text.at(i+1) == '2') { i += 2; bits = 32; }
        }
        const auto type = static_cast<char>(text.at(i));
        if (user && (static_cast<unsigned>(text[i]) > 127 ||
                     std::string_view("sScCdiuxXp").find(type) == std::string_view::npos)) {
            result += text[i];
            continue;
        }
        const auto value = next();
        std::string field, prefix;
        std::basic_string<Char> characters;
        bool signed_type = false;
        if (type == 's' || type == 'S') {
            const bool source_wide = long_type || (bits >= 32 && (wide == (type == 's')));
            if constexpr (wide) characters = read_wide(c, value, source_wide, precision);
            else characters = read_text(c, value, source_wide, precision);
            zero = false;
        } else if (type == 'c' || type == 'C') {
            const bool source_wide = long_type || (bits >= 32 && (wide == (type == 'c')));
            const auto ch = static_cast<char16_t>(value & (source_wide ? 0xffffu : 0xffu));
            if (ch || !user) {
                if constexpr (wide) characters += ch;
                else if (source_wide) characters = utf8(std::u16string(1, ch));
                else characters += static_cast<char>(ch);
            }
            zero = false;
        } else if (std::string_view("diuxXop").find(type) != std::string_view::npos) {
            if (user && precision == 0) precision = 1;
            if (type == 'p') { bits = 64; precision = 16; }
            const auto mask = UINT64_MAX >> (64 - bits);
            auto magnitude = value & mask;
            signed_type = type == 'd' || type == 'i';
            if (signed_type && magnitude >> (bits - 1)) {
                magnitude = (-magnitude) & mask;
                prefix = "-";
            }
            const int radix = type == 'o' ? 8 : type == 'x' || type == 'X' || type == 'p' ? 16 : 10;
            char buffer[32];
            if (magnitude || precision != 0) {
                auto end = std::to_chars(buffer, buffer + sizeof(buffer), magnitude, radix).ptr;
                field.assign(buffer, end);
            }
            if (type == 'X' || type == 'p')
                for (auto& ch : field) if (ch >= 'a' && ch <= 'f') ch -= 'a'-'A';
            if (precision >= 0) {
                zero = false;
                if (field.size() < static_cast<unsigned>(precision)) field.insert(0, precision-field.size(), '0');
            }
            if (alternate && radix == 16 && magnitude) prefix = type == 'x' ? "0x" : "0X";
            if (alternate && radix == 8 && (field.empty() || field.front() != '0')) prefix = "0";
        } else {
            field = decimal(std::bit_cast<double>(value), type, precision, alternate);
            signed_type = true;
            if (field.starts_with('-')) { prefix = "-"; field.erase(0, 1); }
        }
        if (signed_type && prefix.empty()) prefix = plus ? "+" : space ? " " : "";
        const auto chars = field.size() + prefix.size() + characters.size();
        const auto pad = chars >= static_cast<unsigned>(width) ? 0 : width - chars;
        if (result.size() + chars + pad > limit) throw std::length_error("excessive guest printf output");
        if (!left && !zero) result.append(pad, ' ');
        result.append(prefix.begin(), prefix.end());
        if (!left && zero) result.append(pad, '0');
        result.append(field.begin(), field.end());
        result += characters;
        if (left) result.append(pad, ' ');
    }
    return result;
}

template<class Char>
Va put_user(Call& c, const std::basic_string<Char>& format, bool indirect) {
    const auto result = render(c, format, 2, true, indirect);
    // Check and store the complete destination in one Memory operation.
    c.memory.write(c.arg(0), result.c_str(), (result.size()+1) * sizeof(Char));
    return result.size();
}

} // namespace

std::string format_guest(Call& c, Va address, unsigned first) {
    return render(c, c.narrow(address), first, false, false);
}

Va format_user(Call& c, bool wide, bool indirect) {
    try {
        if (wide) return put_user(c, c.wide(c.arg(1)), indirect);
        return put_user(c, c.narrow(c.arg(1)), indirect);
    } catch (const MemoryFault&) { c.error(998); }
    catch (const FileError& e) { c.error(e.code); }
    catch (const std::length_error&) { c.error(122); }
    catch (const std::out_of_range&) { c.error(87); }
    return 0;
}

std::u16string format_insert(Call& c, std::u16string_view spec, Va value, bool wide) {
    if (spec.empty() || spec.find_first_not_of(u"-+ #.0123456789hIlw") != spec.size()-1 ||
        std::u16string_view(u"diuXxopsScC").find(spec.back()) == spec.npos)
        throw FileError(87, "unsupported message insertion");
    Call argument(c.memory, std::span(&value, 1));
    const auto text = u"%" + std::u16string(spec);
    if (wide) return render(argument, text, 0, false, false);
    return utf16(render(argument, utf8(text), 0, false, false));
}

} // namespace transmute::win64
