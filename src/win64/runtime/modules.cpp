#include "win64/runtime/runtime.hpp"
#include "win64/runtime/hot_services.hpp"
#include "win64/runtime/automation_ordinals.hpp"
#include "win64/runtime/darwin_framework.hpp"
#include "win64/runtime/modules.hpp"
#include "win64/runtime/resources.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <optional>
#include <set>

namespace transmute::win64 {
namespace {

struct LoadError : std::runtime_error {
    unsigned code;
    LoadError(unsigned code, const std::string& reason) : std::runtime_error(reason), code(code) {}
};

std::string lower(std::string_view value) {
    std::string s(value);
    for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
    return s;
}

std::string key(std::string_view name) {
    auto result = lower(name.substr(name.find_last_of("/\\") + 1));
    if (result.find('.') == std::string::npos) result += ".dll";
    if (result == "cryptsp.dll") return "advapi32.dll"; // the same CryptoAPI functions
    if (!result.starts_with("api-ms-win-") && !result.starts_with("ext-ms-win-")) return result;
    if (result.starts_with("api-ms-win-crt-")) return "ucrtbase.dll";
    // The COM API sets resolve to combase on Windows; ole32 exports the
    // same functions here.
    if (result.starts_with("api-ms-win-core-com-")) return "ole32.dll";
    if (result.starts_with("api-ms-win-core-winrt-")) return "combase.dll";
    // The address-wait contract lives in KernelBase; kernel32 does not
    // export WaitOnAddress, and VLC's thread setup depends on that.
    if (result.starts_with("api-ms-win-core-synch-")) return "kernelbase.dll";
    if (result.starts_with("api-ms-win-core-") || result.starts_with("ext-ms-win-kernel")) return "kernel32.dll";
    // Other API set contracts resolve to their documented host DLLs.
    for (auto prefix : {"api-ms-win-security-","api-ms-win-eventing-","api-ms-win-service-","ext-ms-win-advapi32-"})
        if (result.starts_with(prefix)) return "advapi32.dll";
    for (auto prefix : {"api-ms-win-ntuser-","api-ms-win-rtcore-ntuser-","ext-ms-win-ntuser-"})
        if (result.starts_with(prefix)) return "user32.dll";
    if (result.starts_with("ext-ms-win-gdi-")) return "gdi32.dll";
    if (result.starts_with("api-ms-win-shcore-obsolete-")) return "shell32.dll";
    if (result.starts_with("api-ms-win-shcore-")) return "shcore.dll";
    if (result.starts_with("api-ms-win-downlevel-")) {
        const auto start = std::string_view("api-ms-win-downlevel-").size();
        const auto end = result.find("-l",start);
        if (end != std::string::npos) return result.substr(start,end-start) + ".dll";
    }
    return result;
}

bool istarts_with_ascii(std::string_view value, std::string_view lower_prefix) noexcept {
    if (value.size() < lower_prefix.size()) return false;
    for (std::size_t i = 0; i < lower_prefix.size(); ++i) {
        char ch = value[i];
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        if (ch != lower_prefix[i]) return false;
    }
    return true;
}

// KernelBase, or kernel32 in the place of a core API set.
bool core_host(std::string_view dll, std::string_view library) noexcept {
    return library == "kernelbase.dll" ||
        (library == "kernel32.dll" && istarts_with_ascii(dll, "api-ms-win-core-"));
}

bool system_library(std::string_view name) {
    static constexpr std::string_view native[]{
        "advapi32.dll", "authz.dll", "avicap32.dll", "bcrypt.dll", "bcryptprimitives.dll",
        "cabinet.dll", "cfgmgr32.dll", "combase.dll", "comctl32.dll", "comdlg32.dll",
        "credui.dll", "crypt32.dll", "d2d1.dll", "d3d10.dll", "d3d10_1.dll", "d3d11.dll", "d3d12.dll", "d3d8.dll",
        "d3d9.dll", "d3dcompiler_47.dll", "dbghelp.dll", "ddraw.dll", "ddrawex.dll", "dnsapi.dll", "dwmapi.dll",
        "dwrite.dll", "dxgi.dll", "gdi32.dll", "gdiplus.dll", "glu32.dll", "hid.dll",
        "icu.dll", "imagehlp.dll", "imm32.dll", "iphlpapi.dll", "kernel32.dll",
        "kernelbase.dll", "mlang.dll", "mpr.dll", "mscoree.dll", "msftedit.dll", "msi.dll",
        "msimg32.dll", "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "msvcr120.dll",
        "msvcrt.dll", "mswsock.dll", "ncrypt.dll", "netapi32.dll", "newdev.dll",
        "normaliz.dll", "ntdll.dll", "ole32.dll", "oleacc.dll", "oleaut32.dll", "oledlg.dll",
        "opengl32.dll", "pdh.dll", "powrprof.dll", "propsys.dll", "psapi.dll", "riched20.dll",
        "riched32.dll", "rpcrt4.dll", "secur32.dll", "sensapi.dll", "setupapi.dll",
        "shcore.dll", "shell32.dll", "shfolder.dll", "shlwapi.dll", "sspicli.dll",
        "ucrtbase.dll", "uiautomationcore.dll", "urlmon.dll", "user32.dll", "userenv.dll",
        "usp10.dll", "uxtheme.dll", "vcomp120.dll", "vcruntime140.dll", "vcruntime140_1.dll",
        "version.dll", "vulkan-1.dll", "winhttp.dll", "wininet.dll", "winmm.dll",
        "winscard.dll", "winspool.drv", "wintrust.dll", "wldap32.dll", "ws2_32.dll",
        "wsock32.dll", "wtsapi32.dll"
    };
    static_assert(std::ranges::is_sorted(native));
    return std::binary_search(std::begin(native),std::end(native),name) ||
        Devices::system_library(name) || Media::system_library(name);
}

// Local clean-room services handle these public automation entry points.
// An ordinal never identifies a host code address.
std::string automation_ordinal(unsigned ordinal) {
    return std::string(automation_ordinal_name(ordinal));
}

// assembly::discover only installs private dependency redirects and
// checks for elevation. Avoid loading libxml2 just for an asInvoker /
// compatibility manifest. Only rule out effects for plain ASCII without
// character references. Leave decoding and all positive matches to XML.
PeDirectory manifest_resources(const Memory& memory, Va base, PeDirectory resources) {
    if (!resources.size) return {};
    try {
        auto read = [&](unsigned offset, unsigned length) {
            std::vector<std::uint8_t> data(length);
            memory.read(base + resources.rva + offset,data.data(),length);
            return data;
        };
        const auto leaf = find_resource(resources,read,24,1); // RT_MANIFEST, process manifest
        if (!leaf || !leaf->size) return {};
        if (leaf->size > 16384) return resources;
        const auto data = read(leaf->offset,leaf->size);
        std::string_view text(reinterpret_cast<const char*>(data.data()),data.size());
        if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3); // UTF-8 BOM
        if (text.ends_with('\0')) text.remove_suffix(1);
        if (std::ranges::any_of(text,[](unsigned char c) { return !c || c >= 128 || c == '&'; }) ||
            text.find("dependency") != text.npos || text.find("requireAdministrator") != text.npos ||
            text.find("highestAvailable") != text.npos) return resources;
    } catch (const MemoryFault&) {
        // As in assembly::discover, an unreadable resource has no effect.
    }
    return {};
}

} // namespace

// Core API sets live in KernelBase, which also hosts token and registry
// functions that advapi32 exports here (OpenProcessToken from
// api-ms-win-core-processthreads, for example). kernel32 itself keeps its
// own, smaller export table.
bool Runtime::kernelbase_advapi(std::string_view library, std::string_view name) {
    return !library.empty() && !name.empty() &&
           !system_export(library,name) && system_export("advapi32.dll",name);
}

// ntdll, kernel32 and KernelBase are mapped into every Windows process,
// so GetModuleHandle finds them (and the API sets they host) even when the
// program never imported them.
Va Runtime::resident(GuestThread& t, std::string_view requested) {
    const auto name = key(requested);
    if (name != "ntdll.dll" && name != "kernel32.dll" && name != "kernelbase.dll") return 0;
    if (requested.find_first_of("/\\:") != requested.npos) return 0;
    try {
        return load(t,name,true,false);
    } catch (const std::exception&) {
        return 0;
    }
}

Va Runtime::lookup(std::string_view requested) {
    std::lock_guard lock(modules_mutex_);
    const auto [first,last] = names_.equal_range(key(requested));
    if (first == last) return 0;
    const auto slash = requested.find_last_of("/\\:");
    // Equivalent multimap keys retain insertion order. An unqualified
    // request selects the first loaded copy, independent of load address.
    if (slash == requested.npos) return first->second;
    try {
        auto path = utf16(requested);
        if (requested.find('.',slash+1) == requested.npos) path += u".dll";
        path = fold_case(files_.absolute(path));
        for (auto it=first; it!=last; ++it)
            if (fold_case(modules_.at(it->second).path)==path) return it->second;
    } catch (const FileError&) {}
    return 0;
}

void Runtime::setup_tls(Va teb, Module& module) {
    if (!module.image || !module.image->tls() || module.tls_storage.contains(teb)) return;
    const auto& tls = *module.image->tls();
    const auto bytes = static_cast<std::size_t>(tls.template_size) + tls.zero_fill;
    const auto alignment = std::max(tls.alignment,16u);
    const auto storage = vm_.allocate(bytes + alignment, true);
    if (!storage) throw LoadError(8,"static TLS allocation failed");
    try {
        const auto target = (storage + alignment - 1) & ~Va{alignment-1};
        if (tls.template_size) {
            std::vector<std::uint8_t> data(tls.template_size);
            memory_.read(module.base + tls.template_rva,data.data(),data.size());
            memory_.write(target,data.data(),data.size());
        }
        // The runtime owns the static-TLS vector at TEB+0x3000. Guest
        // changes to GS:[58h] must not redirect loader writes or frees.
        memory_.write(teb + 0x3000 + module.tls_index * 8ull,target);
        module.tls_storage.emplace(teb,storage);
    } catch (...) {
        vm_.release(storage);
        throw;
    }
}

void Runtime::activate(GuestThread& t, Module& m) {
    if (m.initialized || m.activating) return;
    m.activating = true;
    try {
        // Resolve the complete graph first, so an import error cannot run
        // startup code. A cycle sees its ancestor's already-bound IAT.
        const auto dependencies = m.dependencies;
        for (auto base : dependencies) activate(t,modules_.at(base));
        notify(t,m,1);
        m.initialized = true;
        order_.push_back(m.base);
        ldr_initialized(m);
    } catch (...) {
        m.activating = false;
        throw;
    }
    m.activating = false;
}

void Runtime::notify(GuestThread& t, Module& m, unsigned reason, bool terminating) {
    if (!m.image || m.managed_only) return;
    if (reason == 2 || reason == 3) { // DLL_THREAD_ATTACH, DLL_THREAD_DETACH
        const auto& records = module_records(core_mutex_,core_state_);
        const auto found = records.find(m.base);
        if (found != records.end() && found->second.thread_library_calls_disabled) return;
    }
    const std::array<Va,3> args{m.base,reason,terminating ? Va{1} : Va{0}};
    auto callbacks = [&] {
        if (m.image->tls()) {
            for (auto rva : m.image->tls()->callbacks) {
                ++stats_.tls_callbacks;
                t.call(m.base + rva,args);
            }
        }
    };
    // The thread owns the loader lock while the image's code runs.
    struct Owner {
        Memory& memory;
        std::array<Va,2> before; // the counts and the thread
        Owner(Memory& m, Va thread) : memory(m), before(m.read<std::array<Va,2>>(loader_section+8)) {
            const Va depth = before[1] == thread ? (before[0] >> 32) + 1 : 1;
            memory.write(loader_section+8,std::array<Va,2>{depth << 32 | 0xfffffffe,thread});
        }
        ~Owner() { memory.write(loader_section+8,before); }
    } owner{memory_,memory_.read<Va>(t.cpu.gs_base+0x48)};
    const bool attaching = reason == 1 || reason == 2;
    if (attaching) callbacks();
    if (m.image->is_dll() && m.image->entry_rva()) {
        const auto result = t.call(m.base + m.image->entry_rva(),args);
        if (reason == 1) ++stats_.dll_attaches;
        if (reason == 1 && !static_cast<unsigned>(result)) {
            m.detaching = true;
            notify(t,m,0);
            throw LoadError(1114,"DllMain rejected process attach for " + m.name);
        }
        if (!reason) ++stats_.dll_detaches;
    }
    if (!attaching) callbacks();
}

// Maps an image at its preferred base, or elsewhere when that is taken.
Va Runtime::map_image(PeImage& image, const std::string& name) {
    auto base = image.preferred_base();
    auto free_at = [&](Va address) {
        if (address < 0x10000 || address >= service_base || image.size() > service_base - address) return false;
        const auto region = memory_.region(address);
        return !region.allocation_base && region.end - address >= image.size();
    };
    if (!free_at(base)) {
        if (!image.relocatable()) throw LoadError(487,"fixed PE base collision for " + name);
        while (!free_at(next_base_)) {
            if (next_base_ >= 0x10000000000) throw LoadError(8,"guest module space exhausted");
            next_base_ += 0x10000;
        }
        base = next_base_;
        next_base_ += (image.size() + Va{0xffff}) & ~Va{0xffff};
        ++stats_.relocations;
    }
    if (options_.trace) std::fprintf(stderr,"  map %s at 0x%llx size 0x%llx\n",name.c_str(),
        static_cast<unsigned long long>(base),static_cast<unsigned long long>(image.size()));
    image.map(memory_,base);
    image.release_file();
    vm_.register_image(base,image.size());
    return base;
}

// The parent of a suspended child finds its image in place, unbound.
void Runtime::premap_image() {
    auto image = PeImage::load(child_image_source(options_.image));
    if (image.is_dll()) throw std::runtime_error("unexpected PE image type");
    const auto base = map_image(image,options_.image.filename().string());
    memory_.write(peb+0x10,base);
    premapped_.emplace(Premapped{std::move(image),base});
}

Va Runtime::load(GuestThread& t, std::string_view requested, bool pinned, bool main,
                 unsigned search_flags, Module* importer, bool managed_reference) {
    std::lock_guard lock(modules_mutex_);
    const auto name = key(requested);
    auto link = [&](Module& target) {
        if (importer) {
            auto& edges = importer->dependencies;
            if (std::ranges::find(edges,target.base)==edges.end()) edges.push_back(target.base);
        } else if (pinned) target.pinned = true;
        else ++target.references;
    };
    // Already under the loader lock with the canonical key. Only qualified
    // paths need lookup's full-path comparison and case folding.
    Va found{};
    if (requested.find_first_of("/\\:") == requested.npos) {
        const auto first = names_.lower_bound(name);
        if (first != names_.end() && first->first == name) found = first->second;
    } else found = lookup(requested);
    if (found) {
        auto& m = modules_.at(found);
        if (m.detaching) throw LoadError(1114,"module is detaching: " + name);
        if (managed_reference && !il_library(m)) return 0;
        link(m);
        return m.base;
    }
    if (name.empty() || name == "." || name == ".." || name.find(':') != name.npos) return 0;
    // Only part of ICU is built in (icu.cpp). A program that looks for it at
    // run time expects all of it, and does without when it is not installed.
    if (name == "icu.dll" && !importer) return 0;
    if (modules_.size() >= 512) throw LoadError(8,"guest module limit reached");
    Module mod;
    mod.name = name;
    mod.pinned = pinned;
    const auto replaced = main ? options_.d3d_libraries.end() : options_.d3d_libraries.find(name);
    if (!main && system_library(name) && replaced == options_.d3d_libraries.end()) {
        if (managed_reference) return 0;
        mod.path = u"C:\\Windows\\System32\\" + utf16(name);
        mod.base = native_base_;
        native_base_ += 0x10000;
        const auto base = mod.base;
        mod.pinned = mod.initialized = true;
        auto& loaded = modules_.emplace(base,std::move(mod)).first->second;
        names_.emplace(name,base);
        ldr_link(loaded);
        ldr_initialized(loaded);
        native_resources(base,name);
        gui_.library_loaded(name,base);
        link(loaded);
        return base;
    }

    if (main && premapped_) {
        mod.path = image_name_;
        mod.image.emplace(std::move(premapped_->image));
        mod.base = premapped_->base;
    } else if (main) {
        mod.path = image_name_;
        mod.image.emplace(PeImage::load(child_image_source(options_.image)));
    } else if (replaced != options_.d3d_libraries.end()) {
        if (managed_reference) return 0;
        mod.path = u"C:\\Windows\\System32\\" + utf16(name);
        mod.image.emplace(PeImage::load(replaced->second));
    } else {
        auto library = library_paths_.load(requested,search_flags,importer ? beside_ : LibraryPaths::Beside{});
        if (!library) return 0;
        mod.path = std::move(library->path);
        mod.image.emplace(std::move(library->image));
    }
    if (main == mod.image->is_dll()) throw std::runtime_error("unexpected PE image type for " + name);
    if (!main || !premapped_) mod.base = map_image(*mod.image,name);
    const auto base = mod.base;
    if (main) {
        image_base_ = base;
        version_.set_image(image_name_,memory_,base,mod.image->resource_directory());
        memory_.write(peb+0x10,base);
        // Avoid faulting in the first 64 KiB of a lazy image just to
        // reread the subsystem. A suspended child's parent could have
        // edited the mapped header, so keep reading that one from memory.
        auto subsystem = mod.image->subsystem();
        if (premapped_) {
            premapped_.reset();
            const auto header = base + memory_.read<std::uint32_t>(base + 0x3c);
            subsystem = memory_.read<std::uint16_t>(header + 24 + 68);
        }
        const bool console = subsystem == 3; // IMAGE_SUBSYSTEM_WINDOWS_CUI
        process_.set_console_subsystem(console);
        // CoreFoundation takes the thread that loads it for the main thread,
        // and AppKit relies on that. Load it here, before a guest thread can.
        if (!console) darwin::framework<"Foundation">();
    }
    auto& current = modules_.emplace(base,std::move(mod)).first->second;
    if (current.image) {
        std::lock_guard addresses(addresses_mutex_);
        images_.insert_or_assign(base,SehModule{base,current.image->size(),current.image->exception_directory()});
    }
    names_.emplace(name,base); // make exports visible during circular binding
    ldr_link(current);
    try {
        // AssemblyRef is a metadata lookup. Check the mapped image before
        // allocating TLS, resolving dependencies or invoking any guest code.
        // The only permitted native import is the CLR bootstrap itself.
        if (managed_reference) {
            if (!il_library(current)) throw LoadError(193,"expected pure IL library: " + name);
            current.managed_only = true;
        }
        resources_.set_image(base,current.image->resource_directory(),main);
        if (main) {
            const auto directory = manifest_resources(memory_,base,current.image->resource_directory());
            platform_.set_elevated(library_paths_.manifest(memory_,base,directory));
        }
        if (const auto& tls = current.image->tls()) {
            const auto free = std::find(static_tls_.begin(),static_tls_.end(),false);
            if (free == static_tls_.end()) throw LoadError(8,"too many static TLS slots");
            current.tls_index = static_cast<unsigned>(free-static_tls_.begin());
            *free = true;
            memory_.write(base + tls->index_rva,current.tls_index);
            std::lock_guard tls_lock(tls_mutex_);
            for (auto teb : tebs_) setup_tls(teb,current);
        }
        // DONT_RESOLVE_DLL_REFERENCES maps the image without binding its
        // imports or calling its entry point, as a plain LoadLibraryEx caller
        // asked. The module counts as loaded so FreeLibrary releases it.
        if (!main && !importer && (search_flags & 1)) {
            link(current);
            current.initialized = true;
            return base;
        }
        // Leave delay IAT slots pointing to the image's own thunks. Its
        // helper decides when to load a DLL and how to handle absence.
        // The flags of the call count for the whole graph it brings in.
        struct Restore {
            LibraryPaths::Beside& where;
            LibraryPaths::Beside before;
            ~Restore() { where = std::move(before); }
        } restore{beside_,beside_};
        if (!importer) beside_ = main ? LibraryPaths::Beside{} : LibraryPaths::beside(requested,current.path,search_flags);
        // The imports of one library follow each other. No guest code runs
        // before all are bound, so the library that was found stays.
        struct { std::string_view dll; Va base{}; std::string core; } library;
        Va advapi_base{};
        current.image->bind_imports(memory_,base,[&](const PeImport& entry) {
            const auto& dll = entry.dll;
            const auto& symbol = entry.symbol;
            const auto ordinal = entry.ordinal;
            if (library.dll != dll) {
                library = {dll,0,key(dll)};
                if (!core_host(dll,library.core)) library.core.clear();
            }
            const bool core = !library.core.empty() && !symbol.empty();
            const bool in_core = core && system_export(library.core,symbol);
            const bool advapi = core && !in_core && system_export("advapi32.dll",symbol);
            auto& target = advapi ? advapi_base : library.base;
            if (!target) target = load(t,advapi ? std::string_view("advapi32.dll") : dll,false,false,0,&current);
            // Core API sets and their advapi forwards are named services.
            // Reuse the classification above only while there are no aliases
            // and the host really is the built-in DLL we just classified.
            if (core && target) {
                auto& mod = modules_.at(target);
                if (!mod.image && mod.symbols.empty() &&
                    mod.name == (advapi ? std::string_view("advapi32.dll") : std::string_view(library.core))) {
                    auto hint = !mod.resolved.empty() && mod.resolved.rbegin()->first < symbol
                        ? mod.resolved.end() : mod.resolved.lower_bound(symbol);
                    if (hint != mod.resolved.end() && hint->first == symbol) return hint->second.address;
                    const bool available = in_core || advapi;
                    const auto address = register_service(mod.name,symbol,!available);
                    mod.resolved.emplace_hint(hint,symbol,Module::Resolved{address,available});
                    return address;
                }
            }
            const auto result = resolve(t,target,symbol,ordinal,true,0,entry.hint);
            if (!result) {
                const auto item = symbol.empty() ? "#" + std::to_string(ordinal) : std::string(symbol);
                throw LoadError(target ? 127 : 126,"AMD64 PE: unresolved import " + std::string(dll) + "!" + item);
            }
            return result;
        });
        // Register only bound PE images, before activation can run guest
        // TLS callbacks or DllMain (including circular dependencies).
        if (cache_) cache_->register_image(base,current.path,*current.image);
        link(current);
        if (!importer || importer->initialized) {
            std::optional<Profiler::Span> attaching;
            // Only what the start of the program loads: later libraries
            // belong to its run, and other threads have no phases.
            if (&t == &main_ && profiler.load.open) attaching.emplace(profiler.dll_init);
            activate(t,current);
        }
    } catch (...) {
        if (importer) std::erase(importer->dependencies,base);
        discard_module(base);
        throw;
    }
    return base;
}

// The C runtime functions that NTDLL exports on x64.
bool Runtime::ntdll_crt_export(std::string_view name) {
    static constexpr std::string_view names[]{
        "_atoi64","_i64toa","_i64tow","_itoa","_itow","_ltoa","_ltow","_memccpy","_memicmp","_snprintf",
        "_snprintf_s","_snwprintf","_snwprintf_s","_splitpath","_strcmpi","_stricmp","_strlwr","_strnicmp",
        "_strupr","_ui64toa","_ui64tow","_ultoa","_ultow","_vsnprintf","_vsnwprintf","_wcsicmp","_wcslwr",
        "_wcsnicmp","_wcsupr","_wtoi","_wtoi64","_wtol","abs","atan","atoi","atol","bsearch","ceil","cos",
        "fabs","floor","isalnum","isalpha","iscntrl","isdigit","isgraph","islower","isprint","ispunct",
        "isspace","isupper","iswalpha","iswctype","iswdigit","iswlower","iswspace","iswxdigit","isxdigit",
        "labs","log","mbstowcs","memchr","memcmp","memcpy","memmove","memset","pow","qsort","sin","sprintf",
        "sqrt","sscanf","strcat","strchr","strcmp","strcpy","strcspn","strlen","strncat","strncmp","strncpy",
        "strpbrk","strrchr","strspn","strstr","strtol","strtoul","swprintf","tan","tolower","toupper",
        "towlower","towupper","vsprintf","wcscat","wcschr","wcscmp","wcscpy","wcscspn","wcslen","wcsncat",
        "wcsncmp","wcsncpy","wcspbrk","wcsrchr","wcsspn","wcsstr","wcstol","wcstombs","wcstoul"
    };
    static_assert(std::ranges::is_sorted(names));
    return std::binary_search(std::begin(names),std::end(names),name);
}

Runtime::ImportBinding Runtime::classify_import(std::string_view dll, std::string_view symbol,
                                                unsigned ordinal) {
    // Common canonical hosts with no data exports or name forwarding.
    if (!symbol.empty() && (dll == "kernel32.dll" || dll == "advapi32.dll" || dll == "user32.dll" ||
        dll == "gdi32.dll" || dll == "ws2_32.dll" || dll == "bcrypt.dll" || dll == "ole32.dll" ||
        dll == "vcruntime140.dll" || dll == "vcruntime140_1.dll" ||
        (dll == "ucrtbase.dll" && !symbol.starts_with("_o_"))))
        return {std::string(dll),std::string(symbol),
                system_export(dll,symbol) ? ImportBinding::Service : ImportBinding::Missing};
    auto library = key(dll);
    auto name = std::string(symbol);
    // WSOCK32 forwards its Berkeley and WSA entry points to WS2_32. The
    // ordinals agree except that 10-12 are inet_addr, inet_ntoa, ioctlsocket.
    if (library == "wsock32.dll") {
        auto number = ordinal;
        if (name.empty() && number >= 10 && number <= 12) number = number == 12 ? 10 : number+1;
        std::string mapped = name.empty() && number <= 500 ?
            std::string(SystemServices::ordinal("ws2_32.dll",number)) : name;
        if (!mapped.empty() && system_export("ws2_32.dll",mapped)) {
            library = "ws2_32.dll";
            name = std::move(mapped);
        }
    }
    if (!name.empty() && core_host(dll,library)) {
        // The core hosts and their advapi forwards are services, never
        // data exports. Reuse this lookup instead of searching twice.
        bool available = system_export(library,name);
        if (!available && system_export("advapi32.dll",name)) {
            library = "advapi32.dll";
            available = true;
        }
        return {std::move(library),std::move(name),available ? ImportBinding::Service : ImportBinding::Missing};
    }
    // COMBASE implements the COM library that OLE32 re-exports; programs
    // linked against combase reach the same ole32 services.
    if (library == "combase.dll" && !name.empty() && !system_export(library,name) &&
        system_export("ole32.dll",name))
        library = "ole32.dll";
    // The system's own components import the CRT's functions under a private
    // prefix (api-ms-win-crt-private).
    if (library == "ucrtbase.dll" && name.starts_with("_o_") && system_export(library,std::string_view(name).substr(3)))
        name.erase(0,3);
    // SHCORE holds the implementations that SHLWAPI and SHELL32 re-export.
    if (library == "shcore.dll" && !name.empty() && !system_export(library,name))
        for (auto host : {"shlwapi.dll","shell32.dll","ole32.dll"})
            if (system_export(host,name)) { library = host; break; }
    // NTDLL exports a subset of the C runtime for native code. Bind those
    // names to the CRT implementation the runtime already provides.
    if (library == "ntdll.dll" && !name.empty() && !system_export(library,name) &&
        ntdll_crt_export(name) && system_export("msvcrt.dll",name))
        library = "msvcrt.dll";
    // SHELL32 also exports a few ANSI functions under their undecorated
    // pre-Unicode names; Free Pascal's Windows units import those.
    if (library == "shell32.dll") {
        constexpr std::string_view ansi[]{"SHGetFileInfo","SHFileOperation","DragQueryFile",
            "SHGetPathFromIDList","SHBrowseForFolder","ShellExecuteEx","Shell_NotifyIcon"};
        if (std::ranges::find(ansi,name) != std::end(ansi)) name += 'A';
    }
    if (name.empty() && library == "oleaut32.dll") name = automation_ordinal(ordinal);
    if (name.empty() && library == "shlwapi.dll") {
        // The ordinals that the documentation of these functions gives.
        constexpr std::pair<unsigned,std::string_view> table[]{
            {1,"ParseURLA"},{2,"ParseURLW"},{7,"SHAllocShared"},{8,"SHLockShared"},{9,"SHUnlockShared"},{10,"SHFreeShared"},
            {12,"SHCreateMemStream"},{13,"GetAcceptLanguagesW"},{14,"GetAcceptLanguagesA"},{16,"SHCreateThread"},
            {168,"ConnectToConnectionPoint"},{169,"IUnknown_AtomicRelease"},{172,"IUnknown_GetWindow"},{174,"IUnknown_SetSite"},
            {176,"IUnknown_QueryService"},{199,"IUnknown_Set"},{215,"SHAnsiToUnicode"},{217,"SHUnicodeToAnsi"},{219,"QISearch"},
            {345,"SHAnsiToAnsi"},{346,"SHUnicodeToUnicode"},{353,"SHFormatDateTimeA"},{354,"SHFormatDateTimeW"},{437,"IsOS"},{487,"SHLoadIndirectString"}};
        for (const auto& [number,service] : table) if (number == ordinal) name = service;
    }
    // SHELL32 exports the item-ID list helpers by ordinal.
    if (name.empty() && library == "shell32.dll") {
        switch (ordinal) {
        case 3: name = "SHDefExtractIconA"; break;
        case 6: name = "SHDefExtractIconW"; break;
        case 71: name = "Shell_GetImageLists"; break;
        case 74: name = "SHCreateStdEnumFmtEtc"; break;
        case 180: name = "SHGetNewLinkInfoW"; break;
        case 680: name = "IsUserAnAdmin"; break;
        case 727: name = "SHGetImageList"; break;
        case 16: name = "ILFindLastID"; break;
        case 17: name = "ILRemoveLastID"; break;
        case 18: name = "ILClone"; break;
        case 21: name = "ILIsEqual"; break;
        case 23: name = "ILIsParent"; break;
        case 25: name = "ILCombine"; break;
        case 152: name = "ILGetSize"; break;
        case 155: name = "ILFree"; break;
        case 189: name = "ILCreateFromPathA"; break;
        case 190: name = "ILCreateFromPathW"; break;
        }
    }
    if (name.empty() && library == "comctl32.dll") {
        switch (ordinal) {
        case 6: name = "CreateStatusWindowA"; break;
        case 16: name = "CreateUpDownControl"; break;
        case 17: name = "InitCommonControls"; break;
        case 344: name = "TaskDialog"; break;
        case 345: name = "TaskDialogIndirect"; break;
        case 380: name = "LoadIconMetric"; break;
        case 381: name = "LoadIconWithScaleDown"; break;
        }
    }
    // Import libraries refer to this UXTHEME function by number only.
    if (name.empty() && library == "uxtheme.dll" && ordinal == 47) name = "DrawThemeBackgroundEx";
    // COMCTL32 historically exported the subclass helpers by ordinal.
    if (name.empty() && library == "comctl32.dll" && ordinal >= 410 && ordinal <= 413) {
        constexpr std::string_view helpers[]{
            "SetWindowSubclass","GetWindowSubclass","RemoveWindowSubclass","DefSubclassProc"
        };
        name = helpers[ordinal - 410];
    }
    if (name.empty()) name = SystemServices::ordinal(library,ordinal);
    if (name.empty()) name = Media::ordinal(library,ordinal);
    if (name.empty() && library == "riched20.dll" && ordinal >= 2 && ordinal <= 10) {
        constexpr std::string_view exports[]{
            "IID_IRichEditOle","IID_IRichEditOleCallback","CreateTextServices","IID_ITextServices",
            "IID_ITextHost","IID_ITextHost2","REExtendedRegisterClass","RichEdit10ANSIWndProc","RichEditANSIWndProc"
        };
        name = exports[ordinal - 2];
    }
    if (name.empty()) name = "#" + std::to_string(ordinal);
    ImportBinding::Kind kind;
    if (!system_library(library)) kind = ImportBinding::External;
    else if ((library == "msvcrt.dll" || library == "msvcr120.dll") && is_crt_data(name))
        kind = ImportBinding::Data;
    else if (library == "winscard.dll" && (name == "g_rgSCardT0Pci" || name == "g_rgSCardT1Pci" ||
                                           name == "g_rgSCardRawPci"))
        kind = ImportBinding::Data;
    else if (library == "msvcp140.dll" && msvcp_data_export(name)) kind = ImportBinding::Data;
    else if (is_richedit_data(library,name)) kind = ImportBinding::Data;
    else kind = system_export(library,name) ? ImportBinding::Service : ImportBinding::Missing;
    return {std::move(library),std::move(name),kind};
}

Va Runtime::resolve(GuestThread& t, Va base, std::string_view symbol, unsigned ordinal,
                    bool binding, unsigned depth, std::optional<std::uint16_t> hint) {
    std::lock_guard lock(modules_mutex_);
    if (depth > 32) throw LoadError(127,"cyclic PE forwarder chain");
    auto found = modules_.find(base);
    if (found == modules_.end() || ordinal > 65535) return 0;
    auto& mod = found->second;
    if (mod.image) {
        const auto exp = mod.image->export_target(symbol,ordinal,hint);
        if (!exp) return 0;
        if (exp->forwarder.empty()) return base + exp->rva;
        std::string_view forwarder = exp->forwarder;
        const auto dot = forwarder.rfind('.');
        if (dot == forwarder.npos) return 0;
        const auto target = load(t,forwarder.substr(0,dot),false,false,0,&mod);
        auto name = forwarder.substr(dot+1);
        unsigned number = 0;
        if (name.starts_with('#')) {
            auto [end,error] = std::from_chars(name.data()+1,name.data()+name.size(),number);
            if (error != std::errc{} || end != name.data()+name.size()) return 0;
            name = {};
        }
        return resolve(t,target,name,number,binding,depth+1);
    }
    // Many modules import the same names, and the classification searches
    // the tables of every service.
    // Import libraries normally list names in ascending order. The end
    // hint then serves both the miss check and insertion.
    const auto known = !mod.resolved.empty() && mod.resolved.rbegin()->first < symbol
        ? mod.resolved.end() : mod.resolved.lower_bound(symbol);
    if (known != mod.resolved.end() && known->first == symbol)
        return binding || known->second.available ? known->second.address : 0;
    auto entry = classify_import(mod.name,symbol,ordinal);
    const auto& name = entry.target;
    if (entry.kind == ImportBinding::Data)
        return entry.library == "winscard.dll" ? smartcard_data(name)
             : entry.library == "msvcp140.dll" ? msvcp_data(name)
             : is_richedit_data(entry.library,name) ? richedit_data(name) : crt_data(name);
    // A cached static import can be an unsupported-service trap. Never
    // publish that slot as an export to a dynamic caller.
    const bool available = entry.kind == ImportBinding::Service;
    if (!binding && !available) return 0;
    // Until the first alias or ordinal, requested names and service names
    // are identical. Keep one map for this common case. On the first
    // divergence seed the service index so aliases reuse earlier slots.
    if (mod.symbols.empty()) {
        if (symbol == name) {
            const auto address = register_service(entry.library,name,!available);
            mod.resolved.emplace_hint(known,std::move(entry.target),Module::Resolved{address,available});
            return address;
        }
        decltype(mod.symbols) symbols;
        for (const auto& [key,slot] : mod.resolved)
            symbols.emplace_hint(symbols.end(),key,slot.address);
        mod.symbols.swap(symbols);
    }
    auto existing = mod.symbols.lower_bound(name);
    // The guest can only reach a named native service through a registered
    // slot. Unimplemented static imports fail at first use with the full name.
    if (existing == mod.symbols.end() || existing->first != name) {
        const auto address = register_service(entry.library,name,!available);
        existing = mod.symbols.emplace_hint(existing,std::move(entry.target),address);
    }
    // Every ordinal has the same, empty name.
    if (!symbol.empty()) mod.resolved.emplace_hint(known,symbol,Module::Resolved{existing->second,available});
    return existing->second;
}

Va Runtime::register_service(std::string_view library, std::string_view name, bool unavailable) {
    std::lock_guard lock(addresses_mutex_);
    if (next_service_ >= service_base+second_address) throw std::runtime_error("Win32 service table exhausted");
    const Va address = std::exchange(next_service_,next_service_+16);
    add_service(address,library,name,unavailable);
    return address;
}

void Runtime::add_service(Va address, std::string_view library, std::string_view name, bool unavailable) {
    const auto hot = unavailable || options_.trace ? HotService{} : HotServices::find(library,name);
    const auto item = services_.try_emplace(services_.end(),address,
                                            Service{std::string(library),std::string(name),unavailable},hot);
    service_index_.insert(address,&item->second);
    if (address >= service_base+second_address) return;
    auto& stub = stubs_[(address-service_base)/page_size];
    if (stub == Stub::None) {
        static constexpr auto code = []() consteval {
            std::array<std::uint8_t,page_size> page{};
            for (auto& b : page) b = 0xcc;
            constexpr std::uint32_t dist = static_cast<std::uint32_t>(second_address - 10);
            for (std::size_t at = 0; at < page.size(); at += 16) {
                page[at+0] = 0x0f; page[at+1] = 0x1f; page[at+2] = 0x44;
                page[at+3] = 0x00; page[at+4] = 0x00; page[at+5] = 0xe9;
                page[at+6] = static_cast<std::uint8_t>(dist);
                page[at+7] = static_cast<std::uint8_t>(dist >> 8);
                page[at+8] = static_cast<std::uint8_t>(dist >> 16);
                page[at+9] = static_cast<std::uint8_t>(dist >> 24);
            }
            return page;
        }();
        const auto page = address & ~(page_size-1);
        memory_.map(page,page_size,Read | Write);
        memory_.write(page,code);
        memory_.protect(page,page_size,Read | Execute);
        stub = Stub::Mapped;
    }
    if (stub == Stub::Open) {
        add_service(address+second_address,library,name,unavailable);
        service_index_.insert(address,nullptr);
    }
}

void Runtime::open_stubs(Va page) {
    std::lock_guard lock(addresses_mutex_);
    auto& stub = stubs_.at((page-service_base)/page_size);
    if (stub != Stub::Mapped) return;
    std::vector<std::pair<Va,const Service*>> found;
    for (auto it = services_.lower_bound(page); it != services_.end() && it->first < page+page_size; ++it)
        found.emplace_back(it->first,&it->second);
    // First the second addresses, then the code that jumps there.
    for (const auto& [address,service] : found)
        add_service(address+second_address,service->library,service->name,service->unavailable);
    stub = Stub::Open;
    stubs_open_ = true;
    for (const auto& [address,service] : found) service_index_.insert(address,nullptr);
}

// A service at the address it has in the parent process.
void Runtime::adopt_service(Va address, std::string_view library, std::string_view name, bool unavailable) {
    std::lock_guard lock(addresses_mutex_);
    if (address < service_base || address >= service_base+second_address || address % 16 || services_.contains(address)) return;
    add_service(address,library,name,unavailable);
    next_service_ = std::max(next_service_,address+16);
}

namespace {
// Doubly linked LIST_ENTRY operations on guest memory.
void write_va(Memory& m, Va addr, Va value) {
    if (auto* p = direct_span(m,addr,sizeof(Va),fast_write)) std::memcpy(p,&value,sizeof(Va));
    else m.write(addr,value);
}
Va read_va(Memory& m, Va addr) {
    if (const auto* p = direct_span(m,addr,sizeof(Va),fast_read)) {
        Va v;
        std::memcpy(&v,p,sizeof(Va));
        return v;
    }
    return m.read<Va>(addr);
}
void list_init(Memory& m, Va head) {
    const std::array<Va,2> links{head,head};
    if (auto* p = direct_span(m,head,sizeof(links),fast_write)) std::memcpy(p,links.data(),sizeof(links));
    else m.write(head,links);
}
void list_append(Memory& m, Va head, Va link) {
    const auto last = read_va(m,head+8);
    const std::array<Va,2> links{head,last};
    if (auto* p = direct_span(m,link,sizeof(links),fast_write)) std::memcpy(p,links.data(),sizeof(links));
    else m.write(link,links);
    write_va(m,last,link);
    write_va(m,head+8,link);
}
void list_remove(Memory& m, Va link) {
    const auto next = read_va(m,link), prior = read_va(m,link+8);
    if (!next || !prior) return;
    write_va(m,prior,next);
    write_va(m,next+8,prior);
    list_init(m,link);
}
} // namespace

// PEB->Ldr lists the modules in load, memory and initialization order with
// x64 LDR_DATA_TABLE_ENTRY records. Programs and crash reporters walk them
// directly; the records are rebuilt here and never read back.
void Runtime::ldr_link(Module& m) {
    if (!read_va(memory_,peb+0x18)) {
        memory_.write<std::uint32_t>(loader_data,0x58);
        memory_.write<std::uint8_t>(loader_data+4,1);
        for (Va head : {loader_data+0x10,loader_data+0x20,loader_data+0x30}) list_init(memory_,head);
        write_va(memory_,peb+0x18,loader_data);
    }
    const auto fallback = m.path.empty() ? utf16(m.name) : std::u16string{};
    const std::u16string_view path = m.path.empty() ? fallback : m.path;
    const auto base_name = path.substr(path.find_last_of(u"\\/")+1);
    constexpr Va record = 0x140;
    const auto bytes = record + (path.size() + base_name.size() + 2) * 2;
    const auto entry = vm_.allocate(bytes,true);
    if (!entry) throw LoadError(8,"loader entry allocation failed");
    m.ldr_entry = entry;
    // The allocator already zeroed the record, including both terminators.
    // Keep ordered and non-flat memory on the checked write path.
    auto* raw = direct_span(memory_,entry,bytes,fast_write);
    auto put = [&](std::size_t off, const auto& val) {
        if (raw) std::memcpy(raw + off,&val,sizeof(val));
        else memory_.write(entry + off,val);
    };
    for (Va off : {Va{0},Va{0x10},Va{0x20},Va{0x70},Va{0xa0}}) {
        const std::array<Va,2> self{entry + off,entry + off};
        put(off,self);
    }
    const auto size = m.image ? m.image->size() : 0x10000u;
    put(0x30,m.base);
    put(0x38,m.image && m.image->entry_rva() ? m.base + m.image->entry_rva() : Va{});
    put(0x40,static_cast<std::uint32_t>(size));
    auto put_str = [&](std::size_t at, std::size_t buf_off, std::u16string_view text) {
        if (raw) std::memcpy(raw + buf_off,text.data(),text.size()*2);
        else memory_.write(entry+buf_off,text.data(),text.size()*2);
        put(at,static_cast<std::uint16_t>(text.size()*2));
        put(at+2,static_cast<std::uint16_t>(text.size()*2+2));
        put(at+8,entry + buf_off);
    };
    put_str(0x48,record,path);
    put_str(0x58,record + (path.size()+1)*2,base_name);
    const bool dll = !m.image || m.image->is_dll();
    put(0x68,dll ? 0x4u : 0u); // LDRP_IMAGE_DLL
    put(0x6c,std::uint16_t{0xffff});
    put(0x6e,static_cast<std::uint16_t>(m.tls_index < static_tls_.size() ? 0xffff : 0));
    put(0xf8,m.image ? m.image->preferred_base() : m.base);
    put(0x114,std::uint32_t{1});
    list_append(memory_,loader_data+0x10,entry);
    list_append(memory_,loader_data+0x20,entry+0x10);
}

void Runtime::ldr_initialized(Module& m) {
    if (!m.ldr_entry) return;
    memory_.write<std::uint32_t>(m.ldr_entry+0x68,memory_.read<std::uint32_t>(m.ldr_entry+0x68) | 0x80000);
    memory_.write<std::uint16_t>(m.ldr_entry+0x6e,m.tls_index < static_tls_.size() ? 0xffff : 0);
    if (m.image && !m.image->is_dll()) return; // the EXE is not in initialization order
    list_append(memory_,loader_data+0x30,m.ldr_entry+0x20);
}

void Runtime::ldr_unlink(Module& m) {
    if (!m.ldr_entry) return;
    for (Va link : {m.ldr_entry,m.ldr_entry+0x10,m.ldr_entry+0x20}) list_remove(memory_,link);
    vm_.release(std::exchange(m.ldr_entry,Va{}));
}

void Runtime::discard_module(Va base) {
    auto& m = modules_.at(base);
    if (cache_) cache_->discard_image(base);
    ldr_unlink(m);
    if (m.tls_index < static_tls_.size()) {
        for (const auto& [teb,storage] : m.tls_storage) {
            memory_.write<Va>(teb + 0x3000 + 8ull * m.tls_index,0);
            vm_.release(storage);
        }
        static_tls_[m.tls_index] = false;
    }
    std::erase(order_,base);
    module_records(core_mutex_,core_state_).erase(base);
    resources_.unload(base);
    vm_.unregister_image(base);
    {
        std::lock_guard addresses(addresses_mutex_);
        images_.erase(base);
    }
    memory_.unmap(base,m.image->size());
    const auto [first,last] = names_.equal_range(m.name);
    for (auto it=first; it!=last; ++it) {
        if (it->second==base) { names_.erase(it); break; }
    }
    modules_.erase(base);
}

void Runtime::collect_modules(GuestThread& t) {
    // Defer nested FreeLibrary work until the current DllMain returns.
    if (collecting_) return;
    collecting_ = true;
    struct Reset { bool& busy; ~Reset() { busy=false; } } reset{collecting_};
    for (;;) {
        std::set<Va> live;
        std::vector<Va> pending;
        for (const auto& [base,m] : modules_) {
            if (m.pinned || m.references || m.activating) pending.push_back(base);
        }
        while (!pending.empty()) {
            const auto base = pending.back();
            pending.pop_back();
            if (!live.insert(base).second) continue;
            const auto& m = modules_.at(base);
            pending.insert(pending.end(),m.dependencies.begin(),m.dependencies.end());
        }
        // Keep every image mapped throughout detach so circular imports
        // are callable in either direction until all callbacks finish.
        std::vector<Va> dead;
        for (auto& [base,m] : modules_) {
            if (live.contains(base)) continue;
            m.detaching = true;
            dead.push_back(base);
        }
        if (dead.empty()) return;
        const auto order = order_;
        for (auto it=order.rbegin(); it!=order.rend(); ++it) {
            auto& m = modules_.at(*it);
            if (m.detaching && m.initialized) {
                m.initialized = false;
                notify(t,m,0);
            }
        }
        for (auto base : dead) discard_module(base);
    }
}

bool Runtime::unload(GuestThread& t, Va base) {
    std::lock_guard lock(modules_mutex_);
    if (base & 3) return resources_.free_datafile(vm_,base);
    auto it = modules_.find(base);
    if (it == modules_.end() || it->second.detaching || !it->second.initialized) return false;
    auto& m = it->second;
    if (m.references) --m.references;
    if (!m.pinned && !m.references) collect_modules(t);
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
                if (auto base = lookup(requested)) {
                    ++modules_.at(base).references;
                    return base;
                }
                auto source = library_paths_.load_datafile(requested,flags);
                return resources_.map_datafile(memory_,vm_,source.layout,std::move(source.file));
            } catch (const FileError& e) { c.error(e.code); }
            catch (const MemoryFault&) { c.error(998); }
            catch (const std::bad_alloc&) { c.error(8); }
            return 0;
        }
        std::lock_guard lock(modules_mutex_);
        auto report = [&](const char* reason) {
            if (options_.trace && c.arg(0))
                std::fprintf(stderr,"  %s %s failed: %s\n",std::string(name).c_str(),path().c_str(),reason);
        };
        try {
            auto result = c.arg(0) ? load(t,path(),false,false,flags) : 0;
            if (!result) { c.error(126); report("not found"); }
            return result;
        } catch (const LoadError& e) {
            collect_modules(t);
            c.error(e.code);
            report(e.what());
        } catch (const PeError& e) {
            collect_modules(t);
            c.error(193);
            report(e.what());
        }
        return 0;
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
    if (name == "DisableThreadLibraryCalls") {
        // A module with static TLS needs its thread calls. The documentation
        // has the request fail then; Windows 11 ignores it and reports success.
        std::lock_guard lock(modules_mutex_);
        const auto found = modules_.find(c.arg(0));
        if (found == modules_.end()) {
            c.error(126);
            return 0;
        }
        if (found->second.image && found->second.image->tls()) return 1;
        module_records(core_mutex_,core_state_)[found->first].thread_library_calls_disabled = true;
        return 1;
    }
    if (name == "RtlPcToFileHeader") {
        // Only loaded images have a file header; dynamic tables do not.
        const auto info = module_for(c.arg(0));
        std::lock_guard lock(modules_mutex_);
        const auto base = info && modules_.contains(info->base) ? info->base : 0;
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
            base = mod && modules_.contains(mod->base) ? mod->base : 0;
        } else if (c.arg(1)) {
            const auto requested = name.back() == 'A' ? c.narrow(c.arg(1)) : utf8(c.wide(c.arg(1)));
            base = lookup(requested);
            if (!base) base = resident(t,requested);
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
        try { // a loaded module, or an image file that is only mapped as data
            if (!p || memory_.read<std::uint16_t>(p) != 0x5a4d) return 0;
            const auto offset = memory_.read<unsigned>(p+0x3c);
            return offset < 0x10000000 && memory_.read<unsigned>(p+offset) == 0x4550 ? p+offset : 0;
        } catch (const MemoryFault&) { return 0; }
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
        Va base = image_base_;
        if (c.arg(0)) {
            const auto requested = path();
            base = lookup(requested);
            if (!base) base = resident(t,requested);
        }
        if (!base) c.error(126);
        return base;
    }
    if (name == "GetProcAddress") {
        const auto address = c.arg(1);
        std::lock_guard lock(modules_mutex_);
        try {
            const auto value = address <= 65535 ? resolve(t,c.arg(0),{},address,false)
                                                : resolve(t,c.arg(0),c.narrow(address),0,false);
            if (!value) {
                c.error(127);
                if (options_.trace) {
                    std::lock_guard names(modules_mutex_);
                    const auto found = modules_.find(c.arg(0));
                    std::fprintf(stderr,"GetProcAddress miss %s!%s\n",
                        found == modules_.end() ? "?" : found->second.name.c_str(),
                        address <= 65535 ? ("#" + std::to_string(address)).c_str() : c.narrow(address).c_str());
                }
            }
            return value;
        } catch (const LoadError& e) {
            collect_modules(t);
            c.error(e.code);
        } catch (const PeError&) {
            collect_modules(t);
            c.error(193);
        }
        return 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64

namespace transmute::win64 {
namespace {
constexpr std::array<std::string_view,22> loader_names{
    "LdrFindEntryForAddress","LdrGetDllHandle","LdrGetProcedureAddress","LdrLoadDll",
    "LdrLockLoaderLock","LdrRegisterDllNotification","LdrUnloadDll","LdrUnlockLoaderLock",
    "LdrUnregisterDllNotification","NtAdjustPrivilegesToken","NtOpenProcessToken",
    "NtOpenProcessTokenEx","NtQueryInformationToken","NtTerminateProcess","RtlAcquirePebLock",
    "RtlDllShutdownInProgress","RtlReleasePebLock","ZwAdjustPrivilegesToken","ZwOpenProcessToken",
    "ZwOpenProcessTokenEx","ZwQueryInformationToken","ZwTerminateProcess"
};
static_assert(std::ranges::is_sorted(loader_names));
} // namespace

bool Runtime::loader_export(std::string_view library, std::string_view name) {
    if (name == "GetProcessVersion") return library == "kernel32.dll" || library == "kernelbase.dll";
    return library == "ntdll.dll" && std::binary_search(loader_names.begin(),loader_names.end(),name);
}

// The native loader interface over the same module table as LoadLibrary.
// Loader-lock and DLL-notification calls succeed; notifications are not
// delivered, which Windows also permits for a callback registered late.
std::optional<Va> Runtime::loader_api(std::string_view name, Call& c, GuestThread& t) {
    constexpr Va dll_not_found = 0xc0000135, procedure_not_found = 0xc000007a, ordinal_not_found = 0xc0000138,
                 invalid_parameter = 0xc000000d, no_more_entries = 0x8000001a, access_violation = 0xc0000005;
    auto& m = c.memory;
    if (name == "GetProcessVersion") {
        // The subsystem version from the image's optional header.
        const auto pid = static_cast<std::uint32_t>(c.arg(0));
        std::array<std::uint16_t,2> version{};
        if (!pid || pid == ProcessApi::current_id()) {
            const auto header = image_base_ + m.read<std::uint32_t>(image_base_ + 0x3c);
            version = {m.read<std::uint16_t>(header + 24 + 50), m.read<std::uint16_t>(header + 24 + 48)};
        } else {
            std::optional<std::u16string> path;
            for (const auto& child : process_.other_processes()) if (child.id == pid) path = child.path;
            if (!path) { c.error(87); return 0; }
            try {
                auto file = files_.open(*path, 0x80000000u, 1, 3);
                std::array<unsigned char,4> offset{};
                file->read_at(offset.data(), 4, 0x3c);
                std::uint32_t at{};
                std::memcpy(&at, offset.data(), 4);
                std::array<unsigned char,4> fields{};
                file->read_at(fields.data(), 4, at + 24 + 48);
                version = {std::uint16_t(fields[2] | fields[3] << 8), std::uint16_t(fields[0] | fields[1] << 8)};
            } catch (const FileError& e) { c.error(e.code); return 0; }
        }
        return Va{version[1]} << 16 | version[0];
    }
    if (!std::binary_search(loader_names.begin(),loader_names.end(),name)) return std::nullopt;
    auto counted = [&](Va string) {
        // UNICODE_STRING: byte length, capacity, buffer.
        const auto bytes = m.read<std::uint16_t>(string);
        std::u16string text(bytes / 2, u'\0');
        if (bytes) m.read(m.read<Va>(string + 8), text.data(), bytes & ~1u);
        return text;
    };
    try {
        if (name == "LdrLoadDll" || name == "LdrGetDllHandle") {
            if (!c.arg(2) || !c.arg(3)) return invalid_parameter;
            const auto file = utf8(counted(c.arg(2)));
            Va base{};
            if (name == "LdrLoadDll") {
                try { base = load(t,file,false,false,0); }
                catch (const LoadError&) { collect_modules(t); }
                catch (const PeError&) { collect_modules(t); return Va{0xc000007b}; }
            } else base = lookup(file);
            if (!base) return dll_not_found;
            m.write(c.arg(3),base);
            return 0;
        }
        if (name == "LdrUnloadDll") return unload(t,c.arg(0)) ? 0 : dll_not_found;
        if (name == "LdrGetProcedureAddress") {
            std::string symbol;
            if (c.arg(1)) {
                const auto bytes = m.read<std::uint16_t>(c.arg(1));
                symbol.resize(bytes);
                if (bytes) m.read(m.read<Va>(c.arg(1) + 8), symbol.data(), bytes);
            }
            if (!c.arg(3) || (symbol.empty() && !c.arg(2))) return invalid_parameter;
            const auto address = resolve(t,c.arg(0),symbol,symbol.empty() ? unsigned(c.arg(2)) : 0,false);
            if (!address) {
                std::lock_guard lock(modules_mutex_);
                if (!modules_.contains(c.arg(0))) return dll_not_found;
                return symbol.empty() ? ordinal_not_found : procedure_not_found;
            }
            m.write(c.arg(3),address);
            return 0;
        }
        if (name == "LdrFindEntryForAddress") {
            std::lock_guard lock(modules_mutex_);
            for (const auto& [base,module] : modules_) {
                const Va size = module.image ? module.image->size() : 0x10000;
                if (c.arg(0) >= base && c.arg(0) - base < size && module.ldr_entry) {
                    m.write(c.arg(1),module.ldr_entry);
                    return 0;
                }
            }
            return no_more_entries;
        }
        if (name == "LdrLockLoaderLock") {
            // (flags, disposition, cookie). Disposition 1: acquired.
            if (std::uint32_t(c.arg(0)) & ~3u) return invalid_parameter;
            if (c.arg(1)) m.write<std::uint32_t>(c.arg(1),1);
            if (c.arg(2)) m.write<Va>(c.arg(2),0x10000000ull | c.thread_id());
            return 0;
        }
        if (name == "LdrUnlockLoaderLock") return std::uint32_t(c.arg(0)) & ~1u ? invalid_parameter : 0;
        if (name == "LdrRegisterDllNotification") {
            if (std::uint32_t(c.arg(0)) || !c.arg(1) || !c.arg(3)) return invalid_parameter;
            m.write<Va>(c.arg(3),c.arg(1));
            return 0;
        }
        if (name == "LdrUnregisterDllNotification") return c.arg(0) ? 0 : invalid_parameter;
        if (name == "RtlAcquirePebLock" || name == "RtlReleasePebLock") return 0;
        if (name == "RtlDllShutdownInProgress") return 0;
        if (name.find("ProcessToken") != name.npos || name.ends_with("PrivilegesToken") ||
            name.ends_with("InformationToken")) {
            // The NT token services over the Win32 token model, with the
            // Win32 errors mapped to NTSTATUS.
            std::string op;
            std::vector<Va> args;
            if (name.find("ProcessToken") != name.npos) {
                op = "OpenProcessToken";
                args = {c.arg(0), c.arg(1), c.arg(name.ends_with("Ex") ? 3 : 2)};
            } else if (name.ends_with("PrivilegesToken")) {
                op = "AdjustTokenPrivileges";
                args = {c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5)};
            } else {
                op = "GetTokenInformation";
                args = {c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4)};
            }
            Call proxy(m,args);
            const auto ok = platform_.dispatch(op,proxy,t.cpu.gs_base).value_or(0);
            const auto error = proxy.error();
            if (ok) return op == "AdjustTokenPrivileges" && error == 1300 ? 0x106u : 0u; // STATUS_NOT_ALL_ASSIGNED
            switch (error) {
            case 6: return 0xc0000008u;   // STATUS_INVALID_HANDLE
            case 5: return 0xc0000022u;   // STATUS_ACCESS_DENIED
            case 122: return 0xc0000023u; // STATUS_BUFFER_TOO_SMALL
            case 87: return invalid_parameter;
            case 998: return access_violation;
            default: return 0xc0000001u;
            }
        }
        if (name == "NtTerminateProcess" || name == "ZwTerminateProcess") {
            const auto handle = c.arg(0);
            if (handle == UINT64_MAX) {
                exit_process(t,std::uint32_t(c.arg(1)),true);
                return 0;
            }
            // A null handle ends the other threads of this process; they
            // finish with the process, so nothing is done early here.
            if (!handle) return 0;
            const std::array<Va,2> args{handle,c.arg(1)};
            Call proxy(m,args);
            if (process_.dispatch("TerminateProcess",proxy).value_or(0)) return 0;
            const auto error = proxy.error();
            return error == 6 ? 0xc0000008u : error == 5 ? 0xc0000022u : 0xc0000001u;
        }
    } catch (const MemoryFault&) {
        return access_violation;
    }
    return std::nullopt;
}

} // namespace transmute::win64
