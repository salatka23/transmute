#include "win64/runtime/runtime.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace {
using Dword=std::uint32_t;
using Name=std::string_view;
constexpr Dword limited=0x1000, read_modules=0x410; // PROCESS_QUERY_INFORMATION | PROCESS_VM_READ

struct ModuleInfo {
    Va base;
    Dword bytes, pad;
    Va entry;
};
static_assert(sizeof(ModuleInfo)==24 && offsetof(ModuleInfo,entry)==16);

template<class T>
Va list(Call& c, Va output, Dword capacity, Va count, const std::vector<T>& items, bool needed) {
    // EnumProcesses reports bytes copied, EnumProcessModules reports the
    // full byte requirement. Neither API copies a partial handle or PID.
    const std::size_t n=std::min<std::size_t>(capacity/sizeof(T),items.size());
    c.memory.check_write(count,sizeof(Dword));
    if (n) c.memory.write(output,items.data(),n*sizeof(T));
    c.memory.write(count,Dword((needed ? items.size() : n)*sizeof(T)));
    return 1;
}

template<class T>
Va copy_text(Call& c,Va dest,Dword capacity,std::basic_string<T> text,bool truncate,Va length=0) {
    auto copied=text.size();
    if (copied>=capacity) {
        if (!truncate || !capacity) throw FileError(122,"insufficient process image buffer");
        copied=capacity;
        text.resize(capacity-1);
        c.error(122);
    }
    if (length) c.memory.check_write(length,sizeof(Dword));
    c.memory.write(dest,text.c_str(),(text.size()+1)*sizeof(T));
    if (length) c.memory.write(length,Dword(copied));
    return length ? 1 : copied;
}

Va copy_name(Call& c, Name name, Va dest,Dword capacity,std::u16string text,bool truncate,Va length=0) {
    if (name.ends_with('W')) return copy_text(c,dest,capacity,std::move(text),truncate,length);
    return copy_text(c,dest,capacity,utf8(text),truncate,length);
}

} // namespace

bool Runtime::psapi_supports(Name name) {
    if (name=="QueryFullProcessImageNameA" || name=="QueryFullProcessImageNameW") return true;
    if (name.starts_with("K32")) name.remove_prefix(3);
    constexpr Name services[]{"EnumProcesses","EnumProcessModules","EnumProcessModulesEx",
        "GetModuleInformation","GetModuleBaseNameA","GetModuleBaseNameW",
        "GetModuleFileNameExA","GetModuleFileNameExW","GetProcessImageFileNameA","GetProcessImageFileNameW"};
    return std::ranges::find(services,name)!=std::end(services);
}

Va Runtime::process_status(Name name,Call& c) try {
    if (name.starts_with("K32")) name.remove_prefix(3);
    if (name=="EnumProcesses") {
        std::vector<Dword> ids{ProcessApi::current_id()};
        for (const auto& child : process_.other_processes()) ids.push_back(child.id);
        return list(c,c.arg(0),Dword(c.arg(1)),c.arg(2),ids,false);
    }

    const bool query=name.starts_with("QueryFullProcessImageName");
    const bool image=name.starts_with("GetProcessImageFileName");
    const bool main_path=name.starts_with("GetModuleFileNameEx") && !c.arg(1);
    auto child=process_.inspect_process(c.arg(0),query || image || main_path ? limited : read_modules);
    if (query || image || main_path) {
        auto path=child ? std::move(*child) : image_name_;
        if (main_path) return copy_name(c,name,c.arg(2),Dword(c.arg(3)),std::move(path),true);
        const Dword flags=query ? Dword(c.arg(1)) : 1;
        const Va length=query ? c.arg(3) : 0;
        if (flags>1 || (query && !length)) throw FileError(87,"invalid image query");
        if (name.ends_with('A') && query && !c.arg(2)) throw FileError(87,"no buffer for an image name");
        if (flags) path=u"\\Device\\HarddiskVolume1\\"+path.substr(3);
        const auto capacity=query ? memory_.read<Dword>(length) : Dword(c.arg(2));
        return copy_name(c,name,c.arg(query ? 2 : 1),capacity,std::move(path),false,length);
    }
    if (child && name.starts_with("GetModuleBaseName") && !c.arg(1)) {
        const auto file=child->substr(child->find_last_of(u"\\/")+1);
        return copy_name(c,name,c.arg(2),Dword(c.arg(3)),file,true);
    }
    if (child) throw FileError(299,"remote guest modules are unavailable");
    const auto entries=module_list();
    if (name.starts_with("EnumProcessModules")) {
        const Dword filter=name.ends_with("Ex") ? Dword(c.arg(4)) : 0;
        if (filter>3) throw FileError(87,"invalid module filter");
        std::vector<Va> handles;
        if (filter!=1) // LIST_MODULES_32BIT is empty for an AMD64-only process.
            for (const auto& entry : entries) handles.push_back(entry.base);
        return list(c,c.arg(1),Dword(c.arg(2)),c.arg(3),handles,true);
    }
    const auto base=c.arg(1) ? c.arg(1) : image_base_;
    auto it=std::ranges::find(entries,base,&GuestModule::base);
    if (it==entries.end()) throw FileError(126,"unknown guest module");
    if (name=="GetModuleInformation") {
        if (Dword(c.arg(3))<sizeof(ModuleInfo)) throw FileError(122,"short module information buffer");
        memory_.write(c.arg(2),ModuleInfo{it->base,it->size,0,it->entry});
        return 1;
    }
    auto path=it->path;
    if (name.starts_with("GetModuleBaseName")) path.erase(0,path.find_last_of(u"\\/")+1);
    return copy_name(c,name,c.arg(2),Dword(c.arg(3)),std::move(path),true);
} catch (const MemoryFault&) {
    c.error(998);
    return 0;
} catch (const FileError& error) {
    c.error(error.code);
    return 0;
} catch (const std::bad_alloc&) {
    c.error(8);
    return 0;
}

} // namespace transmute::win64
