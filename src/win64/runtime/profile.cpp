// Initialization-file ("profile") services: Get/WritePrivateProfile* and the
// win.ini forms. Behaviour follows the Microsoft Learn descriptions of
// GetPrivateProfileString, GetPrivateProfileSection(Names), GetPrivateProfileInt,
// WritePrivateProfileString and WritePrivateProfileSection. Files live in the
// guest namespace; a name without a path refers to the Windows directory.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/files.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <mutex>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Text = std::u16string;

constexpr Name profile_names[]{
    "GetPrivateProfileStringW","GetPrivateProfileStringA","GetPrivateProfileIntW","GetPrivateProfileIntA",
    "GetPrivateProfileSectionW","GetPrivateProfileSectionA","GetPrivateProfileSectionNamesW",
    "GetPrivateProfileSectionNamesA","WritePrivateProfileStringW","WritePrivateProfileStringA",
    "WritePrivateProfileSectionW","WritePrivateProfileSectionA","GetProfileStringW","GetProfileStringA",
    "GetProfileIntW","GetProfileIntA","WriteProfileStringW","WriteProfileStringA","GetProfileSectionW",
    "GetProfileSectionA","WriteProfileSectionW","WriteProfileSectionA"};

bool blank(char16_t c) { return c == u' ' || c == u'\t' || c == u'\r'; }

Text trim(std::u16string_view text) {
    std::size_t a = 0, b = text.size();
    while (a < b && blank(text[a])) ++a;
    while (b > a && blank(text[b - 1])) --b;
    return Text(text.substr(a, b - a));
}

Text fold(std::u16string_view text) {
    Text out(text);
    for (auto& c : out) if (c >= u'A' && c <= u'Z') c += 32;
    return out;
}

// One parsed line. Comments and unrecognized lines are kept verbatim so a
// rewrite preserves them.
struct Line {
    enum Kind { Other, Section, Entry } kind{Other};
    Text raw, name, value;
};

struct Document {
    std::vector<Line> lines;
    bool utf16{}; // a byte-order-marked UTF-16LE file stays UTF-16LE

    static Document parse(const std::string& bytes) {
        Document d;
        Text text;
        if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xff &&
            static_cast<unsigned char>(bytes[1]) == 0xfe) {
            d.utf16 = true;
            text.resize((bytes.size() - 2) / 2);
            std::memcpy(text.data(), bytes.data() + 2, text.size() * 2);
        } else {
            std::string_view view(bytes);
            if (view.starts_with("\xef\xbb\xbf")) view.remove_prefix(3);
            text = acp::decode(view);
        }
        std::size_t at = 0;
        while (at <= text.size()) {
            auto end = text.find(u'\n', at);
            if (end == Text::npos) end = text.size();
            Text raw = text.substr(at, end - at);
            if (!raw.empty() && raw.back() == u'\r') raw.pop_back();
            if (!(end == text.size() && raw.empty())) {
                Line line{Line::Other, raw, {}, {}};
                const auto body = trim(raw);
                if (body.starts_with(u'[')) {
                    const auto close = body.find(u']');
                    line.kind = Line::Section;
                    line.name = trim(std::u16string_view(body).substr(1, close == Text::npos ? Text::npos : close - 1));
                } else if (!body.empty() && body[0] != u';') {
                    const auto equals = body.find(u'=');
                    line.kind = Line::Entry;
                    line.name = trim(std::u16string_view(body).substr(0, equals));
                    if (equals != Text::npos) line.value = trim(std::u16string_view(body).substr(equals + 1));
                    else line.value.clear();
                }
                d.lines.push_back(std::move(line));
            }
            at = end + 1;
        }
        return d;
    }

    std::string serialize() const {
        Text text;
        for (const auto& line : lines) { text += line.raw; text += u"\r\n"; }
        if (!utf16) return acp::encode(text);
        std::string bytes("\xff\xfe");
        bytes.append(reinterpret_cast<const char*>(text.data()), text.size() * 2);
        return bytes;
    }

    // [begin, end) line range of the first section with this name.
    std::optional<std::pair<std::size_t, std::size_t>> section(std::u16string_view name) const {
        const auto key = fold(name);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].kind != Line::Section || fold(lines[i].name) != key) continue;
            auto j = i + 1;
            while (j < lines.size() && lines[j].kind != Line::Section) ++j;
            return std::pair{i, j};
        }
        return std::nullopt;
    }

    std::optional<std::size_t> entry(std::pair<std::size_t, std::size_t> range, std::u16string_view name) const {
        const auto key = fold(name);
        for (auto i = range.first + 1; i < range.second; ++i)
            if (lines[i].kind == Line::Entry && fold(lines[i].name) == key) return i;
        return std::nullopt;
    }
};

// A value enclosed in matching single or double quotes loses the quotes.
Text unquote(Text value) {
    if (value.size() >= 2 && (value.front() == u'"' || value.front() == u'\'') && value.back() == value.front())
        return value.substr(1, value.size() - 2);
    return value;
}

std::mutex& profile_lock() {
    static std::mutex lock;
    return lock;
}

} // namespace

bool Runtime::profile_export(std::string_view library, std::string_view name) {
    return (library == "kernel32.dll" || library == "kernelbase.dll") &&
           std::ranges::find(profile_names, name) != std::end(profile_names);
}

std::optional<Va> Runtime::profile_api(std::string_view name, Call& c) {
    if (std::ranges::find(profile_names, name) == std::end(profile_names)) return std::nullopt;
    const bool wide = name.ends_with('W');
    const bool system = name.find("Private") == Name::npos; // win.ini forms
    auto input = [&](Va address) -> std::optional<Text> {
        if (!address) return std::nullopt;
        return wide ? c.wide(address) : acp::decode(c.narrow(address));
    };
    // Argument positions shift by one for the win.ini forms (no file name).
    const bool is_int = name.find("ProfileInt") != Name::npos;
    const bool is_section = name.find("Section") != Name::npos && name.find("SectionNames") == Name::npos;
    const bool is_names = name.find("SectionNames") != Name::npos;
    const bool is_write = name.starts_with("Write");
    unsigned file_index = is_names ? 2 : is_int ? 3 : is_section ? (is_write ? 2 : 3) :
                          is_write ? 3 : 5;
    Text path;
    if (system) path = u"C:\\Windows\\win.ini";
    else {
        auto file = input(c.arg(file_index));
        if (!file || file->empty()) {
            if (is_write) { c.error(2); return 0; }
            file = u"win.ini";
        }
        const bool absolute = file->size() >= 2 && ((*file)[1] == u':' || file->starts_with(u"\\\\"));
        path = absolute ? *file : u"C:\\Windows\\" + *file;
    }

    std::lock_guard guard(profile_lock());
    auto load = [&]() -> std::optional<Document> {
        try {
            auto file = files_.open(path, 0x80000000u, 7, 3, 0x80);
            std::string bytes(file->size(), '\0');
            if (!bytes.empty()) bytes.resize(file->read_at(bytes.data(), bytes.size(), 0));
            return Document::parse(bytes);
        } catch (const FileError&) { return std::nullopt; }
    };
    auto store = [&](const Document& d) -> bool {
        try {
            const auto bytes = d.serialize();
            std::shared_ptr<File> file;
            try { file = files_.open(path, 0x40000000u, 0, 2, 0x80); }
            catch (const FileError& e) {
                // The Windows directory always exists for a guest program.
                if (e.code != 3 || !path.starts_with(u"C:\\Windows\\")) throw;
                files_.make_directory(u"C:\\Windows");
                file = files_.open(path, 0x40000000u, 0, 2, 0x80);
            }
            file->write_at(bytes.data(), bytes.size(), 0);
            return true;
        } catch (const FileError& e) { c.error(e.code); return false; }
    };
    // Copy a sequence of strings into the caller's buffer as an
    // ANSI or UTF-16 multi-string. Returns the documented count.
    auto copy_list = [&](const std::vector<Text>& items, Va buffer, unsigned size) -> Va {
        if (!buffer || size == 0) return 0;
        Text joined;
        for (const auto& item : items) { joined += item; joined.push_back(u'\0'); }
        auto emit = [&](auto units) -> Va {
            using Unit = typename decltype(units)::value_type;
            if (units.size() + 1 <= size) { // every string plus the final NUL
                units.push_back(Unit{});
                c.memory.write(buffer, units.data(), units.size() * sizeof(Unit));
                return units.size() - 1;
            }
            // Truncated: the last string is cut and two NULs end the buffer.
            if (size < 2) { const Unit zero{}; c.memory.write(buffer, &zero, sizeof(zero)); return 0; }
            units.resize(size - 2);
            units.push_back(Unit{});
            units.push_back(Unit{});
            c.memory.write(buffer, units.data(), units.size() * sizeof(Unit));
            return size - 2;
        };
        return wide ? emit(joined) : emit(acp::encode(joined));
    };
    auto copy_string = [&](const Text& value, Va buffer, unsigned size) -> Va {
        if (!buffer || size == 0) return 0;
        if (wide) {
            const auto n = std::min<std::size_t>(value.size(), size - 1);
            Text out = value.substr(0, n);
            out.push_back(u'\0');
            c.memory.write(buffer, out.data(), out.size() * 2);
            return n;
        }
        auto bytes = acp::encode(value);
        const auto n = std::min<std::size_t>(bytes.size(), size - 1);
        bytes.resize(n);
        bytes.push_back('\0');
        c.memory.write(buffer, bytes.data(), bytes.size());
        return n;
    };

    if (is_int) {
        const auto app = input(c.arg(0)), key = input(c.arg(1));
        const auto fallback = static_cast<std::uint32_t>(c.arg(2));
        if (!app || !key) return fallback;
        const auto d = load();
        if (!d) return fallback;
        const auto range = d->section(*app);
        if (!range) return fallback;
        const auto at = d->entry(*range, *key);
        if (!at) return fallback;
        const auto value = unquote(d->lines[*at].value);
        // A leading decimal (or 0x-prefixed hexadecimal) number; a
        // negative value is reported as zero.
        std::size_t i = 0;
        bool negative = false;
        if (i < value.size() && (value[i] == u'-' || value[i] == u'+')) negative = value[i++] == u'-';
        std::uint64_t number = 0;
        unsigned base = 10;
        if (i + 1 < value.size() && value[i] == u'0' && (value[i + 1] | 32) == u'x') { base = 16; i += 2; }
        bool digits = false;
        for (; i < value.size(); ++i) {
            const auto ch = value[i];
            unsigned digit;
            if (ch >= u'0' && ch <= u'9') digit = ch - u'0';
            else if (base == 16 && (ch | 32) >= u'a' && (ch | 32) <= u'f') digit = (ch | 32) - u'a' + 10;
            else break;
            digits = true;
            number = std::min<std::uint64_t>(number * base + digit, 0xffffffffull);
        }
        if (!digits) return 0;
        return negative ? 0 : static_cast<std::uint32_t>(number);
    }

    if (is_names) {
        const auto d = load();
        std::vector<Text> names;
        if (d) for (const auto& line : d->lines) if (line.kind == Line::Section) names.push_back(line.name);
        return copy_list(names, c.arg(0), static_cast<std::uint32_t>(c.arg(1)));
    }

    if (is_section && !is_write) {
        const auto app = input(c.arg(0));
        const auto d = load();
        std::vector<Text> entries;
        if (app && d) {
            if (const auto range = d->section(*app))
                for (auto i = range->first + 1; i < range->second; ++i)
                    if (d->lines[i].kind == Line::Entry)
                        entries.push_back(d->lines[i].name + u"=" + d->lines[i].value);
        }
        return copy_list(entries, c.arg(1), static_cast<std::uint32_t>(c.arg(2)));
    }

    if (is_section) { // WritePrivateProfileSection / WriteProfileSection
        const auto app = input(c.arg(0));
        if (!app) { c.error(87); return 0; }
        auto d = load().value_or(Document{});
        std::vector<Line> body;
        if (const auto list = c.arg(1)) {
            // A multi-string of "key=value" lines replaces the section.
            Va at = list;
            for (;;) {
                const auto item = input(at);
                if (!item || item->empty()) break;
                at += wide ? (item->size() + 1) * 2 : acp::encode(*item).size() + 1;
                Line line{Line::Entry, *item, {}, {}};
                const auto equals = item->find(u'=');
                line.name = trim(std::u16string_view(*item).substr(0, equals));
                if (equals != Text::npos) line.value = trim(std::u16string_view(*item).substr(equals + 1));
                body.push_back(std::move(line));
            }
        }
        if (auto range = d.section(*app)) {
            d.lines.erase(d.lines.begin() + range->first + 1, d.lines.begin() + range->second);
            if (!c.arg(1)) d.lines.erase(d.lines.begin() + range->first);
            else d.lines.insert(d.lines.begin() + range->first + 1, body.begin(), body.end());
        } else if (c.arg(1)) {
            d.lines.push_back({Line::Section, u"[" + *app + u"]", *app, {}});
            d.lines.insert(d.lines.end(), body.begin(), body.end());
        }
        return store(d) ? 1 : 0;
    }

    if (is_write) { // WritePrivateProfileString / WriteProfileString
        const auto app = input(c.arg(0)), key = input(c.arg(1)), value = input(c.arg(2));
        if (!app && !key && !value) return 0; // flushes the (absent) cache
        if (!app) { c.error(87); return 0; }
        auto d = load().value_or(Document{});
        auto range = d.section(*app);
        if (!key) { // delete the section
            if (range) d.lines.erase(d.lines.begin() + range->first, d.lines.begin() + range->second);
            return store(d) ? 1 : 0;
        }
        if (!value) { // delete the key
            if (range) if (auto at = d.entry(*range, *key)) d.lines.erase(d.lines.begin() + *at);
            return store(d) ? 1 : 0;
        }
        Line line{Line::Entry, *key + u"=" + *value, *key, *value};
        if (!range) {
            d.lines.push_back({Line::Section, u"[" + *app + u"]", *app, {}});
            d.lines.push_back(std::move(line));
        } else if (auto at = d.entry(*range, *key)) {
            // The stored key keeps its original spelling.
            line.name = d.lines[*at].name;
            line.raw = line.name + u"=" + *value;
            d.lines[*at] = std::move(line);
        } else {
            // After the last entry of the section, before trailing blank lines.
            auto insert = range->second;
            while (insert > range->first + 1 && trim(d.lines[insert - 1].raw).empty()) --insert;
            d.lines.insert(d.lines.begin() + insert, std::move(line));
        }
        return store(d) ? 1 : 0;
    }

    // GetPrivateProfileString / GetProfileString
    const auto app = input(c.arg(0)), key = input(c.arg(1));
    const auto buffer = c.arg(3);
    const auto size = static_cast<std::uint32_t>(c.arg(4));
    const auto d = load();
    if (!app || !key) {
        std::vector<Text> items;
        if (d) {
            if (!app) {
                for (const auto& line : d->lines) if (line.kind == Line::Section) items.push_back(line.name);
            } else if (const auto range = d->section(*app)) {
                for (auto i = range->first + 1; i < range->second; ++i)
                    if (d->lines[i].kind == Line::Entry) items.push_back(d->lines[i].name);
            }
        }
        return copy_list(items, buffer, size);
    }
    std::optional<Text> found;
    if (d) if (const auto range = d->section(*app)) if (const auto at = d->entry(*range, *key))
        found = unquote(d->lines[*at].value);
    if (!found) {
        // The default loses trailing blanks; a missing file reports ERROR_FILE_NOT_FOUND.
        auto fallback = input(c.arg(2)).value_or(Text{});
        while (!fallback.empty() && blank(fallback.back())) fallback.pop_back();
        c.error(2);
        found = fallback;
    }
    return copy_string(*found, buffer, size);
}

} // namespace transmute::win64
