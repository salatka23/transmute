#include "win64/runtime/runtime.hpp"
#include "win64/managed/managed.hpp"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace transmute::win64 {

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

    std::vector<std::string> arguments = options_.arguments;
    if (!options_.command_line.empty()) {
        auto parts = split_command_line(utf16(options_.command_line));
        arguments.clear();
        for (std::size_t i = 1; i < parts.size(); ++i) arguments.push_back(utf8(parts[i]));
    }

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
    try {
        progress(0);
        const auto budget = limit - t.engine.counters().instructions();
        auto result = managed::execute(memory_,image_base_,image.size(),cli,arguments,budget,
                                      {write,invoke,progress});
        progress(result.instructions);
        stats_.managed_methods = result.methods;
        stats_.managed_native_calls = result.native_calls;
        stats_.managed_allocations = result.allocations;
        return result.exit_code;
    } catch (const Stopped&) {
        return t.exit_code;
    }
}

} // namespace transmute::win64
