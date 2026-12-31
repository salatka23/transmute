#include "win64/runtime/service_table.hpp"
#include "win64/runtime/export_index.hpp"

#include <stdexcept>

namespace transmute::win64 {

const CoreOps::Entry* CoreOps::find(std::string_view library, std::string_view name) {
    static const std::array lists{
        pmr(),system_tools(),kernel(),dns(),accounts(),desktop(),winrt(),pool(),icu(),
        nt_objects(),nt_rtl(),nt_registry(),nt_files(),security(),logons(),icons(),
        crt(),crt_multibyte(),crt_apps(),complex_math(),cng(),capi(),crypt_text(),cert_keys(),
        platform_apps(),dbghelp(),address_space(),child_control(),handles(),libraries(),resource_update(),
        base_apps(),survey(),pictures(),monikers(),ole(),ole_objects(),http_requests()};
    static const ExportIndex<Entry> table(lists);
    const auto unique = [](const Entry& entry, bool inserted) {
        if (!inserted) throw std::logic_error("duplicate services " + std::string(entry.library) +
                                              "!" + std::string(entry.name));
    };
    if (library == "kernelbase.dll") library = "kernel32.dll";
    // IMAGEHLP forwards its symbol functions, NCRYPT the BCrypt ones.
    if (library == "imagehlp.dll") library = "dbghelp.dll";
    if (library == "ncrypt.dll" && name.starts_with("BCrypt")) library = "bcrypt.dll";
    if (library == "ucrtbase.dll" || library == "msvcrt.dll" || library == "msvcr120.dll") {
        // A runtime-specific entry must not hide a shared CRT export.
        const auto* specific = table.find(library,name,[&](const Entry& entry, bool inserted) {
            unique(entry,inserted && !table.find("crt",entry.name,unique));
        });
        return specific ? specific : table.find("crt",name,unique);
    }
    if (const auto* found = table.find(library,name,unique)) return found;
    if (library == "ntdll.dll" && name.starts_with("Zw")) {
        std::string alias(name);
        alias.replace(0,2,"Nt");
        return table.find(library,alias,unique);
    }
    return nullptr;
}

bool CoreOps::dispatch_entry(Runtime& r, std::string_view library, std::string_view name,
                             const Entry& entry, Call& c, GuestThread& t) {
    Context x{r,c,t,library,entry.name,c.memory};
    const auto result = entry.handler(x);
    if (x.completed) return true;
    if (x.declined) return false;
    if (r.options_.trace)
        std::fprintf(stderr,"[%llx]   -> %.*s = %llx (error %u)\n",
            static_cast<unsigned long long>(t.cpu.gs_base >> 20),int(name.size()),name.data(),
            static_cast<unsigned long long>(result),c.error());
    if (!t.exited) t.complete(result);
    return true;
}

bool CoreOps::dispatch(Runtime& r, std::string_view library, std::string_view name, Call& c, GuestThread& t) {
    const auto* entry = find(library,name);
    if (!entry) return false;
    return dispatch_entry(r,library,name,*entry,c,t);
}

} // namespace transmute::win64
