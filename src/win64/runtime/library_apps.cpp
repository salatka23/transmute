// The rest of SHLWAPI from its Microsoft Learn reference (shlwapi.h): path
// helpers that look at the disk or the registry, user-specific registry
// keys, threads with references, shared blocks, dates and messages, and the
// IUnknown and IStream helpers. shell.cpp, shell_strings.cpp and
// shlwapi_text.cpp hold the text functions.
#include "win64/runtime/service_util.hpp"
#include "win64/runtime/shell/paths.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <map>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Context = CoreOps::Context;
using String = std::u16string;
using View = std::u16string_view;
using service::text;
using service::encoded;
constexpr std::string_view L = "shlwapi.dll", K = "kernel32.dll", A = "advapi32.dll", U = "user32.dll", G = "gdi32.dll",
    O = "ole32.dll", P = "shlwapi.service";
constexpr Va e_fail = 0x80004005, e_pointer = 0x80004003, e_invalidarg = 0x80070057, e_nointerface = 0x80004002,
    e_outofmemory = 0x8007000e;
constexpr Va current_user = 0x80000001, local_machine = 0x80000002;
constexpr std::size_t max_path = 260;

Va kernel(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,K,name,args); }

// Wide copies of string arguments, alive until the service returns.
class Wide {
public:
    explicit Wide(Context& x) : x_(x) {}
    Va operator()(const String& value) {
        auto& block = blocks_.emplace_back(CoreOps::scratch(x_,value.size()*2+2));
        x_.m.write(block.address,value.c_str(),value.size()*2+2);
        return block.address;
    }
    // The argument itself when it is wide already.
    Va argument(Va address, bool wide) { return !address || wide ? address : (*this)(text(x_,address,false)); }
private:
    Context& x_;
    std::deque<decltype(CoreOps::scratch(std::declval<Context&>(),Va{}))> blocks_;
};

std::size_t units(const String& value, bool wide) { return wide ? value.size() : service::narrow(value).size(); }
// Store a string with its terminator when it fits `capacity` characters.
bool store(Context& x, Va out, const String& value, bool wide, std::size_t capacity = max_path) {
    const auto bytes = encoded(value,wide);
    if (!out || bytes.size() > capacity*(wide ? 2 : 1)) return false;
    x.m.write(out,bytes.data(),bytes.size());
    return true;
}
// Store as much as fits, always terminated. True when all of it did.
bool truncate(Context& x, Va out, const String& value, bool wide, std::size_t capacity) {
    if (!capacity) return false;
    service::Block block(capacity*(wide ? 2 : 1));
    const auto bytes = encoded(value,wide);
    const auto whole = bytes.size() <= block.size();
    if (whole) x.m.write(out,bytes.data(),bytes.size());
    else {
        block.fixed(0,value,capacity,wide);
        block.write(x.m,out);
    }
    return whole;
}

// ---- COM helpers ----
Va method(Context& x, Va object, unsigned slot, std::initializer_list<Va> args = {}) {
    std::vector<Va> all{object};
    all.insert(all.end(),args);
    return x.c.callback(x.m.read<Va>(x.m.read<Va>(object)+8*slot),all);
}
void release(Context& x, Va object) { if (object) method(x,object,2); }
struct Guid { Dword a; std::uint16_t b, c; std::array<std::uint8_t,8> d; };
constexpr std::array<std::uint8_t,8> com_tail{0xc0,0,0,0,0,0,0,0x46};
constexpr Guid iid_ole_window{0x00000114,0,0,com_tail}, iid_object_with_site{0xfc4801a3,0x2ba9,0x11cf,{0xa2,0x29,0,0xaa,0,0x3d,0x73,0x52}},
    iid_service_provider{0x6d5140c1,0x7436,0x11ce,{0x80,0x34,0,0xaa,0,0x60,0x09,0xfa}},
    iid_shell_view{0x000214e3,0,0,com_tail}, iid_dock_window{0x012dd920,0x7b26,0x11d0,{0x8c,0xa9,0,0xa0,0xc9,0x2d,0xbf,0xe8}},
    iid_connection_points{0xb196b284,0xbab4,0x101a,{0xb6,0x9c,0,0xaa,0,0x34,0x1d,0x07}};
// QueryInterface: the new reference, or zero.
Va query(Context& x, Va object, const Guid& id, Va& result) {
    const auto space = CoreOps::scratch(x,32);
    x.m.write(space.address,id);
    x.m.write<Va>(space.address+16,0);
    result = Dword(method(x,object,0,{space.address,space.address+16}));
    return Dword(result) >> 31 ? 0 : x.m.read<Va>(space.address+16);
}
Va get_window(Context& x) { // (object, window*)
    if (!x.arg(0)) return e_fail;
    for (const auto& id : {iid_ole_window,iid_dock_window,iid_shell_view}) {
        Va result{};
        if (const auto object = query(x,x.arg(0),id,result)) {
            result = Dword(method(x,object,3,{x.arg(1)})); // IOleWindow::GetWindow
            release(x,object);
            return result;
        }
    }
    return e_nointerface;
}
Va connect_point(Context& x) { // (sink, interface, connect, container, cookie*, point**)
    if (x.arg(5)) x.m.write<Va>(x.arg(5),0);
    if (!x.arg(3) || (x.arg32(2) && !x.arg(0)) || !x.arg(4)) return e_fail;
    Va result{};
    const auto container = query(x,x.arg(3),iid_connection_points,result);
    if (!container) return result;
    const auto space = CoreOps::scratch(x,8);
    result = Dword(method(x,container,4,{x.arg(1),space.address})); // FindConnectionPoint
    if (!(result >> 31)) {
        const auto point = x.m.read<Va>(space.address);
        if (!x.arg32(2)) result = Dword(method(x,point,6,{x.m.read<Dword>(x.arg(4))})); // Unadvise
        else result = Dword(method(x,point,5,{x.arg(0),x.arg(4)}));                    // Advise
        if (!(result >> 31) && x.arg(5)) x.m.write(x.arg(5),point);
        else release(x,point);
    }
    release(x,container);
    return result;
}
Va stream_read(Context& x, Va stream, Va out, Dword bytes) {
    const auto space = CoreOps::scratch(x,8);
    x.m.write<Va>(space.address,0);
    const auto result = Dword(method(x,stream,3,{out,bytes,space.address}));
    if (result >> 31) return result;
    return x.m.read<Dword>(space.address) == bytes ? 0 : e_fail;
}
Va stream_write(Context& x, Va stream, const service::Bytes& data) {
    const auto space = CoreOps::scratch(x,data.size()+8);
    x.m.write(space.address+8,data.data(),data.size());
    x.m.write<Va>(space.address,0);
    const auto result = Dword(method(x,stream,4,{space.address+8,data.size(),space.address}));
    if (result >> 31) return result;
    return x.m.read<Dword>(space.address) == data.size() ? 0 : e_fail;
}

// ---- Paths ----
template<bool W> Va compact(Context& x) { // (dc, path, width)
    const auto path = text(x,x.arg(1),W);
    if (!x.arg(1)) return 0;
    const auto dc = x.arg(0) ? x.arg(0) : CoreOps::invoke(x,U,"GetDC",{0});
    const auto space = CoreOps::scratch(x,path.size()*2+16);
    const auto width = [&](const String& value) {
        x.m.write(space.address+8,value.c_str(),value.size()*2+2);
        CoreOps::invoke(x,G,"GetTextExtentPoint32W",{dc,space.address+8,value.size(),space.address});
        return x.m.read<Dword>(space.address);
    };
    const auto limit = x.arg32(2);
    auto best = path;
    if (!path.empty() && width(path) > limit) {
        // The longest form that fits: widths grow with the length.
        std::size_t low = 0, high = path.size()-1;
        while (low < high) {
            const auto middle = (low+high+1)/2;
            if (width(shell_paths::compact(path,middle)) <= limit) low = middle;
            else high = middle-1;
        }
        // The file name stays whole even where it is too wide.
        const auto name = path.size()-std::min(path.find_last_of(u"\\/"),path.size());
        best = shell_paths::compact(path,name && name < path.size() ? std::max(low,std::min(name+3,path.size()-1)) : low);
    }
    if (!x.arg(0)) CoreOps::invoke(x,U,"ReleaseDC",{0,dc});
    // The result never needs more characters than the original, and an
    // ellipsis is never longer than what it replaces.
    store(x,x.arg(1),best,W,32768);
    return best == path || width(best) <= limit;
}
template<bool W> Va compact_control(Context& x) { // (dialog, control, path)
    const auto control = CoreOps::invoke(x,U,"GetDlgItem",{x.arg(0),x.arg32(1)});
    if (!control || !x.arg(2)) return 0;
    const auto dc = CoreOps::invoke(x,U,"GetDC",{control});
    const auto font = CoreOps::invoke(x,U,"SendMessageW",{control,0x31,0,0}); // WM_GETFONT
    const auto old = font ? CoreOps::invoke(x,G,"SelectObject",{dc,font}) : 0;
    const auto space = CoreOps::scratch(x,max_path*2+16);
    CoreOps::invoke(x,U,"GetClientRect",{control,space.address});
    const auto width = x.m.read<Dword>(space.address+8);
    x.m.write(space.address+16,encoded(text(x,x.arg(2),W).substr(0,max_path-1),true).data(),
              2*std::min<std::size_t>(text(x,x.arg(2),W).size()+1,max_path));
    CoreOps::invoke(x,L,"PathCompactPathW",{dc,space.address+16,width});
    if (old) CoreOps::invoke(x,G,"SelectObject",{dc,old});
    CoreOps::invoke(x,U,"ReleaseDC",{control,dc});
    CoreOps::invoke(x,U,"SetWindowTextW",{control,space.address+16});
    return 0;
}
Dword attributes(Context& x, const String& path) {
    Wide wide(x);
    const auto last = x.c.error();
    const auto result = Dword(kernel(x,"GetFileAttributesW",{wide(path)}));
    x.c.error(last);
    return result;
}
bool file_spec(const String& path) { return path.find_first_of(u"\\:") == path.npos; }
template<bool W> Va find_on_path(Context& x) { // (file, directories**)
    const auto name = text(x,x.arg(0),W);
    if (name.empty() || !file_spec(name)) return 0;
    std::vector<String> places;
    if (x.arg(1))
        for (Va at = x.arg(1); const auto item = x.m.read<Va>(at); at += 8) places.push_back(text(x,item,W));
    const auto space = CoreOps::scratch(x,65536);
    for (const auto folder : {"GetSystemDirectoryW","GetWindowsDirectoryW"})
        if (kernel(x,folder,{space.address,max_path})) places.push_back(x.c.wide(space.address));
    Wide wide(x);
    if (kernel(x,"GetEnvironmentVariableW",{wide(u"PATH"),space.address,32767})) {
        const auto list = x.c.wide(space.address,32768);
        for (std::size_t at = 0; at <= list.size();) {
            const auto end = std::min(list.find(u';',at),list.size());
            if (end > at) places.push_back(list.substr(at,end-at));
            at = end+1;
        }
    }
    for (const auto& place : places) {
        const auto path = shell_paths::combine(place,name);
        if (attributes(x,path) == 0xffffffff) continue;
        return store(x,x.arg(0),path,W);
    }
    return 0;
}
template<bool W> Va find_suffix(Context& x) { // (path, suffixes**, count)
    const auto path = text(x,x.arg(0),W);
    if (!x.arg(0) || !x.arg(1)) return 0;
    for (Dword i = 0; i < x.arg32(2); ++i) {
        const auto item = x.m.read<Va>(x.arg(1)+8*i);
        const auto suffix = text(x,item,W);
        if (!suffix.empty() && suffix.size() <= path.size() &&
            service::same(suffix,View(path).substr(path.size()-suffix.size()))) return item;
    }
    return 0;
}
// GCT_INVALID 0, GCT_LFNCHAR 1, GCT_SHORTCHAR 2, GCT_WILD 4, GCT_SEPARATOR 8.
template<bool W> Va char_type(Context& x) {
    const auto ch = char16_t(W ? x.arg32(0) & 0xffff : x.arg32(0) & 0xff);
    if (ch < 0x20 || ch == u'"' || ch == u'<' || ch == u'>' || ch == u'|') return 0;
    if (ch == u'*' || ch == u'?') return 4;
    if (ch == u'\\' || ch == u'/' || ch == u':') return 8;
    if (ch < 0x7f && View(u" +,;=[].").find(ch) != View::npos) return 1;
    return 3;
}
std::optional<String> registry_text(Context& x, Va key, const String& path, const String& value) {
    Wide wide(x);
    const auto space = CoreOps::scratch(x,8192+8);
    x.m.write<Dword>(space.address,8192);
    if (CoreOps::invoke(x,A,"RegGetValueW",{key,wide(path),wide(value),0x2,0,space.address+8,space.address})) // RRF_RT_REG_SZ
        return std::nullopt;
    return x.c.wide(space.address+8,4097);
}
template<bool W> Va content_type(Context& x) { // (path, type)
    const auto path = text(x,x.arg(0),W);
    const auto extension = path.substr(shell_paths::extension(path));
    if (extension.empty() || !x.arg(1)) return 0;
    const auto type = registry_text(x,0x80000000,extension,u"Content Type");
    return type && service::same(*type,text(x,x.arg(1),W));
}
template<bool W> Va empty_directory(Context& x) {
    const auto path = text(x,x.arg(0),W);
    const auto kind = attributes(x,path);
    if (kind == 0xffffffff || !(kind & 0x10)) return 0;
    Wide wide(x);
    const auto space = CoreOps::scratch(x,600);
    const auto search = kernel(x,"FindFirstFileW",{wide(shell_paths::combine(path,u"*")),space.address});
    if (search == ~Va{}) return 0;
    bool empty = true;
    do {
        const auto name = x.c.wide(space.address+44);
        empty = name == u"." || name == u"..";
    } while (empty && kernel(x,"FindNextFileW",{search,space.address}));
    kernel(x,"FindClose",{search});
    return empty;
}
template<bool W> Va is_file_spec(Context& x) { return x.arg(0) && file_spec(text(x,x.arg(0),W)); }
// Whether a name needs more than the 8.3 form of MS-DOS.
template<bool W> Va is_long_name(Context& x) {
    const auto name = text(x,x.arg(0),W);
    const auto dot = name.find(u'.');
    const auto stem = std::min(dot,name.size());
    return stem > 8 || name.find(u' ') != name.npos ||
           (dot != name.npos && (name.size()-dot > 4 || name.find(u'.',dot+1) != name.npos));
}
template<bool W> Va same_root(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return 0;
    const auto a = text(x,x.arg(0),W), b = text(x,x.arg(1),W);
    const auto root = shell_paths::root_length(a);
    return root && root == shell_paths::root_length(b) && service::same(View(a).substr(0,root),View(b).substr(0,root));
}
// (path, attributes): a folder with FILE_ATTRIBUTE_READONLY or _SYSTEM.
template<bool W> Va system_folder(Context& x) {
    const auto value = x.arg(0) ? attributes(x,text(x,x.arg(0),W)) : x.arg32(1);
    return value != 0xffffffff && (value & 0x10) && (value & 5);
}
template<bool W, bool Make> Va mark_folder(Context& x) {
    const auto path = text(x,x.arg(0),W);
    const auto value = attributes(x,path);
    if (value == 0xffffffff || !(value & 0x10)) return 0;
    Wide wide(x);
    return kernel(x,"SetFileAttributesW",{wide(path),Make ? value | 4u : value & ~5u}) != 0;
}
template<bool W, bool Share> Va unc_server(Context& x) {
    const auto path = text(x,x.arg(0),W);
    if (!path.starts_with(u"\\\\")) return 0;
    const auto separators = std::count(path.begin()+2,path.end(),u'\\');
    return Share ? separators == 1 : separators == 0;
}
template<bool W> Va icon_location(Context& x) { // (location): strips the ",index"
    if (!x.arg(0)) return 0;
    auto path = text(x,x.arg(0),W);
    Dword index = 0;
    // A comma inside quotes belongs to the path.
    const auto quote = path.rfind(u'"');
    if (const auto comma = path.rfind(u','); comma != path.npos && (quote == path.npos || comma > quote)) {
        std::size_t at = comma+1;
        while (at < path.size() && path[at] == u' ') ++at;
        const bool negative = at < path.size() && path[at] == u'-';
        for (at += negative; at < path.size() && path[at] >= u'0' && path[at] <= u'9'; ++at) index = index*10+(path[at]-u'0');
        if (negative) index = 0u-index;
        path.resize(comma);
    }
    if (path.size() > 1 && path.front() == u'"' && path.back() == u'"') path = path.substr(1,path.size()-2);
    const auto first = path.find_first_not_of(u' ');
    path = first == path.npos ? String{} : path.substr(first,path.find_last_not_of(u' ')-first+1);
    store(x,x.arg(0),path,W,32768);
    return index;
}

// ---- Text ----
template<bool W, bool In, bool Fold> Va span(Context& x) { // the length of the first part of (text, set)
    const auto value = text(x,x.arg(0),W), set = text(x,x.arg(1),W);
    std::size_t at = 0;
    while (at < value.size() && In == std::any_of(set.begin(),set.end(),[&](char16_t c) {
        return Fold ? Text::change_case(c,true) == Text::change_case(value[at],true) : c == value[at];
    })) ++at;
    return units(value.substr(0,at),W);
}
// Comparisons by character code, ignoring ASCII case with `Fold`.
template<bool W, bool Fold, bool Limited> Va compare(Context& x) {
    const Va limit = Limited ? x.arg32(2) : ~Va{};
    const auto next = [&](unsigned index, Va i) -> int {
        int c = W ? int(x.m.read<std::uint16_t>(x.arg(index)+2*i)) : int(x.m.read<std::uint8_t>(x.arg(index)+i));
        if (Fold && c >= 'A' && c <= 'Z') c += 32;
        return c;
    };
    for (Va i = 0; i < limit; ++i) {
        const int a = next(0,i), b = next(1,i);
        if (a != b) return Dword(a-b);
        if (!a) break;
    }
    return 0;
}
template<bool W> Va append(Context& x) { // StrNCat(text, more, count): at most count-1 characters
    const auto old = text(x,x.arg(0),W);
    auto more = W ? x.c.wide(x.arg(1),1u << 20) : String{};
    const auto count = x.arg32(2);
    if (!count) return x.arg(0);
    if (W) {
        more.resize(std::min<std::size_t>(more.size(),count-1));
        x.m.write(x.arg(0)+2*old.size(),more.c_str(),2*more.size()+2);
    } else {
        auto bytes = x.c.narrow(x.arg(1),1u << 20);
        bytes.resize(std::min<std::size_t>(bytes.size(),count-1));
        x.m.write(x.arg(0)+x.c.narrow(x.arg(0),1u << 20).size(),bytes.c_str(),bytes.size()+1);
    }
    return x.arg(0);
}
// Copies with a count of characters; the count written, or zero when it was cut.
template<bool From, bool To> Va convert(Context& x) { // (source, destination, capacity)
    if (!x.arg(1) || !x.arg32(2)) return 0;
    const auto value = text(x,x.arg(0),From);
    return truncate(x,x.arg(1),value,To,x.arg32(2)) ? units(value,To)+1 : 0;
}
template<bool W> Va duplicate(Context& x) { // SHStrDup(text, copy**)
    if (!x.arg(1)) return e_invalidarg;
    x.m.write<Va>(x.arg(1),0);
    if (!x.arg(0)) return e_invalidarg;
    const auto bytes = encoded(text(x,x.arg(0),W),true);
    const auto block = CoreOps::invoke(x,O,"CoTaskMemAlloc",{bytes.size()});
    if (!block) return e_outofmemory;
    x.m.write(block,bytes.data(),bytes.size());
    x.m.write(x.arg(1),block);
    return 0;
}
template<bool W> Va strip_mnemonic(Context& x) {
    auto value = text(x,x.arg(0),W);
    char16_t found = 0;
    for (std::size_t at = 0; (at = value.find(u'&',at)) != value.npos;) {
        value.erase(at,1);
        if (at < value.size() && value[at] == u'&') { ++at; continue; } // "&&" shows one
        if (!found && at < value.size()) found = value[at];
    }
    store(x,x.arg(0),value,W,1u << 20);
    return found;
}
template<bool W> Va is_space(Context& x) {
    const auto ch = char16_t(W ? x.arg32(0) & 0xffff : x.arg32(0) & 0xff);
    return ch == u' ' || (ch >= 9 && ch <= 13) || (W && (ch == 0xa0 || ch == 0x3000 || (ch >= 0x2000 && ch <= 0x200b)));
}

// ---- URLs ----
template<bool W> Va compare_urls(Context& x) { // (a, b, ignore a trailing slash)
    auto a = text(x,x.arg(0),W), b = text(x,x.arg(1),W);
    if (x.arg32(2))
        for (auto* url : {&a,&b}) if (url->ends_with(u'/')) url->pop_back();
    return a == b ? 0 : a < b ? 0xffffffffu : 1;
}
template<bool W> Va url_location(Context& x) { // the "#fragment"
    const auto url = text(x,x.arg(0),W);
    // A '#' in a local file name is no fragment unless it follows ".htm".
    const auto at = url.find(u'#');
    if (at == url.npos) return 0;
    const auto start = units(url.substr(0,at),W);
    return x.arg(0)+start*(W ? 2 : 1);
}
bool scheme(const String& url, std::initializer_list<View> list) {
    return std::any_of(list.begin(),list.end(),[&](View item) {
        return url.size() > item.size() && url[item.size()] == u':' && service::same(View(url).substr(0,item.size()),item);
    });
}
template<bool W> Va opaque_url(Context& x) { return scheme(text(x,x.arg(0),W),{u"mailto",u"javascript",u"vbscript",u"about",u"shell"}); }
template<bool W> Va no_history(Context& x) { return scheme(text(x,x.arg(0),W),{u"mailto",u"javascript",u"vbscript",u"telnet",u"about"}); }

// ---- Registry ----
template<bool W> Va copy_key(Context& x) { // (source, sub key, destination, reserved)
    Wide wide(x);
    return Dword(CoreOps::invoke(x,A,"RegCopyTreeW",{x.arg(0),wide.argument(x.arg(1),W),x.arg(2)}));
}
template<bool W> Va registry_path(Context& x) { // SHRegGetPath(key, sub key, value, path, flags)
    if (!x.arg(3)) return 87;
    Wide wide(x);
    const auto space = CoreOps::scratch(x,max_path*2+16);
    x.m.write<Dword>(space.address,max_path*2);
    // SHGetValue expands REG_EXPAND_SZ.
    const auto error = Dword(CoreOps::invoke(x,L,"SHGetValueW",{x.arg(0),wide.argument(x.arg(1),W),wide.argument(x.arg(2),W),0,
                                                                space.address+8,space.address}));
    if (error) return error;
    return store(x,x.arg(3),x.c.wide(space.address+8,max_path),W) ? 0 : 234;
}
// PathUnExpandEnvStrings(path, buffer, characters): the variable with the
// longest value that the path starts with.
template<bool W> Va unexpand(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return 0;
    const auto path = text(x,x.arg(0),W);
    const auto space = CoreOps::scratch(x,2*max_path+64);
    String best, variable;
    const auto error = kernel(x,"GetLastError",{});
    for (const char16_t* const name : {u"ALLUSERSPROFILE",u"APPDATA",u"ProgramFiles",u"SystemRoot",u"SystemDrive",u"USERPROFILE"}) {
        x.m.write(space.address,name,2*(String(name).size()+1));
        const auto count = Dword(kernel(x,"GetEnvironmentVariableW",{space.address,space.address+64,max_path}));
        if (!count || count >= max_path) continue;
        const auto value = x.c.wide(space.address+64,max_path);
        if (value.size() > best.size() && path.size() >= value.size() && service::same(path.substr(0,value.size()),value))
            best = value, variable = name;
    }
    kernel(x,"SetLastError",{error});
    if (best.empty()) return 0;
    return store(x,x.arg(1),u"%"+variable+u"%"+path.substr(best.size()),W,x.arg32(2));
}
template<bool W> Va set_registry_path(Context& x) { // SHRegSetPath(key, sub key, value, path, flags)
    if (!x.arg(3)) return 87;
    Wide wide(x);
    const auto path = text(x,x.arg(3),W);
    const auto space = CoreOps::scratch(x,max_path*2);
    const bool short_form = CoreOps::invoke(x,L,"PathUnExpandEnvStringsW",{wide(path),space.address,max_path});
    const auto value = short_form ? x.c.wide(space.address,max_path) : path;
    return Dword(CoreOps::invoke(x,L,"SHSetValueW",{x.arg(0),wide.argument(x.arg(1),W),wide.argument(x.arg(2),W),
                                                    short_form ? 2u : 1u,wide(value),value.size()*2+2}));
}
Va registry_int(Context& x) { // SHRegGetIntW(key, value, default)
    const auto space = CoreOps::scratch(x,96);
    x.m.write<Dword>(space.address,80);
    if (CoreOps::invoke(x,L,"SHQueryValueExW",{x.arg(0),x.arg(1),0,space.address+4,space.address+8,space.address})) return x.arg32(2);
    const auto type = x.m.read<Dword>(space.address+4);
    if (type == 4) return x.m.read<Dword>(space.address+8);
    if (type != 1) return x.arg32(2);
    return CoreOps::invoke(x,L,"StrToIntW",{space.address+8});
}

// A "user specific" key: the same path below HKEY_CURRENT_USER and
// HKEY_LOCAL_MACHINE. Reading prefers the user's.
struct UserKey { Va user{}, machine{}; String path; Dword access{}; };
struct UserKeys {
    std::map<Va,UserKey> open;
    Va next = 0x5b000000;
};
constexpr const char* user_keys = "shlwapi.user_keys";
std::optional<UserKey> user_key(Context& x, Va handle) {
    return CoreOps::with_state<UserKeys>(x,user_keys,[&](UserKeys& s) -> std::optional<UserKey> {
        const auto found = s.open.find(handle);
        return found == s.open.end() ? std::nullopt : std::optional(found->second);
    });
}
Va add_key(Context& x, UserKey key) {
    return CoreOps::with_state<UserKeys>(x,user_keys,[&](UserKeys& s) {
        s.next += 16;
        s.open.emplace(s.next,std::move(key));
        return s.next;
    });
}
Dword open_key(Context& x, Va root, const String& path, Dword access, Va& result, bool create = false) {
    Wide wide(x);
    const auto space = CoreOps::scratch(x,16);
    x.m.write<Va>(space.address,0);
    const auto error = Dword(create
        ? CoreOps::invoke(x,A,"RegCreateKeyExW",{root,wide(path),0,0,0,access,0,space.address,0})
        : CoreOps::invoke(x,A,"RegOpenKeyExW",{root,wide(path),0,access,space.address}));
    result = error ? 0 : x.m.read<Va>(space.address);
    return error;
}
void close_key(Context& x, Va key) { if (key) CoreOps::invoke(x,A,"RegCloseKey",{key}); }
// (path, access, relative to, key*, ignore the user's key or SHREGSET_*)
template<bool W, bool Create> Va open_user_key(Context& x) {
    if (!x.arg(3) || !x.arg(0)) return 87;
    x.m.write<Va>(x.arg(3),0);
    UserKey key{0,0,text(x,x.arg(0),W),x.arg32(1)};
    if (x.arg(2)) {
        const auto base = user_key(x,x.arg(2));
        if (!base) return 6;
        key.path = base->path+u'\\'+key.path;
    }
    Dword error;
    if (Create) {
        const auto flags = x.arg32(4);
        const bool user = flags & 3, machine = flags & 12;
        error = user ? open_key(x,current_user,key.path,key.access,key.user,true) : 0;
        if (!error && machine) error = open_key(x,local_machine,key.path,key.access,key.machine,true);
    } else {
        if (!x.arg32(4)) open_key(x,current_user,key.path,key.access,key.user);
        error = open_key(x,local_machine,key.path,key.access,key.machine);
        if (key.user) error = 0;
    }
    if (error) {
        close_key(x,key.user);
        close_key(x,key.machine);
        return error;
    }
    x.m.write(x.arg(3),add_key(x,std::move(key)));
    return 0;
}
Va close_user_key(Context& x) {
    const auto key = user_key(x,x.arg(0));
    if (!key) return 87;
    CoreOps::with_state<UserKeys>(x,user_keys,[&](UserKeys& s) { return s.open.erase(x.arg(0)); });
    close_key(x,key->user);
    close_key(x,key->machine);
    return 0;
}
// The keys that SHREGDEL_* or SHREGENUM_* flags select: 0 is "the user's
// key, or else the machine's", 1 the user's, 0x10 the machine's, 0x11 both.
std::vector<Va> selected(const UserKey& key, Dword flags) {
    std::vector<Va> keys;
    if (!flags) keys = {key.user ? key.user : key.machine};
    if (flags & 1) keys.push_back(key.user);
    if (flags & 0x10) keys.push_back(key.machine);
    std::erase(keys,0);
    return keys;
}
template<bool W> Va query_user_value(Context& x) { // (key, value, type*, data, bytes*, ignore user, default, default bytes)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    const auto capacity = x.arg(4) ? x.m.read<Dword>(x.arg(4)) : 0;
    Dword error = 2;
    for (const auto part : {x.arg32(5) ? Va{} : key->user,key->machine}) {
        if (!part) continue;
        if (x.arg(4)) x.m.write(x.arg(4),capacity);
        error = Dword(CoreOps::invoke(x,L,W ? "SHQueryValueExW" : "SHQueryValueExA",{part,x.arg(1),0,x.arg(2),x.arg(3),x.arg(4)}));
        if (!error || error == 234) return error;
    }
    if (!x.arg(6) || !x.arg(3) || !x.arg(4)) return error;
    if (x.arg32(7) > capacity) return 234;
    service::Bytes data(x.arg32(7));
    x.m.read(x.arg(6),data.data(),data.size());
    x.m.write(x.arg(3),data.data(),data.size());
    x.m.write(x.arg(4),Dword(data.size()));
    return 0;
}
// SHREGSET_HKCU 1 and _HKLM 4 write only a missing value, _FORCE_HKCU 2 and
// _FORCE_HKLM 8 always.
Dword write_user_value(Context& x, const UserKey& key, bool wide, Va value, Dword type, Va data, Dword bytes, Dword flags) {
    const auto suffix = std::string(1,wide ? 'W' : 'A');
    for (const auto [root,missing,force] : {std::array<Va,3>{current_user,1,2},{local_machine,4,8}}) {
        if (!(flags & (missing | force))) continue;
        Va target{};
        if (const auto error = open_key(x,root,key.path,0x20003,target,true)) return error;
        Dword error = 0;
        if ((flags & force) || CoreOps::invoke(x,A,"RegQueryValueEx"+suffix,{target,value,0,0,0,0}))
            error = Dword(CoreOps::invoke(x,A,"RegSetValueEx"+suffix,{target,value,0,type,data,bytes}));
        close_key(x,target);
        if (error) return error;
    }
    return 0;
}
template<bool W> Va write_value(Context& x) { // (key, value, type, data, bytes, flags)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    return write_user_value(x,*key,W,x.arg(1),x.arg32(2),x.arg(3),x.arg32(4),x.arg32(5));
}
template<bool W> Va set_value(Context& x) { // (sub key, value, type, data, bytes, flags)
    if (!x.arg(0)) return 87;
    return write_user_value(x,{0,0,text(x,x.arg(0),W),0},W,x.arg(1),x.arg32(2),x.arg(3),x.arg32(4),x.arg32(5));
}
template<bool W, bool Value> Va delete_user(Context& x) { // (key, name, SHREGDEL_*)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    Wide wide(x);
    const auto name = wide.argument(x.arg(1),W);
    const auto one = [&](Va part) {
        return Dword(Value ? CoreOps::invoke(x,A,"RegDeleteValueW",{part,name}) : CoreOps::invoke(x,L,"SHDeleteEmptyKeyW",{part,name}));
    };
    Dword error = 2;
    if (!x.arg32(2)) { // SHREGDEL_DEFAULT: the first that has it
        for (const auto part : {key->user,key->machine}) if (part && !(error = one(part))) break;
        return error;
    }
    for (const auto part : selected(*key,x.arg32(2))) if (const auto result = one(part); error) error = result;
    return error;
}
template<bool W> Va enum_user_key(Context& x) { // (key, index, name, characters*, SHREGENUM_*)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    const auto keys = selected(*key,x.arg32(4));
    if (keys.empty()) return 259;
    return Dword(CoreOps::invoke(x,A,W ? "RegEnumKeyExW" : "RegEnumKeyExA",{keys[0],x.arg32(1),x.arg(2),x.arg(3),0,0,0,0}));
}
template<bool W> Va enum_user_value(Context& x) { // (key, index, name, characters*, type*, data, bytes*, SHREGENUM_*)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    const auto keys = selected(*key,x.arg32(7));
    if (keys.empty()) return 259;
    return Dword(CoreOps::invoke(x,A,W ? "RegEnumValueW" : "RegEnumValueA",
                                 {keys[0],x.arg32(1),x.arg(2),x.arg(3),0,x.arg(4),x.arg(5),x.arg(6)}));
}
template<bool W> Va user_key_info(Context& x) { // (key, sub keys*, longest*, values*, longest name*, SHREGENUM_*)
    const auto key = user_key(x,x.arg(0));
    if (!key) return 6;
    const auto keys = selected(*key,x.arg32(5));
    if (keys.empty()) return 2;
    return Dword(CoreOps::invoke(x,L,W ? "SHQueryInfoKeyW" : "SHQueryInfoKeyA",{keys[0],x.arg(1),x.arg(2),x.arg(3),x.arg(4)}));
}
Va duplicate_key(Context& x) {
    Va result{};
    open_key(x,x.arg(0),u"",0x02000000,result); // MAXIMUM_ALLOWED
    return result;
}
template<bool W> Va registry_stream(Context& x) { // (key, sub key, value, STGM_*)
    // Reading works on a copy of the value. A stream for writing would have
    // to store its value on release, which the memory stream cannot do.
    if (x.arg32(3) & 0x1003) return 0;
    Wide wide(x);
    const auto sub = wide.argument(x.arg(1),W), value = wide.argument(x.arg(2),W);
    const auto count = CoreOps::scratch(x,8);
    x.m.write<Va>(count.address,0);
    if (CoreOps::invoke(x,A,"RegGetValueW",{x.arg(0),sub,value,0xffff,0,0,count.address}))
        return x.name.find("Stream2") != x.name.npos ? 0 : CoreOps::invoke(x,L,"SHCreateMemStream",{0,0});
    const auto data = CoreOps::scratch(x,x.m.read<Dword>(count.address)+16);
    if (CoreOps::invoke(x,A,"RegGetValueW",{x.arg(0),sub,value,0xffff,0,data.address,count.address})) return 0;
    return CoreOps::invoke(x,L,"SHCreateMemStream",{data.address,x.m.read<Dword>(count.address)});
}

// ---- Threads ----
struct ThreadRefs { std::map<Va,Va> refs; }; // by TEB
Va create_thread(Context& x) { // (routine, data, CTF_*, callback); returns whether, or the handle through arg 4
    constexpr Dword insist = 1, thread_ref = 2, com = 8, release_library = 0x10, ref_counted = 0x20;
    const auto flags = x.arg32(2);
    const bool with_handle = x.name.ends_with("Handle");
    if (with_handle && x.arg(4)) x.m.write<Va>(x.arg(4),0);
    Va reference{};
    if (flags & (thread_ref | ref_counted)) {
        reference = CoreOps::with_state<ThreadRefs>(x,"shlwapi.refs",[&](ThreadRefs& s) {
            const auto found = s.refs.find(x.t.cpu.gs_base);
            return found == s.refs.end() ? Va{} : found->second;
        });
        if (reference) method(x,reference,1);
    }
    const auto module = CoreOps::scratch(x,8);
    x.m.write<Va>(module.address,0);
    if (flags & release_library) kernel(x,"GetModuleHandleExW",{4,x.arg(0),module.address});
    const auto ready = x.arg(3) ? kernel(x,"CreateEventW",{0,1,0,0}) : 0;
    const auto block = kernel(x,"LocalAlloc",{0x40,64});
    x.m.write(block,std::array<Va,7>{x.arg(0),x.arg(1),x.arg(3),ready,flags & (com | 0x80),reference,x.m.read<Va>(module.address)});
    const auto thread = kernel(x,"CreateThread",{0,0,CoreOps::service_address(x,P,"thread"),block,0,0});
    if (!thread) {
        const auto error = x.c.error();
        if (ready) kernel(x,"CloseHandle",{ready});
        if (reference) release(x,reference);
        kernel(x,"LocalFree",{block});
        x.c.error(error);
        if (!(flags & insist)) return 0;
        x.c.callback(x.arg(0),std::array<Va,1>{x.arg(1)}); // CTF_INSIST: run it here
        return 1;
    }
    if (ready) {
        // The creator waits until the second routine, which runs first, is done.
        kernel(x,"WaitForSingleObject",{ready,0xffffffff});
        kernel(x,"CloseHandle",{ready});
    }
    if (with_handle && x.arg(4)) x.m.write(x.arg(4),thread);
    else kernel(x,"CloseHandle",{thread});
    return 1;
}
Va run_thread(Context& x) {
    const auto start = x.m.read<std::array<Va,7>>(x.arg(0));
    const bool com = start[4] && !(Dword(CoreOps::invoke(x,O,"CoInitializeEx",{0,start[4] & 0x80 ? 0u : 2u})) >> 31);
    if (start[2]) {
        x.c.callback(start[2],std::array<Va,1>{start[1]});
        if (!x.t.exited) kernel(x,"SetEvent",{start[3]});
    }
    if (x.t.exited) return 0;
    kernel(x,"LocalFree",{x.arg(0)});
    const auto code = x.c.callback(start[0],std::array<Va,1>{start[1]});
    if (x.t.exited) return code;
    if (start[5]) release(x,start[5]);
    if (com) CoreOps::invoke(x,O,"CoUninitialize",{});
    if (start[6]) kernel(x,"FreeLibraryAndExitThread",{start[6],code});
    return code;
}
Va get_thread_ref(Context& x) {
    const auto reference = CoreOps::with_state<ThreadRefs>(x,"shlwapi.refs",[&](ThreadRefs& s) {
        const auto found = s.refs.find(x.t.cpu.gs_base);
        return found == s.refs.end() ? Va{} : found->second;
    });
    x.m.write(x.arg(0),reference);
    if (!reference) return e_nointerface;
    method(x,reference,1);
    return 0;
}
Va set_thread_ref(Context& x) {
    return CoreOps::with_state<ThreadRefs>(x,"shlwapi.refs",[&](ThreadRefs& s) {
        if (x.arg(0)) s.refs[x.t.cpu.gs_base] = x.arg(0);
        else s.refs.erase(x.t.cpu.gs_base);
        return Va{};
    });
}
// SHCreateThreadRef's object: a vtable and the caller's counter.
Va create_thread_ref(Context& x) { // (counter*, object**)
    if (!x.arg(0) || !x.arg(1)) return e_invalidarg;
    const auto object = CoreOps::invoke(x,O,"CoTaskMemAlloc",{48});
    if (!object) return e_outofmemory;
    x.m.write(object,std::array<Va,5>{object+16,x.arg(0),CoreOps::service_address(x,P,"query"),
                                      CoreOps::service_address(x,P,"add"),CoreOps::service_address(x,P,"release")});
    x.m.write<Dword>(x.arg(0),1);
    x.m.write(x.arg(1),object);
    return 0;
}
Dword count_thread_ref(Context& x, int change) {
    Dword count = 0;
    x.m.atomic_update(x.m.read<Va>(x.arg(0)+8),4,[&](std::uint64_t old) { return std::uint64_t{count = Dword(old)+Dword(change)}; });
    return count;
}
Va change_thread_ref(Context& x) {
    const auto count = count_thread_ref(x,x.name == "add" ? 1 : -1);
    if (!count) CoreOps::invoke(x,O,"CoTaskMemFree",{x.arg(0)});
    return count;
}
Va query_thread_ref(Context& x) {
    const auto id = x.m.read<Guid>(x.arg(1));
    if (id.a || id.b || id.c || id.d != com_tail) return x.m.write<Va>(x.arg(2),0), e_nointerface;
    count_thread_ref(x,1);
    x.m.write(x.arg(2),x.arg(0));
    return 0;
}

// ---- Blocks that a process names for others by a handle ----
constexpr Dword shared_magic = 0x44524853; // "SHRD"
Va allocate_shared(Context& x) { // (data, bytes, process)
    if (x.arg32(2) != Dword(kernel(x,"GetCurrentProcessId",{}))) return x.fail(50);
    const auto block = kernel(x,"LocalAlloc",{0x40,Va{x.arg32(1)}+16});
    if (!block) return x.fail(8);
    x.m.write(block,std::array<Dword,2>{shared_magic,x.arg32(1)});
    if (x.arg(0)) {
        service::Bytes data(x.arg32(1));
        x.m.read(x.arg(0),data.data(),data.size());
        x.m.write(block+16,data.data(),data.size());
    }
    return block;
}
Va shared_block(Context& x, Va handle, Dword process) {
    if (process != Dword(kernel(x,"GetCurrentProcessId",{}))) return x.fail(50);
    try { if (handle && x.m.read<Dword>(handle) == shared_magic) return handle; }
    catch (const MemoryFault&) {}
    return x.fail(6);
}
Va lock_shared(Context& x) {
    const auto block = shared_block(x,x.arg(0),x.arg32(1));
    return block ? block+16 : 0;
}
Va free_shared(Context& x) {
    if (!x.arg(0)) return 1;
    const auto block = shared_block(x,x.arg(0),x.arg32(1));
    if (!block) return 0;
    x.m.write<Dword>(block,0);
    return !kernel(x,"LocalFree",{block});
}

// ---- Dates, messages and the system ----
template<bool W> Va format_date(Context& x) { // (FILETIME, FDTF_*, buffer, characters)
    constexpr Dword short_time = 1, short_date = 2, long_date = 8, long_time = 0x10, left = 0x100, right = 0x200;
    if (!x.arg(2) || !x.arg32(3)) return 0;
    const auto flags = x.arg(1) ? x.m.read<Dword>(x.arg(1)) : short_time | short_date;
    const auto space = CoreOps::scratch(x,2048);
    const auto last = x.c.error();
    if (!kernel(x,"FileTimeToLocalFileTime",{x.arg(0),space.address}) ||
        !kernel(x,"FileTimeToSystemTime",{space.address,space.address+16})) return 0;
    String result;
    if (flags & (short_date | long_date)) {
        const Dword kind = (flags & long_date ? 2 : 1) | (flags & left ? 0x10 : 0) | (flags & right && !(flags & left) ? 0x20 : 0);
        if (kernel(x,"GetDateFormatW",{0x400,kind,space.address+16,0,space.address+32,512})) result = x.c.wide(space.address+32);
    }
    if (flags & (short_time | long_time)) {
        if (!result.empty()) result += flags & long_date ? u", " : u" ";
        if (kernel(x,"GetTimeFormatW",{0x400,flags & long_time ? 0u : 2u,space.address+16,0,space.address+32,512}))
            result += x.c.wide(space.address+32);
    }
    x.c.error(last);
    truncate(x,x.arg(2),result,W,x.arg32(3));
    return std::min<Va>(units(result,W)+1,x.arg32(3));
}
template<bool W> Va languages(Context& x) { // (buffer, characters*)
    if (!x.arg(0) || !x.arg(1)) return e_fail;
    const auto capacity = x.m.read<Dword>(x.arg(1));
    if (!capacity) return e_fail;
    auto value = registry_text(x,current_user,u"Software\\Microsoft\\Internet Explorer\\International",u"AcceptLanguage");
    if (!value) {
        const auto space = CoreOps::scratch(x,200);
        kernel(x,"GetUserDefaultLocaleName",{space.address,85});
        value = x.c.wide(space.address,85);
    }
    if (!store(x,x.arg(0),*value,W,capacity)) {
        x.m.write<Dword>(x.arg(1),0);
        return 0x8007007a; // ERROR_INSUFFICIENT_BUFFER
    }
    x.m.write(x.arg(1),Dword(units(*value,W)));
    return 0;
}
Va indirect_string(Context& x) { // ("@file,-id" or plain text, buffer, characters, reserved)
    if (!x.arg(0) || !x.arg(1)) return e_invalidarg;
    auto source = text(x,x.arg(0),true);
    if (!source.starts_with(u'@')) return truncate(x,x.arg(1),source,true,x.arg32(2)) ? 0 : 0x8007007a;
    source.erase(0,1);
    const auto comma = source.rfind(u",-");
    if (comma == source.npos || source.starts_with(u'{')) return e_fail; // no package resources
    Dword id = 0;
    for (auto at = comma+2; at < source.size() && source[at] >= u'0' && source[at] <= u'9'; ++at) id = id*10+(source[at]-u'0');
    Wide wide(x);
    const auto space = CoreOps::scratch(x,8192);
    kernel(x,"ExpandEnvironmentStringsW",{wide(source.substr(0,comma)),space.address,4096});
    const auto module = kernel(x,"LoadLibraryExW",{space.address,0,0x22}); // as a data file and an image resource
    if (!module) return 0x80070000 | x.c.error();
    const auto count = CoreOps::invoke(x,U,"LoadStringW",{module,id,x.arg(1),x.arg32(2)});
    kernel(x,"FreeLibrary",{module});
    return count ? 0 : e_fail;
}
template<bool W> Va message_check(Context& x) { // (window, text, title, type, default, value name)
    const String place = u"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DontShowMeThisDialogAgain";
    const auto answer = registry_text(x,current_user,place,text(x,x.arg(5),W));
    if (answer && service::same(*answer,u"no")) return x.arg32(4);
    return CoreOps::invoke(x,U,W ? "MessageBoxW" : "MessageBoxA",{x.arg(0),x.arg(1),x.arg(2),x.arg32(3)});
}
// (module, window, text, title, type, inserts...). A text or a title may be
// the number of a string resource.
template<bool W> Va message_box(Context& x) {
    Wide wide(x);
    const auto space = CoreOps::scratch(x,8192+8*9);
    const auto resource = [&](Va value) {
        if (value >> 16) return text(x,value,W);
        const auto count = CoreOps::invoke(x,U,"LoadStringW",{x.arg(0),value,space.address,4096});
        return count ? x.c.wide(space.address,4097) : String{};
    };
    const auto format = resource(x.arg(2));
    auto title = resource(x.arg(3));
    const std::array<Va,8> inserts{x.arg(5),x.arg(6),x.arg(7),x.arg(8),x.arg(9),x.arg(10),x.arg(11),x.arg(12)};
    if (title.empty() && x.arg(1) && CoreOps::invoke(x,U,"GetWindowTextW",{x.arg(1),space.address,4096}))
        title = x.c.wide(space.address,4097);
    x.m.write(space.address+8192,inserts);
    // FORMAT_MESSAGE_FROM_STRING | FORMAT_MESSAGE_ARGUMENT_ARRAY
    if (!W) {
        const auto narrow = encoded(format,false);
        const auto source = CoreOps::scratch(x,narrow.size());
        x.m.write(source.address,narrow.data(),narrow.size());
        if (!kernel(x,"FormatMessageA",{0x2400,source.address,0,0,space.address,8192,space.address+8192})) return 0;
        return CoreOps::invoke(x,U,"MessageBoxW",{x.arg(1),wide(text(x,space.address,false)),wide(title),x.arg32(4)});
    }
    if (!kernel(x,"FormatMessageW",{0x2400,wide(format),0,0,space.address,4096,space.address+8192})) return 0;
    return CoreOps::invoke(x,U,"MessageBoxW",{x.arg(1),space.address,wide(title),x.arg32(4)});
}
Va is_os(Context& x) { // the OS_* numbers that hold for a Windows 10 Pro workstation
    switch (x.arg32(0)) {
    case 1: case 3: case 7: case 18: case 20: return 1; // _NT, _NT4ORGREATER, _WIN2000ORGREATER, _XPORGREATER, _PROFESSIONAL
    default: return 0;
    }
}
template<bool W> Va broadcast(Context& x) { // (message, wparam, lparam)
    const auto space = CoreOps::scratch(x,8);
    return CoreOps::invoke(x,U,W ? "SendMessageTimeoutW" : "SendMessageTimeoutA",
                           {0xffff,x.arg32(0),x.arg(1),x.arg(2),2,30000,space.address});
}
Va search_interfaces(Context& x) { // QISearch(object, QITAB*, interface, out**)
    if (!x.arg(3)) return e_pointer;
    x.m.write<Va>(x.arg(3),0);
    const auto id = x.m.read<std::array<std::uint8_t,16>>(x.arg(2));
    const auto unknown = std::array<std::uint8_t,16>{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
    for (Va at = x.arg(1);; at += 16) {
        const auto name = x.m.read<Va>(at);
        if (!name) return e_nointerface;
        // IUnknown is the first interface of the table.
        if (id != unknown && x.m.read<std::array<std::uint8_t,16>>(name) != id) continue;
        const auto object = x.arg(0)+Va(std::int64_t(x.m.read<std::int32_t>(at+8)));
        x.m.write(x.arg(3),object);
        method(x,object,1);
        return 0;
    }
}
template<bool W> Va dangerous(Context& x) { // AssocIsDangerous(".ext")
    constexpr View list[]{u".ade",u".adp",u".app",u".asp",u".bas",u".bat",u".cer",u".chm",u".cmd",u".com",u".cpl",u".crt",
        u".csh",u".exe",u".fxp",u".hlp",u".hta",u".inf",u".ins",u".isp",u".its",u".js",u".jse",u".ksh",u".lnk",u".mad",u".maf",
        u".mag",u".mam",u".maq",u".mar",u".mas",u".mat",u".mau",u".mav",u".maw",u".mda",u".mdb",u".mde",u".mdt",u".mdw",u".mdz",
        u".msc",u".msi",u".msp",u".mst",u".ops",u".pcd",u".pif",u".prf",u".prg",u".pst",u".reg",u".scf",u".scr",u".sct",u".shb",
        u".shs",u".url",u".vb",u".vbe",u".vbs",u".vsmacros",u".vss",u".vst",u".vsw",u".ws",u".wsc",u".wsf",u".wsh"};
    const auto extension = text(x,x.arg(0),W);
    return std::ranges::any_of(list,[&](View item) { return service::same(item,extension); });
}
Va perceived_type(Context& x) { // (".ext", type*, flags*, text**)
    // PERCEIVED_TYPE_* of the names that "PerceivedType" may hold.
    constexpr std::pair<View,int> types[]{{u"folder",-1},{u"text",1},{u"image",2},{u"audio",3},{u"video",4},{u"compressed",5},
        {u"document",6},{u"system",7},{u"application",8},{u"gamemedia",9},{u"contacts",10}};
    constexpr std::pair<View,View> known[]{{u"text",u".txt.ini.log.inf.asp.aspx.c.cpp.cs.css.h.hpp.htm.html.js.py.vbs.wtx.xml.xsl."},
        {u"image",u".bmp.dib.emf.gif.ico.jfif.jpe.jpeg.jpg.png.tif.tiff.wdp.wmf."},{u"audio",u".aac.aif.aiff.flac.m4a.mid.midi.mp3.wav.wma."},
        {u"video",u".avi.m1v.m4v.mkv.mov.mp4.mpe.mpeg.mpg.wmv."},{u"compressed",u".cab.gz.rar.zip.7z."},
        {u"document",u".doc.docx.odt.pdf.rtf.xls.xlsx.ppt.pptx."},{u"system",u".cpl.dll.sys.drv.ocx."},{u"application",u".bat.cmd.com.exe.msi."}};
    auto extension = text(x,x.arg(0),true);
    if (extension.empty() || !x.arg(1) || !x.arg(2)) return e_invalidarg;
    for (auto& c : extension) c = Text::change_case(c,false);
    Dword flags = 2; // PERCEIVEDFLAG_HARDCODED
    String name;
    if (const auto value = registry_text(x,0x80000000,extension,u"PerceivedType")) name = *value, flags = 1; // _SOFTCODED
    else for (const auto& [type,list] : known) if (list.find(extension+u'.') != View::npos) name = type;
    int type = 0;
    for (const auto& [item,number] : types) if (service::same(item,name)) type = number;
    if (name.empty() || !type) flags = 0;
    x.m.write(x.arg(1),type);
    x.m.write(x.arg(2),flags);
    if (x.arg(3)) {
        x.m.write<Va>(x.arg(3),0);
        if (type) { Wide wide(x); CoreOps::invoke(x,L,"SHStrDupW",{wide(name),x.arg(3)}); }
    }
    return type ? 0 : 0x80070002;
}
Va string_to_bstr(Context& x) { // StrRetToBSTR(STRRET*, item, BSTR*)
    const auto space = CoreOps::scratch(x,8);
    if (const auto result = Dword(CoreOps::invoke(x,L,"StrRetToStrW",{x.arg(0),x.arg(1),space.address}))) return result;
    const auto value = x.m.read<Va>(space.address);
    const auto string = CoreOps::invoke(x,"oleaut32.dll","SysAllocString",{value});
    CoreOps::invoke(x,O,"CoTaskMemFree",{value});
    x.m.write(x.arg(2),string);
    return string ? 0 : e_outofmemory;
}
Va menu_position(Context& x) { // GetMenuPosFromID(menu, id)
    const auto count = Dword(CoreOps::invoke(x,U,"GetMenuItemCount",{x.arg(0)}));
    for (Dword i = 0; i < count && count != 0xffffffff; ++i)
        if (Dword(CoreOps::invoke(x,U,"GetMenuItemID",{x.arg(0),i})) == x.arg32(1)) return i;
    return 0xffffffff;
}

} // namespace

#define BOTH(name,...) {L,name "A",__VA_ARGS__<false>}, {L,name "W",__VA_ARGS__<true>}

std::span<const CoreOps::Entry> CoreOps::libraries() {
    static constexpr auto zero = [](Context&) -> Va { return 0; };
    static const Entry entries[]{
        BOTH("PathCompactPath",compact), BOTH("PathSetDlgItemPath",compact_control), BOTH("PathFindOnPath",find_on_path),
        BOTH("PathFindSuffixArray",find_suffix), BOTH("PathGetCharType",char_type), BOTH("PathIsContentType",content_type),
        BOTH("PathIsDirectoryEmpty",empty_directory), BOTH("PathUnExpandEnvStrings",unexpand), BOTH("PathIsFileSpec",is_file_spec),
        BOTH("PathIsLFNFileSpec",is_long_name), BOTH("PathIsSameRoot",same_root), BOTH("PathIsSystemFolder",system_folder),
        {L,"PathMakeSystemFolderA",mark_folder<false,true>}, {L,"PathMakeSystemFolderW",mark_folder<true,true>},
        {L,"PathUnmakeSystemFolderA",mark_folder<false,false>}, {L,"PathUnmakeSystemFolderW",mark_folder<true,false>},
        {L,"PathIsUNCServerA",unc_server<false,false>}, {L,"PathIsUNCServerW",unc_server<true,false>},
        {L,"PathIsUNCServerShareA",unc_server<false,true>}, {L,"PathIsUNCServerShareW",unc_server<true,true>},
        BOTH("PathParseIconLocation",icon_location),
        {L,"PathCreateFromUrlAlloc",[](Context& x) -> Va { // (url, path**, reserved)
            if (!x.arg(0) || !x.arg(1)) return e_invalidarg;
            const auto space = scratch(x,2*2084+8);
            x.m.write<Dword>(space.address,2084);
            if (const auto result = Dword(invoke(x,L,"PathCreateFromUrlW",{x.arg(0),space.address+8,space.address,0}))) return result;
            return Dword(invoke(x,L,"SHStrDupW",{space.address+8,x.arg(1)}));
        }},

        {L,"StrSpnA",span<false,true,false>}, {L,"StrSpnW",span<true,true,false>},
        {L,"StrCSpnA",span<false,false,false>}, {L,"StrCSpnW",span<true,false,false>},
        {L,"StrCSpnIA",span<false,false,true>}, {L,"StrCSpnIW",span<true,false,true>},
        {L,"StrCmpCA",compare<false,false,false>}, {L,"StrCmpCW",compare<true,false,false>},
        {L,"StrCmpICA",compare<false,true,false>}, {L,"StrCmpICW",compare<true,true,false>},
        {L,"StrCmpNCA",compare<false,false,true>}, {L,"StrCmpNCW",compare<true,false,true>},
        {L,"StrCmpNICA",compare<false,true,true>}, {L,"StrCmpNICW",compare<true,true,true>},
        BOTH("StrNCat",append), BOTH("SHStrDup",duplicate), BOTH("SHStripMneumonic",strip_mnemonic), BOTH("IsCharSpace",is_space),
        {L,"SHAnsiToAnsi",convert<false,false>}, {L,"SHAnsiToUnicode",convert<false,true>},
        {L,"SHUnicodeToAnsi",convert<true,false>}, {L,"SHUnicodeToUnicode",convert<true,true>},
        {L,"StrRetToBSTR",string_to_bstr},
        BOTH("UrlCompare",compare_urls), BOTH("UrlGetLocation",url_location), BOTH("UrlIsOpaque",opaque_url),
        BOTH("UrlIsNoHistory",no_history),

        BOTH("SHCopyKey",copy_key), BOTH("SHRegGetPath",registry_path), BOTH("SHRegSetPath",set_registry_path),
        {L,"SHRegGetIntW",registry_int}, {L,"SHRegDuplicateHKey",duplicate_key}, {L,"SHRegCloseUSKey",close_user_key},
        {L,"SHRegOpenUSKeyA",open_user_key<false,false>}, {L,"SHRegOpenUSKeyW",open_user_key<true,false>},
        {L,"SHRegCreateUSKeyA",open_user_key<false,true>}, {L,"SHRegCreateUSKeyW",open_user_key<true,true>},
        BOTH("SHRegQueryUSValue",query_user_value), BOTH("SHRegWriteUSValue",write_value), BOTH("SHRegSetUSValue",set_value),
        {L,"SHRegDeleteUSValueA",delete_user<false,true>}, {L,"SHRegDeleteUSValueW",delete_user<true,true>},
        {L,"SHRegDeleteEmptyUSKeyA",delete_user<false,false>}, {L,"SHRegDeleteEmptyUSKeyW",delete_user<true,false>},
        BOTH("SHRegEnumUSKey",enum_user_key), BOTH("SHRegEnumUSValue",enum_user_value), BOTH("SHRegQueryInfoUSKey",user_key_info),
        BOTH("SHOpenRegStream",registry_stream), BOTH("SHOpenRegStream2",registry_stream),

        {L,"SHCreateThread",create_thread}, {L,"SHCreateThreadWithHandle",create_thread}, {P,"thread",run_thread},
        {L,"SHGetThreadRef",get_thread_ref}, {L,"SHSetThreadRef",set_thread_ref}, {L,"SHCreateThreadRef",create_thread_ref},
        {L,"SHReleaseThreadRef",zero}, // the documentation reserves it
        {P,"query",query_thread_ref}, {P,"add",change_thread_ref}, {P,"release",change_thread_ref},
        {L,"SHAllocShared",allocate_shared}, {L,"SHLockShared",lock_shared}, {L,"SHFreeShared",free_shared},
        {L,"SHUnlockShared",[](Context&) -> Va { return 1; }},

        BOTH("SHFormatDateTime",format_date), BOTH("GetAcceptLanguages",languages), {L,"SHLoadIndirectString",indirect_string},
        BOTH("SHMessageBoxCheck",message_check), BOTH("ShellMessageBox",message_box), BOTH("SHSendMessageBroadcast",broadcast),
        {L,"IsOS",is_os}, {L,"SHIsLowMemoryMachine",zero}, {L,"IsInternetESCEnabled",zero}, {L,"SHSkipJunction",zero},
        BOTH("AssocIsDangerous",dangerous), {L,"AssocGetPerceivedType",perceived_type}, {L,"GetMenuPosFromID",menu_position},
        {L,"SHIsChildOrSelf",[](Context& x) -> Va { // S_OK for the window itself or its child
            return x.arg(0) && (x.arg(0) == x.arg(1) || invoke(x,U,"IsChild",{x.arg(0),x.arg(1)})) ? 0 : 1;
        }},
        {L,"SHCreateShellPalette",[](Context& x) { return invoke(x,G,"CreateHalftonePalette",{x.arg(0)}); }},
        {L,"MLLoadLibraryA",[](Context& x) { return invoke(x,K,"LoadLibraryA",{x.arg(0)}); }},
        {L,"MLLoadLibraryW",[](Context& x) { return invoke(x,K,"LoadLibraryW",{x.arg(0)}); }},

        {L,"QISearch",search_interfaces}, {L,"ConnectToConnectionPoint",connect_point}, {L,"IUnknown_GetWindow",get_window},
        {L,"IUnknown_AtomicRelease",[](Context& x) -> Va { // (object**)
            if (!x.arg(0)) return 0;
            const auto object = x.m.read<Va>(x.arg(0));
            x.m.write<Va>(x.arg(0),0);
            release(x,object);
            return 0;
        }},
        {L,"IUnknown_Set",[](Context& x) -> Va { // (object**, new object)
            const auto old = x.m.read<Va>(x.arg(0));
            if (x.arg(1)) method(x,x.arg(1),1);
            x.m.write(x.arg(0),x.arg(1));
            release(x,old);
            return 0;
        }},
        {L,"IUnknown_SetSite",[](Context& x) -> Va { // (object, site)
            if (!x.arg(0)) return e_fail;
            Va result{};
            const auto object = query(x,x.arg(0),iid_object_with_site,result);
            if (!object) return result;
            result = Dword(method(x,object,3,{x.arg(1)}));
            release(x,object);
            return result;
        }},
        {L,"IUnknown_GetSite",[](Context& x) -> Va { // (object, interface, site**)
            if (x.arg(2)) x.m.write<Va>(x.arg(2),0);
            if (!x.arg(0) || !x.arg(2)) return e_invalidarg;
            Va result{};
            const auto object = query(x,x.arg(0),iid_object_with_site,result);
            if (!object) return result;
            result = Dword(method(x,object,4,{x.arg(1),x.arg(2)}));
            release(x,object);
            return result;
        }},
        {L,"IUnknown_QueryService",[](Context& x) -> Va { // (object, service, interface, out**)
            if (!x.arg(3)) return e_fail;
            x.m.write<Va>(x.arg(3),0);
            if (!x.arg(0)) return e_fail;
            Va result{};
            const auto object = query(x,x.arg(0),iid_service_provider,result);
            if (!object) return result;
            result = Dword(method(x,object,3,{x.arg(1),x.arg(2),x.arg(3)}));
            release(x,object);
            return result;
        }},
        {L,"IStream_WriteStr",[](Context& x) -> Va { // (stream, text): a 16-bit length, then the characters
            const auto value = text(x,x.arg(1),true).substr(0,0xffff);
            service::Bytes data(2+2*value.size());
            const auto count = std::uint16_t(value.size());
            std::memcpy(data.data(),&count,2);
            std::memcpy(data.data()+2,value.data(),2*value.size());
            return stream_write(x,x.arg(0),data);
        }},
        {L,"IStream_ReadStr",[](Context& x) -> Va { // (stream, text**)
            x.m.write<Va>(x.arg(1),0);
            const auto space = scratch(x,8);
            if (const auto result = stream_read(x,x.arg(0),space.address,2)) return result;
            const auto count = x.m.read<std::uint16_t>(space.address);
            const auto block = invoke(x,O,"CoTaskMemAlloc",{Va{count}*2+2});
            if (!block) return e_outofmemory;
            if (const auto result = count ? stream_read(x,x.arg(0),block,Dword{count}*2) : 0) {
                invoke(x,O,"CoTaskMemFree",{block});
                return result;
            }
            x.m.write<std::uint16_t>(block+Va{count}*2,0);
            x.m.write(x.arg(1),block);
            return 0;
        }},
        {L,"IStream_WritePidl",[](Context& x) -> Va { // (stream, ID list): a 32-bit size, then the list
            Dword size = 2;
            for (Va at = x.arg(1); const auto item = x.m.read<std::uint16_t>(at); at += item) size += item;
            service::Bytes data(4+size);
            std::memcpy(data.data(),&size,4);
            x.m.read(x.arg(1),data.data()+4,size);
            return stream_write(x,x.arg(0),data);
        }},
        {L,"IStream_ReadPidl",[](Context& x) -> Va { // (stream, ID list**)
            x.m.write<Va>(x.arg(1),0);
            const auto space = scratch(x,8);
            if (const auto result = stream_read(x,x.arg(0),space.address,4)) return result;
            const auto size = x.m.read<Dword>(space.address);
            if (size < 2 || size > 0x100000) return e_fail;
            const auto block = invoke(x,O,"CoTaskMemAlloc",{size});
            if (!block) return e_outofmemory;
            auto result = stream_read(x,x.arg(0),block,size);
            // The items have to end inside the block.
            for (Va at = 0; !result;) {
                if (at+2 > size) { result = e_fail; break; }
                const auto item = x.m.read<std::uint16_t>(block+at);
                if (!item) break;
                if (item < 2) result = e_fail;
                at += item;
            }
            if (result) invoke(x,O,"CoTaskMemFree",{block});
            else x.m.write(x.arg(1),block);
            return result;
        }},
    };
    return entries;
}
#undef BOTH

} // namespace transmute::win64
