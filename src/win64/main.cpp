#include "win64/runtime/runtime.hpp"

#include <charconv>
#include <iostream>
#include <optional>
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

void stats(const Runtime& runtime, std::optional<std::uint32_t> code) {
    const auto& thread = runtime.main_thread();
    const auto& process = runtime.statistics();
    const auto gui = runtime.gui_statistics();
    const auto gpu = runtime.graphics_statistics();
    const auto c = runtime.counters();
    const auto& cpu = thread.cpu;
    std::cerr << "{\"host\":\"arm64\",\"exit_code\":" << (code ? std::to_string(*code) : "null")
              << ",\"jit_blocks\":" << c.jit_blocks << ",\"jit_instructions\":" << c.jit_instructions
              << ",\"interpreted\":" << c.interpreted << ",\"fallback\":" << c.fallback
              << ",\"translations\":" << c.translations << ",\"cache_hits\":" << c.cache_hits
              << ",\"persistent_hits\":" << c.persistent_hits << ",\"persistent_stores\":" << c.persistent_stores
              << ",\"cache_rejected\":" << process.cache_rejected
              << ",\"indexed_blocks\":" << c.indexed_blocks << ",\"indexed_misses\":" << c.indexed_misses
              << ",\"invalidations\":" << c.invalidations << ",\"code_bytes\":" << c.code_bytes
              << ",\"services\":" << thread.service_count + process.worker_services << ",\"callbacks\":" << thread.callbacks + process.worker_callbacks
              << ",\"workers\":" << process.workers
              << ",\"dll_attaches\":" << process.dll_attaches << ",\"dll_detaches\":" << process.dll_detaches
              << ",\"relocations\":" << process.relocations << ",\"tls_callbacks\":" << process.tls_callbacks
              << ",\"exceptions\":" << process.exceptions
              << ",\"metal_commands\":" << gpu.metal_commands << ",\"metal_ns\":" << gpu.metal_ns
              << ",\"metal_draws\":" << gpu.metal_draws << ",\"translated_shaders\":" << gpu.translated_shaders
              << ",\"readback_bytes\":" << gpu.readback_bytes << ",\"live_objects\":" << gpu.live_objects
              << ",\"windows\":" << gui.windows << ",\"paints\":" << gui.paints
              << ",\"messages\":" << gui.messages << ",\"appkit_events\":" << gui.appkit_events
              << ",\"cpu\":{\"rip\":" << cpu.rip << ",\"rflags\":" << cpu.rflags
              << ",\"gs_base\":" << cpu.gs_base << ",\"gpr\":[";
    for (unsigned i = 0; i < 16; ++i) std::cerr << (i ? "," : "") << cpu.gpr[i];
    std::cerr << "],\"mxcsr\":" << cpu.mxcsr << ",\"xmm\":\"";
    constexpr char hex[] = "0123456789abcdef";
    auto vector_bytes = [&](const auto& bank) {
        for (const auto& reg : bank)
            for (auto v : reg) std::cerr << hex[v >> 4] << hex[v & 15];
    };
    vector_bytes(cpu.xmm);
    std::cerr << "\",\"ymm_hi\":\"";
    vector_bytes(cpu.ymm_hi);
    std::cerr << "\",\"x87\":{\"control\":" << cpu.x87.control << ",\"status\":" << cpu.x87.status
              << ",\"tags\":" << cpu.x87.tags << ",\"opcode\":" << cpu.x87.opcode
              << ",\"ip\":" << cpu.x87.ip << ",\"dp\":" << cpu.x87.dp << ",\"registers\":[";
    for (unsigned i = 0; i < 8; ++i) {
        const auto& reg = cpu.x87.regs[i];
        std::cerr << (i ? ",[" : "[") << reg.sign_exponent << ',' << reg.significand << ']';
    }
    std::cerr << "]}}}\n";
}

int run(int argc, char** argv) {
    Launch options;
    bool show_stats = false;
    options.prefix = std::filesystem::absolute(argv[0]).parent_path() / "win64-prefix";
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        const auto next = [&]() -> std::string_view {
            if (++i == argc) throw std::runtime_error("missing option value");
            return argv[i];
        };
        if (!options.image.empty()) {
            options.arguments.emplace_back(arg);
            continue;
        }
        if (arg == "--stats") show_stats = true;
        else if (arg == "--engine") {
            auto engine = next();
            if (engine == "jit") options.mode = Mode::Jit;
            else if (engine == "interp") options.mode = Mode::Interpreter;
            else throw std::runtime_error("--engine expects jit or interp");
        } else if (arg == "--arg") options.entry_args.push_back(number(next()));
        else if (arg == "--limit") options.limit = number(next());
        else if (arg == "--trace") options.trace = true;
        else if (arg == "--cache") options.cache = true;
        else if (arg == "--prefix") options.prefix = next();
        else if (arg == "--env") options.environment.emplace_back(next());
        else if (arg == "--cwd") options.cwd = next();
        else if (arg == "--command-line") options.command_line = next();
        else if (arg == "--help") {
            std::cout << "transmute-win64 [--engine jit|interp] [--stats] [--cache] [--limit N] [--arg N]... [--trace] [--prefix DIR] [--env NAME=VALUE]... [--cwd DIR] [--command-line TEXT] image.exe [args...]\n";
            return 0;
        } else if (arg.starts_with('-')) throw std::runtime_error("unexpected argument");
        else options.image = arg;
    }
    if (options.image.empty()) throw std::runtime_error("expected a Windows AMD64 executable");
    Runtime runtime(std::move(options));
    try {
        auto code = runtime.run();
        if (show_stats) stats(runtime, code);
        report_child_exit(code);
        return static_cast<int>(code & 255);
    } catch (const std::exception&) {
        if (show_stats) stats(runtime,std::nullopt);
        std::cerr << "at guest RIP 0x" << std::hex << runtime.main_thread().cpu.rip << std::dec << " ";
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
