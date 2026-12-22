#include "win64/runtime/service_table.hpp"

#include <stdexcept>
#include <unordered_map>

namespace transmute::win64 {
namespace {

struct Key {
    std::string_view library, name;
    bool operator==(const Key&) const = default;
};
struct KeyHash {
    std::size_t operator()(const Key& k) const {
        const std::hash<std::string_view> hash;
        return hash(k.name) * 31 + hash(k.library);
    }
};

} // namespace

const CoreOps::Entry* CoreOps::find(std::string_view library, std::string_view name) {
    static const auto table = [] {
        std::unordered_map<Key,const Entry*,KeyHash> result;
        std::string twice;
        for (const auto list : {pmr(),system_tools(),kernel(),dns(),accounts(),desktop(),winrt(),pool(),icu(),
                                nt_objects(),nt_rtl(),nt_registry(),nt_files(),security(),logons(),icons(),
                                crt(),crt_multibyte(),crt_apps(),complex_math(),
                                cng(),capi(),crypt_text(),cert_keys(),platform_apps(),dbghelp(),address_space(),child_control(),handles(),libraries(),resource_update(),base_apps(),
                                survey(),pictures(),monikers(),ole(),ole_objects(),media_timers(),http_requests()})
            for (const auto& entry : list)
                if (!result.emplace(Key{entry.library,entry.name},&entry).second)
                    twice += " " + std::string(entry.library) + "!" + std::string(entry.name);
        // One of the C runtimes would hide the entry that serves all of them.
        for (const auto& [key,entry] : result)
            if (key.library == "crt")
                for (const auto library : {"ucrtbase.dll","msvcrt.dll","msvcr120.dll"})
                    if (result.contains({library,key.name})) twice += " crt!" + std::string(key.name);
        if (!twice.empty()) throw std::logic_error("duplicate services" + twice);
        return result;
    }();
    if (library == "kernelbase.dll") library = "kernel32.dll";
    // IMAGEHLP forwards its symbol functions, NCRYPT the BCrypt ones.
    if (library == "imagehlp.dll") library = "dbghelp.dll";
    if (library == "ncrypt.dll" && name.starts_with("BCrypt")) library = "bcrypt.dll";
    if (const auto found = table.find({library,name}); found != table.end()) return found->second;
    if (library == "ntdll.dll" && name.starts_with("Zw")) {
        std::string alias(name);
        alias.replace(0,2,"Nt");
        if (const auto found = table.find({library,alias}); found != table.end()) return found->second;
    }
    if (library == "ucrtbase.dll" || library == "msvcrt.dll" || library == "msvcr120.dll")
        if (const auto found = table.find({"crt",name}); found != table.end()) return found->second;
    return nullptr;
}

bool CoreOps::dispatch(Runtime& r, std::string_view library, std::string_view name, Call& c, GuestThread& t) {
    const auto* entry = find(library,name);
    if (!entry) return false;
    Context x{r,c,t,library,entry->name,c.memory};
    const auto result = entry->handler(x);
    if (x.completed) return true;
    if (x.declined) return false;
    if (r.options_.trace)
        std::fprintf(stderr,"[%llx]   -> %.*s = %llx (error %u)\n",
            static_cast<unsigned long long>(t.cpu.gs_base >> 20),int(name.size()),name.data(),
            static_cast<unsigned long long>(result),c.error());
    if (!t.exited) t.complete(result);
    return true;
}

} // namespace transmute::win64
