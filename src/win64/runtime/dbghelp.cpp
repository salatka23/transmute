// DbgHelp symbol and stack services for the calling process, from the
// Microsoft Learn reference. No PDB files are read: symbols come from the
// export tables of loaded modules, the same "export symbols" Windows falls
// back to, so there is never source line information. Stack walks follow
// the x64 unwind data.
#include "win64/runtime/service_util.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Context = CoreOps::Context;
using Handler = CoreOps::Handler;
using Entry = CoreOps::Entry;
constexpr std::string_view D = "dbghelp.dll", N = "ntdll.dll";
constexpr unsigned invalid_handle = 6, invalid_parameter = 87, module_not_found = 126, invalid_address = 487;
constexpr Dword undecorate_option = 2, export_symbols = 4;

struct Session {
    std::mutex mutex;
    std::vector<Va> initialized;
    std::atomic<Dword> options{undecorate_option};
};
Session& session(Context& x) { return CoreOps::state<Session>(x,"dbghelp"); }

bool initialized(Context& x) {
    auto& state = session(x);
    std::lock_guard lock(state.mutex);
    if (std::ranges::find(state.initialized,x.arg(0)) != state.initialized.end()) return true;
    x.c.error(invalid_handle);
    return false;
}

// The qualified name of a simple decorated symbol: ?method@Class@space@@...
// Templates, operators and special names stay decorated, as names the
// undecorator rejects do.
std::string qualified_name(std::string_view symbol) {
    if (!symbol.starts_with('?') || symbol.starts_with("??")) return std::string(symbol);
    const auto end = symbol.find("@@");
    if (end == symbol.npos) return std::string(symbol);
    std::string name;
    name.reserve(end + 16);
    std::size_t last = end;
    while (last > 0) {
        const auto separator = symbol.rfind('@',last-1);
        const auto start = separator == symbol.npos ? 1 : separator+1;
        const auto part = symbol.substr(start,last-start);
        if (part.empty() || (part[0] >= '0' && part[0] <= '9') || part[0] == '?') return std::string(symbol);
        if (!name.empty()) name += "::";
        name += part;
        if (start == 1) break;
        last = separator;
    }
    return name;
}

struct Image {
    Va base{};
    Dword size{};
    std::u16string path;
};
struct Symbol { Va address{}, module{}; std::string name; };

} // namespace

struct DebugHelp {
    static std::optional<Va> base_of(Context& x, Va address) {
        std::lock_guard lock(x.r.modules_mutex_);
        for (const auto& [base,module] : x.r.modules_)
            if (module.image && address >= base && address-base < module.image->size())
                return base;
        return std::nullopt;
    }
    static std::optional<Image> image(Context& x, Va address) {
        std::lock_guard lock(x.r.modules_mutex_);
        for (const auto& [base,module] : x.r.modules_)
            if (module.image && address >= base && address-base < module.image->size())
                return Image{base,module.image->size(),module.path};
        return std::nullopt;
    }
    static std::vector<Image> all_images(Context& x) {
        std::lock_guard lock(x.r.modules_mutex_);
        std::vector<Image> out;
        out.reserve(x.r.modules_.size());
        for (const auto& [base,module] : x.r.modules_)
            if (module.image) out.push_back(Image{base,module.image->size(),module.path});
        return out;
    }
    static std::optional<Symbol> nearest(Context& x, Va address) {
        std::lock_guard lock(x.r.modules_mutex_);
        for (const auto& [base,module] : x.r.modules_) {
            if (!module.image || address < base || address-base >= module.image->size()) continue;
            const PeExport* best = nullptr;
            for (const auto& item : module.image->exports())
                if (item.rva && !item.name.empty() && item.rva <= address-base && (!best || item.rva > best->rva))
                    best = &item;
            if (!best) return std::nullopt;
            return Symbol{base+best->rva,base,best->name};
        }
        return std::nullopt;
    }
    static std::optional<Symbol> named(Context& x, std::string_view name) {
        const auto bang = name.find('!');
        const auto wide_mod = bang == name.npos ? std::u16string{} : service::widen(name.substr(0,bang));
        if (bang != name.npos) name.remove_prefix(bang+1);
        std::lock_guard lock(x.r.modules_mutex_);
        for (const auto& [base,module] : x.r.modules_) {
            if (!module.image) continue;
            if (!wide_mod.empty() && !service::same(stem(module.path),wide_mod)) continue;
            for (const auto& item : module.image->exports())
                if (item.rva && item.name == name) return Symbol{base+item.rva,base,item.name};
        }
        return std::nullopt;
    }
    static std::u16string_view stem(std::u16string_view path) {
        const auto slash = path.find_last_of(u"\\/");
        const auto name = slash == path.npos ? path : path.substr(slash+1);
        const auto dot = name.rfind(u'.');
        return dot == name.npos ? name : name.substr(0,dot);
    }
};

namespace {

// SYMBOL_INFO: MaxNameLen counts characters including the terminator.
void write_symbol(Context& x, Va info, const Symbol& symbol, bool wide) {
    std::string undecorated;
    std::string_view name = symbol.name;
    if (session(x).options & undecorate_option) {
        undecorated = qualified_name(symbol.name);
        name = undecorated;
    }
    const auto capacity = x.m.read<Dword>(info+80);
    x.m.write<Dword>(info+4,0);
    x.m.write<Dword>(info+28,0);
    x.m.write<Va>(info+32,symbol.module);
    x.m.write<Dword>(info+40,0x200); // SYMFLAG_EXPORT
    x.m.write<Va>(info+48,0);
    x.m.write<Va>(info+56,symbol.address);
    x.m.write<Dword>(info+72,10); // SymTagPublicSymbol
    x.m.write<Dword>(info+76,static_cast<Dword>(name.size()));
    if (!capacity) return;
    const auto len = std::min<std::size_t>(name.size(),capacity-1);
    if (!wide) {
        if (len) x.m.write(info+84,name.data(),len);
        x.m.write<char>(info+84+len,'\0');
        return;
    }
    std::array<char16_t,256> small_buf;
    std::u16string heap_buf;
    char16_t* dst = len+1 <= small_buf.size() ? small_buf.data() : (heap_buf.resize(len+1), heap_buf.data());
    for (std::size_t i = 0; i < len; ++i) dst[i] = static_cast<unsigned char>(name[i]);
    dst[len] = u'\0';
    x.m.write(info+84,dst,(len+1)*2);
}
template<bool Wide> Va symbol_from_address(Context& x) {
    // (process, address, displacement*, SYMBOL_INFO*)
    if (!initialized(x)) return 0;
    if (!x.arg(3)) return x.fail(invalid_parameter);
    const auto symbol = DebugHelp::nearest(x,x.arg(1));
    if (!symbol) return x.fail(DebugHelp::base_of(x,x.arg(1)) ? invalid_address : module_not_found);
    if (x.arg(2)) x.m.write<Va>(x.arg(2),x.arg(1)-symbol->address);
    write_symbol(x,x.arg(3),*symbol,Wide);
    return 1;
}
template<bool Wide> Va symbol_from_name(Context& x) {
    if (!initialized(x)) return 0;
    if (!x.arg(1) || !x.arg(2)) return x.fail(invalid_parameter);
    const auto symbol = DebugHelp::named(x,service::narrow(service::text(x,x.arg(1),Wide)));
    if (!symbol) return x.fail(module_not_found);
    write_symbol(x,x.arg(2),*symbol,Wide);
    return 1;
}
// SymGetSymFromAddr64 with IMAGEHLP_SYMBOL64 {size, address, size, flags,
// max name length, name[]}.
Va old_symbol(Context& x) {
    if (!initialized(x)) return 0;
    const auto symbol = DebugHelp::nearest(x,x.arg(1));
    if (!symbol) return x.fail(module_not_found);
    if (x.arg(2)) x.m.write<Va>(x.arg(2),x.arg(1)-symbol->address);
    const auto info = x.arg(3);
    std::string undecorated;
    std::string_view name = symbol->name;
    if (session(x).options & undecorate_option) {
        undecorated = qualified_name(symbol->name);
        name = undecorated;
    }
    const auto capacity = x.m.read<Dword>(info+24);
    x.m.write<Va>(info+8,symbol->address);
    x.m.write<Dword>(info+16,0);
    x.m.write<Dword>(info+20,0x200);
    if (capacity) {
        const auto len = std::min<std::size_t>(name.size(),capacity-1);
        if (len) x.m.write(info+28,name.data(),len);
        x.m.write<char>(info+28+len,'\0');
    }
    return 1;
}
template<bool Wide> Va module_info(Context& x) {
    // (process, address, IMAGEHLP_MODULE64*)
    if (!initialized(x)) return 0;
    const auto info = x.arg(2);
    if (!info) return x.fail(invalid_parameter);
    const unsigned unit = Wide ? 2 : 1;
    const auto size = x.m.read<Dword>(info);
    const Dword minimum = 36 + unit*(32+256+256);
    if (size < minimum) return x.fail(invalid_parameter);
    const auto image = DebugHelp::image(x,x.arg(1));
    if (!image) return x.fail(module_not_found);
    const auto headers = x.m.read<Dword>(image->base+0x3c);
    service::Block block(size);
    block.put(0,size);
    block.put(8,image->base);
    block.put(16,image->size);
    block.put(20,x.m.read<Dword>(image->base+headers+8));   // TimeDateStamp
    block.put(24,x.m.read<Dword>(image->base+headers+88));  // CheckSum
    block.put(32,export_symbols);
    block.fixed(36,DebugHelp::stem(image->path),32,Wide);
    block.fixed(36+unit*32,image->path,256,Wide);
    block.fixed(36+unit*(32+256),image->path,256,Wide);
    block.write(x.m,info);
    return 1;
}
Va initialize(Context& x) {
    auto& state = session(x);
    std::lock_guard lock(state.mutex);
    if (std::ranges::find(state.initialized,x.arg(0)) != state.initialized.end()) return x.fail(invalid_parameter);
    state.initialized.push_back(x.arg(0));
    return 1;
}
Va no_line(Context& x) { return initialized(x) ? x.fail(invalid_address) : 0; }

// Replaces an x64 CONTEXT with its caller's. False at the end of the stack.
bool unwind(Context& x, Va context) {
    const auto pc = x.m.read<Va>(context+0xf8);
    if (!pc) return false;
    try {
        const auto out = CoreOps::scratch(x,64);
        const auto function = CoreOps::invoke(x,N,"RtlLookupFunctionEntry",{pc,out.address,0});
        if (function) {
            CoreOps::invoke(x,N,"RtlVirtualUnwind",{0,x.m.read<Va>(out.address),pc,function,context,
                                                    out.address+16,out.address+24,0});
        } else {
            const auto stack = x.m.read<Va>(context+0x98);
            x.m.write<Va>(context+0xf8,x.m.read<Va>(stack));
            x.m.write<Va>(context+0x98,stack+8);
        }
    } catch (const MemoryFault&) {
        return false;
    }
    return x.m.read<Va>(context+0xf8) != 0;
}
Va stack_walk(Context& x) {
    // (machine, process, thread, STACKFRAME64*, CONTEXT*, ...). The first
    // call reports the context's own frame; every later one its caller.
    if (x.arg32(0) != 0x8664) return x.fail(invalid_parameter);
    const auto frame = x.arg(3), context = x.arg(4);
    constexpr Va started_field = 128;  // STACKFRAME64::Reserved[0]
    constexpr Va context_size = 1232;
    constexpr Va started = 0x57414c4b;
    if (x.m.read<Va>(frame+started_field) == started) {
        if (!unwind(x,context)) return 0;
    } else if (!x.m.read<Va>(context+0xf8)) return 0;
    const auto pc = x.m.read<Va>(context+0xf8), stack = x.m.read<Va>(context+0x98);
    if (!(x.m.rights(stack) & Read)) return 0;
    const auto copy = CoreOps::scratch(x,context_size+16);
    const auto next = (copy.address+15) & ~Va{15};
    std::array<std::uint8_t,context_size> bytes;
    x.m.read(context,bytes.data(),bytes.size());
    x.m.write(next,bytes.data(),bytes.size());
    const Va caller = unwind(x,next) ? x.m.read<Va>(next+0xf8) : 0;
    auto address = [&](Va field, Va value) {
        x.m.write<Va>(frame+field,value);
        x.m.write<std::uint16_t>(frame+field+8,0);
        x.m.write<Dword>(frame+field+12,3); // AddrModeFlat
    };
    address(0,pc);
    address(16,caller);
    address(32,caller ? x.m.read<Va>(next+0x98)-16 : stack);
    address(48,stack);
    x.m.write<Va>(frame+80,CoreOps::invoke(x,N,"RtlLookupFunctionEntry",{pc,copy.address,0}));
    x.m.write<Va>(frame+started_field,started);
    return 1;
}

template<bool Wide> Va enumerate_modules(Context& x) {
    // (process, callback(name, base, size, context), context)
    const auto images = DebugHelp::all_images(x);
    for (const auto& image : images) {
        const auto name = service::encoded(image.path,Wide);
        const auto memory = CoreOps::scratch(x,name.size());
        x.m.write(memory.address,name.data(),name.size());
        if (!Dword(x.c.callback(x.arg(1),std::array<Va,4>{memory.address,image.base,image.size,x.arg(2)}))) break;
    }
    return 1;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::dbghelp() {
    static constexpr Handler yes = [](Context& x) -> Va { return initialized(x); };
    static constexpr Handler load_module = [](Context& x) -> Va {
        // Loaded modules are already known; the base names the module.
        if (!initialized(x)) return 0;
        const auto base = DebugHelp::base_of(x,x.arg(4));
        if (!base) return x.fail(module_not_found);
        return *base;
    };
    static constexpr Entry entries[]{
        {D,"SymInitialize",initialize},{D,"SymInitializeW",initialize},
        {D,"SymCleanup",[](Context& x) -> Va {
            auto& state = session(x);
            std::lock_guard lock(state.mutex);
            const auto it = std::ranges::find(state.initialized,x.arg(0));
            if (it == state.initialized.end()) return x.fail(invalid_handle);
            state.initialized.erase(it);
            return 1;
        }},
        {D,"SymSetOptions",[](Context& x) -> Va { return session(x).options = x.arg32(0); }},
        {D,"SymGetOptions",[](Context& x) -> Va { return session(x).options; }},
        {D,"SymRefreshModuleList",yes},{D,"SymSetSearchPath",yes},{D,"SymSetSearchPathW",yes},
        {D,"SymUnloadModule64",yes},
        {D,"SymLoadModule64",load_module},{D,"SymLoadModuleEx",load_module},{D,"SymLoadModuleExW",load_module},
        {D,"SymFromAddr",symbol_from_address<false>},{D,"SymFromAddrW",symbol_from_address<true>},
        {D,"SymFromName",symbol_from_name<false>},{D,"SymFromNameW",symbol_from_name<true>},
        {D,"SymGetSymFromAddr64",old_symbol},
        {D,"SymGetLineFromAddr64",no_line},{D,"SymGetLineFromAddrW64",no_line},
        {D,"SymGetModuleInfo64",module_info<false>},{D,"SymGetModuleInfoW64",module_info<true>},
        {D,"SymGetModuleBase64",[](Context& x) -> Va {
            const auto base = DebugHelp::base_of(x,x.arg(1));
            return base ? *base : x.fail(module_not_found);
        }},
        {D,"SymFunctionTableAccess64",[](Context& x) -> Va {
            const auto out = scratch(x,16);
            return invoke(x,N,"RtlLookupFunctionEntry",{x.arg(1),out.address,0});
        }},
        {D,"StackWalk64",stack_walk},{D,"StackWalkEx",stack_walk},
        {D,"EnumerateLoadedModules64",enumerate_modules<false>},
        {D,"EnumerateLoadedModulesW64",enumerate_modules<true>},
        {D,"ImageNtHeader",[](Context& x) -> Va {
            const auto base = x.arg(0);
            if (!base || x.m.read<std::uint16_t>(base) != 0x5a4d) return x.fail(193);
            const auto headers = base+x.m.read<Dword>(base+0x3c);
            return x.m.read<Dword>(headers) == 0x4550 ? headers : x.fail(193);
        }},
        {D,"UnDecorateSymbolName",[](Context& x) -> Va {
            // (name, output, size, flags) returns the characters stored.
            const auto output = x.arg(1);
            const auto size = x.arg32(2);
            if (!x.arg(0) || !output || !size) return x.fail(invalid_parameter);
            auto name = x.c.narrow(x.arg(0),1u << 20);
            if (x.arg32(3) & 0x1000) name = qualified_name(name); // UNDNAME_NAME_ONLY
            name.resize(std::min<std::size_t>(name.size(),size-1));
            x.m.write(output,name.c_str(),name.size()+1);
            return name.size();
        }},
    };
    return entries;
}

} // namespace transmute::win64
