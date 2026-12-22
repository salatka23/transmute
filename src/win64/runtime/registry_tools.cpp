// reg.exe and regedit.exe, following the reference of the reg command
// (https://learn.microsoft.com/windows-server/administration/windows-commands/reg)
// and the description of .reg files (support article 310516). regedit.exe has
// no window: it imports, exports and deletes as its command line says.
#include "win64/runtime/system_tools.hpp"

#include "win64/runtime/files.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>

namespace transmute::win64::system_tools {
namespace {

using Dword = std::uint32_t;
using Bytes = std::vector<std::byte>;
constexpr std::string_view A = "advapi32.dll", K = "kernel32.dll";
constexpr Dword reg_none = 0, reg_sz = 1, reg_expand_sz = 2, reg_binary = 3, reg_dword = 4, reg_multi_sz = 7, reg_qword = 11;
constexpr Dword key_read = 0x20019, key_write = 0x20006, view_64 = 0x100, view_32 = 0x200;

struct TypeName { View name; Dword type; };
constexpr TypeName type_names[]{
    {u"REG_NONE",0},{u"REG_SZ",1},{u"REG_EXPAND_SZ",2},{u"REG_BINARY",3},{u"REG_DWORD",4},{u"REG_DWORD_LITTLE_ENDIAN",4},
    {u"REG_DWORD_BIG_ENDIAN",5},{u"REG_MULTI_SZ",7},{u"REG_QWORD",11},{u"REG_LINK",6},{u"REG_RESOURCE_LIST",8},
    {u"REG_FULL_RESOURCE_DESCRIPTOR",9},{u"REG_RESOURCE_REQUIREMENTS_LIST",10}};

struct Root { View name, brief; Dword key; };
constexpr Root roots[]{
    {u"HKEY_LOCAL_MACHINE",u"HKLM",0x80000002},{u"HKEY_CURRENT_USER",u"HKCU",0x80000001},
    {u"HKEY_CLASSES_ROOT",u"HKCR",0x80000000},{u"HKEY_USERS",u"HKU",0x80000003},
    {u"HKEY_CURRENT_CONFIG",u"HKCC",0x80000005}};

bool same(View a, View b) {
    return a.size() == b.size() && fold_case(a) == fold_case(b);
}
bool blank(char16_t c) { return c == u' ' || c == u'\t'; }
int hex_digit(char16_t c) {
    if (c >= u'0' && c <= u'9') return c-u'0';
    if (c >= u'a' && c <= u'f') return c-u'a'+10;
    if (c >= u'A' && c <= u'F') return c-u'A'+10;
    return -1;
}
Text number(std::uint64_t value, int base, std::size_t width = 0) {
    char digits[24];
    const auto end = std::to_chars(digits,digits+sizeof digits,value,base).ptr;
    Text result(digits,end);
    if (result.size() < width) result.insert(0,width-result.size(),u'0');
    return result;
}
Bytes bytes_of(View text) {
    Bytes data(2*text.size());
    std::memcpy(data.data(),text.data(),data.size());
    return data;
}
Text text_of(const Bytes& data) {
    Text text(data.size()/2,u'\0');
    std::memcpy(text.data(),data.data(),2*text.size());
    return text;
}

struct Value { Text name; Dword type; Bytes data; };

struct Path {
    const Root* root{};
    Text key;
    Text full() const { return Text(root->name)+(key.empty() ? u"" : u"\\"+key); }
};

// A key that is closed at the end.
class Key {
public:
    explicit Key(Context& x, Va handle = 0) : x_(&x), handle_(handle) {}
    Key(Key&& other) noexcept : x_(other.x_), handle_(std::exchange(other.handle_,0)) {}
    Key& operator=(Key&& other) noexcept { std::swap(handle_,other.handle_); return *this; }
    ~Key() { close(); }
    void close() { if (handle_) CoreOps::invoke(*x_,A,"RegCloseKey",{std::exchange(handle_,0)}); }
    explicit operator bool() const { return handle_ != 0; }
    Va get() const { return handle_; }

    static Key open(Context& x, const Path& path, Dword access, Dword& error) {
        const Buffer name(x,path.key), out(x,8);
        error = Dword(CoreOps::invoke(x,A,"RegOpenKeyExW",{path.root->key,name.address(),0,access,out.address()}));
        return Key(x,error ? 0 : x.m.read<Va>(out.address()));
    }
    static Key create(Context& x, const Path& path, Dword access, Dword& error) {
        const Buffer name(x,path.key), out(x,8);
        error = Dword(CoreOps::invoke(x,A,"RegCreateKeyExW",{path.root->key,name.address(),0,0,0,access,0,out.address(),0}));
        return Key(x,error ? 0 : x.m.read<Va>(out.address()));
    }

    std::optional<Value> value(const Text& name) const {
        const Buffer id(*x_,name), type(*x_,16);
        const auto size = type.address()+8;
        if (CoreOps::invoke(*x_,A,"RegQueryValueExW",{handle_,id.address(),0,type.address(),0,size})) return std::nullopt;
        const Buffer data(*x_,x_->m.read<Dword>(size)+8);
        if (CoreOps::invoke(*x_,A,"RegQueryValueExW",{handle_,id.address(),0,type.address(),data.address(),size})) return std::nullopt;
        return Value{name,x_->m.read<Dword>(type.address()),bytes(data.address(),x_->m.read<Dword>(size))};
    }
    Dword set(const Value& value) const {
        const Buffer id(*x_,value.name), data(*x_,value.data.size());
        x_->m.write(data.address(),value.data.data(),value.data.size());
        return Dword(CoreOps::invoke(*x_,A,"RegSetValueExW",{handle_,id.address(),0,value.type,data.address(),value.data.size()}));
    }
    Dword remove(const Text& name) const {
        const Buffer id(*x_,name);
        return Dword(CoreOps::invoke(*x_,A,"RegDeleteValueW",{handle_,id.address()}));
    }
    // Everything below the key.
    Dword clear() const { return Dword(CoreOps::invoke(*x_,A,"RegDeleteTreeW",{handle_,0})); }

    std::vector<Value> values() const {
        std::vector<Value> result;
        const auto sizes = info();
        const Buffer name(*x_,2*sizes.name+4), data(*x_,sizes.data+8), out(*x_,16);
        for (Dword i = 0; !x_->t.exited; ++i) {
            x_->m.write(out.address(),sizes.name+1);
            x_->m.write(out.address()+8,sizes.data);
            if (CoreOps::invoke(*x_,A,"RegEnumValueW",{handle_,i,name.address(),out.address(),0,out.address()+4,data.address(),out.address()+8})) break;
            result.push_back({text(name.address(),x_->m.read<Dword>(out.address())),x_->m.read<Dword>(out.address()+4),
                              bytes(data.address(),x_->m.read<Dword>(out.address()+8))});
        }
        return result;
    }
    std::vector<Text> subkeys() const {
        std::vector<Text> result;
        const auto sizes = info();
        const Buffer name(*x_,2*sizes.key+4), out(*x_,8);
        for (Dword i = 0; !x_->t.exited; ++i) {
            x_->m.write(out.address(),sizes.key+1);
            if (CoreOps::invoke(*x_,A,"RegEnumKeyExW",{handle_,i,name.address(),out.address(),0,0,0,0})) break;
            result.push_back(text(name.address(),x_->m.read<Dword>(out.address())));
        }
        return result;
    }

private:
    struct Sizes { Dword key, name, data; };
    Sizes info() const {
        const Buffer out(*x_,16);
        CoreOps::invoke(*x_,A,"RegQueryInfoKeyW",{handle_,0,0,0,0,out.address(),0,0,out.address()+4,out.address()+8,0,0});
        return x_->m.read<Sizes>(out.address());
    }
    Bytes bytes(Va address, std::size_t size) const {
        Bytes data(size);
        x_->m.read(address,data.data(),size);
        return data;
    }
    Text text(Va address, std::size_t units) const { return text_of(bytes(address,2*units)); }
    Context* x_;
    Va handle_;
};

Dword remove_key(Context& x, const Path& path, Dword view) {
    Dword error{};
    {
        const auto key = Key::open(x,path,key_read|key_write|0x10000|view,error);
        if (error) return error;
        if ((error = key.clear())) return error;
    }
    const Buffer name(x,path.key);
    return Dword(CoreOps::invoke(x,A,"RegDeleteKeyExW",{path.root->key,name.address(),view,0}));
}

// ---- .reg files ----

constexpr View version_5 = u"Windows Registry Editor Version 5.00";

class Import {
public:
    Import(Context& x, Dword view) : x_(x), view_(view), key_(x) {}

    // False when the file has none of the known headers.
    bool run(const Bytes& data) {
        read(data);
        if (lines_.empty()) return false;
        View head = lines_.front();
        skip(head);
        if (head == version_5) unicode_data_ = true;
        else if (!head.starts_with(u"REGEDIT")) return false;
        else if (head == u"REGEDIT") {
            for (at_ = 1; at_ < lines_.size() && !x_.t.exited; ++at_) old_line(lines_[at_]);
            return true;
        } else if (head != u"REGEDIT4") return true; // a version nobody knows: nothing to do
        for (at_ = 1; at_ < lines_.size() && !x_.t.exited; ++at_) line(lines_[at_]);
        return true;
    }
    Dword error() const { return error_; }

private:
    void read(const Bytes& data) {
        const auto byte = [&](std::size_t i) { return i < data.size() ? std::to_integer<unsigned>(data[i]) : 0; };
        Text text;
        if (byte(0) == 0xff && byte(1) == 0xfe) text = text_of(Bytes(data.begin()+2,data.end()));
        else if (byte(0) == 0xef && byte(1) == 0xbb && byte(2) == 0xbf)
            text = utf16(std::string_view(reinterpret_cast<const char*>(data.data())+3,data.size()-3));
        else text = from_ansi(data);
        for (std::size_t from = 0; from < text.size();) {
            const auto end = std::min(text.find_first_of(u"\r\n",from),text.size());
            lines_.push_back(text.substr(from,end-from));
            from = end+1;
            if (end+1 < text.size() && text[end] == u'\r' && text[end+1] == u'\n') ++from;
        }
    }
    Text from_ansi(const Bytes& data) {
        if (data.empty()) return {};
        const Buffer narrow(x_,data.size()), wide(x_,2*data.size());
        x_.m.write(narrow.address(),data.data(),data.size());
        const auto units = Dword(CoreOps::invoke(x_,K,"MultiByteToWideChar",{0,0,narrow.address(),data.size(),wide.address(),data.size()}));
        Bytes result(2*std::size_t{units});
        x_.m.read(wide.address(),result.data(),result.size());
        return text_of(result);
    }

    static void skip(View& text) { while (!text.empty() && blank(text.front())) text.remove_prefix(1); }
    static bool ends(View text) { skip(text); return text.empty() || text.front() == u';'; }
    static bool prefix(View& text, View wanted) {
        if (text.size() < wanted.size() || !same(text.substr(0,wanted.size()),wanted)) return false;
        text.remove_prefix(wanted.size());
        return true;
    }
    // Up to eight hexadecimal digits.
    static std::optional<Dword> hexadecimal(View& text) {
        std::uint64_t value = 0;
        unsigned digits = 0;
        for (; !text.empty() && hex_digit(text.front()) >= 0; text.remove_prefix(1), ++digits)
            if (digits < 9) value = value*16+std::uint64_t(hex_digit(text.front()));
        return digits && digits <= 8 ? std::optional(Dword(value)) : std::nullopt;
    }
    static std::optional<Text> quoted(View& text) {
        if (text.empty() || text.front() != u'"') return std::nullopt;
        Text result;
        for (std::size_t i = 1; i < text.size(); ++i) {
            auto c = text[i];
            if (c == u'"') {
                text.remove_prefix(i+1);
                return result;
            }
            if (c == u'\\') {
                if (++i == text.size()) return std::nullopt;
                c = text[i];
                if (c == u'n') c = u'\n';
                else if (c == u'r') c = u'\r';
                else if (c != u'\\' && c != u'"') return std::nullopt;
            }
            result += c;
        }
        return std::nullopt;
    }
    static std::optional<Path> path(View name, bool exact) {
        while (name.ends_with(u'\\')) name.remove_suffix(1);
        const auto end = std::min(name.find(u'\\'),name.size());
        for (const auto& root : roots)
            if (exact ? root.name == name.substr(0,end) : same(root.name,name.substr(0,end)))
                return Path{&root,Text(name.substr(std::min(end+1,name.size())))};
        return std::nullopt;
    }
    void failed(Dword error) { if (error && !error_) error_ = error; }

    // Windows 3.1: "HKEY_CLASSES_ROOT\key = value", the key's own value.
    void old_line(View text) {
        const auto end = std::min(text.find(u' '),text.size());
        const auto where = path(text.substr(0,end),true);
        if (!where || where->key.empty()) return;
        text.remove_prefix(end);
        while (text.starts_with(u' ')) text.remove_prefix(1);
        if (text.starts_with(u'=')) {
            text.remove_prefix(1);
            if (text.starts_with(u' ')) text.remove_prefix(1);
        }
        Dword error{};
        const auto key = Key::create(x_,*where,key_write|view_,error);
        if (key) error = key.set({{},reg_sz,bytes_of(Text(text)+u'\0')});
        failed(error);
    }

    void line(View text) {
        skip(text);
        if (text.empty() || text.front() == u';' || text.front() == u'#') return;
        if (text.front() == u'[') { section(text); return; }
        Text name;
        if (text.front() == u'@') text.remove_prefix(1);
        else if (auto read = quoted(text)) name = std::move(*read);
        else return;
        skip(text);
        if (!text.starts_with(u'=')) return;
        text.remove_prefix(1);
        skip(text);
        Value value{std::move(name),reg_sz,{}};
        if (text.starts_with(u'-')) {
            if (!ends(text.substr(1)) || !key_) return;
            const auto error = key_.remove(value.name);
            if (error != 2) failed(error);
            return;
        }
        if (text.starts_with(u'"')) {
            auto data = quoted(text);
            if (!data || !ends(text)) return;
            value.data = bytes_of(*data+u'\0');
        } else if (prefix(text,u"dword:")) {
            skip(text);
            const auto data = hexadecimal(text);
            if (!data || !ends(text)) return;
            value.type = reg_dword;
            value.data.resize(4);
            std::memcpy(value.data.data(),&*data,4);
        } else if (prefix(text,u"hex")) {
            value.type = reg_binary;
            if (text.starts_with(u'(')) {
                text.remove_prefix(1);
                const auto type = hexadecimal(text);
                if (!type || !text.starts_with(u')')) return;
                value.type = *type;
                text.remove_prefix(1);
            }
            if (!text.starts_with(u':')) return;
            text.remove_prefix(1);
            if (!list(text,value.data)) return;
            if (value.type == reg_sz || value.type == reg_expand_sz || value.type == reg_multi_sz) complete(value.data);
        } else return;
        if (key_) failed(key_.set(value));
    }

    void section(View text) {
        key_.close();
        const auto end = text.rfind(u']');
        if (end == text.npos) return;
        text = text.substr(1,end-1);
        const bool remove = text.starts_with(u'-');
        if (remove) text.remove_prefix(1);
        const auto where = path(text,false);
        if (!where) return;
        Dword error{};
        if (!remove) key_ = Key::create(x_,*where,key_read|key_write|view_,error);
        else if (!where->key.empty()) {
            error = remove_key(x_,*where,view_);
            if (error == 2) error = 0;
        }
        failed(error);
    }

    // Bytes separated by commas. After a comma, or before the first byte, a
    // backslash continues the list on the next line that is neither empty nor
    // a comment.
    bool list(View text, Bytes& data) {
        for (bool first = true, comma = false;;) {
            skip(text);
            if (text.empty() || text.front() == u';') return true;
            if (text.front() == u'\\') {
                if ((!first && !comma) || !ends(text.substr(1))) return false;
                do {
                    if (++at_ == lines_.size()) return true;
                    text = lines_[at_];
                } while (ends(text));
                skip(text);
                if (text.front() == u'\\') return false;
                first = false;
                comma = true;
                continue;
            }
            if (!first && !comma) return false;
            const auto value = hexadecimal(text);
            if (!value || *value > 0xff) return false;
            data.push_back(std::byte(*value));
            first = comma = false;
            skip(text);
            if (text.starts_with(u',')) {
                comma = true;
                text.remove_prefix(1);
            }
        }
    }

    // A string has UTF-16 characters and a terminator in the registry.
    void complete(Bytes& data) {
        if (data.empty()) return;
        if (!unicode_data_) data = bytes_of(from_ansi(data));
        if (data.size() & 1) data.push_back(std::byte{});
        if (data[data.size()-1] != std::byte{} || data[data.size()-2] != std::byte{}) data.resize(data.size()+2);
    }

    Context& x_;
    Dword view_, error_{};
    Key key_;
    bool unicode_data_{};
    std::vector<Text> lines_;
    std::size_t at_{};
};

struct Export {
    Context& x;
    Dword view;
    bool ansi{}; // the REGEDIT4 format
    Text out{};

    static void quote(Text& out, View text) {
        out += u'"';
        for (const auto c : text) {
            if (c == u'"' || c == u'\\') out += u'\\';
            out += c;
        }
        out += u'"';
    }
    void value(const Value& value) {
        const auto start = out.size();
        if (value.name.empty()) out += u'@';
        else quote(out,value.name);
        out += u'=';
        if (value.type == reg_sz) {
            const auto text = text_of(value.data);
            quote(out,View(text).substr(0,text.find(u'\0')));
        } else if (value.type == reg_dword && value.data.size() == 4) {
            Dword number_{};
            std::memcpy(&number_,value.data.data(),4);
            out += u"dword:"+number(number_,16,8);
        } else {
            out += value.type == reg_binary ? u"hex:" : u"hex("+number(value.type,16)+u"):";
            auto data = value.data;
            if (ansi && (value.type == reg_expand_sz || value.type == reg_multi_sz)) {
                const auto text = utf8(text_of(data));
                data.resize(text.size());
                std::memcpy(data.data(),text.data(),text.size());
            }
            auto column = out.size()-start;
            for (std::size_t i = 0; i < data.size(); ++i) {
                out += number(std::to_integer<unsigned>(data[i]),16,2);
                if (i+1 == data.size()) break;
                out += u',';
                if ((column += 3) > 76) {
                    out += u"\\\r\n  ";
                    column = 2;
                }
            }
        }
        out += u"\r\n";
    }
    void tree(const Path& path, const Key& key) {
        out += u"["+path.full()+u"]\r\n";
        for (const auto& item : key.values()) value(item);
        out += u"\r\n";
        for (const auto& name : key.subkeys()) {
            const Path below{path.root,path.key.empty() ? name : path.key+u"\\"+name};
            Dword error{};
            if (const auto child = Key::open(x,below,key_read|view,error)) tree(below,child);
        }
    }
    Bytes file() const {
        if (ansi) {
            const auto text = utf8(u"REGEDIT4\r\n\r\n"+out);
            Bytes data(text.size());
            std::memcpy(data.data(),text.data(),text.size());
            return data;
        }
        return bytes_of(u"\ufeff"+Text(version_5)+u"\r\n\r\n"+out);
    }
};

// ---- reg.exe ----

constexpr View done = u"Operation completed.\r\n", cancelled = u"Nothing was changed.\r\n";

// Failures have exit code 1. A Failure without a text has nothing to add.
struct Failure { Text text; };
[[noreturn]] void fail(View text) { throw Failure{Text(text)}; }
[[noreturn]] void fail_with(Context& x, Dword error) {
    if (error == 2) fail(u"The registry key or value was not found.");
    if (error == 5) fail(u"Access denied.");
    const Buffer out(x,1024);
    const auto units = Dword(CoreOps::invoke(x,K,"FormatMessageW",{0x1200,0,error,0,out.address(),511,0}));
    auto text = units ? x.c.wide(out.address()) : Text{};
    while (!text.empty() && (text.back() == u'\r' || text.back() == u'\n')) text.pop_back();
    fail(text.empty() ? u"Error "+number(error,10)+u"." : text);
}

struct Switch { View name; bool argument; };

struct Command {
    Context& x;
    std::vector<Text> names;               // what is no switch, in order
    std::map<Text,Text> given;             // switches, in lower case

    Command(Context& x, std::span<const Text> arguments, std::initializer_list<Switch> switches, std::size_t count) : x(x) {
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const auto& item = arguments[i];
            // The keys and files come first.
            if (names.size() < count) {
                if (item.empty() || item.front() == u'/') fail(u"Invalid syntax. A key or file name is missing.");
                names.push_back(item);
                continue;
            }
            if (item.size() < 2 || (item.front() != u'/' && item.front() != u'-')) fail(u"Invalid syntax: "+item);
            const auto name = fold_case(View(item).substr(1));
            const auto known = std::ranges::find_if(switches,[&](const Switch& s) { return s.name == name; });
            Text value;
            if (known == switches.end()) {
                if (name != u"reg:32" && name != u"reg:64") fail(u"Invalid option: "+item);
            } else if (known->argument) {
                if (++i == arguments.size()) fail(u"Invalid syntax. A value is missing after "+item+u".");
                value = arguments[i];
            }
            if (!given.try_emplace(name,value).second) fail(u"Invalid syntax. "+item+u" is given twice.");
        }
        if (names.size() < count) fail(u"Invalid syntax. A key or file name is missing.");
        if (has(u"reg:32") && has(u"reg:64")) fail(u"Invalid syntax. Only one registry view can be used.");
    }
    bool has(View name) const { return given.contains(Text(name)); }
    const Text& at(View name) const { return given.at(Text(name)); }
    Dword view() const { return has(u"reg:32") ? view_32 : has(u"reg:64") ? view_64 : 0; }
};

// `root` tells whether the name of a root key alone will do.
Path key_path(View name, bool root = true) {
    if (name.starts_with(u"\\\\")) fail(u"Remote registries are not supported.");
    const auto end = std::min(name.find(u'\\'),name.size());
    for (const auto& item : roots) {
        if (!same(item.name,name.substr(0,end)) && !same(item.brief,name.substr(0,end))) continue;
        auto key = name.substr(std::min(end+1,name.size()));
        if (key.ends_with(u'\\')) key.remove_suffix(1);
        if (key.ends_with(u'\\') || key.starts_with(u'\\') || (key.empty() && !root)) break;
        return {&item,Text(key)};
    }
    fail(u"Invalid key name.");
}

std::optional<std::uint64_t> integer(View text, bool negative) {
    const bool minus = negative && text.starts_with(u'-');
    if (minus) text.remove_prefix(1);
    int base = 10;
    if (!minus && text.size() > 2 && text[0] == u'0' && (text[1] == u'x' || text[1] == u'X')) {
        base = 16;
        text.remove_prefix(2);
    }
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    for (const auto c : text) {
        const int digit = hex_digit(c);
        if (digit < 0 || digit >= base) return std::nullopt;
        if (__builtin_mul_overflow(value,std::uint64_t(base),&value) ||
            __builtin_add_overflow(value,std::uint64_t(digit),&value)) return std::nullopt;
    }
    return minus ? 0-value : value;
}

Bytes data_of(Dword type, const Text* text, View separator) {
    const auto plain = [&](unsigned size) {
        const auto value = text ? integer(*text,size == 8) : size == 8 ? std::optional<std::uint64_t>(0) : std::nullopt;
        if (!value || (size == 4 && *value > UINT32_MAX)) fail(u"Invalid data. The value must be a number that fits its type.");
        Bytes data(size);
        std::memcpy(data.data(),&*value,size);
        return data;
    };
    switch (type) {
    case reg_none: case reg_sz: case reg_expand_sz: return bytes_of((text ? *text : Text{})+u'\0');
    case 4: case 5: return plain(4);
    case reg_qword: return plain(8);
    case reg_multi_sz: {
        Text list;
        for (View rest = text ? View(*text) : View{}; !rest.empty();) {
            const auto end = rest.find(separator);
            // Only the list with a single empty string may have one.
            if (!end && rest != separator) fail(u"Invalid data. The list has an empty string.");
            list += rest.substr(0,end);
            list += u'\0';
            rest = end == rest.npos ? View{} : rest.substr(end+separator.size());
            if (!end) break;
        }
        return bytes_of(list+u'\0');
    }
    case reg_binary: {
        Bytes data;
        const Text digits = !text ? Text{} : text->size() & 1 ? u"0"+*text : *text;
        for (std::size_t i = 0; i < digits.size(); i += 2) {
            const int high = hex_digit(digits[i]), low = hex_digit(digits[i+1]);
            if (high < 0 || low < 0) fail(u"Invalid data. The value must have hexadecimal digits.");
            data.push_back(std::byte(high*16+low));
        }
        return data;
    }
    default: fail(u"Values of this type cannot be added.");
    }
}

Dword type_of(View name) {
    for (const auto& item : type_names) if (same(item.name,name)) return item.type;
    fail(u"Invalid type: "+Text(name));
}

unsigned add(Context& x, std::span<const Text> arguments) {
    const Command command(x,arguments,{{u"v",true},{u"ve",false},{u"t",true},{u"d",true},{u"s",true},{u"f",false}},1);
    if (command.has(u"v") && command.has(u"ve")) fail(u"Invalid syntax. /v and /ve cannot be used together.");
    const auto path = key_path(command.names[0],false);
    if (command.names[0].ends_with(u'\\') && path.key.empty()) fail(u"Invalid key name.");
    Value value{command.has(u"v") ? command.at(u"v") : Text{},command.has(u"t") ? type_of(command.at(u"t")) : reg_sz,{}};
    if (command.has(u"s") && command.at(u"s").size() != 1) fail(u"Invalid syntax. The separator must be one character.");
    value.data = data_of(value.type,command.has(u"d") ? &command.at(u"d") : nullptr,command.has(u"s") ? View(command.at(u"s")) : View(u"\\0"));
    Dword error{};
    const auto key = Key::create(x,path,key_read|key_write|command.view(),error);
    if (error) fail_with(x,error);
    if (!command.has(u"f") && key.value(value.name) &&
        !confirm(x,u"The value "+(value.name.empty() ? Text(u"(Default)") : value.name)+u" exists already. Overwrite it")) {
        print(x,cancelled);
        return 0;
    }
    if ((error = key.set(value))) fail_with(x,error);
    print(x,done);
    return 0;
}

unsigned erase(Context& x, std::span<const Text> arguments) {
    const Command command(x,arguments,{{u"v",true},{u"ve",false},{u"va",false},{u"f",false}},1);
    if (command.has(u"v")+command.has(u"ve")+command.has(u"va") > 1) fail(u"Invalid syntax. Only one of /v, /ve and /va can be used.");
    const bool values = command.has(u"v") || command.has(u"ve") || command.has(u"va");
    const auto path = key_path(command.names[0],values);
    Dword error{};
    const auto key = Key::open(x,path,key_read|key_write|command.view(),error);
    if (error) fail_with(x,error);
    if (!command.has(u"f")) {
        const auto question = !values ? u"Permanently delete the registry key "+path.full()
            : command.has(u"va") ? u"Delete all values under the registry key "+path.full()
            : u"Delete the registry value "+(command.has(u"v") ? command.at(u"v") : Text(u"(Default)"));
        if (!confirm(x,question)) {
            print(x,cancelled);
            return 0;
        }
    }
    if (!values) error = remove_key(x,path,command.view());
    else if (command.has(u"va")) {
        for (const auto& item : key.values()) if (const auto one = key.remove(item.name)) error = one;
    } else error = key.remove(command.has(u"v") ? command.at(u"v") : Text{});
    if (error) fail_with(x,error);
    print(x,done);
    return 0;
}

struct Query {
    Context& x;
    const Command& command;
    bool recursive, plain; // plain: no search
    View separator;
    std::optional<Dword> type;
    unsigned matches{};

    bool match(View text) const {
        const auto& wanted = command.at(u"f");
        const bool exact = command.has(u"e");
        if (command.has(u"c")) return exact ? text == wanted : text.find(wanted) != text.npos;
        const auto folded = fold_case(text), pattern = fold_case(wanted);
        return exact ? folded == pattern : folded.find(pattern) != folded.npos;
    }
    Text data(const Value& value) const {
        switch (value.type) {
        case reg_sz: case reg_expand_sz: {
            auto text = text_of(value.data);
            return text.substr(0,text.find(u'\0'));
        }
        case reg_multi_sz: {
            auto text = text_of(value.data);
            while (!text.empty() && !text.back()) text.pop_back();
            Text result;
            for (const auto c : text) if (c) result += c; else result += separator;
            return result;
        }
        case 4: case 5: case reg_qword:
            if (value.data.size() == 4 || value.data.size() == 8) {
                std::uint64_t number_{};
                std::memcpy(&number_,value.data.data(),value.data.size());
                return u"0x"+number(number_,16);
            }
            [[fallthrough]];
        default: {
            Text result;
            for (const auto byte : value.data) for (const auto c : number(std::to_integer<unsigned>(byte),16,2))
                result += c >= u'a' ? char16_t(c-32) : c;
            return result;
        }
        }
    }
    void show(const Value& value, bool missing = false) const {
        Text name = u"0x"+number(value.type,16);
        for (const auto& item : type_names) if (item.type == value.type) { name = item.name; break; }
        if (command.has(u"z")) name += u" ("+number(value.type,10)+u")";
        print(x,u"    "+(value.name.empty() ? Text(u"(Default)") : value.name)+u"    "+name+u"    "+
                (missing ? Text(u"(value not set)") : data(value))+u"\r\n");
    }
    bool selected(const Value& value) const {
        if (type && value.type != *type) return false;
        if (plain) return true;
        const bool keys = command.has(u"k"), contents = command.has(u"d");
        const bool names = command.has(u"v") || command.has(u"ve") || (!keys && !contents);
        return (names && match(value.name)) || ((contents || !keys) && match(data(value)));
    }

    void visit(const Path& path, const Key& key, bool top) {
        std::vector<Value> shown;
        bool missing = false;
        if (plain && (command.has(u"v") || command.has(u"ve"))) {
            const auto name = command.has(u"v") ? command.at(u"v") : Text{};
            if (auto value = key.value(name); value && (!type || value->type == *type)) shown.push_back(std::move(*value));
            else if (command.has(u"ve") && !recursive && !type) {
                shown.push_back({{},reg_sz,{}});
                missing = true;
            }
        } else for (auto& value : key.values()) if (selected(value)) shown.push_back(std::move(value));
        const bool one = plain && (command.has(u"v") || command.has(u"ve"));
        const bool names = !plain && !command.has(u"v") && !command.has(u"ve") && (command.has(u"k") || !command.has(u"d"));
        const bool named = !top && names && match(View(path.key).substr(path.key.rfind(u'\\')+1));
        if (!shown.empty() || named || (recursive && plain && !one && !top)) {
            print(x,path.full()+u"\r\n");
            for (const auto& value : shown) show(value,missing);
            if (!shown.empty() || recursive) print(x,u"\r\n");
            matches += unsigned(shown.size())+named;
        }
        if (one && !recursive) return;
        for (const auto& name : key.subkeys()) {
            const Path below{path.root,path.key.empty() ? name : path.key+u"\\"+name};
            if (!recursive) {
                if (plain) print(x,below.full()+u"\r\n");
                else if (names && match(name)) {
                    ++matches;
                    print(x,below.full()+u"\r\n");
                }
                continue;
            }
            Dword error{};
            if (const auto child = Key::open(x,below,key_read|command.view(),error)) visit(below,child,false);
        }
    }
};

unsigned query(Context& x, std::span<const Text> arguments) {
    // The name after /v may be left out in a search.
    std::vector<Text> words(arguments.begin(),arguments.end());
    const bool search = std::ranges::any_of(words,[](const Text& word) { return same(word,u"/f"); });
    if (search) for (std::size_t i = 0; i < words.size(); ++i)
        if (same(words[i],u"/v") && (i+1 == words.size() || words[i+1].starts_with(u'/'))) { words.insert(words.begin()+std::ptrdiff_t(i)+1,Text{}); break; }
    const Command command(x,words,{{u"v",true},{u"ve",false},{u"s",false},{u"se",true},{u"f",true},{u"k",false},{u"d",false},
                                       {u"c",false},{u"e",false},{u"t",true},{u"z",false}},1);
    if (command.has(u"v") && command.has(u"ve")) fail(u"Invalid syntax. /v and /ve cannot be used together.");
    if (!search && (command.has(u"k") || command.has(u"d") || command.has(u"c") || command.has(u"e")))
        fail(u"Invalid syntax. This option needs /f.");
    const auto path = key_path(command.names[0]);
    Query query{x,command,command.has(u"s"),!search,u"\\0",{}};
    if (command.has(u"se")) {
        if (command.at(u"se").size() != 1) fail(u"Invalid syntax. The separator must be one character.");
        query.separator = command.at(u"se");
    }
    if (command.has(u"t")) query.type = type_of(command.at(u"t"));
    Dword error{};
    const auto key = Key::open(x,path,key_read|command.view(),error);
    if (error) fail_with(x,error);
    const bool one = command.has(u"v") || command.has(u"ve");
    if (query.plain && one && !query.recursive && command.has(u"v") && !key.value(command.at(u"v"))) fail_with(x,2);
    print(x,u"\r\n");
    query.visit(path,key,true);
    if (search || (one && query.recursive)) {
        print(x,u"Matches: "+number(query.matches,10)+u".\r\n");
        return query.matches ? 0 : 1;
    }
    return 0;
}

void copy_key(Context& x, const Path& from, const Path& to, const Command& command, bool& overwrite) {
    Dword error{};
    const auto source = Key::open(x,from,key_read|command.view(),error);
    if (error) fail_with(x,error);
    const auto target = Key::create(x,to,key_read|key_write|command.view(),error);
    if (error) fail_with(x,error);
    // Listed first: the target may be below the source.
    const auto below = command.has(u"s") ? source.subkeys() : std::vector<Text>{};
    for (const auto& value : source.values()) {
        if (!overwrite && target.value(value.name) &&
            !confirm(x,u"The value "+to.full()+u"\\"+value.name+u" exists already. Overwrite it")) continue;
        if ((error = target.set(value))) fail_with(x,error);
    }
    const auto join = [](const Path& path, const Text& name) { return Path{path.root,path.key.empty() ? name : path.key+u"\\"+name}; };
    for (const auto& name : below) copy_key(x,join(from,name),join(to,name),command,overwrite);
}

unsigned copy(Context& x, std::span<const Text> arguments) {
    const Command command(x,arguments,{{u"s",false},{u"f",false}},2);
    const auto from = key_path(command.names[0]), to = key_path(command.names[1]);
    if (from.root == to.root && same(from.key,to.key)) fail(u"A key cannot be copied onto itself.");
    bool overwrite = command.has(u"f");
    copy_key(x,from,to,command,overwrite);
    print(x,done);
    return 0;
}

bool exists(Context& x, const Text& file) {
    const Buffer name(x,file);
    return Dword(CoreOps::invoke(x,K,"GetFileAttributesW",{name.address()})) != UINT32_MAX;
}

unsigned save(Context& x, std::span<const Text> arguments) {
    const Command command(x,arguments,{{u"y",false}},2);
    const auto path = key_path(command.names[0]);
    Dword error{};
    const auto key = Key::open(x,path,key_read|command.view(),error);
    if (error) fail_with(x,error);
    if (!command.has(u"y") && exists(x,command.names[1]) &&
        !confirm(x,u"The file "+command.names[1]+u" exists already. Overwrite it")) {
        print(x,cancelled);
        return 0;
    }
    Export all{x,command.view()};
    all.tree(path,key);
    if (!write_file(x,command.names[1],all.file())) fail(u"The file cannot be written.");
    print(x,done);
    return 0;
}

unsigned load(Context& x, std::span<const Text> arguments) {
    const Command command(x,arguments,{},1);
    const auto data = read_file(x,command.names[0]);
    if (!data) fail(u"The file cannot be read.");
    Import file(x,command.view());
    if (!file.run(*data)) fail(u"The file is not a registry script.");
    if (file.error()) fail_with(x,file.error());
    print(x,done,true);
    return 0;
}

struct Operation {
    View name;
    unsigned (*run)(Context&, std::span<const Text>);
    View usage;
};
constexpr Operation operations[]{
    {u"query",query,u"REG QUERY key [/v [name] | /ve] [/s] [/f text [/k] [/d] [/c] [/e]] [/t type] [/z] [/se separator]"},
    {u"add",add,u"REG ADD key [/v name | /ve] [/t type] [/s separator] [/d data] [/f]"},
    {u"delete",erase,u"REG DELETE key [/v name | /ve | /va] [/f]"},
    {u"copy",copy,u"REG COPY from to [/s] [/f]"},
    {u"export",save,u"REG EXPORT key file [/y]"},
    {u"import",load,u"REG IMPORT file"},
};
constexpr View views = u" [/reg:32 | /reg:64]\r\n";

bool help(View word) {
    const auto name = word.substr(std::min<std::size_t>(1,word.size()));
    return (word.starts_with(u'/') || word.starts_with(u'-')) && (name == u"?" || same(name,u"h"));
}

} // namespace

unsigned reg(Context& x, const std::vector<Text>& arguments) try {
    if (arguments.empty()) fail(u"Invalid syntax. An operation such as QUERY or ADD is missing.");
    if (help(arguments[0])) {
        for (const auto& operation : operations) print(x,Text(operation.usage)+Text(views));
        return 0;
    }
    for (const auto& operation : operations) {
        if (!same(operation.name,arguments[0])) continue;
        const auto rest = std::span(arguments).subspan(1);
        if (rest.empty() || !help(rest[0])) return operation.run(x,rest);
        if (rest.size() > 1) fail(u"Invalid syntax.");
        print(x,Text(operation.usage)+Text(views));
        return 0;
    }
    fail(u"The operation "+arguments[0]+u" is unknown or not supported.");
} catch (const Failure& failure) {
    print(x,u"ERROR: "+failure.text+u"\r\n",true);
    return 1;
}

unsigned regedit(Context& x, const std::vector<Text>& arguments) {
    bool silent = false, ansi = false;
    enum class Task { import, save, remove } task = Task::import;
    std::vector<Text> names;
    const auto complain = [&](const Text& text) {
        // regedit.exe is a window program; its messages are boxes.
        if (silent) print(x,text+u"\r\n",true);
        else {
            const Buffer body(x,text), title(x,u"Registry Editor");
            CoreOps::invoke(x,"user32.dll","MessageBoxW",{0,body.address(),title.address(),0x10});
        }
        return 1u;
    };
    for (const auto& word : arguments) {
        if (word.size() < 2 || (word.front() != u'/' && word.front() != u'-')) {
            names.push_back(word);
            continue;
        }
        switch (word[1] | 0x20) {
        case u's': silent = true; break;
        case u'e': task = Task::save; ansi = word.size() > 2 && (word[2] | 0x20) == u'a'; break;
        case u'a': task = Task::save; ansi = true; break;
        case u'd': task = Task::remove; break;
        case u'i': case u'c': case u'm': case u'v': case u'l': case u'r': break;
        default: return complain(u"Unknown option: "+word);
        }
    }
    try {
        if (names.empty()) return complain(u"This registry editor has no window. Name a .reg file to import, or use /e to export and /d to delete.");
        if (task == Task::remove) {
            for (const auto& name : names) if (const auto error = remove_key(x,key_path(name,false),0)) fail_with(x,error);
            return 0;
        }
        if (task == Task::save) {
            Export all{x,0,ansi};
            for (const auto& path : names.size() > 1 ? std::vector{key_path(names[1])}
                                                     : std::vector{Path{&roots[0],{}},Path{&roots[3],{}}}) {
                Dword error{};
                const auto key = Key::open(x,path,key_read,error);
                if (error) fail_with(x,error);
                all.tree(path,key);
            }
            if (!write_file(x,names[0],all.file())) fail(u"The file "+names[0]+u" cannot be written.");
            return 0;
        }
        for (const auto& name : names) {
            const auto data = read_file(x,name);
            if (!data) fail(u"The file "+name+u" cannot be read.");
            if (!silent) {
                const Buffer body(x,u"Add the information in "+name+u" to the registry?"), title(x,u"Registry Editor");
                if (CoreOps::invoke(x,"user32.dll","MessageBoxW",{0,body.address(),title.address(),0x34}) != 6) return 0; // IDYES
            }
            Import file(x,0);
            if (!file.run(*data)) fail(u"The file "+name+u" is not a registry script.");
            if (file.error()) fail_with(x,file.error());
        }
        return 0;
    } catch (const Failure& failure) {
        return complain(failure.text);
    }
}

} // namespace transmute::win64::system_tools
