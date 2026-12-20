#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/shell/pidl.hpp"
#include "win64/runtime/shell_icons.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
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
    "SHCreateItemFromParsingName","SHCreateItemFromIDList","SHCreateItemFromRelativeName",
    "SHGetIDListFromObject","SHParseDisplayName","SHGetNameFromIDList","SHGetPathFromIDListEx",
    "SHGetPathFromIDListW","SHGetPathFromIDListA","ILCreateFromPathW","ILCreateFromPathA",
    "ILGetSize","ILClone","ILFindLastID","ILCombine","ILRemoveLastID","ILIsEqual","ILIsParent","ILFree"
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
} // namespace

struct Com::Shell {
    Com& owner;
    Files& files;
    std::mutex mutex;
    std::array<Va,8> slots{};
    std::map<Va,std::shared_ptr<Item>> items;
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

    Va list(std::string_view api,Call& c) {
        auto& m=c.memory;
        const auto address=c.arg(0);
        if (api=="ILFree") return owner.allocator("CoTaskMemFree",c);
        if (api=="ILCreateFromPathW" || api=="ILCreateFromPathA") {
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
        if (api=="ILIsParent") {
            if (left.count>=right.count || (Word(c.arg(2)) && right.count!=left.count+1)) return 0;
            if (left.bytes.size()>right.bytes.size()) return 0;
            return std::equal(left.bytes.begin(),left.bytes.end()-2,right.bytes.begin());
        }
        return 0;
    }

    Va call(std::string_view api,Call& c) {
        auto& m=c.memory;
        std::lock_guard lock(mutex);
        if (api.starts_with(prefix)) {
            api.remove_prefix(prefix.size());
            unsigned slot{};
            const auto parsed=std::from_chars(api.data(),api.data()+api.size(),slot);
            if (parsed.ec!=std::errc{} || parsed.ptr!=api.data()+api.size()) return invalid;
            return invoke(c,slot);
        }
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
            if (c.arg(1)) return not_implemented;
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
    bind_dialogs(service);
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
    if (!name.starts_with(prefix) && !shell_supports(name)) return std::nullopt;
    const auto simple=name.starts_with("IL") || name.starts_with("SHGetPathFromIDList");
    if (!shell_) return simple ? 0u : not_implemented;
    try { return shell_->call(name,c); }
    catch (const MemoryFault&) { return simple ? 0u : bad_pointer; }
    catch (const FileError& e) { return simple ? 0u : 0x80070000u|e.code; }
    catch (const std::bad_alloc&) { return simple ? 0u : no_memory; }
}

} // namespace transmute::win64
