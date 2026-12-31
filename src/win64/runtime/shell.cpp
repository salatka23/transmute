#include "win64/runtime/runtime.hpp"
#include "win64/runtime/shell/folders.hpp"
#include "win64/runtime/shell/paths.hpp"
#include "win64/runtime/shell/pidl.hpp"
#include "win64/runtime/shell_icons.hpp"
#include "win64/runtime/shell_strings.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace transmute::win64 {
namespace {
using String = std::u16string;
using View = std::u16string_view;
constexpr std::size_t max_path = 260;
constexpr unsigned invalid_arg = 0x80070057u;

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

// The application owns this opaque ITEMIDLIST. Serialize a single typed
// item followed by a zero-length terminator, with no host pointers.
bool virtual_folder(unsigned id) {
    // Internet, Control Panel, Printers, Recycle Bin, Computer and Network
    return id==0x01 || id==0x03 || id==0x04 || id==0x0a || id==0x11 || id==0x12;
}

struct FolderId {
    std::uint16_t size{8}, tag{shell_pidl::tag(shell_pidl::folder_type)}, version{1}, id{}, terminator{};
};
static_assert(sizeof(FolderId)==10);

// Namespace folders are a 20-byte GUID item: cb, a class byte, a sort byte
// and the folder's public CLSID (Microsoft Learn, "Shell namespace CLSIDs").
#pragma pack(push,1)
struct GuidItem {
    std::uint16_t size{20};
    std::uint8_t type{shell_pidl::guid_type}, order{0x50};
    shell_folders::Guid clsid{};
    std::uint16_t terminator{};
};
#pragma pack(pop)
static_assert(sizeof(GuidItem)==22);

struct NamespaceFolder { unsigned csidl; std::uint8_t type; shell_folders::Location id; };
constexpr NamespaceFolder namespace_folders[]{
    {0x01,shell_pidl::guid_type,{"871C5380-42A0-1069-A2EA-08002B30309D",0x01,nullptr}}, // Internet
    {0x03,0x2e,{"21EC2020-3AEA-1069-A2DD-08002B30309D",0x03,nullptr}}, // Control Panel
    {0x04,0x2e,{"2227A280-3AEA-1069-A2DE-08002B30309D",0x04,nullptr}}, // Printers
    {0x0a,shell_pidl::guid_type,{"645FF040-5081-101B-9F08-00AA002F954E",0x0a,nullptr}}, // Recycle Bin
    {0x11,shell_pidl::guid_type,{"20D04FE0-3AEA-1069-A2D8-08002B30309D",0x11,nullptr}}, // Computer
    {0x12,shell_pidl::guid_type,{"F02C1A0D-BE21-4350-88B0-7367FC96EF3C",0x12,nullptr}}, // Network
};

const NamespaceFolder* namespace_folder(unsigned csidl) {
    for (const auto& entry : namespace_folders) if (entry.csidl==csidl) return &entry;
    return nullptr;
}

std::optional<unsigned> folder_id(Memory& memory, Va list) {
    if (list && memory.read<std::uint16_t>(list)==20) {
        const auto item=memory.read<GuidItem>(list);
        if (item.terminator) return std::nullopt;
        for (const auto& entry : namespace_folders)
            if (entry.type==item.type && entry.id.key==item.clsid) return entry.csidl;
        return std::nullopt;
    }
    if (!list || memory.read<std::uint16_t>(list)!=8) return std::nullopt;
    auto item=memory.read<FolderId>(list);
    if (item.size!=8 || !shell_pidl::ours(item.tag) || item.version!=1 || item.terminator ||
        item.id>255 || (!virtual_folder(item.id) && shell_folders::legacy(item.id).empty())) return std::nullopt;
    return item.id;
}

constexpr unsigned create_folder=0x8000, dont_verify=0x4000;

// The values of the current user's "User Shell Folders" key, which say where
// a folder has been moved. Folders without a value there cannot move.
struct UserFolder { unsigned csidl; View value; };
constexpr UserFolder user_folders[]{
    {0x00,u"desktop"},{0x02,u"programs"},{0x05,u"personal"},{0x06,u"favorites"},{0x07,u"startup"},
    {0x08,u"recent"},{0x09,u"sendto"},{0x0b,u"start menu"},{0x0d,u"my music"},{0x0e,u"my video"},
    {0x13,u"nethood"},{0x15,u"templates"},{0x1a,u"appdata"},{0x1b,u"printhood"},{0x1c,u"local appdata"},
    {0x20,u"cache"},{0x21,u"cookies"},{0x22,u"history"},{0x27,u"my pictures"},
    {0x30,u"administrative tools"},{0x3b,u"cd burning"}};

String moved_folder(const Registry& registry,Environment& environment,const shell_folders::Location& folder) {
    if (!folder.path) return {};
    String name;
    for (const auto& item : user_folders) if (item.csidl==folder.csidl) name=item.value;
    if (name.empty()) {
        if (folder.csidl!=shell_folders::none) return {};
        name=u"{"; // others go by their identifier
        constexpr unsigned order[]{3,2,1,0,5,4,7,6,8,9,10,11,12,13,14,15};
        for (unsigned i=0;i<16;++i) {
            if (i==4 || i==6 || i==8 || i==10) name+=u'-';
            for (const unsigned digit : {folder.key[order[i]]>>4,folder.key[order[i]]&15})
                name+=static_cast<char16_t>(digit<10 ? u'0'+digit : u'a'+digit-10);
        }
        name+=u'}';
    }
    const auto values=registry.strings(uR"(hkcu\software\microsoft\windows\currentversion\explorer\user shell folders)");
    const auto found=values.find(name);
    if (found==values.end()) return {};
    auto path=found->second;
    // The profile is the user's, whatever this process's variable says.
    constexpr View home=u"%userprofile%";
    if (fold_case(path).starts_with(home)) path.replace(0,home.size(),shell_folders::current_user);
    path=environment.expand_strings(path);
    while (path.size()>3 && path.back()==u'\\') path.pop_back();
    // Only an absolute path without a missing variable names a folder.
    const bool drive=path.size()>=3 && path[1]==u':' && path[2]==u'\\';
    if ((!drive && !path.starts_with(uR"(\\)")) || path.find(u'%')!=path.npos) return {};
    return path;
}

// Where a folder is now; `standard` asks for its default place.
String folder_path(const Registry& registry,Environment& environment,const shell_folders::Location& folder,View profile,bool standard) {
    if (!standard && profile==shell_folders::current_user)
        if (auto moved=moved_folder(registry,environment,folder); !moved.empty()) return moved;
    return folder.resolve(profile);
}

const shell_folders::Location* legacy_folder(unsigned id) {
    id&=0xff;
    if (id==0x10) id=0; // the desktop directory
    const auto entry=std::ranges::find(shell_folders::locations,id,&shell_folders::Location::csidl);
    return entry==std::end(shell_folders::locations) ? nullptr : entry;
}

unsigned ensure_folder(Files& files,const String& path,unsigned flags) {
    if (path.empty()) return invalid_arg;
    try {
        if (flags&create_folder) {
            for (auto end=path.find(u'\\',3);;end=path.find(u'\\',end+1)) {
                auto part=path.substr(0,end);
                try { files.make_directory(part); }
                catch (const FileError& e) {
                    if (e.code!=183 || !(files.info(part).attributes&0x10)) throw;
                }
                if (end==path.npos) break;
            }
        } else if (!(flags&dont_verify) && !(files.info(path).attributes&0x10)) return 0x80070003u;
    } catch (const FileError& e) { return 0x80070000u | e.code; }
    return 0;
}

// Keep the allocation private until the last guest store succeeds. A write
// fault or an invalid token must not leak a process heap block.
struct PendingBlock {
    VirtualMemory& vm;
    Va address;
    ~PendingBlock() { if (address) vm.release(address); }
};

unsigned user_profile(Call& c,Platform& platform,VirtualMemory& vm,Va token,String& profile) {
    if (!token || token==~Va{}) {
        profile=token ? shell_folders::default_user : shell_folders::current_user;
        return 0;
    }
    // Let the owner of the process token table enforce handle lifetimes
    // and access rights. This nested call has its own last-error slot.
    PendingBlock scratch{vm,vm.allocate(4+2*max_path)};
    if (!scratch.address) return 0x8007000eu;
    c.memory.write<unsigned>(scratch.address,max_path);
    const std::array<Va,3> args{token,scratch.address+4,scratch.address};
    Call query(c.memory,args);
    if (!platform.dispatch("GetUserProfileDirectoryW",query).value())
        return 0x80070000u|query.error();
    profile=query.wide(scratch.address+4,max_path);
    return 0;
}

// Returned shell strings and PIDLs belong to the COM task allocator.
// Temporary scratch buffers remain private to the process heap.
unsigned publish_item(Memory& memory,Com& com,Va output,const void* bytes,Va size) {
    const Va amount[]{size};
    Call allocate(memory,amount);
    const auto item=com.dispatch("CoTaskMemAlloc",allocate,0).value();
    if (!item) return 0x8007000eu;
    try {
        memory.write(item,bytes,size);
        memory.write(output,item);
        return 0;
    } catch (...) {
        const Va args[]{item};
        Call release(memory,args);
        com.dispatch("CoTaskMemFree",release,0);
        throw;
    }
}

unsigned publish_folder(Memory& memory,Com& com,Va output,unsigned csidl) {
    if (const auto* entry=namespace_folder(csidl)) {
        GuidItem item;
        item.type=entry->type;
        item.clsid=entry->id.key;
        return publish_item(memory,com,output,&item,sizeof(item));
    }
    FolderId item;
    item.id=static_cast<std::uint16_t>(csidl);
    return publish_item(memory,com,output,&item,sizeof(item));
}

unsigned known_folder_path(Call& c,Files& files,const Registry& registry,Environment& environment,Platform& platform,VirtualMemory& vm,Com& com) {
    const auto output=c.arg(3);
    if (!output) return invalid_arg;
    c.memory.write<Va>(output,0);
    const auto flags=static_cast<unsigned>(c.arg(1));
    constexpr unsigned init=0x0800, default_path=0x0400, not_parent_relative=0x0200;
    // DEFAULT_PATH still verifies the directory unless DONT_VERIFY is
    // requested.
    if (!c.arg(0) || (flags&~0x000fff00u) ||
        ((flags&not_parent_relative) && !(flags&default_path)) ||
        ((flags&init) && !(flags&create_folder))) return invalid_arg;
    const auto folder=shell_folders::lookup(c.memory.read<shell_folders::Guid>(c.arg(0)));
    if (!folder) return invalid_arg;
    if (!folder->path) return 0x80004005u; // E_FAIL for a virtual folder
    String profile;
    if (auto result=user_profile(c,platform,vm,c.arg(2),profile)) return result;
    const auto path=folder_path(registry,environment,*folder,profile,flags&default_path);
    if (auto result=ensure_folder(files,path,flags)) return result;
    const auto bytes=(path.size()+1)*sizeof(char16_t);
    return publish_item(c.memory,com,output,path.c_str(),bytes);
}

// Character counts in these APIs refer to the caller's encoding, including
// the byte offsets returned into A strings. All lexical work uses UTF-16.
template<class Char>
Va path_api(std::string_view op,Call& c,Files& files) {
    constexpr bool wide=sizeof(Char)==2;
    constexpr unsigned bad_pointer=0x80004003u;
    const auto p=c.arg(0);
    const bool match_ex=op=="PathMatchSpecEx", url=op=="PathCreateFromUrl";
    auto fail=[&](unsigned error) -> Va {
        if (match_ex || url) return error==998 ? bad_pointer : 0x80070000u|error;
        // A bad argument or a long result leaves the last error alone.
        if ((error!=87 && error!=206) || op=="PathCanonicalize") c.error(error);
        return op=="PathGetDriveNumber" ? 0xffffffffu : 0;
    };
    auto input=[&](Va address,std::size_t limit=max_path) -> String {
        if (!address) throw FileError(87,"null path");
        std::basic_string<Char> data;
        try {
            if constexpr (wide) data=c.wide(address,limit);
            else data=c.narrow(address,limit);
        } catch (const MemoryFault&) { throw; }
        catch (const std::runtime_error&) { throw FileError(206,"unterminated shell path"); }
        if constexpr (wide) return data;
        else return utf16(data);
    };
    auto encode=[](View text) {
        if constexpr (wide) return String(text);
        else return utf8(text);
    };
    auto write=[&](Va address,const std::basic_string<Char>& data) {
        c.memory.write(address,data.c_str(),sizeof(Char)*(data.size()+1));
    };
    try {
        if (url) {
            const auto dest=c.arg(1), length=c.arg(2);
            if (!p || !dest || !length || static_cast<unsigned>(c.arg(3))) return invalid_arg;
            const auto capacity=c.memory.read<unsigned>(length);
            const auto path=shell_paths::from_url(input(p,2084)); // INTERNET_MAX_URL_LENGTH
            if (!path) return invalid_arg;
            const auto data=encode(*path);
            const auto count=static_cast<unsigned>(data.size());
            if (capacity<=count) {
                c.memory.write(length,count+1);
                return bad_pointer;
            }
            c.memory.check_write(length,sizeof(count));
            write(dest,data);
            c.memory.write(length,count);
            return 0;
        }
        if (match_ex || op=="PathMatchSpec") {
            const auto flags=match_ex ? static_cast<unsigned>(c.arg(2)) : 1u;
            if (flags&~0x10001u) return invalid_arg;
            const bool hit=shell_paths::match(input(p),input(c.arg(1),32768),flags);
            return match_ex ? !hit : hit;
        }
        if (op=="PathCompactPathEx") {
            const auto capacity=static_cast<unsigned>(c.arg(2));
            if (!p || !capacity) return fail(87);
            write(p,shell_paths::compact(encode(input(c.arg(1))),capacity-1));
            return 1;
        }
        String path;
        if (op=="PathCombine") {
            if (!p || (!c.arg(1) && !c.arg(2))) return fail(87);
            path=shell_paths::combine(c.arg(1) ? input(c.arg(1)) : String{},
                                      c.arg(2) ? input(c.arg(2)) : String{});
        } else if (op=="PathCanonicalize") {
            if (!p) return fail(87);
            path=shell_paths::canonical(input(c.arg(1)));
        } else {
            // Finding a component only scans the text, so it is not
            // limited to MAX_PATH.
            const bool scan=op=="PathFindFileName" || op=="PathFindExtension";
            if (p) path=scan ? input(p,32768) : input(p);
            if (op=="PathIsRelative") return !shell_paths::drive(path) && !path.starts_with(u'\\');
            if (op=="PathIsNetworkPath") return path.starts_with(u"\\\\");
            if (op=="PathGetDriveNumber")
                return shell_paths::drive(path) ? (path[0]|32)-u'a' : 0xffffffffu;
            if (op=="PathIsUNC")
                return path.starts_with(u"\\\\") && (!path.starts_with(u"\\\\?\\") ||
                                                       path.starts_with(u"\\\\?\\UNC\\"));
            if (op=="PathIsRoot") {
                // "\", "X:\", "\\server" and "\\server\share" (one optional
                // trailing separator is not part of the definition).
                if (path==u"\\") return 1;
                if (path.size()==3 && shell_paths::drive(path) && path[2]==u'\\') return 1;
                if (!path.starts_with(u"\\\\") || path.size()==2) return 0;
                return std::count(path.begin()+2,path.end(),u'\\')<=1 && path.back()!=u'\\';
            }
            if (!p) return fail(87);
            // Pointer-returning helpers: offsets are in characters of the
            // caller's encoding.
            auto pointer=[&](std::size_t at) -> Va {
                if constexpr (wide) return p+at*sizeof(Char);
                else return p+utf8(View(path).substr(0,at)).size();
            };
            if (op=="PathFindNextComponent") {
                if (path.empty()) return 0;
                const auto at=path.find(u'\\');
                return pointer(at==path.npos ? path.size() : at+1);
            }
            if (op=="PathSkipRoot") {
                const auto root=shell_paths::root_length(path);
                if (!root) return 0;
                return pointer(root<path.size() && path[root]==u'\\' ? root+1 : root);
            }
            if (op=="PathAddBackslash") {
                if (!path.empty() && path.back()!=u'\\') {
                    if (encode(path).size()+1>=max_path) return 0;
                    path.push_back(u'\\');
                    write(p,encode(path));
                }
                return pointer(path.size());
            }
            if (op=="PathRemoveBackslash") {
                if (path.empty()) return p;
                const bool root=path.size()<=shell_paths::root_length(path) ||
                    (path.size()==3 && shell_paths::drive(path));
                if (path.back()==u'\\' && !root) {
                    path.pop_back();
                    write(p,encode(path));
                    return pointer(path.size());
                }
                return pointer(path.back()==u'\\' ? path.size()-1 : path.size());
            }
            if (op=="PathStripToRoot") {
                const auto root=shell_paths::root_length(path);
                if (!root) return 0;
                path.resize(root);
                write(p,encode(path));
                return 1;
            }
            if (op=="PathFileExists" || op=="PathIsDirectory") {
                const auto info=files.info(path);
                return op=="PathFileExists" ? 1u : info.attributes&0x10u;
            }
            if (op=="PathFindFileName" || op=="PathFindExtension") {
                const auto at=op=="PathFindFileName" ? shell_paths::file_name(path) : shell_paths::extension(path);
                if constexpr (wide) return p+at*sizeof(Char);
                else return p+utf8(View(path).substr(0,at)).size();
            }
            if (op=="PathRemoveExtension") path.resize(shell_paths::extension(path));
            else if (op=="PathStripPath") path.erase(0,shell_paths::file_name(path));
            else if (op=="PathRemoveFileSpec") {
                const auto root=shell_paths::root_length(path);
                if (path.size()<=root) return 0;
                const auto at=path.find_last_of(u'\\');
                path.resize(at==path.npos ? root : std::max(at,root));
            } else if (op=="PathAppend") {
                auto tail=input(c.arg(1));
                if (!tail.starts_with(u"\\\\")) tail.erase(0,tail.find_first_not_of(u'\\'));
                if (path.starts_with(u".\\")) path.erase(0,1);
                path=shell_paths::combine(path,tail);
            } else return fail(87);
        }
        const auto result=encode(path);
        if (result.size()>=max_path) return fail(206);
        write(p,result);
        return op=="PathCombine" ? p : 1;
    } catch (const FileError& e) { return fail(e.code); }
    catch (const MemoryFault&) { return fail(998); }
    catch (const std::bad_alloc&) { return fail(match_ex || url ? 14 : 8); }
}
} // namespace

bool Runtime::shell_supports(std::string_view name) {
    constexpr std::string_view api[]{
        "SHGetFileInfoW","SHGetFileInfoA","SHGetStockIconInfo",
        "AssocQueryStringW","AssocQueryStringA",
        "ColorRGBToHLS","ColorHLSToRGB","ColorAdjustLuma",
        "PathRemoveFileSpecW","PathRemoveFileSpecA","PathCombineW","PathCombineA",
        "PathAppendW","PathAppendA","PathIsRelativeW","PathIsRelativeA",
        "PathCanonicalizeW","PathCanonicalizeA","PathFindExtensionW","PathFindExtensionA",
        "PathFindFileNameW","PathFindFileNameA","PathRemoveExtensionW","PathRemoveExtensionA",
        "PathGetDriveNumberW","PathGetDriveNumberA","PathStripPathW","PathStripPathA",
        "PathIsNetworkPathW","PathIsNetworkPathA","PathFileExistsW","PathFileExistsA",
        "PathIsDirectoryW","PathIsDirectoryA","PathMatchSpecW","PathMatchSpecA",
        "PathMatchSpecExW","PathMatchSpecExA","PathCompactPathExW","PathCompactPathExA",
        "PathCreateFromUrlW","PathCreateFromUrlA","PathIsRootW","PathIsRootA","PathIsUNCW","PathIsUNCA",
        "PathFindNextComponentW","PathFindNextComponentA","PathSkipRootW","PathSkipRootA",
        "PathAddBackslashW","PathAddBackslashA","PathRemoveBackslashW","PathRemoveBackslashA",
        "PathStripToRootW","PathStripToRootA",
        "SHGetSpecialFolderLocation","SHGetFolderLocation","SHGetKnownFolderIDList","SHGetSpecialFolderPathW","SHGetSpecialFolderPathA",
        "SHGetFolderPathW","SHGetFolderPathA","SHGetKnownFolderPath","CommandLineToArgvW","GetWindowsDirectoryW",
        "GetSystemWindowsDirectoryW","GetSystemDirectoryW","GetLongPathNameW","GetShortPathNameW",
        "GetWindowsDirectoryA","GetSystemWindowsDirectoryA","GetSystemDirectoryA","GetLongPathNameA","GetShortPathNameA",
        "DoEnvironmentSubstW","DoEnvironmentSubstA","DllGetVersion"
    };
    return std::ranges::find(api,name)!=std::end(api) || Com::shell_supports(name) || shell_strings::supports(name);
}

std::optional<Va> Runtime::shell_api(std::string_view name, Call& c) {
    if (!shell_supports(name)) return std::nullopt;
    if (Com::shell_supports(name)) return com().shell(name,c);
    if (shell_strings::supports(name))
        return shell_strings::dispatch(name,c,[&](Va block) {
            const std::array<Va,1> args{block};
            Call proxy(memory_,args);
            com().dispatch("CoTaskMemFree",proxy,0);
        });
    auto write = [&](Va dst,const String& text) {
        memory_.write(dst,text.c_str(),2*(text.size()+1));
    };
    const auto p=c.arg(0);
    // https://learn.microsoft.com/windows/win32/api/shlwapi/nc-shlwapi-dllgetversionproc
    if (name=="DllGetVersion") {
        if (!p) return 0x80004003u;
        const auto size=memory_.read<unsigned>(p);
        if (size!=20 && size!=32) return 0x80070057u;
        const std::array<unsigned,4> version{6,0,19041,2}; // major, minor, build, DLLVER_PLATFORM_NT
        memory_.write(p+4,version);
        if (size==32) {
            memory_.write<unsigned>(p+20,0);
            memory_.write<std::uint64_t>(p+24,(6ull<<48)|(19041ull<<16));
        }
        return 0;
    }
    // https://learn.microsoft.com/windows/win32/api/shellapi/nf-shellapi-doenvironmentsubstw
    // The buffer is expanded in place only when the result fits.
    if (name=="DoEnvironmentSubstW" || name=="DoEnvironmentSubstA") {
        const bool narrow=name.back()=='A';
        const auto capacity=unsigned(c.arg(1));
        if (!p) return 0;
        const auto source=narrow ? utf16(c.narrow(p,capacity ? capacity : 1)) : c.wide(p,capacity ? capacity : 1);
        const auto expanded=env_.expand_strings(source);
        if (expanded.size()+(narrow ? 2 : 1)>capacity) return capacity;
        if (narrow) {
            const auto bytes=utf8(expanded);
            memory_.write(p,bytes.c_str(),bytes.size()+1);
        } else write(p,expanded);
        return (std::uint64_t(1)<<16)|std::uint64_t(expanded.size()+1);
    }
    if (name=="SHGetFileInfoW" || name=="SHGetFileInfoA" || name=="SHGetStockIconInfo") {
        const bool stock=name=="SHGetStockIconInfo";
        try {
            if (stock) return shell_icons::stock_info(c,gui_);
            std::optional<unsigned> id;
            if ((c.arg(4)&shell_icons::pidl) && !(c.arg(4)&shell_icons::assume)) id=folder_id(memory_,p);
            auto path=id ? shell_folders::legacy(*id) : String{};
            if ((c.arg(4)&shell_icons::pidl) && !(c.arg(4)&shell_icons::assume) && !id)
                path=files_.absolute(shell_pidl::path(memory_,p));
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
            if (flags&0x2000) key.erase(0,shell_paths::extension(key));
            if (flags&2) key=u"Applications\\"+key.substr(shell_paths::file_name(key));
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
    if (name=="SHGetKnownFolderPath") {
        try { return known_folder_path(c,files_,registry_,env_,platform_,vm_,com_); }
        catch (const MemoryFault&) { return 0x80004003u; }
        catch (const std::bad_alloc&) { return 0x8007000eu; }
    }
    // https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-shgetknownfolderidlist
    if (name=="SHGetKnownFolderIDList") {
        const auto output=c.arg(3);
        if (!output || !c.arg(0)) return invalid_arg;
        memory_.write<Va>(output,0);
        const auto folder=shell_folders::lookup(memory_.read<shell_folders::Guid>(c.arg(0)));
        if (!folder) return 0x80070002u;
        if (folder->csidl==0 && !(static_cast<unsigned>(c.arg(1))&0x1000)) { // without KF_FLAG_NO_ALIAS
            const std::uint16_t root{};
            return publish_item(memory_,com_,output,&root,sizeof(root));
        }
        if (folder->csidl<=0xff && (virtual_folder(folder->csidl) || !folder->path))
            return publish_folder(memory_,com_,output,folder->csidl);
        if (!folder->path) return 0x80004005u;
        String profile;
        if (auto result=user_profile(c,platform_,vm_,c.arg(2),profile)) return result;
        const auto path=folder_path(registry_,env_,*folder,profile,c.arg(1)&0x0400);
        if (auto result=ensure_folder(files_,path,static_cast<unsigned>(c.arg(1)))) return result;
        try {
            const auto bytes=shell_pidl::encode(path);
            return publish_item(memory_,com_,output,bytes.data(),bytes.size());
        } catch (const FileError& e) { return 0x80070000u|e.code; }
    }
    // SHGetFolderLocation(hwnd, csidl, token, reserved, pidl*) shares the
    // CSIDL item with SHGetSpecialFolderLocation(hwnd, csidl, pidl*).
    if (name=="SHGetSpecialFolderLocation" || name=="SHGetFolderLocation") {
        const bool location=name=="SHGetFolderLocation";
        const auto output=c.arg(location ? 4 : 2);
        if (!output) return invalid_arg;
        memory_.write<Va>(output,0);
        if (location && c.arg(3)) return invalid_arg;
        String profile(shell_folders::current_user);
        if (location && c.arg(2)) {
            if (auto result=user_profile(c,platform_,vm_,c.arg(2),profile)) return result;
        }
        const auto flags=static_cast<unsigned>(c.arg(1));
        if (location && !virtual_folder(flags&0xff) && shell_folders::legacy(flags&0xff).empty())
            return invalid_arg;
        const auto id=static_cast<std::uint16_t>(flags&0xff);
        if (id==0) {
            const std::uint16_t root{};
            return publish_item(memory_,com_,output,&root,sizeof(root));
        }
        if (!virtual_folder(id)) {
            const auto* folder=legacy_folder(id);
            if (!folder) return invalid_arg;
            const auto path=folder_path(registry_,env_,*folder,profile,false);
            if (auto result=ensure_folder(files_,path,flags)) return result;
            // The item of a CSIDL stands for the folder's default place.
            if (path!=folder->resolve(shell_folders::current_user)) {
                try {
                    const auto bytes=shell_pidl::encode(path);
                    return publish_item(memory_,com_,output,bytes.data(),bytes.size());
                } catch (const FileError& e) { return 0x80070000u|e.code; }
            }
        }
        return publish_folder(memory_,com_,output,id);
    }
    if (name.starts_with("SHGetSpecialFolderPath") || name.starts_with("SHGetFolderPath")) {
        const bool hresult=name.starts_with("SHGetFolderPath");
        auto dest=c.arg(hresult ? 4 : 1);
        if (!dest) return hresult ? invalid_arg : 0;
        if (hresult && c.arg(3)>1) return invalid_arg;
        auto id=static_cast<unsigned>(c.arg(hresult ? 1 : 2));
        if (!hresult && c.arg(3)) id|=0x8000;
        String profile;
        if (hresult && c.arg(2)) {
            if (auto result=user_profile(c,platform_,vm_,c.arg(2),profile)) {
                if (name.back()=='W') memory_.write<std::uint16_t>(dest,0);
                else memory_.write<std::uint8_t>(dest,0);
                return result;
            }
        }
        if (profile.empty()) profile=shell_folders::current_user;
        const auto* folder=legacy_folder(id);
        // SHGFP_TYPE_DEFAULT asks for the place before any move.
        const auto path=folder ? folder_path(registry_,env_,*folder,profile,hresult && c.arg(3)==1) : String{};
        const auto error=ensure_folder(files_,path,id);
        if (error || path.size()>=max_path) {
            if (name.back()=='W') memory_.write<std::uint16_t>(dest,0);
            else memory_.write<std::uint8_t>(dest,0);
            return hresult ? (error ? error : 0x800700ceu) : 0;
        }
        if (name.back()=='W') write(dest,path);
        else {
            auto bytes=utf8(path);
            memory_.write(dest,bytes.c_str(),bytes.size()+1);
        }
        return !hresult;
    }
    if (name.starts_with("Get")) {
        const bool expand=name.starts_with("GetLongPathName") || name.starts_with("GetShortPathName");
        const bool wide=name.ends_with('W');
        if (expand && !p) { c.error(87); return 0; }
        auto text=expand ? (wide ? c.wide(p) : utf16(c.narrow(p))) :
            shell_folders::legacy(name.starts_with("GetSystemDirectory") ? 0x25 : 0x24);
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
    const auto op=name.substr(0,name.size()-1);
    return name.ends_with('W') ? path_api<char16_t>(op,c,files_) : path_api<char>(op,c,files_);
}

} // namespace transmute::win64
