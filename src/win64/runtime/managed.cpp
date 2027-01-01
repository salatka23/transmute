#include "win64/runtime/runtime.hpp"
#include "win64/runtime/managed_io.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <stdexcept>

namespace transmute::win64 {

bool Runtime::il_library(const Module& module) const {
    if (!module.image || !module.image->is_dll() || module.image->tls()) return false;
    const auto cli = module.image->cli_directory();
    if (!cli.size) return false;
    const auto header = module.base + cli.rva;
    // ECMA-335 II.25.3.3. Require ILONLY and exclude 32BITREQUIRED,
    // native entry points and libraries with managed bootstrap code.
    if ((memory_.read<unsigned>(header+16) & 0x13) != 1 || memory_.read<unsigned>(header+20))
        return false;
    return std::ranges::all_of(module.image->imports(),[](const PeImport& item) {
        return !item.delayed && fold_case(utf16(item.dll)) == fold_case(u"mscoree.dll") &&
               item.symbol == "_CorDllMain";
    });
}

Va Runtime::run_managed(GuestThread& t) {
    // Bootstrap exactly once on the primary thread. The main image stays
    // pinned. Do not retain the loader lock across CIL, I/O or callbacks.
    if (&t != &main_ || managed_started_) throw std::runtime_error("invalid recursive CLR startup");
    managed_started_ = true;
    Module* importer;
    {
        std::lock_guard lock(modules_mutex_);
        importer = &modules_.at(image_base_);
    }
    const auto& image = *importer->image;
    const auto cli = image.cli_directory();
    if (!cli.size) throw std::runtime_error("_CorExeMain without a CLI header");

    std::vector<std::string> parsed;
    std::span<const std::string> arguments = options_.arguments;
    if (!options_.command_line.empty()) {
        auto parts = split_command_line(utf16(options_.command_line));
        if (!parts.empty()) parsed.reserve(parts.size()-1);
        for (std::size_t i = 1; i < parts.size(); ++i) parsed.push_back(utf8(parts[i]));
        arguments = parsed;
    }

    auto assembly = [&](std::string_view simple) -> std::optional<managed::AssemblyImage> {
        // Resolve only a sibling of the executable. Explicit guest paths
        // bypass DLL search directories, the CWD and manifest redirects.
        if (simple.empty() || simple.size() > 1024 || simple == "." || simple == ".." ||
            simple.find_first_of("\\/:*?\"<>|") != simple.npos || simple.find('\0') != simple.npos)
            return std::nullopt;
        const auto leaf = utf16(simple) + u".dll";
        if (leaf.size() > 255) return std::nullopt;
        const auto path = utf8(image_name_.substr(0,image_name_.find_last_of(u'\\')+1) + leaf);
        std::lock_guard lock(modules_mutex_);
        const auto base = load(t,path,false,false,0,importer,true);
        if (!base) return std::nullopt;
        const auto& library = *modules_.at(base).image;
        return managed::AssemblyImage{base,library.size(),library.cli_directory()};
    };

    struct Stopped {};
    const auto limit = t.instruction_limit;
    auto progress = [&](Va used) {
        stats_.managed_instructions = used;
        if (stopping_ || t.exited) {
            t.exited = true;
            throw Stopped{};
        }
        // Each transition debits IL from the shared instruction budget,
        // including a nested x64 DLL entry, TLS callback or P/Invoke body.
        if (used > limit || t.engine.counters().instructions() > limit-used)
            throw std::runtime_error("managed instruction limit reached");
        t.instruction_limit = limit-used;
    };

    // Console output follows the guest's current standard handle, including
    // an inherited pipe or SetStdHandle redirection to an ordinary file.
    constexpr std::size_t chunk = 16384;
    struct Buffer {
        VirtualMemory& vm;
        Va base{};
        ~Buffer() { if (base) vm.release(base); }
    } buffer{vm_};
    auto write = [&](std::string_view bytes) {
        if (bytes.empty()) return;
        if (!buffer.base) buffer.base = vm_.allocate(chunk + sizeof(unsigned));
        if (!buffer.base) throw std::runtime_error("managed console buffer allocation failed");
        const auto count = buffer.base + chunk;
        const Va selector[]{0xfffffff5u}; // STD_OUTPUT_HANDLE
        Call get(memory_,selector);
        const auto handle = process_.dispatch("GetStdHandle",get).value_or(0);
        while (!bytes.empty()) {
            const auto part = std::min(bytes.size(),chunk);
            memory_.write(buffer.base,bytes.data(),part);
            const Va args[]{handle,buffer.base,part,count,0};
            Call output(memory_,args);
            auto ok = process_.dispatch("WriteFile",output);
            if (!ok) ok = file_api_.dispatch("WriteFile",output);
            const auto n = ok.value_or(0) ? memory_.read<unsigned>(count) : 0;
            if (!n || n > part) throw std::runtime_error("managed console write failed");
            bytes.remove_prefix(n);
        }
    };
    auto file = [&](managed::FileAction action, std::u16string_view name, std::span<const std::uint8_t> data) {
        return managed_file(files_,action,name,data);
    };
    auto open = [&](std::u16string_view name, std::uint32_t access, std::uint32_t share, std::uint32_t disposition) {
        return managed_open(files_,name,access,share,disposition);
    };
    auto full_path = [&](std::u16string_view name) -> managed::PathReply {
        try {
            if (name.size() >= 32768) return {206,{}};
            if (name.find(u'\0') != name.npos) return {123,{}};
            auto path = name.empty() ? files_.current_directory() : files_.absolute(name);
            if (path.size() >= 32768) return {206,{}};
            return {0,std::move(path)};
        } catch (const FileError& error) {
            return {error.code,{}};
        }
    };
    auto invoke = [&](std::string_view dll, std::string_view symbol, std::span<const Va> args) {
        // Use the ordinary PE dependency graph and service tokens. A managed
        // module name or symbol can never select a Darwin library or pointer.
        const auto base = load(t,dll,false,false,0,importer);
        if (t.exited) throw Stopped{};
        unsigned ordinal{};
        auto name = symbol;
        if (name.starts_with('#')) {
            const auto end = name.data()+name.size();
            const auto [p, ec] = std::from_chars(name.data()+1,end,ordinal);
            if (ec != std::errc{} || p != end || !ordinal || ordinal > 65535)
                throw std::runtime_error("invalid P/Invoke ordinal");
            name = {};
        }
        const auto target = resolve(t,base,name,ordinal,false);
        if (!target)
            throw std::runtime_error("unresolved P/Invoke " + std::string(dll) + "!" + std::string(symbol));
        const auto result = t.call(target,args);
        if (t.exited) throw Stopped{};
        return result;
    };
    auto invoke_buffers = [&](std::string_view dll, std::string_view symbol, std::span<const Va> args,
                              std::span<managed::NativeBuffer> buffers) -> Va {
        if (buffers.empty()) return invoke(dll,symbol,args);
        // Keep all storage in one call-scoped guest allocation. No pointer
        // into a managed object or the Darwin heap crosses the Win64 ABI.
        constexpr std::size_t maximum = 64u << 20;
        std::array<Va,64> values{};
        std::array<bool,64> used{};
        if (args.size() > values.size()) throw std::runtime_error("too many P/Invoke arguments");
        std::copy(args.begin(),args.end(),values.begin());
        std::size_t size = 0;
        auto bind = [&](std::size_t i) {
            if (i >= args.size() || used[i]) throw std::runtime_error("invalid P/Invoke buffer alias");
            used[i] = true;
            values[i] = size;
        };
        for (const auto& b : buffers) {
            bind(b.argument);
            for (auto alias : b.aliases) bind(alias);
            // Empty and null arrays are distinct. Reserve a unique aligned
            // slot even when there are no bytes to transfer.
            const auto bytes = std::max<std::size_t>(1,b.data.size());
            if (bytes > maximum - size) throw std::runtime_error("P/Invoke buffer limit exceeded");
            size += (bytes+15) & ~std::size_t{15};
        }
        Buffer scratch{vm_,vm_.allocate(size,true)};
        if (!scratch.base) throw std::runtime_error("P/Invoke buffer allocation failed");
        for (std::size_t i = 0; i < args.size(); ++i)
            if (used[i]) values[i] += scratch.base;
        for (const auto& b : buffers)
            if (!b.data.empty()) memory_.write(values[b.argument],b.data.data(),b.data.size());
        const auto result = invoke(dll,symbol,std::span<const Va>(values).first(args.size()));
        for (auto& b : buffers)
            if (b.write_back && !b.data.empty()) memory_.read(values[b.argument],b.data.data(),b.data.size());
        return result;
    };
    try {
        progress(0);
        const auto budget = limit - t.engine.counters().instructions();
        auto result = managed::execute(memory_,image_base_,image.size(),cli,arguments,budget,
                                      {write,invoke,progress,assembly,file,full_path,invoke_buffers,open,Text::change_case});
        progress(result.instructions);
        stats_.managed_methods = result.methods;
        stats_.managed_native_calls = result.native_calls;
        stats_.managed_suspensions = result.suspensions;
        stats_.managed_resumptions = result.resumptions;
        stats_.managed_allocations = result.allocations;
        stats_.managed_collections = result.collections;
        stats_.managed_reclaimed = result.reclaimed;
        stats_.managed_live_bytes = result.live_bytes;
        stats_.managed_peak_bytes = result.peak_bytes;
        return result.exit_code;
    } catch (const Stopped&) {
        return t.exit_code;
    }
}

} // namespace transmute::win64
