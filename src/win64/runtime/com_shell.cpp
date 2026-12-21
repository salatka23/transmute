#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/shell/pidl.hpp"
#include "win64/runtime/shell_icons.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <exception>
#include <set>
#include <utility>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
using String=std::u16string;
using View=std::u16string_view;
using shell_pidl::Bytes;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid item_id{0x1e,0x6d,0x82,0x43,0x18,0xe7,0xee,0x42,0xbc,0x55,0xa1,0xe2,0x61,0xc3,0x7b,0xfe};
constexpr std::string_view prefix="COM.Shell.";
constexpr Word invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002;
constexpr Word no_memory=0x8007000e,fail=0x80004005,not_implemented=0x80004001;
constexpr Word path_name=0x80058000;
constexpr std::string_view exports[]{
    "DragAcceptFiles","DragFinish","DragQueryFileA","DragQueryFileW","DragQueryPoint",
    "SHCreateStdEnumFmtEtc",
    "SHBrowseForFolderA","SHBrowseForFolderW",
    "SHCreateItemFromParsingName","SHCreateItemFromIDList","SHCreateItemFromRelativeName",
    "SHCreateShellItemArrayFromIDLists","SHCreateShellItemArrayFromShellItem",
    "SHGetIDListFromObject","SHParseDisplayName","SHGetNameFromIDList","SHGetPathFromIDListEx",
    "SHGetPathFromIDListW","SHGetPathFromIDListA","ILCreateFromPathW","ILCreateFromPathA",
    "ILGetSize","ILClone","ILFindLastID","ILCombine","ILRemoveLastID","ILIsEqual","ILIsParent","ILFree",
    "ILCloneFirst","ILGetNext","ILFindChild","ILAppendID","ILCreateFromPath","ILSaveToStream",
    "SHGetDesktopFolder","SHGetMalloc","SHBindToParent",
    "SHChangeNotifyRegister","SHChangeNotifyDeregister"
};

String input(Call& c,Va address,bool narrow=false) {
    if (!address) throw FileError(87,"null shell name");
    try { return narrow ? utf16(c.narrow(address,32768)) : c.wide(address,32768); }
    catch (const MemoryFault&) { throw; }
    catch (const FileError&) { throw; }
    catch (const std::runtime_error&) { throw FileError(206,"unterminated shell path"); }
}

String url(View path) {
    constexpr char16_t hex[]=u"0123456789ABCDEF";
    String result=u"file:///";
    for (unsigned char ch : utf8(path)) {
        if (ch=='\\') result.push_back(u'/');
        else if ((ch>='a' && ch<='z') || (ch>='A' && ch<='Z') || (ch>='0' && ch<='9') ||
                 ch=='-' || ch=='_' || ch=='.' || ch=='~' || ch==':') result.push_back(ch);
        else {
            result.push_back(u'%');
            result.push_back(hex[ch>>4]);
            result.push_back(hex[ch&15]);
        }
    }
    return result;
}

// https://learn.microsoft.com/windows/win32/api/shobjidl_core/ne-shobjidl_core-sigdn
std::optional<String> display(View path,Word form) {
    switch (form) {
    case 0: case 0x80018001: case 0x80031001: case 0x8007c001: case 0x80080001: case 0x80094001:
        if (path.size()==3) return form ? String(path) : u"Local Disk (C:)";
        return String(path.substr(path.find_last_of(u'\\')+1));
    case 0x80028000: case 0x8004c000: case path_name: return String(path);
    case 0x80068000: return url(path);
    default: return {};
    }
}

struct Item {
    VirtualMemory& vm;
    String path;
    Va self{};
    Word refs{1};
    Item(VirtualMemory& vm,String path) : vm(vm),path(std::move(path)) {}
    ~Item() { if (self) vm.release(self); }
};
struct Browse {
    Va owner,root,display,title;
    Word flags,padding;
    Va callback,data;
    int image;
    Word reserved;
};
static_assert(sizeof(Browse)==64 && offsetof(Browse,callback)==40 && offsetof(Browse,image)==56);

constexpr Guid shell_folder{0xe6,0x14,0x02,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid shell_folder2{0x8c,0xf6,0xf2,0x93,0x1b,0x1d,0xd3,0x11,0xa3,0x0e,0x00,0xc0,0x4f,0x79,0xab,0xd1};
constexpr Guid enum_id_list{0xf2,0x14,0x02,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};

// An IShellFolder over a filesystem directory. The desktop folder has an
// empty path; its child IDs are absolute lists starting at the drive.
struct Folder {
    VirtualMemory& vm;
    String path;
    bool computer{}; // the Computer namespace folder, whose children are drives
    Va self{};
    Word refs{1};
    Folder(VirtualMemory& vm,String path) : vm(vm),path(std::move(path)) {}
    ~Folder() { if (self) vm.release(self); }
};
// IEnumIDList over child IDs captured when the enumeration began.
struct Enumerator {
    VirtualMemory& vm;
    std::vector<Bytes> children;
    std::size_t next{};
    Va self{};
    Word refs{1};
    explicit Enumerator(VirtualMemory& vm) : vm(vm) {}
    ~Enumerator() { if (self) vm.release(self); }
};

// Number of items in the encoding of a "C:\..." path.
// Items in the absolute list of a path: Computer, the drive, then one per
// component.
std::size_t depth(View path) {
    if (path.size()<=3) return 2;
    return 3+std::count(path.begin()+3,path.end(),u'\\');
}

// The list without its first n items.
Bytes drop_items(const Bytes& bytes,std::size_t n) {
    std::size_t offset=0;
    for (std::size_t i=0;i<n && offset+2<=bytes.size();++i) {
        std::uint16_t size;
        std::memcpy(&size,bytes.data()+offset,2);
        if (!size) break;
        offset+=size;
    }
    return Bytes(bytes.begin()+std::ptrdiff_t(offset),bytes.end());
}
} // namespace

struct Com::Shell {
    Com& owner;
    Files& files;
    std::mutex mutex;
    std::array<Va,8> slots{};
    std::array<Va,20> folder_slots{};
    std::array<Va,7> enum_slots{};
    std::map<Va,std::shared_ptr<Item>> items;
    std::map<Va,std::shared_ptr<Folder>> folders;
    std::map<Va,std::shared_ptr<Enumerator>> enumerators;
    std::set<Word> notifications;
    Word next_notification{1};
    explicit Shell(Com& com) : owner(com),files(*com.files_) {}

    String existing(View path) const {
        // Obtain the canonical case through the same confined descriptor path
        // as GetFinalPathNameByHandle. No native pathname is published.
        const auto file=files.open(path,0,7,3,0x02000000);
        return files.final_name(*file);
    }

    Word attributes(View path) const {
        return shell_icons::identify(files,*owner.registry_,String(path),0,0,{}).attributes;
    }

    Va output(Memory& m,const Bytes& bytes,Va out=0) {
        std::lock_guard lock(owner.native_mutex_);
        const auto storage=owner.resize_task(m,0,bytes.size());
        if (!storage) throw std::bad_alloc();
        try {
            m.write(storage,bytes.data(),bytes.size());
            if (out) m.write(out,storage);
            return out ? 0 : storage;
        } catch (...) {
            owner.resize_task(m,storage,0);
            throw;
        }
    }

    Word name(Memory& m,View path,Word form,Va out) {
        if (!out) return bad_pointer;
        m.write<Va>(out,0);
        const auto value=display(path,form);
        return value ? Word(owner.task_string(m,out,*value)) : invalid;
    }

    Word publish(Memory& m,String path,const Guid& iid,Va out) {
        if (iid!=unknown && iid!=item_id) return no_interface;
        auto object=std::make_shared<Item>(owner.vm_,std::move(path));
        const auto address=object->self=owner.vm_.allocate(8+sizeof(slots));
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,slots);
        if (!items.emplace(address,object).second) return no_memory;
        try { m.write(out,address); }
        catch (...) { items.erase(address); throw; }
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/shobjidl_core/nn-shobjidl_core-ishellitem
    Word invoke(Call& c,unsigned slot) {
        auto& m=c.memory;
        const auto it=items.find(c.arg(0));
        if (it==items.end()) return invalid;
        const auto item=it->second;
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=item_id) return no_interface;
            m.write(c.arg(2),item->self);
            ++item->refs;
            return 0;
        }
        case 1: return ++item->refs;
        case 2:
            if (!--item->refs) items.erase(it);
            return item->refs;
        case 3: // BindToHandler
            if (!c.arg(4)) return bad_pointer;
            m.write<Va>(c.arg(4),0);
            return 0x800401e5; // MK_E_NOOBJECT
        case 4: {
            if (!c.arg(1)) return bad_pointer;
            m.write<Va>(c.arg(1),0);
            if (item->path.size()<=3) return fail;
            const auto end=std::max<std::size_t>(3,item->path.find_last_of(u'\\'));
            return publish(m,item->path.substr(0,end),item_id,c.arg(1));
        }
        case 5: return name(m,item->path,Word(c.arg(1)),c.arg(2));
        case 6: {
            if (!c.arg(2)) return bad_pointer;
            const auto mask=Word(c.arg(1)),value=attributes(item->path)&mask;
            m.write(c.arg(2),value);
            return value==mask ? 0u : 1u;
        }
        case 7: {
            if (!c.arg(3)) return bad_pointer;
            const auto other=items.find(c.arg(1));
            if (other==items.end()) return invalid;
            const auto flags=Word(c.arg(2));
            if (flags&~0xb0000000u) return invalid;
            const auto key=[&](View path) {
                return (flags&0x90000000u) ? fold_case(path) : fold_case(*display(path,0));
            };
            const auto left=key(item->path),right=key(other->second->path);
            m.write<int>(c.arg(3),(left>right)-(left<right));
            return left==right ? 0u : 1u;
        }
        default: return invalid;
        }
    }

    template<class T,std::size_t N>
    Word place(Memory& m,std::map<Va,std::shared_ptr<T>>& table,std::shared_ptr<T> object,
               const std::array<Va,N>& vtable,Va out) {
        const auto address=object->self=owner.vm_.allocate(8+sizeof(vtable));
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,vtable);
        if (!table.emplace(address,object).second) return no_memory;
        try { m.write(out,address); }
        catch (...) { table.erase(address); throw; }
        return 0;
    }

    Word publish_folder(Memory& m,String path,Va out,bool computer=false) {
        auto folder=std::make_shared<Folder>(owner.vm_,std::move(path));
        folder->computer=computer;
        return place(m,folders,folder,folder_slots,out);
    }

    // File system items answer any request that names one of their
    // attributes with the requested ones plus the cheap set (copy, link,
    // storage, property sheet, drop target, storage and file system
    // ancestry, folder and file system). Move and delete go together.
    static Word answer(Word actual,Word mask) {
        constexpr Word cheap=0x7080014du, known=0x00450000u;
        if (!(mask&(actual|known))) return 0;
        Word result=(cheap|mask)&actual;
        if (mask&0x22) result|=actual&0x22;
        return result;
    }

    static bool computer_item(const shell_pidl::List& list) {
        return list.count==1 && list.bytes.size()==sizeof(shell_pidl::computer)+2 &&
            std::equal(std::begin(shell_pidl::computer),std::end(shell_pidl::computer),list.bytes.begin());
    }

    static String computer_name(Word flags) {
        // SHGDN_FORPARSING names a namespace folder by its CLSID.
        return (flags&0x8000) ? String(u"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") : String(u"This PC");
    }
    // Rename, delete, property sheet, drop target, file system ancestor, folder
    // and subfolders.
    static constexpr Word computer_attributes=0xb0000170u;

    // The path a child ID names inside a folder.
    std::optional<String> child(const Folder& folder,const shell_pidl::List& list) {
        if (folder.path.empty()) return shell_pidl::path(list);
        String result=folder.path;
        const auto end=list.bytes.size()-2;
        for (std::size_t offset=0;offset<end;) {
            shell_pidl::Header item;
            if (end-offset<sizeof(item)) return {};
            std::memcpy(&item,list.bytes.data()+offset,sizeof(item));
            if (item.size<=sizeof(item) || item.size>end-offset || !shell_pidl::ours(item.tag) || item.version!=2 ||
                item.kind!=2 || item.size%2) return {};
            String name((item.size-sizeof(item))/2,u'\0');
            std::memcpy(name.data(),list.bytes.data()+offset+sizeof(item),item.size-sizeof(item));
            if (name.empty() || name==u"." || name==u".." || name.find_first_of(u"\\/:")!=name.npos) return {};
            if (!result.ends_with(u'\\')) result+=u'\\';
            result+=name;
            offset+=item.size;
        }
        return result;
    }

    // The ID of a path relative to a folder.
    Bytes relative(const Folder& folder,View path) {
        const auto bytes=shell_pidl::encode(path);
        if (folder.computer) return drop_items(bytes,1);
        return folder.path.empty() ? bytes : drop_items(bytes,depth(folder.path));
    }

    String folder_name(const Folder& folder,View path,Word flags) {
        // SHGDN_INFOLDER 1, SHGDN_FORPARSING 0x8000.
        if (path.empty()) return (flags&0x8000) && !(flags&1) ? shell_folders::legacy(0) : String(u"Desktop");
        if ((flags&0x8000) && !(flags&1)) return String(path);
        if (flags&0x8000) return path.size()<=3 ? String(path) : String(path.substr(path.find_last_of(u'\\')+1));
        (void)folder;
        return *display(path,0);
    }

    // https://learn.microsoft.com/windows/win32/api/shobjidl_core/nn-shobjidl_core-ishellfolder
    Word folder_invoke(Call& c,unsigned slot) {
        auto& m=c.memory;
        const auto it=folders.find(c.arg(0));
        if (it==folders.end()) return invalid;
        const auto folder=it->second;
        auto list=[&](Va id) { return shell_pidl::read(m,id); };
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=shell_folder && iid!=shell_folder2) return no_interface;
            m.write(c.arg(2),folder->self);
            ++folder->refs;
            return 0;
        }
        case 1: return ++folder->refs;
        case 2:
            if (!--folder->refs) folders.erase(it);
            return folder->refs;
        case 3: { // ParseDisplayName(hwnd, bind context, name, eaten*, id*, attributes*)
            if (!c.arg(5)) return invalid;
            m.write<Va>(c.arg(5),0);
            if (!c.arg(3)) return invalid;
            const auto text=input(c,c.arg(3));
            if (text.empty()) {
                // An empty display name is the folder itself.
                if (!folder->path.empty()) return invalid;
                if (c.arg(4)) m.write<Word>(c.arg(4),0);
                return output(m,Bytes(2),c.arg(5));
            }
            const bool rooted=text.size()>1 && text[1]==u':';
            if (folder->path.empty() && !folder->computer && text.starts_with(u"::")) {
                // The desktop parses "::{CLSID}" for its namespace children.
                if (fold_case(text)!=u"::{20d04fe0-3aea-1069-a2d8-08002b30309d}") return 0x80070002u;
                Bytes computer(std::begin(shell_pidl::computer),std::end(shell_pidl::computer));
                computer.resize(computer.size()+2);
                if (c.arg(4)) m.write<Word>(c.arg(4),Word(text.size()));
                if (c.arg(6)) m.write<Word>(c.arg(6),m.read<Word>(c.arg(6)) ? computer_attributes|4 : 0);
                return output(m,computer,c.arg(5));
            }
            // A drive name needs its root separator: "C:name" and "C:/" are
            // not desktop display names. Other names are relative to the
            // desktop directory.
            if (rooted && (text.size()<3 || text[2]!=u'\\')) return invalid;
            if (folder->computer && !rooted) return invalid;
            const auto base_path=folder->path.empty() ? shell_folders::legacy(0) : folder->path;
            String full=rooted ? text : base_path+(base_path.ends_with(u'\\') ? u"" : u"\\")+text;
            try { full=existing(files.absolute(full)); }
            catch (const FileError& e) {
                if (e.code==3) throw FileError(2,"shell name not found");
                throw;
            }
            if (!folder->path.empty()) {
                const auto base=fold_case(folder->path.ends_with(u'\\') ? folder->path : folder->path+u"\\");
                if (!fold_case(full).starts_with(base)) return invalid;
            }
            if (c.arg(4)) m.write<Word>(c.arg(4),Word(text.size()));
            if (c.arg(6)) m.write<Word>(c.arg(6),full.size()<=3 ? attributes(full)&m.read<Word>(c.arg(6)) :
                answer(attributes(full),m.read<Word>(c.arg(6))));
            return output(m,relative(*folder,full),c.arg(5));
        }
        case 4: { // EnumObjects(hwnd, flags, enumerator*)
            if (!c.arg(3)) return invalid;
            m.write<Va>(c.arg(3),0);
            const auto flags=Word(c.arg(2));
            auto list_of=std::make_shared<Enumerator>(owner.vm_);
            if (folder->computer) {
                if (flags&0x20) list_of->children.push_back(relative(*folder,u"C:\\"));
            } else if (folder->path.empty()) {
                if (flags&0x20) {
                    Bytes computer(std::begin(shell_pidl::computer),std::end(shell_pidl::computer));
                    computer.resize(computer.size()+2);
                    list_of->children.push_back(std::move(computer));
                }
            } else {
                const auto base=folder->path.ends_with(u'\\') ? folder->path : folder->path+u"\\";
                for (const auto& entry : files.find(base+u"*")) {
                    if (entry.name==u"." || entry.name==u"..") continue;
                    const bool directory=entry.attributes&16;
                    if ((entry.attributes&2) && !(flags&0x80)) continue;
                    if (directory ? !(flags&0x20) : !(flags&0x40)) continue;
                    list_of->children.push_back(relative(*folder,base+entry.name));
                }
            }
            const auto status=place(m,enumerators,list_of,enum_slots,c.arg(3));
            if (status) return status;
            return list_of->children.empty() ? 1u : 0u;
        }
        case 5: { // BindToObject(id, bind context, iid, object*)
            if (!c.arg(4)) return invalid;
            m.write<Va>(c.arg(4),0);
            const auto iid=m.read<Guid>(c.arg(3));
            const auto ids=list(c.arg(1));
            if (!ids.count) return invalid;
            if (iid!=unknown && iid!=shell_folder && iid!=shell_folder2) return no_interface;
            if (folder->path.empty() && !folder->computer && computer_item(ids))
                return publish_folder(m,String(),c.arg(4),true);
            const auto path=child(*folder,ids);
            if (!path || path->empty()) return invalid;
            const auto full=existing(*path);
            // Only folders bind as shell folders; a file is not found.
            if (!(files.info(full).attributes&16)) return 0x80070002u;
            return publish_folder(m,full,c.arg(4));
        }
        case 12: { // SetNameOf(hwnd, id, name, flags, new id*)
            if (c.arg(5)) m.write<Va>(c.arg(5),0);
            if (!c.arg(3)) return invalid;
            const auto ids=list(c.arg(2));
            if (ids.count!=1 && !folder->path.empty()) return invalid;
            const auto path=child(*folder,ids);
            if (!path || path->size()<=3) return invalid;
            const auto text=input(c,c.arg(3));
            // A name with a path in it is refused as a cancelled operation.
            if (text.find_first_of(u"\\/:")!=text.npos) return 0x800704c7u;
            if (text.empty() || text.find_first_of(u"*?\"<>|")!=text.npos) return invalid;
            const auto parent=path->substr(0,path->find_last_of(u'\\'));
            const auto target=(parent.size()==2 ? parent+u"\\" : parent+u"\\")+text;
            files.move(existing(*path),target);
            if (c.arg(5)) return output(m,relative(*folder,existing(target)),c.arg(5));
            return 0;
        }
        case 6: case 10: { // BindToStorage, GetUIObjectOf
            const auto out=c.arg(slot==6 ? 4 : 6);
            if (out) m.write<Va>(out,0);
            return not_implemented;
        }
        case 7: { // CompareIDs(column, id, id)
            auto resolve=[&](Va id) -> std::optional<String> {
                const auto ids=list(id);
                // Computer sorts ahead of every path on the desktop.
                if (folder->path.empty() && !folder->computer && computer_item(ids)) return String();
                return child(*folder,ids);
            };
            const auto a=resolve(c.arg(2)),b=resolve(c.arg(3));
            if (!a || !b) return invalid;
            // Folders sort before files, then by name.
            auto folder_of=[&](const String& path) {
                if (path.empty()) return true;
                try { return (files.info(path).attributes&16)!=0; } catch (const FileError&) { return false; }
            };
            const bool fa=folder_of(*a),fb=folder_of(*b);
            const auto left=fold_case(*a),right=fold_case(*b);
            const int order=fa!=fb ? (fa ? -1 : 1) : (left>right)-(left<right);
            return Word(std::uint16_t(order));
        }
        case 8: // CreateViewObject(hwnd, iid, object*)
            if (c.arg(3)) m.write<Va>(c.arg(3),0);
            return no_interface;
        case 9: { // GetAttributesOf(count, ids, in/out*)
            if (!c.arg(3)) return invalid;
            const auto mask=m.read<Word>(c.arg(3));
            const auto count=Word(c.arg(1));
            const bool desktop=folder->path.empty() && !folder->computer;
            // The desktop answers for itself with no IDs or one empty ID, and
            // reports only the requested attributes. SFGAO_FILESYSTEM,
            // STORAGE, STORAGEANCESTOR, FILESYSANCESTOR, FOLDER, HASSUBFOLDER
            // and HASPROPSHEET.
            if (desktop && (!count || (count==1 && !list(m.read<Va>(c.arg(2))).count))) {
                m.write<Word>(c.arg(3),mask&0xf0800048u);
                return 0;
            }
            if (folder->computer && !count) {
                m.write<Word>(c.arg(3),mask&computer_attributes);
                return 0;
            }
            Word combined=~0u;
            bool drive=false; // drives report only the requested attributes
            if (!count) combined=attributes(folder->path);
            for (Word i=0;i<count;++i) {
                const auto ids=list(m.read<Va>(c.arg(2)+8*i));
                if (!ids.count) return invalid;
                if (desktop && computer_item(ids)) {
                    combined&=computer_attributes|4; // and SFGAO_CANLINK
                    continue;
                }
                const auto path=child(*folder,ids);
                if (!path) return invalid;
                drive=drive || path->size()<=3;
                combined&=attributes(*path);
            }
            if (drive) {
                m.write<Word>(c.arg(3),mask&combined);
                return 0;
            }
            // Several items share only copy, link, property sheet, drop
            // target and file system, plus move, rename and delete together.
            if (count>1) combined&=0x40000145u|((mask&0x32) ? 0x32u : 0u);
            m.write<Word>(c.arg(3),count>1 ? combined : answer(combined,mask));
            return 0;
        }
        case 11: { // GetDisplayNameOf(id, flags, STRRET*)
            if (!c.arg(3)) return invalid;
            const auto ids=list(c.arg(1));
            if ((!ids.count && folder->computer) || (folder->path.empty() && !folder->computer && computer_item(ids))) {
                m.write<Word>(c.arg(3),0); // STRRET_WSTR
                return Word(owner.task_string(m,c.arg(3)+8,computer_name(Word(c.arg(2)))));
            }
            const auto path=ids.count ? child(*folder,ids) : std::optional<String>(folder->path);
            if (!path) return invalid;
            m.write<Word>(c.arg(3),0); // STRRET_WSTR
            return Word(owner.task_string(m,c.arg(3)+8,folder_name(*folder,*path,Word(c.arg(2)))));
        }
        default: return not_implemented; // IShellFolder2
        }
    }

    // https://learn.microsoft.com/windows/win32/api/shobjidl_core/nn-shobjidl_core-ienumidlist
    Word enum_invoke(Call& c,unsigned slot) {
        auto& m=c.memory;
        const auto it=enumerators.find(c.arg(0));
        if (it==enumerators.end()) return invalid;
        const auto list_of=it->second;
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=enum_id_list) return no_interface;
            m.write(c.arg(2),list_of->self);
            ++list_of->refs;
            return 0;
        }
        case 1: return ++list_of->refs;
        case 2:
            if (!--list_of->refs) enumerators.erase(it);
            return list_of->refs;
        case 3: { // Next(count, ids, fetched*)
            const auto wanted=Word(c.arg(1));
            if (!c.arg(2) || (wanted>1 && !c.arg(3))) return invalid;
            Word fetched=0;
            while (fetched<wanted && list_of->next<list_of->children.size()) {
                const auto id=output(m,list_of->children[list_of->next]);
                m.write<Va>(c.arg(2)+8*fetched,id);
                ++list_of->next;
                ++fetched;
            }
            if (c.arg(3)) m.write<Word>(c.arg(3),fetched);
            // File system enumerators report S_OK for a partial batch and
            // S_FALSE only once nothing is left.
            return fetched ? 0u : 1u;
        }
        case 4: { // Skip(count)
            const auto skip=std::min<std::size_t>(Word(c.arg(1)),list_of->children.size()-list_of->next);
            list_of->next+=skip;
            return skip==Word(c.arg(1)) ? 0u : 1u;
        }
        case 5: list_of->next=0; return 0;
        case 6: { // Clone(enumerator*)
            if (!c.arg(1)) return invalid;
            auto copy=std::make_shared<Enumerator>(owner.vm_);
            copy->children=list_of->children;
            copy->next=list_of->next;
            return place(m,enumerators,copy,enum_slots,c.arg(1));
        }
        default: return not_implemented;
        }
    }

    Va list(std::string_view api,Call& c) {
        auto& m=c.memory;
        const auto address=c.arg(0);
        if (api=="ILFree") return owner.allocator("CoTaskMemFree",c);
        if (api=="ILGetNext") {
            // The item after the first, or null at the end of the list.
            if (!address) return 0;
            const auto size=m.read<std::uint16_t>(address);
            if (!size) return 0;
            return m.read<std::uint16_t>(address+size) ? address+size : 0;
        }
        if (api=="ILAppendID") {
            // https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-ilappendid
            // Returns a new list and frees the original one.
            const auto item=c.arg(1);
            if (!item) return 0;
            const auto size=m.read<std::uint16_t>(item);
            if (size<2) return 0;
            std::vector<std::uint8_t> id(size);
            m.read(item,id.data(),size);
            std::vector<std::uint8_t> bytes{0,0};
            if (address) bytes=shell_pidl::read(m,address).bytes;
            if (c.arg(2)) bytes.insert(bytes.end()-2,id.begin(),id.end());
            else bytes.insert(bytes.begin(),id.begin(),id.end());
            const auto result=output(m,bytes);
            if (result && address) {
                const std::array<Va,1> args{address};
                Call nested(m,args);
                owner.allocator("CoTaskMemFree",nested);
            }
            return result;
        }
        if (api=="ILCreateFromPathW" || api=="ILCreateFromPathA" || api=="ILCreateFromPath") {
            if (!address) return 0;
            const auto path=existing(input(c,address,api.back()=='A'));
            return output(m,shell_pidl::encode(path));
        }
        if (api=="ILCombine" && (!address || !c.arg(1))) {
            const auto single=address ? address : c.arg(1);
            return single ? output(m,shell_pidl::read(m,single).bytes) : 0;
        }
        if (!address) return 0;
        auto left=shell_pidl::read(m,address);
        if (api=="ILClone") return output(m,left.bytes);
        if (api=="ILCloneFirst") {
            const auto size=m.read<std::uint16_t>(address);
            std::vector<std::uint8_t> first(std::size_t(size)+2);
            if (size) m.read(address,first.data(),size);
            return output(m,first);
        }
        if (api=="ILSaveToStream") {
            // A 16-bit byte count, then the list with its terminator.
            const auto stream=address;
            const auto list=shell_pidl::read(m,c.arg(1));
            const auto table=m.read<Va>(stream);
            const auto write=m.read<Va>(table+4*8);
            const auto buffer=owner.vm_.allocate(list.bytes.size()+2);
            if (!buffer) return no_memory;
            m.write<std::uint16_t>(buffer,std::uint16_t(list.bytes.size()));
            m.write(buffer+2,list.bytes.data(),list.bytes.size());
            const std::array<Va,4> args{stream,buffer,list.bytes.size()+2,0};
            const auto hr=c.callback(write,args);
            owner.vm_.release(buffer);
            return hr;
        }
        if (api=="ILGetSize") return left.bytes.size();
        if (api=="ILFindLastID") return address+left.last;
        if (api=="ILRemoveLastID") {
            if (!left.count) return 0;
            m.write<std::uint16_t>(address+left.last,0);
            return 1;
        }
        const auto right=shell_pidl::read(m,c.arg(1));
        if (api=="ILCombine") {
            if (left.count+right.count>shell_pidl::max_segments ||
                left.bytes.size()+right.bytes.size()-2>shell_pidl::max_bytes) return 0;
            left.bytes.resize(left.bytes.size()-2);
            left.bytes.insert(left.bytes.end(),right.bytes.begin(),right.bytes.end());
            return output(m,left.bytes);
        }
        if (api=="ILIsEqual") {
            if (left.bytes==right.bytes) return 1;
            const auto a=shell_pidl::path(left),b=shell_pidl::path(right);
            return a && b && fold_case(*a)==fold_case(*b);
        }
        if (api=="ILFindChild") {
            if (!left.count) return c.arg(1);
            if (left.count>=right.count || !std::equal(left.bytes.begin(),left.bytes.end()-2,right.bytes.begin())) return 0;
            return c.arg(1)+left.bytes.size()-2;
        }
        if (api=="ILIsParent") {
            if (left.count>=right.count || (Word(c.arg(2)) && right.count!=left.count+1)) return 0;
            if (left.bytes.size()>right.bytes.size()) return 0;
            return std::equal(left.bytes.begin(),left.bytes.end()-2,right.bytes.begin());
        }
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-shbrowseforfolderw
    // A BFFM_SELCHANGED PIDL is borrowed for one callback. The returned
    // selection has a separate task-allocator lifetime. Neither pointer
    // contains a Darwin descriptor or address.
    Va browse(Call& c,bool ansi) {
        const auto address=c.arg(0);
        if (!address) return 0;
        auto& m=c.memory;
        const auto request=m.read<Browse>(address);
        if (request.flags&(0x1000|0x2000)) return 0; // computer and printer namespaces
        const auto root=request.root ? existing(shell_pidl::path(m,request.root)) : String(u"C:\\");
        if (!(files.info(root).attributes&16)) return 0;
        const auto boundary=fold_case(root.ends_with(u'\\') ? root : root+u"\\");
        const auto resolve=[&](View selection) {
            if (selection.empty()) throw FileError(87,"empty folder selection");
            const bool rooted=selection.starts_with(u'\\') || selection.starts_with(u'/') ||
                              (selection.size()>1 && selection[1]==u':');
            auto path=files.absolute(rooted ? String(selection) : root+u"\\"+String(selection));
            const auto key=fold_case(path);
            if (key!=fold_case(root) && !key.starts_with(boundary)) throw FileError(5,"selection outside folder root");
            path=existing(path);
            if (!(files.info(path).attributes&16) && ((request.flags&1) || !(request.flags&0x4000)))
                throw FileError(267,"folder required");
            return path;
        };
        Gui::FolderHooks hooks;
        std::exception_ptr deferred;
        hooks.selection=[&](bool narrow,bool by_name,Va value) -> std::optional<String> {
            try { return resolve(by_name ? input(c,value,narrow) : shell_pidl::path(m,value)); }
            catch (const FileError&) { return {}; }
            catch (const MemoryFault&) { return {}; }
        };
        hooks.notify=[&](Va hwnd,bool changed,View selected) {
            if (deferred) return;
            Va temporary{};
            try {
                if (changed) {
                    try { temporary=output(m,shell_pidl::encode(resolve(selected))); }
                    catch (const FileError&) { return; }
                }
                const std::array<Va,4> args{hwnd,changed ? 2u : 1u,temporary,request.data};
                c.callback(request.callback,args);
            } catch (...) {
                // Let the virtual picker restore focus and destroy its child
                // controls before unwinding through guest callback frames.
                deferred=std::current_exception();
            }
            if (temporary) {
                std::lock_guard lock(owner.native_mutex_);
                owner.resize_task(m,temporary,0);
            }
        };
        auto field=root;
        const auto title=request.title ? input(c,request.title,ansi) : String(u"Browse for Folder");
        const auto choice=owner.gui_.choose_path(c,request.owner,title,u"OK",field,{},
                                                 request.callback ? &hooks : nullptr);
        if (deferred) std::rethrow_exception(deferred);
        if (choice!=1) return 0;
        const auto path=resolve(field);
        const auto info=shell_icons::identify(files,*owner.registry_,path,0,0,{});
        if (request.display) {
            if (ansi) {
                const auto narrow=utf8(info.display_name);
                if (narrow.size()>=260) return 0;
                m.write(request.display,narrow.c_str(),narrow.size()+1);
            } else {
                if (info.display_name.size()>=260) return 0;
                m.write(request.display,info.display_name.c_str(),2*(info.display_name.size()+1));
            }
        }
        m.write<int>(address+offsetof(Browse,image),int(info.glyph));
        return output(m,shell_pidl::encode(path));
    }

    Va call(std::string_view api,Call& c) {
        auto& m=c.memory;
        if (api.starts_with("SHBrowseForFolder")) return browse(c,api.ends_with('A'));
        std::lock_guard lock(mutex);
        if (api.starts_with(prefix)) {
            api.remove_prefix(prefix.size());
            const char kind=!api.empty() && (api[0]=='F' || api[0]=='E') ? api[0] : 0;
            if (kind) api.remove_prefix(1);
            unsigned slot{};
            const auto parsed=std::from_chars(api.data(),api.data()+api.size(),slot);
            if (parsed.ec!=std::errc{} || parsed.ptr!=api.data()+api.size()) return invalid;
            if (kind=='F') return folder_invoke(c,slot);
            if (kind=='E') return enum_invoke(c,slot);
            return invoke(c,slot);
        }
        if (api=="SHGetDesktopFolder") {
            if (!c.arg(0)) return invalid;
            m.write<Va>(c.arg(0),0);
            return publish_folder(m,String(),c.arg(0));
        }
        // https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-shbindtoparent
        // The last item of an absolute ID is relative to the folder above it.
        if (api=="SHBindToParent") {
            if (!c.arg(2)) return invalid;
            m.write<Va>(c.arg(2),0);
            if (c.arg(3)) m.write<Va>(c.arg(3),0);
            if (!c.arg(0) || !c.arg(1)) return invalid;
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=shell_folder && iid!=shell_folder2) return no_interface;
            const auto ids=shell_pidl::read(m,c.arg(0));
            String parent;
            bool computer=false; // the parent of a drive
            if (ids.count>1) {
                const auto path=shell_pidl::path(ids);
                if (!path) return invalid;
                const auto end=path->find_last_of(u'\\');
                computer=path->size()<=3;
                if (!computer) parent=end<=2 ? path->substr(0,3) : path->substr(0,end);
            }
            if (const auto status=publish_folder(m,std::move(parent),c.arg(2),computer)) return status;
            if (c.arg(3)) m.write<Va>(c.arg(3),c.arg(0)+ids.last);
            return 0;
        }
        // https://learn.microsoft.com/windows/win32/api/shlobj_core/nf-shlobj_core-shchangenotifyregister
        // The guest shell never originates change events, so a registration
        // only needs a distinct identifier until it is removed.
        if (api=="SHChangeNotifyRegister") {
            const auto entries=Word(c.arg(4));
            if (!c.arg(0) || !entries || !c.arg(5)) return 0;
            const auto id=next_notification++;
            notifications.insert(id);
            return id;
        }
        if (api=="SHChangeNotifyDeregister") return notifications.erase(Word(c.arg(0)))!=0;
        if (api.starts_with("IL")) return list(api,c);
        if (api.starts_with("SHGetPathFromIDList")) {
            if (!c.arg(0) || !c.arg(1)) return 0;
            const auto ex=api.ends_with("Ex");
            if (ex && Word(c.arg(3))) return 0;
            const auto capacity=ex ? Word(c.arg(2)) : 260;
            const auto path=files.absolute(shell_pidl::path(m,c.arg(0)));
            if (api.ends_with('A')) {
                const auto narrow=utf8(path);
                if (narrow.size()>=capacity) return 0;
                m.write(c.arg(1),narrow.c_str(),narrow.size()+1);
            } else {
                if (path.size()>=capacity) return 0;
                m.write(c.arg(1),path.c_str(),(path.size()+1)*2);
            }
            return 1;
        }
        if (api=="SHGetIDListFromObject") {
            if (!c.arg(1)) return bad_pointer;
            m.write<Va>(c.arg(1),0);
            const auto it=items.find(c.arg(0));
            if (it==items.end()) return no_interface;
            return output(m,shell_pidl::encode(it->second->path),c.arg(1));
        }
        if (api=="SHGetNameFromIDList") {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            return name(m,files.absolute(shell_pidl::path(m,c.arg(0))),Word(c.arg(1)),c.arg(2));
        }
        if (api=="SHParseDisplayName") {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            // The bind context only carries parsing hints.
            const auto text=input(c,c.arg(0));
            if (text.empty()) {
                if (c.arg(4)) m.write<Word>(c.arg(4),0);
                return output(m,Bytes(2),c.arg(2));
            }
            if (fold_case(text)==u"::{20d04fe0-3aea-1069-a2d8-08002b30309d}") {
                Bytes computer(std::begin(shell_pidl::computer),std::end(shell_pidl::computer));
                computer.resize(computer.size()+2);
                if (c.arg(4)) m.write<Word>(c.arg(4),computer_attributes&Word(c.arg(3)));
                return output(m,computer,c.arg(2));
            }
            const auto path=existing(input(c,c.arg(0)));
            if (c.arg(4)) m.write(c.arg(4),attributes(path)&Word(c.arg(3)));
            return output(m,shell_pidl::encode(path),c.arg(2));
        }
        const auto relative=api=="SHCreateItemFromRelativeName",from_id=api=="SHCreateItemFromIDList";
        const auto out=c.arg(relative ? 4 : from_id ? 2 : 3);
        if (!out) return bad_pointer;
        m.write<Va>(out,0);
        if (!from_id && c.arg(relative ? 2 : 1)) return not_implemented;
        const auto iid=m.read<Guid>(c.arg(relative ? 3 : from_id ? 1 : 2));
        if (from_id) return publish(m,existing(shell_pidl::path(m,c.arg(0))),iid,out);
        if (relative) {
            const auto parent=items.find(c.arg(0));
            if (parent==items.end()) return invalid;
            const auto& base=parent->second->path;
            const auto tail=input(c,c.arg(1));
            if (tail.empty() || tail.find_first_of(u"\\/")==0 || tail.find(u':')!=tail.npos) return invalid;
            auto directory=base;
            if (!directory.ends_with(u'\\')) directory+=u'\\';
            const auto path=files.absolute(directory+tail);
            if (!fold_case(path).starts_with(fold_case(directory))) return invalid;
            return publish(m,existing(path),iid,out);
        }
        return publish(m,existing(input(c,c.arg(0))),iid,out);
    }
};

bool Com::shell_supports(std::string_view name) {
    return std::ranges::find(exports,name)!=std::end(exports);
}

void Com::bind_shell(const RegisterService& service) {
    if (!files_ || !registry_) return;
    shell_=std::make_shared<Shell>(*this);
    for (unsigned i=0;i<shell_->slots.size();++i)
        shell_->slots[i]=service(std::string(prefix)+std::to_string(i));
    for (unsigned i=0;i<shell_->folder_slots.size();++i)
        shell_->folder_slots[i]=service(std::string(prefix)+"F"+std::to_string(i));
    for (unsigned i=0;i<shell_->enum_slots.size();++i)
        shell_->enum_slots[i]=service(std::string(prefix)+"E"+std::to_string(i));
    bind_dialogs(service);
    bind_operations(service);
}

std::optional<std::u16string> Com::item_path(Va item) {
    std::lock_guard lock(shell_->mutex);
    const auto it=shell_->items.find(item);
    if (it==shell_->items.end()) return {};
    return it->second->path;
}

unsigned Com::create_item(Memory& memory,std::u16string path,Va out) {
    if (!out) return bad_pointer;
    memory.write<Va>(out,0);
    std::lock_guard lock(shell_->mutex);
    return shell_->publish(memory,std::move(path),item_id,out);
}

void Com::drop_item(Memory& memory,Va item) {
    std::lock_guard lock(shell_->mutex);
    const std::array args{item};
    Call release(memory,args);
    shell_->invoke(release,2);
}

unsigned Com::item_attributes(std::u16string_view path) { return shell_->attributes(path); }

std::optional<Va> Com::shell(std::string_view name,Call& c) {
    if (name=="SHCreateShellItemArrayFromIDLists" || name=="SHCreateShellItemArrayFromShellItem")
        return dialog_call(name,c);
    if (name.starts_with("Drag") && shell_supports(name)) return drop_files(name,c);
    if (name=="SHGetMalloc") {
        // The shell allocator is the task allocator (CoGetMalloc(MEMCTX_TASK)).
        const std::array<Va,2> args{1,c.arg(0)};
        Call task(c.memory,args);
        try { return allocator("CoGetMalloc",task); }
        catch (const MemoryFault&) { return bad_pointer; }
    }
    if (name=="SHCreateStdEnumFmtEtc") return clipboard_call(name,c,0);
    if (!name.starts_with(prefix) && !shell_supports(name)) return std::nullopt;
    const auto simple=name.starts_with("IL") || name.starts_with("SHGetPathFromIDList") ||
                      name.starts_with("SHBrowseForFolder") || name.starts_with("SHChangeNotify");
    if (!shell_) return simple ? 0u : not_implemented;
    try { return shell_->call(name,c); }
    catch (const MemoryFault&) { return simple ? 0u : bad_pointer; }
    catch (const FileError& e) { return simple ? 0u : 0x80070000u|e.code; }
    catch (const std::bad_alloc&) { return simple ? 0u : no_memory; }
}

} // namespace transmute::win64
