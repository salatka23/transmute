// Icons stored in files, and the shell's system image lists as COM objects.
// From the Microsoft Learn pages of the functions, the icon resource formats
// (GRPICONDIR, ICONDIR) and the IImageList interfaces of commoncontrols.h.
//
// The images of shell32.dll are the runtime's own shapes (shell_images.hpp).
#include "win64/runtime/service_util.hpp"
#include "win64/runtime/shell_icons.hpp"

#include <array>
#include <span>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Word = std::uint16_t;
using Context = CoreOps::Context;
using service::Bytes;
constexpr std::string_view K = "kernel32.dll", U = "user32.dll", S = "shell32.dll", C = "comctl32.dll", L = "shell.imagelist";
constexpr Va e_fail = 0x80004005, e_notimpl = 0x80004001, e_nointerface = 0x80004002, e_pointer = 0x80004003, e_invalidarg = 0x80070057;
constexpr Dword no_file = 0xffffffff;

int metric(Context& x, unsigned index) { return int(CoreOps::invoke(x,U,"GetSystemMetrics",{index})); }

// One image of a group or of an icon file.
struct Image {
    int width{}, height{}, depth{};
    Dword size{}, where{}; // a resource identifier or a file offset
    std::array<std::uint8_t,4> hotspot{}; // cursor hotspot bytes from ICONDIRENTRY
};

// The icons of one file, in the order that defines their index.
// For .ico/.cur files only the directory is read up front; the selected
// image payload is loaded on demand to avoid reading unused resolutions.
struct Source {
    enum class Kind { Missing, None, Shell, Module, File } kind = Kind::Missing;
    std::u16string path;
    Va module{};
    std::vector<ResourceApi::Listed> groups;
    std::shared_ptr<File> file;
    std::vector<Image> file_images;
    bool file_is_icon{true};
    std::size_t count() const {
        return kind == Kind::Shell ? std::size_t(shell_images::count) : kind == Kind::Module ? groups.size() : kind == Kind::File;
    }
};

const Image* best(const std::vector<Image>& images, int width, int height) {
    const Image* pick = nullptr;
    // An exact size, else the smallest larger image, else the largest one;
    // the deepest of equals.
    const auto rank = [&](const Image& i) {
        const bool exact = i.width == width && i.height == height, larger = i.width >= width && i.height >= height;
        return std::array<int,3>{exact ? 2 : larger ? 1 : 0,larger ? -i.width : i.width,i.depth};
    };
    for (const auto& image : images) if (!pick || rank(image) > rank(*pick)) pick = &image;
    return pick;
}

// ICONDIR and GRPICONDIR: reserved, type, count; entries of 16 or 14 bytes.
std::vector<Image> images(std::span<const std::uint8_t> data, bool group, std::uint64_t total_size = 0) {
    std::vector<Image> out;
    const auto word = [&](std::size_t at) { return Dword(data[at] | data[at+1] << 8); };
    if (data.size() < 6) return out;
    const std::size_t entry = group ? 14 : 16;
    const auto limit = total_size ? total_size : std::uint64_t(data.size());
    const auto count = std::min<std::size_t>(word(4),(data.size()-6)/entry);
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto at = 6+entry*i;
        Image image{data[at] ? data[at] : 256,data[at+1] ? data[at+1] : 256,int(word(at+6)),word(at+8) | word(at+10) << 16,
            group ? word(at+12) : word(at+12) | word(at+14) << 16, {}};
        if (!group) {
            if (image.where > limit || image.size > limit-image.where) continue;
            std::copy_n(data.data()+at+4,4,image.hotspot.begin());
        }
        out.push_back(image);
    }
    return out;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::icons() {
    static constexpr auto release = [](Context& x, const Source& s) {
        if (s.module) invoke(x,K,"FreeLibrary",{s.module});
    };
    static constexpr auto open = [](Context& x, std::u16string name) -> Source {
        Source out;
        if (name.size() > 1 && name.front() == u'"' && name.back() == u'"') name = name.substr(1,name.size()-2);
        if (name.empty()) return out;
        const auto leaf = name.substr(name.find_last_of(u"\\/:")+1);
        const auto folder = std::u16string_view(name).substr(0,name.size()-leaf.size());
        const bool system = folder.empty() || service::same(folder,u"C:\\Windows\\System32\\");
        if (system && (service::same(leaf,u"shell32.dll") || service::same(leaf,u"imageres.dll") ||
                       service::same(leaf,u"shell32") || service::same(leaf,u"imageres"))) {
            out.kind = Source::Kind::Shell;
            out.path = shell_images::location;
            return out;
        }
        const auto space = scratch(x,name.size()*2+2+65536);
        const auto found = space.address+name.size()*2+2;
        x.m.write(space.address,name.c_str(),name.size()*2+2);
        constexpr Va group_icon = 14;
        const auto list = [&](Va name) {
            // LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE
            out.module = invoke(x,K,"LoadLibraryExW",{name,0,0x22});
            if (!out.module) return;
            out.kind = Source::Kind::Module;
            if (x.r.resources_.list(x.c,out.module,group_icon,0,1,true,out.groups)) out.groups.clear();
        };
        if (!Dword(invoke(x,K,"SearchPathW",{0,space.address,0,32768,found,0}))) {
            // A program started from outside the Windows drives is only
            // known to the loader.
            list(space.address);
            return out;
        }
        out.path = x.c.wide(found,32768);
        try {
            const auto file = x.r.files_.open(out.path,0x80000000u,7,3);
            std::array<std::uint8_t,6> head{};
            out.kind = Source::Kind::None;
            const auto got = file->read_at(head.data(),head.size(),0);
            if (got < 4) return out;
            if (!head[0] && !head[1] && (head[2] == 1 || head[2] == 2) && !head[3]) {
                const auto size = file->size();
                if (got < 6 || size > 64u << 20) return out;
                const auto count = std::min<std::size_t>(Dword(head[4] | head[5] << 8),std::size_t((size-6)/16));
                const std::size_t dir_bytes = 6+16*count;
                std::array<std::uint8_t,6+16*32> small_dir;
                Bytes heap_dir;
                std::uint8_t* dir = dir_bytes <= small_dir.size() ? small_dir.data()
                                                                  : (heap_dir.resize(dir_bytes), heap_dir.data());
                const auto n = file->read_at(dir,dir_bytes,0);
                out.file_images = images({dir,n},false,size);
                if (!out.file_images.empty()) {
                    out.file = file;
                    out.file_is_icon = head[2] == 1;
                    out.kind = Source::Kind::File;
                }
                return out;
            }
            if (head[0] != 'M' || head[1] != 'Z') return out;
        } catch (const FileError&) { out.kind = Source::Kind::Missing; return out; }
        list(found);
        return out;
    };
    // An icon from the bytes of one image, or 0.
    static constexpr auto make = [](Context& x, std::span<const std::uint8_t> bytes, bool icon, int width, int height, Dword flags) -> Va {
        if (bytes.empty()) return 0;
        const auto space = scratch(x,bytes.size());
        x.m.write(space.address,bytes.data(),bytes.size());
        return invoke(x,U,"CreateIconFromResourceEx",{space.address,bytes.size(),Va(icon),0x30000,Va(Dword(width)),Va(Dword(height)),flags & ~0x10u});
    };
    // Zero-copy lookup of a PE resource residing in guest memory.
    static constexpr auto resource_span = [](Context& x, Va module, Va type, Va name) -> std::pair<Va, Dword> {
        const auto entry = invoke(x,K,"FindResourceW",{module,name,type});
        if (!entry) return {0,0};
        const auto size = Dword(invoke(x,K,"SizeofResource",{module,entry}));
        const auto data = invoke(x,K,"LockResource",{invoke(x,K,"LoadResource",{module,entry})});
        return data && size ? std::pair{data,size} : std::pair<Va,Dword>{0,0};
    };
    struct Extracted { Va icon{}; Dword id{}; };
    // The icon at `index` in the size asked for, 0 for the size it has.
    static constexpr auto extract = [](Context& x, const Source& s, std::size_t index, int width, int height, Dword flags) -> Extracted {
        if (index >= s.count()) return {};
        const int side = metric(x,11); // SM_CXICON
        const int w = width ? width : side, h = height ? height : side;
        if (s.kind == Source::Kind::Shell)
            return {x.r.gui_.shell_glyph(shell_images::Glyph(index),w,h),Dword(index+1)};
        if (s.kind == Source::Kind::File) {
            const auto* pick = best(s.file_images,w,h);
            if (!pick) return {};
            const bool icon = s.file_is_icon;
            const std::size_t prefix = icon ? 0 : 4;
            Bytes bytes(prefix+pick->size);
            if (!icon) std::copy_n(pick->hotspot.begin(),4,bytes.begin());
            const auto got = pick->size ? s.file->read_at(bytes.data()+prefix,pick->size,pick->where) : 0;
            if (got != pick->size) return {};
            return {make(x,bytes,icon,width,height,flags),0};
        }
        Va name{};
        const auto& listed = s.groups[index];
        const auto* text = std::get_if<std::u16string>(&listed);
        const auto space = scratch(x,text ? text->size()*2+2 : 2);
        if (text) {
            x.m.write(space.address,text->c_str(),text->size()*2+2);
            name = space.address;
        } else name = std::get<Dword>(listed);
        const auto [grp_addr,grp_size] = resource_span(x,s.module,14,name);
        if (!grp_addr) return {};
        std::array<std::uint8_t,6+14*32> small_grp;
        Bytes heap_grp;
        std::uint8_t* grp = grp_size <= small_grp.size() ? small_grp.data()
                                                         : (heap_grp.resize(grp_size), heap_grp.data());
        x.m.read(grp_addr,grp,grp_size);
        const auto all = images({grp,grp_size},true);
        const auto* pick = best(all,w,h);
        if (!pick) return {};
        const auto [icon_addr,icon_size] = resource_span(x,s.module,3,pick->where);
        if (!icon_addr) return {};
        return {invoke(x,U,"CreateIconFromResourceEx",{icon_addr,icon_size,1,0x30000,Va(Dword(width)),Va(Dword(height)),flags & ~0x10u}),pick->where};
    };
    // A negative index names a resource identifier.
    static constexpr auto position = [](const Source& s, int index) -> std::size_t {
        if (index >= 0) return std::size_t(index);
        const auto id = Dword(-std::int64_t(index));
        if (s.kind == Source::Kind::Shell) return id-1;
        for (std::size_t i = 0; i < s.groups.size(); ++i)
            if (const auto* number = std::get_if<Dword>(&s.groups[i]); number && *number == id) return i;
        return SIZE_MAX;
    };

    // (file, index, cx, cy, icons*, ids*, count, flags). Two sizes can be
    // asked for at once; their icons alternate.
    static constexpr Handler private_extract = [](Context& x) -> Va {
        auto source = open(x,service::text(x,x.arg(0),x.wide()));
        const auto cx = x.arg32(2), cy = x.arg32(3), count = x.arg32(6);
        const auto icons = x.arg(4), ids = x.arg(5);
        if (source.kind == Source::Kind::Missing) { x.c.error(2); return no_file; }
        Va result = 0;
        if (!icons) result = source.count();
        else {
            const unsigned sizes = cx >> 16 || cy >> 16 ? 2 : 1;
            if (!(count % sizes)) {
                const auto first = position(source,int(x.arg32(1)));
                for (Dword n = 0; n < count/sizes && first < source.count(); ++n) {
                    bool all = true;
                    for (unsigned i = 0; i < sizes; ++i) {
                        const auto shift = 16*i;
                        const auto got = extract(x,source,first+n,int(cx >> shift & 0xffff),int(cy >> shift & 0xffff),x.arg32(7));
                        x.m.write(icons+8*result,got.icon);
                        if (ids) x.m.write(ids+4*result,got.id);
                        if (!got.icon) all = false;
                        else ++result;
                    }
                    if (!all) break;
                }
            }
        }
        release(x,source);
        return result;
    };
    static constexpr Handler extract_ex = [](Context& x) -> Va { // (file, index, large*, small*, count)
        const auto source = open(x,service::text(x,x.arg(0),x.wide()));
        const auto index = int(x.arg32(1));
        const auto large = x.arg(2), small = x.arg(3);
        if (source.kind == Source::Kind::Missing) { x.c.error(2); return no_file; }
        Va result = 0;
        if (!large && !small) result = source.count();
        else if (const auto first = position(source,index); first < source.count()) {
            for (Dword n = 0; n < x.arg32(4) && first+n < source.count(); ++n) {
                Va got = 0;
                if (large) x.m.write(large+8*n,got = extract(x,source,first+n,metric(x,11),metric(x,12),0).icon);
                if (small) {
                    const auto icon = extract(x,source,first+n,metric(x,49),metric(x,50),0).icon;
                    x.m.write(small+8*n,icon);
                    got |= icon;
                }
                if (!got) break;
                ++result;
            }
        }
        release(x,source);
        return result;
    };
    static constexpr Handler extract_one = [](Context& x) -> Va { // (instance, file, index)
        const auto source = open(x,service::text(x,x.arg(1),x.wide()));
        const auto index = int(x.arg32(2));
        const Va result = index == -1 ? source.count() : extract(x,source,position(source,index),metric(x,11),metric(x,12),0).icon;
        release(x,source);
        return result;
    };
    static constexpr Handler definition = [](Context& x) -> Va { // (file, index, flags, large*, small*, sizes)
        const auto source = open(x,service::text(x,x.arg(0),x.wide()));
        const auto sizes = x.arg32(5);
        const auto large = x.arg(3), small = x.arg(4);
        if (large) x.m.write<Va>(large,0);
        if (small) x.m.write<Va>(small,0);
        if (source.kind == Source::Kind::Missing) return e_fail;
        const auto at = position(source,int(x.arg32(1)));
        Va result = at < source.count() ? 0 : 1; // S_FALSE: no such icon
        const auto one = [&](Va output, int size, unsigned metric_index) {
            if (!output || result) return;
            if (!size) size = metric(x,metric_index);
            const auto icon = extract(x,source,at,size,size,0).icon;
            if (!icon) result = 1;
            x.m.write(output,icon);
        };
        one(large,int(sizes & 0xffff),11);
        one(small,int(sizes >> 16),49);
        release(x,source);
        return result;
    };
    // (instance, path, index*[, id*]): the file's own icon or that of its
    // type, whose place replaces the path and index.
    static constexpr Handler associated = [](Context& x) -> Va {
        const bool extended = x.name.find("Ex") != std::string_view::npos;
        const auto path = x.arg(1), index = x.arg(2);
        if (!path || !index) return x.fail(87);
        const auto name = service::text(x,path,x.wide());
        const auto source = open(x,name);
        const auto got = extract(x,source,x.m.read<Word>(index),metric(x,11),metric(x,12),0);
        release(x,source);
        if (got.icon) {
            if (extended && x.arg(3)) x.m.write(x.arg(3),Word(got.id));
            return got.icon;
        }
        auto glyph = shell_images::document;
        if (!name.empty()) {
            glyph = shell_icons::identify(x.r.files_,x.r.registry_,name,0x80,shell_icons::assume,{}).glyph;
            const auto text = service::encoded(shell_images::location,x.wide());
            x.m.write(path,text.data(),text.size());
        }
        x.m.write(index,Word(glyph));
        if (extended && x.arg(3)) x.m.write(x.arg(3),Word(glyph+1));
        return x.r.gui_.shell_glyph(glyph,metric(x,11),metric(x,12));
    };

    // ---- IImageList ----
    static constexpr auto side_of = [](Context& x, Dword which) -> int {
        switch (which) {
        case 0: return metric(x,11);     // SHIL_LARGE
        case 1: case 3: return metric(x,49); // SHIL_SMALL, SHIL_SYSSMALL
        case 2: return metric(x,11)*3/2; // SHIL_EXTRALARGE
        case 4: return 256;              // SHIL_JUMBO
        default: return 0;
        }
    };
    static constexpr auto query = [](Context& x, Va object, Va iid, Va output) -> Va {
        if (!output) return e_pointer;
        x.m.write<Va>(output,0);
        if (!iid) return e_pointer;
        using Guid = std::array<std::uint8_t,16>;
        constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46},
            list{0x26,0x59,0xeb,0x46,0x2e,0x58,0x17,0x40,0x9f,0xdf,0xe8,0x99,0x8d,0xaa,0x09,0x50},
            list2{0x83,0x9d,0x2b,0x19,0xfc,0x50,0x7b,0x45,0x90,0xa0,0x2b,0x82,0xa8,0xb5,0xda,0xe1};
        const auto wanted = x.m.read<Guid>(iid);
        if (wanted != unknown && wanted != list && wanted != list2) return e_nointerface;
        std::lock_guard lock(x.r.core_mutex_);
        x.m.write(object+8,x.m.read<Dword>(object+8)+1);
        x.m.write(output,object);
        return 0;
    };
    static constexpr auto flat = [](Context& x, std::string_view name, std::initializer_list<Va> args) -> Va {
        return Dword(invoke(x,C,name,args)) ? 0 : e_fail;
    };

    static constexpr Entry entries[]{
        {U,"PrivateExtractIconsW",private_extract},{U,"PrivateExtractIconsA",private_extract},{S,"SHExtractIconsW",private_extract},
        {S,"ExtractIconExW",extract_ex},{S,"ExtractIconExA",extract_ex},{S,"ExtractIconW",extract_one},{S,"ExtractIconA",extract_one},
        {S,"SHDefExtractIconW",definition},{S,"SHDefExtractIconA",definition},
        {S,"ExtractAssociatedIconW",associated},{S,"ExtractAssociatedIconA",associated},
        {S,"ExtractAssociatedIconExW",associated},{S,"ExtractAssociatedIconExA",associated},
        {S,"SHGetImageList",[](Context& x) -> Va { // (which, iid, object**)
            const auto side = side_of(x,x.arg32(0));
            if (!side) return e_invalidarg;
            const auto list = x.r.gui_.shell_list(side);
            return list ? query(x,list,x.arg(1),x.arg(2)) : Va(0x8007000e);
        }},
        {S,"Shell_GetImageLists",[](Context& x) -> Va { // (large*, small*), without a reference
            for (Dword i = 0; i < 2; ++i) if (x.arg(i)) x.m.write(x.arg(i),x.r.gui_.shell_list(side_of(x,i)));
            return 1;
        }},

        {L,"QueryInterface",[](Context& x) -> Va { return query(x,x.arg(0),x.arg(1),x.arg(2)); }},
        {L,"AddRef",[](Context& x) -> Va {
            std::lock_guard lock(x.r.core_mutex_);
            const auto refs = x.m.read<Dword>(x.arg(0)+8)+1;
            x.m.write(x.arg(0)+8,refs);
            return refs;
        }},
        {L,"Release",[](Context& x) -> Va { // the shell keeps its own reference
            std::lock_guard lock(x.r.core_mutex_);
            const auto refs = std::max(x.m.read<Dword>(x.arg(0)+8),Dword{2})-1;
            x.m.write(x.arg(0)+8,refs);
            return refs;
        }},
        {L,"Draw",[](Context& x) -> Va { return flat(x,"ImageList_DrawIndirect",{x.arg(1)}); }},
        {L,"GetIcon",[](Context& x) -> Va { // (this, index, flags, icon*)
            if (!x.arg(3)) return e_pointer;
            const auto icon = invoke(x,C,"ImageList_GetIcon",{x.arg(0),x.arg32(1),x.arg32(2)});
            x.m.write(x.arg(3),icon);
            return icon ? 0 : e_invalidarg;
        }},
        {L,"GetImageInfo",[](Context& x) -> Va { return flat(x,"ImageList_GetImageInfo",{x.arg(0),x.arg32(1),x.arg(2)}); }},
        {L,"GetImageRect",[](Context& x) -> Va { // IMAGEINFO ends with the rectangle
            if (!x.arg(2)) return e_pointer;
            const auto info = scratch(x,40);
            if (const auto status = flat(x,"ImageList_GetImageInfo",{x.arg(0),x.arg32(1),info.address})) return status;
            x.m.write(x.arg(2),x.m.read<std::array<Dword,4>>(info.address+24));
            return 0;
        }},
        {L,"GetIconSize",[](Context& x) -> Va { return flat(x,"ImageList_GetIconSize",{x.arg(0),x.arg(1),x.arg(2)}); }},
        {L,"GetOriginalSize",[](Context& x) -> Va { return flat(x,"ImageList_GetIconSize",{x.arg(0),x.arg(3),x.arg(4)}); }},
        {L,"GetImageCount",[](Context& x) -> Va {
            if (!x.arg(1)) return e_pointer;
            x.m.write(x.arg(1),Dword(invoke(x,C,"ImageList_GetImageCount",{x.arg(0)})));
            return 0;
        }},
        {L,"GetBkColor",[](Context& x) -> Va {
            if (!x.arg(1)) return e_pointer;
            x.m.write(x.arg(1),Dword(invoke(x,C,"ImageList_GetBkColor",{x.arg(0)})));
            return 0;
        }},
        {L,"GetItemFlags",[](Context& x) -> Va { // ILIF_ALPHA
            if (!x.arg(2)) return e_pointer;
            if (x.arg32(1) >= Dword(invoke(x,C,"ImageList_GetImageCount",{x.arg(0)}))) return e_invalidarg;
            x.m.write<Dword>(x.arg(2),1);
            return 0;
        }},
        {L,"BeginDrag",[](Context& x) -> Va { return flat(x,"ImageList_BeginDrag",{x.arg(0),x.arg32(1),x.arg32(2),x.arg32(3)}); }},
        {L,"EndDrag",[](Context& x) -> Va { invoke(x,C,"ImageList_EndDrag",{}); return 0; }},
        {L,"DragEnter",[](Context& x) -> Va { return flat(x,"ImageList_DragEnter",{x.arg(1),x.arg32(2),x.arg32(3)}); }},
        {L,"DragLeave",[](Context& x) -> Va { return flat(x,"ImageList_DragLeave",{x.arg(1)}); }},
        {L,"DragMove",[](Context& x) -> Va { return flat(x,"ImageList_DragMove",{x.arg32(1),x.arg32(2)}); }},
        {L,"DragShowNolock",[](Context& x) -> Va { return flat(x,"ImageList_DragShowNolock",{x.arg32(1)}); }},
        // Every image of the system lists is always present.
        {L,"Present",[](Context&) -> Va { return 0; }},
        // Programs cannot change the system image lists.
        {L,"Unsupported",[](Context&) -> Va { return e_notimpl; }},
    };
    return entries;
}

// The object is its own HIMAGELIST: a vtable pointer and a reference count.
Va CoreOps::shell_image_list(Runtime& r, int) {
    constexpr std::string_view methods[]{"QueryInterface","AddRef","Release",
        "Unsupported","Unsupported","Unsupported","Unsupported","Unsupported", // Add .. AddMasked
        "Draw","Unsupported","GetIcon","GetImageInfo","Unsupported","Unsupported","Unsupported", // Remove, Copy, Merge, Clone
        "GetImageRect","GetIconSize","Unsupported","GetImageCount","Unsupported","Unsupported","GetBkColor",
        "BeginDrag","EndDrag","DragEnter","DragLeave","DragMove","Unsupported","DragShowNolock","Unsupported",
        "GetItemFlags","Unsupported",
        "Unsupported","GetOriginalSize","Unsupported","Unsupported","Unsupported","Present","Present","Present", // IImageList2
        "Unsupported","Unsupported","Unsupported","Unsupported"};
    std::array<Va,std::size(methods)> slots;
    for (std::size_t i = 0; i < std::size(methods); ++i) slots[i] = r.register_service(L,methods[i],false);
    const auto base = r.vm_.allocate(16+8*slots.size(),true);
    if (!base) return 0;
    r.memory_.write<Va>(base,base+16);
    r.memory_.write<Va>(base+8,1);
    r.memory_.write(base+16,slots.data(),8*slots.size());
    return base;
}

} // namespace transmute::win64
