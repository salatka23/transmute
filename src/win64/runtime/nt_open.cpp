#include "win64/runtime/nt_open.hpp"

#include "win64/abi/call.hpp"

#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

const std::byte* direct_read(const Memory& memory, Va address, Va size) noexcept {
    if (memory.ordered()) return nullptr;
    const auto view = memory.flat();
    if (!view.base || !size || address >= flat_span || size > flat_span - address) return nullptr;
    const auto last = (address + size - 1) / page_size;
    for (auto page = address / page_size; page <= last; ++page)
        if ((__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & fast_read) != fast_read) return nullptr;
    return view.base + address;
}
using Word=std::uint32_t;
constexpr Word bad_memory=0xc0000005,bad_handle=0xc0000008,invalid=0xc000000d,
    denied=0xc0000022,bad_name=0xc0000033,missing=0xc0000034,collision=0xc0000035,
    path_missing=0xc000003a,bad_path=0xc000003b,sharing=0xc0000043,
    is_directory=0xc00000ba,unsupported=0xc00000bb,not_directory=0xc0000103;
constexpr Word directory=1,sync_alert=16,sync_nonalert=32,non_directory=64,delete_on_close=0x1000;
constexpr Word synchronize=0x100000,remove_access=0x10000;
constexpr Word sync_bits=sync_alert|sync_nonalert;
constexpr Word created=2,opened=1,overwritten=3,superseded=0;
using Status = NtObjectError;

Word ntstatus(Word error,bool regular) {
    switch (error) {
    case 2: return missing;
    case 3: return path_missing;
    case 4: return 0xc000011f; // STATUS_TOO_MANY_OPENED_FILES
    case 5: return denied;
    case 6: return bad_handle;
    case 8: return 0xc0000017;
    case 15: return 0xc000000e;
    case 32: return sharing;
    case 50: return unsupported;
    case 80: case 183: return collision;
    case 112: return 0xc000007f;
    case 123: case 1113: return bad_name;
    case 206: return 0xc0000106;
    case 267: return regular ? is_directory : not_directory;
    case 303: return 0xc0000056; // STATUS_DELETE_PENDING
    case 998: return bad_memory;
    case 1224: return 0xc0000243;
    default: return error >= 0xc0000000 ? error : invalid; // some errors have only a native form
    }
}

void object_path(std::u16string& path,bool relative) {
    std::u16string_view name(path);
    if (name.find(u'/')!=name.npos) throw Status{bad_path};
    if (relative) {
        if (name.front()==u'\\' || name.find(u':')!=name.npos) throw Status{bad_path};
    } else {
        if (name.front()!=u'\\') throw Status{bad_path};
        constexpr std::u16string_view device=u"\\device\\harddiskvolume1", dos=u"\\dosdevices\\";
        if (name.starts_with(u"\\??\\") || fold_case(name.substr(0,dos.size()))==dos) {
            name.remove_prefix(name.starts_with(u"\\??\\") ? 4 : dos.size());
            if (name.size()<3 || name[1]!=u':' || name[2]!=u'\\') throw Status{bad_path};
            if (name[0]!=u'C' && name[0]!=u'c') throw Status{0xc000000e}; // no such device
            name.remove_prefix(3);
        } else if (fold_case(name.substr(0,device.size()))==device &&
                   (name.size()==device.size() || name[device.size()]==u'\\')) {
            name.remove_prefix(device.size());
            if (!name.empty()) name.remove_prefix(1);
        } else throw Status{path_missing};
    }
    // Never let an NT object name select a host namespace, a different drive,
    // a parent of its root descriptor, or an alternate data stream.
    auto rest=name;
    while (!rest.empty()) {
        const auto sep=rest.find(u'\\');
        const auto part=rest.substr(0,sep);
        if (part==u"..") throw Status{denied};
        if (part.empty() || part==u"." || part.back()==u' ' || part.back()==u'.' ||
            part.find(u':')!=part.npos) throw Status{bad_name};
        rest.remove_prefix(sep==rest.npos ? rest.size() : sep+1);
    }
    // Both absolute prefixes are longer than the drive spelling. Keep
    // the captured buffer, including for a relative open under a root.
    if (!relative) path.replace(0,path.size()-name.size(),u"C:\\");
}

} // namespace

NtObjectName nt_object_name(const Memory& memory,Va address) {
    // Capture the complete counted structures before opening anything. Neither
    // MaximumLength nor a NUL in memory can extend the specified byte count.
    struct Object { Word length,pad; Va root,name; Word flags,pad2; Va security,qos; };
    struct Unicode { std::uint16_t size,capacity; Word pad; Va text; };
    static_assert(sizeof(Object)==48 && sizeof(Unicode)==16);
    Object object{};
    if (const auto* p = direct_read(memory,address,sizeof(Object))) std::memcpy(&object,p,sizeof(Object));
    else object=memory.read<Object>(address);
    if (object.length!=48) throw Status{invalid};
    if (object.flags & 0x200) throw Status{denied}; // OBJ_KERNEL_HANDLE
    if (object.flags & ~0x1d42u) throw Status{unsupported};
    if (object.security || object.qos) throw Status{unsupported};
    if (!object.name) throw Status{bad_name};
    Unicode text{};
    if (const auto* p = direct_read(memory,object.name,sizeof(Unicode))) std::memcpy(&text,p,sizeof(Unicode));
    else text=memory.read<Unicode>(object.name);
    if (!text.size || (text.size & 1) || text.size>text.capacity) throw Status{bad_name};
    std::u16string name(text.size/2,u'\0');
    if (const auto* p = direct_read(memory,text.text,text.size)) std::memcpy(name.data(),p,text.size);
    else memory.read(text.text,name.data(),text.size);
    if (name.find(u'\0')!=name.npos) throw Status{bad_name};
    return {object.root,std::move(name),bool(object.flags & 2)};
}

bool nt_open_service(std::string_view name) {
    return name=="NtOpenFile" || name=="NtCreateFile" || name=="ZwOpenFile" || name=="ZwCreateFile";
}

Va nt_open_call(Files& files,std::string_view name,Call& c,Word access,
                const std::function<const File&(Va)>& root,
                const std::function<Va(OpenFile)>& add,
                const std::function<void(Va)>& discard) {
    const bool create=name.ends_with("CreateFile");
    const auto output=c.arg(0),result=c.arg(3);
    const auto options=Word(c.arg(create ? 8 : 5));
    const auto finish=[&](Word status,Va information=0)->Va {
        try { c.memory.write(result,std::array<Va,2>{status,information}); }
        catch (const MemoryFault&) { return bad_memory; }
        return status;
    };
    try {
        c.memory.check_write(output,sizeof(Va));
        c.memory.check_write(result,16);
    } catch (const MemoryFault&) { return bad_memory; }
    try {
        if (output<result+16 && result<output+8) throw Status{invalid};
        auto object=nt_object_name(c.memory,c.arg(2));
        object_path(object.path,object.root!=0);
        if (access & 0x02000000u) access=(access & ~0x02000000u)|0x1f01ffu; // MAXIMUM_ALLOWED
        const Word share=Word(c.arg(create ? 6 : 4));
        const Word disposition=create ? Word(c.arg(7)) : 1;
        const Word attributes=create ? Word(c.arg(5)) : 0;
        if (share>7 || disposition>5 || (options & 0xff000000u) || (options & sync_bits)==sync_bits ||
            ((options & sync_bits) && !(access & synchronize)) ||
            ((options & directory) && (options & non_directory)) ||
            ((options & directory) && (disposition<1 || disposition>3)) ||
            ((options & 4) && (options & 0x800)) || ((options & 8) && (access & 4) && !(access & 2)))
            throw Status{invalid};
        if ((options & delete_on_close) && !(access & remove_access)) throw Status{invalid};
        if (create && Word(c.arg(10))) throw Status{unsupported}; // extended attributes
        // No network trees, file-ID namespaces, or oplock acquisition in the prefix.
        if (options & ~0x00e0da7fu) throw Status{unsupported};
        if (attributes & ~0x000031b7u) throw Status{unsupported};
        if ((attributes & 1) && (options & delete_on_close)) throw Status{0xc0000121};
        Files::NativeOpen native{};
        native.directory=options & directory;
        native.non_directory=options & non_directory;
        native.supersede=disposition==0;
        if (create && c.arg(4)) {
            native.allocation=c.memory.read<Va>(c.arg(4));
            if (native.allocation>INT64_MAX || (native.directory && native.allocation)) throw Status{invalid};
        }
        if (object.root) {
            native.root=&root(object.root);
            if (!(native.root->info().attributes & 16)) throw Status{not_directory};
        }
        // Win32 sharing, pending delete and byte locks use the same File object
        // regardless of the ABI used to obtain this handle.
        constexpr std::array<Word,6> dispositions{2,3,1,4,5,2};
        const auto flags=attributes|0x02000000u|((options & delete_on_close) ? 0x04000000u : 0u)|
                         ((options & 2) ? 0x80000000u : 0u)|((options & 8) ? 0x20000000u : 0u);
        std::shared_ptr<File> file;
        try {
            file=files.open(object.path,access,share,dispositions[disposition],flags,&native);
        } catch (const FileError& e) {
            // A second process can win O_EXCL after our directory lookup.
            // Resolve its entry again through the same pinned root and full
            // sharing/link checks. FILE_CREATE must still report a collision.
            if (e.code!=183 || (disposition!=3 && disposition!=5 && disposition!=0)) throw;
            file=files.open(object.path,access,share,disposition==3 ? 3 : 2,flags,&native);
        }
        const auto information=!file->existed() ? created : native.supersede ? superseded :
            disposition>=4 ? overwritten : opened;
        // Absolute NT opens already canonicalized object.path to C:\...; only
        // root-relative opens need files.final_name() to recover the full path.
        OpenFile entry{file,object.root ? files.final_name(*file) : std::move(object.path)};
        entry.mode=options & 0x3e;
        entry.access=access;
        entry.handle_flags=object.inherit;
        entry.state->completion.overlapped=!(options & sync_bits);
        const auto token=add(std::move(entry));
        try {
            c.memory.write(result,std::array<Va,2>{0,information});
            c.memory.write(output,token);
        } catch (...) { discard(token); throw; }
        return 0;
    } catch (const Status& e) { return finish(e.code); }
      catch (const FileError& e) {
          const auto status=ntstatus(e.code,options & non_directory);
          // FILE_EXISTS / FILE_DOES_NOT_EXIST distinguish the result of a
          // conditional create from a malformed request or access failure.
          return finish(status,create && status==collision ? 4 : create && status==missing ? 5 : 0);
      }
      catch (const MemoryFault&) { return finish(bad_memory); }
      catch (const std::bad_alloc&) { return finish(0xc0000017); }
}

} // namespace transmute::win64
