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
    if (n > max_width || n < -max_width) throw std::runtime_error("excessive guest printf width");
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

} // namespace

std::string format_guest(Call& c, Va address, unsigned arg) {
    const auto text = c.narrow(address);
    std::string result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (result.size() >= max_output) throw std::runtime_error("excessive guest printf output");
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
            if (text.at(i) == '*') { ++i; return bounded(static_cast<int>(c.arg(arg++))); }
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
        if (text.at(i) == 'l') {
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
        } else if (text.compare(i, 3, "I64") == 0) {
            i += 3;
            bits = 64;
        }
        const auto type = text.at(i);
        const auto value = c.arg(arg++);
        std::string field, prefix;
        bool signed_type = false;
        if (type == 's' || type == 'S') {
            field = read_text(c, value, long_type || type == 'S', precision);
            zero = false;
        } else if (type == 'c' || type == 'C') {
            if (type == 'C' || long_type) field = utf8(std::u16string(1, static_cast<char16_t>(value)));
            else field += static_cast<char>(value);
            zero = false;
        } else if (std::string_view("diuxXop").find(type) != std::string_view::npos) {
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
        const auto chars = field.size() + prefix.size();
        const auto pad = chars >= static_cast<unsigned>(width) ? 0 : width - chars;
        if (result.size() + chars + pad > max_output) throw std::runtime_error("excessive guest printf output");
        if (!left && !zero) result.append(pad, ' ');
        result += prefix;
        if (!left && zero) result.append(pad, '0');
        result += field;
        if (left) result.append(pad, ' ');
    }
    return result;
}

} // namespace transmute::win64
