#include "win64/runtime/runtime.hpp"
#include "win64/runtime/shell_icons.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace transmute::win64 {
namespace {
using String = std::u16string;
using View = std::u16string_view;
constexpr std::size_t max_path = 260;
constexpr unsigned invalid_arg = 0x80070057u;

bool drive(View path) {
    return path.size() >= 2 && path[1]==u':' &&
        ((path[0]>=u'A' && path[0]<=u'Z') || (path[0]>=u'a' && path[0]<=u'z'));
}

bool relative(View path) {
    return !drive(path) && !path.starts_with(u'\\');
}

// Lexical Windows paths only. No path supplied by the program is passed to
// Darwin's path library or used to select a host folder.
String canonical(View path) {
    String root;
    unsigned protected_parts = 0;
    if (path.starts_with(u"\\\\")) {
        root = u"\\\\";
        protected_parts = 2;
        path.remove_prefix(2);
    } else {
        if (drive(path)) { root = path.substr(0,2); path.remove_prefix(2); }
        if (path.starts_with(u'\\')) { root += u'\\'; path.remove_prefix(1); }
    }
    std::vector<View> parts;
    while (!path.empty()) {
        auto sep = path.find(u'\\');
        auto part = path.substr(0,sep);
        if (part == u"..") {
            if (parts.size() > protected_parts && parts.back() != u"..") parts.pop_back();
            else if (root.empty()) parts.push_back(part);
        } else if (!part.empty() && part != u".") parts.push_back(part);
        if (sep == path.npos) break;
        path.remove_prefix(sep+1);
    }
    for (auto part : parts) {
        if (!root.empty() && !root.ends_with(u'\\')) root += u'\\';
        root += part;
    }
    if (root.empty() || (root.size()==2 && drive(root))) root += u'\\';
    return root;
}

String combine(String base, View tail) {
    if (base.empty() || drive(tail) || tail.starts_with(u"\\\\")) return canonical(tail);
    if (tail.starts_with(u'\\')) base.resize(drive(base) ? 2 : 0);
    else if (!base.ends_with(u'\\') && !tail.empty()) base += u'\\';
    return canonical(base.append(tail));
}

std::size_t file_name(View path) {
    auto at = path.find_last_of(u"\\/:");
    return at==path.npos || at+1==path.size() ? 0 : at+1;
}

std::size_t extension(View path) {
    auto at = path.find_last_of(u".\\/ ");
    return at==path.npos || path[at]!=u'.' ? path.size() : at;
}

// HLS units in the shell API range from 0 to 240. A COLORREF stores
// red in its least-significant byte, regardless of the host pixel format.
struct Hls { int h,l,s; };
Hls from_rgb(unsigned value) {
    const int r=value&255, g=(value>>8)&255, b=(value>>16)&255;
    const int low=std::min({r,g,b}), high=std::max({r,g,b});
    const int sum=low+high, delta=high-low;
    const int light=(sum*240+255)/510;
    if (!delta) return {160,light,0};
    const int scale=sum<=255 ? sum : 510-sum;
    const int saturation=(delta*240+scale/2)/scale;
    auto part=[&](int c) { return ((high-c)*40+delta/2)/delta; };
    const int hue=high==r ? part(b)-part(g) : high==g ? 80+part(r)-part(b) : 160+part(g)-part(r);
    return {(hue+240)%240,light,saturation};
}

unsigned to_rgb(Hls c) {
    const int l=std::clamp(c.l,0,240), s=std::clamp(c.s,0,240);
    const int upper=l<=120 ? (l*(240+s)+120)/240 : l+s-(l*s+120)/240;
    const int lower=2*l-upper;
    auto channel=[&](int angle) {
        const int h=(angle+240)%240;
        const int value=h<40 ? lower+((upper-lower)*h+20)/40 : h<120 ? upper
            : h<160 ? lower+((upper-lower)*(160-h)+20)/40 : lower;
        return (value*255+120)/240;
    };
    return channel(c.h+80) | (channel(c.h)<<8) | (channel(c.h-80)<<16);
}

String known_folder(unsigned n) {
    switch (n & 0xff) {
    case 0: case 0x10: return u"C:\\Users\\Transmute\\Desktop";
    case 2: return u"C:\\Users\\Transmute\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs";
    case 5: return u"C:\\Users\\Transmute\\Documents";
    case 0x14: return u"C:\\Windows\\Fonts";
    case 0x1a: return u"C:\\Users\\Transmute\\AppData\\Roaming";
    case 0x1c: return u"C:\\Users\\Transmute\\AppData\\Local";
    case 0x23: return u"C:\\ProgramData";
    case 0x24: return u"C:\\Windows";
    case 0x25: return u"C:\\Windows\\System32";
    case 0x26: return u"C:\\Program Files";
    case 0x28: return u"C:\\Users\\Transmute";
    case 0x2a: return u"C:\\Program Files (x86)";
    case 0x2b: return u"C:\\Program Files\\Common Files";
    default: return {};
    }
}

// The application owns this opaque ITEMIDLIST. Serialize a single typed
// item followed by a zero-length terminator, with no host pointers.
struct FolderId {
    std::uint16_t size{8}, tag{0x5354}, version{1}, id{}, terminator{};
};
static_assert(sizeof(FolderId)==10);

bool virtual_folder(unsigned id) {
    return id==0x11 || id==0x12; // Computer or Network
}

std::optional<unsigned> folder_id(Memory& memory, Va list) {
    if (!list || memory.read<std::uint16_t>(list)!=8) return std::nullopt;
    auto item=memory.read<FolderId>(list);
    if (item.size!=8 || item.tag!=0x5354 || item.version!=1 || item.terminator ||
        item.id>255 || (!virtual_folder(item.id) && known_folder(item.id).empty())) return std::nullopt;
    return item.id;
}

unsigned ensure_folder(Files& files,const String& path,unsigned id) {
    if (path.empty()) return invalid_arg;
    if (id&0x4000) return 0; // CSIDL_FLAG_DONT_VERIFY
    try {
        if (id&0x8000) {
            for (auto end=path.find(u'\\',3);;end=path.find(u'\\',end+1)) {
                auto part=path.substr(0,end);
                try { files.make_directory(part); }
                catch (const FileError& e) {
                    if (e.code!=183 || !(files.info(part).attributes&0x10)) throw;
                }
                if (end==path.npos) break;
            }
        } else if (!(files.info(path).attributes&0x10)) return 0x80070003u;
    } catch (const FileError& e) { return 0x80070000u | e.code; }
    return 0;
}
} // namespace

bool Runtime::shell_supports(std::string_view name) {
    constexpr std::string_view api[]{
        "SHGetFileInfoW","SHGetFileInfoA","SHGetStockIconInfo",
        "AssocQueryStringW","AssocQueryStringA",
        "ColorRGBToHLS","ColorHLSToRGB","ColorAdjustLuma",
        "PathRemoveFileSpecW","PathCombineW","PathAppendW","PathIsRelativeW","PathCanonicalizeW",
        "PathFindExtensionW","PathFindFileNameW","PathRemoveExtensionW","PathGetDriveNumberW",
        "PathStripPathW","PathIsNetworkPathW","PathFileExistsW","PathIsDirectoryW",
        "SHGetSpecialFolderLocation","SHGetSpecialFolderPathW","SHGetSpecialFolderPathA",
        "SHGetPathFromIDListW","SHGetPathFromIDListA",
        "SHGetFolderPathW","SHGetFolderPathA","CommandLineToArgvW","GetWindowsDirectoryW",
        "GetSystemWindowsDirectoryW","GetSystemDirectoryW","GetLongPathNameW","GetShortPathNameW",
        "GetWindowsDirectoryA","GetSystemWindowsDirectoryA","GetSystemDirectoryA","GetLongPathNameA","GetShortPathNameA"
    };
    return std::ranges::find(api,name)!=std::end(api);
}

std::optional<Va> Runtime::shell_api(std::string_view name, Call& c) {
    if (!shell_supports(name)) return std::nullopt;
    auto write = [&](Va dst,const String& text) {
        memory_.write(dst,text.c_str(),2*(text.size()+1));
    };
    const auto p=c.arg(0);
    if (name=="SHGetFileInfoW" || name=="SHGetFileInfoA" || name=="SHGetStockIconInfo") {
        const bool stock=name=="SHGetStockIconInfo";
        try {
            if (stock) return shell_icons::stock_info(c,gui_);
            std::optional<unsigned> id;
            if ((c.arg(4)&shell_icons::pidl) && !(c.arg(4)&shell_icons::assume)) id=folder_id(memory_,p);
            auto path=id ? known_folder(*id) : String{};
            if (name.ends_with('W'))
                return shell_icons::file_info<char16_t>(c,gui_,files_,registry_,id,std::move(path));
            return shell_icons::file_info<char>(c,gui_,files_,registry_,id,std::move(path));
        } catch (const FileError& error) { c.error(error.code); return 0; }
        catch (const MemoryFault&) { c.error(998); return stock ? 0x80004003u : 0; }
    }
    if (name=="AssocQueryStringW" || name=="AssocQueryStringA") {
        constexpr unsigned no_association=0x80070483u, short_buffer=0x80004003u;
        const auto flags=static_cast<unsigned>(p), kind=static_cast<unsigned>(c.arg(1));
        const auto output=c.arg(4), length=c.arg(5);
        if (!c.arg(2) || !length || !kind || kind>23) return invalid_arg;
        const bool wide=name.back()=='W', user=!(flags&0x8010);
        const auto input=[&](Va address) { return wide ? c.wide(address) : utf16(c.narrow(address)); };
        try {
            auto key=input(c.arg(2));
            if (key.empty()) return invalid_arg;
            if (flags&0x4000) key.resize(std::min(key.size(),key.find(u':')));
            if (flags&0x2000) key.erase(0,extension(key));
            if (flags&2) key=u"Applications\\"+key.substr(file_name(key));
            auto get=[&](View path, View value=u"") {
                return registry_.class_string(path,value,user).value_or(String{});
            };
            auto progid=key;
            if (key.starts_with(u'.') && !(flags&0x800)) {
                progid=get(key);
                if (progid.empty() && (flags&4)) progid=u"*";
                if (progid.empty() && (flags&8)) progid=u"Folder";
            }
            String text;
            if (kind==14) text=get(key,u"Content Type");
            else if (progid.empty()) return no_association;
            else if (kind==20) text=progid;
            else if (kind==3) text=get(progid);
            else if (kind==15) text=get(progid+u"\\DefaultIcon");
            else if (kind==1 || kind==2) {
                auto verb=c.arg(3) ? input(c.arg(3)) : get(progid+u"\\shell");
                if (verb.empty()) verb=u"open";
                text=get(progid+u"\\shell\\"+verb+u"\\command");
                if (!text.empty() && (kind==2 || (flags&0x40))) {
                    auto argv=split_command_line(text);
                    if (argv.empty() || argv[0].empty()) return no_association;
                    if (flags&0x40) {
                        try { if (files_.info(argv[0]).attributes&0x10) return no_association; }
                        catch (const FileError&) { return no_association; }
                    }
                    if (kind==2) text=std::move(argv.front());
                }
            } else return 0x80004001u; // unsupported association property
            if (text.empty()) return no_association;
            auto emit=[&](const auto& data) -> Va {
                const auto capacity=output ? memory_.read<unsigned>(length) : 0;
                const auto required=static_cast<unsigned>(data.size()+1);
                memory_.write<unsigned>(length,required);
                if (!output) return 1; // S_FALSE, size query
                if (capacity<required) {
                    if (capacity && !(flags&0x20)) {
                        const auto part=data.substr(0,capacity-1);
                        memory_.write(output,part.c_str(),capacity*sizeof(*part.c_str()));
                    }
                    return short_buffer;
                }
                memory_.write(output,data.c_str(),required*sizeof(*data.c_str()));
                return 0;
            };
            return wide ? emit(text) : emit(utf8(text));
        } catch (const FileError& e) { return 0x80070000u|e.code; }
    }
    if (name=="ColorRGBToHLS") {
        auto color=from_rgb(p);
        memory_.write<std::uint16_t>(c.arg(1),color.h);
        memory_.write<std::uint16_t>(c.arg(2),color.l);
        memory_.write<std::uint16_t>(c.arg(3),color.s);
        return 0;
    }
    if (name=="ColorHLSToRGB")
        return to_rgb({int(p&0xffff),int(c.arg(1)&0xffff),int(c.arg(2)&0xffff)});
    if (name=="ColorAdjustLuma") {
        auto color=from_rgb(p);
        const auto n=std::clamp(static_cast<int>(c.arg(1)),-1000,1000);
        color.l=static_cast<int>(c.arg(2)) ? color.l + n*(n>0 ? 240-color.l : color.l)/1000 :
            std::max(n,0)*240/1000;
        return to_rgb(color);
    }
    if (name=="CommandLineToArgvW") {
        if (!p || !c.arg(1)) { c.error(87); return 0; }
        auto args = split_command_line(c.wide(p));
        if (args.empty()) args.push_back(image_name_);
        Va bytes=(args.size()+1)*8;
        for (auto& arg : args) bytes += 2*(arg.size()+1);
        auto array=vm_.allocate(bytes,true);
        if (!array) { c.error(8); return 0; }
        Va next=array+(args.size()+1)*8;
        for (std::size_t i=0;i<args.size();++i) {
            memory_.write(array+i*8,next);
            write(next,args[i]);
            next += 2*(args[i].size()+1);
        }
        memory_.write<unsigned>(c.arg(1),args.size());
        return array;
    }
    if (name=="SHGetSpecialFolderLocation") {
        const auto output=c.arg(2);
        if (!output) return invalid_arg;
        memory_.write<Va>(output,0);
        const auto flags=static_cast<unsigned>(c.arg(1));
        const auto id=static_cast<std::uint16_t>(flags&0xff);
        if (!virtual_folder(id)) {
            if (auto result=ensure_folder(files_,known_folder(id),flags)) return result;
        }
        auto item=vm_.allocate(sizeof(FolderId));
        if (!item) return 0x8007000eu;
        memory_.write(item,FolderId{.id=id});
        memory_.write(output,item);
        return 0;
    }
    if (name.starts_with("SHGetPathFromIDList") || name.starts_with("SHGetSpecialFolderPath") ||
        name.starts_with("SHGetFolderPath")) {
        const bool from_id=name.starts_with("SHGetPathFromIDList");
        const bool hresult=name.starts_with("SHGetFolderPath");
        auto dest=c.arg(hresult ? 4 : 1);
        if (!dest) return hresult ? invalid_arg : 0;
        if (hresult && c.arg(3)>1) return invalid_arg;
        unsigned id;
        if (from_id) {
            auto item=folder_id(memory_,p);
            if (!item || virtual_folder(*item)) return 0;
            id=*item;
        } else {
            id=static_cast<unsigned>(c.arg(hresult ? 1 : 2));
            if (!hresult && c.arg(3)) id|=0x8000;
        }
        const auto path=known_folder(id);
        const auto error=from_id ? 0u : ensure_folder(files_,path,id);
        if (error || path.size()>=max_path) {
            if (name.back()=='W') memory_.write<std::uint16_t>(dest,0);
            else memory_.write<std::uint8_t>(dest,0);
            return hresult ? (error ? error : 0x800700ceu) : 0;
        }
        if (name.back()=='W') write(dest,path);
        else {
            // All current shell-folder paths are ASCII.
            auto bytes=utf8(path);
            memory_.write(dest,bytes.c_str(),bytes.size()+1);
        }
        return !hresult;
    }
    if (name.starts_with("Get")) {
        const bool expand=name.starts_with("GetLongPathName") || name.starts_with("GetShortPathName");
        const bool wide=name.ends_with('W');
        auto text=expand ? (wide ? c.wide(p) : utf16(c.narrow(p))) :
            known_folder(name.starts_with("GetSystemDirectory") ? 0x25 : 0x24);
        if (expand) {
            try { files_.info(text); }
            catch (const FileError& e) { c.error(e.code); return 0; }
        }
        auto bytes=wide ? std::string{} : utf8(text);
        auto count=wide ? text.size() : bytes.size();
        if (static_cast<unsigned>(c.arg(expand ? 2 : 1)) <= count) return count+1;
        auto out=c.arg(expand ? 1 : 0);
        if (!out) { c.error(87); return 0; }
        if (wide) write(out,text);
        else memory_.write(out,bytes.c_str(),count+1);
        return count;
    }
    auto path = p && name!="PathCombineW" && name!="PathCanonicalizeW" ? c.wide(p) : String{};
    if (name=="PathIsRelativeW") return relative(path);
    if (name=="PathIsNetworkPathW") return path.starts_with(u"\\\\");
    if (name=="PathGetDriveNumberW") return drive(path) ? (path[0]|32)-u'a' : 0xffffffffu;
    if (name=="PathFileExistsW" || name=="PathIsDirectoryW") {
        try {
            auto info=files_.info(path);
            return name=="PathFileExistsW" || (info.attributes&0x10);
        } catch (const FileError&) { return 0; }
    }
    if (name=="PathFindFileNameW") return p + 2*file_name(path);
    if (name=="PathFindExtensionW") return p + 2*extension(path);
    if (name=="PathRemoveExtensionW") path.resize(extension(path));
    else if (name=="PathStripPathW") path.erase(0,file_name(path));
    else if (name=="PathRemoveFileSpecW") {
        const auto root=drive(path) ? (path.size()>=3 && path[2]==u'\\' ? 3u : 2u) :
                         path.starts_with(u'\\') ? 1u : 0u;
        auto at=path.find_last_of(u'\\');
        if (path.size()<=root) return 0;
        path.resize(at==path.npos ? root : std::max<std::size_t>(at,root));
    } else if (name=="PathAppendW") {
        auto tail=c.wide(c.arg(1));
        if (!tail.starts_with(u"\\\\")) {
            auto at=tail.find_first_not_of(u'\\');
            tail.erase(0,at);
        }
        path=combine(path,tail);
    } else if (name=="PathCombineW") {
        if (!c.arg(1) && !c.arg(2)) return 0;
        path=combine(c.arg(1) ? c.wide(c.arg(1)) : String{}, c.arg(2) ? c.wide(c.arg(2)) : String{});
    } else if (name=="PathCanonicalizeW") path=canonical(c.wide(c.arg(1)));
    if (!p || path.size()>=max_path) { c.error(206); return 0; }
    write(p,path);
    return name=="PathCombineW" ? p : 1;
}

} // namespace transmute::win64
