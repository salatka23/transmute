#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/gui/dwrite.hpp"
#include "win64/gui/uniscribe.hpp"
#include "win64/gui/d2d.hpp"
#include "win64/gui/gdiplus.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/gl.hpp"
#include "win64/graphics/devices.hpp"
#include "win64/graphics/vulkan.hpp"
#include "win64/graphics/d3dcompiler.hpp"
#include "win64/media/media.hpp"
#include "win64/abi/seh.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/function_tables.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/registry.hpp"
#include "win64/runtime/version.hpp"
#include "win64/runtime/resources.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/environment.hpp"
#include "win64/runtime/cache.hpp"
#include "win64/runtime/platform.hpp"
#include "win64/runtime/system_services.hpp"
#include "win64/runtime/automation.hpp"
#include "win64/runtime/threads.hpp"
#include "win64/runtime/toolhelp.hpp"
#include "win64/runtime/once.hpp"
#include "win64/runtime/clipboard.hpp"
#include "win64/runtime/com.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/crt_locale.hpp"
#include "win64/runtime/crt_math.hpp"
#include "win64/runtime/crt_time.hpp"
#include "win64/runtime/crt_signals.hpp"
#include "win64/runtime/stl_sync.hpp"
#include "win64/runtime/library_paths.hpp"
#include "win64/runtime/shared_data.hpp"
#include "win64/runtime/crt_extra.hpp"

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {

struct Launch {
    Mode mode = Mode::Jit;
    // Guest instruction budget. Real programs run unbounded by default;
    // tests and benchmarks pass --limit to stop a runaway guest early.
    Va limit = ~Va{0};
    std::filesystem::path image, prefix;
    std::vector<Va> entry_args;
    std::vector<GuiCommand> events;
    std::vector<std::string> arguments, environment;
    std::string command_line, cwd;
    bool trace{}, trace_children{}, cache{}, wait_children{}, show_window{};
    // Opt-in third-party Direct3D (`--d3d dxvk`, `--d3d vkd3d`): these
    // System32 names load from the given host PE files instead of the
    // built-in modules. The specs are passed on to child processes.
    std::map<std::string, std::filesystem::path> d3d_libraries;
    std::vector<std::string> d3d_routes;
    // Private keeps Winsock inside this process and its children; Host uses
    // macOS sockets, the system resolver and real interfaces (`--network host`).
    Network network = Network::Private;
    // Sound output finishes at once instead of lasting as long as it would.
    bool instant_audio{};
    // Game controllers: none, those of the "host", or what this file says.
    std::string controllers;
    // Set by a parent process: the private TCP ports this child shares.
    std::string network_group;
};

struct ProcessStats {
    ChildReport children;
    Va workers{}, worker_services{}, worker_callbacks{}, cache_rejected{}, events{};
    Va managed_instructions{}, managed_methods{}, managed_native_calls{}, managed_allocations{};
    Va managed_suspensions{}, managed_resumptions{};
    Va managed_collections{}, managed_reclaimed{}, managed_live_bytes{}, managed_peak_bytes{};
    Va dll_attaches{}, dll_detaches{}, relocations{}, tls_callbacks{}, exceptions{};
};

class Runtime {
public:
    // Keep launch policy with the runtime that supplies inherited handles.
    // Standalone ProcessApi callers can still bind just a handle provider.
    struct ChildInheritance {
        Runtime& owner;
        bool cache() const { return owner.options_.cache; }
        std::vector<darwin::Inherited> operator()(const std::vector<Va>* only, bool any) const {
            return owner.inheritance(only,any);
        }
    };
    struct ImportBinding {
        enum Kind { Service, Data, Missing, External };
        std::string library, target;
        Kind kind;
    };
    // Pure classification. Never allocates service slots or calls into a PE.
    static ImportBinding classify_import(std::string_view library, std::string_view name, unsigned ordinal);
    explicit Runtime(Launch options);
    // Adds the standard Windows folders that a new prefix gets.
    static void create_folders(const std::filesystem::path& prefix);
    ~Runtime();
    std::uint32_t run();
    // The last step: other processes see the exit code from now on.
    void leave(std::uint32_t code) noexcept;
    // Only for the runner immediately before destruction followed by _exit.
    void prepare_process_exit() noexcept;
    Counters counters() const;
    const GuestThread& main_thread() const { return main_; }
    AudioStats audio_statistics() const { return media_.audio_statistics(); }
    GraphicsStats graphics_statistics() const {
        auto result = graphics_.statistics();
        result.presents += gl_.presents();
        return result;
    }
    VulkanStats vulkan_statistics() const { return vulkan_.statistics(); }
    Va live_d2d_objects() const { return d2d_.live_objects(); }
    Va live_gdiplus_objects() const { return gdiplus_.live_objects(); }
    Va live_dwrite_objects() const { return dwrite_.live_objects(); }
    GuiStats gui_statistics() const { return gui_.statistics(); }
    std::size_t pending_events() const { return gui_.pending_script(); }
    const ProcessStats& statistics() const { return stats_; }

private:
    friend struct MsvcpOps;
    friend struct CoreOps; // service_table.hpp
    friend struct DebugHelp; // dbghelp.cpp
    std::map<std::string,std::shared_ptr<void>,std::less<>> core_state_; // private to each service file
    std::mutex core_mutex_;
    std::atomic<int> heap_locks_{}; // HeapLock calls in force
    struct Module {
        std::string name;
        std::u16string path;
        Va base{};
        std::optional<PeImage> image;
        // Explicit LoadLibrary references are independent of IAT edges.
        unsigned references{}, tls_index{512};
        bool pinned{}, initialized{}, activating{}, detaching{}, managed_only{};
        Va ldr_entry{}; // LDR_DATA_TABLE_ENTRY in guest memory
        std::vector<Va> dependencies;
        std::map<Va,Va> tls_storage; // TEB -> original allocation, before alignment
        // The services of a built-in library, by their own names and by
        // the names that were asked for.
        std::map<std::string,Va,std::less<>> symbols;
        struct Resolved { Va address; bool available; };
        std::map<std::string,Resolved,std::less<>> resolved;
    };
    // Runs a frequent service without the search in dispatch(). False: the
    // call has had no effect and takes the ordinary way.
    struct HotService {
        // Routed leaves keep the normal dispatch order (including aliases
        // and error handling). Only explicitly audited exports can opt in.
        enum class Chain { Never, Leaf, Disk, File, Routed, Poll, LeafOrRouted };
        // FileApi's disk range is disjoint from sockets and pipes.
        static bool disk_handle(Va handle) { return handle >= 0x10000 && handle < 0x20000; }
        using Handler = bool (*)(Runtime&, GuestThread&);
        using Ordinary = std::optional<Va> (*)(Runtime&, Call&, std::string_view);
        Handler handler{};
        Ordinary ordinary{};
        crt::Scalar scalar{};
        Chain chain{};
    };
    friend struct HotServices; // hot_services.cpp
    // The stages of dispatch() that recognize services by name alone.
    enum class Route : unsigned {
        Fibers, Compat, Profile, Security, WinRt, NtStrings, KernelCore, ShlwapiText, KernelExtra,
        Loader, NtThreads, ShellExec, Gl, Devices, HostSocket, System, ProcessStatus, Environment,
        Resources, Version, Com, Clipboard, Gui, Automation, Text, Toolhelp, Platform,
        Process, Threads, Registry, Memory, StreamFiles, Files, SystemExtra, Apps, CrtExtra, Core,
        LibraryPaths, Streams, Drawing, Media,
        SystemApi, LibraryApi, ExceptionApi, CrtApi, TlsApi, ShellApi, CxxSupport, NarrowAlias
    };
    struct Routes {
        std::uint64_t bits{};
        bool has(Route route) const { return bits >> unsigned(route) & 1; }
    };
    static Routes find_routes(std::string_view library, std::string_view name, const void** core_out = nullptr);
    struct Service {
        std::string library, name;
        bool unavailable{};
    };
    struct RegisteredService : Service {
        RegisteredService(Service service, HotService handlers) : Service(std::move(service)), hot(handlers) {}
        HotService hot;
        // The effective library and name after alias conversion are fixed
        // per slot. Cache the complete mask and CoreOps entry on first call.
        static constexpr std::uint64_t unknown = ~std::uint64_t{};
        mutable std::atomic<std::uint64_t> route_bits{unknown};
        mutable std::atomic<const void*> core_entry{nullptr};
        Routes routes(std::string_view library, std::string_view name, bool is_narrow_alias) const;
    };
    // Services by address, found without a lock. They are never removed.
    class ServiceIndex {
        static constexpr std::size_t block_size = 4096, block_count = 4096;
        using Block = std::array<std::atomic<const RegisteredService*>,block_size>;
        std::array<std::atomic<Block*>,block_count> blocks_{};
    public:
        ~ServiceIndex() { for (auto& block : blocks_) delete block.load(); }
        const RegisteredService* find(Va address) const {
            const auto index = (address - service_base) / 16;
            if (address % 16 || index >= block_size * block_count) return nullptr;
            const auto* block = blocks_[index / block_size].load(std::memory_order_acquire);
            return block ? (*block)[index % block_size].load(std::memory_order_acquire) : nullptr;
        }
        // One writer at a time.
        void insert(Va address, const RegisteredService* service) {
            const auto index = (address - service_base) / 16;
            auto& slot = blocks_.at(index / block_size);
            auto* block = slot.load(std::memory_order_relaxed);
            if (!block) slot.store(block = new Block{},std::memory_order_release);
            (*block)[index % block_size].store(service,std::memory_order_release);
        }
    };

    Launch options_;
    Memory memory_;
    VirtualMemory vm_{memory_};
    Files files_;
    // Processes and named objects of the whole prefix; null without a prefix
    // to write to.
    std::shared_ptr<darwin::Shared> shared_;
    FileApi file_api_{files_};
    FunctionTables function_tables_;
    Streams streams_{files_,vm_};
    crt::Locale crt_locale_{vm_};
    crt::Time crt_time_{vm_,crt_locale_,[this] { return env_.get(u"TZ"); }};
    crt::Signals signals_{vm_};
    StlSync stl_sync_{memory_,vm_};
    SystemServices system_services_{files_,vm_,memory_,options_.network};
    LibraryPaths library_paths_{files_};
    LibraryPaths::Beside beside_; // of the load that runs, under modules_mutex_
    VersionApi version_{files_};
    ResourceApi resources_;
    Environment env_{memory_,vm_};
    std::unique_ptr<SharedUserData> shared_data_;
    Registry registry_{files_,[this](std::u16string_view text) { return env_.expand_strings(text); }};
    ProcessApi process_{files_,options_.prefix,options_.mode,options_.limit,&env_,options_.wait_children,
                        &file_api_.completion_ports()};
    Automation automation_{vm_};
    Platform platform_{vm_};
    Toolhelp toolhelp_;
    std::vector<GuestModule> module_list();
    static bool psapi_supports(std::string_view name);
    Va process_status(std::string_view name, Call& call);
    std::optional<Va> toolhelp_api(std::string_view name, Call& call);
    Gui gui_{&resources_};
    Gl gl_{gui_,vm_};
    Devices devices_;
    DirectWrite dwrite_{memory_,vm_};
    Uniscribe uniscribe_{memory_,vm_};
    Direct2D d2d_{memory_,vm_,gui_,dwrite_};
    GdiPlus gdiplus_{memory_,vm_,gui_,files_};
    Clipboard clipboard_{vm_,gui_};
    Com com_{vm_,gui_,&registry_,&files_};
    std::once_flag com_once_, automation_once_;
    std::atomic<bool> com_ready_{}, automation_ready_{};
    Com& com();
    void bind_com();
    Automation& automation();
    Graphics graphics_{memory_,vm_};
    Vulkan vulkan_{memory_,vm_};
    D3DCompiler d3dcompiler_{memory_,vm_};
    Media media_{memory_,vm_,options_.instant_audio,options_.controllers};
    std::unique_ptr<PersistentCache> cache_;
    std::unique_ptr<GuestThread> primary_;
    GuestThread& main_;
    ProcessStats stats_;
    std::recursive_mutex modules_mutex_;
    // RaiseException's own return instruction. A raise reports this
    // address, inside the system library, as its exception address and
    // context RIP; resuming there returns to the caller.
    std::atomic<Va> raise_return_{};
    InitOnce once_{vm_};
    std::map<Va,Module> modules_;
    std::multimap<std::string,Va,std::less<>> names_;
    // The loader lock above stays held while a DLL entry point or TLS callback
    // runs, and that code may wait for a lock whose owner is inside another
    // service or raises an exception. Finding the service at an address, or
    // the image around one, therefore takes only this lock. No guest code
    // runs under it. Services are never removed.
    std::shared_mutex addresses_mutex_;
    std::map<Va,RegisteredService> services_;
    // What a program finds at the address of a service: a short instruction
    // and a jump to the service's second address, 128 MiB further. Nobody
    // runs it until the program makes the page writable, as libraries that
    // hook functions do. From then on the page is ordinary code.
    static constexpr Va second_address = 0x8000000;
    enum class Stub : std::uint8_t { None, Mapped, Open };
    std::array<std::atomic<Stub>,second_address/page_size> stubs_{};
    std::atomic<bool> stubs_open_{};
    void open_stubs(Va page);
    ServiceIndex service_index_;
    std::map<Va,SehModule> images_;
    std::vector<Va> order_;
    Va image_base_{}, next_base_ = 0x500000000, native_base_ = 0x700000000000;
    std::array<bool,512> static_tls_{};
    bool collecting_{}, managed_started_{};
    Va run_managed(GuestThread& thread);
    static constexpr Va peb = 0x7ff00000;
    static constexpr Va parameters = peb + 0x1000;
    static constexpr Va process_strings = peb + 0x2000;
    static constexpr Va loader_data = peb + 0xf00; // PEB_LDR_DATA, after the PEB
    static constexpr Va loader_section = peb + 0xf60; // the critical section PEB.LoaderLock names
    void ldr_link(Module& m);
    void ldr_initialized(Module& m);
    void ldr_unlink(Module& m);
    Va command_w_{}, command_a_{};
    std::u16string image_name_;
    std::mutex exception_mutex_;
    std::vector<std::pair<Va,Va>> vectored_;
    Va next_handler_ = 1, top_filter_{};
    std::map<std::string,Va,std::less<>> crt_data_;
    std::atomic<Va> iob_base_{};
    std::vector<Va> on_exit_;
    // Independent rand() sequences per guest TEB and CRT family.
    std::map<Va,std::array<std::uint32_t,3>> crt_random_;
    std::recursive_mutex crt_mutex_;
    unsigned app_type_{};
    Va math_error_{};
    void crt_exit(GuestThread& thread);

    std::mutex tls_mutex_;
    std::vector<Va> tebs_;
    std::array<std::optional<Va>,1088> tls_{}, fls_{};
    // The same allocation state for TlsGetValue and TlsSetValue, which read
    // it without tls_mutex_.
    std::array<std::atomic<bool>,1088> tls_live_{}, fls_live_{};
    static Va tls_slot(Va teb, bool fiber, unsigned index);
    std::atomic<bool> stopping_{};
    std::atomic<Va> next_stack_slot_{};
    // Keep an exiting worker's guest stack and TEB alive through process
    // detach. The main host thread takes ownership only after joining it.
    struct Worker {
        GuestThread thread;
        unsigned id;
        Va teb{}, allocation{}, size{};
        Worker(Memory& memory,const Launch& launch,unsigned id)
            : thread(memory,launch.mode,launch.limit), id(id) {}
    };
    std::unique_ptr<Worker> exiting_worker_;
    std::atomic<GuestThread*> exit_owner_{};
    bool forced_exit_{};
    void request_stop();
    void exit_process(GuestThread& thread, unsigned code, bool force);
    void leave_thread(GuestThread& thread, unsigned id, unsigned code);
    void release_thread(unsigned id, Va teb, Va allocation, Va size);
    void release_worker(Worker& worker);
    Counters worker_counters_;
    // Destroy the worker pool before the resources accessible by its callbacks.
    ThreadApi threads_{[this](unsigned id, Va entry, std::span<const Va> arguments) {
        return worker(id,entry,arguments);
    },&vm_};

    unsigned worker(unsigned id, Va entry, std::span<const Va> arguments);
    void destroy_fls(GuestThread& thread);
    std::optional<Va> tls_api(std::string_view name, Call& call, GuestThread& thread);
    void environment();
    void setup_thread(GuestThread& thread, unsigned id);
    Va thread_block(unsigned id); // the TEB of a live thread
    void setup_tls(Va teb, Module& module);
    void activate(GuestThread& thread, Module& module);
    void discard_module(Va base);
    void collect_modules(GuestThread& thread);
    void notify(GuestThread& thread, Module& module, unsigned reason, bool terminating = false);
    Va load(GuestThread& thread, std::string_view name, bool pinned, bool main = false,
            unsigned search_flags = 0, Module* importer = nullptr, bool managed_reference = false);
    bool il_library(const Module& module) const;
    Va resolve(GuestThread& thread, Va base, std::string_view name, unsigned ordinal,
               bool binding, unsigned depth = 0, std::optional<std::uint16_t> hint = {});
    bool unload(GuestThread& thread, Va base);
    Va lookup(std::string_view name);
    Va resident(GuestThread& t, std::string_view name);
    std::optional<Va> library_api(std::string_view name, Call& call, GuestThread& thread);
    std::optional<SehModule> module_for(Va pc, GuestThread* thread = nullptr);
    void log_exception(GuestThread& t, const SehException& record);
    bool raise(GuestThread& t, const SehException& record);
    SehCallbacks seh_callbacks(GuestThread& t);
    [[noreturn]] void transfer_context(std::string_view name, Call& call, GuestThread& t);
    std::optional<Va> exception_api(std::string_view name, Call& call, GuestThread& thread);
    static bool is_crt_data(std::string_view name);
    Va crt_data(std::string_view name);
    Va crt_iob();
    std::optional<Va> crt_api(std::string_view name, Call& call, GuestThread& thread, std::string_view owner);
    // Additional UCRT/MSVCRT services (crt_extra.cpp).
    CrtExtraState extra_;
    static bool crt_extra_export(std::string_view library, std::string_view name);
    std::optional<Va> crt_extra_api(std::string_view name, Call& call, GuestThread& thread, std::string_view library);
    Va crt_extra_cells(Va teb);
    void crt_extra_thread_exit(Va teb);
    // C++ runtime support and the synthetic exception image (cxx_support.cpp).
    static bool cxx_support_export(std::string_view library, std::string_view name);
    bool cxx_support_api(std::string_view name, Call& call, GuestThread& thread, std::string_view library);
    std::optional<SehModule> cxx_image_module(Va pc);
    Va cxx_symbol(std::string_view key);
    void cxx_note_throw(GuestThread& thread);
    // Throw a synthetic exception from the calling service's return address.
    bool cxx_throw(GuestThread& thread, Call& call, std::string_view type, Va what,
                   std::initializer_list<std::pair<unsigned,Va>> members);
    // MSVCP140 iostreams, locales, facets and concurrency helpers (msvcp_streams.cpp).
    static bool msvcp_export(std::string_view name);
    static bool msvcp_data_export(std::string_view name);
    Va msvcp_data(std::string_view name);
    bool msvcp_api(std::string_view name, Call& call, GuestThread& thread);
    static bool shell_supports(std::string_view name);
    std::optional<Va> shell_api(std::string_view name, Call& call);
    static bool supports(std::string_view name);
    static bool system_export(std::string_view library, std::string_view name);
    static bool kernelbase_advapi(std::string_view dll, std::string_view name);
    static bool compat_export(std::string_view library, std::string_view name);
    // Guest pages holding converted arguments for the duration of one call.
    struct ScratchMapping {
        Memory* memory{};
        Va address{}, length{};
        ScratchMapping() = default;
        ScratchMapping(ScratchMapping&& other) noexcept
            : memory(std::exchange(other.memory, nullptr)), address(other.address), length(other.length) {}
        ScratchMapping& operator=(ScratchMapping&&) = delete;
        ~ScratchMapping() { if (memory) memory->unmap(address, length); }
    };
    // Rewrites an ANSI (CP_UTF8) entry point with string or resource-name
    // arguments into its UTF-16 counterpart. Returns the argument storage.
    ScratchMapping narrow_alias(GuestThread& thread, Service& service);
    ScratchMapping scratch(Va bytes);
    static bool shell_exec_export(std::string_view library, std::string_view name);
    static bool fiber_export(std::string_view library, std::string_view name);
    std::optional<Va> fiber_api(std::string_view name, Call& call, GuestThread& thread);
    bool is_fiber(Va teb);
    std::optional<Va> shell_exec_api(std::string_view name, Call& call, GuestThread& thread);
    Va file_operation(Call& call, bool wide);
    std::optional<Va> compat_api(std::string_view name, Call& call, GuestThread& thread);
    Va atom_api(std::string_view name, Call& call);
    static bool profile_export(std::string_view library, std::string_view name);
    std::optional<Va> profile_api(std::string_view name, Call& call);
    static bool security_export(std::string_view library, std::string_view name);
    static bool kernel_extra_export(std::string_view library, std::string_view name);
    static bool loader_export(std::string_view library, std::string_view name);
    static bool nt_thread_export(std::string_view library, std::string_view name);
    std::optional<Va> nt_thread_api(std::string_view name, Call& call, GuestThread& thread);
    std::optional<Va> loader_api(std::string_view name, Call& call, GuestThread& thread);
    static bool system_extra_export(std::string_view library, std::string_view name);
    static bool app_export(std::string_view library, std::string_view name);
    std::optional<Va> app_api(std::string_view library, std::string_view name, Call& call, GuestThread& thread);
    std::optional<Va> system_extra_api(std::string_view library, std::string_view name, Call& call, GuestThread& thread);
    Va smartcard_data(std::string_view name);
    // Interface identifiers that riched20 and msftedit export as data.
    static bool is_richedit_data(std::string_view library, std::string_view name);
    Va richedit_data(std::string_view name);
    // A Win32 service that another service needs on the same guest thread.
    Va nested_service(Call& c, std::string_view name, std::span<const Va> args);
    void native_resources(Va base, std::string_view name);
    std::optional<Va> kernel_extra_api(std::string_view name, Call& call, GuestThread& thread);
    std::optional<Va> security_api(std::string_view name, Call& call);
    static bool compat_system_export(std::string_view library, std::string_view name);
    static bool winrt_export(std::string_view library, std::string_view name);
    static bool nt_string_export(std::string_view library, std::string_view name);
    static bool ntdll_crt_export(std::string_view name);
    static bool shlwapi_text_export(std::string_view library, std::string_view name);
    std::optional<Va> shlwapi_text_api(std::string_view name, Call& c);
    static bool kernel_core_export(std::string_view library, std::string_view name);
    std::optional<Va> kernel_core_api(std::string_view name, Call& call, GuestThread& thread);
    std::optional<Va> nt_string_api(std::string_view name, Call& call);
    std::optional<Va> winrt_api(std::string_view name, Call& call, GuestThread& thread);
    std::optional<Va> compat_system_api(std::string_view name, Call& call, GuestThread& thread);
    Va register_service(std::string_view library, std::string_view name, bool unavailable = false);
    bool chain_service(GuestThread& thread, Va pc);
    static bool continue_callback(GuestThread& thread);
    bool dispatch_hot(GuestThread& thread, const RegisteredService& service);
    void dispatch(GuestThread& thread, const RegisteredService* found = nullptr);
    std::optional<Va> system_api(std::string_view name, Call& call, GuestThread& thread);
    Va next_service_ = service_base;
    void add_service(Va address, std::string_view library, std::string_view name, bool unavailable);
    void adopt_service(Va address, std::string_view library, std::string_view name, bool unavailable);

    // child_control.cpp: a child answers its parent, and a suspended one
    // waits for its start. Returns the context the parent gave it, if any.
    struct Premapped { PeImage image; Va base; };
    std::optional<Premapped> premapped_;
    Va map_image(PeImage& image, const std::string& name);
    void premap_image();
    std::optional<Cpu> await_parent();
    // A process of the prefix asks the same way, over this one's station.
    void open_station();
    void serve(darwin::Link& link);
    void prepare_server();
    darwin::Link::Message answer(darwin::Link::Message request);
    std::vector<std::uint8_t> answer_memory(std::span<const std::uint8_t> request);
    // handles.cpp: handles of every table. Throw FileError or ThreadFailure.
    Transfer export_handle(Va token);
    Va import_handle(Transfer& from, std::uint32_t access, std::uint32_t flags, Va exact = 0);
    std::vector<darwin::Inherited> inheritance(const std::vector<Va>* only, bool any);
    void close_local(Va token);
    struct ParentServer;
    // Last: it stops before anything it answers about goes away.
    std::shared_ptr<ParentServer> parent_server_;
};

} // namespace transmute::win64
