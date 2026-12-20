#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>

namespace transmute::win64 {
namespace {

std::string lower(std::string_view value) {
    std::string s(value);
    for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
    return s;
}

std::string key(std::string_view name) {
    auto result = lower(name.substr(name.find_last_of("/\\") + 1));
    if (result.find('.') == std::string::npos) result += ".dll";
    if (result.starts_with("api-ms-win-crt-")) return "ucrtbase.dll";
    if (result.starts_with("api-ms-win-core-") || result.starts_with("ext-ms-win-kernel")) return "kernel32.dll";
    return result;
}

bool system_library(std::string_view name) {
    constexpr std::string_view native[]{
        "kernel32.dll", "kernelbase.dll", "ntdll.dll", "msvcrt.dll", "ucrtbase.dll",
        "msvcr120.dll", "msvcp140.dll", "msvcp140_2.dll", "vcruntime140.dll", "vcruntime140_1.dll",
        "advapi32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "oleaut32.dll",
        "ole32.dll", "comctl32.dll", "comdlg32.dll", "version.dll", "shlwapi.dll",
        "winmm.dll", "bcrypt.dll", "ws2_32.dll", "dbghelp.dll", "crypt32.dll",
        "wintrust.dll", "sensapi.dll", "wininet.dll", "imm32.dll", "msimg32.dll",
        "uxtheme.dll", "dwmapi.dll", "dwrite.dll", "d2d1.dll", "d3d11.dll", "psapi.dll",
        "iphlpapi.dll", "userenv.dll", "secur32.dll", "avicap32.dll", "avifil32.dll",
        "glu32.dll", "opengl32.dll", "shfolder.dll", "vcomp120.dll"
    };
    return std::find(std::begin(native),std::end(native),name) != std::end(native);
}

// Local clean-room services handle these public automation entry points.
// An ordinal never identifies a host code address.
std::string automation_ordinal(unsigned ordinal) {
    switch (ordinal) {
    case 2: return "SysAllocString";
    case 4: return "SysAllocStringLen";
    case 6: return "SysFreeString";
    case 7: return "SysStringLen";
    case 8: return "VariantInit";
    case 9: return "VariantClear";
    case 10: return "VariantCopy";
    case 149: return "SysStringByteLen";
    case 150: return "SysAllocStringByteLen";
    default: return {};
    }
}

} // namespace

Va Runtime::lookup(std::string_view name) {
    std::lock_guard lock(modules_mutex_);
    auto found = names_.find(key(name));
    return found == names_.end() ? 0 : found->second;
}

void Runtime::setup_tls(GuestThread& t, const Module& module) {
    if (!module.image || !module.image->tls()) return;
    const auto& tls = *module.image->tls();
    const auto table = memory_.read<Va>(t.cpu.gs_base + 0x58);
    const auto address = table + module.tls_index * 8ull;
    if (memory_.read<Va>(address)) return;
    const auto bytes = static_cast<std::size_t>(tls.template_size) + tls.zero_fill;
    const auto alignment = std::max(tls.alignment,16u);
    const auto storage = vm_.allocate(bytes + alignment, true);
    if (!storage) throw std::runtime_error("static TLS allocation failed");
    t.tls_allocations.push_back(storage);
    const auto target = (storage + alignment - 1) & ~Va{alignment-1};
    if (tls.template_size) {
        std::vector<std::uint8_t> data(tls.template_size);
        memory_.read(module.base + tls.template_rva,data.data(),data.size());
        memory_.write(target,data.data(),data.size());
    }
    memory_.write(address,target);
}

void Runtime::notify(GuestThread& t, Module& m, unsigned reason, bool terminating) {
    if (!m.image) return;
    const std::array<Va,3> args{m.base,reason,terminating ? Va{1} : Va{0}};
    auto callbacks = [&] {
        if (m.image->tls()) {
            for (auto rva : m.image->tls()->callbacks) {
                ++stats_.tls_callbacks;
                t.call(m.base + rva,args);
            }
        }
    };
    const bool attaching = reason == 1 || reason == 2;
    if (attaching) callbacks();
    if (m.image->is_dll() && m.image->entry_rva()) {
        const auto result = t.call(m.base + m.image->entry_rva(),args);
        if (reason == 1 && !static_cast<unsigned>(result))
            throw std::runtime_error("DllMain rejected process attach for " + m.name);
        if (reason == 1) ++stats_.dll_attaches;
        if (!reason) ++stats_.dll_detaches;
    }
    if (!attaching) callbacks();
}

Va Runtime::load(GuestThread& t, std::string_view requested, bool pinned, bool main, unsigned search_flags) {
    std::lock_guard lock(modules_mutex_);
    const auto name = key(requested);
    if (const auto found = names_.find(name); found != names_.end()) {
        auto& m = modules_.at(found->second);
        if (pinned) m.pinned = true;
        else ++m.references;
        return m.base;
    }
    if (name.empty() || name == "." || name == ".." || name.find(':') != name.npos) return 0;
    if (modules_.size() >= 512) throw std::runtime_error("guest module limit reached");
    Module mod;
    mod.name = name;
    mod.pinned = pinned;
    mod.references = pinned ? 0 : 1;
    if (!main && system_library(name)) {
        mod.path = u"C:\\Windows\\System32\\" + utf16(name);
        mod.base = native_base_;
        native_base_ += 0x10000;
        const auto base = mod.base;
        mod.pinned = mod.initialized = true;
        modules_.emplace(base,std::move(mod));
        names_.emplace(name,base);
        return base;
    }

    if (main) {
        mod.path = image_name_;
        mod.image.emplace(PeImage::load(child_image_source(options_.image)));
    } else {
        auto library = library_paths_.load(requested,search_flags);
        if (!library) return 0;
        mod.path = std::move(library->path);
        mod.image.emplace(std::move(library->image));
    }
    if (main == mod.image->is_dll()) throw std::runtime_error("unexpected PE image type for " + name);
    mod.base = mod.image->preferred_base();
    auto free_at = [&](Va address) {
        if (address < 0x10000 || address >= service_base || mod.image->size() > service_base - address)
            return false;
        const auto region = memory_.region(address);
        return !region.allocation_base && region.end - address >= mod.image->size();
    };
    if (!free_at(mod.base)) {
        if (!mod.image->relocatable()) throw std::runtime_error("fixed PE base collision for " + name);
        while (!free_at(next_base_)) {
            if (next_base_ >= 0x10000000000) throw std::runtime_error("guest module space exhausted");
            next_base_ += 0x10000;
        }
        mod.base = next_base_;
        next_base_ += (mod.image->size() + Va{0xffff}) & ~Va{0xffff};
        ++stats_.relocations;
    }
    const auto base = mod.base;
    mod.image->map(memory_,base);
    vm_.register_image(base,mod.image->size());
    if (main) {
        image_base_ = base;
        version_.set_image(image_name_,memory_,base,mod.image->resource_directory());
        memory_.write(peb+0x10,base);
    }
    auto& current = modules_.emplace(base,std::move(mod)).first->second;
    names_.emplace(name,base); // make exports visible during circular binding
    try {
        resources_.set_image(base,current.image->resource_directory(),main);
        if (main) library_paths_.manifest(memory_,base,current.image->resource_directory());
        if (const auto& tls = current.image->tls()) {
            if (next_tls_ >= 512) throw std::runtime_error("too many static TLS slots");
            current.tls_index = next_tls_++;
            memory_.write(base + tls->index_rva,current.tls_index);
            setup_tls(t,current);
        }
        // Leave delay IAT slots pointing to the image's own thunks. Its
        // helper decides when to load a DLL and how to handle absence.
        current.image->bind(memory_,base,[&](std::string_view dll,std::string_view symbol,std::uint16_t ordinal) {
            return resolve(t,load(t,dll,true),symbol,ordinal,true);
        });
        notify(t,current,1);
        current.initialized = true;
        order_.push_back(base);
    } catch (...) {
        resources_.unload(base);
        vm_.unregister_image(base);
        memory_.unmap(base,current.image->size());
        names_.erase(name);
        modules_.erase(base);
        throw;
    }
    return base;
}

Runtime::ImportBinding Runtime::classify_import(std::string_view dll, std::string_view symbol,
                                                unsigned ordinal) {
    auto library = key(dll);
    auto name = std::string(symbol);
    if (name.empty() && library == "oleaut32.dll") name = automation_ordinal(ordinal);
    if (name.empty() && library == "comctl32.dll") {
        switch (ordinal) {
        case 17: name = "InitCommonControls"; break;
        case 344: name = "TaskDialog"; break;
        case 345: name = "TaskDialogIndirect"; break;
        case 380: name = "LoadIconMetric"; break;
        case 381: name = "LoadIconWithScaleDown"; break;
        }
    }
    // COMCTL32 historically exported the subclass helpers by ordinal.
    if (name.empty() && library == "comctl32.dll" && ordinal >= 410 && ordinal <= 413) {
        constexpr std::string_view helpers[]{
            "SetWindowSubclass","GetWindowSubclass","RemoveWindowSubclass","DefSubclassProc"
        };
        name = helpers[ordinal - 410];
    }
    if (name.empty()) name = SystemServices::ordinal(library,ordinal);
    if (name.empty()) name = "#" + std::to_string(ordinal);
    ImportBinding::Kind kind;
    if (!system_library(library)) kind = ImportBinding::External;
    else if ((library == "msvcrt.dll" || library == "msvcr120.dll") && is_crt_data(name))
        kind = ImportBinding::Data;
    else kind = system_export(library,name) ? ImportBinding::Service : ImportBinding::Missing;
    return {std::move(library),std::move(name),kind};
}

Va Runtime::resolve(GuestThread& t, Va base, std::string_view symbol, unsigned ordinal,
                    bool binding, unsigned depth) {
    std::lock_guard lock(modules_mutex_);
    if (depth > 32) throw std::runtime_error("cyclic PE forwarder chain");
    auto found = modules_.find(base);
    if (found == modules_.end() || ordinal > 65535) return 0;
    auto& mod = found->second;
    if (mod.image) {
        const auto* exp = mod.image->find_export(symbol,ordinal);
        if (!exp) return 0;
        if (exp->forwarder.empty()) return base + exp->rva;
        std::string_view forwarder = exp->forwarder;
        const auto dot = forwarder.rfind('.');
        if (dot == forwarder.npos) return 0;
        const auto target = load(t,forwarder.substr(0,dot),true);
        auto name = forwarder.substr(dot+1);
        unsigned number = 0;
        if (name.starts_with('#')) {
            auto [end,error] = std::from_chars(name.data()+1,name.data()+name.size(),number);
            if (error != std::errc{} || end != name.end()) return 0;
            name = {};
        }
        return resolve(t,target,name,number,binding,depth+1);
    }
    const auto entry = classify_import(mod.name,symbol,ordinal);
    const auto& name = entry.target;
    if (entry.kind == ImportBinding::Data) return crt_data(name);
    // A cached static import can be an unsupported-service trap. Never
    // publish that slot as an export to a dynamic caller.
    const bool available = entry.kind == ImportBinding::Service;
    if (!binding && !available) return 0;
    if (auto existing = mod.symbols.find(name); existing != mod.symbols.end()) return existing->second;
    // The guest can only reach a named native service through a registered
    // slot. Unimplemented static imports fail at first use with the full name.
    const Va address = register_service(mod.name,name,!available);
    mod.symbols.emplace(name,address);
    return address;
}

Va Runtime::register_service(std::string_view library, std::string_view name, bool unavailable) {
    std::lock_guard lock(modules_mutex_);
    if (services_.size() >= (return_pc-service_base)/16)
        throw std::runtime_error("Win64 service table exhausted");
    const Va address = service_base + 16 * services_.size();
    services_.emplace(address,Service{std::string(library),std::string(name),unavailable});
    return address;
}

bool Runtime::unload(GuestThread& t, Va base) {
    std::lock_guard lock(modules_mutex_);
    if (base & 3) return resources_.free_datafile(vm_,base);
    auto it = modules_.find(base);
    if (it == modules_.end()) return false;
    auto& m = it->second;
    if (m.references) --m.references;
    if (m.pinned || m.references) return true;
    if (!m.initialized || !m.image) return false;
    m.initialized = false;
    notify(t,m,0);
    std::erase(order_,base);
    resources_.unload(base);
    vm_.unregister_image(base);
    memory_.unmap(base,m.image->size());
    names_.erase(m.name);
    modules_.erase(it);
    return true;
}

std::optional<Va> Runtime::library_api(std::string_view name, Call& c, GuestThread& t) {
    auto path = [&] { return name.back() == 'W' ? utf8(c.wide(c.arg(0))) : c.narrow(c.arg(0)); };
    if (name == "LoadLibraryW" || name == "LoadLibraryA" ||
        name == "LoadLibraryExW" || name == "LoadLibraryExA") {
        const bool extended = name.starts_with("LoadLibraryEx");
        if (extended && c.arg(1)) { c.error(87); return 0; }
        const auto flags = extended ? static_cast<unsigned>(c.arg(2)) : 0u;
        if (c.arg(0) && (flags & LibraryPaths::datafile_flags)) {
            std::lock_guard lock(modules_mutex_);
            try {
                auto requested = path();
                library_paths_.validate_datafile(requested,flags);
                // A DLL loaded for execution keeps its normal identity and
                // gains a reference. A same-named DLL in a different directory
                // must never satisfy an explicit resource path.
                if (auto base = lookup(requested)) {
                    auto& loaded = modules_.at(base);
                    const auto slash = requested.find_last_of("/\\:");
                    if (slash != requested.npos && requested.find('.',slash+1) == requested.npos)
                        requested += ".dll";
                    if (slash == requested.npos ||
                        fold_case(files_.absolute(utf16(requested))) == fold_case(loaded.path)) {
                        ++loaded.references;
                        return base;
                    }
                }
                auto source = library_paths_.load_datafile(requested,flags);
                return resources_.map_datafile(memory_,vm_,source.layout,std::move(source.file));
            } catch (const FileError& e) { c.error(e.code); }
            catch (const MemoryFault&) { c.error(998); }
            catch (const std::bad_alloc&) { c.error(8); }
            return 0;
        }
        auto result = c.arg(0) ? load(t,path(),false,false,flags) : 0;
        if (!result) c.error(126);
        return result;
    }
    if (name == "FreeLibraryAndExitThread") {
        // Snapshot both arguments before DllMain can call back. The
        // service must never pop a return address into the unloaded DLL.
        const auto module = c.arg(0);
        const auto status = static_cast<unsigned>(c.arg(1));
        unload(t,module);
        t.exit_code = status;
        t.exited = true;
        return 0;
    }
    if (name == "FreeLibrary") {
        if (unload(t,c.arg(0))) return 1;
        c.error(6);
        return 0;
    }
    if (name == "RtlPcToFileHeader") {
        const auto info = module_for(c.arg(0));
        const auto base = info ? info->base : 0;
        if (c.arg(1)) memory_.write(c.arg(1),base);
        return base;
    }
    if (name == "GetModuleHandleExW" || name == "GetModuleHandleExA") {
        std::lock_guard lock(modules_mutex_);
        const auto flags = static_cast<unsigned>(c.arg(0));
        if ((flags & ~7u) || (flags & 3) == 3 || !c.arg(2)) { c.error(87); return 0; }
        Va base = image_base_;
        if (flags & 4) {
            const auto mod = module_for(c.arg(1));
            base = mod ? mod->base : 0;
        } else if (c.arg(1)) {
            base = lookup(name.back() == 'A' ? c.narrow(c.arg(1)) : utf8(c.wide(c.arg(1))));
        }
        memory_.write(c.arg(2),base);
        if (!base) { c.error(126); return 0; }
        auto& m = modules_.at(base);
        if (flags & 1) m.pinned = true;
        if (!(flags & 2)) ++m.references;
        return 1;
    }
    if (name == "ImageNtHeader" || name == "RtlImageNtHeader") {
        const auto p = c.arg(0);
        std::lock_guard lock(modules_mutex_);
        const auto it = modules_.find(p);
        if (it == modules_.end() || !it->second.image || memory_.read<std::uint16_t>(p) != 0x5a4d)
            return 0;
        const auto offset = memory_.read<unsigned>(p+0x3c);
        if (offset > it->second.image->size()-4 || memory_.read<unsigned>(p+offset) != 0x4550) return 0;
        return p+offset;
    }
    if (name == "GetModuleFileNameW" || name == "GetModuleFileNameA") {
        std::u16string result;
        {
            std::lock_guard lock(modules_mutex_);
            auto it = modules_.find(c.arg(0) ? c.arg(0) : image_base_);
            if (it == modules_.end()) { c.error(126); return 0; }
            result = it->second.path;
        }
        const auto capacity = static_cast<unsigned>(c.arg(2));
        if (!capacity) { c.error(122); return 0; }
        auto copy = [&](auto text) -> Va {
            auto n = text.size();
            if (n >= capacity) { text.resize(capacity-1); c.error(122); n = capacity; }
            memory_.write(c.arg(1),text.c_str(),(text.size()+1)*sizeof(text[0]));
            return n;
        };
        return name.back() == 'W' ? copy(result) : copy(utf8(result));
    }
    if (name == "GetModuleHandleA" || name == "GetModuleHandleW") {
        auto base = c.arg(0) ? lookup(path()) : image_base_;
        if (!base) c.error(126);
        return base;
    }
    if (name == "GetProcAddress") {
        const auto address = c.arg(1);
        auto value = address <= 65535 ? resolve(t,c.arg(0),{},address,false)
                                      : resolve(t,c.arg(0),c.narrow(address),0,false);
        if (!value) c.error(127);
        return value;
    }
    return std::nullopt;
}

} // namespace transmute::win64
