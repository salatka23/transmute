#include "win64/abi/guest.hpp"
#include "win64/loader/pe.hpp"

#include <charconv>
#include <iostream>
#include <string_view>
#include <vector>

namespace {
using namespace transmute::win64;

Va number(std::string_view text) {
    Va value{};
    int base = 10;
    if (text.starts_with("0x")) {
        text.remove_prefix(2);
        base = 16;
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size()) throw std::runtime_error("invalid number");
    return value;
}

void stats(const GuestThread& thread, std::uint32_t code) {
    const auto& c = thread.engine.counters();
    const auto& cpu = thread.cpu;
    std::cerr << "{\"host\":\"arm64\",\"exit_code\":" << code
              << ",\"jit_blocks\":" << c.jit_blocks << ",\"jit_instructions\":" << c.jit_instructions
              << ",\"interpreted\":" << c.interpreted << ",\"fallback\":" << c.fallback
              << ",\"translations\":" << c.translations << ",\"cache_hits\":" << c.cache_hits
              << ",\"invalidations\":" << c.invalidations << ",\"code_bytes\":" << c.code_bytes
              << ",\"services\":" << thread.service_count << ",\"callbacks\":" << thread.callbacks
              << ",\"cpu\":{\"rip\":" << cpu.rip << ",\"rflags\":" << cpu.rflags
              << ",\"gs_base\":" << cpu.gs_base << ",\"gpr\":[";
    for (unsigned i = 0; i < 16; ++i) std::cerr << (i ? "," : "") << cpu.gpr[i];
    std::cerr << "]}}\n";
}

int run(int argc, char** argv) {
    Mode mode = Mode::Jit;
    bool show_stats = false;
    std::vector<Va> args;
    Va limit = 100'000'000;
    std::filesystem::path path;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        const auto next = [&]() -> std::string_view {
            if (++i == argc) throw std::runtime_error("missing option value");
            return argv[i];
        };
        if (arg == "--stats") show_stats = true;
        else if (arg == "--engine") {
            auto engine = next();
            if (engine == "jit") mode = Mode::Jit;
            else if (engine == "interp") mode = Mode::Interpreter;
            else throw std::runtime_error("--engine expects jit or interp");
        } else if (arg == "--arg") args.push_back(number(next()));
        else if (arg == "--limit") limit = number(next());
        else if (arg == "--help") {
            std::cout << "transmute-win64 [--engine jit|interp] [--stats] [--limit N] [--arg N]... image.exe\n";
            return 0;
        } else if (!path.empty() || arg.starts_with('-')) throw std::runtime_error("unexpected argument");
        else path = arg;
    }
    if (path.empty()) throw std::runtime_error("expected a Windows AMD64 executable");
    const auto image = PeImage::load(path);
    if (image.is_dll()) throw std::runtime_error("entry image must be an executable");
    if (!image.imports().empty()) throw std::runtime_error("unbound import " + image.imports().front().symbol);
    Memory memory;
    image.map(memory, image.preferred_base());
    constexpr Va stack_base = 0x10000000;
    constexpr Va stack_size = 1 << 20;
    memory.map(stack_base, stack_size, Read | Write);
    GuestThread thread(memory, mode, limit);
    thread.cpu.gpr[Rsp] = stack_base + stack_size;
    thread.cpu.rflags = 0x202;
    try {
        auto code = static_cast<std::uint32_t>(thread.call(image.preferred_base() + image.entry_rva(), args, false));
        if (show_stats) stats(thread, code);
        return static_cast<int>(code & 255);
    } catch (const std::exception&) {
        std::cerr << "at guest RIP 0x" << std::hex << thread.cpu.rip << std::dec << " ";
        throw;
    }
}
} // namespace

int main(int argc, char** argv) try {
    return run(argc, argv);
} catch (const std::exception& e) {
    std::cerr << "transmute-win64: " << e.what() << '\n';
    return 125;
}
