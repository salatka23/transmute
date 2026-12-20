#include "win64/runtime/urls.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint16_t;
using Dword = std::uint32_t;
using String = std::u16string;
using View = std::u16string_view;
constexpr std::string_view names[] = {
    "InternetCrackUrlA", "InternetCrackUrlW", "WinHttpCrackUrl",
    "InternetCreateUrlA", "InternetCreateUrlW", "WinHttpCreateUrl",
    "InternetCanonicalizeUrlA", "InternetCanonicalizeUrlW",
    "InternetTimeFromSystemTimeA", "InternetTimeFromSystemTimeW", "WinHttpTimeFromSystemTime",
    "InternetTimeToSystemTimeA", "InternetTimeToSystemTimeW", "WinHttpTimeToSystemTime"
};

constexpr Dword invalid = 87, insufficient = 122, invalid_url = 12005, unknown_scheme = 12006;
constexpr Dword escape = 0x80000000u, username = 0x40000000, no_encode = 0x20000000;
constexpr Dword decode = 0x10000000, no_meta = 0x08000000, spaces_only = 0x04000000;
constexpr Dword browser_mode = 0x02000000, reject_userpwd = 0x4000, encode_percent = 0x1000;
constexpr std::size_t max_chars = 32768;

[[noreturn]] void fail(Dword code) { throw FileError(code, "URL conversion"); }

struct Api {
    Call& call;
    bool http, wide;

    std::size_t unit() const { return wide ? 2 : 1; }

    // One internal unit per original guest byte (A) or UTF-16 code unit (W).
    // Splitting on ASCII delimiters never changes an offset into the input.
    String read(Va pointer, Dword count = 0, std::size_t limit = max_chars) const {
        if (!pointer || count > limit) fail(invalid);
        String result;
        try {
            if (wide) {
                if (!count) return call.wide(pointer, limit + 1);
                result.resize(count);
                call.memory.read(pointer, result.data(), count * 2);
            } else {
                std::string bytes(count, 0);
                if (count) call.memory.read(pointer, bytes.data(), count);
                else bytes = call.narrow(pointer, limit + 1);
                result.reserve(bytes.size());
                for (unsigned char c : bytes) result.push_back(c);
            }
        } catch (const MemoryFault&) { throw; }
        catch (const std::runtime_error&) { fail(invalid); } // missing terminator
        if (!result.empty() && !result.back()) result.pop_back();
        if (result.find(u'\0') != result.npos) fail(invalid_url);
        return result;
    }

    void write(Va pointer, const String& value) const {
        if (wide) call.memory.write(pointer, value.c_str(), (value.size() + 1) * 2);
        else {
            const std::string bytes(value.begin(), value.end());
            call.memory.write(pointer, bytes.c_str(), bytes.size() + 1);
        }
    }

    void output(const String& value, Va buffer, Va length, bool bytes_on_failure = false) const {
        if (!length) fail(invalid);
        auto& memory = call.memory;
        const auto capacity = memory.read<Dword>(length);
        if (!buffer || capacity <= value.size()) {
            // InternetCreateUrlW reports *bytes* only on a short buffer.
            memory.write(length, Dword((value.size() + 1) * (bytes_on_failure ? unit() : 1)));
            fail(insufficient);
        }
        memory.check_write(length, sizeof(Dword));
        write(buffer, value);
        memory.write(length, Dword(value.size()));
    }
};

char16_t lower(char16_t c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
bool digit(char16_t c) { return c >= '0' && c <= '9'; }
bool equals(View a, View b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
        [](char16_t x, char16_t y) { return lower(x) == lower(y); });
}

int hex(char16_t c) {
    if (digit(c)) return c - '0';
    c = lower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

String unescape(View text) {
    String out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int a = hex(text[i + 1]), b = hex(text[i + 2]);
            // Do not turn %00 into a hidden terminator in a copied string.
            if (a >= 0 && b >= 0 && (a || b)) {
                out.push_back(char16_t(a * 16 + b));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

String escaped(View text, bool wide, Dword flags) {
    if (flags & no_encode) return String(text);
    String out;
    if (flags & spaces_only) {
        for (auto c : text) {
            if (c == ' ') out += u"%20";
            else out += c;
        }
        return out;
    }
    // The guest ANSI code page is UTF-8. A inputs already contain bytes.
    const auto bytes = wide ? utf8(text) : std::string(text.begin(), text.end());
    constexpr View unsafe = u"<>\"#{}|\\^~[]'";
    constexpr View digits = u"0123456789ABCDEF";
    for (unsigned char c : bytes) {
        if (c <= 32 || c >= 127 || unsafe.find(c) != View::npos || (c == '%' && (flags & encode_percent))) {
            out += u'%';
            out += digits[c >> 4];
            out += digits[c & 15];
        } else out += c;
    }
    return out;
}

enum Part : unsigned { scheme, host, user, password, path, extra, part_count };

// The six pointer/length pairs in AMD64 URL_COMPONENTS are 16 bytes apart.
// The remaining four bytes contain nScheme, nPort plus padding, or padding.
struct Field {
    Va pointer;
    Dword length, detail;
};
struct Components {
    Dword size, padding;
    std::array<Field, part_count> fields;
    Dword scheme_id() const { return fields[scheme].detail; }
    Word port() const { return Word(fields[host].detail); }
};
static_assert(sizeof(Field) == 16 && sizeof(Components) == 104 && offsetof(Components, fields) == 8);

Components components(Call& call, Va pointer) {
    if (!pointer || call.memory.read<Dword>(pointer) != sizeof(Components)) fail(invalid);
    return call.memory.read<Components>(pointer);
}

// The two DLLs assign different numbers to HTTP and HTTPS.
struct Protocol {
    View name;
    Dword id;
    Word port;
};
constexpr Protocol protocols[] = {
    {u"ftp", 1, 21}, {u"gopher", 2, 70}, {u"http", 3, 80}, {u"https", 4, 443},
    {u"file", 5, 0}, {u"news", 6, 0}, {u"mailto", 7, 0}, {u"socks", 8, 1080},
    {u"javascript", 9, 0}, {u"vbscript", 10, 0}, {u"res", 11, 0}
};
constexpr Dword unknown = 0xffffffffu;

bool valid_scheme(View text) {
    if (text.empty() || lower(text.front()) < 'a' || lower(text.front()) > 'z') return false;
    for (auto c : text) {
        if ((lower(c) < 'a' || lower(c) > 'z') && !digit(c) && c != '+' && c != '-' && c != '.')
            return false;
    }
    return true;
}

Protocol protocol(View name, Dword id, bool http) {
    if (!name.empty() && !valid_scheme(name)) fail(invalid_url);
    if (!id) id = http ? 1 : 3;
    for (auto p : protocols) {
        if (http) {
            if (p.id != 3 && p.id != 4) continue;
            p.id -= 2;
        }
        if (name.empty() ? id == p.id : equals(name, p.name)) return p;
    }
    if (http) fail(unknown_scheme);
    if (name.empty()) fail(invalid);
    return {name, unknown, 0};
}

Word port_number(View text) {
    if (text.empty()) fail(invalid_url);
    unsigned value = 0;
    for (auto c : text) {
        if (!digit(c)) fail(invalid_url);
        value = value * 10 + c - '0';
        if (value > 65535) fail(invalid_url);
    }
    return Word(value);
}

bool literal(View name) {
    return name.size() >= 4 && name.front() == '[' && name.back() == ']' &&
           name.find(':') != name.npos && name.find_first_of(u"[]", 1) == name.size() - 1;
}

void check_host(View name) {
    if (name.find_first_of(u" \t\r\n\\/?#@") != name.npos ||
        (name.find_first_of(u"[]:") != name.npos && !literal(name))) fail(invalid_url);
}

struct Parsed {
    std::array<View, part_count> parts{};
    Dword id{};
    Word port{};
};

Parsed parse(View url, bool http, bool separate_extra, Dword flags) {
    const auto colon = url.find(':');
    if (!colon || colon == url.npos) fail(invalid_url);
    Parsed parsed;
    auto& parts = parsed.parts;
    parts[scheme] = url.substr(0, colon);
    const auto p = protocol(parts[scheme], 0, http);
    parsed.id = p.id;
    parsed.port = p.port;
    url.remove_prefix(colon + 1);
    if (url.starts_with(u"//")) {
        url.remove_prefix(2);
        auto authority = url.substr(0, url.find_first_of(u"/?#"));
        url.remove_prefix(authority.size());
        const auto at = authority.rfind('@');
        if (at != authority.npos) {
            if (flags & reject_userpwd) fail(invalid_url);
            const auto info = authority.substr(0, at);
            const auto sep = info.find(':');
            parts[user] = info.substr(0, sep);
            if (sep != info.npos) parts[password] = info.substr(sep + 1);
            authority.remove_prefix(at + 1);
        }
        auto end = authority.find(':');
        if (authority.starts_with(u'[')) {
            const auto bracket = authority.find(']');
            if (bracket == authority.npos) fail(invalid_url);
            end = bracket + 1;
            if (end == authority.size()) end = authority.npos;
            else if (authority[end] != ':') fail(invalid_url);
        }
        parts[host] = authority.substr(0, end);
        check_host(parts[host]);
        if (end != authority.npos) parsed.port = port_number(authority.substr(end + 1));
    }
    if (p.port && parts[host].empty()) fail(invalid_url);
    const auto split = separate_extra ? url.find_first_of(u"?#") : url.npos;
    parts[path] = url.substr(0, split);
    if (split != url.npos) parts[extra] = url.substr(split);
    return parsed;
}

void crack(const Api& api) {
    auto& call = api.call;
    const auto flags = Dword(call.arg(2));
    if (flags & ~(decode | escape | (api.http ? reject_userpwd : 0))) fail(invalid);
    const auto address = call.arg(3);
    auto original = components(call, address);
    const auto url = api.read(call.arg(0), Dword(call.arg(1)));
    const auto parsed = parse(url, api.http, original.fields[extra].length != 0, flags);

    auto result = original;
    result.fields[scheme].detail = parsed.id;
    auto& port = result.fields[host].detail;
    port = (port & 0xffff0000u) | parsed.port;
    std::array<String, part_count> copies;
    bool short_buffer = false;
    for (unsigned i = 0; i < part_count; ++i) {
        auto& field = result.fields[i];
        if (!field.length) continue;
        const auto part = parsed.parts[i];
        if (!field.pointer) {
            if (flags & (decode | escape)) fail(invalid);
            field.pointer = part.empty() ? 0 : call.arg(0) + (part.data() - url.data()) * api.unit();
            field.length = Dword(part.size());
            continue;
        }

        // Decode only after identifying the original component boundaries.
        // An encoded '@', '?' or '#' is data, never a new delimiter.
        auto& copy = copies[i];
        copy = (flags & decode) || (!api.http && (flags & escape)) ? unescape(part) : String(part);
        if (api.http && (flags & escape) && (i == path || i == extra))
            copy = escaped(copy, api.wide, encode_percent);
        if (field.length <= copy.size()) {
            original.fields[i].length = Dword(copy.size() + 1);
            short_buffer = true;
        }
        field.length = Dword(copy.size());
    }

    auto& memory = call.memory;
    if (short_buffer) {
        memory.write(address, original);
        fail(insufficient);
    }
    // A bad destination must not leave the earlier buffers half-published.
    memory.check_write(address, sizeof(Components));
    for (unsigned i = 0; i < part_count; ++i) {
        const auto& field = original.fields[i];
        if (field.pointer && field.length)
            memory.check_write(field.pointer, (copies[i].size() + 1) * api.unit());
    }
    for (unsigned i = 0; i < part_count; ++i) {
        const auto& field = original.fields[i];
        if (field.pointer && field.length) api.write(field.pointer, copies[i]);
    }
    memory.write(address, result);
}

void create(const Api& api) {
    auto& call = api.call;
    const auto flags = Dword(call.arg(1));
    if (flags & ~(escape | (api.http ? reject_userpwd : username))) fail(invalid);
    const auto input = components(call, call.arg(0));
    std::array<String, part_count> parts;
    auto remaining = max_chars;
    for (unsigned i = 0; i < part_count; ++i) {
        const auto& field = input.fields[i];
        if (!field.pointer) continue;
        parts[i] = api.read(field.pointer, field.length, remaining);
        remaining -= parts[i].size();
    }
    const auto p = protocol(parts[scheme], input.scheme_id(), api.http);
    if ((flags & reject_userpwd) && (!parts[user].empty() || !parts[password].empty())) fail(invalid_url);
    if (parts[user].empty() && !parts[password].empty()) fail(invalid);
    if (parts[host].empty() && (p.port || !parts[user].empty() || input.port())) fail(invalid_url);

    String url = parts[scheme].empty() ? String(p.name) : parts[scheme];
    url += u':';
    if (!parts[host].empty() || p.name == u"file") {
        url += u"//";
        if (!parts[user].empty()) {
            url += parts[user];
            if (!parts[password].empty()) url += u":" + parts[password];
            url += u'@';
        }
        auto& name = parts[host];
        if (!name.starts_with(u'[') && std::count(name.begin(), name.end(), u':') >= 2)
            name = u"[" + name + u"]";
        check_host(name);
        url += name;
        if (input.port() && input.port() != p.port) {
            url += u':';
            const auto digits = std::to_string(input.port());
            url.append(digits.begin(), digits.end());
        }
        if (!parts[path].empty() && !parts[path].starts_with(u'/')) url += u'/';
    }
    for (Part index : {path, extra}) {
        if (flags & escape) url += escaped(parts[index], api.wide, encode_percent);
        else url += parts[index];
    }
    api.output(url, call.arg(2), call.arg(3), !api.http);
}

String simplify(View text) {
    if (text.empty()) return {};
    const bool absolute = text.front() == '/';
    if (absolute) text.remove_prefix(1);
    std::vector<View> segments;
    for (;;) {
        const auto sep = text.find('/');
        const auto part = text.substr(0, sep);
        if (part == u"..") {
            if (!segments.empty() && segments.back() != u"..") segments.pop_back();
            else if (!absolute) segments.push_back(part);
        } else if (part != u".") segments.push_back(part);
        if (sep == text.npos) {
            if (part == u"." || part == u"..") segments.emplace_back();
            break;
        }
        text.remove_prefix(sep + 1);
    }
    String out = absolute ? u"/" : u"";
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i) out += u'/';
        out += segments[i];
    }
    return out;
}

void canonicalize(const Api& api) {
    auto& call = api.call;
    const auto flags = Dword(call.arg(3));
    if (flags & ~(browser_mode | decode | encode_percent | spaces_only | no_encode | no_meta)) fail(invalid);
    const auto raw = api.read(call.arg(0));
    // Modern WinINet always uses browser mode. Keep the query and fragment
    // byte-for-byte, including any trailing spaces.
    const auto split = raw.find_first_of(u"?#");
    String base = raw.substr(0, split);
    String suffix = split == raw.npos ? String{} : raw.substr(split);
    if (suffix.empty()) while (!base.empty() && base.back() <= ' ') base.pop_back();
    if (flags & decode) {
        base = unescape(base);
        const auto delimiter = base.find_first_of(u"?#");
        if (delimiter != base.npos) {
            suffix.insert(0, base, delimiter);
            base.resize(delimiter);
        }
    }
    if (base.empty() && suffix.empty()) fail(invalid_url);
    const auto colon = base.find(':');
    std::size_t start = 0;
    if (colon != base.npos && valid_scheme(View(base).substr(0, colon))) {
        std::transform(base.begin(), base.begin() + colon, base.begin(), lower);
        start = colon + 1;
    }
    const auto prefix = View(base).substr(0, start);
    const bool web = prefix == u"http:" || prefix == u"https:";
    if (web || prefix == u"file:") std::replace(base.begin() + start, base.end(), u'\\', u'/');
    if (View(base).substr(start).starts_with(u"//")) {
        start += 2;
        const auto end = std::min(base.find('/', start), base.size());
        const auto authority = View(base).substr(start, end - start);
        const auto at = authority.rfind('@');
        const auto first = start + (at == View::npos ? 0 : at + 1);
        if (web && first == end) fail(invalid_url);
        std::transform(base.begin() + first, base.begin() + end, base.begin() + first, lower);
        start = end;
        if (web && start == base.size()) base += u'/';
    }
    const auto tail = View(base).substr(start);
    const auto clean = flags & no_meta ? String(tail) : simplify(tail);
    const auto url = base.substr(0, start) + escaped(clean, api.wide, flags) + suffix;
    api.output(url, call.arg(1), call.arg(2));
}

using SystemTime = std::array<Word, 8>;
constexpr View weekdays[] = {u"Sunday", u"Monday", u"Tuesday", u"Wednesday", u"Thursday", u"Friday", u"Saturday"};
constexpr View months[] = {u"Jan", u"Feb", u"Mar", u"Apr", u"May", u"Jun",
                           u"Jul", u"Aug", u"Sep", u"Oct", u"Nov", u"Dec"};

Word weekday(const SystemTime& t) {
    using namespace std::chrono;
    if (t[0] < 1601 || t[0] > 9999 || t[1] > 12 || t[3] > 31 ||
        t[4] > 23 || t[5] > 59 || t[6] > 59 || t[7] > 999) fail(invalid);
    const auto date = year{t[0]}/month{t[1]}/day{t[3]};
    if (!date.ok()) fail(invalid);
    return Word(std::chrono::weekday{sys_days{date}}.c_encoding());
}

String format_time(const SystemTime& t) {
    String out = u"Sun, 00 Jan 0000 00:00:00 GMT";
    out.replace(0, 3, weekdays[weekday(t)].substr(0, 3));
    out.replace(8, 3, months[t[1] - 1]);
    auto pair = [&](unsigned pos, unsigned n) {
        out[pos] = char16_t('0' + n / 10);
        out[pos + 1] = char16_t('0' + n % 10);
    };
    pair(5, t[3]);
    pair(12, t[0] / 100);
    pair(14, t[0] % 100);
    pair(17, t[4]);
    pair(20, t[5]);
    pair(23, t[6]);
    return out;
}

Word decimal(View digits) {
    unsigned number = 0;
    for (auto c : digits) {
        if (!digit(c)) fail(invalid);
        number = number * 10 + c - '0';
    }
    return Word(number);
}

SystemTime parse_time(View text) {
    SystemTime t{};
    View day_name, month, clock;
    const auto comma = text.find(',');
    if (comma == text.npos) {
        // ANSI C asctime, with a space-padded day of the month.
        if (text.size() != 24 || text[3] != ' ' || text[7] != ' ' || text[10] != ' ' || text[19] != ' ')
            fail(invalid);
        day_name = text.substr(0, 3);
        month = text.substr(4, 3);
        t[3] = decimal(text[8] == ' ' ? text.substr(9, 1) : text.substr(8, 2));
        clock = text.substr(11, 8);
        t[0] = decimal(text.substr(20, 4));
    } else {
        day_name = text.substr(0, comma);
        text.remove_prefix(comma + 1);
        if (!text.starts_with(u' ') || !text.ends_with(u" GMT")) fail(invalid);
        text.remove_prefix(1);
        if (text.size() == 24 && day_name.size() == 3 && text[2] == ' ' && text[6] == ' ' && text[11] == ' ') {
            // RFC 1123
            t[0] = decimal(text.substr(7, 4));
            clock = text.substr(12, 8);
        } else if (text.size() == 22 && day_name.size() > 3 && text[2] == '-' && text[6] == '-' && text[9] == ' ') {
            // RFC 850, using a fixed century window so the result is repeatable.
            const auto year = decimal(text.substr(7, 2));
            t[0] = Word(year + (year < 70 ? 2000 : 1900));
            clock = text.substr(10, 8);
        } else fail(invalid);
        t[3] = decimal(text.substr(0, 2));
        month = text.substr(3, 3);
    }
    if (clock[2] != ':' || clock[5] != ':') fail(invalid);
    t[4] = decimal(clock.substr(0, 2));
    t[5] = decimal(clock.substr(3, 2));
    t[6] = decimal(clock.substr(6, 2));
    for (unsigned i = 0; i < std::size(months); ++i)
        if (equals(months[i], month)) t[1] = Word(i + 1);
    t[2] = weekday(t);
    const auto full = weekdays[t[2]];
    if (!equals(day_name, day_name.size() == 3 ? full.substr(0, 3) : full)) fail(invalid);
    return t;
}

void convert_time(const Api& api, bool format) {
    auto& call = api.call;
    const auto src = call.arg(0), dst = call.arg(format && !api.http ? 2 : 1);
    if (!src || !dst || (!api.http && Dword(call.arg(format ? 1 : 2)))) fail(invalid);
    if (format) {
        const auto text = format_time(call.memory.read<SystemTime>(src));
        if (!api.http && Dword(call.arg(3)) < (text.size() + 1) * api.unit()) fail(insufficient);
        api.write(dst, text);
    } else call.memory.write(dst, parse_time(api.read(src, 0, 64)));
}

} // namespace

bool Urls::supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> Urls::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    try {
        const Api api{call, name.starts_with("WinHttp"), !name.ends_with('A')};
        if (name.find("CrackUrl") != name.npos) crack(api);
        else if (name.find("CreateUrl") != name.npos) create(api);
        else if (name.starts_with("InternetCanonicalizeUrl")) canonicalize(api);
        else convert_time(api, name.find("TimeFromSystemTime") != name.npos);
        return 1;
    } catch (const FileError& error) {
        call.error(error.code);
    } catch (const MemoryFault&) {
        call.error(998);
    } catch (const std::bad_alloc&) {
        call.error(8);
    }
    return 0;
}

} // namespace transmute::win64
