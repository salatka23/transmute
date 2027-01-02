#include "win64/runtime/runtime.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/host/darwin/time_zone.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

#include <unistd.h>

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

// Event scripts can supply scalar input only. They never name a host
// application or send a pointer, a file path or a raw message to AppKit.
std::vector<GuiCommand> events(const std::filesystem::path& path) {
    constexpr std::size_t max_events = 65536;
    if (!std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) > (1u << 20))
        throw std::runtime_error("expected a regular event script of at most 1 MiB");
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open event script");
    std::vector<GuiCommand> result;
    std::string line;
    unsigned row = 0;
    std::uint32_t delay = 0;
    while (std::getline(input,line)) {
        ++row;
        if (line.ends_with('\r')) line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        try {
            std::string_view rest(line);
            if (rest.find('\0') != rest.npos) throw std::runtime_error("embedded NUL");
            auto field = [&] {
                const auto end = rest.find(' ');
                auto text = rest.substr(0,end);
                rest.remove_prefix(end == rest.npos ? rest.size() : end+1);
                return text;
            };
            if (rest.starts_with("wait ")) {
                field();
                const auto time = number(rest);
                if (time > 600000 || delay) throw std::runtime_error("expected one wait of at most 600000 milliseconds before an action");
                delay = std::uint32_t(time);
                continue;
            }
            // title="A B" may contain spaces, so it has its own rule.
            std::string_view title;
            if (rest.starts_with("title=\"")) {
                const auto end = rest.find('"',7);
                if (end == rest.npos || end == 7 || rest.substr(end + 1,1) != " ")
                    throw std::runtime_error("expected title=\"TEXT\" ACTION");
                title = rest.substr(7,end - 7);
                rest.remove_prefix(end + 2);
            }
            const auto selector = title.empty() ? field() : std::string_view{}, action = field();
            GuiCommand item{};
            using Target = GuiCommand::Target;
            if (!title.empty()) {
                item.target = Target::Title;
                item.class_name = utf16(title);
                if (item.class_name.size() > 256) throw std::runtime_error("invalid window title");
            } else if (selector == "main") item.target = Target::Main;
            else if (selector == "focus") item.target = Target::Focus;
            else if (selector.starts_with("class=")) {
                item.target = Target::Class;
                item.class_name = utf16(selector.substr(6));
                if (item.class_name.empty() || item.class_name.size() > 256)
                    throw std::runtime_error("invalid window class");
            } else if (selector == "tray") item.target = Target::Tray;
            else throw std::runtime_error("expected main, focus, tray, class=NAME or title=\"TEXT\"");
            auto push = [&](unsigned message, Va value, Va maximum) {
                if (value > maximum) throw std::runtime_error("message parameter out of range");
                if (result.size() == max_events) throw std::runtime_error("more than 65536 messages");
                item.message = message;
                item.wparam = value;
                item.delay = std::exchange(delay,0);
                result.push_back(item);
            };
            if ((selector == "tray") != (action == "click" || action == "menu"))
                throw std::runtime_error("tray takes click or menu, other targets do not");
            if (selector == "tray" && !rest.empty()) throw std::runtime_error("unexpected argument");
            if (selector == "tray") push(action == "click" ? 0x202 : 0x205,0,0); // WM_LBUTTONUP, WM_RBUTTONUP
            else if (action == "text" && !rest.empty()) {
                for (auto unit : utf16(rest)) push(0x102,unit,0xffff);
            } else if (action == "expect-row") {
                if (selector!="class=SysListView32" || rest.find(' ')==rest.npos)
                    throw std::runtime_error("expected class=SysListView32 expect-row INDEX TEXT");
                const auto index=number(field());
                item.expected_row=utf16(rest);
                if (item.expected_row->size()>32767) throw std::runtime_error("row text exceeds 32767 UTF-16 units");
                push(0x1073,index,0x7fffffff); // LVM_GETITEMTEXTW
            } else if (action == "char") push(0x102,number(rest),0xffff);
            else if (action == "command") push(0x111,number(rest),0xffff);
            else if (action == "keydown") push(0x100,number(rest),0xff);
            else if (action == "keyup") push(0x101,number(rest),0xff);
            else if (action == "close" && rest.empty()) push(0x10,0,0);
            else throw std::runtime_error("invalid action or argument");
        } catch (const std::exception& e) {
            throw std::runtime_error("event script line " + std::to_string(row) + " " + e.what());
        }
    }
    if (input.bad() || result.empty()) throw std::runtime_error("unreadable or empty event script");
    return result;
}

void stats(const Runtime& runtime, const Counters& c, std::optional<std::uint32_t> code) {
    const auto& thread = runtime.main_thread();
    const auto& process = runtime.statistics();
    const auto gui = runtime.gui_statistics();
    const auto gpu = runtime.graphics_statistics();
    const auto vk = runtime.vulkan_statistics();
    const auto audio = runtime.audio_statistics();
    const auto& cpu = thread.cpu;
    // cerr is unit-buffered. Serialize once instead of flushing every
    // field and every hexadecimal digit to the parent process's pipe.
    std::ostringstream report;
    report << "{\"host\":\"arm64\",\"exit_code\":" << (code ? std::to_string(*code) : "null")
              << ",\"native_links\":" << c.native_links
              << ",\"jit_blocks\":" << c.jit_blocks << ",\"jit_instructions\":" << c.jit_instructions
              << ",\"guest_jit_blocks\":" << c.guest_jit_blocks
              << ",\"guest_jit_instructions\":" << c.guest_jit_instructions
              << ",\"managed_instructions\":" << process.managed_instructions
              << ",\"managed_methods\":" << process.managed_methods
              << ",\"managed_native_calls\":" << process.managed_native_calls
              << ",\"managed_suspensions\":" << process.managed_suspensions
              << ",\"managed_resumptions\":" << process.managed_resumptions
              << ",\"managed_allocations\":" << process.managed_allocations
              << ",\"managed_collections\":" << process.managed_collections
              << ",\"managed_reclaimed\":" << process.managed_reclaimed
              << ",\"managed_live_bytes\":" << process.managed_live_bytes
              << ",\"managed_peak_bytes\":" << process.managed_peak_bytes
              << ",\"interpreted\":" << c.interpreted << ",\"fallback\":" << c.fallback
              << ",\"translations\":" << c.translations << ",\"cache_hits\":" << c.cache_hits
              << ",\"translation_retries\":" << c.translation_retries
              << ",\"persistent_hits\":" << c.persistent_hits << ",\"persistent_stores\":" << c.persistent_stores
              << ",\"cache_rejected\":" << process.cache_rejected
              << ",\"indexed_blocks\":" << c.indexed_blocks << ",\"indexed_misses\":" << c.indexed_misses
              << ",\"fp_loops\":" << c.fp_loops << ",\"fp_misses\":" << c.fp_misses
              << ",\"call_regions\":" << c.call_regions << ",\"call_misses\":" << c.call_misses
              << ",\"invalidations\":" << c.invalidations << ",\"code_bytes\":" << c.code_bytes
              << ",\"services\":" << thread.service_count + process.worker_services << ",\"callbacks\":" << thread.callbacks + process.worker_callbacks
              << ",\"workers\":" << process.workers
              << ",\"children\":{\"count\":" << process.children.count
              << ",\"missing\":" << process.children.missing
              << ",\"nonzero\":" << process.children.nonzero
              << ",\"first_nonzero\":" << process.children.first_nonzero
              << ",\"jit_instructions\":" << process.children.jit_instructions
              << ",\"interpreted\":" << process.children.interpreted
              << ",\"fallback\":" << process.children.fallback
              << ",\"exceptions\":" << process.children.exceptions << '}'
              << ",\"dll_attaches\":" << process.dll_attaches << ",\"dll_detaches\":" << process.dll_detaches
              << ",\"relocations\":" << process.relocations << ",\"tls_callbacks\":" << process.tls_callbacks
              << ",\"exceptions\":" << process.exceptions
              << ",\"audio_frames\":" << audio.frames << ",\"audio_checksum\":" << audio.checksum
              << ",\"metal_commands\":" << gpu.metal_commands << ",\"metal_ns\":" << gpu.metal_ns
              << ",\"presents\":" << gpu.presents
              << ",\"metal_draws\":" << gpu.metal_draws << ",\"metal_indirect_draws\":" << gpu.metal_indirect_draws
              << ",\"metal_dispatches\":" << gpu.metal_dispatches
              << ",\"translated_shaders\":" << gpu.translated_shaders
              << ",\"vulkan\":{\"calls\":" << vk.calls << ",\"instances\":" << vk.instances
              << ",\"devices\":" << vk.devices << ",\"presents\":" << vk.presents
              << ",\"window_frames\":" << vk.window_frames << ",\"mapped_bytes\":" << vk.mapped_bytes
              << ",\"callbacks\":" << vk.callbacks << ",\"dropped_callbacks\":" << vk.dropped_callbacks << '}' 
              << ",\"readback_bytes\":" << gpu.readback_bytes << ",\"live_objects\":" << gpu.live_objects
              << ",\"live_d2d_objects\":" << runtime.live_d2d_objects()
              << ",\"live_dwrite_objects\":" << runtime.live_dwrite_objects()
              << ",\"windows\":" << gui.windows << ",\"paints\":" << gui.paints
              << ",\"events\":" << process.events << ",\"pending_events\":" << runtime.pending_events()
              << ",\"messages\":" << gui.messages << ",\"appkit_events\":" << gui.appkit_events
              << ",\"cpu\":{\"rip\":" << cpu.rip << ",\"rflags\":" << cpu.rflags
              << ",\"gs_base\":" << cpu.gs_base << ",\"fs_base\":" << cpu.fs_base
              << ",\"tsc_aux\":" << cpu.tsc_aux << ",\"gpr\":[";
    for (unsigned i = 0; i < 16; ++i) report << (i ? "," : "") << cpu.gpr[i];
    report << "],\"mxcsr\":" << cpu.mxcsr << ",\"xmm\":\"";
    constexpr char hex[] = "0123456789abcdef";
    auto vector_bytes = [&](const auto& bank) {
        for (const auto& reg : bank) {
            char encoded[2 * sizeof reg];
            auto* next = encoded;
            for (auto v : reg) {
                *next++ = hex[v >> 4];
                *next++ = hex[v & 15];
            }
            report.write(encoded,next - encoded);
        }
    };
    vector_bytes(cpu.xmm);
    report << "\",\"ymm_hi\":\"";
    vector_bytes(cpu.ymm_hi);
    report << "\",\"x87\":{\"control\":" << cpu.x87.control << ",\"status\":" << cpu.x87.status
              << ",\"tags\":" << cpu.x87.tags << ",\"opcode\":" << cpu.x87.opcode
              << ",\"ip\":" << cpu.x87.ip << ",\"dp\":" << cpu.x87.dp << ",\"registers\":[";
    for (unsigned i = 0; i < 8; ++i) {
        const auto& reg = cpu.x87.regs[i];
        report << (i ? ",[" : "[") << reg.sign_exponent << ',' << reg.significand << ']';
    }
    report << "]}}}\n";
    const auto text = std::move(report).str();
    std::fwrite(text.data(), 1, text.size(), stderr);
}

// PE import names are byte strings. Escape high bytes too, so even a
// non-ASCII export spelling cannot invalidate a machine-readable report.
void json_bytes(std::ostream& out, std::string_view s) {
    constexpr char hex[] = "0123456789abcdef";
    out << '"';
    for (unsigned char ch : s) {
        if (ch < 32 || ch >= 127 || ch == '\\' || ch == '"')
            out << "\\u00" << hex[ch>>4] << hex[ch&15];
        else out << ch;
    }
    out << '"';
}

// The --profile report: one line of JSON for the file given, or for stderr.
// It is written on destruction, after the Runtime's own teardown was timed.
class Profile {
    std::unique_ptr<std::FILE,decltype(&std::fclose)> file_{nullptr,std::fclose};
    std::uint64_t start_{Profiler::now()};
    std::optional<std::uint32_t> code_;
    Counters counters_;
    std::uint64_t workers_{}, stop_ns_{};

public:
    explicit Profile(const std::string& path) {
        if (!path.empty()) {
            file_.reset(std::fopen(path.c_str(),"w"));
            if (!file_) throw std::runtime_error("cannot write the profile " + path);
        }
        profiler.enabled = true;
    }

    // Reads the Runtime while it still exists. All workers have joined.
    void collect(const Runtime& runtime, const Counters& counters, std::optional<std::uint32_t> code) {
        code_ = code;
        counters_ = counters;
        workers_ = runtime.statistics().workers;
        stop_ns_ = profiler.teardown.ns; // without the span that is open now
    }

    ~Profile() {
        const auto wall = Profiler::now() - start_;
        const auto& p = profiler;
        const auto& c = counters_;
        std::ostringstream out;
        out << "{\"host\":\"arm64\",\"exit_code\":" << (code_ ? std::to_string(*code_) : "null")
            << ",\"wall_ns\":" << wall;
        using Field = std::pair<std::string_view, std::uint64_t>;
        const auto group = [&](std::string_view name, std::initializer_list<Field> fields) {
            out << ",\"" << name << "\":{";
            const char* separator = "";
            for (const auto& [key, value] : fields)
                out << std::exchange(separator,",") << '"' << key << "\":" << value;
            out << '}';
        };
        // Main thread only and disjoint, so their sum compares with wall_ns.
        // Everything below belongs to all guest threads together.
        group("phases",{{"runtime_ctor_ns",p.runtime_ctor.ns}, {"load_ns",p.load.ns - p.dll_init.ns},
                        {"dll_init_ns",p.dll_init.ns}, {"cache_load_ns",p.cache_load.ns}, {"run_ns",p.run.ns},
                        {"cache_save_ns",p.cache_save.ns}, {"teardown_ns",p.teardown.ns}});
        // Runtime::run() stops and joins the workers and detaches the DLLs.
        // The rest is the report and the way out of the process.
        group("teardown",{{"stop_ns",stop_ns_}, {"exit_ns",p.teardown.ns - stop_ns_}});
        // preload + lower = decode_lower: blocks from a store and new ones.
        const auto restored = std::min<std::uint64_t>(p.restore_ns,c.decode_lower_ns);
        group("translation",{{"preload_ns",restored}, {"lower_ns",c.decode_lower_ns - restored},
                             {"decode_lower_ns",c.decode_lower_ns}, {"publish_ns",c.publish_ns},
                             {"arena_publishes",c.arena_publishes}, {"slab_recycles",c.slab_recycles},
                             {"guest_code_bytes",c.guest_code_bytes}, {"host_code_bytes",c.code_bytes}});
        group("hub_exits",{{"exit_untranslated",c.exit_untranslated}, {"exit_slot_conflict",c.exit_slot_conflict},
                           {"exit_unlinked",c.exit_unlinked}, {"exit_guest_code",c.exit_guest_code},
                           {"exit_straddling",c.exit_straddling}, {"exit_loop",c.exit_loop},
                           {"exit_stale_rev",c.exit_stale_rev}, {"exit_budget",c.exit_budget},
                           {"exit_hops",c.exit_hops}, {"exit_service",c.exit_service},
                           {"exit_trap_or_fault",c.exit_trap_or_fault}});
        group("helpers",{{"vector_io_calls",c.vector_io_calls}, {"commit_fp_calls",c.commit_fp_calls},
                         {"flag_helper_calls",c.flag_helper_calls}, {"slow_mem_calls",c.slow_mem_calls}});
        group("metal",{{"pipelines",p.metal_pipelines}, {"pipeline_ns",p.metal_pipeline_ns},
                       {"wait_ns",p.metal_wait_ns}});
        group("totals",{{"native_links",c.native_links}, {"jit_blocks",c.jit_blocks},
                        {"jit_instructions",c.jit_instructions}, {"interpreted",c.interpreted},
                        {"fallback",c.fallback}, {"translations",c.translations}, {"cache_hits",c.cache_hits},
                        {"persistent_hits",c.persistent_hits}, {"persistent_stores",c.persistent_stores},
                        {"invalidations",c.invalidations}, {"workers",workers_}});
        // What this process saw, so a harness that drops a setting shows.
        out << ",\"environment\":{";
        const char* separator = "";
        for (const char* name : {"TRANSMUTE_TSO", "TRANSMUTE_FLAT_MEMORY", "TRANSMUTE_CHAIN_LIMIT",
                                 "TRANSMUTE_CHAIN_HOPS", "TRANSMUTE_WIN64_OPT", "TRANSMUTE_GUARD_WINDOW"}) {
            const char* value = std::getenv(name);
            if (!value) continue;
            out << std::exchange(separator,",") << '"' << name << "\":";
            json_bytes(out,value);
        }
        out << "}}\n";
        const auto text = std::move(out).str();
        std::fwrite(text.data(), 1, text.size(), file_ ? file_.get() : stderr);
    }
    Profile(const Profile&) = delete;
    Profile& operator=(const Profile&) = delete;
};

int inspect_imports(const std::filesystem::path& path) {
    auto pe = PeImage::load(path);
    std::ostringstream out;
    out << "{\"machine\":\"amd64\",\"dll\":" << (pe.is_dll() ? "true" : "false")
        << ",\"imports\":[";
    bool first = true;
    for (auto& i : pe.imports()) {
        auto binding = Runtime::classify_import(i.dll,i.symbol,i.ordinal);
        if (!first) out << ',';
        first = false;
        out << "{\"dll\":";
        json_bytes(out,i.dll);
        out << ",\"symbol\":";
        json_bytes(out,i.symbol.empty() ? "#" + std::to_string(i.ordinal) : i.symbol);
        out << ",\"delayed\":" << (i.delayed ? "true" : "false")
            << ",\"iat_rva\":" << i.iat_rva << ",\"library\":";
        json_bytes(out,binding.library);
        out << ",\"target\":";
        json_bytes(out,binding.target);
        out << ",\"binding\":";
        switch (binding.kind) {
        case Runtime::ImportBinding::Service: json_bytes(out,"service"); break;
        case Runtime::ImportBinding::Data: json_bytes(out,"data"); break;
        case Runtime::ImportBinding::External: json_bytes(out,"external"); break;
        case Runtime::ImportBinding::Missing: json_bytes(out,"missing"); break;
        }
        out << '}';
    }
    out << "]}\n";
    const auto text = std::move(out).str();
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}

// `--d3d dxvk[=DIR]` and `--d3d vkd3d[=DIR]` load the unmodified x64 DLLs of
// DXVK (scripts/win64/fetch-dxvk.sh) or vkd3d-proton
// (scripts/win64/fetch-vkd3d-proton.sh) in place of the built-in Direct3D
// modules. vkd3d-proton presents through DXVK's dxgi.dll.
std::filesystem::path d3d_directory(std::string_view spec, std::string_view route, const char* variable,
                                    const char* fallback) {
    if (spec.size() > route.size()) {
        if (spec[route.size()] != '=' || spec.size() == route.size() + 1)
            throw std::runtime_error("--d3d expects builtin, dxvk[=DIR] or vkd3d[=DIR]");
        return std::filesystem::path(spec.substr(route.size() + 1));
    }
    if (const char* value = std::getenv(variable); value && *value) return value;
    return fallback;
}

void add_d3d_route(Launch& options, std::string_view spec) {
    if (spec == "builtin") {
        options.d3d_libraries.clear();
        options.d3d_routes.clear();
        return;
    }
    const bool dxvk = spec.starts_with("dxvk"), vkd3d = spec.starts_with("vkd3d");
    if (!dxvk && !vkd3d) throw std::runtime_error("--d3d expects builtin, dxvk[=DIR] or vkd3d[=DIR]");
    const auto dir = dxvk ? d3d_directory(spec, "dxvk", "TRANSMUTE_DXVK", TRANSMUTE_DXVK_DEFAULT)
                          : d3d_directory(spec, "vkd3d", "TRANSMUTE_VKD3D_PROTON", TRANSMUTE_VKD3D_DEFAULT);
    const auto add = [&](const std::filesystem::path& from, std::string_view name, bool required) {
        std::error_code error;
        const auto path = std::filesystem::absolute(from / name, error);
        if (!error && std::filesystem::is_regular_file(path, error)) {
            options.d3d_libraries[std::string(name)] = path;
            return true;
        }
        if (required)
            throw std::runtime_error("--d3d: missing " + (from / name).string() + " (run scripts/win64/fetch-" +
                                     (dxvk ? "dxvk" : "vkd3d-proton") + ".sh)");
        return false;
    };
    if (dxvk) {
        for (auto name : {"d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"}) add(dir, name, true);
        // d3d8 ships from DXVK 2.4; d3d10 and d3d10_1 until 1.10.
        for (auto name : {"d3d8.dll", "d3d10.dll", "d3d10_1.dll"}) add(dir, name, false);
    } else {
        add(dir, "d3d12.dll", true);
        add(dir, "d3d12core.dll", true);
        if (!options.d3d_libraries.contains("dxgi.dll") &&
            !add(d3d_directory("dxvk", "dxvk", "TRANSMUTE_DXVK", TRANSMUTE_DXVK_DEFAULT), "dxgi.dll", false))
            std::fputs("transmute-win64: --d3d vkd3d without DXVK's dxgi.dll: D3D12 swap chains will fail\n", stderr);
    }
    std::error_code error;
    options.d3d_routes.push_back(std::string(dxvk ? "dxvk=" : "vkd3d=") +
                                 std::filesystem::absolute(dir, error).string());
}

int run(int argc, char** argv) {
    Launch options;
    bool show_stats = false, explicit_prefix = false, reboot = false, initialize = false, inspect = false;
    std::uint32_t process_id{};
    std::optional<std::string> profile_path;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        const auto next = [&]() -> std::string_view {
            if (++i == argc) throw std::runtime_error("missing option value");
            return argv[i];
        };
        if (arg == "--stats") show_stats = true;
        else if (arg == "--profile") profile_path.emplace();
        else if (arg.starts_with("--profile=") && arg.size() > 10) profile_path = arg.substr(10);
        else if (arg == "--inspect-imports") inspect = true;
        else if (arg == "--engine") {
            auto engine = next();
            if (engine == "jit") options.mode = Mode::Jit;
            else if (engine == "interp") options.mode = Mode::Interpreter;
            else throw std::runtime_error("--engine expects jit or interp");
        } else if (arg == "--arg") options.entry_args.push_back(number(next()));
        else if (arg == "--limit") options.limit = number(next());
        else if (arg == "--events") {
            if (!options.events.empty()) throw std::runtime_error("duplicate event script");
            options.events = events(next());
        }
        else if (arg == "--show-window") options.show_window = true;
        else if (arg == "--trace") options.trace = true;
        else if (arg == "--trace-children") options.trace = options.trace_children = true;
        else if (arg == "--cache") options.cache = true;
        else if (arg == "--wait-children") options.wait_children = true;
        else if (arg == "--prefix") {
            options.prefix = next();
            explicit_prefix = true;
        }
        else if (arg == "--process-id") {
            process_id = static_cast<std::uint32_t>(number(next()));
            if (!process_id || process_id & 3 || process_id > 0xfffc)
                throw std::runtime_error("--process-id expects a multiple of 4 up to 65532");
        }
        else if (arg == "--prefix-reboot") reboot = true;
        else if (arg == "--prefix-init") initialize = true;
        else if (arg == "--env") options.environment.emplace_back(next());
        else if (arg == "--cwd") options.cwd = next();
        else if (arg == "--time-zone") {
            // An IANA name in place of the Mac's zone; child processes keep it.
            const std::string zone(next());
            if (host::time_zone_states(zone,0,1).empty())
                throw std::runtime_error("unknown time zone "+zone);
            ::setenv("TRANSMUTE_TIME_ZONE",zone.c_str(),1);
        }
        else if (arg == "--command-line") options.command_line = next();
        else if (arg == "--network") {
            const auto mode = next();
            if (mode == "host") options.network = Network::Host;
            else if (mode == "private") options.network = Network::Private;
            else throw std::runtime_error("--network expects private or host");
        }
        else if (arg == "--audio") {
            const auto mode = next();
            if (mode == "instant") options.instant_audio = true;
            else if (mode == "paced") options.instant_audio = false;
            else throw std::runtime_error("--audio expects paced or instant");
        }
        else if (arg == "--controllers") {
            const std::string source(next());
            options.controllers = source == "none" || source == "host" ? (source == "none" ? "" : source)
                                                                       : std::filesystem::absolute(source).string();
        }
        else if (arg == "--network-group") options.network_group = next(); // from a parent process
        else if (arg == "--d3d") add_d3d_route(options, next());
        else if (arg == "--help") {
            std::fputs("transmute-win64 [--engine jit|interp] [--stats] [--profile[=FILE]] [--cache] [--wait-children] [--limit N] [--arg N]... [--trace] [--trace-children] [--events FILE] [--show-window] [--prefix DIR] [--env NAME=VALUE]... [--cwd DIR] [--time-zone NAME] [--command-line TEXT] [--process-id N] [--network private|host] [--audio paced|instant] [--controllers none|host|FILE] [--d3d builtin|dxvk[=DIR]|vkd3d[=DIR]]... image.exe [args...]\n"
                         "  --profile[=FILE]   write where the time of this process went, as JSON, to FILE\n"
                         "                     or stderr; for measurement, it slows the program down\n"
                         "  --network private  (default) Winsock stays inside this process tree: loopback only,\n"
                         "                     numeric/localhost names, one loopback adapter, no HTTP\n"
                         "  --network host     guest sockets, DNS, adapters and WinINet/WinHTTP use the\n"
                         "                     macOS network stack\n"
                         "  --audio paced      (default) sound output, which is only counted, takes real time\n"
                         "  --audio instant    sound buffers are done as soon as they are written\n"
                         "  --controllers none (default) no game controller is connected\n"
                         "  --controllers host the Mac's controllers, for XInput, DirectInput and winmm\n"
                         "  --controllers FILE made-up controllers for tests, a line such as\n"
                         "                     `0 buttons=0x1000 lt=255 lx=-32768` for each\n"
                         "  --d3d builtin      (default) built-in Direct3D 9/10/11 and DXGI on Metal\n"
                         "  --d3d dxvk[=DIR]   load DXVK's d3d9/d3d10core/d3d11/dxgi(/d3d8) from DIR over\n"
                         "                     vulkan-1.dll and MoltenVK (scripts/win64/fetch-dxvk.sh)\n"
                         "  --d3d vkd3d[=DIR]  load vkd3d-proton's d3d12/d3d12core from DIR, with DXVK's\n"
                         "                     dxgi.dll (scripts/win64/fetch-vkd3d-proton.sh)\n"
                         "transmute-win64 --inspect-imports image.exe|library.dll\n"
                         "transmute-win64 --prefix DIR --prefix-reboot\n"
                         "transmute-win64 --prefix DIR --prefix-init   create the standard Windows folders\n"
                         "                     (a prefix the runner itself creates already has them)\n", stdout);
            return 0;
        } else if (arg.starts_with('-')) throw std::runtime_error("unexpected argument");
        else if (!arg.empty()) {
            options.image = arg;
            options.arguments.assign(argv + i + 1, argv + argc);
            break;
        }
    }
    if (!explicit_prefix) options.prefix = std::filesystem::absolute(argv[0]).parent_path() / "win64-prefix";
    if (inspect) {
        if (options.image.empty() || !options.arguments.empty() || reboot)
            throw std::runtime_error("--inspect-imports requires exactly one PE file");
        return inspect_imports(options.image);
    }
    if (initialize) {
        if (!explicit_prefix || options.prefix.empty() || !options.image.empty())
            throw std::runtime_error("--prefix-init requires an explicit --prefix DIR and no executable");
        std::filesystem::create_directories(options.prefix);
        Runtime::create_folders(options.prefix);
        return 0;
    }
    if (reboot) {
        if (!explicit_prefix || options.prefix.empty() || !options.image.empty())
            throw std::runtime_error("--prefix-reboot requires an explicit --prefix DIR and no executable");
        Files files(options.prefix);
        const auto result = files.apply_pending_moves();
        std::fprintf(stdout, "{\"applied\":%llu,\"missing\":%llu,\"failed\":%llu,\"first_error\":%u}\n",
                     static_cast<unsigned long long>(result.applied), static_cast<unsigned long long>(result.missing),
                     static_cast<unsigned long long>(result.failed), result.first_error);
        return result.failed ? 1 : 0;
    }
    if (options.image.empty()) throw std::runtime_error("expected a Windows AMD64 executable");
    darwin::begin_launch_tree(process_id);
    // Declared in this order, the last span times the Runtime's destructor
    // and the report follows it.
    std::optional<Profile> profile;
    if (profile_path) profile.emplace(*profile_path);
    std::optional<Profiler::Span> teardown;
    std::optional<Runtime> owned;
    {
        const Profiler::Span constructing(profiler.runtime_ctor);
        owned.emplace(std::move(options));
    }
    auto& runtime = *owned;
    try {
        auto code = runtime.run();
        teardown.emplace(profiler.teardown);
        const auto counters = runtime.counters();
        if (profile) profile->collect(runtime,counters,code);
        if (show_stats) stats(runtime,counters,code);
        ChildReport tree{.count = 1, .nonzero = code ? 1u : 0u, .first_nonzero = code,
                         .jit_instructions = counters.jit_instructions, .interpreted = counters.interpreted,
                         .fallback = counters.fallback, .exceptions = runtime.statistics().exceptions};
        tree.append(runtime.statistics().children);
        runtime.leave(code);
        report_child_exit(code,tree);
        // Preserve observable cleanup. Let the kernel reclaim private
        // translations and the flat address space at process exit.
        runtime.prepare_process_exit();
        owned.reset();
        teardown.reset();
        profile.reset();
        std::fflush(nullptr);
        _exit(static_cast<int>(code & 255));
    } catch (const std::exception& error) {
        teardown.emplace(profiler.teardown);
        const auto counters = runtime.counters();
        if (profile) profile->collect(runtime,counters,std::nullopt);
        if (show_stats) stats(runtime,counters,std::nullopt);
        // A parent runner sees what Windows reports for an unhandled
        // exception: the exception code as the process exit code.
        std::optional<std::uint32_t> code;
        if (dynamic_cast<const MemoryFault*>(&error)) code = 0xc0000005u;
        else if (std::string_view text = error.what(); text.starts_with("unhandled exception 0x"))
            code = static_cast<std::uint32_t>(std::stoul(std::string(text.substr(20)),nullptr,16));
        if (code) {
            ChildReport tree{.count = 1, .nonzero = 1, .first_nonzero = *code,
                             .jit_instructions = counters.jit_instructions, .interpreted = counters.interpreted,
                             .fallback = counters.fallback, .exceptions = runtime.statistics().exceptions};
            runtime.leave(*code);
            report_child_exit(*code,tree);
        }
        std::fprintf(stderr, "at guest RIP 0x%llx ", static_cast<unsigned long long>(runtime.main_thread().cpu.rip));
        throw;
    }
}
} // namespace

int main(int argc, char** argv) try {
    return run(argc, argv);
} catch (const std::exception& e) {
    std::fprintf(stderr, "transmute-win64: %s\n", e.what());
    return 125;
}
