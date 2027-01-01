// Smaller kernel32 services from the Microsoft Learn reference: resource
// enumeration, SearchPath, same-process memory access, volume enumeration,
// activation contexts, thread locales, string folding and heap queries.
// Privileged operations (system time, volume labels) fail as they do for
// a standard user; nothing here changes host state outside the prefix.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/locale.hpp"
#include "win64/runtime/process.hpp"
#include "win64/gui/message_acp.hpp"

#include "win64/runtime/core_foundation.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <array>
#include <map>
#include <mutex>
#include <set>
#include <vector>

// The macOS SDK ships only some headers of its ICU library.
extern "C" {
std::int32_t u_charDigitValue(std::int32_t);
std::int8_t u_charType(std::int32_t);
}

namespace transmute::win64 {
namespace {

TM_FUNCTION(libicucore.A, u_charDigitValue);
TM_FUNCTION(libicucore.A, u_charType);

using Name = std::string_view;
using Text = std::u16string;

struct Fail { unsigned code; };

constexpr Name extra_names[]{
    "EnumResourceTypesW","EnumResourceTypesA","EnumResourceTypesExW","EnumResourceTypesExA",
    "EnumResourceNamesW","EnumResourceNamesA","EnumResourceNamesExW","EnumResourceNamesExA",
    "EnumResourceLanguagesW","EnumResourceLanguagesA","EnumResourceLanguagesExW","EnumResourceLanguagesExA",
    "SearchPathW","SearchPathA","SetSearchPathMode","NeedCurrentDirectoryForExePathW",
    "NeedCurrentDirectoryForExePathA","VirtualLock",
    "GetSystemTimeAdjustment","SetSystemTimeAdjustment","SetSystemTime","SetLocalTime",
    "SetThreadLocale","GetThreadLocale","HeapCompact","HeapQueryInformation","HeapSummary",
    "FoldStringW","FoldStringA",
    "FindFirstVolumeW","FindNextVolumeW","FindFirstVolumeA","FindNextVolumeA","FindVolumeClose",
    "GetVolumeNameForVolumeMountPointW","DefineDosDeviceW","SetVolumeMountPointW","DeleteVolumeMountPointW",
    "GetVolumePathNamesForVolumeNameW","SetVolumeLabelW","SetVolumeLabelA",
    "GetProcessIoCounters","GetProcessWorkingSetSize","GetProcessWorkingSetSizeEx",
    "SetProcessWorkingSetSize","SetProcessWorkingSetSizeEx",
    "CreateActCtxW","CreateActCtxA","ActivateActCtx","DeactivateActCtx","ReleaseActCtx","AddRefActCtx",
    "GetCurrentActCtx","ZombifyActCtx","FindActCtxSectionStringW","FindActCtxSectionStringA",
    "FindActCtxSectionGuid","QueryActCtxW","IsBadStringPtrW","IsBadStringPtrA","IsBadReadPtr",
    "IsBadWritePtr","IsBadHugeReadPtr","IsBadHugeWritePtr","IsBadCodePtr",
};

constexpr char16_t volume_name[] = u"\\\\?\\Volume{5452414e-534d-5554-4500-000000000001}\\";
constexpr Va volume_find_handle = 0x7e5a0001;

Text lower(Text text) {
    for (auto& c : text) if (c >= u'A' && c <= u'Z') c += 32;
    return text;
}

// The value of a digit in any script, or of a digit in a circle, in brackets
// or raised, as MAP_FOLDDIGITS reads it; -1 for everything else.
int digit_value(std::int32_t point) {
    if (point < 0x80) return point >= '0' && point <= '9' ? point - '0' : -1;
    if (const auto value = u_charDigitValue(point); value >= 0 && u_charType(point) == 9) return value; // Nd
    struct Range { std::int32_t first; int value, count; };
    static constexpr Range ranges[]{
        {0xb2,2,2}, {0xb9,1,1}, {0xc78,0,4}, {0xc7c,1,3}, {0x1369,1,9}, {0x19da,1,1}, {0x2070,0,1}, {0x2074,4,6},
        {0x2080,0,10}, {0x2460,1,9}, {0x2474,1,9}, {0x2488,1,9}, {0x24ea,0,1}, {0x24f5,1,9}, {0x24ff,0,1},
        {0x2776,1,9}, {0x2780,1,9}, {0x278a,1,9}, {0x3007,0,1}, {0x3021,1,9}, {0xa8e0,0,10},
        {0x10107,1,9}, {0x10320,1,1}, {0x10321,5,1}, {0x10a40,1,4}, {0x10e60,1,9}, {0x11052,1,9},
        {0x1f100,0,1}, {0x1f101,0,10},
    };
    for (const auto& range : ranges)
        if (point >= range.first && point < range.first + range.count) return range.value + (point - range.first);
    return -1;
}

Text fold_digits(const Text& text) {
    Text result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::int32_t point = text[i];
        const bool pair = (point & 0xfc00) == 0xd800 && i + 1 < text.size() && (text[i+1] & 0xfc00) == 0xdc00;
        if (pair) point = 0x10000 + ((point & 0x3ff) << 10) + (text[i+1] & 0x3ff);
        const auto value = digit_value(point);
        result += value < 0 ? text[i] : char16_t(u'0' + value);
        if (pair && value < 0) result += text[i+1];
        i += pair;
    }
    return result;
}

// The letters that MAP_EXPAND_LIGATURES makes of one.
Text expand_ligatures(const Text& text) {
    static constexpr struct { char16_t ligature; std::u16string_view letters; } all[]{
        {0xc6,u"AE"}, {0xde,u"TH"}, {0xdf,u"ss"}, {0xe6,u"ae"}, {0xfe,u"th"}, {0x132,u"IJ"}, {0x133,u"ij"},
        {0x152,u"OE"}, {0x153,u"oe"}, {0x1c4,u"D\u017d"}, {0x1c5,u"D\u017e"}, {0x1c6,u"d\u017e"}, {0x1c7,u"LJ"},
        {0x1c8,u"Lj"}, {0x1c9,u"lj"}, {0x1ca,u"NJ"}, {0x1cb,u"Nj"}, {0x1cc,u"nj"}, {0x1e2,u"\u0100\u0112"},
        {0x1e3,u"\u0101\u0113"}, {0x1f1,u"DZ"}, {0x1f2,u"Dz"}, {0x1f3,u"dz"}, {0x1fc,u"\u00c1\u00c9"},
        {0x1fd,u"\u00e1\u00e9"}, {0x5f0,u"\u05d5\u05d5"}, {0x5f1,u"\u05d5\u05d9"}, {0x5f2,u"\u05d9\u05d9"},
        {0xfb00,u"ff"}, {0xfb01,u"fi"}, {0xfb02,u"fl"}, {0xfb03,u"ffi"}, {0xfb04,u"ffl"}, {0xfb05,u"\u017ft"}, {0xfb06,u"st"},
    };
    Text result;
    for (const auto ch : text) {
        const auto found = std::ranges::find(all,ch,[](const auto& entry) { return entry.ligature; });
        if (found == std::end(all)) result += ch;
        else result += found->letters;
    }
    return result;
}

Text normalize(const Text& text, CFStringNormalizationForm form) {
    CFMutableStringRef s = CFStringCreateMutable(nullptr,0);
    CFStringAppendCharacters(s,reinterpret_cast<const UniChar*>(text.data()),static_cast<CFIndex>(text.size()));
    CFStringNormalize(s,form);
    Text out(static_cast<std::size_t>(CFStringGetLength(s)),0);
    CFStringGetCharacters(s,CFRangeMake(0,CFStringGetLength(s)),reinterpret_cast<UniChar*>(out.data()));
    CFRelease(s);
    return out;
}

// VS_VERSIONINFO node: wLength, wValueLength, wType, key, padding, value,
// padding, children ([MS] "VS_VERSIONINFO structure" and its children).
std::vector<std::uint8_t> version_block(std::u16string_view key, const std::vector<std::uint8_t>& value,
                                        bool text, const std::vector<std::vector<std::uint8_t>>& children) {
    std::vector<std::uint8_t> out(6);
    auto align = [&] { while (out.size() % 4) out.push_back(0); };
    for (auto ch : key) { out.push_back(static_cast<std::uint8_t>(ch)); out.push_back(static_cast<std::uint8_t>(ch >> 8)); }
    out.push_back(0); out.push_back(0);
    align();
    out.insert(out.end(),value.begin(),value.end());
    for (const auto& child : children) { align(); out.insert(out.end(),child.begin(),child.end()); }
    const auto length = static_cast<std::uint16_t>(out.size());
    const auto value_length = static_cast<std::uint16_t>(text ? value.size()/2 : value.size());
    out[0] = static_cast<std::uint8_t>(length); out[1] = static_cast<std::uint8_t>(length >> 8);
    out[2] = static_cast<std::uint8_t>(value_length); out[3] = static_cast<std::uint8_t>(value_length >> 8);
    out[4] = text ? 1 : 0; out[5] = 0;
    return out;
}

std::vector<std::uint8_t> wide_bytes(std::u16string_view text) {
    std::vector<std::uint8_t> out;
    for (auto ch : text) { out.push_back(static_cast<std::uint8_t>(ch)); out.push_back(static_cast<std::uint8_t>(ch >> 8)); }
    out.push_back(0); out.push_back(0);
    return out;
}

} // namespace

// Built-in system modules have no image. Give each a resource section with
// a version resource so FindResource/GetFileVersionInfo callers can check
// the version of the implementation they talk to. The strings identify the
// clean-room runtime; they do not reproduce any vendor's resource text.
void Runtime::native_resources(Va base, std::string_view name) {
    constexpr std::uint32_t rva = 0x1000, span = 0x3000;
    const bool comctl = name == "comctl32.dll";
    const std::uint32_t major = comctl ? 6 : 10, minor = comctl ? 10 : 0, build = 19041, patch = 1;
    std::u16string version = utf16(std::to_string(major) + "." + std::to_string(minor) + "." +
                                   std::to_string(build) + "." + std::to_string(patch));
    std::vector<std::uint8_t> fixed;
    auto put = [&](std::uint32_t v) { for (unsigned b = 0; b < 4; ++b) fixed.push_back(static_cast<std::uint8_t>(v >> (8*b))); };
    for (auto v : {0xfeef04bdu,0x00010000u,(major << 16) | minor,(build << 16) | patch,(major << 16) | minor,
                   (build << 16) | patch,0x3fu,0u,0x40004u,2u,0u,0u,0u}) put(v);
    const auto file = utf16(std::string(name));
    std::vector<std::vector<std::uint8_t>> strings;
    for (auto [key, value] : std::initializer_list<std::pair<std::u16string_view,std::u16string>>{
             {u"CompanyName",u"Transmute"},{u"FileDescription",file + u" (Transmute runtime)"},
             {u"FileVersion",version},{u"InternalName",file},{u"OriginalFilename",file},
             {u"ProductName",u"Transmute Win64 runtime"},{u"ProductVersion",version}})
        strings.push_back(version_block(key,wide_bytes(value),true,{}));
    const auto table = version_block(u"040904B0",{},true,strings);
    const auto string_info = version_block(u"StringFileInfo",{},true,{table});
    const auto translation = version_block(u"Translation",{0x09,0x04,0xb0,0x04},false,{});
    const auto var_info = version_block(u"VarFileInfo",{},true,{translation});
    const auto info = version_block(u"VS_VERSION_INFO",fixed,false,{string_info,var_info});
    // Root (RT_VERSION) -> name 1 -> language 0x409 -> data entry -> data.
    std::vector<std::uint8_t> tree(88,0);
    auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(tree.data()+at,&v,4); };
    auto directory = [&](std::size_t at, std::uint32_t id, std::uint32_t target) {
        tree[at+14] = 1; // one ID entry
        put32(at+16,id);
        put32(at+20,target);
    };
    directory(0,16,0x80000000u | 24);
    directory(24,1,0x80000000u | 48);
    directory(48,0x409,72);
    put32(72,rva+88);
    put32(76,static_cast<std::uint32_t>(info.size()));
    tree.insert(tree.end(),info.begin(),info.end());
    if (tree.size() > span-rva) return;
    memory_.map(base,span,Read | Write);
    memory_.write(base+rva,tree.data(),tree.size());
    memory_.protect(base,span,Read);
    resources_.set_image(base,PeDirectory{rva,static_cast<std::uint32_t>(tree.size())});
}

bool Runtime::kernel_extra_export(std::string_view library, std::string_view name) {
    return (library == "kernel32.dll" || library == "kernelbase.dll") &&
           std::ranges::find(extra_names,name) != std::end(extra_names);
}

std::optional<Va> Runtime::kernel_extra_api(std::string_view name, Call& c, GuestThread& t) {
    // Runtime has already classified the slot in kernel_extra_export().
    // The direct volume-name query in kernel_core also uses a known name.
    static std::mutex extra_mutex;
    static unsigned search_mode = 0; // BASE_SEARCH_PATH_* flags
    auto& m = c.memory;
    const bool wide = !name.ends_with('A');
    auto text = [&](Va address) -> Text {
        if (!address) return {};
        return wide ? c.wide(address) : acp::decode(c.narrow(address));
    };
    // Writes a terminated string if it fits; returns the length without the
    // terminator, or the needed size including it, as SearchPath does.
    auto store = [&](Va buffer, unsigned capacity, const Text& value) -> Va {
        if (wide) {
            if (capacity <= value.size() || !buffer) return value.size()+1;
            m.write(buffer,value.c_str(),2*(value.size()+1));
            return value.size();
        }
        const auto bytes = acp::encode(value);
        if (capacity <= bytes.size() || !buffer) return bytes.size()+1;
        m.write(buffer,bytes.c_str(),bytes.size()+1);
        return bytes.size();
    };
    auto exists = [&](const Text& path) -> std::optional<FileInfo> {
        try { return files_.info(path); } catch (const FileError&) { return std::nullopt; }
    };
    auto self = [&](Va handle) {
        if (handle == ~Va{}) return true;
        const std::array<Va,1> args{handle};
        Call proxy(memory_,args);
        return process_.dispatch("GetProcessId",proxy).value_or(0) == ProcessApi::current_id();
    };

    try {
        // IsBadStringPtr(string, max units) and IsBadReadPtr(address, bytes)
        // report whether the range can be read; a string ends at its terminator.
        if (name.starts_with("IsBad")) {
            const auto address = c.arg(0), count = name == "IsBadCodePtr" ? 1 : c.arg(1);
            if (!count) return 0;
            if (!address) return 1;
            try {
                if (name == "IsBadWritePtr" || name == "IsBadHugeWritePtr") {
                    // Probe each page once without changing the guest bytes.
                    for (Va at = address; at - address < count;) {
                        const Va page_end = (at | 4095) + 1;
                        m.check_write(at,std::min<Va>(page_end-at,count-(at-address)));
                        at = page_end;
                    }
                } else if (name == "IsBadReadPtr" || name == "IsBadHugeReadPtr" || name == "IsBadCodePtr") {
                    std::array<std::uint8_t,4096> buffer;
                    for (Va done = 0; done < count;) {
                        const auto n = std::min<Va>(buffer.size(),count-done);
                        m.read(address+done,buffer.data(),n);
                        done += n;
                    }
                } else {
                    GuestReader reader(m);
                    if (wide) reader.length<char16_t>(address,count);
                    else reader.length<char>(address,count);
                }
            } catch (const MemoryFault&) {
                return 1;
            }
            return 0;
        }
        if (name.starts_with("EnumResource")) {
            const bool types = name.starts_with("EnumResourceTypes");
            const bool languages = name.starts_with("EnumResourceLanguages");
            const unsigned depth = types ? 0 : languages ? 2 : 1;
            const auto module = c.arg(0);
            const Va type = depth ? c.arg(1) : 0;
            const Va resource = depth == 2 ? c.arg(2) : 0;
            const auto proc = c.arg(depth+1);
            const auto param = c.arg(depth+2);
            if (!proc) throw Fail{998};
            std::vector<ResourceApi::Listed> keys;
            if (auto error = resources_.list(c,module,type,resource,depth,wide,keys)) throw Fail{error};
            if (keys.empty()) throw Fail{1812};
            // Named keys are passed as strings that live for the callback.
            std::size_t bytes = 16;
            for (const auto& key : keys)
                if (auto s = std::get_if<Text>(&key)) bytes += 2*(s->size()+1)*(wide ? 1 : 2)+8;
            auto strings = scratch(bytes);
            Va at = strings.address;
            std::vector<Va> values;
            for (const auto& key : keys) {
                if (auto id = std::get_if<std::uint32_t>(&key)) { values.push_back(*id); continue; }
                const auto& s = std::get<Text>(key);
                values.push_back(at);
                if (wide) { m.write(at,s.c_str(),2*(s.size()+1)); at += 2*(s.size()+1); }
                else { const auto b = acp::encode(s); m.write(at,b.c_str(),b.size()+1); at += b.size()+1; }
                at = (at+7) & ~Va{7};
            }
            for (const auto value : values) {
                std::vector<Va> args{module};
                if (depth >= 1) args.push_back(type);
                if (depth == 2) args.push_back(resource);
                args.push_back(value);
                args.push_back(param);
                if (!static_cast<std::uint32_t>(c.callback(proc,args))) throw Fail{15106}; // USER_STOP
            }
            return 1;
        }
        if (name.starts_with("SearchPath")) {
            const auto file = text(c.arg(1));
            if (file.empty()) throw Fail{87};
            auto extension = text(c.arg(2));
            auto candidate = file;
            const auto slash = file.find_last_of(u"\\/");
            const auto last = slash == Text::npos ? file : file.substr(slash+1);
            if (!extension.empty() && last.find(u'.') == Text::npos) candidate += extension;
            std::vector<Text> dirs;
            const bool qualified = file.find_first_of(u"\\/:") != Text::npos;
            if (qualified) dirs.emplace_back();
            else if (c.arg(0)) {
                const auto path = text(c.arg(0));
                for (std::size_t s = 0;;) {
                    const auto semi = path.find(u';',s);
                    auto dir = path.substr(s,semi == Text::npos ? Text::npos : semi-s);
                    if (!dir.empty()) dirs.push_back(dir);
                    if (semi == Text::npos) break;
                    s = semi+1;
                }
            } else {
                unsigned mode;
                { std::lock_guard lock(extra_mutex); mode = search_mode; }
                Text app;
                {
                    std::lock_guard lock(modules_mutex_);
                    if (auto it = modules_.find(image_base_); it != modules_.end()) app = it->second.path;
                }
                if (auto s = app.find_last_of(u'\\'); s != Text::npos) app.resize(s);
                const bool safe = mode & 1;
                dirs.push_back(app);
                if (!safe) dirs.push_back(files_.current_directory());
                for (auto d : {u"C:\\Windows\\System32",u"C:\\Windows\\System",u"C:\\Windows"}) dirs.emplace_back(d);
                if (safe) dirs.push_back(files_.current_directory());
                if (auto path = env_.get(u"PATH")) {
                    for (std::size_t s = 0;;) {
                        const auto semi = path->find(u';',s);
                        auto dir = path->substr(s,semi == Text::npos ? Text::npos : semi-s);
                        if (!dir.empty()) dirs.push_back(dir);
                        if (semi == Text::npos) break;
                        s = semi+1;
                    }
                }
            }
            for (const auto& dir : dirs) {
                Text full = dir.empty() ? candidate :
                    dir + (dir.ends_with(u'\\') || dir.ends_with(u'/') ? u"" : u"\\") + candidate;
                const auto info = exists(full);
                if (!info || (info->attributes & 0x10)) continue;
                full = files_.full_path(full);
                const auto result = store(c.arg(4),static_cast<unsigned>(c.arg(3)),full);
                if (c.arg(5) && result < static_cast<unsigned>(c.arg(3))) {
                    const auto part = full.find_last_of(u'\\')+1;
                    const auto offset = wide ? 2*part : acp::encode(full.substr(0,part)).size();
                    m.write<Va>(c.arg(5),c.arg(4)+offset);
                }
                return result;
            }
            throw Fail{2};
        }
        if (name == "SetSearchPathMode") {
            const auto flags = static_cast<unsigned>(c.arg(0));
            // ENABLE (1) and DISABLE (0x10000) are exclusive; PERMANENT is 0x8000.
            if ((flags & 1) && (flags & 0x10000)) throw Fail{87};
            if (flags & ~0x18001u) throw Fail{87};
            std::lock_guard lock(extra_mutex);
            if (search_mode & 0x8000) throw Fail{5};
            search_mode = (flags & 1) | (flags & 0x8000);
            return 1;
        }
        if (name.starts_with("NeedCurrentDirectoryForExePath")) {
            const auto exe = text(c.arg(0));
            if (exe.find(u'\\') != Text::npos) return 1;
            return !env_.get(u"NoDefaultCurrentDirectoryInExePath");
        }
        if (name == "VirtualLock") {
            // Guest pages are never paged out by the runtime; locking only
            // requires that the whole range is committed.
            const auto begin = c.arg(0) & ~Va{0xfff};
            const auto end = c.arg(0)+c.arg(1);
            if (!c.arg(1)) throw Fail{87};
            try { for (Va p = begin; p < end; p += 0x1000) (void)m.read<std::uint8_t>(p); }
            catch (const MemoryFault&) { throw Fail{487}; }
            return 1;
        }
        if (name == "GetSystemTimeAdjustment") {
            // 15.625 ms ticks in 100 ns units; adjustment disabled.
            if (!c.arg(0) || !c.arg(1) || !c.arg(2)) throw Fail{998};
            m.write<std::uint32_t>(c.arg(0),156250);
            m.write<std::uint32_t>(c.arg(1),156250);
            m.write<std::uint32_t>(c.arg(2),1);
            return 1;
        }
        if (name == "SetSystemTimeAdjustment" || name == "SetSystemTime" || name == "SetLocalTime")
            throw Fail{1314}; // ERROR_PRIVILEGE_NOT_HELD for a standard user
        if (name == "SetThreadLocale" || name == "GetThreadLocale") {
            static std::map<Va,unsigned> thread_locales; // TEB -> LCID
            const auto teb = t.cpu.gs_base;
            if (name == "GetThreadLocale") {
                std::lock_guard lock(extra_mutex);
                if (auto it = thread_locales.find(teb); it != thread_locales.end()) return it->second;
                return std::nullopt;
            }
            const std::array<Va,2> args{c.arg(0),2}; // LCID_SUPPORTED
            Call proxy(memory_,args);
            if (!Locale::dispatch("IsValidLocale",proxy).value_or(0)) throw Fail{87};
            std::lock_guard lock(extra_mutex);
            thread_locales[teb] = static_cast<unsigned>(c.arg(0));
            return 1;
        }
        auto valid_heap = [&](Va heap) {
            const std::array<Va,3> args{heap,0,0};
            Call proxy(memory_,args);
            if (!heap || !vm_.dispatch("HeapValidate",proxy).value_or(0)) throw Fail{6};
        };
        if (name == "HeapCompact") {
            valid_heap(c.arg(0));
            return 0x10000; // largest free committed block after coalescing
        }
        if (name == "HeapQueryInformation") {
            const auto cls = static_cast<unsigned>(c.arg(1));
            if (cls != 0) throw Fail{87}; // only HeapCompatibilityInformation
            valid_heap(c.arg(0));
            if (c.arg(4)) m.write<Va>(c.arg(4),4);
            if (c.arg(3) < 4) throw Fail{122};
            m.write<std::uint32_t>(c.arg(2),2); // low-fragmentation heap
            return 1;
        }
        if (name == "HeapSummary") {
            valid_heap(c.arg(0));
            // HEAP_SUMMARY { cb; allocated; committed; reserved; largest reserve }
            if (!c.arg(2) || m.read<std::uint32_t>(c.arg(2)) != 40) throw Fail{87};
            Va allocated = 0, regions = 0, largest = 0;
            if (const auto items = vm_.heap_items(c.arg(0)))
                for (const auto& item : *items) {
                    if (item.kind == VirtualMemory::HeapItem::Busy) allocated += item.size;
                    if (item.kind == VirtualMemory::HeapItem::Region) regions += item.size;
                    if (item.kind == VirtualMemory::HeapItem::Free) largest = std::max(largest,item.size);
                }
            m.write(c.arg(2)+8,std::array<Va,4>{allocated,std::max(allocated,regions),std::max(allocated,regions),largest});
            return 1;
        }
        if (name.starts_with("FoldString")) {
            const auto flags = static_cast<unsigned>(c.arg(0));
            constexpr unsigned czone = 0x10, precomposed = 0x20, composite = 0x40, digits = 0x80,
                               ligatures = 0x2000;
            if (!flags || (flags & ~(czone|precomposed|composite|digits|ligatures)) ||
                ((flags & precomposed) && (flags & (composite|ligatures))) ||
                ((flags & composite) && (flags & ligatures))) throw Fail{1004}; // ERROR_INVALID_FLAGS
            const auto length = static_cast<int>(c.arg(2));
            if (!length || length < -1 || !c.arg(1) || c.arg(1) == c.arg(3) || static_cast<int>(c.arg(4)) < 0) throw Fail{87};
            Text source;
            if (wide) source = length < 0 ? c.wide(c.arg(1)) + u'\0' : [&] {
                Text s(static_cast<std::size_t>(length),0);
                if (length) m.read(c.arg(1),s.data(),2*s.size());
                return s;
            }();
            else {
                std::string s = length < 0 ? c.narrow(c.arg(1)) + '\0' : std::string(static_cast<std::size_t>(length),0);
                if (length > 0) m.read(c.arg(1),s.data(),s.size());
                source = acp::decode(s);
            }
            Text out;
            if (flags & digits) source = fold_digits(source);
            for (auto ch : source) {
                if (flags & czone) {
                    if (ch >= 0xff01 && ch <= 0xff5e) ch = static_cast<char16_t>(ch-0xff01+0x21);
                    else if (ch == 0x3000) ch = u' ';
                }
                out += ch;
            }
            if (flags & precomposed) out = normalize(out,kCFStringNormalizationFormC);
            if (flags & composite) out = normalize(out,kCFStringNormalizationFormD);
            if (flags & ligatures) out = expand_ligatures(out);
            const auto capacity = static_cast<std::size_t>(static_cast<int>(c.arg(4)));
            if (wide) {
                if (!capacity) return out.size();
                if (capacity < out.size()) throw Fail{122};
                m.write(c.arg(3),out.data(),2*out.size());
                return out.size();
            }
            const auto bytes = acp::encode(out);
            if (!capacity) return bytes.size();
            if (capacity < bytes.size()) throw Fail{122};
            m.write(c.arg(3),bytes.data(),bytes.size());
            return bytes.size();
        }
        static std::set<Va> open_volume_finds;
        if (name == "FindFirstVolumeW" || name == "FindFirstVolumeA") {
            if (static_cast<unsigned>(c.arg(1)) < std::size(volume_name)) throw Fail{206}; // FILENAME_EXCED_RANGE
            if (name.back() == 'W') m.write(c.arg(0),volume_name,sizeof(volume_name));
            else {
                // The volume GUID path is ASCII.
                std::array<char,std::size(volume_name)> narrow{};
                std::ranges::transform(volume_name,narrow.begin(),[](char16_t ch) { return char(ch); });
                m.write(c.arg(0),narrow);
            }
            std::lock_guard lock(extra_mutex);
            Va handle = volume_find_handle;
            while (open_volume_finds.contains(handle)) handle += 4;
            open_volume_finds.insert(handle);
            return handle;
        }
        if (name.starts_with("FindNextVolume") || name == "FindVolumeClose") {
            std::lock_guard lock(extra_mutex);
            if (!open_volume_finds.contains(c.arg(0))) throw Fail{6};
            if (name != "FindVolumeClose") throw Fail{18}; // ERROR_NO_MORE_FILES
            open_volume_finds.erase(c.arg(0));
            return 1;
        }
        if (name == "GetVolumeNameForVolumeMountPointW") {
            auto point = lower(text(c.arg(0)));
            if (point != u"c:\\" && point != lower(volume_name)) throw Fail{point.ends_with(u'\\') ? 4390u : 87u};
            if (static_cast<unsigned>(c.arg(2)) < std::size(volume_name)) throw Fail{206};
            m.write(c.arg(1),volume_name,sizeof(volume_name));
            return 1;
        }
        if (name == "GetVolumePathNamesForVolumeNameW") {
            if (lower(text(c.arg(0))) != lower(volume_name)) throw Fail{lower(text(c.arg(0))).starts_with(u"\\\\?\\volume{") ? 2u : 123u};
            constexpr char16_t paths[] = u"C:\\\0";
            const unsigned needed = std::size(paths);
            if (c.arg(3)) m.write<std::uint32_t>(c.arg(3),needed);
            if (static_cast<unsigned>(c.arg(2)) < needed) throw Fail{234}; // ERROR_MORE_DATA
            m.write(c.arg(1),paths,sizeof(paths));
            return 1;
        }
        if (name.starts_with("SetVolumeLabel")) throw Fail{5};
        // The guest sees one fixed volume. DOS device links and volume mount
        // points belong to the host, so creating or removing one is denied
        // as it is for a standard user without the required privilege.
        if (name == "DefineDosDeviceW") {
            if (!c.arg(1)) throw Fail{87};
            throw Fail{5};
        }
        if (name == "SetVolumeMountPointW" || name == "DeleteVolumeMountPointW") {
            if (!c.arg(0)) throw Fail{87};
            throw Fail{5};
        }
        if (name == "GetProcessIoCounters") {
            if (!self(c.arg(0))) throw Fail{5};
            m.write(c.arg(1),std::array<Va,6>{0,0,0,0,0,0});
            return 1;
        }
        if (name.starts_with("GetProcessWorkingSetSize")) {
            if (!self(c.arg(0))) throw Fail{5};
            m.write<Va>(c.arg(1),204800);    // default minimum working set
            m.write<Va>(c.arg(2),1413120);   // default maximum working set
            if (name.ends_with("Ex")) m.write<std::uint32_t>(c.arg(3),0);
            return 1;
        }
        if (name.starts_with("SetProcessWorkingSetSize")) {
            if (!self(c.arg(0))) throw Fail{5};
            const auto low = c.arg(1), high = c.arg(2);
            if (low != ~Va{} && (low > high)) throw Fail{87};
            return 1;
        }
        struct ActivationContext { unsigned references = 1; };
        static std::map<Va,ActivationContext> contexts;
        static Va next_context = 0x7e5b0000;
        static std::map<Va,std::vector<Va>> activation_stacks; // TEB -> active contexts
        static Va next_cookie = 1;
        if (name.starts_with("CreateActCtx")) {
            // ACTCTX: cbSize, dwFlags, lpSource. Only one assembly version of
            // each system component exists here, so a context is a token.
            const auto actctx = c.arg(0);
            if (!actctx) throw Fail{87};
            const auto size = m.read<std::uint32_t>(actctx);
            if (size < 32) throw Fail{87};
            const auto flags = m.read<std::uint32_t>(actctx+4);
            const auto source = text(m.read<Va>(actctx+8));
            if (!(flags & 0x80) && !(flags & 0x8)) { // not HMODULE_VALID, not RESOURCE_NAME_VALID
                if (source.empty() || !exists(source)) throw Fail{source.empty() ? 87u : 2u};
            }
            std::lock_guard lock(extra_mutex);
            const auto handle = next_context += 4;
            contexts.emplace(handle,ActivationContext{});
            return handle;
        }
        if (name == "AddRefActCtx" || name == "ReleaseActCtx" || name == "ZombifyActCtx") {
            std::lock_guard lock(extra_mutex);
            auto it = contexts.find(c.arg(0));
            if (it == contexts.end()) return name == "ZombifyActCtx" ? (c.error(87),0) : 0;
            if (name == "AddRefActCtx") ++it->second.references;
            else if (name == "ReleaseActCtx" && !--it->second.references) contexts.erase(it);
            return name == "ZombifyActCtx" ? 1 : 0;
        }
        if (name == "ActivateActCtx") {
            if (!c.arg(1)) throw Fail{87};
            std::lock_guard lock(extra_mutex);
            if (c.arg(0) && !contexts.contains(c.arg(0))) throw Fail{6};
            auto& stack = activation_stacks[t.cpu.gs_base];
            stack.push_back(c.arg(0));
            m.write<Va>(c.arg(1),(next_cookie++ << 16) | stack.size());
            return 1;
        }
        if (name == "DeactivateActCtx") {
            std::lock_guard lock(extra_mutex);
            auto& stack = activation_stacks[t.cpu.gs_base];
            const auto depth = c.arg(1) & 0xffff;
            if (!depth || depth > stack.size()) throw Fail{0x1b76}; // ERROR_SXS_INVALID_DEACTIVATION
            stack.resize(depth-1);
            return 1;
        }
        if (name.starts_with("FindActCtxSection")) {
            // (flags, extension GUID, section, key, ACTCTX_SECTION_KEYED_DATA*).
            // Contexts carry no assembly manifests, so no section has keys:
            // the DLL redirection, window class and COM sections of every
            // context, including the process default, are empty.
            const auto flags = static_cast<std::uint32_t>(c.arg(0));
            const auto data = c.arg(4);
            if (flags & ~0x1u || c.arg(1) || !c.arg(3) || !data) throw Fail{87};
            if (m.read<std::uint32_t>(data) < 64) throw Fail{87}; // cbSize through ulAssemblyRosterIndex
            throw Fail{14007}; // ERROR_SXS_KEY_NOT_FOUND
        }
        if (name == "QueryActCtxW") {
            // (flags, context, instance, info class, buffer, size, written).
            const auto flags = static_cast<std::uint32_t>(c.arg(0));
            const auto info = static_cast<std::uint32_t>(c.arg(3));
            const auto buffer = c.arg(4), size = c.arg(5), written = c.arg(6);
            constexpr std::uint32_t active = 0x4, by_module = 0x8, by_address = 0x10, no_addref = 0x80000000;
            if (flags & ~(active|by_module|by_address|no_addref) ||
                std::popcount(flags & (active|by_module|by_address)) > 1) throw Fail{87};
            if (!buffer && size) throw Fail{87};
            Va context = c.arg(1);
            if (flags & active) {
                std::lock_guard lock(extra_mutex);
                const auto& stack = activation_stacks[t.cpu.gs_base];
                context = stack.empty() ? 0 : stack.back();
            } else if (flags & (by_module|by_address)) context = 0;
            else if (context) {
                std::lock_guard lock(extra_mutex);
                if (!contexts.contains(context)) throw Fail{6};
            }
            if (info == 1) { // ActivationContextBasicInformation: hActCtx, dwFlags
                if (written) m.write<Va>(written,16);
                if (size < 16) throw Fail{122};
                m.write<Va>(buffer,context);
                m.write<Va>(buffer+8,0);
                if (context && !(flags & no_addref)) {
                    std::lock_guard lock(extra_mutex);
                    if (auto it = contexts.find(context); it != contexts.end()) ++it->second.references;
                }
                return 1;
            }
            if (info == 2) { // ActivationContextDetailedInformation without paths or assemblies
                if (written) m.write<Va>(written,64);
                if (size < 64) throw Fail{122};
                std::array<std::uint8_t,64> zero{};
                m.write(buffer,zero.data(),zero.size());
                m.write<std::uint32_t>(buffer+4,1); // ulFormatVersion
                return 1;
            }
            throw Fail{87};
        }
        if (name == "GetCurrentActCtx") {
            if (!c.arg(0)) throw Fail{87};
            std::lock_guard lock(extra_mutex);
            const auto& stack = activation_stacks[t.cpu.gs_base];
            const Va current = stack.empty() ? 0 : stack.back();
            if (current) if (auto it = contexts.find(current); it != contexts.end()) ++it->second.references;
            m.write<Va>(c.arg(0),current);
            return 1;
        }
    } catch (Fail f) {
        c.error(f.code);
        if (name.starts_with("FindFirstVolume")) return ~Va{};
        return 0;
    } catch (const MemoryFault&) {
        c.error(998);
        return 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
